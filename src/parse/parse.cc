#include "parse/parse.h"
#include "parse/disk_cache.h"
#include "parse/malloc_alloc.h"

#include "diag/diagnostic.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <csetjmp>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_set>

extern "C" {
#include "d.h"
#include "dparse.h"
#include "dparse_tables.h"
#include "gram.h"
#include "mkdparse.h"
#include "read_binary.h"
#include "write_tables.h"
}

namespace langwb::parse {

namespace {
struct StrHash {
  using is_transparent = void;
  size_t operator()(std::string_view s) const { return std::hash<std::string_view>{}(s); }
};
struct StrEq {
  using is_transparent = void;
  bool operator()(std::string_view a, std::string_view b) const { return a == b; }
};

// Bump arena in raw `std::malloc` memory for interned short strings (<= 64B):
// zero per-string malloc headers and completely invisible to Boehm GC.
struct InternArena {
  static constexpr size_t kChunkBytes = 64 * 1024;
  char *cur = nullptr;
  char *end = nullptr;
  const char *copy_z(std::string_view s) {
    size_t need = s.size() + 1;
    if (static_cast<size_t>(end - cur) < need) {
      size_t sz = std::max(kChunkBytes, need);
      cur = static_cast<char *>(raw_malloc(sz));
      end = cur + sz;
    }
    char *dst = cur;
    std::memcpy(dst, s.data(), s.size());
    dst[s.size()] = '\0';
    cur += need;
    return dst;
  }
};

using StrTable = std::unordered_set<std::string_view, StrHash, StrEq, MallocAlloc<std::string_view>>;
StrTable &str_table() {
  static StrTable *t = malloc_new<StrTable>();
  return *t;
}
InternArena &str_arena() {
  static InternArena *a = malloc_new<InternArena>();
  return *a;
}
}  // namespace

const char *Str::alloc_data(std::string_view s) {
  if (s.size() <= kMaxInternLen) {
    auto &t = str_table();
    if (auto it = t.find(s); it != t.end()) return it->data();
    const char *p = str_arena().copy_z(s);
    t.emplace(p, s.size());
    return p;
  }
  char *buf = static_cast<char *>(GC_MALLOC_ATOMIC(s.size() + 1));
  if (!buf) std::abort();
  std::memcpy(buf, s.data(), s.size());
  buf[s.size()] = '\0';
  return buf;
}

namespace {
bool g_heap_tight = false;

// (The collector holds its lock here, so this only takes a note. These two
// getters don't take it.)
void GC_CALLBACK on_collection(GC_EventType e) {
  if (e == GC_EVENT_START && GC_get_bytes_since_gc() < GC_get_heap_size() / 2) g_heap_tight = true;
}
}  // namespace

void watch_heap() {
  if (!std::getenv("GC_INITIAL_HEAP_SIZE")) GC_set_on_collection_event(on_collection);
}

void grow_tight_heap() {
  if (!g_heap_tight) return;
  g_heap_tight = false;
  static const size_t limit = [] {
    size_t most = size_t{2} << 30;
    const long pages = ::sysconf(_SC_PHYS_PAGES), page = ::sysconf(_SC_PAGESIZE);
    if (pages > 0 && page > 0) most = std::min(most, static_cast<size_t>(pages) * static_cast<size_t>(page) / 8);
    return most;
  }();
  const size_t heap = GC_get_heap_size();
  if (heap < limit) GC_expand_hp(std::min(heap / 2, limit - heap));
}

const char *core_form_name(CoreFormKind kind) {
  switch (kind) {
    case CoreFormKind::None: return "none";
    case CoreFormKind::Let: return "let";
    case CoreFormKind::LetRec: return "letrec";
    case CoreFormKind::Lambda: return "lambda";
    case CoreFormKind::If: return "if";
    case CoreFormKind::App: return "app";
    case CoreFormKind::BinOp: return "binop";
    case CoreFormKind::Paren: return "paren";
    case CoreFormKind::Record: return "record";
    case CoreFormKind::Field: return "field";
    case CoreFormKind::Datum: return "datum";
    case CoreFormKind::String: return "string";
    case CoreFormKind::Ident: return "ident";
    case CoreFormKind::PassThrough: return "passthrough";
    case CoreFormKind::Seq: return "seq";
    case CoreFormKind::Define: return "define";
    case CoreFormKind::UsingSyntax: return "using_syntax";
    case CoreFormKind::Amb: return "amb";
    case CoreFormKind::Assign: return "assign";
    case CoreFormKind::SetField: return "set_field";
    case CoreFormKind::While: return "while";
  }
  return "none";
}

bool is_core_form_name(std::string_view name) {
  static constexpr CoreFormKind kAll[] = {
      CoreFormKind::Let,       CoreFormKind::LetRec,  CoreFormKind::Lambda,
      CoreFormKind::If,        CoreFormKind::App,     CoreFormKind::BinOp,
      CoreFormKind::Paren,     CoreFormKind::Record,  CoreFormKind::Field,
      CoreFormKind::Datum,     CoreFormKind::String,  CoreFormKind::Ident,
      CoreFormKind::Seq,       CoreFormKind::Define,  CoreFormKind::Assign,
      CoreFormKind::SetField,  CoreFormKind::While,
  };
  // Keep in sync with CoreFormKind (21 enumerators total minus 4 internal ones:
  // None, PassThrough, UsingSyntax, Amb).
  static_assert(sizeof(kAll) / sizeof(kAll[0]) == static_cast<size_t>(CoreFormKind::While) + 1 - 4,
                "Update kAll when adding a CoreFormKind");
  for (CoreFormKind k : kAll) {
    if (name == core_form_name(k)) return true;
  }
  return false;
}

bool parse_core_annotation(std::string_view spec, CoreRuleMeta *out, std::string *why) {
  if (!out) return false;
  auto fail = [why](std::string reason) {
    if (why) *why = std::move(reason);
    return false;
  };
  auto trim = [](std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
  };
  spec = trim(spec);
  if (spec.empty()) return fail("it names no core form");

  CoreRuleMeta meta;
  size_t pos = 0;
  bool first = true;
  while (pos < spec.size()) {
    size_t comma = spec.find(',', pos);
    std::string_view tok =
        trim(comma == std::string_view::npos ? spec.substr(pos) : spec.substr(pos, comma - pos));
    pos = (comma == std::string_view::npos) ? spec.size() : comma + 1;
    if (tok.empty()) continue;

    if (first) {
      first = false;
      if (tok == "let") meta.kind = CoreFormKind::Let;
      else if (tok == "letrec") meta.kind = CoreFormKind::LetRec;
      else if (tok == "lambda") meta.kind = CoreFormKind::Lambda;
      else if (tok == "if") meta.kind = CoreFormKind::If;
      else if (tok == "app") meta.kind = CoreFormKind::App;
      else if (tok == "binop") meta.kind = CoreFormKind::BinOp;
      else if (tok == "paren") meta.kind = CoreFormKind::Paren;
      else if (tok == "record") meta.kind = CoreFormKind::Record;
      else if (tok == "field") meta.kind = CoreFormKind::Field;
      else if (tok == "datum") meta.kind = CoreFormKind::Datum;
      else if (tok == "string") meta.kind = CoreFormKind::String;
      else if (tok == "ident") meta.kind = CoreFormKind::Ident;
      else if (tok == "passthrough") meta.kind = CoreFormKind::PassThrough;
      else if (tok == "seq") meta.kind = CoreFormKind::Seq;
      else if (tok == "define") meta.kind = CoreFormKind::Define;
      else if (tok == "using_syntax") meta.kind = CoreFormKind::UsingSyntax;
      else if (tok == "amb") meta.kind = CoreFormKind::Amb;
      else if (tok == "assign") meta.kind = CoreFormKind::Assign;
      else if (tok == "set_field") meta.kind = CoreFormKind::SetField;
      else if (tok == "while") meta.kind = CoreFormKind::While;
      else
        return fail("'" + std::string(tok) +
                    "' is not a core form; the forms are let, letrec, lambda, if, app, binop, paren, record, "
                    "field, datum, string, ident, passthrough, seq, define, assign, set_field, while, "
                    "using_syntax and amb");
      continue;
    }

    size_t eq = tok.find('=');
    if (eq == std::string_view::npos) {
      // `const`: the binding cannot be assigned (FL-10).
      if (tok == "const" && (meta.kind == CoreFormKind::Define || meta.kind == CoreFormKind::Let ||
                             meta.kind == CoreFormKind::LetRec)) {
        meta.is_const = true;
        continue;
      }
      if (tok == "exclusive") {
        meta.exclusive = true;
        continue;
      }
      if (tok == "const") return fail("'const' applies only to define, let and letrec");
      return fail("'" + std::string(tok) + "' is not a slot (write slot=position) or a flag (const, exclusive)");
    }
    std::string_view key = trim(tok.substr(0, eq));
    std::string_view val_s = trim(tok.substr(eq + 1));
    if (val_s.empty()) return fail("slot '" + std::string(key) + "' has no position");
    char *endp = nullptr;
    std::string val_copy(val_s);
    long idx = std::strtol(val_copy.c_str(), &endp, 10);
    if (!endp || *endp != '\0' || idx < 0 || idx > 120)
      return fail("slot '" + std::string(key) + "': '" + val_copy + "' is not a child position (0, 1, ...)");
    auto i8 = static_cast<int8_t>(idx);

    if (key == "bind" || key == "params") meta.bind = i8;
    else if (key == "rhs") meta.rhs = i8;
    else if (key == "body") meta.body = i8;
    else if (key == "test") meta.test = i8;
    else if (key == "then") meta.then_b = i8;
    else if (key == "else") meta.else_b = i8;
    else if (key == "fn") meta.fn = i8;
    else if (key == "args") meta.args = i8;
    else if (key == "lhs") meta.lhs = i8;
    else if (key == "op") meta.op = i8;
    else if (key == "inner") meta.inner = i8;
    else if (key == "fields") meta.fields = i8;
    else if (key == "obj") meta.obj = i8;
    else if (key == "field") meta.field = i8;
    else
      return fail("'" + std::string(key) +
                  "' is not a slot; the slots are bind (or params), rhs, body, test, then, else, fn, args, lhs, "
                  "op, inner, fields, obj and field");
  }

  if (meta.kind == CoreFormKind::None) return fail("it names no core form");
  *out = meta;
  return true;
}

namespace {

struct ParseAmbState {
  const DynamicGrammar *gram = nullptr;
  const D_ParserTables *tables = nullptr;
  std::unordered_map<D_ParseNode *, std::vector<CstNode *, GcAlloc<CstNode *>>> amb_alts;
  // Parse as if no word were reserved (to explain a failed parse, FL-4).
  bool ignore_reserved = false;
};

CstNode *build_cst(const DynamicGrammar *gram, const D_ParserTables *tables, D_ParseNode *pn,
                   const ParseAmbState *amb_state = nullptr);

CstNode *build_cst_single(const DynamicGrammar *gram, const D_ParserTables *tables, D_ParseNode *pn,
                          const ParseAmbState *amb_state) {
  if (!pn) return nullptr;

  auto *node = new CstNode();
  if (pn->symbol >= 0 && static_cast<unsigned int>(pn->symbol) < tables->nsymbols) {
    const D_Symbol &sym = tables->symbols[pn->symbol];
    if (sym.name) {
      node->symbol = std::string_view(sym.name, sym.name_len > 0 ? static_cast<size_t>(sym.name_len) : std::strlen(sym.name));
    }
    node->is_terminal =
        (sym.kind == D_SYMBOL_STRING || sym.kind == D_SYMBOL_REGEX || sym.kind == D_SYMBOL_TOKEN);
  }

  if (pn->start_loc.s && pn->end && pn->end >= pn->start_loc.s) {
    node->text = std::string_view(pn->start_loc.s, static_cast<size_t>(pn->end - pn->start_loc.s));
  }
  node->line = pn->start_loc.line;
  node->col = pn->start_loc.col;
  node->end_line = node->line;
  node->end_col = node->col;
  for (char ch : node->text) {
    if (ch == '\n') {
      ++node->end_line;
      node->end_col = 0;
    } else {
      ++node->end_col;
    }
  }
  node->rule_index = d_get_production(pn);
  if (gram && !node->is_terminal && node->rule_index >= 0) {
    node->core = gram->lookup_rule_meta(node->symbol, node->rule_index);
  }

  int n = d_get_number_of_children(pn);
  node->children.reserve(static_cast<size_t>(n));
  bool parent_internal =
      (pn->symbol >= 0 && static_cast<unsigned int>(pn->symbol) < tables->nsymbols &&
       (tables->symbols[pn->symbol].kind == D_SYMBOL_INTERNAL ||
        tables->symbols[pn->symbol].kind == D_SYMBOL_EBNF));
  auto append_child = [&](auto &self, D_ParseNode *child) -> void {
    if (!child) return;
    if (parent_internal && child->symbol >= 0 &&
        static_cast<unsigned int>(child->symbol) < tables->nsymbols &&
        tables->symbols[child->symbol].kind == D_SYMBOL_INTERNAL) {
      // Mirror DParser's fixup_internal_symbol() for non-primary Amb branches
      // built inside wb_ambiguity_fn before commit_tree() runs.
      int cn = d_get_number_of_children(child);
      for (int j = 0; j < cn; ++j) self(self, d_get_child(child, j));
      return;
    }
    if (CstNode *c = build_cst(gram, tables, child, amb_state)) {
      node->children.push_back(c);
    }
  };
  for (int i = 0; i < n; ++i) {
    append_child(append_child, d_get_child(pn, i));
  }
  return node;
}

CstNode *build_cst(const DynamicGrammar *gram, const D_ParserTables *tables, D_ParseNode *pn,
                   const ParseAmbState *amb_state) {
  CstNode *primary = build_cst_single(gram, tables, pn, amb_state);
  if (!primary || !amb_state) return primary;

  std::vector<CstNode *> extra_alts;
  auto it = amb_state->amb_alts.find(pn);
  if (it != amb_state->amb_alts.end() && !it->second.empty()) {
    extra_alts.assign(it->second.begin(), it->second.end());
  } else {
    // DParser invokes ambiguity_fn top-down only along the winning branch, so
    // nested ambiguities inside alternative branches still sit on PNode::ambiguities.
    auto *raw =
        reinterpret_cast<PNode *>(reinterpret_cast<char *>(pn) - offsetof(PNode, parse_node));
    if (raw && raw->ambiguities) {
      std::unordered_set<D_ParseNode *> seen{pn};
      for (PNode *a = raw->ambiguities; a; a = a->ambiguities) {
        D_ParseNode *apn = &a->parse_node;
        if (seen.insert(apn).second) {
          if (CstNode *alt = build_cst_single(gram, tables, apn, amb_state)) {
            extra_alts.push_back(alt);
          }
        }
      }
    }
  }
  if (extra_alts.empty()) return primary;

  auto *amb = new CstNode();
  amb->symbol = "__amb";
  amb->text = primary->text;
  amb->line = primary->line;
  amb->col = primary->col;
  amb->end_line = primary->end_line;
  amb->end_col = primary->end_col;
  amb->core.kind = CoreFormKind::Amb;
  amb->children.reserve(1 + extra_alts.size());
  amb->children.push_back(primary);
  for (CstNode *alt : extra_alts) {
    if (alt) amb->children.push_back(alt);
  }
  return amb;
}

ScopedParseChoices *g_parse_choices = nullptr;

std::string symbol_name(const D_ParserTables *t, int sym) {
  if (!t || sym < 0 || static_cast<unsigned>(sym) >= t->nsymbols || !t->symbols[sym].name) return {};
  const D_Symbol &s = t->symbols[sym];
  return std::string(s.name, s.name_len > 0 ? static_cast<size_t>(s.name_len) : std::strlen(s.name));
}

const char *disambiguation_kind(D_DisambiguationKind k) {
  switch (k) {
    case D_DISAMB_OPERATOR_PRIORITY: return "operator-priority";
    case D_DISAMB_RULE_PRIORITY: return "rule-priority";
    case D_DISAMB_DEEP_PRIORITY: return "deep-priority";
    case D_DISAMB_GREEDINESS: return "greediness";
    case D_DISAMB_HEIGHT: return "height";
    case D_DISAMB_STACK_PRIORITY: return "stack-priority";
  }
  return "?";
}

void wb_disambiguation_fn(D_Parser *p, const D_Disambiguation *d) {
  ScopedParseChoices *out = g_parse_choices;
  auto *st = static_cast<ParseAmbState *>(p->initial_globals);
  if (!out || !st || !d || !d->start_loc.s || !d->end) return;
  const char *end = d->end;  // spans end after trailing whitespace
  while (end > d->start_loc.s && std::isspace(static_cast<unsigned char>(end[-1]))) --end;
  ParseChoice c;
  c.kind = disambiguation_kind(d->kind);
  c.kept = symbol_name(st->tables, d->kept_symbol);
  c.kept_index = d->kept_production;
  c.dropped = symbol_name(st->tables, d->dropped_symbol);
  c.dropped_index = d->dropped_production;
  if (st->gram) {
    if (!c.kept.empty()) c.kept_rule = st->gram->rule_text(c.kept, c.kept_index);
    if (!c.dropped.empty()) c.dropped_rule = st->gram->rule_text(c.dropped, c.dropped_index);
  }
  c.kept_priority = d->kept_priority;
  c.dropped_priority = d->dropped_priority;
  if (d->child_position == 0) c.child = "left";
  if (d->child_position == 1) c.child = "right";
  c.line = d->start_loc.line;
  c.col = d->start_loc.col;
  c.end_line = c.line;
  c.end_col = c.col;
  for (const char *q = d->start_loc.s; q < end; ++q) {
    if (*q == '\n') {
      ++c.end_line;
      c.end_col = 0;
    } else {
      ++c.end_col;
    }
  }
  std::string_view span(d->start_loc.s, end > d->start_loc.s ? static_cast<size_t>(end - d->start_loc.s) : 0);
  span = span.substr(0, span.find('\n'));
  c.text = std::string(span.substr(0, 60));
  if (span.size() > 60) c.text += "...";
  out->add(std::move(c));
}


D_ParseNode *wb_ambiguity_fn(D_Parser *p, int n, D_ParseNode **v) {
  if (!p || n <= 0 || !v) return nullptr;
  auto *st = static_cast<ParseAmbState *>(p->initial_globals);
  if (st && n > 1 && st->amb_alts.find(v[0]) == st->amb_alts.end()) {
    auto &alts = st->amb_alts[v[0]];
    for (int i = 1; i < n; ++i) {
      if (CstNode *alt = build_cst(st->gram, st->tables, v[i], st)) {
        alts.push_back(alt);
      }
    }
  }
  return v[0];
}

int find_start_state(const D_ParserTables *tables, std::string_view sym_name) {
  for (unsigned int i = 0; i < tables->nsymbols; ++i) {
    const D_Symbol &sym = tables->symbols[i];
    if (!sym.name) continue;
    std::string_view name(sym.name, sym.name_len > 0 ? sym.name_len : std::strlen(sym.name));
    if (name == sym_name && sym.start_symbol >= 0) {
      return sym.start_symbol;
    }
  }
  return -1;
}

}  // namespace

void dump_cst(const CstNode *node, FILE *fp, int indent) {
  if (!node) return;
  for (int i = 0; i < indent; ++i) std::fputc(' ', fp);
  std::fprintf(fp, "%s \"%s\" (%d:%d)\n", node->symbol.c_str(), node->text.c_str(), node->line,
               node->col);
  for (const CstNode *child : node->children) {
    dump_cst(child, fp, indent + 2);
  }
}

DynamicGrammar::~DynamicGrammar() {
  if (tables_) {
    free_BinaryTables(tables_);
    tables_ = nullptr;
  }
}

namespace {

// DParser reports grammar errors through d_fail, which prints and exits by
// default. While `DynamicGrammar::compile` runs, failures longjmp back to it
// (DParser's allocations are GC-owned, so abandoning them is safe) and
// warnings become diagnostics.
jmp_buf *g_dparser_fail_jb = nullptr;
std::string *g_dparser_fail_msg = nullptr;

void on_dparser_fail(const char *msg) {
  if (g_dparser_fail_msg) *g_dparser_fail_msg = msg ? msg : "";
  if (g_dparser_fail_jb) std::longjmp(*g_dparser_fail_jb, 1);
}

void on_dparser_warn(const char *msg) {
  diag::emitf(diag::Severity::Warning, "grammar", diag::SourceRange{}, "%s\n",
              msg ? msg : "");
}

struct DParserHandlerScope {
  d_message_handler_t prev_fail;
  d_message_handler_t prev_warn;
  jmp_buf *prev_jb;
  std::string *prev_msg;
  DParserHandlerScope(jmp_buf *jb, std::string *msg)
      : prev_fail(d_set_fail_handler(on_dparser_fail)),
        prev_warn(d_set_warn_handler(on_dparser_warn)),
        prev_jb(g_dparser_fail_jb),
        prev_msg(g_dparser_fail_msg) {
    g_dparser_fail_jb = jb;
    g_dparser_fail_msg = msg;
  }
  ~DParserHandlerScope() {
    d_set_fail_handler(prev_fail);
    d_set_warn_handler(prev_warn);
    g_dparser_fail_jb = prev_jb;
    g_dparser_fail_msg = prev_msg;
  }
};

}  // namespace

namespace {

bool is_reserved_match(ParseAmbState *st, D_ParseNode *c) {
  const D_ParserTables *t = st->tables;
  if (!c || c->symbol < 0 || static_cast<unsigned>(c->symbol) >= t->nsymbols) return false;
  unsigned kind = t->symbols[c->symbol].kind;
  if (kind == D_SYMBOL_REGEX) {
    // A negated-class chunk (`raw_atom : "[^(){}\"]+"` of a `using syntax`
    // body, `qq_atom` of a quasiquote) is uninterpreted text, parsed later by
    // another grammar: a keyword there is not an identifier.
    const char *name = t->symbols[c->symbol].name;
    if (name && std::strncmp(name, "[^", 2) == 0) return false;
    const char *s = c->start_loc.s;
    if (!s || !c->end || c->end <= s) return false;
    return st->gram->is_reserved(std::string_view(s, static_cast<size_t>(c->end - s)));
  }
  if (kind == D_SYMBOL_INTERNAL || kind == D_SYMBOL_EBNF) {
    // EBNF sub-rules (`(',' ident)*`) have no code of their own: look inside.
    int n = d_get_number_of_children(c);
    for (int i = 0; i < n; ++i) {
      if (is_reserved_match(st, d_get_child(c, i))) return true;
    }
  }
  return false;
}

}  // namespace

// DParser speculative code: rejects a reduction one of whose regex terminals
// (an identifier, a binder, a field name) matched a reserved word, so the
// word only parses as its keyword.
int DynamicGrammar::reject_reserved(void *, void **children, int n_children, int pn_offset,
                                    D_Parser *parser) {
  auto *st = parser ? static_cast<ParseAmbState *>(static_cast<void *>(parser->initial_globals))
                    : nullptr;
  if (!st || !st->gram || !st->tables || st->ignore_reserved) return 0;
  for (int i = 0; i < n_children; ++i) {
    auto *c = reinterpret_cast<D_ParseNode *>(static_cast<char *>(children[i]) + pn_offset);
    if (is_reserved_match(st, c)) return 1;
  }
  return 0;
}

bool DynamicGrammar::compile(std::string_view grammar_src, std::vector<std::string> reserved) {
  reserved_ = decltype(reserved_)(reserved.begin(), reserved.end());
  if (tables_) {
    free_BinaryTables(tables_);
    tables_ = nullptr;
  }
  last_error_.clear();
  std::string copy(grammar_src);
  return compile_tables(copy);
}

namespace {
// Compiled grammar tables on disk (Step 16 M5, FC-38). Building DParser's
// tables is most of a small program's run time (70% of an empty Calc
// program), and the same grammars are built in every process. A table file
// is keyed by the grammar's text and by this `langwb` binary (its size and
// modification time), so a rebuild never reads tables an older DParser
// wrote; the key is stored in the file and compared in full.
// `LANGWB_GRAMMAR_CACHE` names the directory, `LANGWB_GRAMMAR_CACHE=off`
// disables it; the default is `$XDG_CACHE_HOME/langwb/grammars` or
// `~/.cache/langwb/grammars`.
uint64_t fnv1a(std::string_view s, uint64_t h = 1469598103934665603ULL) {
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  return h;
}

const std::string &grammar_cache_dir() {
  static const std::string dir = [] {
    std::string d;
    if (const char *e = std::getenv("LANGWB_GRAMMAR_CACHE")) {
      if (std::strcmp(e, "off") == 0 || !*e) return std::string();
      d = e;
    } else if (const char *x = std::getenv("XDG_CACHE_HOME"); x && *x) {
      d = std::string(x) + "/langwb/grammars";
    } else if (const char *home = std::getenv("HOME"); home && *home) {
      d = std::string(home) + "/.cache/langwb/grammars";
    } else {
      return std::string();
    }
    // mkdir -p
    for (size_t i = 1; i <= d.size(); ++i) {
      if (i == d.size() || d[i] == '/') ::mkdir(d.substr(0, i).c_str(), 0755);
    }
    struct stat st;
    if (::stat(d.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return std::string();
    return d;
  }();
  return dir;
}

// The cache file's key: the binary, then the grammar text.
constexpr std::string_view kKeyHeader = "langwb-grammar-tables 2\n";
std::string table_key(const std::string &grammar) {
  return std::string(kKeyHeader) + disk_cache::binary_identity() + "\n" + grammar;
}

// Named by the grammar alone: a rebuilt `langwb` overwrites its tables for
// the same grammar rather than adding a file.
std::string table_path(const std::string &key) {
  std::string_view grammar = key;
  grammar.remove_prefix(kKeyHeader.size() + disk_cache::binary_identity().size() + 1);
  char name[32];
  std::snprintf(name, sizeof name, "/%016llx.dpt", static_cast<unsigned long long>(fnv1a(grammar)));
  return grammar_cache_dir() + name;
}

// The tables for `key`, or empty.
std::string read_cached_tables(const std::string &key) {
  if (grammar_cache_dir().empty() || disk_cache::binary_identity().empty()) return {};
  FILE *f = std::fopen(table_path(key).c_str(), "rb");
  if (!f) return {};
  std::string data;
  char buf[1 << 16];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) data.append(buf, n);
  std::fclose(f);
  // [key length (8 bytes)][key][fnv1a checksum (8 bytes)][tables]
  if (data.size() < 16) return {};
  uint64_t klen = 0;
  std::memcpy(&klen, data.data(), 8);
  if (klen > data.size() - 16 || data.compare(8, static_cast<size_t>(klen), key) != 0) return {};
  const size_t csum_off = 8 + static_cast<size_t>(klen);
  uint64_t stored_csum = 0;
  std::memcpy(&stored_csum, data.data() + csum_off, 8);
  std::string_view payload(data.data() + csum_off + 8, data.size() - (csum_off + 8));
  if (payload.empty() || fnv1a(payload) != stored_csum) return {};
  disk_cache::touch(table_path(key));
  return std::string(payload);
}

void write_cached_tables(const std::string &key, const unsigned char *tables, unsigned int len) {
  if (grammar_cache_dir().empty() || disk_cache::binary_identity().empty()) return;
  std::string path = table_path(key);
  std::string tmp = path + ".tmp." + std::to_string(::getpid());
  FILE *f = std::fopen(tmp.c_str(), "wb");
  if (!f) return;
  uint64_t klen = key.size();
  uint64_t csum = fnv1a(std::string_view(reinterpret_cast<const char *>(tables), len));
  bool ok = std::fwrite(&klen, 8, 1, f) == 1 &&
            std::fwrite(key.data(), 1, key.size(), f) == key.size() &&
            std::fwrite(&csum, 8, 1, f) == 1 &&
            std::fwrite(tables, 1, len, f) == len;
  ok = (std::fclose(f) == 0) && ok;
  if (!ok || std::rename(tmp.c_str(), path.c_str()) != 0) std::remove(tmp.c_str());
  disk_cache::prune_once(grammar_cache_dir());
}
// Pure-POD wrapper around DParser table generation so no C++ objects with
// non-trivial destructors are live between setjmp and a d_fail longjmp.
bool build_dparser_tables_c(char *grammar_data, unsigned char **out_buf, unsigned int *out_len,
                            std::string *err_out) {
  *out_buf = nullptr;
  *out_len = 0;
  jmp_buf jb;
  DParserHandlerScope handlers(&jb, err_out);
  if (setjmp(jb) != 0) {
    if (err_out && err_out->empty()) *err_out = "grammar compilation failed";
    return false;
  }
  char gram_name[] = "-";
  Grammar *g = new_D_Grammar(gram_name);
  g->set_op_priority_from_rule = 1;
  g->right_recursive_BNF = 0;
  g->states_for_whitespace = 1;
  g->states_for_all_nterms = 1;  // allow parsing starting at any non-terminal
  g->tokenizer = 0;
  g->longest_match = 0;
  g->save_parse_tree = 1;
  g->scanner_blocks = 4;
  g->scanner_block_size = 0;
  std::strcpy(g->grammar_ident, "gram");
  g->write_pathname = gram_name;

  mkdparse_from_string(g, grammar_data);

  // Assign a distinct rule-index action_index to every non-internal rule so
  // DParser's find_same_reductions() never merges distinct rules of the same
  // production and d_get_production(pn) always recovers the exact rule index.
  for (unsigned int i = 0; i < g->productions.n; ++i) {
    Production *p = g->productions.v[i];
    if (p->internal || p->regex) continue;
    for (unsigned int j = 0; j < p->rules.n; ++j) {
      Rule *r = p->rules.v[j];
      if (r->action_index < 0) {
        r->action_index = p->index * D_RULE_INDEX_SCALE + static_cast<int>(j) + D_RULE_INDEX_BASE;
      }
    }
  }

  int rc = write_binary_tables_to_string(g, out_buf, out_len);
  free_D_Grammar(g);
  return rc >= 0 && *out_buf != nullptr;
}
}  // namespace

bool DynamicGrammar::load_tables(unsigned char *buf, unsigned int buf_len) {
  // With reserved words, every rule reduction is checked by `reject_reserved`
  // (DParser calls a rule's speculative code on each reduction).
  jmp_buf jb;
  std::string err;
  DParserHandlerScope handlers(&jb, &err);
  D_ReductionCode spec_code = reserved_.empty() ? nullptr : reject_reserved;
  if (setjmp(jb) != 0) {
    if (tables_) {
      free_BinaryTables(tables_);
      tables_ = nullptr;
    }
    if (last_error_.empty() && !err.empty()) last_error_ = err;
    return false;
  }
  tables_ = read_binary_tables_from_string(buf, buf_len, spec_code, nullptr);
  return tables_ != nullptr && tables_->parser_tables_gram != nullptr;
}

bool DynamicGrammar::compile_tables(std::string &copy) {
  const std::string key = table_key(copy);
  if (std::string cached = read_cached_tables(key); !cached.empty()) {
    if (load_tables(reinterpret_cast<unsigned char *>(cached.data()),
                    static_cast<unsigned int>(cached.size()))) {
      return true;
    }
    // Corrupt or incompatible cache entry: clear error and rebuild from scratch.
    last_error_.clear();
    if (tables_) {
      free_BinaryTables(tables_);
      tables_ = nullptr;
    }
  }

  unsigned char *buf = nullptr;
  unsigned int buf_len = 0;
  if (!build_dparser_tables_c(copy.data(), &buf, &buf_len, &last_error_)) {
    if (buf) FREE(buf);
    return false;
  }
  write_cached_tables(key, buf, buf_len);
  bool ok = load_tables(buf, buf_len);
  FREE(buf);
  return ok;
}

void DynamicGrammar::set_rule_meta(std::string prod_name, int rule_index, CoreRuleMeta meta) {
  if (rule_index < 0) return;
  auto &vec = rule_meta_[std::move(prod_name)];
  if (static_cast<size_t>(rule_index) >= vec.size()) {
    vec.resize(static_cast<size_t>(rule_index) + 1);
  }
  vec[static_cast<size_t>(rule_index)] = meta;
}

void DynamicGrammar::set_rule_text(std::string prod_name, int rule_index, std::string text) {
  if (rule_index < 0) return;
  auto &vec = rule_text_[std::move(prod_name)];
  if (static_cast<size_t>(rule_index) >= vec.size()) vec.resize(static_cast<size_t>(rule_index) + 1);
  vec[static_cast<size_t>(rule_index)] = std::move(text);
}

std::string DynamicGrammar::rule_text(std::string_view prod_name, int rule_index) const {
  auto it = rule_text_.find(prod_name);
  if (rule_index < 0 || it == rule_text_.end() || static_cast<size_t>(rule_index) >= it->second.size()) return {};
  return it->second[static_cast<size_t>(rule_index)];
}

CoreRuleMeta DynamicGrammar::lookup_rule_meta(std::string_view prod_name, int rule_index) const {
  if (rule_index < 0) return {};
  auto it = rule_meta_.find(prod_name);
  if (it == rule_meta_.end() || static_cast<size_t>(rule_index) >= it->second.size()) {
    return {};
  }
  return it->second[static_cast<size_t>(rule_index)];
}

static void quiet_syntax_error(struct D_Parser *) {}

namespace {
// Extra explanation for common misplaced forms, keyed on the word before the
// error position. `import` is a top-level declaration (`import "m.ml";`), so in
// an expression it is a bare identifier followed by a string: a syntax error.
const char *syntax_error_hint(std::string_view src, const char *err_pos) {
  if (!err_pos || err_pos < src.data() || err_pos > src.data() + src.size()) return "";
  size_t i = static_cast<size_t>(err_pos - src.data());
  while (i > 0 && std::isspace(static_cast<unsigned char>(src[i - 1]))) --i;
  size_t end = i;
  while (i > 0 && (std::isalnum(static_cast<unsigned char>(src[i - 1])) || src[i - 1] == '_')) --i;
  if (end - i == 6 && src.substr(i, 6) == "import") {
    return " ('import' is only allowed at the top level of a file, written as "
           "'import \"path\";')";
  }
  return "";
}
}  // namespace

std::string DynamicGrammar::syntax_error_suffix(std::string_view src, const char *err_pos) const {
  return syntax_error_hint(src, err_pos);
}

namespace {

// The first reserved word matched by a regex terminal in `pn`'s tree.
D_ParseNode *first_reserved_terminal(const DynamicGrammar *gram, const D_ParserTables *t,
                                     D_ParseNode *pn) {
  if (!pn || pn->symbol < 0 || static_cast<unsigned>(pn->symbol) >= t->nsymbols) return nullptr;
  if (t->symbols[pn->symbol].kind == D_SYMBOL_REGEX) {
    const char *name = t->symbols[pn->symbol].name;
    if (name && std::strncmp(name, "[^", 2) == 0) return nullptr;  // see is_reserved_match
    const char *s = pn->start_loc.s;
    if (s && pn->end && pn->end > s &&
        gram->is_reserved(std::string_view(s, static_cast<size_t>(pn->end - s)))) {
      return pn;
    }
    return nullptr;
  }
  int n = d_get_number_of_children(pn);
  for (int i = 0; i < n; ++i) {
    if (D_ParseNode *r = first_reserved_terminal(gram, t, d_get_child(pn, i))) return r;
  }
  return nullptr;
}

}  // namespace

bool DynamicGrammar::blame_reserved(std::string_view src, int start_state, bool partial,
                                    const char *err_pos, int *line, int *col,
                                    std::string *word) const {
  if (reserved_.empty()) return false;
  ParseAmbState st{this, tables_->parser_tables_gram, {}};
  st.ignore_reserved = true;
  D_Parser *p = new_D_Parser(tables_->parser_tables_gram, 0);
  p->save_parse_tree = 1;
  p->partial_parses = partial ? 1 : 0;
  p->error_recovery = 0;
  p->initial_globals = &st;
  p->ambiguity_fn = wb_ambiguity_fn;
  p->syntax_error_fn = quiet_syntax_error;
  if (start_state >= 0) p->start_state = start_state;
  static char kEmptyBuf[1] = {'\0'};
  char *buf = src.empty() ? kEmptyBuf : const_cast<char *>(src.data());
  D_ParseNode *pn = dparse(p, buf, static_cast<int>(src.size()));
  bool blamed = false;
  // The parse must get past where the reserved parse failed: otherwise the
  // failure is not the reserved word's.
  if (pn && p->syntax_errors == 0 && (!partial || (pn->end && pn->end >= err_pos))) {
    if (D_ParseNode *r = first_reserved_terminal(this, tables_->parser_tables_gram, pn)) {
      *line = r->start_loc.line;
      *col = r->start_loc.col;
      *word = std::string(r->start_loc.s, static_cast<size_t>(r->end - r->start_loc.s));
      blamed = true;
    }
  }
  if (pn) free_D_ParseNode(p, pn);
  free_D_Parser(p);
  return blamed;
}

namespace {

ReservedWordNote g_reserved_word_note = nullptr;
int g_language_parse_depth = 0;

// `syntax error<suffix>`, with the reserved-word note when `word` (the
// reserved word blamed, or "") has one.
void emit_syntax_error(diag::SourceRange at, const std::string &suffix, const std::string &word) {
  std::string note = (!word.empty() && g_reserved_word_note && g_language_parse_depth > 0)
                         ? g_reserved_word_note(word)
                         : "";
  diag::Builder b(diag::Severity::Error, "syntax", at);
  b.printf("syntax error%s", suffix.c_str());
  if (!note.empty()) b.note(at, note);
}

}  // namespace

void set_reserved_word_note(ReservedWordNote fn) { g_reserved_word_note = fn; }
ScopedLanguageParse::ScopedLanguageParse() { ++g_language_parse_depth; }
ScopedLanguageParse::~ScopedLanguageParse() { --g_language_parse_depth; }

CstNode *DynamicGrammar::parse(std::string_view input, std::string_view start_symbol,
                               bool quiet, int line_offset, int col_offset) const {
  if (!tables_ || !tables_->parser_tables_gram) return nullptr;

  ParseAmbState amb_state{this, tables_->parser_tables_gram, {}};
  D_Parser *p = new_D_Parser(tables_->parser_tables_gram, 0);
  p->save_parse_tree = 1;
  p->error_recovery = 0;
  p->initial_globals = &amb_state;
  p->ambiguity_fn = wb_ambiguity_fn;
  if (g_parse_choices) p->disambiguation_fn = wb_disambiguation_fn;
  p->syntax_error_fn = quiet_syntax_error;
  if (!start_symbol.empty()) {
    int st = find_start_state(tables_->parser_tables_gram, start_symbol);
    if (st < 0) {
      free_D_Parser(p);
      return nullptr;
    }
    p->start_state = st;
  }

  static char kEmptyBuf[1] = {'\0'};
  char *buf = input.empty() ? kEmptyBuf : const_cast<char *>(input.data());
  D_ParseNode *pn = dparse(p, buf, static_cast<int>(input.size()));
  CstNode *root = nullptr;
  if (pn && p->syntax_errors == 0) {
    root = build_cst(this, tables_->parser_tables_gram, pn, &amb_state);
  } else if (!quiet) {
    int line = p->loc.line, col = p->loc.col;
    std::string suffix = syntax_error_suffix(input, p->loc.s);
    std::string word;
    int bl = 0, bc = 0;
    const char *err_pos = p->loc.s;
    if (blame_reserved(input, p->start_state, false, err_pos, &bl, &bc, &word)) {
      // The input parses when the word is read as an identifier.
      line = bl;
      col = bc;
      suffix = ": '" + word + "' is a reserved keyword";
    }
    int err_line = line + line_offset;
    int err_col = (line == 1) ? (col + col_offset) : col;
    emit_syntax_error(diag::SourceRange{nullptr, err_line, err_col}, suffix, word);
  }
  if (pn) free_D_ParseNode(p, pn);
  free_D_Parser(p);
  return root;
}

CstNode *DynamicGrammar::parse_prefix(std::string_view input, size_t *out_consumed,
                                      std::string_view start_symbol, bool quiet,
                                      int line_offset, int col_offset) const {
  if (!tables_ || !tables_->parser_tables_gram) return nullptr;

  ParseAmbState amb_state{this, tables_->parser_tables_gram, {}};
  D_Parser *p = new_D_Parser(tables_->parser_tables_gram, 0);
  p->save_parse_tree = 1;
  p->partial_parses = 1;
  p->error_recovery = 0;
  p->initial_globals = &amb_state;
  p->ambiguity_fn = wb_ambiguity_fn;
  if (g_parse_choices) p->disambiguation_fn = wb_disambiguation_fn;
  p->syntax_error_fn = quiet_syntax_error;
  if (!start_symbol.empty()) {
    int st = find_start_state(tables_->parser_tables_gram, start_symbol);
    if (st < 0) {
      free_D_Parser(p);
      return nullptr;
    }
    p->start_state = st;
  }

  static char kEmptyBuf[1] = {'\0'};
  char *buf = input.empty() ? kEmptyBuf : const_cast<char *>(input.data());
  D_ParseNode *pn = dparse(p, buf, static_cast<int>(input.size()));
  CstNode *root = nullptr;
  if (pn && p->syntax_errors == 0 && pn->end && pn->end >= buf) {
    if (out_consumed) *out_consumed = static_cast<size_t>(pn->end - buf);
    root = build_cst(this, tables_->parser_tables_gram, pn, &amb_state);
  } else if (!quiet) {
    int line = p->loc.line, col = p->loc.col;
    std::string suffix = syntax_error_suffix(input, p->loc.s);
    std::string word;
    int bl = 0, bc = 0;
    const char *err_pos = p->loc.s;
    if (blame_reserved(input, p->start_state, true, err_pos, &bl, &bc, &word)) {
      // The input parses when the word is read as an identifier.
      line = bl;
      col = bc;
      suffix = ": '" + word + "' is a reserved keyword";
    }
    int err_line = line + line_offset;
    int err_col = (line == 1) ? (col + col_offset) : col;
    emit_syntax_error(diag::SourceRange{nullptr, err_line, err_col}, suffix, word);
  }
  if (pn) free_D_ParseNode(p, pn);
  free_D_Parser(p);
  return root;
}

bool DynamicGrammar::parse_check(std::string_view input) const {
  return parse(input, {}, /*quiet=*/true) != nullptr;
}

bool DynamicGrammar::has_start_symbol(std::string_view sym) const {
  return tables_ && tables_->parser_tables_gram &&
         find_start_state(tables_->parser_tables_gram, sym) >= 0;
}

ScopedParseChoices::ScopedParseChoices() : prev_(g_parse_choices) { g_parse_choices = this; }
ScopedParseChoices::~ScopedParseChoices() { g_parse_choices = prev_; }
void ScopedParseChoices::clear() {
  choices.clear();
  seen_.clear();
}
void ScopedParseChoices::add(ParseChoice c) {
  std::string key = c.kind + "|" + c.child + "|" + c.kept + "#" + std::to_string(c.kept_index) + "|" + c.dropped + "#" +
                    std::to_string(c.dropped_index) + "|" + std::to_string(c.line) + ":" + std::to_string(c.col) +
                    "-" + std::to_string(c.end_line) + ":" + std::to_string(c.end_col);
  if (seen_.insert(key).second) choices.push_back(std::move(c));
}

}  // namespace langwb::parse
