#include "ifa_bridge/bridge.h"
#include "ifa_bridge/meta_abi.h"
#include "parse/disk_cache.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <charconv>
#include <csetjmp>
#include <chrono>
#include <map>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "llvm.h"
#include "llvm_internal.h"
#include "codegen_common.h"
#include "fa_internal.h"
#include "html.h"
#include "inline.h"

namespace {

// Pipe write-end shared across fork() by llvm_jit_execute, or direct in-process
// result slot used by llvm_jit_execute_in_process (Phase-1 macros).
int g_jit_result_fd = -1;
bool g_in_process_mode = false;
bool g_in_process_has_result = false;
int64_t g_in_process_result = 0;

}  // namespace

extern "C" void _CG_wb_set_emit_sink(void (*fn)(const char *, size_t));
// Step 19: a program of a language with no collector, run by the JIT (in a
// child of langwb's process), allocates with calloc (langwb_rt.c).
extern "C" int _CG_wb_no_collector;
extern "C" void (*_CG_wb_fail_hook)(const char *msg);
namespace {
// The compile-time run under way, for a failure in it (`head([])`, a `match`
// no arm takes) to come back to: only the macro's own code and the runtime's
// C lie between.
std::jmp_buf *g_compile_time_jb = nullptr;
void compile_time_failed(const char *msg) {
  langwb::ifa_bridge::report_compile_time_failure(msg);
  std::longjmp(*g_compile_time_jb, 1);
}
// Runs `call`, compile-time code, in this process; 1 if it failed.
template <class F>
int run_compile_time(F &&call) {
  std::jmp_buf jb;
  std::jmp_buf *const saved_jb = g_compile_time_jb;
  auto *const saved_hook = _CG_wb_fail_hook;
  g_compile_time_jb = &jb;
  _CG_wb_fail_hook = compile_time_failed;
  volatile int status = 1;
  if (setjmp(jb) == 0) status = call();
  g_compile_time_jb = saved_jb;
  _CG_wb_fail_hook = saved_hook;
  return status;
}

struct ProgramMemory {
  int saved;
  // (A program run by the JIT, in a child, stops as a program does.)
  void (*saved_hook)(const char *) = std::exchange(_CG_wb_fail_hook, nullptr);
  explicit ProgramMemory(const langwb::ifa_bridge::PrimRegistry *prims) : saved(_CG_wb_no_collector) {
    _CG_wb_no_collector = prims && prims->no_collector() ? 1 : 0;
  }
  ~ProgramMemory() {
    _CG_wb_no_collector = saved;
    _CG_wb_fail_hook = saved_hook;
  }
};
}  // namespace

static bool write_all_fd(int fd, const void *data, size_t len) {
  const char *p = static_cast<const char *>(data);
  size_t left = len;
  while (left > 0) {
    ssize_t n = ::write(fd, p, left);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    p += n;
    left -= static_cast<size_t>(n);
  }
  return true;
}

static bool read_exact_fd(int fd, void *data, size_t len) {
  char *p = static_cast<char *>(data);
  size_t left = len;
  while (left > 0) {
    ssize_t n = ::read(fd, p, left);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    p += n;
    left -= static_cast<size_t>(n);
  }
  return true;
}

// Unlinked temporary file for forked JIT output: unlike a pipe, writes of
// arbitrary size never block while the parent waits for child exit.
static int make_unlinked_temp_fd() {
  const char *dir = std::getenv("TMPDIR");
  if (!dir || !*dir) dir = "/tmp";
  std::string tmpl = std::string(dir) + "/langwb_jit_XXXXXX";
  int fd = ::mkstemp(tmpl.data());
  if (fd >= 0) ::unlink(tmpl.c_str());
  return fd;
}

extern "C" void _CG_wb_result(int64_t value) {
  if (g_in_process_mode) {
    g_in_process_result = value;
    g_in_process_has_result = true;
    return;
  }
  if (g_jit_result_fd >= 0) {
    (void)write_all_fd(g_jit_result_fd, &value, sizeof(value));
  }
}

// A JIT run that did not return a value: say how the program ended (a
// crash under the JIT was only "evaluation failed").
static void report_program_end(int status) {
  if (status > 128) {
    int sig = status - 128;
    const char *name = ::strsignal(sig);
    langwb::diag::emitf(langwb::diag::Severity::Error, "run", langwb::diag::SourceRange{}, "the program was killed by signal %d (%s)\n", sig,
                name ? name : "unknown");
  } else if (status != 0) {
    langwb::diag::emitf(langwb::diag::Severity::Error, "run", langwb::diag::SourceRange{}, "the program exited with status %d\n", status);
  }
}

static void jit_emit_sink(const char *data, size_t len) {
  if (g_jit_result_fd >= 0 && data && len > 0) {
    (void)write_all_fd(g_jit_result_fd, data, len);
  }
}

namespace langwb::ifa_bridge {

namespace {

using Env = syntax::BindingEnv<Sym *>;
using ResolveEnv = syntax::BindingEnv<const syntax::SyntaxObj *>;
using NodeSymMap = std::unordered_map<uint64_t, Sym *>;

using RecordFieldMap = std::unordered_map<std::string, std::vector<std::string>>;

struct ResolutionInfo {
  std::unordered_map<uint64_t, const syntax::SyntaxObj *> ref_to_binder;
  std::unordered_map<uint64_t, std::string> prim_calls;
  std::unordered_map<const syntax::SyntaxObj *, int> binder_depth;
  std::unordered_set<const syntax::SyntaxObj *> assigned_binders;
  std::unordered_set<const syntax::SyntaxObj *> shared_binders;  // boxed (below)
  std::unordered_set<const syntax::SyntaxObj *> def_fn_binders;
  // Binders of `const` binding forms (FL-10): assigning to them is an error.
  std::unordered_set<const syntax::SyntaxObj *> const_binders;
  // `for_syntax` helpers, wrapped around a `prim … transfer` body, that call
  // the syntax or analysis API (directly or through another helper): the
  // first such call's name. The transfer body may not call them.
  std::unordered_map<const syntax::SyntaxObj *, std::string> helper_api;

  // A closure copies the variables it captures when it is made. A variable is
  // boxed only when a copy could differ from it: a closure assigns it, or it
  // may be assigned after a closure captured it (MU-23). One assigned only
  // before that stays a plain variable, whose value the analysis knows at each
  // use, where a box's is all it ever holds. `resolve_node` walks the program
  // in the order it is evaluated, and notes both as it goes.
  bool is_boxed(const syntax::SyntaxObj *binder) const {
    return binder && shared_binders.count(binder);
  }
  size_t clock = 0;
  std::unordered_map<const syntax::SyntaxObj *, size_t> bound_at, assigned_at;
  std::unordered_set<const syntax::SyntaxObj *> captured;  // on the way here
  std::vector<const syntax::SyntaxObj *> captures;         // each, in order
  std::vector<bool> captured_first;                        // not captured before it

  void note_bound(const syntax::SyntaxObj *binder) { bound_at[binder] = ++clock; }
  void note_capture(const syntax::SyntaxObj *binder) {
    captured_first.push_back(captured.insert(binder).second);
    captures.push_back(binder);
  }
  void note_assign(const syntax::SyntaxObj *binder, bool in_closure) {
    assigned_binders.insert(binder);
    assigned_at[binder] = last_assign = ++clock;
    if (in_closure || captured.count(binder)) shared_binders.insert(binder);
  }
  // Operands (of an operator, a call, a record, a field's store) are used
  // together, once the last is evaluated. A variable one of them reads and a
  // later one assigns is copied when it is read (`x + { x = 3; x }`, MU-24).
  struct Read {
    uint64_t node_id;
    const syntax::SyntaxObj *binder;
    size_t clock;
  };
  std::vector<Read> reads;
  std::unordered_set<uint64_t> copied_reads;
  size_t last_assign = 0;
  void note_read(const syntax::SyntaxObj *node, const syntax::SyntaxObj *binder) {
    reads.push_back({node->node_id, binder, ++clock});
  }
  struct Operands {
    ResolutionInfo &r;
    size_t reads = r.reads.size(), clock = r.clock;
    explicit Operands(ResolutionInfo &info) : r(info) {}
    ~Operands() {
      if (r.last_assign <= clock) return;
      for (size_t i = reads; i < r.reads.size(); ++i) {
        auto a = r.assigned_at.find(r.reads[i].binder);
        if (a != r.assigned_at.end() && a->second > r.reads[i].clock) r.copied_reads.insert(r.reads[i].node_id);
      }
    }
  };
  // Where evaluation doesn't follow the walk: a loop's next turn follows this
  // one, and a block's definitions are made before its statements. What was
  // captured there (`captures` from `first` to `last`), is bound before
  // `start` and is assigned after it is boxed.
  void share_captured(size_t start, size_t first, size_t last) {
    for (size_t i = first; i < last; ++i) {
      const syntax::SyntaxObj *b = captures[i];
      auto a = assigned_at.find(b);
      if (a == assigned_at.end() || a->second < start) continue;
      auto at = bound_at.find(b);
      if (at == bound_at.end() || at->second < start) shared_binders.insert(b);
    }
  }
};

struct FnLowerInfo {
  Sym *fn_sym = nullptr;
  std::vector<uint64_t> param_node_ids;
};

struct CallLowerInfo {
  uint64_t call_node_id = 0;
  std::vector<uint64_t> arg_node_ids;
};

using FnSymMap = std::unordered_map<uint64_t, FnLowerInfo>;
using CallSymMap = std::unordered_map<Sym *, CallLowerInfo>;

struct CapturedVar {
  std::string name;
  syntax::ScopeSet binder_scopes;
  Sym *outer_sym = nullptr;
};

struct LowerCtx {
  Sym *enclosing_fn = nullptr;
  NodeSymMap *node_syms = nullptr;
  RecordFieldMap *record_fields = nullptr;
  FnSymMap *fn_syms = nullptr;
  CallSymMap *call_syms = nullptr;
  const ResolutionInfo *resolved = nullptr;
  std::unordered_map<Sym *, std::vector<CapturedVar>> rec_self_caps;
  // Number of parameters the USER wrote for each function value (propagated
  // through `let`, `def` and import-alias moves), for the upfront "wrong number
  // of arguments" error. Deliberately not the IF1 closure's arity: captured
  // variables become hidden leading parameters (`lower_lambda`, `per_def_caps`)
  // that are supplied by the closure or appended at the call site after this
  // check, so counting them here would reject every correct call.
  std::unordered_map<Sym *, size_t> fn_arity;
  std::unordered_set<Sym *> boxed_syms;
  const PrimRegistry *prims = nullptr;
  std::unordered_map<std::string, Sym *> adt_variant_syms;
  // Scrutinees already given a `wb_check_adt`: each `match` arm lowers to its
  // own `__wb_is_variant`, but the type check should be reported once per match.
  std::unordered_set<Sym *> adt_checked_scruts;
  int anon_counter = 0;
};

// Step 18 M3: the types a language separates by site (`separate objects of
// T by site;`); their objects are also kept apart per root (a lambda with
// the syntax property `analysis_root`: Own's tasks).
static std::vector<Sym *> g_site_types;
static bool g_last_no_collector = false;
// Step 19 W3: a variant with no fields is one object, a global made once at
// the start of the program (the code below, put before the program's), so
// `Leaf`, `None` and `Nil` allocate nothing where they are used.
static std::unordered_map<Sym *, Sym *> g_nullary_globals;
static Code *g_nullary_init = nullptr;
static Sym *nullary_global(Sym *v_type, const std::string &name) {
  auto it = g_nullary_globals.find(v_type);
  if (it != g_nullary_globals.end()) return it->second;
  Sym *g = new_Sym(("__nullary_" + name).c_str());
  if1_send(if1, &g_nullary_init, 3, 1, sym_primitive, sym_new, v_type, g);
  Sym *sres = new_Sym();
  if1_send(if1, &g_nullary_init, 5, 1, sym_operator, g, sym_setter, if1_make_symbol(if1, "_tag"),
           if1_const(if1, sym_int64, "0"), sres);
  g_nullary_globals[v_type] = g;
  return g;
}
// The program's code, after the nullary variants are made.
static Code *with_nullary_init(Code *code) {
  if (!g_nullary_init) return code;
  Code *all = g_nullary_init;
  g_nullary_init = nullptr;
  if1_gen(if1, &all, code);
  return all;
}
// Whether the language shares unwritten values (`separate written objects;`):
// hover shows sharing then (W6).
static bool g_separate_written = false;
// Step 21: compile-time code asks for integer ranges; and each operator's
// (its token's) node and operands, whose ranges it may ask for.
static bool g_int_ranges = false;
struct RangeOperator { const syntax::SyntaxObj *whole, *lhs, *rhs; };
static std::unordered_map<const syntax::SyntaxObj *, RangeOperator> g_range_operators;
// Whether a lambda node (or the node it is wrapped in) is marked
// `analysis_root` (a language's task).
static bool is_analysis_root(const syntax::SyntaxObj *n) {
  for (int depth = 0; n && depth < 4; ++depth) {
    auto it = n->props.find("analysis_root");
    if (it != n->props.end() && it->second != 0) return true;
    n = n->children.size() == 1 ? n->children[0] : nullptr;
  }
  return false;
}

void init_adt_types(LowerCtx &lctx, const PrimRegistry *prims) {
  lctx.prims = prims;
  g_site_types.clear();
  g_nullary_globals.clear();
  g_nullary_init = nullptr;
  g_separate_written = prims && prims->separate_written();
  g_int_ranges = prims && prims->int_ranges();
  g_range_operators.clear();
  // FT-38: set for every program (one process compiles many).
  fassume_loops_terminate = prims && prims->assume_loops_terminate();
  fint_wraps = true;  // as the manual says (§3)
  // Step 19: generated code allocates through the runtime, which counts by
  // kind and uses the collector or calloc by the program's mode.
  ifa_cg_set_allocator("_CG_wb_alloc", true);
  if (!prims) return;
  for (const AdtDef &adt : prims->adts()) {
    for (const AdtVariant &v : adt.variants) {
      Sym *v_type = new_Sym(v.qualified_name().c_str());
      v_type->type_kind = Type_RECORD;
      v_type->implements.add(sym_object);
      v_type->specializes.add(sym_object);
      make_meta_type(v_type);
      if (v.fields.empty()) {
        Sym *fsym = new_Sym("_tag");
        fsym->in = v_type;
        v_type->has.add(fsym);
      } else {
        for (const std::string &fn : v.fields) {
          Sym *fsym = new_Sym(fn.c_str());
          fsym->in = v_type;
          v_type->has.add(fsym);
        }
      }
      lctx.adt_variant_syms[v.name] = v_type;
      // Step 18 W2: a language that declares `separate written objects;`
      // has IFA keep each variant's written and unwritten objects apart.
      if (prims->separate_written()) ifa_demand_store_separation(v_type);
      // Step 22: `analysis_separate_contents("T")` (Own's `must T`).
      if (separate_contents(v.name)) ifa_demand_content_separation(v_type);
      // Step 18 M3: `separate objects of T by site;` (T a type or a variant).
      if (prims->separate_sites(v.name) || prims->separate_sites(adt.name)) {
        ifa_demand_site_separation(v_type);
        g_site_types.push_back(v_type);
      }
    }
  }
}

void print_origin_suffix(diag::Builder &b, const syntax::SyntaxObj *node) {
  for (diag::Diagnostic &n : syntax::expansion_notes(node)) b.note(std::move(n));
}

// If `name` is a constructor that exists but cannot be named from `scopes`,
// explains why: its module does not export it, or this module does not
// import it (FL-15). Returns "" when `name` is not such a constructor.
std::string private_variant_note(const PrimRegistry *prims, const std::string &name,
                                 const syntax::ScopeSet &scopes) {
  if (!prims) return {};
  for (const AdtDef &adt : prims->adts()) {
    for (const AdtVariant &v : adt.variants) {
      if (v.name != name || v.visible_to(scopes)) continue;
      std::string mod = adt.origin_module.empty()
                            ? std::string("its module")
                            : "module '" + std::filesystem::path(adt.origin_module).filename().string() + "'";
      if (v.export_name.empty()) {
        return "constructor '" + name + "' of type '" + adt.unqualified_name() +
               "' is not exported by " + mod + " (add 'export " + name + ";' or 'export " +
               adt.unqualified_name() + ";' there)";
      }
      return "constructor '" + name + "' of type '" + adt.unqualified_name() +
             "' is not imported here (" + mod + " exports it; import it, or re-export '" +
             v.export_name + "' from each module that imports it on the way here)";
    }
  }
  return {};
}

struct SourceLoc {
  cchar *filename = "<input>";
  int line = 0;
  int col = 0;
};

const syntax::SyntaxObj *find_located_node(const syntax::SyntaxObj *node) {
  if (!node) return nullptr;
  if (node->line > 0 || !node->origin_macro.empty()) return node;
  for (const syntax::SyntaxObj *c : node->children) {
    if (const syntax::SyntaxObj *found = find_located_node(c)) return found;
  }
  return nullptr;
}

SourceLoc extract_source_loc(const syntax::SyntaxObj *node) {
  SourceLoc loc;
  const syntax::SyntaxObj *src = find_located_node(node);
  if (!src) return loc;
  loc.filename = src->file ? src->file : "<input>";
  loc.line = src->line > 0 ? src->line : src->origin_line;
  loc.col = src->line > 0 ? src->col : src->origin_col;
  return loc;
}

WbAST *make_wb_ast(const syntax::SyntaxObj *node, Sym *sym = nullptr) {
  SourceLoc loc = extract_source_loc(node);
  auto *ast = new WbAST();
  ast->filename = loc.filename;
  ast->line_no = loc.line;
  ast->col_no = loc.col;
  ast->sym_ptr = sym;
  ast->node = find_located_node(node);
  return ast;
}

void attach_loc(Code *c, const syntax::SyntaxObj *node, Sym *sym = nullptr) {
  if (!c || !node) return;
  c->ast = make_wb_ast(node, sym);
}

void attach_loc(Sym *s, const syntax::SyntaxObj *node) {
  if (!s || !node) return;
  SourceLoc loc = extract_source_loc(node);
  if (auto *ws = dynamic_cast<WbSymbol *>(s->asymbol)) {
    ws->filename = loc.filename;
    ws->line_no = loc.line;
    ws->col_no = loc.col;
  }
  if (!s->ast) {
    auto *ast = new WbAST();
    ast->filename = loc.filename;
    ast->line_no = loc.line;
    ast->col_no = loc.col;
    ast->sym_ptr = s;
    ast->node = find_located_node(node);
    s->ast = ast;
  }
}

const syntax::SyntaxObj *unwrap_ident_node(const syntax::SyntaxObj *node) {
  while (node && !node->is_terminal && node->children.size() == 1 &&
         (node->core.kind == parse::CoreFormKind::Ident ||
          node->core.kind == parse::CoreFormKind::PassThrough ||
          node->core.kind == parse::CoreFormKind::None)) {
    node = node->children[0];
  }
  return (node && node->is_terminal) ? node : nullptr;
}

const syntax::SyntaxObj *unwrap_lambda_node(const syntax::SyntaxObj *node) {
  while (node) {
    if (node->core.kind == parse::CoreFormKind::Lambda) return node;
    if (node->core.kind == parse::CoreFormKind::Paren && node->core.inner >= 0 &&
        static_cast<size_t>(node->core.inner) < node->children.size()) {
      node = node->children[static_cast<size_t>(node->core.inner)];
      continue;
    }
    if (node->core.kind == parse::CoreFormKind::PassThrough && node->children.size() == 1) {
      node = node->children[0];
      continue;
    }
    break;
  }
  return nullptr;
}

// A float64 literal: an optional `-`, digits, and a fraction (`.` with
// digits on both sides) or an exponent or both, all of it parsed by strtod.
bool datum_is_float(std::string_view text) {
  std::string_view t = text.starts_with('-') ? text.substr(1) : text;
  if (t.empty() || t[0] < '0' || t[0] > '9') return false;
  if (t.find_first_of(".eE") == std::string_view::npos) return false;
  std::string s(text);
  char *end = nullptr;
  errno = 0;
  (void)std::strtod(s.c_str(), &end);
  return end == s.c_str() + s.size() && errno == 0 && s.back() != '.';
}

void collect_call_args(const syntax::SyntaxObj *node,
                       std::vector<const syntax::SyntaxObj *> &out) {
  if (!node) return;
  // `syntax_call`'s argument list (meta_abi.cc): its non-terminal children.
  if (node->symbol == "__call_args") {
    for (const syntax::SyntaxObj *c : node->children) {
      if (!c->is_terminal) out.push_back(c);
    }
    return;
  }
  // An argument is an `expr`, or what a macro put in its place: a node of
  // another production with a core form, or a lone token (Step 17 M1).
  if (node->symbol == "expr" || node->core.kind != parse::CoreFormKind::None ||
      (node->is_terminal && node->text != ",")) {
    out.push_back(node);
    return;
  }
  for (const syntax::SyntaxObj *child : node->children) {
    if (child->is_terminal && child->text == ",") continue;
    collect_call_args(child, out);
  }
}

void collect_params(const syntax::SyntaxObj *node, std::vector<const syntax::SyntaxObj *> &out) {
  if (!node) return;
  if (node->is_terminal) {
    if (node->text != ",") out.push_back(node);
    return;
  }
  for (const syntax::SyntaxObj *child : node->children) {
    collect_params(child, out);
  }
}

void collect_fields(const syntax::SyntaxObj *node,
                    std::vector<std::pair<std::string, const syntax::SyntaxObj *>> &out) {
  if (!node) return;
  if (node->symbol == "field_init" && node->children.size() == 3) {
    out.emplace_back(node->children[0]->text, node->children[2]);
    return;
  }
  for (const syntax::SyntaxObj *child : node->children) {
    if (child->is_terminal && child->text == ",") continue;
    collect_fields(child, out);
  }
}

LowerPhase g_lower_phase = LowerPhase::Program;
// > 0 while resolving a `for_syntax` helper (inlined into every macro, check,
// hook and transfer body as a `for_syntax_def`): a helper may use the syntax
// and analysis API whichever body it is inlined into.
int g_for_syntax_depth = 0;

// The module the code being compiled belongs to (ScopedAnalysisPurpose).
std::optional<std::string> current_defining_module();

bool is_special_callee(std::string_view name) {
  return name == "__wb_is_variant" || name == "__wb_variant_field" || name == "__wb_closure_capture" ||
         name == "__wb_variable_box";
}

// Written by the language: `id` carries one of its language scopes (a
// template a `.lang` macro or hook built), or was written in a `.lang` (a
// macro, check, hook or transfer body).
bool is_language_code(const PrimRegistry *prims, const syntax::SyntaxObj *id) {
  for (uint32_t s : prims->language_scopes()) {
    if (id->scopes.contains(s)) return true;
  }
  if (id->file) return std::string_view(id->file).ends_with(".lang");
  std::optional<std::string> defining = current_defining_module();
  return defining && std::string_view(*defining).ends_with(".lang");
}

// The registered name `id` stands for: in language code a `use primitive`
// alias, then its own registration or alias's target (`equal` -> `wb_eq`),
// then in language code a prefixed name of a workbench primitive.
std::string resolve_language_alias(const PrimRegistry *prims, const syntax::SyntaxObj *id) {
  // An explicit `use primitive <p> as <alias>` wins over any primitive
  // spelled `<alias>` (minilang's `head`): the language asked for it.
  if (!prims->language_aliases().empty() && is_language_code(prims, id)) {
    if (auto it = prims->language_aliases().find(id->text); it != prims->language_aliases().end()) {
      return it->second;
    }
  }
  std::string name(prims->canonical(id->text));
  if (prims->has(name) || is_special_callee(name)) return name;
  if (!prims->language_prefixes().empty() && is_language_code(prims, id)) {
    for (const std::string &p : prims->language_prefixes()) {
      if (id->text.size() <= p.size() || id->text.compare(0, p.size(), p) != 0) continue;
      std::string rest(prims->canonical(std::string_view(id->text).substr(p.size())));
      if (prims->has(rest) || is_special_callee(rest)) return rest;
    }
  }
  return name;
}

// Compiling a macro, check, hook, `for_syntax` helper or transfer body.
bool in_compile_time_body() {
  return g_lower_phase != LowerPhase::Program || g_for_syntax_depth > 0;
}

// Whether program code under `view` can't name `name`. A program's own
// compile-time bodies (the declarations its language allows) see the
// compile-time API whatever the view, as §2.5 says; the phase check decides
// which body may call which. `grammar_add_rule` also needs `grammar` among
// the allowed declarations.
bool hidden_from_program(const PrimRegistry *prims, const ModuleView *view,
                         const std::string &name) {
  const PrimitiveHandler *h = prims->find(prims->canonical(name));
  bool api = h && h->phase != PrimPhase::Any;
  if (api && prims->canonical(name) == "grammar_add_rule" && !view->allows_grammar) return true;
  if (api && in_compile_time_body()) return false;
  return view->hides(name);
}

// The name `id` (lexically unbound) stands for among the language's and the
// workbench's: language code sees them all (and its `use primitive`
// aliases); program code sees its module's view (Step 15 M2), with a
// provided name mapped to the language's. "" when the view hides it.
std::string fallback_name(const PrimRegistry *prims, const syntax::SyntaxObj *id) {
  if (!prims) return id->text;
  if (prims->internal_source_name(id->text) &&
      !id->scopes.contains(syntax::kWorkbenchInternalScope)) {
    return {};
  }
  if (is_language_code(prims, id)) return resolve_language_alias(prims, id);
  const ModuleView *view = prims->view_for(id->scopes);
  if (!view) return std::string(prims->canonical(id->text));
  if (auto it = view->provided.find(id->text); it != view->provided.end()) {
    return std::string(prims->canonical(it->second));
  }
  if (hidden_from_program(prims, view, id->text)) return {};
  return std::string(prims->canonical(id->text));
}

size_t edit_distance(std::string_view a, std::string_view b) {
  std::vector<size_t> row(b.size() + 1);
  for (size_t j = 0; j <= b.size(); ++j) row[j] = j;
  for (size_t i = 1; i <= a.size(); ++i) {
    size_t prev = row[0];
    row[0] = i;
    for (size_t j = 1; j <= b.size(); ++j) {
      size_t cur = row[j];
      row[j] = std::min({row[j] + 1, row[j - 1] + 1, prev + (a[i - 1] == b[j - 1] ? 0 : 1)});
      prev = cur;
    }
  }
  return row[b.size()];
}

// A close match for the unbound `id` among the names it can see (its
// lexical bindings, and the language's and workbench's names its module's
// view shows), or "". Never a hidden name (§2.3).
std::string suggest_name(const PrimRegistry *prims, const ResolveEnv &env,
                         const syntax::SyntaxObj *id) {
  const std::string &want = id->text;
  size_t limit = want.size() <= 4 ? 1 : 2;
  std::string best;
  size_t best_d = limit + 1;
  auto consider = [&](const std::string &name) {
    if (name == want || name.empty() || name[0] == '_' || name.rfind("wb_", 0) == 0) return;
    size_t d = edit_distance(want, name);
    if (d < best_d || (d == best_d && name < best)) {
      best = name;
      best_d = d;
    }
  };
  env.for_each_visible(id->scopes, consider);
  if (prims) {
    bool language = is_language_code(prims, id);
    const ModuleView *view = language ? nullptr : prims->view_for(id->scopes);
    auto visible = [&](const std::string &n) { return !view || !hidden_from_program(prims, view, n); };
    for (const std::string &n : prims->names()) {
      if (!prims->renamed_to(n) && visible(n)) consider(n);
    }
    for (const AdtDef &adt : prims->adts()) {
      for (const AdtVariant &v : adt.variants) {
        if (v.visible_to(id->scopes) && visible(v.name)) consider(v.name);
      }
    }
    if (view) {
      for (const auto &[n, _] : view->provided) consider(n);
    }
    for (const char *lit : {"true", "false"}) {
      if (visible(lit)) consider(lit);
    }
  }
  return best_d <= limit ? best : std::string();
}

// The name `id`'s code knows the workbench primitive `target` by: `target`
// itself in language code or where nothing is hidden, else the name its
// module's view provides it under (`str_len` for `string_length`), or "" when
// the view hides it (§9.2: an error never names a hidden name).
std::string visible_name_for(const PrimRegistry *prims, const syntax::SyntaxObj *id,
                             const std::string &target) {
  if (is_language_code(prims, id)) return target;
  const ModuleView *view = prims->view_for(id->scopes);
  if (!view) return target;
  std::string_view want = prims->canonical(target);
  std::string best;
  for (const auto &[name, to] : view->provided) {
    if (prims->canonical(to) != want) continue;
    if (name == target) return name;
    if (best.empty() || name < best) best = name;
  }
  if (!best.empty()) return best;
  return hidden_from_program(prims, view, target) ? std::string() : target;
}

// The binders of `let`s that ended at a `;` in the sequences being resolved
// (FO-27): `let x = e in a; b` binds `x` in `a` only.
std::vector<const syntax::SyntaxObj *> g_ended_lets;

void report_unbound(const PrimRegistry *prims, const ResolveEnv &env, const syntax::SyntaxObj *id) {
  diag::Builder b(diag::Severity::Error, "resolve", syntax::range_of(id));
  b.printf("unbound identifier '%s'", id->text.c_str());
  print_origin_suffix(b, id);
  for (auto it = g_ended_lets.rbegin(); it != g_ended_lets.rend(); ++it) {
    if ((*it)->text != id->text) continue;
    b.note(syntax::range_of(*it),
           "'" + id->text + "' is bound here, but a 'let ... in' body ends at the first ';': "
           "brace it ('let " + id->text + " = ... in { ...; ... }') to go on using '" + id->text + "'");
    return;
  }
  // A retired name (`stx_child`) or an internal spelling (`wb_eq`): name what
  // replaced it, as this code can write it.
  const std::string *now = prims ? prims->renamed_to(id->text) : nullptr;
  const std::string *src = prims && !now ? prims->internal_source_name(id->text) : nullptr;
  std::string shown = now ? visible_name_for(prims, id, *now)
                      : src ? visible_name_for(prims, id, *src)
                            : std::string();
  if (now && shown == *now) {
    b.note(syntax::range_of(id), "'" + id->text + "' was renamed '" + *now + "'");
  } else if (src && shown == *src) {
    b.note(syntax::range_of(id),
           "'" + id->text + "' is the workbench's internal name; write '" + *src + "'");
  } else if (!shown.empty()) {
    b.note(syntax::range_of(id), "did you mean '" + shown + "'?");
  } else if (const ModuleView *view =
                 prims && !is_language_code(prims, id) ? prims->view_for(id->scopes) : nullptr;
             view && !view->allows_grammar && id->text == "grammar_add_rule") {
    b.note(syntax::range_of(id),
           "'grammar_add_rule' needs 'grammar' in the language's 'allow declarations'");
  } else if (std::string s = suggest_name(prims, env, id); !s.empty()) {
    b.note(syntax::range_of(id), "did you mean '" + s + "'?");
  }
}

// The registered name a call to `id` (unbound lexically) names: an alias's
// target, or its own text; "" when `id` can't name one. A name Step 15
// retired (`stx_child`) is no longer registered, so it is unbound.
std::string callee_name(const PrimRegistry *prims, const syntax::SyntaxObj *id) {
  if (!prims) return id->text;
  return fallback_name(prims, id);
}

// While resolving a helper wrapped around a transfer body: the first syntax
// or analysis function it calls ("" for none).
std::string g_helper_api;

// Marks the right-hand side of a `for_syntax_def` (a helper, in the block of
// them wrapped around each body; Step 14 B3) as a helper's.
struct ForSyntaxHelper {
  bool on;
  std::string saved_api;
  explicit ForSyntaxHelper(const syntax::SyntaxObj *def_node)
      : on(def_node->symbol == "for_syntax_def") {
    if (on) {
      ++g_for_syntax_depth;
      saved_api = std::move(g_helper_api);
      g_helper_api.clear();
    }
  }
  // The syntax or analysis function the helper calls, in a transfer body.
  std::string api_use() const {
    return on && g_lower_phase == LowerPhase::Transfer ? g_helper_api : std::string();
  }
  ~ForSyntaxHelper() {
    if (on) {
      --g_for_syntax_depth;
      g_helper_api = std::move(saved_api);
    }
  }
};

// The error for calling `name` (of `phase`) where it can't run, or "".
std::string misplaced_prim_message(const std::string &name, PrimPhase phase) {
  bool helper = g_for_syntax_depth > 0;
  LowerPhase at = g_lower_phase;
  switch (phase) {
    case PrimPhase::Any:
      return {};
    case PrimPhase::Syntax:
      if (helper || at == LowerPhase::SyntaxStage || at == LowerPhase::AnalysisStage) return {};
      break;
    case PrimPhase::Analysis:
      if (helper || at == LowerPhase::AnalysisStage) return {};
      if (at == LowerPhase::SyntaxStage) {
        return "'" + name + "' reads analysis results: call it in an analysis_macro, "
               "analysis_form_macro or check body (a syntax macro or hook runs before analysis)";
      }
      return "'" + name + "' is a compile-time function: call it in an analysis_macro, "
             "analysis_form_macro or check body";
    case PrimPhase::Transfer:
      if (at == LowerPhase::Transfer) return {};
      return "'" + name + "' is a transfer function: call it in a 'prim ... transfer' body";
  }
  return "'" + name + "' is a compile-time function: call it in a macro, check, hook or "
         "for_syntax body";
}

bool resolve_node(const syntax::SyntaxObj *node, const ResolveEnv &env, const PrimRegistry *prims,
                  ResolutionInfo &out, int lambda_depth = 0) {
  if (!node) return false;
  using parse::CoreFormKind;

  auto bad_core_role = [&](const std::string &detail) -> bool {
    {
      diag::Builder b(diag::Severity::Error, "lower", syntax::range_of(node));
      b.printf("invalid core(%s) annotation on '%s': %s", parse::core_form_name(node->core.kind), node->symbol.c_str(), detail.c_str());
      print_origin_suffix(b, node);
    }
    return false;
  };

  auto valid_idx = [&](int8_t idx) -> bool {
    return idx >= 0 && static_cast<size_t>(idx) < node->children.size();
  };

  // False (reported) when a transfer body refers to a helper that reads a
  // macro's syntax or analysis, which a transfer function doesn't have.
  auto note_ref = [&](const syntax::SyntaxObj *binder, const syntax::SyntaxObj *at) -> bool {
    auto it = out.binder_depth.find(binder);
    if (it != out.binder_depth.end() && it->second < lambda_depth) {
      out.note_capture(binder);
    }
    auto h = out.helper_api.find(binder);
    if (h == out.helper_api.end() || g_lower_phase != LowerPhase::Transfer) return true;
    if (g_for_syntax_depth > 0) {
      if (g_helper_api.empty()) g_helper_api = h->second;
      return true;
    }
    diag::Builder b(diag::Severity::Error, "phase", syntax::range_of(at));
    b.printf("'%s' calls '%s', which a 'prim ... transfer' body can't use: it reads a macro's "
             "syntax or analysis", binder->text.c_str(), h->second.c_str());
    print_origin_suffix(b, at);
    return false;
  };

  switch (node->core.kind) {
    case CoreFormKind::PassThrough:
      if (node->children.size() == 1) {
        return resolve_node(node->children[0], env, prims, out, lambda_depth);
      }
      // FO-12: tokens are children too; the usual fix is `paren`.
      return bad_core_role("expected 1 child (tokens count), found " + std::to_string(node->children.size()) +
                           "; for one element among tokens write core(paren, inner=N), N its position");

    case CoreFormKind::Paren:
      if (valid_idx(node->core.inner)) {
        return resolve_node(node->children[static_cast<size_t>(node->core.inner)], env, prims, out,
                            lambda_depth);
      }
      return bad_core_role("missing or out-of-range 'inner' role");

    case CoreFormKind::Datum: {
      // A datum is an int64 or a float64 literal (datum_is_float); any
      // other text (a grammar rule `'true' core(datum)`) would silently
      // lower to 0.
      const syntax::SyntaxObj *t =
          (!node->is_terminal && node->children.size() == 1) ? node->children[0] : node;
      std::string_view text = t->text;
      bool ok = datum_is_float(text);
      bool all_digits = false;
      if (!ok) {
        std::string_view digits = text.starts_with('-') ? text.substr(1) : text;
        ok = all_digits = !digits.empty() && std::all_of(digits.begin(), digits.end(), [](char ch) {
          return ch >= '0' && ch <= '9';
        });
        int64_t value = 0;
        if (ok) {
          auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
          ok = ec == std::errc() && ptr == text.data() + text.size();
        }
      }
      if (!ok) {
        diag::Builder b(diag::Severity::Error, "lower", syntax::range_of(node));
        if (all_digits) {
          b.printf("'%s' is not an int64 literal (it is out of range)", t->text.c_str());
        } else {
          b.printf("'%s' is not a number literal (a datum must be one)", t->text.c_str());
        }
        print_origin_suffix(b, node);
        return false;
      }
      return true;
    }
    case CoreFormKind::String:
      return true;

    case CoreFormKind::Ident: {
      const syntax::SyntaxObj *id = unwrap_ident_node(node);
      if (!id) return bad_core_role("expected identifier leaf");
      if (auto bound = env.resolve(id->text, id->scopes)) {
        out.ref_to_binder[node->node_id] = *bound;
        out.ref_to_binder[id->node_id] = *bound;
        out.note_read(node, *bound);
        return note_ref(*bound, id);
      }
      const std::string name = fallback_name(prims, id);
      if (name == "true" || name == "false") {
        return true;
      }
      if (prims) {
        if (const AdtVariant *v = prims->find_variant(name);
            v && v->visible_to(id->scopes)) {
          if (v->fields.empty()) return true;
          diag::emitf(diag::Severity::Error, "adt", syntax::range_of(id),
                       "constructor '%s' requires %zu argument(s)\n", id->text.c_str(), v->fields.size());
          return false;
        }
      }
      if (std::string note = private_variant_note(prims, id->text, id->scopes); !note.empty()) {
        diag::emitf(diag::Severity::Error, "lower", syntax::range_of(id), "%s\n", note.c_str());
        return false;
      }
      report_unbound(prims, env, id);
      return false;
    }

    case CoreFormKind::BinOp: {
      if (!valid_idx(node->core.lhs) || !valid_idx(node->core.op) || !valid_idx(node->core.rhs)) {
        return bad_core_role("missing or out-of-range 'lhs', 'op', or 'rhs' role");
      }
      ResolutionInfo::Operands operands(out);
      return resolve_node(node->children[static_cast<size_t>(node->core.lhs)], env, prims, out,
                          lambda_depth) &&
             resolve_node(node->children[static_cast<size_t>(node->core.rhs)], env, prims, out,
                          lambda_depth);
    }

    case CoreFormKind::If: {
      if (!valid_idx(node->core.test) || !valid_idx(node->core.then_b) ||
          !valid_idx(node->core.else_b)) {
        return bad_core_role("missing or out-of-range 'test', 'then', or 'else' role");
      }
      if (!resolve_node(node->children[static_cast<size_t>(node->core.test)], env, prims, out,
                        lambda_depth)) {
        return false;
      }
      // The `else` part doesn't follow the `then` part: what only that one
      // captured is not captured in it.
      const size_t first = out.captures.size();
      if (!resolve_node(node->children[static_cast<size_t>(node->core.then_b)], env, prims, out,
                        lambda_depth)) {
        return false;
      }
      const size_t last = out.captures.size();
      std::vector<const syntax::SyntaxObj *> hidden;
      for (size_t i = first; i < last; ++i) {
        if (out.captured_first[i] && out.captured.erase(out.captures[i])) hidden.push_back(out.captures[i]);
      }
      if (!resolve_node(node->children[static_cast<size_t>(node->core.else_b)], env, prims, out,
                        lambda_depth)) {
        return false;
      }
      out.captured.insert(hidden.begin(), hidden.end());
      return true;
    }

    case CoreFormKind::Record: {
      if (!valid_idx(node->core.fields)) {
        return bad_core_role("missing or out-of-range 'fields' role");
      }
      std::vector<std::pair<std::string, const syntax::SyntaxObj *>> fields;
      collect_fields(node->children[static_cast<size_t>(node->core.fields)], fields);
      ResolutionInfo::Operands operands(out);
      for (const auto &[fname, fexpr] : fields) {
        if (fname == "_tag") {
          const syntax::SyntaxObj *at = fexpr ? fexpr : node;
          {
            diag::Builder b(diag::Severity::Error, "adt", syntax::range_of(at));
            b.printf("'_tag' cannot be a record field: it is reserved for the "
                       "variant of ADT values");
            print_origin_suffix(b, at);
          }
          return false;
        }
        if (!resolve_node(fexpr, env, prims, out, lambda_depth)) return false;
      }
      return true;
    }

    case CoreFormKind::Field: {
      if (!valid_idx(node->core.obj) || !valid_idx(node->core.field)) {
        return bad_core_role("missing or out-of-range 'obj' or 'field' role");
      }
      if (!unwrap_ident_node(node->children[static_cast<size_t>(node->core.field)])) {
        return bad_core_role("'field' role must be an identifier");
      }
      return resolve_node(node->children[static_cast<size_t>(node->core.obj)], env, prims, out,
                          lambda_depth);
    }

    case CoreFormKind::Let: {
      if (!valid_idx(node->core.bind) || !valid_idx(node->core.rhs) ||
          !valid_idx(node->core.body)) {
        return bad_core_role("missing or out-of-range 'bind', 'rhs', or 'body' role");
      }
      bool rhs_ok;
      std::string api;
      {
        ForSyntaxHelper helper(node);  // a helper that redefines a value
        rhs_ok = resolve_node(node->children[static_cast<size_t>(node->core.rhs)], env, prims, out,
                              lambda_depth);
        api = helper.api_use();
      }
      if (!rhs_ok) return false;
      const syntax::SyntaxObj *binder =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.bind)]);
      if (!binder) return bad_core_role("'bind' role must be an identifier");
      if (!api.empty()) out.helper_api[binder] = api;
      out.binder_depth[binder] = lambda_depth;
      out.note_bound(binder);
      if (node->core.is_const) out.const_binders.insert(binder);
      ResolveEnv inner(&env);
      inner.bind(binder->text, binder->scopes, binder);
      return resolve_node(node->children[static_cast<size_t>(node->core.body)], inner, prims, out,
                          lambda_depth);
    }

    case CoreFormKind::LetRec: {
      if (!valid_idx(node->core.bind) || !valid_idx(node->core.rhs) ||
          !valid_idx(node->core.body)) {
        return bad_core_role("missing or out-of-range 'bind', 'rhs', or 'body' role");
      }
      const syntax::SyntaxObj *binder =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.bind)]);
      if (!binder) return bad_core_role("'bind' role must be an identifier");
      out.binder_depth[binder] = lambda_depth;
      out.note_bound(binder);
      if (node->core.is_const) out.const_binders.insert(binder);
      if (unwrap_lambda_node(node->children[static_cast<size_t>(node->core.rhs)])) {
        out.def_fn_binders.insert(binder);
      }
      ResolveEnv inner(&env);
      inner.bind(binder->text, binder->scopes, binder);
      bool rhs_ok = resolve_node(node->children[static_cast<size_t>(node->core.rhs)], inner, prims,
                                 out, lambda_depth);
      return rhs_ok && resolve_node(node->children[static_cast<size_t>(node->core.body)], inner,
                                    prims, out, lambda_depth);
    }

    case CoreFormKind::Lambda: {
      if (!valid_idx(node->core.bind) || !valid_idx(node->core.body)) {
        return bad_core_role("missing or out-of-range 'bind' or 'body' role");
      }
      std::vector<const syntax::SyntaxObj *> params;
      collect_params(node->children[static_cast<size_t>(node->core.bind)], params);
      ResolveEnv inner(&env);
      for (const syntax::SyntaxObj *p : params) {
        out.binder_depth[p] = lambda_depth + 1;
        out.note_bound(p);
        inner.bind(p->text, p->scopes, p);
      }
      return resolve_node(node->children[static_cast<size_t>(node->core.body)], inner, prims, out,
                          lambda_depth + 1);
    }

    case CoreFormKind::App: {
      if (!valid_idx(node->core.fn)) {
        return bad_core_role("missing or out-of-range 'fn' role");
      }
      if (node->core.args >= 0 && !valid_idx(node->core.args)) {
        return bad_core_role("out-of-range 'args' role");
      }
      ResolutionInfo::Operands operands(out);
      const syntax::SyntaxObj *fn_node = node->children[static_cast<size_t>(node->core.fn)];
      if (const syntax::SyntaxObj *id = unwrap_ident_node(fn_node)) {
        if (auto bound = env.resolve(id->text, id->scopes)) {
          out.ref_to_binder[fn_node->node_id] = *bound;
          out.ref_to_binder[id->node_id] = *bound;
          out.note_read(id, *bound);
          if (!note_ref(*bound, id)) return false;
        } else if (std::string cname = callee_name(prims, id);
                   cname == "__wb_is_variant" || cname == "__wb_variant_field" ||
                   cname == "__wb_closure_capture" || cname == "__wb_variable_box") {
          // Built-in ADT match helpers lowered directly in lower_expr.
          if (cname == "__wb_is_variant" && prims && node->core.args >= 0 &&
              static_cast<size_t>(node->core.args) < node->children.size()) {
            std::vector<const syntax::SyntaxObj *> args;
            collect_call_args(node->children[static_cast<size_t>(node->core.args)], args);
            if (args.size() >= 2) {
              const syntax::SyntaxObj *vn = args[1];
              while (vn && !vn->is_terminal && vn->children.size() == 1) vn = vn->children[0];
              std::string vname;
              if (vn && vn->text.size() >= 2 && vn->text.front() == '"' && vn->text.back() == '"') {
                vname = vn->text.substr(1, vn->text.size() - 2);
              }
              const AdtVariant *v = prims->find_variant(vname);
              if (!v || !v->visible_to(node->scopes)) {
                std::string note = private_variant_note(prims, vname, node->scopes);
                if (!note.empty()) {
                  diag::emitf(diag::Severity::Error, "lower", syntax::range_of(node), "%s\n", note.c_str());
                } else {
                  diag::emitf(diag::Severity::Error, "adt", syntax::range_of(node), "unknown constructor '%s' in pattern\n", vname.c_str());
                }
                return false;
              }
              if (args.size() >= 3) {
                const syntax::SyntaxObj *an = args[2];
                while (an && !an->is_terminal && an->children.size() == 1) an = an->children[0];
                if (an && !an->text.empty()) {
                  size_t pat_arity = static_cast<size_t>(std::strtoull(an->text.c_str(), nullptr, 10));
                  if (pat_arity != v->fields.size()) {
                    // Optional 4th argument: the pattern as written (`Some(a, b)`).
                    std::string shown = vname;
                    if (args.size() >= 4) {
                      const syntax::SyntaxObj *pn = args[3];
                      while (pn && !pn->is_terminal && pn->children.size() == 1) pn = pn->children[0];
                      if (pn && pn->text.size() >= 2 && pn->text.front() == '"') {
                        shown.clear();
                        for (size_t c = 1; c + 1 < pn->text.size(); ++c) {
                          if (pn->text[c] == '\\' && c + 2 < pn->text.size()) ++c;  // `\"`, `\\`
                          shown += pn->text[c];
                        }
                      }
                    }
                    std::string hint;
                    if (pat_arity == 0 && args.size() < 4) {
                      hint = "; write '" + vname + "(";
                      for (size_t fi = 0; fi < v->fields.size(); ++fi) hint += fi ? ", _" : "_";
                      hint += ")' to ignore the field(s)";
                    }
                    diag::emitf(diag::Severity::Error, "adt", syntax::range_of(node),
                                 "pattern '%s' has %zu field(s); constructor "
                                 "'%s' has %zu%s\n", shown.c_str(),
                                 pat_arity, vname.c_str(), v->fields.size(), hint.c_str());
                    return false;
                  }
                }
              }
            }
          }
        } else if (prims && prims->find_variant(cname) &&
                   prims->find_variant(cname)->visible_to(id->scopes)) {
          const AdtVariant *v = prims->find_variant(cname);
          std::vector<const syntax::SyntaxObj *> args;
          if (node->core.args >= 0 && static_cast<size_t>(node->core.args) < node->children.size()) {
            collect_call_args(node->children[static_cast<size_t>(node->core.args)], args);
          }
          if (args.size() != v->fields.size()) {
            diag::emitf(diag::Severity::Error, "adt", syntax::range_of(node),
                         "wrong number of arguments to constructor '%s': "
                         "expected %zu, got %zu\n", id->text.c_str(), v->fields.size(), args.size());
            return false;
          }
        } else if (prims && prims->has(cname)) {
          if (std::string msg = misplaced_prim_message(id->text, prims->find(cname)->phase);
              !msg.empty()) {
            diag::Builder b(diag::Severity::Error, "phase", syntax::range_of(id));
            b.append(msg);
            print_origin_suffix(b, id);
            return false;
          }
          if (PrimPhase ph = prims->find(cname)->phase;
              g_for_syntax_depth > 0 && g_lower_phase == LowerPhase::Transfer &&
              (ph == PrimPhase::Syntax || ph == PrimPhase::Analysis) && g_helper_api.empty()) {
            g_helper_api = id->text;
          }
          out.prim_calls[node->node_id] = cname;
        } else if (std::string note = private_variant_note(prims, id->text, id->scopes);
                   !note.empty()) {
          diag::emitf(diag::Severity::Error, "lower", syntax::range_of(id), "%s\n", note.c_str());
          return false;
        } else {
          report_unbound(prims, env, id);
          return false;
        }
      } else {
        if (!resolve_node(fn_node, env, prims, out, lambda_depth)) return false;
      }
      if (node->core.args >= 0 && static_cast<size_t>(node->core.args) < node->children.size()) {
        std::vector<const syntax::SyntaxObj *> args;
        collect_call_args(node->children[static_cast<size_t>(node->core.args)], args);
        for (const syntax::SyntaxObj *a : args) {
          if (!resolve_node(a, env, prims, out, lambda_depth)) return false;
        }
      }
      return true;
    }

    case CoreFormKind::Seq: {
      std::vector<const syntax::SyntaxObj *> stmts;
      if (node->core.inner >= 0 && static_cast<size_t>(node->core.inner) < node->children.size()) {
        std::function<void(const syntax::SyntaxObj *)> gather = [&](const syntax::SyntaxObj *n) {
          if (!n || n->is_terminal) return;
          if (n->core.kind != CoreFormKind::None) {
            stmts.push_back(n);
            return;
          }
          for (const syntax::SyntaxObj *c : n->children) {
            if (c && c->is_terminal && c->text == ";") continue;
            gather(c);
          }
        };
        gather(node->children[static_cast<size_t>(node->core.inner)]);
      } else {
        for (const syntax::SyntaxObj *c : node->children) {
          if (c) stmts.push_back(c);
        }
      }

      // Pass 1: register all `Define` binders in block scope.
      struct EndedLetsScope {
        size_t n = g_ended_lets.size();
        ~EndedLetsScope() { g_ended_lets.resize(n); }
      } ended_lets_scope;
      ResolveEnv inner(&env);
      for (const syntax::SyntaxObj *s : stmts) {
        const syntax::SyntaxObj *u = s;
        while (u && u->core.kind == CoreFormKind::PassThrough && u->children.size() == 1) {
          u = u->children[0];
        }
        if (u && u->core.kind == CoreFormKind::Define && u->core.bind >= 0 &&
            static_cast<size_t>(u->core.bind) < u->children.size()) {
          const syntax::SyntaxObj *binder =
              unwrap_ident_node(u->children[static_cast<size_t>(u->core.bind)]);
          if (!binder) return false;
          out.binder_depth[binder] = lambda_depth;
          out.note_bound(binder);
          if (u->core.is_const) out.const_binders.insert(binder);
          if (u->core.rhs >= 0 && static_cast<size_t>(u->core.rhs) < u->children.size() &&
              unwrap_lambda_node(u->children[static_cast<size_t>(u->core.rhs)])) {
            out.def_fn_binders.insert(binder);
          }
          inner.bind(binder->text, binder->scopes, binder);
        }
      }
      // Pass 2: resolve all `Define` RHSs and expression statements.
      const size_t start = ++out.clock;
      std::vector<std::pair<size_t, size_t>> def_captures;
      for (const syntax::SyntaxObj *s : stmts) {
        const syntax::SyntaxObj *u = s;
        while (u && u->core.kind == CoreFormKind::PassThrough && u->children.size() == 1) {
          u = u->children[0];
        }
        if (u && u->core.kind == CoreFormKind::Define && u->core.rhs >= 0 &&
            static_cast<size_t>(u->core.rhs) < u->children.size()) {
          ForSyntaxHelper helper(u);
          const size_t first = out.captures.size();
          if (!resolve_node(u->children[static_cast<size_t>(u->core.rhs)], inner, prims, out,
                            lambda_depth)) {
            return false;
          }
          if (out.captures.size() > first) def_captures.emplace_back(first, out.captures.size());
          if (std::string api = helper.api_use(); !api.empty() && u->core.bind >= 0) {
            if (const syntax::SyntaxObj *binder =
                    unwrap_ident_node(u->children[static_cast<size_t>(u->core.bind)])) {
              out.helper_api[binder] = api;
            }
          }
        } else {
          if (!resolve_node(u, inner, prims, out, lambda_depth)) return false;
          // A `let` chain as a statement: its binders end here.
          for (const syntax::SyntaxObj *l = u; l && l->core.kind == CoreFormKind::Let;) {
            if (l->core.bind < 0 || static_cast<size_t>(l->core.bind) >= l->children.size()) break;
            if (const syntax::SyntaxObj *binder =
                    unwrap_ident_node(l->children[static_cast<size_t>(l->core.bind)])) {
              g_ended_lets.push_back(binder);
            }
            if (l->core.body < 0 || static_cast<size_t>(l->core.body) >= l->children.size()) break;
            l = l->children[static_cast<size_t>(l->core.body)];
            while (l && l->core.kind == CoreFormKind::PassThrough && l->children.size() == 1) {
              l = l->children[0];
            }
          }
        }
      }
      for (const auto &[first, last] : def_captures) out.share_captured(start, first, last);
      return true;
    }

    case CoreFormKind::Define:
      {
        diag::Builder b(diag::Severity::Error, "lower", syntax::range_of(node));
        b.printf("'def' is only allowed inside a sequence block");
        print_origin_suffix(b, node);
      }
      return false;

    case CoreFormKind::Assign: {
      if (!valid_idx(node->core.lhs) || !valid_idx(node->core.rhs)) {
        return bad_core_role("missing or out-of-range 'lhs' or 'rhs' role");
      }
      const syntax::SyntaxObj *id =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.lhs)]);
      if (!id) return bad_core_role("expected identifier on assignment lhs");
      auto bound = env.resolve(id->text, id->scopes);
      if (!bound) {
        {
          diag::Builder b(diag::Severity::Error, "resolve", syntax::range_of(id));
          b.printf("unbound identifier '%s'",
                     id->text.c_str());
          print_origin_suffix(b, id);
        }
        return false;
      }
      if (out.const_binders.count(*bound)) {
        diag::Builder b(diag::Severity::Error, "resolve", syntax::range_of(id));
        b.printf("cannot assign to '%s': it is immutable", id->text.c_str());
        b.note(syntax::range_of(*bound), "'" + id->text + "' is bound here");
        print_origin_suffix(b, id);
        return false;
      }
      if (out.def_fn_binders.count(*bound)) {
        {
          diag::Builder b(diag::Severity::Error, "lower", syntax::range_of(id));
          b.printf("cannot assign to function definition '%s'", id->text.c_str());
          print_origin_suffix(b, id);
        }
        return false;
      }
      out.ref_to_binder[node->children[static_cast<size_t>(node->core.lhs)]->node_id] = *bound;
      out.ref_to_binder[id->node_id] = *bound;
      if (!note_ref(*bound, id)) return false;
      if (!resolve_node(node->children[static_cast<size_t>(node->core.rhs)], env, prims, out,
                        lambda_depth)) {
        return false;
      }
      // (Assigned once `rhs` is evaluated: a closure in it captured it before.)
      auto depth = out.binder_depth.find(*bound);
      out.note_assign(*bound, depth != out.binder_depth.end() && depth->second < lambda_depth);
      return true;
    }

    case CoreFormKind::SetField: {
      if (!valid_idx(node->core.obj) || !valid_idx(node->core.field) ||
          !valid_idx(node->core.rhs)) {
        return bad_core_role("missing or out-of-range 'obj', 'field', or 'rhs' role");
      }
      // `_tag` is the synthesized variant field of ADT values; overwriting it
      // would make `match` and `==` see the wrong variant.
      if (const syntax::SyntaxObj *fld =
              unwrap_ident_node(node->children[static_cast<size_t>(node->core.field)]);
          fld && fld->text == "_tag") {
        {
          diag::Builder b(diag::Severity::Error, "adt", syntax::range_of(fld));
          b.printf("cannot assign to '_tag': it is reserved for the variant "
                     "of ADT values");
          print_origin_suffix(b, fld);
        }
        return false;
      }
      ResolutionInfo::Operands operands(out);
      return resolve_node(node->children[static_cast<size_t>(node->core.obj)], env, prims, out,
                          lambda_depth) &&
             resolve_node(node->children[static_cast<size_t>(node->core.rhs)], env, prims, out,
                          lambda_depth);
    }

    case CoreFormKind::While: {
      if (!valid_idx(node->core.test) || !valid_idx(node->core.body)) {
        return bad_core_role("missing or out-of-range 'test' or 'body' role");
      }
      const size_t start = ++out.clock, first = out.captures.size();
      if (!resolve_node(node->children[static_cast<size_t>(node->core.test)], env, prims, out,
                        lambda_depth) ||
          !resolve_node(node->children[static_cast<size_t>(node->core.body)], env, prims, out,
                        lambda_depth)) {
        return false;
      }
      out.share_captured(start, first, out.captures.size());
      return true;
    }

    case CoreFormKind::UsingSyntax:
      diag::emitf(diag::Severity::Error, "lower", syntax::range_of(node), "unexpanded 'using syntax' region\n");
      return false;

    case CoreFormKind::Amb:
      diag::emitf(diag::Severity::Error, "ambiguity", syntax::range_of(node), "unresolved syntax ambiguity (%zu alternatives) for '%s'\n", node->children.size(), node->text.c_str());
      return false;

    case CoreFormKind::None:
      break;
  }

  // Fallback for terminal nodes directly spliced into templates (e.g. unhygienic_ident).
  if (node->is_terminal) {
    const auto &tok = node->text;
    if ((tok.size() >= 2 && tok.front() == '"' && tok.back() == '"') ||
        (!tok.empty() && tok[0] >= '0' && tok[0] <= '9')) {
      return true;
    }
    // An identifier (`syntax_unhygienic_identifier`'s) resolves as a core
    // `ident` does: a binding, a primitive, `true`, a nullary constructor
    // (Step 17 M1: `copy` writes `Nil`). Lowering then sees an `ident`.
    if (!tok.empty() && (std::isalpha(static_cast<unsigned char>(tok[0])) || tok[0] == '_')) {
      const_cast<syntax::SyntaxObj *>(node)->core = parse::CoreRuleMeta{.kind = CoreFormKind::Ident};
      return resolve_node(node, env, prims, out, lambda_depth);
    }
    if (auto bound = env.resolve(tok, node->scopes)) {
      out.ref_to_binder[node->node_id] = *bound;
      return note_ref(*bound, node);
    }
    {
      diag::Builder b(diag::Severity::Error, "resolve", syntax::range_of(node));
      b.printf("unbound identifier '%s'",
                 tok.c_str());
      print_origin_suffix(b, node);
    }
    return false;
  }

  // Unwrap single-child non-terminal wrapper if untagged (e.g. `program -> expr`).
  if (node->children.size() == 1 && !node->children[0]->is_terminal) {
    return resolve_node(node->children[0], env, prims, out, lambda_depth);
  }

  {
    diag::Builder b(diag::Severity::Error, "lower", syntax::range_of(node));
    b.printf("unexpanded syntax form '%s' (no macro or core(...) rule)", node->symbol.c_str());
    print_origin_suffix(b, node);
  }
  return false;
}

// Records the Sym a binder identifier binds, so hover on the binder shows its
// value's type (B8). Boxed (assigned, captured) variables are skipped: their
// Sym is the box.
void note_binder(LowerCtx &lctx, const syntax::SyntaxObj *binder, Sym *sym) {
  if (!binder || !sym || !lctx.node_syms || binder->node_id == 0) return;
  if (lctx.boxed_syms.count(sym)) return;
  (*lctx.node_syms)[binder->node_id] = sym;
}

Sym *new_local(const LowerCtx &lctx, cchar *name = nullptr) {
  Sym *s = new_Sym(name);
  s->is_local = 1;
  s->nesting_depth = LOCALLY_NESTED;
  s->in = lctx.enclosing_fn;
  return s;
}

// The role a value plays in the user's program, for type errors about it
// (`<desc> must be <expected>, got <type>`), by the Sym the value is moved into.
struct ValueRole {
  std::string desc;
  std::string expected;
};

std::unordered_map<Sym *, ValueRole> &value_roles() {
  static std::unordered_map<Sym *, ValueRole> roles;
  return roles;
}
// Step 17: each function's lambda node. A named `fn`'s symbol is written
// at its name, but a `check core lambda` is given the lambda.
std::unordered_map<Sym *, const syntax::SyntaxObj *> &fn_lambda_nodes() {
  static std::unordered_map<Sym *, const syntax::SyntaxObj *> nodes;
  return nodes;
}

// How a diagnostic names the value `construct` imposes a requirement on: the
// node's own description (`stx_describe`), else `<what> <prep> '<construct the
// user wrote>'` (`<user_prep>`) for a template's node, else `<what> <prep>
// '<keyword>'`.
std::string role_desc(const syntax::SyntaxObj *construct, const std::string &what,
                      const char *prep, const char *user_prep, const std::string &keyword) {
  if (construct && !construct->description.empty()) return construct->description;
  std::string user = syntax::user_construct(construct);
  if (!user.empty()) return what + " " + user_prep + " '" + user + "'";
  return what + " " + prep + " '" + keyword + "'";
}

// A literal `if`/`while` condition has no name, so IFA's non-bool check would
// say `expression illegal: int64`. Move it into a local with a role, so the
// message reads `condition of 'while' must be bool, got int64`.
// Only literals are renamed: a computed condition may be an `isinstance` result
// whose branch narrowing depends on the IF testing it directly.
Sym *name_literal_condition(Sym *cond, Code **cond_code, const syntax::SyntaxObj *test_node,
                            const syntax::SyntaxObj *construct_node, const char *construct,
                            LowerCtx &lctx, const char *what = "condition") {
  if (!cond || !cond->is_constant || cond->type == sym_bool) return cond;
  std::string label = role_desc(construct_node, what, "of", "in", construct);
  Sym *named = new_local(lctx, if1_cannonicalize_string(if1, label.c_str()));
  value_roles()[named] = ValueRole{label, "bool"};
  attach_loc(named, test_node);
  Code *mv = if1_move(if1, cond_code, cond, named);
  attach_loc(mv, test_node, named);
  return named;
}

// `LANGWB_CHECK_RANGES`: tests `v`'s range here as the program runs.
bool g_range_probes = false;
void probe_range(Sym *v, const syntax::SyntaxObj *at, Code **code, LowerCtx &lctx) {
  static int64_t ids = 0;
  if (!g_range_probes || !v || v->is_fun) return;
  Sym *id = if1_const(if1, sym_int64, std::to_string(++ids).c_str());
  Sym *d = new_local(lctx);
  attach_loc(d, at);
  Code *c = if1_send(if1, code, 4, 1, sym_primitive, if1_make_symbol(if1, "wb_range_probe"), v, id, d);
  attach_loc(c, at, d);
}

Sym *make_box(Sym *init_val, const syntax::SyntaxObj *loc_node, Code **code, LowerCtx &lctx) {
  Sym *box_type = new_Sym("record { _val }");
  attach_loc(box_type, loc_node);
  box_type->type_kind = Type_RECORD;
  box_type->implements.add(sym_object);
  box_type->specializes.add(sym_object);
  Sym *fsym = new_Sym("_val");
  attach_loc(fsym, loc_node);
  fsym->in = box_type;
  box_type->has.add(fsym);

  Sym *box = new_local(lctx);
  attach_loc(box, loc_node);
  Code *mk = if1_send(if1, code, 3, 1, sym_primitive, sym_new, box_type, box);
  attach_loc(mk, loc_node, box);
  Sym *sres = new_local(lctx);
  Code *st = if1_send(if1, code, 5, 1, sym_operator, box, sym_setter,
                      if1_make_symbol(if1, "_val"), init_val, sres);
  attach_loc(st, loc_node, sres);
  lctx.boxed_syms.insert(box);
  return box;
}

Sym *unbox_read(Sym *box, const syntax::SyntaxObj *loc_node, Code **code, LowerCtx &lctx) {
  Sym *val = new_local(lctx);
  attach_loc(val, loc_node);
  Code *rd = if1_send(if1, code, 4, 1, sym_operator, box, sym_period,
                      if1_make_symbol(if1, "_val"), val);
  attach_loc(rd, loc_node, val);
  return val;
}

void box_write(Sym *box, Sym *rhs, const syntax::SyntaxObj *loc_node, Code **code, LowerCtx &lctx) {
  Sym *sres = new_local(lctx);
  attach_loc(sres, loc_node);
  Code *st = if1_send(if1, code, 5, 1, sym_operator, box, sym_setter,
                      if1_make_symbol(if1, "_val"), rhs, sres);
  attach_loc(st, loc_node, sres);
}

Sym *lower_expr(const syntax::SyntaxObj *node, Code **code, const Env &env, LowerCtx &lctx);

void collect_local_binder_ids(const syntax::SyntaxObj *node,
                              std::unordered_set<uint64_t> &local_binders) {
  if (!node || node->is_terminal) return;
  using parse::CoreFormKind;
  if ((node->core.kind == CoreFormKind::Let || node->core.kind == CoreFormKind::LetRec ||
       node->core.kind == CoreFormKind::Define) &&
      node->core.bind >= 0 && static_cast<size_t>(node->core.bind) < node->children.size()) {
    if (const syntax::SyntaxObj *b =
            unwrap_ident_node(node->children[static_cast<size_t>(node->core.bind)])) {
      local_binders.insert(b->node_id);
    }
  } else if (node->core.kind == CoreFormKind::Lambda && node->core.bind >= 0 &&
             static_cast<size_t>(node->core.bind) < node->children.size()) {
    std::vector<const syntax::SyntaxObj *> params;
    collect_params(node->children[static_cast<size_t>(node->core.bind)], params);
    for (const syntax::SyntaxObj *p : params) local_binders.insert(p->node_id);
  }
  for (const syntax::SyntaxObj *c : node->children) {
    collect_local_binder_ids(c, local_binders);
  }
}

bool collect_free_captures(const syntax::SyntaxObj *node, const Env &outer_env,
                           const LowerCtx &lctx,
                           const std::unordered_set<uint64_t> &local_binders,
                           std::vector<CapturedVar> &out, std::unordered_set<Sym *> &seen_syms,
                           const std::unordered_map<Sym *, size_t> *sibling_defs = nullptr,
                           std::unordered_set<size_t> *out_sibling_calls = nullptr) {
  if (!node || !lctx.resolved) return true;
  if (auto it = lctx.resolved->ref_to_binder.find(node->node_id);
      it != lctx.resolved->ref_to_binder.end()) {
    const syntax::SyntaxObj *binder = it->second;
    if (binder && !local_binders.count(binder->node_id)) {
      if (auto bound = outer_env.resolve(binder->text, binder->scopes)) {
        Sym *outer_sym = *bound;
        if (outer_sym && !outer_sym->is_fun && seen_syms.insert(outer_sym).second) {
          out.push_back(CapturedVar{
              .name = binder->text, .binder_scopes = binder->scopes, .outer_sym = outer_sym});
        } else if (outer_sym && outer_sym->is_fun) {
          if (sibling_defs && out_sibling_calls) {
            if (auto sit = sibling_defs->find(outer_sym); sit != sibling_defs->end()) {
              out_sibling_calls->insert(sit->second);
            }
          }
          // If calling a recursive/mutually-recursive function that expects hidden
          // capture parameters, transitively capture those outer variables here too.
          if (auto rit = lctx.rec_self_caps.find(outer_sym); rit != lctx.rec_self_caps.end()) {
            for (const auto &rcap : rit->second) {
              if (auto rb = outer_env.resolve(rcap.name, rcap.binder_scopes)) {
                Sym *rsym = *rb;
                if (rsym && !rsym->is_fun && seen_syms.insert(rsym).second) {
                  out.push_back(CapturedVar{.name = rcap.name,
                                            .binder_scopes = rcap.binder_scopes,
                                            .outer_sym = rsym});
                }
              } else {
                diag::emitf(diag::Severity::Error, "lower", syntax::range_of(node),
                             "internal error: missing captured variable '%s' for "
                             "recursive callee '%s'\n", rcap.name.c_str(),
                             outer_sym->name ? outer_sym->name : "<fn>");
                return false;
              }
            }
          }
        }
      }
    }
    return true;
  }
  for (const syntax::SyntaxObj *c : node->children) {
    if (!collect_free_captures(c, outer_env, lctx, local_binders, out, seen_syms, sibling_defs,
                               out_sibling_calls)) {
      return false;
    }
  }
  return true;
}

Sym *lower_lambda(const syntax::SyntaxObj *node, Code **enclosing_code, const Env &env,
                  LowerCtx &lctx, Sym *prealloc_fn = nullptr,
                  const syntax::SyntaxObj *rec_binder = nullptr,
                  const std::vector<CapturedVar> *forced_captures = nullptr) {
  std::vector<const syntax::SyntaxObj *> param_nodes;
  collect_params(node->children[static_cast<size_t>(node->core.bind)], param_nodes);

  const syntax::SyntaxObj *body_node = node->children[static_cast<size_t>(node->core.body)];

  // Identify free variables captured from enclosing lexical scopes.
  std::vector<CapturedVar> captures;
  if (forced_captures) {
    captures = *forced_captures;
  } else {
    std::unordered_set<uint64_t> local_binders;
    for (const syntax::SyntaxObj *pn : param_nodes) local_binders.insert(pn->node_id);
    if (rec_binder) local_binders.insert(rec_binder->node_id);
    collect_local_binder_ids(body_node, local_binders);

    std::unordered_set<Sym *> seen_syms;
    if (!collect_free_captures(body_node, env, lctx, local_binders, captures, seen_syms)) {
      return nullptr;
    }
  }

  Sym *fn = prealloc_fn;
  if (!fn) {
    std::string fn_name = "__wb_fn_" + std::to_string(++lctx.anon_counter);
    fn = new_Sym(fn_name.c_str());
  }
  attach_loc(fn, node);
  fn_lambda_nodes()[fn] = node;
  fn->in = lctx.enclosing_fn;
  fn->nesting_depth = LOCALLY_NESTED;
  fn->cont = new_Sym();
  fn->cont->nesting_depth = LOCALLY_NESTED;
  fn->ret = new_Sym();
  fn->ret->is_local = 1;
  fn->ret->nesting_depth = LOCALLY_NESTED;
  fn->ret->in = fn;

  Env inner(&env);
  std::vector<Sym *> closure_args;
  closure_args.reserve(1 + captures.size() + param_nodes.size());
  closure_args.push_back(fn);

  // Leading hidden parameters for captured free variables.
  for (const auto &cap : captures) {
    Sym *cs = new_Sym(cap.name.c_str());
    cs->is_local = 1;
    cs->nesting_depth = LOCALLY_NESTED;
    cs->in = fn;
    closure_args.push_back(cs);
    if (lctx.boxed_syms.count(cap.outer_sym)) {
      lctx.boxed_syms.insert(cs);
    }
    inner.bind(cap.name, cap.binder_scopes, cs);
  }

  Code *fn_code = nullptr;
  Sym *saved_enclosing = lctx.enclosing_fn;
  lctx.enclosing_fn = fn;

  for (const syntax::SyntaxObj *pn : param_nodes) {
    Sym *ps = new_Sym(pn->text.c_str());
    attach_loc(ps, pn);
    ps->is_local = 1;
    ps->nesting_depth = LOCALLY_NESTED;
    ps->in = fn;
    closure_args.push_back(ps);
    if (lctx.resolved && lctx.resolved->is_boxed(pn)) {
      Sym *box = make_box(ps, pn, &fn_code, lctx);
      inner.bind(pn->text, pn->scopes, box);
    } else {
      inner.bind(pn->text, pn->scopes, ps);
    }
    note_binder(lctx, pn, ps);
  }

  // If this is a recursive lambda that captures outer variables, record `captures`
  // so direct self-calls (including from nested lambdas) resolve and pass them explicitly.
  bool added_rec_caps = false;
  if (rec_binder && !captures.empty() && !forced_captures) {
    lctx.rec_self_caps[fn] = captures;
    added_rec_caps = true;
  }

  lctx.fn_arity[fn] = param_nodes.size();
  Sym *body_sym = lower_expr(body_node, &fn_code, inner, lctx);
  if (added_rec_caps) lctx.rec_self_caps.erase(fn);
  lctx.enclosing_fn = saved_enclosing;
  if (!body_sym) return nullptr;

  if1_move(if1, &fn_code, body_sym, fn->ret);
  if1_send(if1, &fn_code, 4, 0, sym_primitive, sym_reply, fn->cont, fn->ret);
  if1_closure(if1, fn, fn_code, static_cast<int>(closure_args.size()), closure_args.data());
  if (lctx.fn_syms && node->node_id != 0) {
    FnLowerInfo info;
    info.fn_sym = fn;
    for (const syntax::SyntaxObj *pn : param_nodes) {
      info.param_node_ids.push_back(pn->node_id);
    }
    (*lctx.fn_syms)[node->node_id] = std::move(info);
  }

  if (captures.empty()) {
    return fn;
  }

  // Emit an IF1 partial-application closure capturing the outer free variables.
  Sym *cls = new_local(lctx);
  attach_loc(cls, node);
  lctx.fn_arity[cls] = param_nodes.size();
  Code *psend = if1_send1(if1, enclosing_code);
  attach_loc(psend, node, cls);
  psend->partial = Partial_OK;
  if1_add_send_arg(if1, psend, fn);
  for (const auto &cap : captures) {
    if1_add_send_arg(if1, psend, cap.outer_sym);
  }
  if1_add_send_result(if1, psend, cls);
  return cls;
}

Sym *lower_expr(const syntax::SyntaxObj *node, Code **code, const Env &env, LowerCtx &lctx) {
  if (!node) return nullptr;

  auto record = [&](Sym *s) -> Sym * {
    if (s && lctx.node_syms && node->node_id != 0) {
      (*lctx.node_syms)[node->node_id] = s;
    }
    return s;
  };

  using parse::CoreFormKind;

  switch (node->core.kind) {
    case CoreFormKind::PassThrough:
      if (node->children.size() == 1) {
        return record(lower_expr(node->children[0], code, env, lctx));
      }
      break;

    case CoreFormKind::Paren:
      return record(
          lower_expr(node->children[static_cast<size_t>(node->core.inner)], code, env, lctx));

    case CoreFormKind::Datum: {
      const syntax::SyntaxObj *t =
          (!node->is_terminal && node->children.size() == 1) ? node->children[0] : node;
      if (datum_is_float(t->text)) return record(if1_const(if1, sym_float64, t->text.c_str()));
      return record(if1_const(if1, sym_int64, t->text.c_str()));
    }

    case CoreFormKind::String: {
      const syntax::SyntaxObj *t =
          (!node->is_terminal && node->children.size() == 1) ? node->children[0] : node;
      std::string unquoted;
      if (t->text.size() >= 2 && t->text.front() == '"' && t->text.back() == '"') {
        std::string_view inner(t->text.data() + 1, t->text.size() - 2);
        unquoted.reserve(inner.size());
        for (size_t i = 0; i < inner.size(); ++i) {
          if (inner[i] == '\\' && i + 1 < inner.size()) {
            char next = inner[++i];
            if (next == 'n') unquoted.push_back('\n');
            else if (next == 't') unquoted.push_back('\t');
            else if (next == 'r') unquoted.push_back('\r');
            else unquoted.push_back(next);
          } else {
            unquoted.push_back(inner[i]);
          }
        }
      } else {
        unquoted = t->text;
      }
      return record(if1_const(if1, sym_string, unquoted.c_str(), nullptr, nullptr,
                              static_cast<int>(unquoted.size())));
    }

    case CoreFormKind::Ident: {
      const syntax::SyntaxObj *id = unwrap_ident_node(node);
      if (!id) return nullptr;
      if (auto bound = env.resolve(id->text, id->scopes)) {
        if (lctx.boxed_syms.count(*bound)) {
          return record(unbox_read(*bound, node, code, lctx));
        }
        if (lctx.resolved && (lctx.resolved->copied_reads.count(node->node_id) ||
                              lctx.resolved->copied_reads.count(id->node_id))) {
          Sym *now = new_local(lctx, (*bound)->name);
          attach_loc(now, node);
          attach_loc(if1_move(if1, code, *bound, now), node, now);
          if (auto ait = lctx.fn_arity.find(*bound); ait != lctx.fn_arity.end()) {
            lctx.fn_arity[now] = ait->second;
          }
          return record(now);
        }
        return record(*bound);
      }
      const std::string name = fallback_name(lctx.prims, id);
      if (name == "true") return record(sym_true);
      if (name == "false") return record(sym_false);
      if (lctx.prims) {
        if (const AdtVariant *v = lctx.prims->find_variant(name);
            v && v->fields.empty() && v->visible_to(id->scopes)) {
          auto vit = lctx.adt_variant_syms.find(v->name);
          if (vit != lctx.adt_variant_syms.end()) {
            // The variant's one object, read into a local (Step 19 W3).
            Sym *obj = new_local(lctx);
            attach_loc(obj, node);
            Code *mv = if1_move(if1, code, nullary_global(vit->second, v->name), obj);
            attach_loc(mv, node, obj);
            return record(obj);
          }
        }
      }
      {
        diag::Builder b(diag::Severity::Error, "resolve", syntax::range_of(id));
        b.printf("unbound identifier '%s'",
                   id->text.c_str());
        print_origin_suffix(b, id);
      }
      return nullptr;
    }

    case CoreFormKind::Record: {
      std::vector<std::pair<std::string, const syntax::SyntaxObj *>> fields;
      collect_fields(node->children[static_cast<size_t>(node->core.fields)], fields);

      std::string rec_name = "record { ";
      for (size_t i = 0; i < fields.size(); ++i) {
        if (i > 0) rec_name += ", ";
        rec_name += fields[i].first;
      }
      rec_name += " }";
      Sym *rec_type = new_Sym(rec_name.c_str());
      attach_loc(rec_type, node);
      rec_type->type_kind = Type_RECORD;
      // No CreationSet per contour (Step 16's W11 is gone): Calc's
      // `same_constant` violation on a field undoes IFA's parent-first join
      // of split contours' records (Step 18 FT-5). And, as for variants, a
      // language with `separate written objects;` has the written records
      // kept apart.
      if (lctx.prims && lctx.prims->separate_written()) ifa_demand_store_separation(rec_type);
      rec_type->implements.add(sym_object);
      rec_type->specializes.add(sym_object);

      std::vector<Sym *> field_vals;
      field_vals.reserve(fields.size());
      std::vector<std::string> field_names_copy;
      field_names_copy.reserve(fields.size());
      for (const auto &[fname, fexpr] : fields) {
        Sym *fsym = new_Sym(fname.c_str());
        attach_loc(fsym, fexpr);
        fsym->in = rec_type;
        rec_type->has.add(fsym);
        field_names_copy.push_back(fname);

        Sym *val = lower_expr(fexpr, code, env, lctx);
        if (!val) return nullptr;
        field_vals.push_back(val);
      }
      if (lctx.record_fields) {
        (*lctx.record_fields)[rec_name] = std::move(field_names_copy);
      }

      Sym *obj = new_local(lctx);
      attach_loc(obj, node);
      Code *new_send = if1_send(if1, code, 3, 1, sym_primitive, sym_new, rec_type, obj);
      attach_loc(new_send, node, obj);
      for (size_t i = 0; i < fields.size(); ++i) {
        Sym *setter_res = new_local(lctx);
        Code *set_send = if1_send(if1, code, 5, 1, sym_operator, obj, sym_setter,
                                  if1_make_symbol(if1, fields[i].first.c_str()), field_vals[i],
                                  setter_res);
        attach_loc(set_send, fields[i].second, setter_res);
      }
      return record(obj);
    }

    case CoreFormKind::Field: {
      Sym *obj = lower_expr(node->children[static_cast<size_t>(node->core.obj)], code, env, lctx);
      if (!obj) return nullptr;
      const syntax::SyntaxObj *fld =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.field)]);
      if (!fld) return nullptr;
      Sym *res = new_local(lctx);
      attach_loc(res, fld);
      Code *fld_send = if1_send(if1, code, 4, 1, sym_operator, obj, sym_period,
                                if1_make_symbol(if1, fld->text.c_str()), res);
      attach_loc(fld_send, fld, res);
      return record(res);
    }

    case CoreFormKind::BinOp: {
      // `a && b` and `a || b` (FO-5) evaluate `b` only when `a` doesn't
      // decide: `if a then (if b then true else false) else false`, so
      // both are conditions (bool) and so is the result.
      if (const syntax::SyntaxObj *opn = node->children[static_cast<size_t>(node->core.op)];
          opn->text == "&&" || opn->text == "||") {
        const bool is_and = opn->text == "&&";
        const syntax::SyntaxObj *lhs_node = node->children[static_cast<size_t>(node->core.lhs)];
        const syntax::SyntaxObj *rhs_node = node->children[static_cast<size_t>(node->core.rhs)];
        auto cond = [&](const syntax::SyntaxObj *n, Code **c, const char *what) {
          return name_literal_condition(lower_expr(n, c, env, lctx), c, n, node,
                                        opn->text.c_str(), lctx, what);
        };
        Code *rhs_code = nullptr;
        Sym *rhs = cond(rhs_node, &rhs_code, "right operand");
        if (!rhs) return nullptr;
        Sym *rhs_bool = new_local(lctx);
        attach_loc(rhs_bool, node);
        Code *inner = if1_if(if1, &rhs_code, nullptr, rhs, nullptr, sym_true, nullptr, sym_false,
                             rhs_bool);
        attach_loc(inner, node, rhs_bool);
        Code *lhs_code = nullptr;
        Sym *lhs = cond(lhs_node, &lhs_code, "left operand");
        if (!lhs) return nullptr;
        Sym *res = new_local(lctx);
        attach_loc(res, node);
        Code *outer = is_and ? if1_if(if1, code, lhs_code, lhs, rhs_code, rhs_bool, nullptr,
                                      sym_false, res)
                             : if1_if(if1, code, lhs_code, lhs, nullptr, sym_true, rhs_code,
                                      rhs_bool, res);
        attach_loc(outer, node, res);
        return record(res);
      }
      Sym *lhs = lower_expr(node->children[static_cast<size_t>(node->core.lhs)], code, env, lctx);
      Sym *rhs = lower_expr(node->children[static_cast<size_t>(node->core.rhs)], code, env, lctx);
      if (!lhs || !rhs) return nullptr;
      const syntax::SyntaxObj *op_node = node->children[static_cast<size_t>(node->core.op)];
      if (g_int_ranges)
        g_range_operators[op_node] = {node, node->children[static_cast<size_t>(node->core.lhs)],
                                      node->children[static_cast<size_t>(node->core.rhs)]};
      probe_range(lhs, op_node, code, lctx);
      probe_range(rhs, op_node, code, lctx);
      Sym *res = new_local(lctx);
      attach_loc(res, op_node);
      if ((op_node->text == "==" || op_node->text == "!=") && PrimRegistry::active() &&
          PrimRegistry::active()->has("wb_eq")) {
        const char *pname = (op_node->text == "==") ? "wb_eq" : "wb_ne";
        Code *eq_send = if1_send(if1, code, 4, 1, sym_primitive, if1_make_symbol(if1, pname),
                                 lhs, rhs, res);
        attach_loc(eq_send, op_node, res);
        return record(res);
      }
      Sym *op = if1_make_symbol(if1, op_node->text.c_str());
      Code *bin_send = if1_send(if1, code, 4, 1, sym_operator, lhs, op, rhs, res);
      attach_loc(bin_send, op_node, res);
      probe_range(res, op_node, code, lctx);
      return record(res);
    }

    case CoreFormKind::App: {
      std::vector<const syntax::SyntaxObj *> arg_nodes;
      if (node->core.args >= 0 && static_cast<size_t>(node->core.args) < node->children.size()) {
        collect_call_args(node->children[static_cast<size_t>(node->core.args)], arg_nodes);
      }

      // Built-in ADT helpers (`__wb_is_variant`, `__wb_variant_field`) and ADT constructors.
      if (const syntax::SyntaxObj *fn_id =
              unwrap_ident_node(node->children[static_cast<size_t>(node->core.fn)]);
          fn_id && !env.resolve(fn_id->text, fn_id->scopes)) {
        const std::string fn_name = fallback_name(PrimRegistry::active(), fn_id);
        if (fn_name == "__wb_is_variant" && arg_nodes.size() >= 2 && arg_nodes.size() <= 4) {
          Sym *scrut = lower_expr(arg_nodes[0], code, env, lctx);
          if (!scrut) return nullptr;
          std::string vname;
          const syntax::SyntaxObj *vn = arg_nodes[1];
          while (vn && !vn->is_terminal && vn->children.size() == 1) vn = vn->children[0];
          if (vn && vn->text.size() >= 2 && vn->text.front() == '"' && vn->text.back() == '"') {
            vname = vn->text.substr(1, vn->text.size() - 2);
          }
          auto vit = lctx.adt_variant_syms.find(vname);
          if (vit == lctx.adt_variant_syms.end()) {
            diag::emitf(diag::Severity::Error, "adt", syntax::range_of(node), "unknown constructor '%s' in pattern\n", vname.c_str());
            return nullptr;
          }
          // (Step 22: with no arity it asks, of a value of any type: a
          // number is no variant, and is not an error.)
          if (arg_nodes.size() > 2 && lctx.prims && lctx.adt_checked_scruts.insert(scrut).second) {
            if (const AdtVariant *v = lctx.prims->find_variant(vname)) {
              // Report a non-ADT scrutinee once, at the matching form itself (the
              // call site of `match` or of any guest macro lowering to
              // `__wb_is_variant`), under a readable name instead of `__m__`.
              const syntax::SyntaxObj *src = find_located_node(node);
              bool at_match = src && !src->origin_macro.empty() && src->origin_line > 0;
              auto match_ast = [&](Sym *sym) {
                WbAST *ast = make_wb_ast(node, sym);
                if (at_match) {
                  ast->filename = src->file ? src->file : "<input>";
                  ast->line_no = src->origin_line;
                  ast->col_no = src->origin_col;
                }
                return ast;
              };
              std::string label = role_desc(node, "value matched", "by", "by", "match");
              Sym *named = new_local(lctx, if1_cannonicalize_string(if1, label.c_str()));
              value_roles()[named] = ValueRole{label, v->type_name};
              named->ast = match_ast(named);
              Code *mv = if1_move(if1, code, scrut, named);
              mv->ast = match_ast(named);
              Sym *tname_sym = if1_const(if1, sym_string, v->type_name.c_str(), nullptr, nullptr,
                                         static_cast<int>(v->type_name.size()));
              Sym *chk_res = new_local(lctx);
              Code *chk_send = if1_send(if1, code, 4, 1, sym_primitive,
                                        if1_make_symbol(if1, "wb_check_adt"), named, tname_sym,
                                        chk_res);
              chk_send->ast = match_ast(chk_res);
            }
          }
          Sym *res = new_local(lctx);
          attach_loc(res, node);
          Code *is_send = if1_send(if1, code, 4, 1, sym_primitive,
                                   if1_make_symbol(if1, "isinstance"), scrut, vit->second, res);
          attach_loc(is_send, node, res);
          return record(res);
        }
        // Step 17 (FO-40): `closure_capture(c, k)`, a closure's k-th
        // captured value (its slot k + 1; slot 0 is its function). `k` is
        // a literal; a drop written for a closure reads what it keeps.
        if (fn_name == "__wb_closure_capture" && arg_nodes.size() == 2) {
          Sym *clo = lower_expr(arg_nodes[0], code, env, lctx);
          if (!clo) return nullptr;
          const syntax::SyntaxObj *in = arg_nodes[1];
          while (in && !in->is_terminal && in->children.size() == 1) in = in->children[0];
          long k = in ? std::strtol(in->text.c_str(), nullptr, 10) : 0;
          Sym *res = new_local(lctx);
          attach_loc(res, node);
          Code *send = if1_send(if1, code, 4, 1, sym_primitive, if1_make_symbol(if1, "index_object"), clo,
                                if1_const(if1, sym_int64, std::to_string(k + 1).c_str()), res);
          attach_loc(send, node, res);
          return record(res);
        }
        // `variable_box(x)`: the box that holds variable `x` (`make_box`), for
        // a language that frees memory to free it; 0 if it has none.
        if (fn_name == "__wb_variable_box" && arg_nodes.size() == 1) {
          const syntax::SyntaxObj *var = unwrap_ident_node(arg_nodes[0]);
          auto bound = var ? env.resolve(var->text, var->scopes) : std::nullopt;
          if (!var || !bound) {
            diag::emitf(diag::Severity::Error, "lower", syntax::range_of(node), "variable_box takes a local variable\n");
            return nullptr;
          }
          if (lctx.boxed_syms.count(*bound)) return record(*bound);
          return record(if1_const(if1, sym_int64, "0"));
        }
        if (fn_name == "__wb_variant_field" && arg_nodes.size() == 3) {
          Sym *scrut = lower_expr(arg_nodes[0], code, env, lctx);
          if (!scrut) return nullptr;
          std::string vname;
          const syntax::SyntaxObj *vn = arg_nodes[1];
          while (vn && !vn->is_terminal && vn->children.size() == 1) vn = vn->children[0];
          if (vn && vn->text.size() >= 2 && vn->text.front() == '"' && vn->text.back() == '"') {
            vname = vn->text.substr(1, vn->text.size() - 2);
          }
          const syntax::SyntaxObj *in = arg_nodes[2];
          while (in && !in->is_terminal && in->children.size() == 1) in = in->children[0];
          size_t fidx = in ? static_cast<size_t>(std::strtoull(in->text.c_str(), nullptr, 10)) : 0;
          const AdtVariant *v = lctx.prims ? lctx.prims->find_variant(vname) : nullptr;
          if (!v || fidx >= v->fields.size()) {
            diag::emitf(diag::Severity::Error, "adt", syntax::range_of(node), "invalid field index %zu for constructor '%s'\n", fidx, vname.c_str());
            return nullptr;
          }
          Sym *res = new_local(lctx);
          attach_loc(res, node);
          Code *fld_send = if1_send(if1, code, 4, 1, sym_operator, scrut, sym_period,
                                    if1_make_symbol(if1, v->fields[fidx].c_str()), res);
          attach_loc(fld_send, node, res);
          return record(res);
        }
        if (!env.resolve(fn_id->text, fn_id->scopes) && lctx.prims) {
          if (const AdtVariant *v = lctx.prims->find_variant(fn_name);
              v && v->visible_to(fn_id->scopes)) {
            auto vit = lctx.adt_variant_syms.find(v->name);
            if (vit != lctx.adt_variant_syms.end()) {
              std::vector<Sym *> arg_syms;
              arg_syms.reserve(arg_nodes.size());
              for (const syntax::SyntaxObj *an : arg_nodes) {
                Sym *as = lower_expr(an, code, env, lctx);
                if (!as) return nullptr;
                arg_syms.push_back(as);
              }
              Sym *obj = new_local(lctx);
              attach_loc(obj, node);
              if (v->fields.empty()) {
                // `Leaf()`: the variant's one object, as `Leaf` (W3).
                Code *mv = if1_move(if1, code, nullary_global(vit->second, v->name), obj);
                attach_loc(mv, node, obj);
                return record(obj);
              }
              Code *new_send = if1_send(if1, code, 3, 1, sym_primitive, sym_new, vit->second, obj);
              attach_loc(new_send, node, obj);
              {
                for (size_t i = 0; i < v->fields.size(); ++i) {
                  Sym *sres = new_local(lctx);
                  Code *set_send = if1_send(if1, code, 5, 1, sym_operator, obj, sym_setter,
                                            if1_make_symbol(if1, v->fields[i].c_str()), arg_syms[i],
                                            sres);
                  attach_loc(set_send, arg_nodes[i], sres);
                }
              }
              return record(obj);
            }
          }
        }
      }

      auto pit = lctx.resolved ? lctx.resolved->prim_calls.find(node->node_id)
                               : std::unordered_map<uint64_t, std::string>::const_iterator{};
      bool is_prim = (lctx.resolved && pit != lctx.resolved->prim_calls.end());
      if (is_prim && lctx.prims) {
        const PrimitiveHandler *h = lctx.prims->find(pit->second);
        if (h && h->arity >= 0 && arg_nodes.size() != static_cast<size_t>(h->arity)) {
          const syntax::SyntaxObj *fn_id =
              unwrap_ident_node(node->children[static_cast<size_t>(node->core.fn)]);
          diag::emitf(diag::Severity::Error, "lower", syntax::range_of(node),
                      "wrong number of arguments to '%s': expected %d, got %zu\n",
                      fn_id ? fn_id->text.c_str() : pit->second.c_str(), h->arity, arg_nodes.size());
          return nullptr;
        }
      }
      Sym *callee_sym = nullptr;
      if (!is_prim) {
        callee_sym =
            lower_expr(node->children[static_cast<size_t>(node->core.fn)], code, env, lctx);
        if (!callee_sym) return nullptr;
        if (auto ait = lctx.fn_arity.find(callee_sym);
            ait != lctx.fn_arity.end() && arg_nodes.size() != ait->second) {
          const syntax::SyntaxObj *fn_node = node->children[static_cast<size_t>(node->core.fn)];
          const syntax::SyntaxObj *fn_id = unwrap_ident_node(fn_node);
          std::string label = fn_id ? fn_id->text : "<fn>";
          diag::emitf(diag::Severity::Error, "lower", syntax::range_of(node),
                       "wrong number of arguments to '%s': expected %zu, "
                       "got %zu\n", label.c_str(), ait->second, arg_nodes.size());
          return nullptr;
        }
      }

      std::vector<Sym *> arg_syms;
      arg_syms.reserve(arg_nodes.size());
      for (const syntax::SyntaxObj *an : arg_nodes) {
        Sym *as = lower_expr(an, code, env, lctx);
        if (!as) return nullptr;
        probe_range(as, an, code, lctx);
        arg_syms.push_back(as);
      }

      Sym *res = new_local(lctx);
      attach_loc(res, node);
      Code *send = if1_send1(if1, code);
      attach_loc(send, node, res);
      if (is_prim) {
        Sym *prim_sym = if1_make_symbol(if1, pit->second.c_str());
        if1_add_send_arg(if1, send, sym_primitive);
        if1_add_send_arg(if1, send, prim_sym);
      } else {
        if1_add_send_arg(if1, send, callee_sym);
        if (auto rit = lctx.rec_self_caps.find(callee_sym); rit != lctx.rec_self_caps.end()) {
          for (const auto &rcap : rit->second) {
            if (auto rb = env.resolve(rcap.name, rcap.binder_scopes)) {
              if1_add_send_arg(if1, send, *rb);
            } else {
              diag::emitf(diag::Severity::Error, "lower", syntax::range_of(node),
                           "internal error: missing captured variable '%s' for "
                           "recursive call to '%s'\n", rcap.name.c_str(),
                           callee_sym->name ? callee_sym->name : "<fn>");
              return nullptr;
            }
          }
        }
      }
      for (Sym *as : arg_syms) {
        if1_add_send_arg(if1, send, as);
      }
      if1_add_send_result(if1, send, res);
      if (lctx.call_syms && !is_prim && node->node_id != 0) {
        CallLowerInfo cinfo;
        cinfo.call_node_id = node->node_id;
        for (const syntax::SyntaxObj *an : arg_nodes) {
          cinfo.arg_node_ids.push_back(an->node_id);
        }
        (*lctx.call_syms)[res] = std::move(cinfo);
      }
      return record(res);
    }

    case CoreFormKind::Lambda:
      return record(lower_lambda(node, code, env, lctx));

    case CoreFormKind::If: {
      Code *cond_code = nullptr;
      Code *then_code = nullptr;
      Code *else_code = nullptr;
      Sym *cond_sym =
          lower_expr(node->children[static_cast<size_t>(node->core.test)], &cond_code, env, lctx);
      cond_sym = name_literal_condition(
          cond_sym, &cond_code, node->children[static_cast<size_t>(node->core.test)], node, "if",
          lctx);
      Sym *then_sym =
          lower_expr(node->children[static_cast<size_t>(node->core.then_b)], &then_code, env, lctx);
      Sym *else_sym =
          lower_expr(node->children[static_cast<size_t>(node->core.else_b)], &else_code, env, lctx);
      if (!cond_sym || !then_sym || !else_sym) return nullptr;

      Sym *res = new_local(lctx);
      attach_loc(res, node);
      Code *if_c =
          if1_if(if1, code, cond_code, cond_sym, then_code, then_sym, else_code, else_sym, res);
      attach_loc(if_c, node, res);
      return record(res);
    }

    case CoreFormKind::Let: {
      const syntax::SyntaxObj *binder =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.bind)]);
      if (!binder) return nullptr;
      Sym *rhs = lower_expr(node->children[static_cast<size_t>(node->core.rhs)], code, env, lctx);
      if (!rhs) return nullptr;
      Sym *bound = rhs;
      if (lctx.resolved && lctx.resolved->is_boxed(binder)) {
        bound = make_box(rhs, binder, code, lctx);
      } else if (!rhs->is_fun ||
                 (lctx.resolved && lctx.resolved->assigned_binders.count(binder))) {
        bound = new_local(lctx, binder->text.c_str());
        attach_loc(bound, binder);
        Code *mv = if1_move(if1, code, rhs, bound);
        attach_loc(mv, binder, bound);
        if (auto ait = lctx.fn_arity.find(rhs); ait != lctx.fn_arity.end()) {
          lctx.fn_arity[bound] = ait->second;
        }
      }
      Env inner(&env);
      inner.bind(binder->text, binder->scopes, bound);
      note_binder(lctx, binder, bound);
      return record(
          lower_expr(node->children[static_cast<size_t>(node->core.body)], code, inner, lctx));
    }

    case CoreFormKind::LetRec: {
      const syntax::SyntaxObj *binder =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.bind)]);
      if (!binder) return nullptr;
      const syntax::SyntaxObj *rhs_node = node->children[static_cast<size_t>(node->core.rhs)];
      const syntax::SyntaxObj *lam_node = unwrap_lambda_node(rhs_node);
      Env inner(&env);
      if (lam_node) {
        std::string fn_name =
            "__wb_recfn_" + binder->text + "_" + std::to_string(++lctx.anon_counter);
        Sym *fn = new_Sym(fn_name.c_str());
        fn->is_fun = 1;
        inner.bind(binder->text, binder->scopes, fn);
        Sym *lam_val = lower_lambda(lam_node, code, inner, lctx, fn, binder);
        if (!lam_val) return nullptr;
        if (lam_val != fn) {
          inner.bind(binder->text, binder->scopes, lam_val);
        }
        note_binder(lctx, binder, lam_val);
      } else {
        Sym *bound = new_local(lctx, binder->text.c_str());
        attach_loc(bound, binder);
        const bool boxed = lctx.resolved && lctx.resolved->is_boxed(binder);
        if (boxed) lctx.boxed_syms.insert(bound);
        inner.bind(binder->text, binder->scopes, bound);
        note_binder(lctx, binder, bound);
        Sym *rhs = lower_expr(rhs_node, code, inner, lctx);
        if (!rhs) return nullptr;
        if (boxed) {
          Sym *box = make_box(rhs, binder, code, lctx);
          Code *mv = if1_move(if1, code, box, bound);
          attach_loc(mv, binder, bound);
        } else {
          Code *mv = if1_move(if1, code, rhs, bound);
          attach_loc(mv, binder, bound);
          if (auto ait = lctx.fn_arity.find(rhs); ait != lctx.fn_arity.end()) {
            lctx.fn_arity[bound] = ait->second;
          }
        }
      }
      return record(
          lower_expr(node->children[static_cast<size_t>(node->core.body)], code, inner, lctx));
    }

    case CoreFormKind::Seq: {
      std::vector<const syntax::SyntaxObj *> stmts;
      if (node->core.inner >= 0 && static_cast<size_t>(node->core.inner) < node->children.size()) {
        std::function<void(const syntax::SyntaxObj *)> gather = [&](const syntax::SyntaxObj *n) {
          if (!n || n->is_terminal) return;
          if (n->core.kind != CoreFormKind::None) {
            stmts.push_back(n);
            return;
          }
          for (const syntax::SyntaxObj *c : n->children) {
            if (c && c->is_terminal && c->text == ";") continue;
            gather(c);
          }
        };
        gather(node->children[static_cast<size_t>(node->core.inner)]);
      } else {
        for (const syntax::SyntaxObj *c : node->children) {
          if (c) stmts.push_back(c);
        }
      }

      // Pass 1: pre-allocate all `Define` symbols (functions and locals) so
      // mutual recursion and forward references resolve cleanly.
      Env inner(&env);
      struct DefSlot {
        const syntax::SyntaxObj *def_node = nullptr;
        const syntax::SyntaxObj *lam_node = nullptr;
        Sym *sym = nullptr;
      };
      std::vector<DefSlot> defs;
      for (const syntax::SyntaxObj *s : stmts) {
        const syntax::SyntaxObj *u = s;
        while (u && u->core.kind == CoreFormKind::PassThrough && u->children.size() == 1) {
          u = u->children[0];
        }
        if (u && u->core.kind == CoreFormKind::Define && u->core.bind >= 0 && u->core.rhs >= 0) {
          const syntax::SyntaxObj *binder =
              unwrap_ident_node(u->children[static_cast<size_t>(u->core.bind)]);
          if (!binder) return nullptr;
          const syntax::SyntaxObj *rhs_node = u->children[static_cast<size_t>(u->core.rhs)];
          const syntax::SyntaxObj *lam_node = unwrap_lambda_node(rhs_node);
          Sym *sym = nullptr;
          if (lam_node) {
            std::string fn_name =
                "__wb_deffn_" + binder->text + "_" + std::to_string(++lctx.anon_counter);
            sym = new_Sym(fn_name.c_str());
            sym->is_fun = 1;
          } else {
            sym = new_local(lctx, binder->text.c_str());
            if (lctx.resolved && lctx.resolved->is_boxed(binder)) {
              lctx.boxed_syms.insert(sym);
            }
          }
          attach_loc(sym, binder);
          inner.bind(binder->text, binder->scopes, sym);
          note_binder(lctx, binder, sym);
          defs.push_back(DefSlot{.def_node = u, .lam_node = lam_node, .sym = sym});
        }
      }

      // Compute per-`def` capture sets via a call-graph fixpoint within this Seq
      // block so capture-free siblings remain plain functions while mutually
      // recursive siblings that transitively reach a capture agree on hidden args.
      std::unordered_map<Sym *, size_t> sibling_defs;
      for (size_t di = 0; di < defs.size(); ++di) {
        if (defs[di].lam_node) sibling_defs[defs[di].sym] = di;
      }
      std::vector<std::vector<CapturedVar>> per_def_caps(defs.size());
      std::vector<std::unordered_set<Sym *>> per_def_seen(defs.size());
      std::vector<std::unordered_set<size_t>> per_def_calls(defs.size());
      for (size_t di = 0; di < defs.size(); ++di) {
        const DefSlot &slot = defs[di];
        if (!slot.lam_node) continue;
        std::vector<const syntax::SyntaxObj *> pnodes;
        collect_params(slot.lam_node->children[static_cast<size_t>(slot.lam_node->core.bind)],
                       pnodes);
        const syntax::SyntaxObj *bnode =
            slot.lam_node->children[static_cast<size_t>(slot.lam_node->core.body)];
        std::unordered_set<uint64_t> local_b;
        for (const syntax::SyntaxObj *pn : pnodes) local_b.insert(pn->node_id);
        collect_local_binder_ids(bnode, local_b);
        if (!collect_free_captures(bnode, inner, lctx, local_b, per_def_caps[di], per_def_seen[di],
                                   &sibling_defs, &per_def_calls[di])) {
          return nullptr;
        }
      }
      bool changed = true;
      while (changed) {
        changed = false;
        for (size_t di = 0; di < defs.size(); ++di) {
          if (!defs[di].lam_node) continue;
          for (size_t dj : per_def_calls[di]) {
            for (const auto &cap : per_def_caps[dj]) {
              if (per_def_seen[di].insert(cap.outer_sym).second) {
                per_def_caps[di].push_back(cap);
                changed = true;
              }
            }
          }
        }
      }
      for (size_t di = 0; di < defs.size(); ++di) {
        if (defs[di].lam_node && !per_def_caps[di].empty()) {
          lctx.rec_self_caps[defs[di].sym] = per_def_caps[di];
        }
      }

      // Pass 2a: lower all non-lambda `def` initializers first so closures in
      // Pass 2b capture already-initialized locals (e.g. `def secret = 1;`).
      // `import_alias` bindings are lowered here too, in statement order (an
      // imported module's statements precede its importer's), so an importer's
      // `def v = imported_f(1);` sees the alias initialized -- except an alias
      // of a capturing lambda, which must copy the closure lowered in Pass 2b.
      std::vector<Sym *> lowered_lam_vals(defs.size(), nullptr);
      std::unordered_map<Sym *, Sym *> raw_to_lowered_lam;
      auto lower_def_lambda = [&](size_t di) -> bool {
        const DefSlot &slot = defs[di];
        const syntax::SyntaxObj *binder = unwrap_ident_node(
            slot.def_node->children[static_cast<size_t>(slot.def_node->core.bind)]);
        Sym *lam_val = lower_lambda(slot.lam_node, code, inner, lctx, slot.sym, binder,
                                    per_def_caps[di].empty() ? nullptr : &per_def_caps[di]);
        if (!lam_val) {
          for (const DefSlot &ds : defs) {
            if (ds.lam_node) lctx.rec_self_caps.erase(ds.sym);
          }
          return false;
        }
        lowered_lam_vals[di] = lam_val;
        raw_to_lowered_lam[slot.sym] = lam_val;
        return true;
      };
      std::unordered_map<Sym *, size_t> def_index;
      for (size_t di = 0; di < defs.size(); ++di) def_index[defs[di].sym] = di;
      std::vector<bool> alias_lowered_early(defs.size(), false);
      std::vector<bool> deferred_val_def(defs.size(), false);
      for (size_t di = 0; di < defs.size(); ++di) {
        const DefSlot &slot = defs[di];
        if (slot.lam_node) continue;
        if (slot.def_node->symbol == "import_alias") {
          const syntax::SyntaxObj *target_id = unwrap_ident_node(
              slot.def_node->children[static_cast<size_t>(slot.def_node->core.rhs)]);
          auto target = target_id ? inner.resolve(target_id->text, target_id->scopes)
                                  : std::nullopt;
          if (!target) continue;  // reported when lowered in Pass 2b
          std::optional<size_t> arity;
          if (auto ti = def_index.find(*target); ti != def_index.end()) {
            const DefSlot &tslot = defs[ti->second];
            if (tslot.lam_node) {
              if (!per_def_caps[ti->second].empty() && !lowered_lam_vals[ti->second]) {
                // A capturing lambda can be lowered here, ahead of Pass 2b,
                // only if every def it captures is already initialized.
                bool caps_ready = true;
                for (const auto &cap : per_def_caps[ti->second]) {
                  auto ci = def_index.find(cap.outer_sym);
                  if (ci == def_index.end()) continue;  // bound outside this block
                  const DefSlot &cslot = defs[ci->second];
                  if (ci->second >= di || cslot.lam_node ||
                      (cslot.def_node->symbol == "import_alias" &&
                       !alias_lowered_early[ci->second])) {
                    caps_ready = false;
                    break;
                  }
                }
                if (!caps_ready) continue;
                if (!lower_def_lambda(ti->second)) return nullptr;
              }
              std::vector<const syntax::SyntaxObj *> pnodes;
              collect_params(
                  tslot.lam_node->children[static_cast<size_t>(tslot.lam_node->core.bind)],
                  pnodes);
              arity = pnodes.size();
            } else if (tslot.def_node->symbol == "import_alias" &&
                       !alias_lowered_early[ti->second]) {
              continue;
            }
          }
          Sym *rhs_val = lower_expr(
              slot.def_node->children[static_cast<size_t>(slot.def_node->core.rhs)], code, inner,
              lctx);
          if (!rhs_val) return nullptr;
          if (auto lit = raw_to_lowered_lam.find(rhs_val); lit != raw_to_lowered_lam.end()) {
            rhs_val = lit->second;
          }
          Code *mv = if1_move(if1, code, rhs_val, slot.sym);
          attach_loc(mv, slot.def_node, slot.sym);
          if (arity) {
            lctx.fn_arity[slot.sym] = *arity;
          } else if (auto ait = lctx.fn_arity.find(*target); ait != lctx.fn_arity.end()) {
            lctx.fn_arity[slot.sym] = ait->second;
          }
          alias_lowered_early[di] = true;
          continue;
        }
        // Defer a bare-ident `def g = f` whose target is a capturing sibling
        // lambda not yet lowered in Pass 2b, so `g` receives `f`'s closure
        // rather than `f`'s raw un-closed function symbol.
        if (const syntax::SyntaxObj *rhs_id = unwrap_ident_node(
                slot.def_node->children[static_cast<size_t>(slot.def_node->core.rhs)])) {
          if (auto target = inner.resolve(rhs_id->text, rhs_id->scopes)) {
            if (auto ti = def_index.find(*target);
                ti != def_index.end() && defs[ti->second].lam_node &&
                !per_def_caps[ti->second].empty() && !lowered_lam_vals[ti->second]) {
              deferred_val_def[di] = true;
              continue;
            }
          }
        }
        const syntax::SyntaxObj *binder =
            unwrap_ident_node(slot.def_node->children[static_cast<size_t>(slot.def_node->core.bind)]);
        Sym *rhs_val = lower_expr(
            slot.def_node->children[static_cast<size_t>(slot.def_node->core.rhs)], code, inner,
            lctx);
        if (!rhs_val) return nullptr;
        if (auto lit = raw_to_lowered_lam.find(rhs_val); lit != raw_to_lowered_lam.end()) {
          rhs_val = lit->second;
        }
        if (lctx.resolved && lctx.resolved->is_boxed(binder)) {
          Sym *box = make_box(rhs_val, slot.def_node, code, lctx);
          Code *mv = if1_move(if1, code, box, slot.sym);
          attach_loc(mv, slot.def_node, slot.sym);
          lctx.boxed_syms.insert(slot.sym);
        } else {
          Code *mv = if1_move(if1, code, rhs_val, slot.sym);
          attach_loc(mv, slot.def_node, slot.sym);
          if (auto ait = lctx.fn_arity.find(rhs_val); ait != lctx.fn_arity.end()) {
            lctx.fn_arity[slot.sym] = ait->second;
          }
        }
      }

      // Pass 2b: lower all `def` lambda bodies and `import_alias` bindings in order
      // (imported modules precede their importers, so exported closures are lowered
      // before an importer's `import_alias` copies them into the importer's scope).
      for (size_t di = 0; di < defs.size(); ++di) {
        const DefSlot &slot = defs[di];
        if (slot.lam_node) {
          if (!lowered_lam_vals[di] && !lower_def_lambda(di)) return nullptr;
        } else if (slot.def_node->symbol == "import_alias" && !alias_lowered_early[di]) {
          Sym *rhs_val = lower_expr(
              slot.def_node->children[static_cast<size_t>(slot.def_node->core.rhs)], code, inner,
              lctx);
          if (!rhs_val) return nullptr;
          if (auto lit = raw_to_lowered_lam.find(rhs_val); lit != raw_to_lowered_lam.end()) {
            rhs_val = lit->second;
          }
          Code *mv = if1_move(if1, code, rhs_val, slot.sym);
          attach_loc(mv, slot.def_node, slot.sym);
          if (auto ait = lctx.fn_arity.find(rhs_val); ait != lctx.fn_arity.end()) {
            lctx.fn_arity[slot.sym] = ait->second;
          }
        }
      }
      for (size_t di = 0; di < defs.size(); ++di) {
        if (!deferred_val_def[di]) continue;
        const DefSlot &slot = defs[di];
        const syntax::SyntaxObj *binder =
            unwrap_ident_node(slot.def_node->children[static_cast<size_t>(slot.def_node->core.bind)]);
        Sym *rhs_val = lower_expr(
            slot.def_node->children[static_cast<size_t>(slot.def_node->core.rhs)], code, inner,
            lctx);
        if (!rhs_val) return nullptr;
        if (auto lit = raw_to_lowered_lam.find(rhs_val); lit != raw_to_lowered_lam.end()) {
          rhs_val = lit->second;
        }
        if (lctx.resolved && lctx.resolved->is_boxed(binder)) {
          Sym *box = make_box(rhs_val, slot.def_node, code, lctx);
          Code *mv = if1_move(if1, code, box, slot.sym);
          attach_loc(mv, slot.def_node, slot.sym);
        } else {
          Code *mv = if1_move(if1, code, rhs_val, slot.sym);
          attach_loc(mv, slot.def_node, slot.sym);
          if (auto ait = lctx.fn_arity.find(rhs_val); ait != lctx.fn_arity.end()) {
            lctx.fn_arity[slot.sym] = ait->second;
          }
        }
      }
      for (const DefSlot &slot : defs) {
        if (slot.lam_node) lctx.rec_self_caps.erase(slot.sym);
      }
      for (size_t di = 0; di < defs.size(); ++di) {
        const DefSlot &slot = defs[di];
        if (!slot.lam_node || !lowered_lam_vals[di] || lowered_lam_vals[di] == slot.sym) continue;
        const syntax::SyntaxObj *binder =
            unwrap_ident_node(slot.def_node->children[static_cast<size_t>(slot.def_node->core.bind)]);
        if (binder) inner.bind(binder->text, binder->scopes, lowered_lam_vals[di]);
        note_binder(lctx, binder, lowered_lam_vals[di]);
      }

      // Pass 2c: lower remaining expression statements in order.
      size_t def_idx = 0;
      Sym *last_val = nullptr;
      for (const syntax::SyntaxObj *s : stmts) {
        const syntax::SyntaxObj *u = s;
        while (u && u->core.kind == CoreFormKind::PassThrough && u->children.size() == 1) {
          u = u->children[0];
        }
        if (u && u->core.kind == CoreFormKind::Define) {
          size_t cur_idx = def_idx++;
          const DefSlot &slot = defs[cur_idx];
          last_val = slot.lam_node ? lowered_lam_vals[cur_idx] : slot.sym;
        } else {
          last_val = lower_expr(u, code, inner, lctx);
          if (!last_val) return nullptr;
        }
      }
      return record(last_val ? last_val : if1_const(if1, sym_int64, "0"));
    }

    case CoreFormKind::Assign: {
      const syntax::SyntaxObj *id =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.lhs)]);
      if (!id) return nullptr;
      auto bound = env.resolve(id->text, id->scopes);
      if (!bound) {
        {
          diag::Builder b(diag::Severity::Error, "resolve", syntax::range_of(id));
          b.printf("unbound identifier '%s'",
                     id->text.c_str());
          print_origin_suffix(b, id);
        }
        return nullptr;
      }
      Sym *rhs = lower_expr(node->children[static_cast<size_t>(node->core.rhs)], code, env, lctx);
      if (!rhs) return nullptr;
      if (lctx.boxed_syms.count(*bound)) {
        box_write(*bound, rhs, node, code, lctx);
      } else if (rhs != *bound) {  // `x = x` moves nothing
        Code *mv = if1_move(if1, code, rhs, *bound);
        attach_loc(mv, node, *bound);
      }
      return record(rhs);
    }

    case CoreFormKind::SetField: {
      Sym *obj = lower_expr(node->children[static_cast<size_t>(node->core.obj)], code, env, lctx);
      if (!obj) return nullptr;
      const syntax::SyntaxObj *fld =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.field)]);
      if (!fld) return nullptr;
      Sym *val = lower_expr(node->children[static_cast<size_t>(node->core.rhs)], code, env, lctx);
      if (!val) return nullptr;
      Sym *res = new_local(lctx);
      attach_loc(res, fld);
      Code *set_send = if1_send(if1, code, 5, 1, sym_operator, obj, sym_setter,
                                if1_make_symbol(if1, fld->text.c_str()), val, res);
      attach_loc(set_send, fld, res);
      // Step 18 W1: the field's name node is the store (its effects: a
      // write); the form's value is the value stored.
      if (lctx.node_syms && fld->node_id != 0) (*lctx.node_syms)[fld->node_id] = res;
      return record(val);
    }

    case CoreFormKind::While: {
      Label *cont = if1_alloc_label(if1);
      Label *brk = if1_alloc_label(if1);
      Code *cond_code = nullptr;
      Sym *cond_sym =
          lower_expr(node->children[static_cast<size_t>(node->core.test)], &cond_code, env, lctx);
      cond_sym = name_literal_condition(
          cond_sym, &cond_code, node->children[static_cast<size_t>(node->core.test)], node,
          "while", lctx);
      if (!cond_sym) return nullptr;
      Code *body_code = nullptr;
      Sym *body_sym =
          lower_expr(node->children[static_cast<size_t>(node->core.body)], &body_code, env, lctx);
      if (!body_sym) return nullptr;
      Code *lp = if1_loop(if1, code, cont, brk, cond_sym, nullptr, cond_code, nullptr, body_code);
      attach_loc(lp, node);
      return record(if1_const(if1, sym_int64, "0"));
    }

    case CoreFormKind::Define:
    case CoreFormKind::UsingSyntax:
    case CoreFormKind::Amb:
      return nullptr;

    case CoreFormKind::None:
      break;
  }

  // Fallback for direct terminal nodes (e.g. unhygienic_ident spliced into templates).
  if (node->is_terminal) {
    const auto &tok = node->text;
    if (tok.size() >= 2 && tok.front() == '"' && tok.back() == '"') {
      std::string unquoted(tok.substr(1, tok.size() - 2));
      return record(if1_const(if1, sym_string, unquoted.c_str(), nullptr, nullptr,
                              static_cast<int>(unquoted.size())));
    }
    if (!tok.empty() && tok[0] >= '0' && tok[0] <= '9') {
      return record(if1_const(if1, sym_int64, tok.c_str()));
    }
    if (auto bound = env.resolve(tok, node->scopes)) {
      if (lctx.boxed_syms.count(*bound)) {
        return record(unbox_read(*bound, node, code, lctx));
      }
      return record(*bound);
    }
    {
      diag::Builder b(diag::Severity::Error, "resolve", syntax::range_of(node));
      b.printf("unbound identifier '%s'",
                 tok.c_str());
      print_origin_suffix(b, node);
    }
    return nullptr;
  }

  // Unwrap untagged single-child non-terminal (e.g. `program -> expr`).
  if (node->children.size() == 1 && !node->children[0]->is_terminal) {
    return record(lower_expr(node->children[0], code, env, lctx));
  }

  {
    diag::Builder b(diag::Severity::Error, "lower", syntax::range_of(node));
    b.printf("unsupported SyntaxObj '%s' with %zu children", node->symbol.c_str(), node->children.size());
    print_origin_suffix(b, node);
  }
  return nullptr;
}

// Purity (Step 14 A4): the IFA functions of the last analysis that are
// impure, computed after it (`compute_purity`) and read by
// `extract_sym_attr` for each call.
std::unordered_set<Fun *> g_impure_funs;

// A function is impure when it
//  1. sends an effectful primitive (IFA's `is_functional`: `print`; a
//     guest `prim` not declared `pure`; a match failure),
//  2. stores into an object (a field or an index) that neither it nor a
//     function it calls created (a store into a record it is building is
//     how a record literal is made: S3),
//  3. assigns a variable of another scope,
//  4. reads state that changes: a variable assigned more than once, or a
//     field of an object some function stores into under rule 2, or
//  5. calls an impure function.
// So a pure call's value depends only on its arguments, and two calls with
// the same arguments can be shared.
// A primitive's call is pure: IFA counts it as functional, and it is not a
// guest `prim` without `pure`.
bool prim_call_is_pure(Code *code) {
  if (!is_functional(if1, code)) return false;
  if (code->prim && code->prim->index == P_prim_primitive && code->rvals.n > 1 && code->rvals[1]->name) {
    PrimRegistry *reg = PrimRegistry::active();
    const PrimitiveHandler *h = reg ? reg->find(code->rvals[1]->name) : nullptr;
    if (h && h->may_have_effects) return false;
  }
  return true;
}

// Step 24: the impure primitives (`println`, a guest `prim` not declared
// `pure`) each contour calls itself, and through what it calls.
std::unordered_map<EntrySet *, std::set<std::string>> g_es_prims_own, g_es_prims;

static void compute_impure_prims(FA *fa) {
  g_es_prims_own.clear();
  g_es_prims.clear();
  for (Fun *f : fa->funs) {
    if (!f) continue;
    std::set<std::string> own;
    for (PNode *pn : f->fa_all_PNodes) {
      if (!pn || !pn->code || pn->code->kind != Code_SEND || !pn->prim) continue;
      if (pn->prim->index != P_prim_primitive || prim_call_is_pure(pn->code)) continue;
      if (pn->code->rvals.n > 1 && pn->code->rvals[1]->name) own.insert(pn->code->rvals[1]->name);
    }
    if (!own.empty())
      for (EntrySet *es : f->ess) if (es) g_es_prims_own[es] = own;
  }
  g_es_prims = g_es_prims_own;
  for (bool grew = true; grew;) {
    grew = false;
    for (Fun *f : fa->funs) {
      if (!f) continue;
      for (EntrySet *es : f->ess) {
        if (!es) continue;
        for (int i = 0; i < es->out_edge_map.n; ++i) {
          Vec<AEdge *> *v = es->out_edge_map.v[i].value;
          if (!es->out_edge_map.v[i].key || !v) continue;
          for (AEdge *e : *v) {
            if (!e || !e->to || e->to == es) continue;
            auto it = g_es_prims.find(e->to);
            if (it == g_es_prims.end()) continue;
            const std::set<std::string> from = it->second;
            for (const std::string &p : from) if (g_es_prims[es].insert(p).second) grew = true;
          }
        }
      }
    }
  }
}

void compute_purity(FA *fa) {
  if (fa) compute_impure_prims(fa);
  g_impure_funs.clear();
  if (!fa) return;
  const bool debug = std::getenv("LANGWB_DEBUG_PURITY") != nullptr;
  std::unordered_map<Fun *, std::string> reason;
  auto mark = [&](Fun *f, std::string why) {
    if (g_impure_funs.insert(f).second) reason[f] = std::move(why);
  };
  // What each function reaches through calls (itself included).
  std::unordered_map<Fun *, std::unordered_set<Fun *>> reach;
  auto reach_of = [&](Fun *f) -> const std::unordered_set<Fun *> & {
    auto it = reach.find(f);
    if (it != reach.end()) return it->second;
    std::unordered_set<Fun *> out{f};
    std::vector<Fun *> work{f};
    while (!work.empty()) {
      Fun *g = work.back();
      work.pop_back();
      Vec<Fun *> callees;
      g->calls_funs(callees);
      for (Fun *h : callees) if (h && out.insert(h).second) work.push_back(h);
    }
    return reach.emplace(f, std::move(out)).first->second;
  };
  auto object_avars = [](Fun *f, Var *obj, auto &&each) {
    for (EntrySet *es : f->ess) {
      if (!es) continue;
      AVar *av = make_AVar(obj, es);
      if (!av || !av->out) continue;
      for (CreationSet *cs : *av->out) if (cs) each(cs);
    }
  };
  auto is_store = [](PNode *pn) {
    return pn->prim && (pn->prim->index == P_prim_setter || pn->prim->index == P_prim_set_index_object);
  };
  auto is_read = [](PNode *pn) {
    return pn->prim && (pn->prim->index == P_prim_period || pn->prim->index == P_prim_index_object);
  };
  // Variables assigned more than once.
  std::unordered_map<Sym *, int> moves;
  for (Fun *f : fa->funs) {
    if (!f) continue;
    for (PNode *pn : f->fa_all_PNodes) {
      if (pn && pn->code && pn->code->kind == Code_MOVE && pn->lvals.n && pn->lvals[0]) {
        ++moves[pn->lvals[0]->sym];
      }
    }
  }
  // Rules 1-3, and the objects stored into from outside (rule 4).
  std::unordered_set<CreationSet *> stored_from_outside;
  for (Fun *f : fa->funs) {
    if (!f || !f->sym) continue;
    for (PNode *pn : f->fa_all_PNodes) {
      if (!pn || !pn->code) continue;
      if (pn->code->kind == Code_MOVE) {
        Sym *target = pn->lvals.n && pn->lvals[0] ? pn->lvals[0]->sym : nullptr;
        if (target && target->in && target->in != f->sym && target->in->is_fun) {
          mark(f, std::string("assigns '") + (target->name ? target->name : "?") + "'");
        }
        continue;
      }
      if (pn->code->kind != Code_SEND) continue;
      if (is_store(pn)) {
        if (pn->rvals.n < 2 || !pn->rvals[1]) continue;
        const auto &mine = reach_of(f);
        object_avars(f, pn->rvals[1], [&](CreationSet *cs) {
          bool own = false;
          for (AVar *d : cs->defs) {
            if (!d) continue;
            own = true;
            EntrySet *es = d->contour_is_entry_set ? static_cast<EntrySet *>(d->contour) : nullptr;
            if (!es || !es->fun || !mine.count(es->fun)) {
              own = false;
              break;
            }
          }
          if (!own) {
            stored_from_outside.insert(cs);
            mark(f, "stores into an object it did not create");
          }
        });
        continue;
      }
      // A return (`reply`) is marked non-functional for IFA's own passes.
      if (pn->prim && pn->prim->index == P_prim_reply) continue;
      // A call of a function is rule 5's.
      if (!pn->prim) continue;
      if (!prim_call_is_pure(pn->code)) {
        const char *name = pn->prim && pn->prim->index == P_prim_primitive && pn->code->rvals.n > 1 &&
                                   pn->code->rvals[1]->name
                               ? pn->code->rvals[1]->name
                               : (pn->prim && pn->prim->name ? pn->prim->name : "?");
        mark(f, std::string("calls '") + name + "'");
      }
    }
  }
  // Rule 4: reads of changing state.
  for (Fun *f : fa->funs) {
    if (!f || !f->sym || g_impure_funs.count(f)) continue;
    for (PNode *pn : f->fa_all_PNodes) {
      if (!pn || !pn->code || g_impure_funs.count(f)) continue;
      if (pn->code->kind == Code_SEND && is_read(pn) && pn->rvals.n > 1 && pn->rvals[1] &&
          !stored_from_outside.empty()) {
        object_avars(f, pn->rvals[1], [&](CreationSet *cs) {
          if (stored_from_outside.count(cs)) mark(f, "reads a field that is stored into");
        });
      }
      for (Var *v : pn->rvals) {
        Sym *s = v ? v->sym : nullptr;
        if (s && s->in && s->in != f->sym && s->in->is_fun && moves[s] > 1) {
          mark(f, std::string("reads '") + (s->name ? s->name : "?") + "', which is assigned");
          break;
        }
      }
    }
  }
  // Rule 5: callers of impure functions, to a fixed point.
  for (bool grew = true; grew;) {
    grew = false;
    for (Fun *f : fa->funs) {
      if (!f || g_impure_funs.count(f)) continue;
      Vec<Fun *> callees;
      f->calls_funs(callees);
      for (Fun *g : callees) {
        if (g && g_impure_funs.count(g)) {
          mark(f, g->sym && g->sym->name ? std::string("calls '") + g->sym->name + "'"
                                         : std::string("calls a function that is not pure"));
          grew = true;
          break;
        }
      }
    }
  }
  if (debug) {
    for (Fun *f : fa->funs) {
      if (!f || !f->sym) continue;
      auto it = reason.find(f);
      std::fprintf(stderr, "purity %s: %s\n", f->sym->name ? f->sym->name : "?",
                   it == reason.end() ? "pure" : it->second.c_str());
    }
  }
}

// Object effects (Step 18 M0, a prototype of W1; docs/STEP18_CONCURRENCY.md).
// For each object group (a CreationSet of a record type): where it is made,
// where it is written after construction, and whether it is unwritten deep
// (neither it nor any group reachable through its fields is written). For
// each contour: the groups it, and every contour it calls, reads and writes.
// A store is construction when its object is the result of a `new` (how a
// constructor call and a record literal lower). Debug output only, under
// LANGWB_DEBUG_EFFECTS.
const syntax::SyntaxObj *code_node(PNode *p);
const syntax::SyntaxObj *ast_node(IFAAST *ast);
void compute_effects(FA *fa, const char *label) {
  if (!fa || !std::getenv("LANGWB_DEBUG_EFFECTS")) return;
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  auto is_record = [](CreationSet *cs) { return cs && cs->sym && cs->sym->type_kind == Type_RECORD; };
  auto where = [](const syntax::SyntaxObj *n) {
    return n ? std::to_string(n->line) + ":" + std::to_string(n->col) : std::string("?");
  };
  auto cs_name = [](CreationSet *cs) {
    return std::string(cs->sym && cs->sym->name ? cs->sym->name : "?") + "#" + std::to_string(cs->id);
  };
  auto visible = [](Var *v, EntrySet *es) {
    if (!v || !v->sym) return false;
    const int depth = v->sym->nesting_depth;
    return !(depth && depth != es->fun->sym->nesting_depth + 1 && es->display.n < depth);
  };
  auto objects = [&](Var *v, EntrySet *es, auto &&each) {
    if (!visible(v, es)) return;
    AVar *av = make_AVar(v, es);
    if (!av || !av->out) return;
    for (CreationSet *cs : *av->out) if (is_record(cs)) each(cs);
  };
  auto is_new = [](Var *v) {
    return v && v->def && v->def->prim && v->def->prim->index == P_prim_new;
  };
  struct Eff {
    std::set<CreationSet *> reads, writes;
  };
  std::unordered_map<EntrySet *, Eff> direct, total;
  std::map<CreationSet *, std::vector<std::string>> written_at;
  std::vector<EntrySet *> all;
  for (Fun *f : fa->funs) {
    if (!f) continue;
    for (EntrySet *es : f->ess) {
      if (!es || !es->fun) continue;
      all.push_back(es);
      Eff &e = direct[es];
      for (PNode *pn : f->fa_all_PNodes) {
        if (!pn || !pn->code || pn->code->kind != Code_SEND || !pn->prim) continue;
        const int k = pn->prim->index;
        if ((k == P_prim_setter || k == P_prim_set_index_object) && pn->rvals.n > 1) {
          if (is_new(pn->rvals[1])) continue;
          objects(pn->rvals[1], es, [&](CreationSet *cs) {
            e.writes.insert(cs);
            auto &w = written_at[cs];
            std::string at = where(code_node(pn)) + " in " + (f->sym && f->sym->name ? f->sym->name : "?");
            if (std::find(w.begin(), w.end(), at) == w.end()) w.push_back(at);
          });
        } else if ((k == P_prim_period || k == P_prim_index_object) && pn->rvals.n > 1) {
          objects(pn->rvals[1], es, [&](CreationSet *cs) { e.reads.insert(cs); });
        }
      }
    }
  }
  // Callees: each contour's own outgoing edges (its incoming `edges` can
  // keep edges from a contour IFA has since split).
  std::unordered_map<EntrySet *, std::set<EntrySet *>> callees;
  for (EntrySet *es : all) {
    for (int i = 0; i < es->out_edge_map.n; ++i) {
      Vec<AEdge *> *v = es->out_edge_map.v[i].value;
      if (!es->out_edge_map.v[i].key || !v) continue;
      for (AEdge *e : *v) if (e && e->to) callees[es].insert(e->to);
    }
  }
  for (EntrySet *es : all) total[es] = direct[es];
  for (bool grew = true; grew;) {
    grew = false;
    for (EntrySet *es : all) {
      Eff &t = total[es];
      for (EntrySet *c : callees[es]) {
        Eff &u = total[c];
        size_t n = t.reads.size() + t.writes.size();
        t.reads.insert(u.reads.begin(), u.reads.end());
        t.writes.insert(u.writes.begin(), u.writes.end());
        if (t.reads.size() + t.writes.size() != n) grew = true;
      }
    }
  }
  // Groups, with what their fields may hold.
  std::map<int, CreationSet *> groups;
  for (CreationSet *cs : fa->css) if (is_record(cs)) groups[cs->id] = cs;
  std::map<CreationSet *, std::set<CreationSet *>> holds;
  for (auto &[id, cs] : groups) {
    for (AVar *fv : cs->vars) {
      if (!fv || !fv->out) continue;
      for (CreationSet *x : *fv->out) if (is_record(x)) holds[cs].insert(x);
    }
  }
  std::set<CreationSet *> written_deep;
  for (auto &[cs, w] : written_at) written_deep.insert(cs);
  for (bool grew = true; grew;) {
    grew = false;
    for (auto &[id, cs] : groups) {
      if (written_deep.count(cs)) continue;
      for (CreationSet *x : holds[cs]) {
        if (written_deep.count(x)) {
          written_deep.insert(cs);
          grew = true;
          break;
        }
      }
    }
  }
  clock_gettime(CLOCK_MONOTONIC, &t1);
  std::fprintf(stderr, "effects after %s: %zu groups, %zu contours, %.2f ms\n", label ? label : "?", groups.size(),
               all.size(), (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) * 1e-6);
  for (auto &[id, cs] : groups) {
    std::string made;
    std::set<std::string> seen;
    for (AVar *d : cs->defs) {
      if (!d || !d->var) continue;
      std::string at = where(code_node(d->var->def));
      if (seen.insert(at).second) made += (made.empty() ? "" : " ") + at;
    }
    std::string holds_s;
    for (CreationSet *x : holds[cs]) holds_s += " " + cs_name(x);
    std::fprintf(stderr, "  group %s made at [%s] holds [%s ] %s", cs_name(cs).c_str(), made.c_str(),
                 holds_s.c_str(), written_deep.count(cs) ? "written" : "UNWRITTEN");
    auto it = written_at.find(cs);
    if (it != written_at.end()) {
      std::fprintf(stderr, " at");
      for (auto &w : it->second) std::fprintf(stderr, " [%s]", w.c_str());
    }
    std::fprintf(stderr, "\n");
  }
  for (EntrySet *es : all) {
    const Eff &t = total[es];
    if (t.reads.empty() && t.writes.empty()) continue;
    std::string r, w;
    for (CreationSet *cs : t.reads) r += " " + cs_name(cs);
    for (CreationSet *cs : t.writes) w += " " + cs_name(cs);
    const syntax::SyntaxObj *at = es->fun->sym ? ast_node(es->fun->sym->ast) : nullptr;
    std::string cs_;
    for (EntrySet *c : callees[es]) cs_ += " es" + std::to_string(c->id);
    std::fprintf(stderr, "  contour %s/es%d (%s) reads [%s ] writes [%s ] calls [%s ]\n",
                 es->fun->sym && es->fun->sym->name ? es->fun->sym->name : "?", es->id, where(at).c_str(),
                 r.c_str(), w.c_str(), cs_.c_str());
  }
}

// Unwritten objects (Step 18 W1, rule 8; docs/STEP18_CONCURRENCY.md §4).
// Which object groups (CreationSets of record types) are written after
// construction anywhere in the program, and which reach a written one
// through their fields. A store is construction when its object is the
// result of a `new` (how a constructor call and a record literal lower).
// For each written group, its first write (by function and node order);
// for each group written deep, a written group it reaches (itself if it is
// written). Per contour, the groups it writes directly, so a query can
// name the call that reaches a write.
struct UnwrittenWrite {
  PNode *pn = nullptr;
  EntrySet *es = nullptr;
};
std::unordered_map<CreationSet *, UnwrittenWrite> g_cs_write;
std::unordered_map<CreationSet *, CreationSet *> g_cs_written_deep;
std::unordered_map<EntrySet *, std::set<CreationSet *>> g_es_writes;
// Step 18 W1: each contour's reads and writes of record groups, through
// what it calls, with an access each (the first found).
struct EsEffect {
  PNode *read = nullptr, *write = nullptr;
  // Step 20 M4: a read whose node the language marked (`effect_tag`): an
  // effect of its own, so a check can tell a lock from a drop's read.
  PNode *tagged = nullptr;
  std::set<std::string> fields;  // written, by name (Step 24)
};
// The field a store writes; "[]" for an element.
static std::string written_field(PNode *pn) {
  if (pn->prim->index != P_prim_setter || pn->rvals.n < 5 || !pn->rvals[3] || !pn->rvals[3]->sym) return "[]";
  const char *n = pn->rvals[3]->sym->name;
  return n ? n : "[]";
}
static bool effect_tagged(PNode *pn);
std::unordered_map<EntrySet *, std::map<CreationSet *, EsEffect>> g_es_direct, g_es_total;

static bool is_record_cs(CreationSet *cs) { return cs && cs->sym && cs->sym->type_kind == Type_RECORD; }

// Step 19: the record groups each group's fields may hold, by id
// (`analysis_group_reaches`).
std::unordered_map<int, std::set<int>> g_group_holds;

void compute_unwritten(FA *fa) {
  g_cs_write.clear();
  g_cs_written_deep.clear();
  g_es_writes.clear();
  g_group_holds.clear();
  if (!fa) return;
  for (CreationSet *cs : fa->css) {
    if (!is_record_cs(cs)) continue;
    for (AVar *fv : cs->vars) {
      if (!fv || !fv->out) continue;
      for (CreationSet *x : *fv->out)
        if (is_record_cs(x)) g_group_holds[cs->id].insert(x->id);
    }
  }
  auto visible = [](Var *v, EntrySet *es) {
    if (!v || !v->sym) return false;
    const int depth = v->sym->nesting_depth;
    return !(depth && depth != es->fun->sym->nesting_depth + 1 && es->display.n < depth);
  };
  auto is_new = [](Var *v) { return v && v->def && v->def->prim && v->def->prim->index == P_prim_new; };
  for (Fun *f : fa->funs) {
    if (!f) continue;
    for (EntrySet *es : f->ess) {
      if (!es || !es->fun) continue;
      for (PNode *pn : f->fa_all_PNodes) {
        if (!pn || !pn->code || pn->code->kind != Code_SEND || !pn->prim) continue;
        const int k = pn->prim->index;
        if ((k != P_prim_setter && k != P_prim_set_index_object) || pn->rvals.n < 2) continue;
        Var *obj = pn->rvals[1];
        if (is_new(obj) || !visible(obj, es)) continue;
        AVar *av = make_AVar(obj, es);
        if (!av || !av->out) continue;
        for (CreationSet *cs : *av->out) {
          if (!is_record_cs(cs)) continue;
          g_es_writes[es].insert(cs);
          g_cs_write.emplace(cs, UnwrittenWrite{pn, es});
        }
      }
    }
  }
  // Reads, and each contour's effects through its callees, to a fixed point.
  g_es_direct.clear();
  g_es_total.clear();
  for (Fun *f : fa->funs) {
    if (!f) continue;
    for (EntrySet *es : f->ess) {
      if (!es || !es->fun) continue;
      auto &d = g_es_direct[es];
      for (PNode *pn : f->fa_all_PNodes) {
        if (!pn || !pn->code || pn->code->kind != Code_SEND || !pn->prim || pn->rvals.n < 2) continue;
        const int k = pn->prim->index;
        const bool rd = k == P_prim_period || k == P_prim_index_object;
        const bool wr = (k == P_prim_setter || k == P_prim_set_index_object) && !is_new(pn->rvals[1]);
        if ((!rd && !wr) || !visible(pn->rvals[1], es)) continue;
        AVar *av = make_AVar(pn->rvals[1], es);
        if (!av || !av->out) continue;
        for (CreationSet *cs : *av->out) {
          if (!is_record_cs(cs)) continue;
          EsEffect &e = d[cs];
          if (rd && effect_tagged(pn)) { if (!e.tagged) e.tagged = pn; continue; }
          if (rd && !e.read) e.read = pn;
          if (wr && !e.write) e.write = pn;
          if (wr) e.fields.insert(written_field(pn));
        }
      }
    }
  }
  for (auto &[es, d] : g_es_direct) g_es_total[es] = d;
  for (bool grew = true; grew;) {
    grew = false;
    for (auto &[es, t] : g_es_total) {
      for (int i = 0; i < es->out_edge_map.n; ++i) {
        Vec<AEdge *> *v = es->out_edge_map.v[i].value;
        if (!es->out_edge_map.v[i].key || !v) continue;
        for (AEdge *e : *v) {
          if (!e || !e->to || e->to == es) continue;
          auto it = g_es_total.find(e->to);
          if (it == g_es_total.end()) continue;
          for (auto &[cs, ce] : it->second) {
            EsEffect &x = t[cs];
            if (ce.read && !x.read) { x.read = ce.read; grew = true; }
            if (ce.write && !x.write) { x.write = ce.write; grew = true; }
            if (ce.tagged && !x.tagged) { x.tagged = ce.tagged; grew = true; }
            for (const std::string &fl : ce.fields)
              if (x.fields.insert(fl).second) grew = true;
          }
        }
      }
    }
  }
  for (auto &[cs, w] : g_cs_write) g_cs_written_deep[cs] = cs;
  // Deep: a group whose fields may hold a group written deep, to a fixed
  // point (fields are the CreationSet's `vars`).
  for (bool grew = true; grew;) {
    grew = false;
    for (CreationSet *cs : fa->css) {
      if (!is_record_cs(cs) || g_cs_written_deep.count(cs)) continue;
      for (AVar *fv : cs->vars) {
        if (!fv || !fv->out) continue;
        for (CreationSet *x : *fv->out) {
          auto it = g_cs_written_deep.find(x);
          if (it == g_cs_written_deep.end()) continue;
          g_cs_written_deep[cs] = it->second;
          grew = true;
          break;
        }
        if (g_cs_written_deep.count(cs)) break;
      }
    }
  }
}

// The call in contour `from` through which the program reaches a write
// into `target`: the first edge out of `from` on a shortest path of calls
// to a contour that writes it. Null when `from` writes it itself, or no
// call of `from` reaches a write.
static PNode *unwritten_call_from(EntrySet *from, CreationSet *target) {
  if (!from) return nullptr;
  auto writes = [&](EntrySet *es) {
    auto it = g_es_writes.find(es);
    return it != g_es_writes.end() && it->second.count(target);
  };
  if (writes(from)) return nullptr;
  std::unordered_map<EntrySet *, PNode *> first;  // contour -> the call out of `from` that reached it
  std::vector<EntrySet *> work;
  auto out = [](EntrySet *es, auto &&each) {
    for (int i = 0; i < es->out_edge_map.n; ++i) {
      Vec<AEdge *> *v = es->out_edge_map.v[i].value;
      if (!es->out_edge_map.v[i].key || !v) continue;
      for (AEdge *e : *v)
        if (e && e->to) each(e);
    }
  };
  out(from, [&](AEdge *e) {
    if (!first.count(e->to)) {
      first[e->to] = e->pnode;
      work.push_back(e->to);
    }
  });
  for (size_t i = 0; i < work.size(); ++i) {
    EntrySet *es = work[i];
    if (writes(es)) return first[es];
    out(es, [&](AEdge *e) {
      if (!first.count(e->to)) {
        first[e->to] = first[es];
        work.push_back(e->to);
      }
    });
  }
  return nullptr;
}

// "Node" for `Node::Node`, "Cons" for `List::Cons`, "record" for a record literal's type.
static std::string unwritten_type_shown(CreationSet *cs) {
  std::string n = cs && cs->sym && cs->sym->name ? cs->sym->name : "?";
  if (n.rfind("record", 0) == 0) return "record";
  size_t c = n.rfind("::");
  return c == std::string::npos ? n : n.substr(c + 2);
}

// Parameter modes (Step 17 M0, a prototype of W1; docs/STEP17_OWNERSHIP.md).
// For each contour (EntrySet) of each function, what it does with each
// positional parameter's value, as ownership sees it:
//  - keep (2): the value itself (an alias of the parameter) is stored into
//    an object other than the parameter's own, returned, assigned to a
//    variable of another scope, or passed to a parameter that keeps it;
//  - write (1): an object reachable from the parameter is stored into, or
//    a part of it (a value loaded from its fields) is moved somewhere
//    (stored, returned, kept): a move out of a structure the caller lent;
//  - read (0): otherwise.
// Only values of record types (records and ADT variants) count: numbers,
// strings and functions are copied. `returns` says the parameter's value
// may be in the result, so a caller treats the call's result as derived
// from that argument. Flow-insensitive within a function (as IFA is);
// computed per EntrySet, to a fixed point over the call graph.
enum ParamMode : int { PM_Read = 0, PM_Write = 1, PM_Keep = 2 };
struct ParamModeInfo {
  int mode = PM_Read;
  bool returns = false;
  bool returns_held = false;  // only inside a new object the result is
  // Step 17 M5 (W8 a): the result is a borrow of it: 1 shared, 2 mutable.
  int returns_borrow = 0;
  std::string reason;
  // FO-33: how indirect the reason is (0: it is stored, passed or returned
  // itself; 1: only inside the result): at one mode the nearest one wins.
  int reason_rank = 0;
  // Step 17 M2: where: the store, return or call that made the mode.
  const syntax::SyntaxObj *site = nullptr;
  // It may hold a record (a value ownership moves); else its mode says
  // nothing (numbers, strings and functions are copied).
  bool owned = false;
  // Kept because the function takes it apart (Step 22 M3).
  bool apart = false;
};
const syntax::SyntaxObj *code_node(PNode *p);
const syntax::SyntaxObj *ast_node(IFAAST *ast);

std::unordered_set<const syntax::SyntaxObj *> g_copy_results;
std::unordered_map<const syntax::SyntaxObj *, uint64_t> g_kept_args;
std::unordered_map<const syntax::SyntaxObj *, std::string> g_kept_says;
std::unordered_map<const syntax::SyntaxObj *, std::pair<int, int>> g_lent_results;

// `closure_is(v, id)` (FO-40): a function is identified by the node it is
// written at, which IFA's clones of it share and which stays the same when
// the program is lowered again (`analysis_function_id`). 0: none.
int64_t fun_origin_id(Fun *g) {
  const syntax::SyntaxObj *at = g && g->sym ? ast_node(g->sym->ast) : nullptr;
  return at ? static_cast<int64_t>(at->node_id) : 0;
}
// Whether value `cs` is a function, or a closure of one, written at `id`.
bool closure_test_holds(int64_t id, CreationSet *cs) {
  if (!cs || !cs->sym) return false;
  if (cs->sym->fun) return fun_origin_id(cs->sym->fun) == id;
  if (cs->sym == sym_closure && cs->vars.n > 0 && cs->vars[0] && cs->vars[0]->out) {
    for (CreationSet *f : *cs->vars[0]->out)
      if (f && f->sym && f->sym->fun && fun_origin_id(f->sym->fun) == id) return true;
  }
  return false;
}
// A type member's function (a plain function, or a closure type's), as
// code generation sees the value's type.
Fun *member_fun(Sym *m) {
  if (!m) return nullptr;
  if (m->fun) return m->fun;
  if (m->type_kind == Type_FUN && m->has.n) {
    Sym *h0 = m->has[0];
    if (h0) return h0->fun ? h0->fun : (h0->type ? h0->type->fun : nullptr);
  }
  return nullptr;
}
int64_t const_id(Sym *s) {
  if (!s || !s->is_constant) return 0;
  if (s->imm.const_kind == IF1_NUM_KIND_INT) return s->imm.v_int64;
  return s->constant ? std::strtoll(s->constant, nullptr, 10) : 0;
}
}  // namespace

// Step 17 M5: `transfer_result_lends(k, mutable)`: the call's result is
// argument `k`, lent.
void note_result_lends(PNode *pn, int k, int how) {
  if (const syntax::SyntaxObj *n = code_node(pn)) g_lent_results[n] = {k, how};
}
int lent_result(PNode *pn, int *how) {
  const syntax::SyntaxObj *n = code_node(pn);
  auto it = n ? g_lent_results.find(n) : g_lent_results.end();
  if (it == g_lent_results.end()) return -1;
  *how = it->second.second;
  return it->second.first;
}
void note_result_is_copy(PNode *pn) {
  if (const syntax::SyntaxObj *n = code_node(pn)) g_copy_results.insert(n);
}
bool result_is_copy(PNode *pn) {
  const syntax::SyntaxObj *n = code_node(pn);
  return n && g_copy_results.count(n);
}
void clear_result_copies() {
  g_copy_results.clear();
  g_kept_args.clear();
  g_kept_says.clear();
  g_lent_results.clear();
}
// Step 17 M4: `transfer_keeps(k)`: the primitive call keeps argument `k`.
void note_keeps_argument(PNode *pn, int k) {
  if (const syntax::SyntaxObj *n = code_node(pn)) {
    if (k >= 0 && k < 64) g_kept_args[n] |= uint64_t{1} << k;
  }
}
void note_keeps_argument_as(PNode *pn, int k, const char *says) {
  note_keeps_argument(pn, k);
  if (const syntax::SyntaxObj *n = code_node(pn); n && says && *says) g_kept_says[n] = says;
}
// What a reason says of a primitive that keeps (`transfer_keeps_as`), or "".
std::string kept_says(PNode *pn) {
  const syntax::SyntaxObj *n = code_node(pn);
  auto it = n ? g_kept_says.find(n) : g_kept_says.end();
  return it != g_kept_says.end() ? it->second : std::string();
}
uint64_t kept_arguments(PNode *pn) {
  const syntax::SyntaxObj *n = code_node(pn);
  auto it = n ? g_kept_args.find(n) : g_kept_args.end();
  return it != g_kept_args.end() ? it->second : 0;
}
namespace {

// A function as messages name it: `push`, or for a closure, which has no
// name, "the function at 12:5" (Step 17 M2).
std::string fun_shown(Fun *g, bool quoted) {
  std::string n = g && g->sym && g->sym->name ? display_names_in(g->sym->name) : std::string("function");
  if (n == "function" && g && g->sym) {
    if (const syntax::SyntaxObj *at = ast_node(g->sym->ast); at && at->line > 0) {
      return "the function at " + std::to_string(at->line) + ":" + std::to_string(at->col);
    }
  }
  return quoted ? "'" + n + "'" : n;
}
// ---------------------------------------------------------------------------
// Integer ranges (Step 21; docs/STEP21_INT_RANGES.md): a pass over every
// contour, to a fixed point over calls, results and record fields.
// `LANGWB_DEBUG_RANGES=1` prints each division's divisor (`=2`: every
// variable too; `=3`: every `+ - *`, and whether it may wrap) and the time; `LANGWB_CHECK_RANGES=1` tests the ranges as
// the program runs (`wb_range_probe`).
struct IntRange {
  int64_t lo = 1, hi = 0;  // empty when lo > hi: not reached
  bool nz = false;         // not zero, which an interval around 0 can't say
  bool empty() const { return lo > hi; }
  static IntRange full() { return {INT64_MIN, INT64_MAX, false}; }
  static IntRange of(int64_t a, int64_t b, bool nz = false) { return IntRange{a, b, nz}.norm(); }
  IntRange norm() const {
    IntRange r = *this;
    if (r.lo > 0 || r.hi < 0) r.nz = true;
    if (r.nz && r.lo == 0) r.lo = 1;
    if (r.nz && r.hi == 0) r.hi = -1;
    if (r.lo > r.hi) return IntRange{};
    return r;
  }
  bool operator==(const IntRange &o) const { return (empty() && o.empty()) || (lo == o.lo && hi == o.hi && nz == o.nz); }
  IntRange join(const IntRange &o) const {
    if (empty()) return o;
    if (o.empty()) return *this;
    return IntRange{std::min(lo, o.lo), std::max(hi, o.hi), nz && o.nz};
  }
  IntRange meet(const IntRange &o) const {
    if (empty() || o.empty()) return IntRange{};
    return IntRange{std::max(lo, o.lo), std::min(hi, o.hi), nz || o.nz}.norm();
  }
  std::string text() const {
    if (empty()) return "unreached";
    auto b = [](int64_t v) { return v == INT64_MIN ? std::string("min") : v == INT64_MAX ? std::string("max") : std::to_string(v); };
    return "[" + b(lo) + ", " + b(hi) + "]" + (nz && lo < 0 && hi > 0 ? " not 0" : "");
  }
};

// `a <op> b` holds: what `a` may be.
IntRange range_where(int op, IntRange a, IntRange b) {
  if (a.empty() || b.empty()) return IntRange{};
  switch (op) {
    case P_prim_equal: return a.meet(b);
    case P_prim_notequal:
      if (b.lo != b.hi) return a;
      if (b.lo == 0) a.nz = true;
      if (a.lo == b.lo && a.lo == a.hi) return IntRange{};
      if (a.lo == b.lo) ++a.lo;
      else if (a.hi == b.lo) --a.hi;
      return a.norm();
    case P_prim_less: return b.hi == INT64_MIN ? IntRange{} : a.meet({INT64_MIN, b.hi - 1, false});
    case P_prim_lessorequal: return a.meet({INT64_MIN, b.hi, false});
    case P_prim_greater: return b.lo == INT64_MAX ? IntRange{} : a.meet({b.lo + 1, INT64_MAX, false});
    case P_prim_greaterorequal: return a.meet({b.lo, INT64_MAX, false});
  }
  return a;
}
int range_op_not(int op) {
  switch (op) {
    case P_prim_equal: return P_prim_notequal;
    case P_prim_notequal: return P_prim_equal;
    case P_prim_less: return P_prim_greaterorequal;
    case P_prim_lessorequal: return P_prim_greater;
    case P_prim_greater: return P_prim_lessorequal;
    case P_prim_greaterorequal: return P_prim_less;
  }
  return -1;
}
int range_op_swap(int op) {
  switch (op) {
    case P_prim_less: return P_prim_greater;
    case P_prim_lessorequal: return P_prim_greaterorequal;
    case P_prim_greater: return P_prim_less;
    case P_prim_greaterorequal: return P_prim_lessorequal;
  }
  return op;
}
// `*wraps`: the result may leave int64 (and is then the full range).
IntRange range_arith(int op, IntRange a, IntRange b, bool *wraps) {
  if (a.empty() || b.empty()) return IntRange{};
  __int128 c[4];
  int n = 0;
  switch (op) {
    case P_prim_add: c[n++] = (__int128)a.lo + b.lo; c[n++] = (__int128)a.hi + b.hi; break;
    case P_prim_subtract: c[n++] = (__int128)a.lo - b.hi; c[n++] = (__int128)a.hi - b.lo; break;
    case P_prim_mult:
      for (int64_t x : {a.lo, a.hi}) for (int64_t y : {b.lo, b.hi}) c[n++] = (__int128)x * y;
      break;
    case P_prim_div: {
      // The divisor's parts on each side of 0 (0 stops the program).
      IntRange out;
      for (IntRange d : {b.meet({1, INT64_MAX, true}), b.meet({INT64_MIN, -1, true})}) {
        if (d.empty()) continue;
        __int128 lo = 0, hi = 0;
        bool first = true;
        for (int64_t x : {a.lo, a.hi}) for (int64_t y : {d.lo, d.hi}) {
          __int128 q = (__int128)x / y;
          if (first || q < lo) lo = q;
          if (first || q > hi) hi = q;
          first = false;
        }
        if (hi > INT64_MAX) { *wraps = true; return IntRange::full(); }
        out = out.join(IntRange::of((int64_t)lo, (int64_t)hi));
      }
      return out;
    }
    case P_prim_mod: {
      // The sign of the dividend, and smaller than the divisor.
      if (b.lo == 0 && b.hi == 0) return IntRange{};
      __int128 m = std::max(b.hi < 0 ? -(__int128)b.hi : (__int128)b.hi, b.lo < 0 ? -(__int128)b.lo : (__int128)b.lo) - 1;
      int64_t k = m > INT64_MAX ? INT64_MAX : (int64_t)m;
      return IntRange::of(a.lo >= 0 ? 0 : std::max(-k, a.lo), a.hi <= 0 ? 0 : std::min(k, a.hi));
    }
    default: return IntRange::full();
  }
  __int128 lo = *std::min_element(c, c + n), hi = *std::max_element(c, c + n);
  if (lo < INT64_MIN || hi > INT64_MAX) { *wraps = true; return IntRange::full(); }
  return IntRange::of((int64_t)lo, (int64_t)hi, op == P_prim_mult && a.nz && b.nz);
}

struct RangePass;
// What the contours share.
struct RangeWorld {
  std::map<int, RangePass *> passes;  // by EntrySet id: a stable order
  std::unordered_map<EntrySet *, RangePass *> of;
  std::map<std::pair<int, std::string>, IntRange> fields;  // by object group
  std::map<std::pair<int, std::string>, int> field_visits;
  std::set<int> untracked;        // groups something else may write
  std::unordered_set<Fun *> external;  // C may call it
  std::vector<int64_t> steps;     // the constants widening stops at
  bool widen = true, grew = false;
  // What call `e` returns given `in`, when only that call counts (set by
  // `RangeAnalysis`); false: use what every call of it returns.
  std::function<bool(AEdge *, const std::unordered_map<Var *, IntRange> &, int, std::vector<IntRange> *)> results_in;
  IntRange toward(IntRange cur, IntRange r) const;
  bool merge(IntRange &cur, IntRange r, int &visits);
};
IntRange RangeWorld::toward(IntRange cur, IntRange r) const {
  if (r.lo < cur.lo) {
    auto it = std::upper_bound(steps.begin(), steps.end(), r.lo);
    r.lo = it == steps.begin() ? INT64_MIN : *std::prev(it);
  }
  if (r.hi > cur.hi) {
    auto it = std::lower_bound(steps.begin(), steps.end(), r.hi);
    r.hi = it == steps.end() ? INT64_MAX : *it;
  }
  return r.norm();
}
// Up: joins `r` into `cur`, widening after a few visits. Down: `r` is all of
// it, and may only shrink `cur`.
bool RangeWorld::merge(IntRange &cur, IntRange r, int &visits) {
  if (widen) {
    r = cur.join(r);
    if (r == cur) return false;
    if (++visits > 3 && !cur.empty()) {
      if (visits > 16) {
        if (r.lo < cur.lo) r.lo = INT64_MIN;
        if (r.hi > cur.hi) r.hi = INT64_MAX;
        r = r.norm();
      } else {
        r = toward(cur, r);
      }
    }
  } else {
    r = r.meet(cur);
    if (r == cur) return false;
  }
  cur = r;
  return grew = true;
}

struct RangePass {
  RangeWorld *w = nullptr;
  Fun *f;
  EntrySet *es;
  std::unordered_map<Var *, IntRange> params;  // the positional formals
  std::unordered_map<Var *, int> param_visits;
  std::vector<IntRange> rets;
  std::vector<int> ret_visits;
  bool called = false;
  int within = 0;  // as one call gives its formals: how many calls deep may follow
  bool stale = true;  // (up) an input changed since it was computed
  std::set<std::pair<int, std::string>> reads;  // the fields it read
  std::vector<PNode *> order;
  std::unordered_map<Var *, IntRange> val;
  std::unordered_map<Var *, int> visits;
  std::unordered_map<Var *, PNode *> def;  // the node (a phi or phy has its own)
  std::unordered_map<Var *, PNode *> host;
  std::unordered_set<PNode *> reached;
  bool grew = false;
  int rounds = 0;

  // What IFA knows: the hull of the constants, when it is only constants.
  IntRange known(Var *v) {
    if (!v) return IntRange::full();
    if (v->sym == sym_true) return IntRange::of(1, 1);
    if (v->sym == sym_false) return IntRange::of(0, 0);
    if (v->sym && v->sym->is_constant && v->sym->imm.const_kind == IF1_NUM_KIND_INT)
      return IntRange::of(v->sym->imm.v_int64, v->sym->imm.v_int64);
    return known(make_AVar(v, es));
  }
  static IntRange known(AVar *av) {
    if (!av || !av->out || !av->out->n) return IntRange::full();
    IntRange r;
    bool nz = true;
    for (CreationSet *cs : *av->out) {
      if (!cs) continue;
      Sym *s = cs->sym;
      if (s && s->is_constant && s->imm.const_kind == IF1_NUM_KIND_INT) {
        r = r.join(IntRange::of(s->imm.v_int64, s->imm.v_int64));
        nz = nz && s->imm.v_int64 != 0;
      } else return IntRange::full();
    }
    if (r.empty()) return IntRange::full();
    r.nz = nz;
    return r.norm();
  }
  IntRange get(Var *v) {
    if (!v) return IntRange::full();
    if (!def.count(v)) {
      auto pit = params.find(v);
      return pit == params.end() ? known(v) : pit->second.meet(known(v));
    }
    auto it = val.find(v);
    return it == val.end() ? IntRange{} : it->second;
  }
  bool is_int(Var *v) {
    AVar *av = v ? make_AVar(v, es) : nullptr;
    if (!av || !av->out || !av->out->n) return false;
    for (CreationSet *cs : *av->out) {
      if (!cs) continue;
      Sym *t = cs->sym && cs->sym->is_constant ? cs->sym->type : cs->sym;
      if (t != sym_int64) return false;
    }
    return true;
  }
  // `true` and `false` are 1 and 0, so a flag decides a branch it is
  // passed to, as a number does.
  bool is_bool(Var *v) {
    if (v && (v->sym == sym_true || v->sym == sym_false)) return true;
    AVar *av = v ? make_AVar(v, es) : nullptr;
    if (!av || !av->out || !av->out->n) return false;
    for (CreationSet *cs : *av->out)
      if (cs && cs->sym != sym_bool && cs->sym != sym_true && cs->sym != sym_false &&
          !(cs->sym && cs->sym->is_constant && cs->sym->type == sym_bool)) return false;
    return true;
  }
  // What flows out of this contour: to a call, a result or a field.
  IntRange out_of(Var *v) { return is_int(v) || is_bool(v) ? get(v) : IntRange::full(); }
  void put(Var *v, IntRange r, bool merge) {
    if (!v) return;
    r = r.meet(known(v));
    IntRange &cur = val[v];
    if (w->widen) {
      r = cur.join(r);
      if (r == cur) return;
      if (merge && ++visits[v] > 3 && !cur.empty()) {
        if (visits[v] > 16) {
          if (r.lo < cur.lo) r.lo = INT64_MIN;
          if (r.hi > cur.hi) r.hi = INT64_MAX;
          r = r.norm();
        } else {
          r = w->toward(cur, r);
        }
      }
    } else {
      r = r.meet(cur);
      if (r == cur) return;
    }
    cur = r;
    grew = true;
  }
  static int succ_index(PNode *pn, PNode *s) {
    for (int i = 0; i < pn->cfg_succ.n; ++i) if (pn->cfg_succ[i] == s) return i;
    return -1;
  }
  // The operands of a comparison or an operator, and its primitive.
  static int op_of(PNode *pn, Var **a, Var **b) {
    if (!pn || !pn->code || pn->code->kind != Code_SEND) return -1;
    if (pn->rvals.n >= 4 && pn->rvals[1] && pn->rvals[1]->sym && pn->rvals[1]->sym->name &&
        pn->rvals[0] && pn->rvals[0]->sym == sym_primitive) {
      const char *n = pn->rvals[1]->sym->name;
      *a = pn->rvals[2];
      *b = pn->rvals[3];
      if (!strcmp(n, "wb_eq")) return P_prim_equal;
      if (!strcmp(n, "wb_ne")) return P_prim_notequal;
      return -1;
    }
    if (!pn->prim || pn->rvals.n != 4) return -1;
    *a = pn->rvals[1];
    *b = pn->rvals[3];
    return pn->prim->index;
  }
  // Can the edge `pn` -> successor `i` be taken?
  bool edge(PNode *pn, int i) {
    if (!reached.count(pn)) return false;
    if (!pn->code || pn->code->kind != Code_IF || pn->cfg_succ.n != 2 || !pn->rvals.n) return true;
    IntRange c = get(pn->rvals[0]);
    if (c.empty()) return false;
    return i == 0 ? !(c.lo == 0 && c.hi == 0) : !c.nz;
  }
  // What `v`, now `r`, may be when `cond` is `truth`.
  IntRange where(Var *cond, bool truth, Var *v, IntRange r, int depth) {
    if (depth > 12 || r.empty() || !cond) return r;
    IntRange c = get(cond);
    if (def.count(cond) && c.empty()) return IntRange{};
    if (truth ? (c.lo == 0 && c.hi == 0) : (!c.empty() && c.nz)) return IntRange{};
    auto it = def.find(cond);
    if (it == def.end()) return r;
    PNode *d = it->second, *h = host[cond];
    if (d != h) {
      if (d->rvals.n == 1) return where(d->rvals[0], truth, v, r, depth + 1);  // a phy: the same value
      // A phi: through each way in that can give `truth`, with the branches
      // on that way (`and` and `or` are nested ifs).
      PNode *vp = nullptr;
      if (auto vi = def.find(v); vi != def.end() && vi->second != h && host[v] == h && vi->second->rvals.n > 1) vp = vi->second;
      IntRange out;
      for (int i = 0; i < d->rvals.n && i < h->cfg_pred.n; ++i) {
        PNode *p = h->cfg_pred[i];
        if (!edge(p, succ_index(p, h))) continue;
        int k = slot(h, p);
        if (k < 0 || k >= d->rvals.n) return r;
        Var *vi = vp && k < vp->rvals.n ? vp->rvals[k] : v;
        IntRange x = vp ? get(vi).meet(r) : r;
        x = where(d->rvals[k], truth, vi, x, depth + 1);
        out = out.join(way_in(p, h, vi, x, depth + 1));
      }
      return out;
    }
    if (!d->code) return r;
    if (d->code->kind == Code_MOVE) {
      for (int i = 0; i < d->lvals.n && i < d->rvals.n; ++i)
        if (d->lvals[i] == cond) return where(d->rvals[i], truth, v, r, depth + 1);
      return r;
    }
    if (d->code->kind == Code_SEND && d->prim && (d->prim->index == P_prim_lnot || d->prim->index == P_prim_not))
      return where(d->rvals[d->rvals.n - 1], !truth, v, r, depth + 1);
    Var *a = nullptr, *b = nullptr;
    int op = op_of(d, &a, &b);
    if (op < 0) return r;
    if (!truth) op = range_op_not(op);
    if (op < 0 || !is_int(a) || !is_int(b)) return r;
    if (same(a, v)) r = range_where(op, r, get(b));
    if (same(b, v)) r = range_where(range_op_swap(op), r, get(a));
    return r;
  }
  // The value a phi at `h` takes on the way in from `p` (in a function IFA
  // copied, `h` still names its ways in by the original's nodes), or -1.
  int slot(PNode *h, PNode *p) {
    PNode *was = nullptr;
    if (auto it = node_was.find(p); it != node_was.end()) was = it->second;
    for (int i = 0; i < h->cfg_pred_index.n; ++i) {
      PNode *k = h->cfg_pred_index.v[i].key;
      if (k && (k == p || k == was)) return h->cfg_pred_index.v[i].value;
    }
    return -1;
  }
  // One value under two names: SSU's splits and moves copy it.
  Var *root(Var *v) {
    for (int n = 0; n < 32; ++n) {
      auto it = def.find(v);
      if (it == def.end()) return v;
      PNode *d = it->second;
      if (d != host[v]) { if (d->rvals.n != 1) return v; v = d->rvals[0]; continue; }
      if (!d->code || d->code->kind != Code_MOVE) return v;
      int i = 0;
      while (i < d->lvals.n && d->lvals[i] != v) ++i;
      if (i >= d->rvals.n) return v;
      v = d->rvals[i];
    }
    return v;
  }
  bool same(Var *a, Var *b) { return a == b || root(a) == root(b); }
  // The branches passed on the only way back from `p` (which goes to `to`).
  IntRange way_in(PNode *p, PNode *to, Var *v, IntRange r, int depth) {
    Var *rv = root(v);
    for (int n = 0; n < 64 && p && !r.empty(); ++n) {
      if (p->code && p->code->kind == Code_IF && p->cfg_succ.n == 2 && p->rvals.n)
        r = where(p->rvals[0], succ_index(p, to) == 0, v, r, depth + 1);
      if (auto h = host.find(rv); h != host.end() && h->second == p) break;
      if (p->cfg_pred.n != 1) break;
      to = p;
      p = p->cfg_pred[0];
    }
    return r;
  }

  void node(PNode *pn) {
    if (pn == f->entry) reached.insert(pn);
    for (PNode *p : pn->cfg_pred) if (p && edge(p, succ_index(p, pn)) && reached.insert(pn).second) grew = true;
    if (!reached.count(pn)) return;
    for (PNode *m : pn->phi) {
      if (!m || !m->lvals.n) continue;
      IntRange r;
      for (PNode *p : pn->cfg_pred) {
        if (!p || !edge(p, succ_index(p, pn))) continue;
        int i = slot(pn, p);
        r = r.join(i >= 0 && i < m->rvals.n ? get(m->rvals[i]) : IntRange::full());
      }
      put(m->lvals[0], r, true);
    }
    if (pn->code && pn->code->kind == Code_MOVE) {
      for (int i = 0; i < pn->lvals.n; ++i) put(pn->lvals[i], i < pn->rvals.n ? get(pn->rvals[i]) : IntRange::full(), false);
    } else if (pn->code && pn->code->kind == Code_SEND) {
      Var *a = nullptr, *b = nullptr;
      int op = op_of(pn, &a, &b);
      IntRange r = IntRange::full();
      bool wraps = false;
      if (op >= 0 && a && b && is_int(a) && is_int(b)) {
        IntRange x = get(a), y = get(b);
        if (range_op_not(op) >= 0) {
          bool may = !range_where(op, x, y).empty(), may_not = !range_where(range_op_not(op), x, y).empty();
          if (op == P_prim_equal && x.nz && y.lo == 0 && y.hi == 0) may = false;
          r = may ? IntRange::of(may_not ? 0 : 1, 1) : may_not ? IntRange::of(0, 0) : IntRange{};
        } else r = range_arith(op, x, y, &wraps);
        if (op == P_prim_mult && !wraps && same(a, b)) r = r.meet({0, INT64_MAX, false});  // a square
      } else if (pn->prim && pn->prim->index == P_prim_period) {
        r = field_read(pn);
      } else if (pn->prim && pn->prim->index == P_prim_setter) {
        if (pn->rvals.n >= 5) field_store(pn);
      }
      // A call: what each function it may reach returns.
      if (!pn->prim || pn->prim->index == P_prim_apply) {
        if (Vec<AEdge *> *edges = edges_at(pn)) {
          bool any = false;
          std::vector<IntRange> got(static_cast<size_t>(pn->lvals.n));
          for (AEdge *e : *edges) {
            if (!e || !e->to) continue;
            auto to = w->of.find(e->to);
            std::vector<IntRange> here;
            const bool only = within > 0 && to != w->of.end() && w->results_in(e, given(e), within - 1, &here);
            for (size_t i = 0; i < got.size(); ++i) {
              IntRange all = to == w->of.end() ? IntRange::full()
                             : i < to->second->rets.size() ? to->second->rets[i] : IntRange{};
              got[i] = got[i].join(!only ? all : i < here.size() ? here[i].meet(all) : IntRange{});
            }
            any = true;
          }
          if (any) {
            for (int i = 0; i < pn->lvals.n; ++i) put(pn->lvals[i], got[static_cast<size_t>(i)], false);
            goto done;
          }
        }
      }
      for (Var *v : pn->lvals) put(v, r, false);
    done:;
    } else {
      for (Var *v : pn->lvals) put(v, IntRange::full(), false);
    }
    for (PNode *m : pn->phy) {
      if (!m || !m->rvals.n) continue;
      IntRange r = get(m->rvals[0]);
      const bool test = pn->code && pn->code->kind == Code_IF && pn->cfg_succ.n == 2 && pn->rvals.n;
      for (int i = 0; i < m->lvals.n; ++i) {
        IntRange x = !edge(pn, i) ? IntRange{} : test ? where(pn->rvals[0], i == 0, m->rvals[0], r, 0) : r;
        put(m->lvals[i], x, false);
      }
    }
  }
  // A function IFA copied: its contours' call edges are keyed by the
  // original's nodes, and hold the original's variables.
  std::unordered_map<PNode *, PNode *> node_was;
  std::unordered_map<Var *, Var *> var_now;
  Vec<AEdge *> *edges_at(PNode *pn) {
    if (Vec<AEdge *> *e = es->out_edge_map.get(pn)) return e;
    auto it = node_was.find(pn);
    return it == node_was.end() ? nullptr : es->out_edge_map.get(it->second);
  }
  static const char *field_name(PNode *pn) {
    return pn->rvals.n > 3 && pn->rvals[3] && pn->rvals[3]->sym ? pn->rvals[3]->sym->name : nullptr;
  }
  IntRange field_read(PNode *pn) {
    const char *name = field_name(pn);
    AVar *o = pn->rvals.n > 1 && pn->rvals[1] ? make_AVar(pn->rvals[1], es) : nullptr;
    if (!name || !o || !o->out || !o->out->n) return IntRange::full();
    IntRange r;
    for (CreationSet *cs : *o->out) {
      if (!cs) continue;
      if (w->untracked.count(cs->id)) return IntRange::full();
      reads.insert({cs->id, name});
      if (auto it = w->fields.find({cs->id, name}); it != w->fields.end()) r = r.join(it->second);
    }
    return r;
  }
  void field_store(PNode *pn) {
    const char *name = field_name(pn);
    AVar *o = make_AVar(pn->rvals[1], es);
    if (!name || !o || !o->out) return;
    Var *x = pn->rvals[pn->rvals.n - 1];
    IntRange r = out_of(x);
    for (CreationSet *cs : *o->out) if (cs) stores.emplace_back(std::make_pair(cs->id, std::string(name)), r);
  }
  std::vector<std::pair<std::pair<int, std::string>, IntRange>> stores;

  void setup() {
    if (f->nmap)
      for (int i = 0; i < f->nmap->n; ++i)
        if (f->nmap->v[i].key && f->nmap->v[i].value) node_was[f->nmap->v[i].value] = f->nmap->v[i].key;
    if (f->vmap)
      for (int i = 0; i < f->vmap->n; ++i)
        if (f->vmap->v[i].key && f->vmap->v[i].value) var_now[f->vmap->v[i].key] = f->vmap->v[i].value;
    for (int i = 0; i < f->positional_arg_positions.n; ++i)
      if (Var *v = f->args.get(f->positional_arg_positions[i])) params[v] = IntRange{};
    std::unordered_set<PNode *> seen;
    std::vector<std::pair<PNode *, int>> st;
    if (f->entry) { st.push_back({f->entry, 0}); seen.insert(f->entry); }
    while (!st.empty()) {
      PNode *p = st.back().first;
      if (st.back().second < p->cfg_succ.n) {
        PNode *s = p->cfg_succ[st.back().second++];
        if (s && seen.insert(s).second) st.push_back({s, 0});
      } else { order.push_back(p); st.pop_back(); }
    }
    std::reverse(order.begin(), order.end());
    for (PNode *p : order) {
      auto note = [&](PNode *m) { for (Var *v : m->lvals) if (v) { def[v] = m; host[v] = p; } };
      for (PNode *m : p->phi) if (m) note(m);
      note(p);
      for (PNode *m : p->phy) if (m) note(m);
      for (Var *v : p->rvals)
        if (v && v->sym && v->sym->is_constant && v->sym->imm.const_kind == IF1_NUM_KIND_INT) {
          int64_t k = v->sym->imm.v_int64;
          w->steps.push_back(k);
          if (k > INT64_MIN) w->steps.push_back(k - 1);
          if (k < INT64_MAX) w->steps.push_back(k + 1);
        }
    }
  }
  void all_params_full() { for (auto &[v, r] : params) r = IntRange::full(); }
  void sweep() { stores.clear(); for (PNode *p : order) node(p); }
  // Up, to this contour's own fixed point.
  void up() { do { grew = false; ++rounds; sweep(); } while (grew); }
  std::vector<IntRange> returned() {
    std::vector<IntRange> out;
    for (PNode *pn : order) {
      if (!reached.count(pn) || !pn->code || pn->code->kind != Code_SEND || !pn->prim || pn->prim->index != P_prim_reply) continue;
      for (int i = 3; i < pn->rvals.n; ++i) {
        if (out.size() <= static_cast<size_t>(i - 3)) out.resize(static_cast<size_t>(i - 2));
        out[static_cast<size_t>(i - 3)] = out[static_cast<size_t>(i - 3)].join(out_of(pn->rvals[i]));
      }
    }
    return out;
  }
  // The callee's formals as call `e` (from this contour) gives them.
  std::unordered_map<Var *, IntRange> given(AEdge *e) {
    std::unordered_map<Var *, IntRange> out;
    Fun *g = e->to->fun;
    for (int i = 0; i < g->positional_arg_positions.n; ++i) {
      MPosition *at = g->positional_arg_positions[i];
      Var *v = g->args.get(at);
      if (!v) continue;
      AVar *a = e->args.get(at);
      Var *x = a && a->contour_is_entry_set && a->contour == es ? a->var : nullptr;
      if (auto it = var_now.find(x); x && it != var_now.end()) x = it->second;
      out[v] = !a ? IntRange::full() : x ? out_of(x) : known(a);
    }
    return out;
  }
  template <class F> void each_call(F &&fn) {
    for (PNode *pn : order) {
      if (!reached.count(pn)) continue;
      if (Vec<AEdge *> *edges = edges_at(pn))
        for (AEdge *e : *edges) if (e && e->to) fn(pn, e);
    }
  }
};

bool new_made(CreationSet *cs) {
  bool any = false;
  for (AVar *d : cs->defs) {
    if (!d) continue;
    any = true;
    if (!d->var || !d->var->def || !d->var->def->prim || d->var->def->prim->index != P_prim_new) return false;
  }
  return any;
}

struct RangeAnalysis {
  RangeWorld w;
  std::vector<std::unique_ptr<RangePass>> own;
  int rounds = 0;
  double ms = 0;
  std::map<std::string, std::vector<IntRange>> answered;  // `results_in`, by contour and arguments
  int answers = 0;

  explicit RangeAnalysis(FA *fa) {
    auto t0 = std::chrono::steady_clock::now();
    for (CreationSet *cs : fa->css) if (cs && !new_made(cs)) w.untracked.insert(cs->id);
    for (Fun *f : fa->funs) {
      if (!f || !f->entry) continue;
      for (EntrySet *es : f->ess) {
        if (!es) continue;
        own.push_back(std::make_unique<RangePass>());
        RangePass *p = own.back().get();
        p->w = &w;
        p->f = f;
        p->es = es;
        w.passes[es->id] = p;
        w.of[es] = p;
        p->setup();
        for (PNode *pn : p->order) outside(pn, es);
      }
    }
    std::sort(w.steps.begin(), w.steps.end());
    w.steps.erase(std::unique(w.steps.begin(), w.steps.end()), w.steps.end());
    Fun *top = if1->top ? if1->top->fun : nullptr;
    for (auto &[id, p] : w.passes)
      if (p->f == top || w.external.count(p->f)) { p->called = true; p->all_params_full(); }
    do { w.grew = false; ++rounds; round(); } while (w.grew);
    w.results_in = [this](AEdge *e, const std::unordered_map<Var *, IntRange> &in, int deep, std::vector<IntRange> *out) {
      RangePass *p = w.of[e->to];
      if (answers > 2000) return false;  // enough: what every call returns is sound too
      std::string key = std::to_string(p->es->id) + "/" + std::to_string(deep);
      for (int i = 0; i < p->f->positional_arg_positions.n; ++i) {
        Var *v = p->f->args.get(p->f->positional_arg_positions[i]);
        auto it = in.find(v);
        key += it == in.end() ? " ?" : " " + it->second.text();
      }
      auto it = answered.find(key);
      if (it == answered.end()) {
        ++answers;
        it = answered.emplace(key, as_called(p, in, deep)->returned()).first;
      }
      *out = it->second;
      return true;
    };
    // Down again, from a sound answer: any number of sweeps is safe.
    w.widen = false;
    for (int i = 0; i < 2; ++i) round();
    ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  }
  // What a node lets code the analysis doesn't see do: call a function it is
  // given, write an object by a computed index.
  void outside(PNode *pn, EntrySet *es) {
    if (!pn->code || pn->code->kind != Code_SEND) return;
    if (pn->prim && pn->prim->index == P_prim_set_index_object && pn->rvals.n > 1) {
      AVar *o = make_AVar(pn->rvals[1], es);
      if (o && o->out) for (CreationSet *cs : *o->out) if (cs) w.untracked.insert(cs->id);
    }
    if (!pn->rvals.n || !pn->rvals[0] || pn->rvals[0]->sym != sym_primitive) return;
    if (pn->prim && (pn->prim->index == P_prim_reply || pn->prim->index == P_prim_new)) return;
    for (int i = 2; i < pn->rvals.n; ++i) {
      AVar *a = pn->rvals[i] ? make_AVar(pn->rvals[i], es) : nullptr;
      if (a && a->out) for (CreationSet *cs : *a->out) function_in(cs, 0);
    }
  }
  void function_in(CreationSet *cs, int depth) {
    if (!cs || depth > 2) return;
    if (cs->sym && cs->sym->is_fun && cs->sym->fun) w.external.insert(cs->sym->fun);
    if (cs->sym == sym_closure || (cs->sym && cs->sym->type == sym_closure))
      for (AVar *v : cs->vars) if (v && v->out) for (CreationSet *x : *v->out) function_in(x, depth + 1);
  }
  void round() {
    std::map<std::pair<int, std::string>, IntRange> stored;
    std::map<RangePass *, std::unordered_map<Var *, IntRange>> passed;
    for (auto &[id, p] : w.passes) {
      // (Up, what an unchanged contour gives was joined in already.)
      if (!p->called || (w.widen && !p->stale)) continue;
      p->stale = false;
      if (w.widen) p->up(); else p->sweep();
      for (auto &[k, r] : p->stores) stored[k] = stored[k].join(r);
      auto ret = p->returned();
      if (p->rets.size() < ret.size()) { p->rets.resize(ret.size()); p->ret_visits.resize(ret.size()); }
      for (size_t i = 0; i < ret.size(); ++i)
        if (w.merge(p->rets[i], ret[i], p->ret_visits[i]))
          for (AEdge *e : p->es->edges)
            if (e) if (auto c = w.of.find(e->from); c != w.of.end()) c->second->stale = true;
      p->each_call([&](PNode *, AEdge *e) {
        auto to = w.of.find(e->to);
        if (to == w.of.end()) return;
        auto &in = passed[to->second];
        for (auto &[v, r] : p->given(e)) in[v] = in[v].join(r);
        if (!to->second->called) to->second->called = w.grew = true;
      });
    }
    for (auto &[k, r] : stored)
      if (w.merge(w.fields[k], r, w.field_visits[k]))
        for (auto &[id, p] : w.passes) if (p->reads.count(k)) p->stale = true;
    for (auto &[q, in] : passed) {
      if (w.external.count(q->f)) continue;
      for (auto &[v, r] : in) if (auto it = q->params.find(v); it != q->params.end() && w.merge(it->second, r, q->param_visits[v])) q->stale = true;
    }
  }
  // A call in which `y`, the divisor at `pn` in contour `p`, is always zero.
  // (`calls_into`: found once, at the first question.)
  struct CallIn { RangePass *from; PNode *at; AEdge *e; };
  std::unordered_map<EntrySet *, std::vector<CallIn>> into;
  bool have_into = false;
  const std::vector<CallIn> &calls_into(RangePass *p) {
    if (!have_into) {
      have_into = true;
      for (auto &[id, c] : w.passes)
        if (c->called) c->each_call([&, c = c](PNode *at, AEdge *e) { into[e->to].push_back({c, at, e}); });
    }
    return into[p->es];
  }
  static bool only_zero(const IntRange &r) { return !r.empty() && r.lo == 0 && r.hi == 0; }
  template <class F> void zero_in_calls(RangePass *p, const std::vector<PNode *> &divisions, F &&found) {
    if (divisions.empty()) return;
    auto look = [&](const std::unordered_map<Var *, IntRange> &in, PNode *at) {
      auto q = as_called(p, in);
      for (PNode *pn : divisions) {
        Var *x = nullptr, *y = nullptr;
        RangePass::op_of(pn, &x, &y);
        if (q->reached.count(pn) && only_zero(q->get(y))) found(pn, at);
      }
    };
    // (The program itself, and what C may call: no call to name.)
    if (p->f == (if1->top ? if1->top->fun : nullptr) || w.external.count(p->f)) look(p->params, nullptr);
    for (const CallIn &c : calls_into(p)) look(c.from->given(c.e), c.at);
  }
  // Contour `p` as one call gives its formals: what is so in that call only,
  // with what the calls in it return then (`deep` calls down): a test may be
  // a function of its own (`if positive(n) { a / n }`).
  std::unique_ptr<RangePass> as_called(RangePass *p, const std::unordered_map<Var *, IntRange> &params, int deep = 3) {
    const bool was_widen = w.widen, was_grew = w.grew;
    auto q = std::make_unique<RangePass>(*p);
    q->within = deep;
    q->val.clear();
    q->visits.clear();
    q->reached.clear();
    q->called = true;
    for (auto &[v, r] : params) if (auto it = q->params.find(v); it != q->params.end()) it->second = r.meet(it->second);
    w.widen = true;
    q->up();
    w.widen = false;
    for (int i = 0; i < 2; ++i) q->sweep();
    w.widen = was_widen;
    w.grew = was_grew;
    return q;
  }
};

// `LANGWB_CHECK_RANGES=1`: `wb_range_probe(v, id)`, written by the lowering at
// operands, results and arguments, tests `v` against its range over every
// contour (`g_probe_ranges`) as the program runs.
std::map<int64_t, IntRange> g_probe_ranges;
void note_probe_ranges() {
  g_probe_ranges.clear();
  if (!g_range_probes) return;
  RangeAnalysis a(pdb->fa);
  for (auto &[id, p] : a.w.passes)
    for (PNode *pn : p->order) {
      if (!pn->code || pn->code->kind != Code_SEND || pn->rvals.n < 4 || !pn->rvals[1] || !pn->rvals[1]->sym ||
          !pn->rvals[1]->sym->name || strcmp(pn->rvals[1]->sym->name, "wb_range_probe")) continue;
      IntRange &r = g_probe_ranges[std::strtoll(pn->rvals[3]->sym->constant, nullptr, 10)];
      if (p->called && p->reached.count(pn)) r = r.join(p->is_int(pn->rvals[2]) ? p->get(pn->rvals[2]) : IntRange::full());
    }
}

void debug_ranges(FA *fa) {
  const char *want = std::getenv("LANGWB_DEBUG_RANGES");
  if (!fa || !want) return;
  RangeAnalysis a(fa);
  int most = 0, sums = 0, kept = 0;
  std::string out;
  auto verdict = [](IntRange r) { return r.empty() ? "" : r.nz ? ": never zero" : r.lo == 0 && r.hi == 0 ? ": ALWAYS ZERO" : ": may be zero"; };
  auto place = [](const syntax::SyntaxObj *at) { return at ? std::to_string(at->line) + ":" + std::to_string(at->col) : std::string("?"); };
  for (auto &[id, p] : a.w.passes) {
    most = std::max(most, p->rounds);
    std::vector<PNode *> open;
    for (PNode *pn : p->order) {
      Var *x = nullptr, *y = nullptr;
      int op = RangePass::op_of(pn, &x, &y);
      if (*want == '2') for (Var *v : pn->lvals) if (v && p->is_int(v)) out += "    " + std::string(v->sym && v->sym->name ? v->sym->name : "_") + " " + p->get(v).text() + "\n";
      if (op < 0 || !x || !y || !p->is_int(x) || !p->is_int(y)) continue;
      const syntax::SyntaxObj *at = code_node(pn);
      if (!at || at->line <= 0) continue;
      const bool on = p->called && p->reached.count(pn);
      if (on && (op == P_prim_add || op == P_prim_subtract || op == P_prim_mult)) {
        bool wraps = false;
        range_arith(op, p->get(x), p->get(y), &wraps);
        ++sums;
        kept += !wraps;
        if (*want == '3')
          out += std::string("  sum ") + (at->file ? at->file : "?") + ":" + place(at) + " " + (op == P_prim_add ? "+" : op == P_prim_subtract ? "-" : "*") +
                 (wraps ? " may wrap: " : " fits: ") + p->get(x).text() + " and " + p->get(y).text() + "\n";
      }
      if (op != P_prim_div && op != P_prim_mod) continue;
      IntRange r = on ? p->get(y) : IntRange{};
      out += "  " + place(at) + " in " + fun_shown(p->f, false) + ": divisor " + r.text() + verdict(r) + "\n";
      if (!r.empty() && !r.nz && !(r.lo == 0 && r.hi == 0)) open.push_back(pn);
    }
    // Where it may be zero: is it always, in some call?
    a.zero_in_calls(p, open, [&, p = p](PNode *pn, PNode *from) {
      out += "  " + place(code_node(pn)) + " in " + fun_shown(p->f, false) + ": ALWAYS ZERO in the call at " + place(code_node(from)) + "\n";
    });
  }
  std::fprintf(stderr, "ranges: %zu contours, at most %d rounds in one, %d over calls, %d of %d + - * can't wrap, %.2f ms\n%s",
               a.w.passes.size(), most, a.rounds, kept, sums, a.ms, out.c_str());
}

// The ranges compile-time code may ask for (`analysis_int_zero`), at the nodes
// of operators' operands and results and calls' arguments and results: where
// a variable is used, since a test before it narrows it. They are the
// places `LANGWB_CHECK_RANGES` tests.
void set_int_attrs(FA *fa, const NodeSymMap &node_syms, const CallSymMap &call_syms, AnalysisAttrs *out) {
  if (!fa || !g_int_ranges) return;
  RangeAnalysis a(fa);
  struct Found { IntRange r; const syntax::SyntaxObj *node = nullptr, *call = nullptr; };
  std::map<uint64_t, Found> found;
  auto add = [&](uint64_t id, const syntax::SyntaxObj *n, RangePass *p, Var *v) {
    Found &f = found[id];
    if (n) f.node = n;
    f.r = f.r.join(p->is_int(v) ? p->get(v) : IntRange::full());
  };
  std::unordered_set<uint64_t> not_int;
  for (auto &[id, p] : a.w.passes) {
    if (!p->called) continue;
    for (PNode *pn : p->order) {
      if (!p->reached.count(pn) || !pn->code || pn->code->kind != Code_SEND) continue;
      Var *x = nullptr, *y = nullptr;
      if (RangePass::op_of(pn, &x, &y) >= 0 && x && y) {
        auto it = g_range_operators.find(code_node(pn));
        if (it == g_range_operators.end()) continue;
        for (auto [n, v] : {std::pair{it->second.lhs, x}, std::pair{it->second.rhs, y},
                            std::pair{it->second.whole, pn->lvals.n ? pn->lvals[0] : nullptr}}) {
          if (!v) continue;
          if (p->is_int(v)) add(n->node_id, n, p, v); else not_int.insert(n->node_id);
        }
        continue;
      }
      if (!pn->lvals.n || !pn->lvals[0]) continue;
      auto it = call_syms.find(pn->lvals[0]->sym);
      if (it == call_syms.end()) continue;
      auto give = [&](uint64_t nid, Var *v) {
        if (p->is_int(v)) add(nid, nullptr, p, v); else not_int.insert(nid);
      };
      give(it->second.call_node_id, pn->lvals[0]);
      for (uint64_t nid : it->second.arg_node_ids) {
        auto s = node_syms.find(nid);
        if (s == node_syms.end()) continue;
        for (Var *v : pn->rvals) if (v && v->sym == s->second) { give(nid, v); break; }
      }
    }
  }
  // A divisor that is zero: always, in some contours, or in some calls of
  // one. Each must be so, and reached, in a call taken by itself: what every
  // call gives, joined, may take a branch no call does.
  std::unordered_set<uint64_t> divisors, confirmed;
  for (auto &[id, p] : a.w.passes) {
    if (!p->called) continue;
    std::vector<PNode *> open;
    for (PNode *pn : p->order) {
      Var *x = nullptr, *y = nullptr;
      int op = RangePass::op_of(pn, &x, &y);
      if ((op != P_prim_div && op != P_prim_mod) || !p->reached.count(pn) || !y || !p->is_int(y)) continue;
      auto it = g_range_operators.find(code_node(pn));
      if (it == g_range_operators.end()) continue;
      Found &f = found[it->second.rhs->node_id];
      divisors.insert(it->second.rhs->node_id);
      const IntRange r = p->get(y);
      if (!f.r.nz && !r.nz) open.push_back(pn);
    }
    a.zero_in_calls(p, open, [&](PNode *pn, PNode *from) {
      const uint64_t rhs = g_range_operators[code_node(pn)].rhs->node_id;
      confirmed.insert(rhs);
      if (Found &f = found[rhs]; from && !f.call && !RangeAnalysis::only_zero(f.r)) f.call = code_node(from);
    });
  }
  for (auto &[id, f] : found) {
    if (f.r.empty() || not_int.count(id)) continue;
    auto set = [&](uint64_t nid) {
      const NodeAttr *have = out->get(nid);
      NodeAttr attr = have ? *have : NodeAttr{};
      attr.int_known = true;
      attr.int_lo = f.r.lo;
      attr.int_hi = f.r.hi;
      attr.int_zero = f.r.nz ? 0 : RangeAnalysis::only_zero(f.r) && (!divisors.count(id) || confirmed.count(id)) ? 1 : 2;
      attr.int_zero_call = f.call;
      out->set(nid, std::move(attr));
    };
    set(id);
    // `(n)` and `n` are one value: hover is on the inner one.
    for (const syntax::SyntaxObj *n = f.node; n && !n->is_terminal;) {
      if (n->children.size() == 1) n = n->children[0];
      else if (n->core.kind == parse::CoreFormKind::Paren && n->core.inner >= 0 &&
               static_cast<size_t>(n->core.inner) < n->children.size()) n = n->children[static_cast<size_t>(n->core.inner)];
      else break;
      if (n && !found.count(n->node_id)) set(n->node_id);
    }
  }
}

std::unordered_map<EntrySet *, std::vector<ParamModeInfo>> g_param_modes;

// `live_only`: what a value with no type gives (code the contour never runs) is
// not followed.
void compute_param_modes_in(FA *fa, bool live_only) {
  g_param_modes.clear();
  if (!fa) return;
  const bool debug = std::getenv("LANGWB_DEBUG_MODES") != nullptr;
  std::vector<EntrySet *> all;
  for (Fun *f : fa->funs) {
    if (!f) continue;
    for (EntrySet *es : f->ess) {
      if (!es || !es->fun) continue;
      all.push_back(es);
      g_param_modes[es].resize(static_cast<size_t>(es->fun->positional_arg_positions.n));
    }
  }
  // A value of a record type in this contour (one that ownership moves).
  auto owned = [](Var *v, EntrySet *es) {
    if (!v || !v->sym || v->sym->is_constant) return false;
    // make_AVar finds a variable of an enclosing function through the
    // contour's display; one this contour can't see (a node list can hold
    // another nesting level's variables) is not counted.
    const int depth = v->sym->nesting_depth;
    if (depth && depth != es->fun->sym->nesting_depth + 1 && es->display.n < depth) return false;
    AVar *av = make_AVar(v, es);
    if (!av || !av->out) return false;
    for (CreationSet *cs : *av->out) {
      if (cs && cs->sym && cs->sym->type_kind == Type_RECORD) return true;
      // A closure that captures (a partial application) holds its
      // captures: storing it keeps them (Step 17 M3).
      if (cs && cs->sym == sym_closure) return true;
    }
    return false;
  };
  // Whether all a variable may hold is closures that own nothing: no record in
  // what they captured. Such a closure is counted, as a string is, so taking
  // it out by `r.f` is a copy, not a move (FV-91). (By `match`, it moves.)
  std::function<bool(AType *, std::set<CreationSet *> &)> owns_none = [&](AType *t, std::set<CreationSet *> &seen) {
    for (CreationSet *cs : *t) {
      if (!cs) continue;
      if (!cs->sym) return false;
      if (cs->sym->type_kind == Type_RECORD) return false;
      if (cs->sym != sym_closure || !seen.insert(cs).second) continue;
      for (int i = 1; i < cs->vars.n; ++i)
        if (cs->vars[i] && cs->vars[i]->out && !owns_none(cs->vars[i]->out, seen)) return false;
    }
    return true;
  };
  auto counted_closure = [&](Var *v, EntrySet *es) {
    if (!owned(v, es)) return false;
    AVar *av = make_AVar(v, es);
    std::set<CreationSet *> seen;
    return owns_none(av->out, seen);
  };
  // Which parameters a variable's value may be (`whole`), may be a part of
  // (`part`), and whether it may be an object this contour made (`fresh`);
  // for a fresh object, which parameters (or their parts) it may hold
  // (`cwhole`, `cpart`), so a value stored into it and the object sunk later
  // count as that value sunk.
  // Arbitrary-width parameter bitset with zero heap allocation for < 64 params.
  struct ParamMask {
    uint64_t lo = 0;
    std::vector<uint64_t> hi;

    void trim() {
      while (!hi.empty() && hi.back() == 0) hi.pop_back();
    }
    static ParamMask bit(int i) {
      ParamMask m;
      if (i < 0) return m;
      if (i < 64) {
        m.lo = uint64_t{1} << i;
      } else {
        size_t w = static_cast<size_t>(i - 64) / 64;
        m.hi.resize(w + 1, 0);
        m.hi[w] = uint64_t{1} << (static_cast<size_t>(i - 64) % 64);
      }
      return m;
    }
    bool any() const { return lo != 0 || !hi.empty(); }
    explicit operator bool() const { return any(); }
    bool test(int i) const {
      if (i < 0) return false;
      if (i < 64) return (lo & (uint64_t{1} << i)) != 0;
      size_t w = static_cast<size_t>(i - 64) / 64;
      return w < hi.size() && (hi[w] & (uint64_t{1} << (static_cast<size_t>(i - 64) % 64))) != 0;
    }
    ParamMask operator|(const ParamMask &o) const {
      ParamMask r;
      r.lo = lo | o.lo;
      size_t n = std::max(hi.size(), o.hi.size());
      if (n > 0) {
        r.hi.resize(n, 0);
        for (size_t i = 0; i < hi.size(); ++i) r.hi[i] |= hi[i];
        for (size_t i = 0; i < o.hi.size(); ++i) r.hi[i] |= o.hi[i];
      }
      return r;
    }
    ParamMask &operator|=(const ParamMask &o) {
      lo |= o.lo;
      if (o.hi.size() > hi.size()) hi.resize(o.hi.size(), 0);
      for (size_t i = 0; i < o.hi.size(); ++i) hi[i] |= o.hi[i];
      return *this;
    }
    ParamMask operator&(const ParamMask &o) const {
      ParamMask r;
      r.lo = lo & o.lo;
      size_t n = std::min(hi.size(), o.hi.size());
      if (n > 0) {
        r.hi.resize(n, 0);
        for (size_t i = 0; i < n; ++i) r.hi[i] = hi[i] & o.hi[i];
        r.trim();
      }
      return r;
    }
    ParamMask &operator&=(const ParamMask &o) {
      lo &= o.lo;
      if (hi.size() > o.hi.size()) hi.resize(o.hi.size());
      for (size_t i = 0; i < hi.size(); ++i) hi[i] &= o.hi[i];
      trim();
      return *this;
    }
    ParamMask and_not(const ParamMask &o) const {
      ParamMask r;
      r.lo = lo & ~o.lo;
      if (!hi.empty()) {
        r.hi = hi;
        size_t n = std::min(r.hi.size(), o.hi.size());
        for (size_t i = 0; i < n; ++i) r.hi[i] &= ~o.hi[i];
        r.trim();
      }
      return r;
    }
    bool operator==(const ParamMask &o) const { return lo == o.lo && hi == o.hi; }
    bool operator!=(const ParamMask &o) const { return !(*this == o); }
  };
  struct Deriv {
    ParamMask whole{}, part{};
    bool fresh = false;
    ParamMask cwhole{}, cpart{};
    // For a part: the parameter and its field it came out of.
    std::set<std::pair<int, std::string>> origin;
    // Step 17 M5 (W8 a): a borrow of it (`transfer_result_lends`): 1
    // shared, 2 mutable. Returning a borrow is not keeping it.
    int lent = 0;
    // The parts of `part` not read by `r.f`: a `match` took them.
    ParamMask taken{};
  };
  auto bit = [](int i) { return ParamMask::bit(i); };
  auto name_of = [](Sym *s) { return s && s->name ? std::string(s->name) : std::string("?"); };

  auto analyze = [&](EntrySet *es) {
    Fun *f = es->fun;
    auto &modes = g_param_modes[es];
    bool changed_modes = false;
    // The node being looked at, for a raised mode's site.
    PNode *at = nullptr;
    auto raise = [&](int i, int m, std::string why, int rank = 0) {
      if (i < 0 || static_cast<size_t>(i) >= modes.size()) return;
      if (modes[i].mode > m) return;
      if (modes[i].mode == m) {
        // FO-33: a nearer reason replaces one found first (the mode is the
        // same, so the analysis needn't run again for it).
        if (rank < modes[i].reason_rank) {
          modes[i].reason = std::move(why);
          modes[i].reason_rank = rank;
          modes[i].site = code_node(at);
        }
        return;
      }
      modes[i].mode = m;
      modes[i].reason = std::move(why);
      modes[i].reason_rank = rank;
      modes[i].site = code_node(at);
      changed_modes = true;
    };
    // `held`: the result is a new object that holds it, not it.
    auto set_returns = [&](int i, bool held = false) {
      if (i < 0 || static_cast<size_t>(i) >= modes.size()) return;
      auto &m = modes[i];
      if (!m.returns) {
        m.returns = true;
        m.returns_held = held;
        changed_modes = true;
      } else if (m.returns_held && !held) {
        m.returns_held = false;
        changed_modes = true;
      }
    };
    // An IFA clone's PNodes are copies; its contour's call edges stay keyed
    // by the original's PNodes (`nmap`: original to clone).
    std::unordered_map<PNode *, PNode *> orig_of;
    if (f->nmap) {
      for (int i = 0; i < f->nmap->n; ++i) {
        if (f->nmap->v[i].key && f->nmap->v[i].value) orig_of[f->nmap->v[i].value] = f->nmap->v[i].key;
      }
    }
    auto edges_at = [&](PNode *pn) -> Vec<AEdge *> * {
      if (Vec<AEdge *> *e = es->out_edge_map.get(pn)) return e;
      auto it = orig_of.find(pn);
      return it == orig_of.end() ? nullptr : es->out_edge_map.get(it->second);
    };
    std::unordered_map<Var *, Deriv> d;
    for (int i = 0; i < f->positional_arg_positions.n; ++i) {
      Var *fv = f->args.get(f->positional_arg_positions[i]);
      if (!fv) continue;
      d[fv].whole |= bit(i);
      if (static_cast<size_t>(i) < modes.size()) modes[static_cast<size_t>(i)].owned = owned(fv, es);
    }
    auto get = [&](Var *v) {
      if (live_only && v && v->sym && !v->sym->is_constant) {
        const int depth = v->sym->nesting_depth;
        if (!depth || depth == es->fun->sym->nesting_depth + 1 || es->display.n >= depth) {
          AVar *av = make_AVar(v, es);
          if (av && av->out && !av->out->n) return Deriv{};
        }
      }
      auto it = d.find(v);
      return it == d.end() ? Deriv{} : it->second;
    };
    // What `v` is where it is kept: a counted closure read by `r.f` is no part of a
    // parameter.
    auto got = [&](Var *v) {
      Deriv x = get(v);
      if (x.part.and_not(x.taken) && !x.lent && counted_closure(v, es)) {
        x.part &= x.taken;
        if (!(x.part | x.cpart)) x.origin.clear();
      }
      return x;
    };
    bool grew = false;
    auto add = [&](Var *v, Deriv x) {
      if (!v) return;
      Deriv &cur = d[v];
      Deriv nx{cur.whole | x.whole, cur.part | x.part, cur.fresh || x.fresh, cur.cwhole | x.cwhole,
               cur.cpart | x.cpart, cur.origin};
      nx.origin.insert(x.origin.begin(), x.origin.end());
      nx.lent = cur.lent | x.lent;
      nx.taken = cur.taken | x.taken;
      if (nx.whole != cur.whole || nx.part != cur.part || nx.fresh != cur.fresh || nx.cwhole != cur.cwhole ||
          nx.cpart != cur.cpart || nx.origin.size() != cur.origin.size() || nx.lent != cur.lent ||
          nx.taken != cur.taken) {
        cur = nx;
        grew = true;
      }
    };
    auto join = [](Deriv a, const Deriv &b) {
      Deriv r{a.whole | b.whole, a.part | b.part, a.fresh || b.fresh, a.cwhole | b.cwhole, a.cpart | b.cpart, a.origin};
      r.origin.insert(b.origin.begin(), b.origin.end());
      r.lent = a.lent | b.lent;
      r.taken = a.taken | b.taken;
      return r;
    };
    // Parts moved out (by parameter and field, with why) and fields stored
    // into, to tell a move out that puts a value back (write) from one that
    // doesn't (keep: the function takes the parameter apart).
    std::map<std::pair<int, std::string>, std::pair<std::string, PNode *>> moved_out;
    std::set<std::pair<int, std::string>> stored;
    auto note_moved = [&](const Deriv &x, const std::string &why) {
      for (const auto &o : x.origin) moved_out.emplace(o, std::make_pair(why, at));
    };
    // What sinking a value sinks: the value, and what a fresh one holds.
    auto sunk_whole = [](const Deriv &x) { return x.whole | x.cwhole; };
    auto sunk_part = [](const Deriv &x) { return x.part | x.cpart; };
    auto each_bit = [](const ParamMask &m, auto &&fn) {
      for (uint64_t w = m.lo; w; w &= w - 1) fn(__builtin_ctzll(w));
      for (size_t wi = 0; wi < m.hi.size(); ++wi) {
        for (uint64_t w = m.hi[wi]; w; w &= w - 1) {
          fn(64 + static_cast<int>(wi * 64) + __builtin_ctzll(w));
        }
      }
    };
    auto is_local = [&](Var *v) { return v && v->sym && (!v->sym->in || v->sym->in == f->sym); };
    // One pass over the function: propagate derivations; when `sinks`, also
    // raise modes at the places a value goes.
    auto pass = [&](bool sinks) {
      // SSU merges (phi: every rval into the lval) and splits (phy: the rval
      // into every lval) at branches, hung off each node (a clone copies
      // them there, but not into `fa_phi_PNodes` / `fa_phy_PNodes`).
      for (PNode *p0 : f->fa_all_PNodes) {
        if (!p0) continue;
        for (PNode *pn : p0->phi) {
          if (!pn || !pn->lvals.n) continue;
          for (Var *rv : pn->rvals) if (rv) add(pn->lvals[0], get(rv));
        }
        for (PNode *pn : p0->phy) {
          if (!pn || !pn->rvals.n || !pn->rvals[0]) continue;
          Deriv r = get(pn->rvals[0]);
          for (Var *lv : pn->lvals) if (lv) add(lv, r);
        }
      }
      for (PNode *pn : f->fa_all_PNodes) {
        if (!pn) continue;
        at = pn;
        const bool is_move = !pn->code || pn->code->kind == Code_MOVE;
        if (is_move) {
          // A MOVE pairs lvals with rvals; a phi merges every rval into its lval.
          const bool merge = pn->lvals.n == 1 && pn->rvals.n > 1;
          for (int i = 0; i < pn->rvals.n && (merge || i < pn->lvals.n); ++i) {
            Var *lv = pn->lvals[merge ? 0 : i], *rv = pn->rvals[i];
            if (!lv || !rv) continue;
            Deriv r = get(rv);
            if (sinks && !is_local(lv) && owned(rv, es)) {
              const Deriv r = got(rv);
              each_bit(sunk_whole(r), [&](int k) { raise(k, PM_Keep, "assigns it to '" + name_of(lv->sym) + "'"); });
              each_bit(sunk_part(r), [&](int k) { raise(k, PM_Write, "assigns a part of it to '" + name_of(lv->sym) + "'"); });
              note_moved(r, "assigns its field '%s' to '" + name_of(lv->sym) + "'");
            }
            add(lv, r);
          }
          continue;
        }
        if (pn->code->kind != Code_SEND) continue;
        if (pn->prim) {
          const int idx = pn->prim->index;
          if (idx == P_prim_new || idx == P_prim_make) {
            if (pn->lvals.n && pn->lvals[0]) add(pn->lvals[0], Deriv{{}, {}, true, {}, {}, {}});
            continue;
          }
          if (idx == P_prim_period || idx == P_prim_index_object) {
            if (pn->rvals.n > 1 && pn->lvals.n && pn->lvals[0]) {
              Deriv s = get(pn->rvals[1]);
              // A part of a parameter's object, or what a fresh object holds.
              Deriv ld{s.cwhole, s.whole | s.part | s.cpart, s.fresh && !s.cwhole && !s.cpart, {}, {}, s.origin};
              ld.lent = s.lent;  // a part of a borrow is borrowed
              const syntax::SyntaxObj *n = code_node(pn);
              // (A `match` reads by a call, `variant_field(..)`; `r.f` is at its name.)
              if (!n || n->core.kind == parse::CoreFormKind::App) ld.taken = ld.part;
              if (pn->rvals.n >= 4 && pn->rvals[3] && pn->rvals[3]->sym) {
                each_bit(s.whole, [&](int k) { ld.origin.emplace(k, name_of(pn->rvals[3]->sym)); });
              }
              add(pn->lvals[0], ld);
            }
            continue;
          }
          if (idx == P_prim_setter || idx == P_prim_set_index_object) {
            if (pn->rvals.n < 3) continue;
            Var *self = pn->rvals[1];
            Var *val = pn->rvals[pn->rvals.n - 1];
            std::string fld = pn->rvals.n >= 5 ? name_of(pn->rvals[3]->sym) : std::string("a field");
            Deriv s = get(self), v = got(val);
            const ParamMask s_params = s.whole | s.part;
            const bool fresh_only = s.fresh && !s_params;
            if (fresh_only) {
              {
                Deriv held{{}, {}, true, {}, {}, {}};
                if (owned(val, es)) held = Deriv{{}, {}, true, sunk_whole(v), sunk_part(v), v.origin};
                add(self, held);  // the new object holds the value
              }
              // A parameter's value stored into any object, a new one too, is
              // owned by that object from then on (a part is checked where the
              // object goes).
              if (sinks && owned(val, es)) {
                each_bit(v.whole, [&](int k) { raise(k, PM_Keep, "stores it into field '" + fld + "' of a new object"); });
              }
              continue;
            }
            if (!sinks) continue;
            each_bit(s_params, [&](int k) { raise(k, PM_Write, "stores into its field '" + fld + "'"); });
            each_bit(s.whole, [&](int k) { stored.emplace(k, fld); });
            if (owned(val, es)) {
              each_bit(sunk_whole(v), [&](int k) {
                if (s_params.test(k)) raise(k, PM_Write, "stores it into its own field '" + fld + "'");
                else raise(k, PM_Keep, "stores it into field '" + fld + "' of another object");
              });
              each_bit(sunk_part(v), [&](int k) { raise(k, PM_Write, "moves a part of it into field '" + fld + "'"); });
              note_moved(v, "stores its field '%s' into field '" + fld + "'");
            }
            continue;
          }
          if (idx == P_prim_reply) {
            if (!sinks || pn->rvals.n < 1) continue;
            Var *rv = pn->rvals[pn->rvals.n - 1];
            if (!owned(rv, es)) continue;
            Deriv r = got(rv);
            // A borrow of a parameter (or of a part of it) returned: the
            // caller's argument is lent for as long as the result is used.
            if (r.lent) {
              each_bit(r.whole | r.part, [&](int k) {
                if (k < 0 || static_cast<size_t>(k) >= modes.size()) return;
                if ((modes[k].returns_borrow | r.lent) != modes[k].returns_borrow) {
                  modes[k].returns_borrow |= r.lent;
                  changed_modes = true;
                }
                if (r.lent & 2) raise(k, PM_Write, "returns a mutable borrow of it");
              });
              continue;
            }
            each_bit(r.whole, [&](int k) { raise(k, PM_Keep, "returns it"); set_returns(k); });
            each_bit(r.cwhole.and_not(r.whole), [&](int k) {
              raise(k, PM_Keep, "returns a new object that holds it", 1);
              set_returns(k, true);
            });
            each_bit(sunk_part(r), [&](int k) { raise(k, PM_Write, "returns a part of it"); });
            note_moved(r, "returns its field '%s'");
            continue;
          }
          // A primitive that keeps an argument (`transfer_keeps`): the
          // argument is the primitive's (Own's `drop`).
          if (uint64_t kept = kept_arguments(pn); kept && sinks) {
            std::string pname = pn->prim->index == P_prim_primitive && pn->rvals.n > 1 && pn->rvals[1] &&
                                        pn->rvals[1]->sym && pn->rvals[1]->sym->name
                                    ? std::string(pn->rvals[1]->sym->name)
                                    : std::string("a primitive");
            for (int a = 0; a < 64 && 2 + a < pn->rvals.n; ++a) {
              if (!(kept & (uint64_t{1} << a)) || !pn->rvals[2 + a] || !owned(pn->rvals[2 + a], es)) continue;
              Deriv v = got(pn->rvals[2 + a]);
              const std::string says = kept_says(pn);
              each_bit(sunk_whole(v), [&](int k) {
                raise(k, PM_Keep, says.empty() ? "passes it to '" + pname + "', which keeps it" : says);
              });
              // (Its field, moved: the function has the rest to drop.)
              const bool it = says.size() > 3 && says.ends_with(" it");
              note_moved(v, it ? says.substr(0, says.size() - 2) + "its field '%s'"
                               : "passes its field '%s' to '" + pname + "', which keeps it");
              each_bit(sunk_part(v), [&](int k) { raise(k, PM_Write, "moves a part of it into '" + pname + "'"); });
            }
          }
          // A lend (`transfer_result_lends`): its argument, borrowed.
          if (int how = 0, k = lent_result(pn, &how); k >= 0) {
            if (pn->lvals.n && pn->lvals[0] && 2 + k < pn->rvals.n && pn->rvals[2 + k]) {
              Deriv u = get(pn->rvals[2 + k]);
              u.lent |= how;
              add(pn->lvals[0], u);
            }
            continue;
          }
          // A copy (`transfer_result_copy`) is a new value.
          if (result_is_copy(pn)) {
            if (pn->lvals.n && pn->lvals[0]) add(pn->lvals[0], Deriv{{}, {}, true, {}, {}, {}});
            continue;
          }
          // Any other primitive (`own_ref`, `own_mut`, arithmetic, ...): its
          // result may be any of its arguments.
          if (pn->lvals.n && pn->lvals[0]) {
            Deriv u;
            for (Var *rv : pn->rvals) if (rv) u = join(u, get(rv));
            add(pn->lvals[0], u);
          }
          continue;
        }
        // A call of a function: each callee contour's modes, by position.
        Var *res = pn->lvals.n ? pn->lvals[0] : nullptr;
        if (res) add(res, Deriv{{}, {}, true, {}, {}, {}});  // a result is the caller's to own
        // FO-40: a closure made here holds its captures, as a new object
        // holds its fields: returning or storing it keeps them. Only the
        // lowering of a capturing lambda marks a send Partial_OK (the
        // bridge's default is Partial_NEVER).
        if (res && pn->code->partial == Partial_OK && pn->rvals.n > 1) {
          AVar *rav = make_AVar(res, es);
          bool made_here = false;
          if (rav && rav->out)
            for (CreationSet *cs : *rav->out)
              if (cs && cs->sym == sym_closure) made_here = true;
          // The captures it holds are those its function keeps; one it
          // reads or writes is borrowed (the checker's rule 3 keeps such a
          // closure from being stored or returned).
          Fun *cf = pn->rvals[0] && pn->rvals[0]->sym ? pn->rvals[0]->sym->fun : nullptr;
          auto capture_is = [&](int i, int mode) {
            if (!cf) return mode == PM_Keep;
            for (Fun *h : pdb->fa->funs) {
              if (!h || (h != cf && h->sym != cf->sym && !(h->sym && cf->sym && h->sym->ast && h->sym->ast == cf->sym->ast)))
                continue;
              for (EntrySet *hes : h->ess) {
                auto mit = g_param_modes.find(hes);
                if (mit != g_param_modes.end() && static_cast<size_t>(i) < mit->second.size() &&
                    mit->second[static_cast<size_t>(i)].mode == mode)
                  return true;
              }
            }
            return false;
          };
          if (made_here) {
            Deriv held{{}, {}, true, {}, {}, {}};
            for (int i = 1; i < pn->rvals.n; ++i) {
              if (!pn->rvals[i] || !owned(pn->rvals[i], es)) continue;
              Deriv c = got(pn->rvals[i]);
              if (!capture_is(i, PM_Keep)) {
                // One it writes is written wherever the closure is called:
                // by a function it is given to, which has no edge from here
                // (FV-76).
                if (sinks && capture_is(i, PM_Write))
                  each_bit(c.whole | c.part, [&](int k) { raise(k, PM_Write, "makes a closure that writes it", 1); });
                continue;
              }
              held = join(held, Deriv{{}, {}, true, sunk_whole(c), sunk_part(c), c.origin});
            }
            add(res, held);
          }
        }
        Vec<AEdge *> *edges = edges_at(pn);
        if (!edges) continue;
        for (AEdge *e : *edges) {
          if (!e || !e->to || !e->to->fun) continue;
          Fun *g = e->to->fun;
          auto mit = g_param_modes.find(e->to);
          for (int i = 0; i < g->positional_arg_positions.n; ++i) {
            AVar *a = e->args.get(g->positional_arg_positions[i]);
            if (!a || !a->var) continue;
            Deriv av = get(a->var);
            const ParamModeInfo *pm = mit != g_param_modes.end() && static_cast<size_t>(i) < mit->second.size()
                                          ? &mit->second[static_cast<size_t>(i)]
                                          : nullptr;
            if (pm && pm->returns_borrow && res) {
              Deriv lent = av;
              lent.lent |= pm->returns_borrow;
              add(res, lent);
            }
            if (pm && pm->returns && res) {
              if (pm->returns_held) add(res, Deriv{{}, {}, true, sunk_whole(av), sunk_part(av), av.origin});
              else add(res, av);
            }
            if (!sinks || !pm || !owned(a->var, es)) continue;
            const std::string callee = fun_shown(g, true);
            if (pm->mode == PM_Keep) {
              const Deriv av = got(a->var);
              each_bit(sunk_whole(av), [&](int k) { raise(k, PM_Keep, "passes it to " + callee + ", which keeps it"); });
              note_moved(av, "passes its field '%s' to " + callee + ", which keeps it");
              each_bit(sunk_part(av), [&](int k) { raise(k, PM_Write, "passes a part of it to " + callee + ", which keeps it"); });
            } else if (pm->mode == PM_Write) {
              each_bit(av.whole | av.part, [&](int k) { raise(k, PM_Write, "passes it to " + callee + ", which writes it"); });
            }
          }
          // Step 17 (FO-40): calling a closure whose function keeps one of
          // its captures uses the closure up (Rust's FnOnce): the closure
          // is kept. Its captures are the callee's first parameters, before
          // the call's arguments.
          if (sinks && mit != g_param_modes.end() && pn->rvals.n > 0 && pn->rvals[0] &&
              owned(pn->rvals[0], es)) {
            const int ncap = g->positional_arg_positions.n - pn->rvals.n;
            for (int c = 1; c <= ncap && static_cast<size_t>(c) < mit->second.size(); ++c) {
              if (mit->second[static_cast<size_t>(c)].mode != PM_Keep) continue;
              Var *cv = g->args.get(g->positional_arg_positions[c]);
              std::string cap = cv && cv->sym && cv->sym->name ? display_names_in(cv->sym->name) : "a capture";
              Deriv fv = get(pn->rvals[0]);
              each_bit(sunk_whole(fv), [&](int k) { raise(k, PM_Keep, "calls it, which uses it up: it keeps '" + cap + "'"); });
              note_moved(fv, "calls its field '%s', which uses it up");
              break;
            }
          }
        }
      }
    };
    const int max_local_iters = std::max(32, f->fa_all_PNodes.n + 16);
    for (int iter = 0; iter < max_local_iters; ++iter) {
      grew = false;
      pass(false);
      if (!grew) break;
    }
    pass(true);
    // A part moved out of a field the function never stores into: the
    // parameter is taken apart, which only its owner may do.
    for (const auto &[o, why_at] : moved_out) {
      if (stored.count(o)) continue;
      std::string w = why_at.first;
      at = why_at.second;
      if (auto at = w.find("%s"); at != std::string::npos) w.replace(at, 2, o.second);
      raise(o.first, PM_Keep, w + " and puts nothing back");
      if (o.first >= 0 && static_cast<size_t>(o.first) < modes.size()) modes[o.first].apart = true;
    }
    return changed_modes;
  };
  const auto started = std::chrono::steady_clock::now();
  int rounds = 0;
  // The contours of one function have one body. Where it takes a parameter
  // apart, or keeps it at a call another contour never reaches (its test is
  // a constant there), the body drops what is left for them all: kept in
  // one, it is kept in each that is passed a record, or its caller would
  // drop it again (Step 22 M3). But a call both reach, of a function each
  // was passed (`apply(f, x)`), keeps `x` in one and may only read it in
  // the other.
  std::map<const syntax::SyntaxObj *, std::vector<EntrySet *>> families;
  for (EntrySet *es : all) {
    const syntax::SyntaxObj *n = es->fun->sym ? ast_node(es->fun->sym->ast) : nullptr;
    if (n) families[n].push_back(es);
  }
  auto takes_record = [&](EntrySet *es, size_t i) {
    Fun *f = es->fun;
    if (i >= static_cast<size_t>(f->positional_arg_positions.n)) return false;
    return owned(f->args.get(f->positional_arg_positions[static_cast<int>(i)]), es);
  };
  auto calls_at = [&](EntrySet *es, const syntax::SyntaxObj *site) {
    if (!site) return false;
    for (AEdge *e : es->out_edges) if (e && e->pnode && e->to && code_node(e->pnode) == site) return true;
    return false;
  };
  auto join_family = [&](const std::vector<EntrySet *> &family) {
    bool changed = false;
    if (family.size() < 2) return changed;
    size_t n = 0;
    for (EntrySet *es : family) n = std::max(n, g_param_modes[es].size());
    for (size_t i = 1; i < n; ++i) {
      for (EntrySet *from : family) {
        const auto &fm = g_param_modes[from];
        if (i >= fm.size() || fm[i].mode != PM_Keep || !takes_record(from, i)) continue;
        const ParamModeInfo top = fm[i];
        for (EntrySet *es : family) {
          auto &modes = g_param_modes[es];
          if (i >= modes.size() || modes[i].mode == PM_Keep || !takes_record(es, i)) continue;
          if (!top.apart && (!calls_at(from, top.site) || calls_at(es, top.site))) continue;
          modes[i].mode = top.mode;
          modes[i].reason = top.reason;
          modes[i].site = top.site;
          modes[i].apart = top.apart;
          changed = true;
        }
      }
    }
    return changed;
  };
  const int max_rounds = std::max<int>(64, static_cast<int>(all.size()) * 2 + 32);
  for (bool changed = true; changed && rounds < max_rounds; ++rounds) {
    changed = false;
    for (EntrySet *es : all) changed = analyze(es) || changed;
    for (const auto &[n, family] : families) changed = join_family(family) || changed;
  }
  if (debug) {
    for (EntrySet *es : all) {
      Fun *f = es->fun;
      std::fprintf(stderr, "modes %s es%d:", name_of(f->sym).c_str(), es->id);
      const auto &modes = g_param_modes[es];
      for (size_t i = 0; i < modes.size(); ++i) {
        Var *fv = f->args.get(f->positional_arg_positions[static_cast<int>(i)]);
        static const char *names[] = {"read", "write", "keep"};
        std::fprintf(stderr, " %s=%s%s%s%s", fv ? name_of(fv->sym).c_str() : "?", names[modes[i].mode],
                     modes[i].returns ? "+returns" : "", modes[i].reason.empty() ? "" : " (",
                     modes[i].reason.empty() ? "" : (modes[i].reason + ")").c_str());
      }
      std::fprintf(stderr, "\n");
    }
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    std::fprintf(stderr, "modes: %d rounds, %zu contours, %.2f ms\n", rounds, all.size(), ms);
  }
}

// FV-17: a parameter kept only by code that never runs (`if c > 1 { x } else
// { F(7) }`, `c` always 1) has no type there, so the checker sees no move of
// it: the function wouldn't drop it, and nor would its caller, which gave it
// away. If no contour of the function keeps it where it has a type, it has
// the mode of the code that runs.
void compute_param_modes(FA *fa) {
  compute_param_modes_in(fa, true);
  auto live = std::move(g_param_modes);
  compute_param_modes_in(fa, false);
  std::map<const syntax::SyntaxObj *, std::vector<EntrySet *>> families;
  for (auto &[es, modes] : g_param_modes) {
    const syntax::SyntaxObj *n = es->fun->sym ? ast_node(es->fun->sym->ast) : nullptr;
    if (n) families[n].push_back(es);
  }
  for (auto &[n, family] : families) {
    size_t most = 0;
    for (EntrySet *es : family) most = std::max(most, g_param_modes[es].size());
    for (size_t i = 0; i < most; ++i) {
      bool kept = false, live_kept = false;
      for (EntrySet *es : family) {
        const auto &all = g_param_modes[es], &ran = live[es];
        kept = kept || (i < all.size() && all[i].mode == PM_Keep);
        live_kept = live_kept || (i < ran.size() && ran[i].mode == PM_Keep);
      }
      if (!kept || live_kept) continue;
      for (EntrySet *es : family)
        if (i < g_param_modes[es].size() && i < live[es].size()) g_param_modes[es][i] = live[es][i];
    }
  }
}

// Step 17 M2 (W6): the parameter modes of the function written at node
// `fn_at`, each contour's (IFA's clones of a function are Funs of their
// own, written at the same node: they are its contours too).
void add_function_param_modes(NodeAttr &attr, const syntax::SyntaxObj *fn_at) {
  std::vector<EntrySet *> family;
  for (Fun *h : pdb->fa->funs) {
    if (h && h->sym && ast_node(h->sym->ast) == fn_at) {
      for (EntrySet *es : h->ess) if (es) family.push_back(es);
    }
  }
  int ci = 0;
  for (EntrySet *es : family) {
    Fun *g = es->fun;
    auto mit = g_param_modes.find(es);
    if (mit == g_param_modes.end()) continue;
    // Position 0 is the function itself; the parameters follow.
    for (size_t i = 1; i < mit->second.size(); ++i) {
      const ParamModeInfo &pm = mit->second[i];
      ParamModeAttr pa;
      pa.contour = ci;
      pa.param = static_cast<int>(i) - 1;
      Var *fv = g->args.get(g->positional_arg_positions[static_cast<int>(i)]);
      pa.name = fv && fv->sym && fv->sym->name ? display_names_in(fv->sym->name) : "?";
      pa.mode = pm.mode;
      pa.returns = pm.returns;
      pa.reason = display_names_in(pm.reason);
      // Step 17 M5: a read parameter whose borrow is the result.
      if (pa.reason.empty() && pm.returns_borrow)
        pa.reason = pm.returns_borrow & 2 ? "returns a mutable borrow of it" : "returns a borrow of it";
      pa.site = pm.site;
      pa.owned = pm.owned;
      attr.param_modes.push_back(std::move(pa));
    }
    ++ci;
  }
}

struct SymOccurrence {
  Var *var;
  PNode *pn;
  Fun *fun;
  bool is_def;
};
using SymIndex = std::unordered_map<Sym *, std::vector<SymOccurrence>>;

SymIndex build_sym_index(FA *fa) {
  SymIndex idx;
  if (!fa) return idx;
  for (Fun *f : fa->funs) {
    if (!f) continue;
    for (PNode *pn : f->fa_all_PNodes) {
      if (!pn) continue;
      for (int i = 0; i < pn->lvals.n; ++i) {
        if (pn->lvals[i] && pn->lvals[i]->sym) {
          idx[pn->lvals[i]->sym].push_back({pn->lvals[i], pn, f, true});
        }
      }
      for (int i = 0; i < pn->rvals.n; ++i) {
        if (pn->rvals[i] && pn->rvals[i]->sym) {
          idx[pn->rvals[i]->sym].push_back({pn->rvals[i], pn, f, false});
        }
      }
    }
  }
  return idx;
}

NodeAttr extract_sym_attr(Sym *s, Fun *top, const RecordFieldMap *record_fields = nullptr,
                          const SymIndex *sym_idx = nullptr) {
  NodeAttr attr;
  if (!s) return attr;
  attr.analyzed = true;

  if (s->is_constant && s->imm.const_kind == IF1_NUM_KIND_INT) {
    bool is_bool = (s->type == sym_bool);
    int64_t val = is_bool ? (s->imm.v_bool ? 1 : 0) : s->imm.v_int64;
    std::string tname = is_bool ? "bool" : "int64";
    attr.is_monomorphic = true;
    attr.has_const_i64 = true;
    attr.const_i64 = val;
    attr.type_names.push_back(tname);
    attr.contour_count = 1;
    ContourAttr ca;
    ca.is_monomorphic = true;
    ca.has_const_i64 = true;
    ca.const_i64 = val;
    ca.type_names.push_back(std::move(tname));
    attr.contours.push_back(std::move(ca));
    return attr;
  }
  if (double f = 0; imm_const_f64(s, &f)) {
    attr.is_monomorphic = true;
    attr.has_const_f64 = true;
    attr.const_f64 = f;
    attr.type_names.push_back("float64");
    attr.contour_count = 1;
    ContourAttr ca;
    ca.is_monomorphic = true;
    ca.has_const_f64 = true;
    ca.const_f64 = f;
    ca.type_names.push_back("float64");
    attr.contours.push_back(std::move(ca));
    return attr;
  }

  if (!top) return attr;

  std::set<std::string> types;
  std::map<std::string, int> type_arity;  // Step 17 M1: a record type's field count
  std::vector<std::string> fields;
  std::set<std::string> seen_fields;
  std::map<std::string, std::pair<bool, int64_t>> field_consts;  // name -> (constant?, value)
  bool saw_any_value = false;
  bool all_same_const = true;
  int64_t common_const = 0;
  // float64 constants, the same way (Step 16, M0): 0 none seen, 1 one
  // value, 2 different values or a non-constant.
  int fstate = 0;
  double common_f = 0.0;
  auto note_f = [](int &state, double &val, bool is_const, double f) {
    if (state == 2) return;
    if (!is_const) state = 2;
    else if (state == 0) { state = 1; val = f; }
    else if (val != f) state = 2;
  };

  // Deduplicate repeated Var* / (Fun*, EntrySet*) observations across PNodes.
  std::set<Var *> seen_vars;
  std::vector<std::pair<EntrySet *, CreationSet *>> record_vals;  // Step 18 W1: the records it may be, by contour
  std::unordered_map<EntrySet *, size_t> es_slot;
  std::set<std::string> targets;  // Step 14 A1
  bool any_pure_call = false, any_impure_call = false;  // Step 14 A4
  struct ContourAccum {
    const void *id = nullptr;
    bool impure_call = false;
    std::vector<int> arg_modes;  // Step 17 M0
    std::vector<std::string> arg_mode_reasons;
    std::vector<const syntax::SyntaxObj *> arg_mode_sites;
    std::vector<int> arg_result_borrows;
    bool live = false;
    std::set<std::string> targets;
    bool saw_value = false;
    bool has_const = false;
    bool all_same_const = true;
    int64_t const_val = 0;
    int fstate = 0;
    double fval = 0.0;
    std::set<std::string> types;
    std::vector<std::string> fields;
    std::set<std::string> seen_fields;
  };
  std::vector<ContourAccum> contour_accums;
  std::set<Fun *> fn_vals;  // the functions the node's value may be
  int fn_captures = -1;      // a closure's captured values (FO-29)
  std::set<std::string> closure_types;  // `closure:<function>` (FO-40)

  auto collect_record_fields_into = [&](Sym *ty, std::vector<std::string> &dst,
                                        std::set<std::string> &seen) {
    if (!ty || ty->type_kind != Type_RECORD) return;
    size_t before = dst.size();
    for (int i = 0; i < ty->has.n; ++i) {
      if (ty->has[i] && ty->has[i]->name && seen.insert(ty->has[i]->name).second) {
        dst.emplace_back(ty->has[i]->name);
      }
    }
    // Cloned records may have unread fields pruned from `ty->has`; fall back
    // to the original lowered record field list recorded during lowering.
    if (dst.size() == before && ty->name && record_fields) {
      if (auto it = record_fields->find(ty->name); it != record_fields->end()) {
        for (const auto &fn : it->second) {
          if (seen.insert(fn).second) dst.push_back(fn);
        }
      }
    }
  };

  auto inspect_var = [&](Var *v, Fun *owner_fun) {
    if (!v || !seen_vars.insert(v).second) return;
    if (v->type) {
      if (v->type->name) types.insert(v->type->name);
      collect_record_fields_into(v->type, fields, seen_fields);
    }
    bool saw_av = false;
    for (EntrySet *es : owner_fun->ess) {
      size_t slot = 0;
      if (es) {
        auto [it, inserted] = es_slot.emplace(es, contour_accums.size());
        if (inserted) contour_accums.emplace_back();
        slot = it->second;
        contour_accums[slot].id = es;
      } else {
        slot = contour_accums.size();
        contour_accums.emplace_back();
        continue;
      }
      AVar *av = make_AVar(v, es);
      if (!av) continue;
      // What the value may be: its type, and the closures made here that
      // nothing called (IFA removes them from the program; a query still
      // sees them: `analysis_type_name` is "closure", and which function).
      std::vector<CreationSet *> vals;
      if (av->out)
        for (CreationSet *cs : *av->out) vals.push_back(cs);
      if (av->unused_closures)
        for (CreationSet *cs : *av->unused_closures) vals.push_back(cs);
      if (vals.empty()) continue;
      saw_av = true;
      saw_any_value = true;
      for (CreationSet *cs : vals)
        if (is_record_cs(cs)) record_vals.push_back({es, cs});  // Step 18 W1
      for (CreationSet *cs : vals) {
        if (cs && cs->sym && cs->sym->fun) {
          fn_vals.insert(cs->sym->fun);  // Step 17 M2 (W6)
          fn_captures = std::max(fn_captures, 0);
        }
        // A closure that captures is a partial application: its first slot
        // is the function (Step 17 M3).
        if (cs && cs->sym == sym_closure && cs->vars.n > 0 && cs->vars[0] && cs->vars[0]->out) {
          fn_captures = std::max(fn_captures, cs->vars.n - 1);
          bool named = false;
          for (CreationSet *f : *cs->vars[0]->out) {
            if (f && f->sym && f->sym->fun) fn_vals.insert(f->sym->fun);
            if (!named && f && f->sym && f->sym->fun) {
              named = true;
              closure_types.insert(std::string("closure:") +
                                   (f->sym->fun->sym && f->sym->fun->sym->name ? f->sym->fun->sym->name : "?"));
            }
          }
        }
      }
      auto &ca = contour_accums[slot];
      // IFA's `live` is "needed at run time": a value folded to a constant,
      // or a function value (a known closure), is not, even when it is
      // used. Liveness can't tell those from unused ones, so they count
      // as live, conservatively (Step 14 A2).
      attr.live_known = true;
      CreationSet *only = vals.size() == 1 ? vals[0] : nullptr;
      bool folded = only && only->sym && (only->sym->is_constant || only->sym->is_fun);
      if (av->live || folded) {
        attr.live = true;
        ca.live = true;
      }
      // A call's result: the functions this contour's call reaches. By
      // Sym: an IFA clone's edges may keep the original's PNode (and Var).
      // Only for a value a (non-primitive) send defines.
      const bool is_call = v->def && v->def->code && v->def->code->kind == Code_SEND && !v->def->prim;
      // Purity (Step 14 A4): a call is pure in this contour when every
      // function it reaches is; a primitive's call when it is functional.
      const bool is_prim_call = v->def && v->def->code && v->def->code->kind == Code_SEND &&
                                v->def->prim && v->def->prim->index == P_prim_primitive;
      if (is_prim_call) {
        if (prim_call_is_pure(v->def->code)) any_pure_call = true;
        else {
          any_impure_call = true;
          ca.impure_call = true;
        }
      }
      if (is_call) for (AEdge *e : es->out_edges) {
        if (!e || !e->pnode || e->pnode->lvals.n == 0 || !e->pnode->lvals[0] ||
            e->pnode->lvals[0]->sym != v->sym) {
          continue;
        }
        if (!e->to || !e->to->fun || !e->to->fun->sym || !e->to->fun->sym->name) continue;
        ca.targets.insert(e->to->fun->sym->name);
        targets.insert(e->to->fun->sym->name);
        // Step 17 M0: the callee contour's parameter modes, by the call's
        // argument index (the call's rvals are the function, then the args).
        if (auto mit = g_param_modes.find(e->to); mit != g_param_modes.end()) {
          Fun *g = e->to->fun;
          for (int i = 0; i < g->positional_arg_positions.n && static_cast<size_t>(i) < mit->second.size(); ++i) {
            AVar *a = e->args.get(g->positional_arg_positions[i]);
            if (!a || !a->var) continue;
            // By Var; in an IFA clone the edge keeps the original's PNode
            // while the AVar names the clone's Var, so then by position
            // (the call's operands line up with the callee's positions).
            int j = -1;
            for (int r = 1; r < e->pnode->rvals.n; ++r) if (e->pnode->rvals[r] == a->var) j = r;
            if (j < 0 && i > 0 && e->pnode->rvals.n == g->positional_arg_positions.n) j = i;
            if (j > 0) {
              const auto &pm = mit->second[static_cast<size_t>(i)];
              auto note = [&](std::vector<int> &modes, std::vector<std::string> &why,
                              std::vector<const syntax::SyntaxObj *> &sites) {
                const size_t k = static_cast<size_t>(j - 1);
                if (modes.size() <= k) {
                  modes.resize(k + 1, -1);
                  why.resize(k + 1);
                  sites.resize(k + 1, nullptr);
                }
                if (pm.mode > modes[k]) {
                  modes[k] = pm.mode;
                  why[k] = pm.reason.empty() ? std::string() : display_names_in(fun_shown(g, false) + " " + pm.reason);
                  sites[k] = pm.site;
                }
              };
              note(ca.arg_modes, ca.arg_mode_reasons, ca.arg_mode_sites);
              note(attr.arg_modes, attr.arg_mode_reasons, attr.arg_mode_sites);
              auto note_borrow = [&](std::vector<int> &rb) {
                const size_t k = static_cast<size_t>(j - 1);
                if (rb.size() <= k) rb.resize(k + 1, 0);
                rb[k] |= pm.returns_borrow;
              };
              note_borrow(ca.arg_result_borrows);
              note_borrow(attr.arg_result_borrows);
            }
          }
        }
        if (g_impure_funs.count(e->to->fun)) {
          ca.impure_call = true;
          any_impure_call = true;
        } else {
          any_pure_call = true;
        }
      }
      if (!ca.saw_value) {
        ca.saw_value = true;
        attr.contour_count++;
      }
      {
        double f = 0;
        bool fc = try_get_const_f64(av, &f);
        note_f(ca.fstate, ca.fval, fc, f);
        note_f(fstate, common_f, fc, f);
      }
      int64_t c = 0;
      bool bval = false;
      bool has_int_or_bool = try_get_const_i64(av, &c);
      if (!has_int_or_bool && try_get_const_bool(av, &bval)) {
        c = bval ? 1 : 0;
        has_int_or_bool = true;
      }
      if (has_int_or_bool) {
        if (!ca.has_const) {
          ca.const_val = c;
          ca.has_const = true;
        } else if (ca.const_val != c) {
          ca.all_same_const = false;
        }
        if (!attr.has_const_i64) {
          common_const = c;
          attr.has_const_i64 = true;
        } else if (common_const != c) {
          all_same_const = false;
        }
      } else {
        ca.all_same_const = false;
        all_same_const = false;
      }
      for (CreationSet *cs : vals) {
        // Field constants (Step 16 M3): one constant per field name, across
        // every record this value may be.
        if (cs) {
          for (int k = 0; k < cs->vars.n; ++k) {
            AVar *fv = cs->vars[k];
            if (!fv || !fv->var || !fv->var->sym || !fv->var->sym->name) continue;
            std::string fname = fv->var->sym->name;
            int64_t fc = 0;
            bool is_c = try_get_const_i64(fv, &fc);
            auto it = field_consts.find(fname);
            if (it == field_consts.end()) {
              field_consts.emplace(fname, std::make_pair(is_c, fc));
            } else if (!is_c || it->second.second != fc) {
              it->second.first = false;
            }
          }
        }
        if (cs && cs->sym) {
          collect_record_fields_into(cs->sym, fields, seen_fields);
          collect_record_fields_into(cs->sym->type, fields, seen_fields);
          collect_record_fields_into(cs->sym, ca.fields, ca.seen_fields);
          collect_record_fields_into(cs->sym->type, ca.fields, ca.seen_fields);
          Sym *ts = (cs->sym->type && cs->sym->type->name) ? cs->sym->type : cs->sym;
          if (ts->name) {
            types.insert(ts->name);
            ca.types.insert(ts->name);
            if (ts->type_kind == Type_RECORD && !type_arity.count(ts->name)) {
              int n = 0;
              for (int k = 0; k < ts->has.n; ++k) {
                if (ts->has[k] && !(ts->has[k]->name && std::string_view(ts->has[k]->name) == "_tag")) ++n;
              }
              type_arity[ts->name] = n;
            }
          }
        }
      }
    }
    if (!saw_av && v->type) {
      saw_any_value = true;
      {
        double f = 0;
        bool fc = imm_const_f64(v->type, &f);
        note_f(fstate, common_f, fc, f);
      }
      if (v->type->is_constant && v->type->imm.const_kind == IF1_NUM_KIND_INT) {
        if (!attr.has_const_i64) {
          common_const = v->type->imm.v_int64;
          attr.has_const_i64 = true;
        } else if (common_const != v->type->imm.v_int64) {
          all_same_const = false;
        }
      } else {
        all_same_const = false;
      }
    }
  };

  // Search across all Funs (so attributes inside closures are also captured).
  std::vector<std::pair<PNode *, Fun *>> def_pnodes;  // Step 18 W1
  if (sym_idx) {
    if (auto it = sym_idx->find(s); it != sym_idx->end()) {
      for (const SymOccurrence &occ : it->second) {
        inspect_var(occ.var, occ.fun);
        if (occ.is_def) def_pnodes.push_back({occ.pn, occ.fun});
      }
    }
  } else {
    for (Fun *f : pdb->fa->funs) {
      if (!f) continue;
      for (PNode *pn : f->fa_all_PNodes) {
        if (!pn) continue;
        for (int i = 0; i < pn->lvals.n; ++i) {
          if (pn->lvals[i] && pn->lvals[i]->sym == s) {
            inspect_var(pn->lvals[i], f);
            def_pnodes.push_back({pn, f});
          }
        }
        for (int i = 0; i < pn->rvals.n; ++i) {
          if (pn->rvals[i] && pn->rvals[i]->sym == s) inspect_var(pn->rvals[i], f);
        }
      }
    }
  }

  // Step 17 M2 (W6): a function's parameter modes, each contour's, for
  // hover and the explorer. Only for a node that is one function.
  // IFA's clones of a function are Funs of their own, written at the same
  // node: they are its contours too.
  // (A name of a function is that function's own symbol. Where only closures
  // call it, no value above says so: FV-85.)
  if (fn_vals.empty() && s->is_fun && s->fun && s->fun->ess.n) {
    fn_vals.insert(s->fun);
    fn_captures = std::max(fn_captures, 0);
  }
  const syntax::SyntaxObj *fn_at = nullptr;
  bool one_fn = !fn_vals.empty();
  for (Fun *g : fn_vals) {
    const syntax::SyntaxObj *at = g->sym ? ast_node(g->sym->ast) : nullptr;
    if (!at || (fn_at && at != fn_at)) one_fn = false;
    fn_at = at;
  }
  if (one_fn) {
    Fun *g = *fn_vals.begin();
    attr.fn_name = fun_shown(g, false);
    attr.fn_captures = fn_captures;
    attr.fn_id = fun_origin_id(g);
    add_function_param_modes(attr, fn_at);
    // Step 18 W6: what calling a task (a root) reads and writes, over its
    // contours.
    std::map<CreationSet *, EsEffect> fx;
    if (is_analysis_root(fn_at))
    for (Fun *h : fn_vals)
      for (EntrySet *es : h->ess) {
        auto it = g_es_total.find(es);
        if (it == g_es_total.end()) continue;
        for (auto &[cs, ce] : it->second) {
          EsEffect &x = fx[cs];
          if (ce.read && !x.read) x.read = ce.read;
          else if (ce.tagged && !x.read) x.read = ce.tagged;
          if (ce.write && !x.write) x.write = ce.write;
          x.fields.insert(ce.fields.begin(), ce.fields.end());
        }
      }
    for (auto &[cs, x] : fx) {
      NodeAttr::Effect ef;
      ef.group = cs->id;
      ef.type = cs->sym && cs->sym->name ? cs->sym->name : "?";
      ef.writes = x.write != nullptr;
      for (const std::string &fl : x.fields) ef.fields += (ef.fields.empty() ? "" : " ") + fl;
      ef.site = code_node(x.write ? x.write : x.read);
      for (AVar *d : cs->defs)
        if (d && d->var && d->var->def) { ef.made = code_node(d->var->def); if (ef.made) break; }
      attr.fn_effects.push_back(std::move(ef));
    }
    std::sort(attr.fn_effects.begin(), attr.fn_effects.end(),
              [](const NodeAttr::Effect &a, const NodeAttr::Effect &b) { return a.group < b.group; });
  } else if (fn_vals.size() > 1) {
    // FO-40: a value that may be one of several functions (closures held
    // in one field): their modes, joined (a query takes a parameter's
    // highest), so a call of it is checked as the worst of them.
    std::set<const syntax::SyntaxObj *> ats;
    bool all_at = true;
    for (Fun *g : fn_vals) {
      const syntax::SyntaxObj *at = g->sym ? ast_node(g->sym->ast) : nullptr;
      if (!at) all_at = false;
      else ats.insert(at);
    }
    if (all_at) {
      attr.fn_captures = fn_captures;
      for (const syntax::SyntaxObj *at : ats) add_function_param_modes(attr, at);
    }
  }
  // FO-40: every closure type the value may be, space-separated (one field
  // may hold closures of several functions).
  for (const std::string &ct : closure_types) {
    if (!attr.closure_type.empty()) attr.closure_type += ' ';
    attr.closure_type += ct;
  }
  // Step 18 W1: the node's effects: a call's (each target contour's, with
  // what it calls), or a field read's or write's own.
  {
    using Key = std::pair<CreationSet *, bool>;  // the group, and whether tagged
    std::map<Key, EsEffect> eff;
    std::map<Key, std::set<EntrySet *>> eff_es;  // the contours with it
    std::map<Sym *, std::set<EntrySet *>> fun_es;  // by function (clones joined)
    EntrySet *cur_es = nullptr;
    std::set<std::string> prims_own, prims_all;  // Step 24
    auto add = [&](CreationSet *cs, bool tagged, PNode *rd, PNode *wr, const std::set<std::string> &fields) {
      if (!rd && !wr) return;
      eff_es[{cs, tagged}].insert(cur_es);
      EsEffect &x = eff[{cs, tagged}];
      if (rd && !x.read) x.read = rd;
      if (wr && !x.write) x.write = wr;
      x.fields.insert(fields.begin(), fields.end());
    };
    for (auto &[pn, f] : def_pnodes) {
      for (EntrySet *es : f->ess) {
        if (!es) continue;
        cur_es = es;
        fun_es[f->sym].insert(es);
        // (The node may be a call of an impure primitive itself.)
        if (pn->code && pn->code->kind == Code_SEND && pn->prim && pn->prim->index == P_prim_primitive &&
            !prim_call_is_pure(pn->code) && pn->code->rvals.n > 1 && pn->code->rvals[1]->name) {
          prims_own.insert(pn->code->rvals[1]->name);
          prims_all.insert(pn->code->rvals[1]->name);
        }
        if (Vec<AEdge *> *edges = es->out_edge_map.get(pn)) {
          for (AEdge *e : *edges) {
            if (!e || !e->to) continue;
            if (auto p = g_es_prims_own.find(e->to); p != g_es_prims_own.end())
              prims_own.insert(p->second.begin(), p->second.end());
            if (auto p = g_es_prims.find(e->to); p != g_es_prims.end())
              prims_all.insert(p->second.begin(), p->second.end());
            auto it = g_es_total.find(e->to);
            if (it != g_es_total.end())
              for (auto &[cs, ce] : it->second) {
                add(cs, false, ce.read, ce.write, ce.fields);
                add(cs, true, ce.tagged, nullptr, {});
              }
          }
        }
        if (!pn->code || pn->code->kind != Code_SEND || !pn->prim || pn->rvals.n < 2) continue;
        const int k = pn->prim->index;
        const bool rd = k == P_prim_period || k == P_prim_index_object;
        const bool wr = (k == P_prim_setter || k == P_prim_set_index_object) && pn->rvals[1] &&
                        !(pn->rvals[1]->def && pn->rvals[1]->def->prim && pn->rvals[1]->def->prim->index == P_prim_new);
        if (!rd && !wr) continue;
        AVar *av = make_AVar(pn->rvals[1], es);
        if (!av || !av->out) continue;
        for (CreationSet *cs : *av->out)
          if (is_record_cs(cs)) add(cs, rd && effect_tagged(pn), rd ? pn : nullptr, wr ? pn : nullptr,
                                   wr ? std::set<std::string>{written_field(pn)} : std::set<std::string>{});
      }
    }
    for (const std::string &p : prims_own) attr.call_prims_own += (attr.call_prims_own.empty() ? "" : " ") + p;
    for (const std::string &p : prims_all) attr.call_prims += (attr.call_prims.empty() ? "" : " ") + p;
    std::vector<Key> order;
    for (auto &[key, x] : eff) order.push_back(key);
    std::sort(order.begin(), order.end(), [](const Key &a, const Key &b) {
      return a.first->id != b.first->id ? a.first->id < b.first->id : a.second < b.second;
    });
    for (const Key &key : order) {
      CreationSet *cs = key.first;
      const EsEffect &x = eff[key];
      NodeAttr::Effect ef;
      ef.tagged = key.second;
      ef.group = cs->id;
      ef.type = cs->sym && cs->sym->name ? cs->sym->name : "?";
      ef.writes = x.write != nullptr;
      for (const std::string &fl : x.fields) ef.fields += (ef.fields.empty() ? "" : " ") + fl;
      ef.site = code_node(x.write ? x.write : x.read);
      for (AVar *d : cs->defs)
        if (d && d->var && d->var->def) { ef.made = code_node(d->var->def); if (ef.made) break; }
      // Per contour (M4): when only some of the function's contours have
      // the effect, the call from outside the function (through its own
      // recursive calls) that reaches one of them.
      const std::set<EntrySet *> &with = eff_es[key];
      ef.contours.assign(with.begin(), with.end());
      std::sort(ef.contours.begin(), ef.contours.end(), std::less<const void *>());
      EntrySet *e0 = with.empty() ? nullptr : *with.begin();
      if (e0 && e0->fun && with.size() < fun_es[e0->fun->sym].size()) {
        std::vector<EntrySet *> climb{e0};
        std::set<EntrySet *> seen{e0};
        for (size_t at = 0; at < climb.size() && at < 256 && !ef.via; ++at) {
          for (AEdge *e : climb[at]->edges) {
            if (!e || !e->from || !e->pnode) continue;
            if (!e->from->fun || e->from->fun->sym != e0->fun->sym) { ef.via = code_node(e->pnode); if (ef.via) break; }
            else if (seen.insert(e->from).second) climb.push_back(e->from);
          }
        }
      }
      attr.effects.push_back(std::move(ef));
    }
  }
  // Step 18 W1 (rule 8): unwritten when no record it may be is written
  // deep. Otherwise the write that stops it, for the record of lowest id
  // (a stable choice), and the call that reaches it from the node's contour.
  attr.unwritten_shown = g_separate_written;
  {
    std::map<int, std::string> vg;
    for (auto &[es, cs] : record_vals) vg[cs->id] = cs->sym && cs->sym->name ? cs->sym->name : "?";
    for (auto &[id, t] : vg) attr.value_groups.push_back({id, t});
  }
  if (!record_vals.empty()) {
    attr.unwritten_known = true;
    attr.unwritten = true;
    std::sort(record_vals.begin(), record_vals.end(), [](const auto &a, const auto &b) {
      return a.second->id != b.second->id ? a.second->id < b.second->id : a.first->id < b.first->id;
    });
    for (auto &[es, cs] : record_vals) {
      auto it = g_cs_written_deep.find(cs);
      if (it == g_cs_written_deep.end()) continue;
      attr.unwritten = false;
      CreationSet *target = it->second;
      auto w = g_cs_write.find(target);
      if (w != g_cs_write.end()) attr.unwritten_site = code_node(w->second.pn);
      if (PNode *call = unwritten_call_from(es, target)) attr.unwritten_call = code_node(call);
      attr.unwritten_reason = "a " + unwritten_type_shown(target) +
                              (target == cs ? " it may be is written here" : " it reaches is written here");
      break;
    }
  }
  attr.call_targets.assign(targets.begin(), targets.end());
  attr.pure_known = any_pure_call || any_impure_call;
  attr.pure = attr.pure_known && !any_impure_call;
  attr.contours.reserve(contour_accums.size());
  for (auto &ca : contour_accums) {
    ContourAttr out_ca;
    out_ca.id = ca.id;
    out_ca.type_names.assign(ca.types.begin(), ca.types.end());
    out_ca.field_names = std::move(ca.fields);
    out_ca.is_monomorphic = (out_ca.type_names.size() == 1);
    out_ca.live = ca.live;
    out_ca.impure_call = ca.impure_call;
    out_ca.arg_modes = ca.arg_modes;
    out_ca.arg_mode_reasons = ca.arg_mode_reasons;
    out_ca.arg_mode_sites = ca.arg_mode_sites;
    out_ca.arg_result_borrows = ca.arg_result_borrows;
    out_ca.call_targets.assign(ca.targets.begin(), ca.targets.end());
    if (ca.saw_value && ca.has_const && ca.all_same_const) {
      out_ca.has_const_i64 = true;
      out_ca.const_i64 = ca.const_val;
    }
    if (ca.saw_value && ca.fstate == 1) {
      out_ca.has_const_f64 = true;
      out_ca.const_f64 = ca.fval;
    }
    attr.contours.push_back(std::move(out_ca));
  }

  for (const auto &t : types) {
    attr.type_names.push_back(t);
    auto it = type_arity.find(t);
    attr.type_field_counts.push_back(it == type_arity.end() ? -1 : it->second);
  }
  attr.field_names = std::move(fields);
  for (const auto &[fname, st] : field_consts) {
    if (st.first) attr.field_const_i64.emplace_back(fname, st.second);
  }
  attr.is_monomorphic = (attr.type_names.size() == 1);
  if (!saw_any_value || !all_same_const) {
    attr.has_const_i64 = false;
  } else if (attr.has_const_i64) {
    attr.const_i64 = common_const;
  }
  if (saw_any_value && fstate == 1) {
    attr.has_const_f64 = true;
    attr.const_f64 = common_f;
  }
  return attr;
}

namespace {
// Kind of the root result, recorded by `wb_emit_val`'s emitter from the same
// IFA type `emit_llvm_wb_value` dispatches on (codegen runs in this process,
// before the JIT fork), so callers need not guess the kind from printed text.
EvalValue::Kind g_wb_root_kind = EvalValue::Kind::Other;

EvalValue::Kind classify_wb_type(Sym *ty) {
  using K = EvalValue::Kind;
  if (!ty) return K::Other;
  if (ty->type_kind == Type_SUM) {
    if (ty->has.n == 0) return K::Other;
    for (int i = 0; i < ty->has.n; ++i) {
      Sym *m = ty->has[i];
      if (!m || m->type_kind != Type_RECORD || !m->name || m->has.n == 0) return K::Other;
    }
    return K::Record;  // union of ADT variants / records, printed per variant
  }
  if (ty->is_fun || ty->type_kind == Type_FUN) return K::Function;
  if (ty == sym_string) return K::String;
  if (ty->name && std::strcmp(ty->name, "wb_list") == 0) return K::List;
  if (ty == sym_bool) return K::Bool;
  if (ty == sym_int64 || ty == sym_int || ty->num_kind == IF1_NUM_KIND_INT) return K::Int64;
  if (ty->num_kind == IF1_NUM_KIND_FLOAT) return K::Float64;
  if (ty->type_kind == Type_RECORD) return K::Record;
  return K::Other;
}
}  // namespace

void ensure_wb_result_registered(PrimRegistry *reg) {
  if (!reg->has("wb_result")) {
    reg->register_prim("wb_result", PrimitiveHandler{
                                        .transfer = [](PNode *pn, EntrySet *es) {
                                          prim_emit_result(pn, es, make_abstract_type(sym_void));
                                        },
                                        .is_functional = false,
                                        .is_visible = true,
                                    });
  }
  if (!reg->has("wb_range_probe")) {
    reg->register_prim(
        "wb_range_probe",
        PrimitiveHandler{
            .transfer = [](PNode *pn, EntrySet *es) { prim_emit_result(pn, es, make_abstract_type(sym_void)); },
            .emit_llvm =
                [](PNode *pn, Fun * /*f*/) {
                  if (pn->rvals.n < 4 || !pn->rvals[2] || !pn->rvals[3] || !pn->rvals[3]->sym) return;
                  auto it = g_probe_ranges.find(const_id(pn->rvals[3]->sym));
                  if (it == g_probe_ranges.end()) return;
                  IntRange r = it->second;
                  llvm::Value *v = llvm_emit_get_var(pn->rvals[2]);
                  llvm::Type *i64 = llvm::Type::getInt64Ty(*TheContext);
                  if (!v || v->getType() != i64 || r == IntRange::full()) return;
                  llvm::FunctionType *ft = llvm::FunctionType::get(i64, {i64, i64, i64, i64, i64}, false);
                  llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_range_probe", ft);
                  const syntax::SyntaxObj *at = code_node(pn);
                  auto k = [&](int64_t n) { return llvm::ConstantInt::getSigned(i64, n); };
                  Builder->CreateCall(ft, fn.getCallee(), {v, k(r.lo), k(r.hi), k(r.nz), k(at ? at->line * 10000 + at->col : 0)});
                },
            .is_functional = false,
            .is_visible = true,
        });
  }
  // `value_is_string(v)` (FV-4): a value may be a string in one copy of a
  // function and a number or a record in another, so each copy knows. (A
  // value that may be either in one copy is an error elsewhere: 0 here.)
  if (!reg->has("value_is_string")) {
    reg->register_prim("value_is_string",
                       PrimitiveHandler{
                           .transfer =
                               [](PNode *pn, EntrySet *es) {
                                 AType *t = make_abstract_type(sym_bool);
                                 if (pn->rvals.n >= 3 && pn->rvals[2]) {
                                   AVar *av = make_AVar(pn->rvals[2], es);
                                   bool any = false, all = true;
                                   if (av && av->out && av->out->n) {
                                     for (CreationSet *cs : *av->out) {
                                       if (!cs || !cs->sym) continue;
                                       Sym *ty = cs->sym->is_constant && cs->sym->type ? cs->sym->type : cs->sym;
                                       if (ty == sym_string) any = true;
                                       else all = false;
                                     }
                                     if (!any) t = pdb->fa->type_world.false_type;
                                     else if (all) t = pdb->fa->type_world.true_type;
                                   }
                                 }
                                 prim_emit_result(pn, es, t);
                               },
                           .emit_llvm =
                               [](PNode *pn, Fun * /*f*/) {
                                 if (pn->rvals.n < 3 || !pn->rvals[2] || pn->lvals.n < 1) return;
                                 llvm::Type *t = llvm_emit_type(sym_bool);
                                 if (!t) t = llvm::Type::getInt1Ty(*TheContext);
                                 llvm_emit_put_result(pn->lvals[0],
                                                      llvm::ConstantInt::get(t, pn->rvals[2]->type == sym_string ? 1 : 0));
                               },
                           .is_functional = true,
                           .is_visible = true,
                       });
  }
  // FO-40: `closure_is(v, id)`: is `v` a function, or a closure of one,
  // written at node `id` (`analysis_function_id`)? IFA narrows `v` on it
  // (WbCallbacks::narrowing_test), so a branch reads that closure's
  // captures. Its value is known when every value `v` may be agrees.
  if (!reg->has("closure_is")) {
    reg->register_prim(
        "closure_is",
        PrimitiveHandler{
            .transfer =
                [](PNode *pn, EntrySet *es) {
                  AType *t = make_abstract_type(sym_bool);
                  prim_uses_closures(pn, es);
                  if (pn->rvals.n >= 4 && pn->rvals[2] && pn->rvals[3]) {
                    AVar *av = make_AVar(pn->rvals[2], es);
                    int64_t id = const_id(pn->rvals[3]->sym);
                    bool any = false, all = true, seen_any = false;
                    if (av && av->out && av->out->n) {
                      for (CreationSet *cs : *av->out) {
                        if (!cs) continue;
                        seen_any = true;
                        if (closure_test_holds(id, cs)) any = true;
                        else all = false;
                      }
                      if (seen_any) {
                        if (all) t = pdb->fa->type_world.true_type;
                        else if (!any) t = pdb->fa->type_world.false_type;
                      }
                    } else if (av) {
                      // (Not known yet: this runs again once it is. "Either"
                      // would reach a branch where `v` turns out to be none.)
                      return;
                    }
                  }
                  prim_emit_result(pn, es, t);
                },
            .emit_llvm =
                [](PNode *pn, Fun * /*f*/) {
                  if (pn->rvals.n < 4 || !pn->rvals[2] || !pn->rvals[3] || pn->lvals.n < 1) return;
                  Var *v = pn->rvals[2];
                  int64_t id = const_id(pn->rvals[3]->sym);
                  llvm::Type *i1 = llvm::Type::getInt1Ty(*TheContext);
                  llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
                  auto put = [&](llvm::Value *b) {
                    llvm::Type *dst_ty = llvm_emit_type(sym_bool);
                    if (dst_ty && dst_ty != b->getType()) b = Builder->CreateZExt(b, dst_ty, "cis.zext");
                    llvm_emit_put_result(pn->lvals[0], b);
                  };
                  // The functions `v` may be: plain ones (their address) and
                  // closures' (slot 0), and whether it may be nil.
                  std::vector<Sym *> members;
                  if (v->type && v->type->type_kind == Type_SUM)
                    for (Sym *m : v->type->has) members.push_back(m);
                  else if (v->type)
                    members.push_back(v->type);
                  std::vector<std::pair<Fun *, bool>> plains;  // (function, written at id)
                  std::vector<std::pair<Sym *, bool>> closures;  // (closure type, its function is)
                  bool any = false, all = true;
                  for (Sym *m : members) {
                    Fun *g = member_fun(m);
                    if (!g) { all = false; continue; }
                    bool hit = fun_origin_id(g) == id;
                    if (m->fun) plains.push_back({g, hit});
                    else closures.push_back({m, hit});
                    if (hit) any = true;
                    else all = false;
                  }
                  if (!any || all) {
                    put(llvm::ConstantInt::get(i1, all && any ? 1 : 0));
                    return;
                  }
                  llvm::Value *val = llvm_emit_get_var(v);
                  if (!val || !val->getType()->isPointerTy()) {
                    put(llvm::ConstantInt::get(i1, 0));
                    return;
                  }
                  llvm::Function *cur = Builder->GetInsertBlock()->getParent();
                  llvm::BasicBlock *done = llvm::BasicBlock::Create(*TheContext, "cis.done", cur);
                  std::vector<std::pair<llvm::Value *, llvm::BasicBlock *>> in;
                  // A plain function's value is its address; a closure is a
                  // heap struct, never one, so compare those first.
                  for (auto &[g, hit] : plains) {
                    llvm::Function *lf = g->cg_string ? TheModule->getFunction(g->cg_string) : nullptr;
                    if (!lf) continue;
                    llvm::BasicBlock *next = llvm::BasicBlock::Create(*TheContext, "cis.next", cur);
                    Builder->CreateCondBr(Builder->CreateICmpEQ(val, lf), done, next);
                    in.push_back({llvm::ConstantInt::get(i1, hit ? 1 : 0), Builder->GetInsertBlock()});
                    Builder->SetInsertPoint(next);
                  }
                  llvm::Value *r = llvm::ConstantInt::get(i1, 0);
                  if (!closures.empty()) {
                    llvm::BasicBlock *load = llvm::BasicBlock::Create(*TheContext, "cis.clo", cur);
                    Builder->CreateCondBr(Builder->CreateIsNull(val), done, load);
                    in.push_back({llvm::ConstantInt::get(i1, 0), Builder->GetInsertBlock()});
                    Builder->SetInsertPoint(load);
                    llvm::Value *fn = Builder->CreateLoad(ptr_ty, val, "cis.fn");
                    for (auto &[ct, hit] : closures) {
                      if (!hit) continue;
                      if (llvm::Value *id = closure_identity_token(ct)) r = Builder->CreateOr(r, Builder->CreateICmpEQ(fn, id));
                    }
                  }
                  Builder->CreateBr(done);
                  in.push_back({r, Builder->GetInsertBlock()});
                  Builder->SetInsertPoint(done);
                  llvm::PHINode *phi = Builder->CreatePHI(i1, in.size(), "cis");
                  for (auto &[val_i, bb] : in) phi->addIncoming(val_i, bb);
                  put(phi);
                },
            .is_functional = true,
            .is_visible = true,
        });
  }
  if (!reg->has("wb_emit_val")) {
    reg->register_prim(
        "wb_emit_val",
        PrimitiveHandler{
            .transfer =
                [](PNode *pn, EntrySet *es) {
                  prim_emit_result(pn, es, make_abstract_type(sym_void));
                },
            .emit_llvm =
                [](PNode *pn, Fun * /*f*/) {
                  if (pn->rvals.n < 3 || !pn->rvals[2]) return;
                  llvm::Type *void_ty = llvm::Type::getVoidTy(*TheContext);
                  llvm::FunctionType *mft = llvm::FunctionType::get(void_ty, {}, false);
                  llvm::FunctionCallee mfn =
                      TheModule->getOrInsertFunction("_CG_wb_emit_dirty_marker", mft);
                  Builder->CreateCall(mft, mfn.getCallee(), {});
                  Var *arg = pn->rvals[2];
                  llvm::Value *v = llvm_emit_get_var(arg);
                  g_wb_root_kind = classify_wb_type(arg->type);
                  emit_llvm_wb_value(arg->type, v, /*quote_strings=*/true, 0);
                },
            .is_functional = false,
            .is_visible = true,
            .reads_fields = true,
        });
  }
  if (!reg->has("wb_check_adt")) {
    reg->register_prim(
        "wb_check_adt",
        PrimitiveHandler{
            .transfer =
                [](PNode *pn, EntrySet *es) {
                  prim_emit_result(pn, es, make_abstract_type(sym_void));
                },
            .check =
                [](PNode *pn, EntrySet *es) {
                  if (pn->rvals.n < 4 || !pn->rvals[2] || !pn->rvals[3] || !pn->rvals[3]->sym) {
                    return;
                  }
                  const char *tname = pn->rvals[3]->sym->constant;
                  if (!tname) return;
                  AVar *av = make_AVar(pn->rvals[2], es);
                  if (!av || !av->out || !av->out->n) return;
                  std::string prefix = std::string(tname) + "::";
                  for (CreationSet *cs : *av->out) {
                    if (!cs || !cs->sym || !cs->sym->name) continue;
                    std::string_view sv(cs->sym->name);
                    if (sv.starts_with(prefix)) return;
                  }
                  if (pn->lvals.n > 0) {
                    type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, av, av->out,
                                   make_AVar(pn->lvals[0], es));
                  }
                },
            .emit_llvm = [](PNode * /*pn*/, Fun * /*f*/) {},
            .is_functional = true,
            .is_visible = false,
        });
  }
  if (!reg->has("wb_emit_raw")) {
    reg->register_prim(
        "wb_emit_raw",
        PrimitiveHandler{
            .transfer =
                [](PNode *pn, EntrySet *es) {
                  prim_emit_result(pn, es, make_abstract_type(sym_void));
                },
            .emit_llvm =
                [](PNode *pn, Fun * /*f*/) {
                  if (pn->rvals.n < 3 || !pn->rvals[2]) return;
                  llvm::Value *v = llvm_emit_get_var(pn->rvals[2]);
                  if (!v) return;
                  llvm::Type *void_ty = llvm::Type::getVoidTy(*TheContext);
                  llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
                  llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {ptr_ty}, false);
                  llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_raw", ft);
                  Builder->CreateCall(ft, fn.getCallee(), {v});
                },
            .is_functional = false,
            .is_visible = true,
        });
  }
}

void capture_root_const_info(Sym *val_sym, CompileInfo *out_info) {
  if (!val_sym || !out_info || !pdb || !pdb->fa) return;
  Fun *top = if1->top ? if1->top->fun : nullptr;
  NodeAttr attr = extract_sym_attr(val_sym, top);
  out_info->has_inferred_const_i64 = attr.has_const_i64;
  out_info->inferred_const_i64 = attr.const_i64;
}

}  // namespace

namespace {
bool is_fn_record_field(Sym *rec_ty, int idx) {
  Sym *fsym = (idx >= 0 && idx < rec_ty->has.n) ? rec_ty->has[idx] : nullptr;
  Sym *decl_fty = fsym ? fsym->type : nullptr;
  if ((fsym && (fsym->is_fun || fsym->fun)) ||
      (decl_fty && (decl_fty->is_fun || decl_fty->fun || decl_fty->type_kind == Type_FUN))) {
    return true;
  }
  for (CreationSet *cs : rec_ty->creators) {
    if (!cs || idx < 0 || idx >= cs->vars.n || !cs->vars[idx] || !cs->vars[idx]->out) continue;
    for (CreationSet *fcs : *cs->vars[idx]->out) {
      if (fcs && fcs->sym && (fcs->sym->is_fun || fcs->sym->fun || fcs->sym->type_kind == Type_FUN)) {
        return true;
      }
    }
  }
  return false;
}

void emit_raw(const std::string &str) {
  llvm::Type *void_ty = llvm::Type::getVoidTy(*TheContext);
  llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
  llvm::Value *s = Builder->CreateGlobalString(str);
  llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {ptr_ty}, false);
  llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_raw", ft);
  Builder->CreateCall(ft, fn.getCallee(), {s});
}

// Printer functions already emitted into the current module, by record type.
llvm::Module *g_printer_module = nullptr;
std::unordered_map<Sym *, llvm::Function *> g_record_printers;
IF1 *g_wb_list_type_if1 = nullptr;
Sym *g_wb_list_type_sym = nullptr;
}  // namespace

// `void _wb_print_<id>(ptr)` for record type `ty`, emitted once per module. It
// asks the runtime whether `obj` is already being printed (`<cycle>`) or the
// nesting is too deep (`...`), then prints `Variant(f1, ...)` for ADT variants
// or `{ a: ..., b: ... }` for plain records.
llvm::Function *get_record_printer(Sym *ty) {
  if (g_printer_module != TheModule.get()) {
    g_record_printers.clear();
    g_printer_module = TheModule.get();
  }
  if (auto it = g_record_printers.find(ty); it != g_record_printers.end()) return it->second;

  llvm::Type *void_ty = llvm::Type::getVoidTy(*TheContext);
  llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
  llvm::Type *i32_ty = llvm::Type::getInt32Ty(*TheContext);
  llvm::FunctionType *pft = llvm::FunctionType::get(void_ty, {ptr_ty}, false);
  llvm::Function *pf = llvm::Function::Create(pft, llvm::Function::InternalLinkage,
                                              "_wb_print_" + std::to_string(ty->id), TheModule.get());
  g_record_printers[ty] = pf;  // before the body: recursive types call themselves

  llvm::BasicBlock *saved_bb = Builder->GetInsertBlock();
  llvm::BasicBlock::iterator saved_pt = Builder->GetInsertPoint();
  llvm::Value *obj = pf->getArg(0);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(*TheContext, "entry", pf);
  llvm::BasicBlock *body = llvm::BasicBlock::Create(*TheContext, "body", pf);
  llvm::BasicBlock *cyc = llvm::BasicBlock::Create(*TheContext, "cycle", pf);
  llvm::BasicBlock *deep = llvm::BasicBlock::Create(*TheContext, "deep", pf);
  Builder->SetInsertPoint(entry);
  llvm::FunctionType *eft = llvm::FunctionType::get(i32_ty, {ptr_ty}, false);
  llvm::FunctionCallee enter = TheModule->getOrInsertFunction("_CG_wb_print_enter", eft);
  llvm::Value *st = Builder->CreateCall(eft, enter.getCallee(), {obj}, "wb_pst");
  llvm::SwitchInst *sw = Builder->CreateSwitch(st, body, 2);
  sw->addCase(llvm::ConstantInt::get(llvm::cast<llvm::IntegerType>(i32_ty), 1), cyc);
  sw->addCase(llvm::ConstantInt::get(llvm::cast<llvm::IntegerType>(i32_ty), 2), deep);
  Builder->SetInsertPoint(cyc);
  emit_raw("<cycle>");
  Builder->CreateRetVoid();
  Builder->SetInsertPoint(deep);
  emit_raw("...");
  Builder->CreateRetVoid();

  Builder->SetInsertPoint(body);
  auto emit_field = [&](int idx) {
    if (is_fn_record_field(ty, idx)) {
      emit_raw("<fn>");
      return;
    }
    Sym *fty = nullptr;
    llvm::Value *fval = llvm_emit_record_field(ty, obj, idx, &fty);
    if (fval) {
      emit_llvm_wb_value(fty, fval, /*quote_strings=*/true, 0);
    } else {
      emit_raw("<uninit>");
    }
  };
  std::string_view tname = ty->name ? std::string_view(ty->name) : std::string_view{};
  // Variant classes are `Type::Variant`, or `module::Type::Variant` when two
  // modules define the same type name; print just the constructor name.
  if (size_t sep = tname.rfind("::"); sep != std::string_view::npos) {
    emit_raw(std::string(tname.substr(sep + 2)));
    std::vector<int> payload;
    for (int i = 0; i < ty->has.n; ++i) {
      if (ty->has[i] && ty->has[i]->name && std::strcmp(ty->has[i]->name, "_tag") == 0) continue;
      payload.push_back(i);
    }
    if (!payload.empty()) {
      emit_raw("(");
      for (size_t k = 0; k < payload.size(); ++k) {
        if (k > 0) emit_raw(", ");
        emit_field(payload[k]);
      }
      emit_raw(")");
    }
  } else {
    emit_raw("{ ");
    for (int i = 0; i < ty->has.n; ++i) {
      if (i > 0) emit_raw(", ");
      const char *fname = (ty->has[i] && ty->has[i]->name) ? ty->has[i]->name : "_";
      emit_raw(std::string(fname) + ": ");
      emit_field(i);
    }
    emit_raw(" }");
  }
  llvm::FunctionType *xft = llvm::FunctionType::get(void_ty, {}, false);
  llvm::FunctionCallee exitf = TheModule->getOrInsertFunction("_CG_wb_print_exit", xft);
  Builder->CreateCall(xft, exitf.getCallee(), {});
  Builder->CreateRetVoid();

  if (saved_bb) Builder->SetInsertPoint(saved_bb, saved_pt);
  return pf;
}

void emit_llvm_wb_value(Sym *ty, llvm::Value *v, bool quote_strings, int depth) {
  llvm::Type *void_ty = llvm::Type::getVoidTy(*TheContext);
  llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
  llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
  llvm::Type *i8_ty = llvm::Type::getInt8Ty(*TheContext);

  auto emit_raw_str = [&](const std::string &str) {
    llvm::Value *s = Builder->CreateGlobalString(str);
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {ptr_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_raw", ft);
    Builder->CreateCall(ft, fn.getCallee(), {s});
  };

  if (!v) {
    emit_raw_str("<val>");
    return;
  }

  if (ty && ty->type_kind == Type_SUM) {
    // Dispatch tagged ADT/record unions at runtime by classtag so values like
    // `if c then Some(1) else None` print as `Some(1)` or `None` instead of `<union>`.
    if (v->getType()->isPointerTy() && ty->has.n > 0) {
      std::vector<Sym *> rec_members;
      bool all_tagged_recs = true;
      for (int i = 0; i < ty->has.n; ++i) {
        Sym *m = ty->has[i];
        if (!m || m->type_kind != Type_RECORD || !m->name || m->has.n == 0) {
          all_tagged_recs = false;
          break;
        }
        rec_members.push_back(m);
      }
      // The dispatch tells members apart by classtag. If two members share a
      // tag (clones IFA did not give their own), the first arm would read the
      // other's objects through the wrong field types, so print `<union>`.
      for (size_t i = 0; all_tagged_recs && i < rec_members.size(); ++i) {
        for (size_t j = i + 1; j < rec_members.size(); ++j) {
          if (std::strcmp(cg_tag_name(rec_members[i]), cg_tag_name(rec_members[j])) == 0) {
            all_tagged_recs = false;
            break;
          }
        }
      }
      if (all_tagged_recs && !rec_members.empty()) {
        llvm::Function *cur_fn = Builder->GetInsertBlock()->getParent();
        llvm::BasicBlock *done_bb = llvm::BasicBlock::Create(*TheContext, "wb_sum_done", cur_fn);
        for (size_t i = 0; i < rec_members.size(); ++i) {
          Sym *m = rec_members[i];
          llvm::Value *eq = llvm_emit_classtag_eq(m, v);
          if (!eq) continue;
          llvm::BasicBlock *arm_bb = llvm::BasicBlock::Create(*TheContext, "wb_sum_arm", cur_fn);
          llvm::BasicBlock *next_bb = llvm::BasicBlock::Create(*TheContext, "wb_sum_next", cur_fn);
          Builder->CreateCondBr(eq, arm_bb, next_bb);
          Builder->SetInsertPoint(arm_bb);
          emit_llvm_wb_value(m, v, quote_strings, depth);
          Builder->CreateBr(done_bb);
          Builder->SetInsertPoint(next_bb);
        }
        emit_raw_str("<union>");
        Builder->CreateBr(done_bb);
        Builder->SetInsertPoint(done_bb);
        return;
      }
    }
    emit_raw_str("<union>");
    return;
  }
  if (ty && (ty->is_fun || ty->type_kind == Type_FUN)) {
    emit_raw_str("<fn>");
    return;
  }
  if (ty == sym_string && v->getType()->isPointerTy()) {
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {ptr_ty}, false);
    const char *cname = quote_strings ? "_CG_wb_emit_str" : "_CG_wb_emit_str_unquoted";
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction(cname, ft);
    Builder->CreateCall(ft, fn.getCallee(), {v});
    return;
  }
  if (ty && ty->name && std::strcmp(ty->name, "wb_list") == 0 && v->getType()->isIntegerTy(64)) {
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {i64_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_list", ft);
    Builder->CreateCall(ft, fn.getCallee(), {v});
    return;
  }
  if (ty == sym_bool && v->getType()->isIntegerTy()) {
    llvm::Value *b8 = v->getType()->isIntegerTy(8)
                          ? v
                          : (v->getType()->isIntegerTy(1)
                                 ? Builder->CreateZExt(v, i8_ty)
                                 : Builder->CreateZExt(
                                       Builder->CreateICmpNE(v, llvm::ConstantInt::get(v->getType(), 0)),
                                       i8_ty));
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {i8_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_bool", ft);
    Builder->CreateCall(ft, fn.getCallee(), {b8});
    return;
  }
  if (ty && (ty == sym_int64 || ty == sym_int || ty->num_kind == IF1_NUM_KIND_INT) &&
      v->getType()->isIntegerTy()) {
    llvm::Value *v64 = v->getType()->isIntegerTy(64) ? v : Builder->CreateSExt(v, i64_ty);
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {i64_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_i64", ft);
    Builder->CreateCall(ft, fn.getCallee(), {v64});
    return;
  }
  if (ty && ty->num_kind == IF1_NUM_KIND_FLOAT && v->getType()->isFloatingPointTy()) {
    llvm::Type *f64_ty = llvm::Type::getDoubleTy(*TheContext);
    llvm::Value *d = v->getType()->isDoubleTy() ? v : Builder->CreateFPExt(v, f64_ty);
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {f64_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_f64", ft);
    Builder->CreateCall(ft, fn.getCallee(), {d});
    return;
  }
  if (ty && ty->type_kind == Type_RECORD && v->getType()->isPointerTy()) {
    // One printer function per record type, calling itself (or other types'
    // printers) for nested fields: recursive values print to any depth, and the
    // runtime stack in `_CG_wb_print_enter` turns a cycle into `<cycle>`.
    if (llvm::Function *pf = get_record_printer(ty)) {
      Builder->CreateCall(pf, {v});
    } else {
      emit_raw_str("<val>");
    }
    return;
  }
  if (!ty && v->getType()->isIntegerTy(1)) {
    llvm::Value *b8 = Builder->CreateZExt(v, i8_ty);
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {i8_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_bool", ft);
    Builder->CreateCall(ft, fn.getCallee(), {b8});
    return;
  }
  if (!ty && v->getType()->isIntegerTy(64)) {
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {i64_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_i64", ft);
    Builder->CreateCall(ft, fn.getCallee(), {v});
    return;
  }
  emit_raw_str("<val>");
}

// IFA clones a Sym (a type it splits, a function it specializes) through
// this hook, so the copy must carry the Sym's contents, not just its name.
// A bare `new Sym()` lost `has`: a record class IFA split into two creation
// sets got a clone with unnamed members, and setting a field through it
// (`c.t.h = 5` where `c.t` is a split `Cons`) found no field and emitted
// nothing. Same shape as pyc's PycSymbol::copy.
IFASymbol *WbSymbol::copy() {
  auto *s = new WbSymbol();
  s->filename = filename;
  s->line_no = line_no;
  s->col_no = col_no;
  if (sym) {
    s->sym = sym->copy();
  } else {
    s->sym = new Sym();
    if1_register_sym(if1, s->sym, nullptr);
  }
  s->sym->asymbol = s;
  if (s->sym->type_kind != Type_NONE) s->sym->type = s->sym;
  return s;
}

IFAAST *WbAST::copy_tree(ASTCopyContext *context) { return copy_node(context); }

IFAAST *WbAST::copy_node(ASTCopyContext * /*context*/) {
  auto *a = new WbAST();
  a->filename = filename;
  a->line_no = line_no;
  a->col_no = col_no;
  a->sym_ptr = sym_ptr;
  a->node = node;
  return a;
}

std::string display_names_in(std::string text) {
  if (text.find("__wb_") == std::string::npos) return text;
  auto is_ident = [](unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
  };
  auto is_digit = [](unsigned char c) { return c >= '0' && c <= '9'; };
  std::string out;
  out.reserve(text.size());
  size_t i = 0;
  const size_t n = text.size();
  while (i < n) {
    if (text.compare(i, 11, "__wb_deffn_") == 0 || text.compare(i, 11, "__wb_recfn_") == 0) {
      size_t start = i + 11;
      size_t j = start;
      bool matched = false;
      while (j < n && is_ident(static_cast<unsigned char>(text[j]))) {
        if (text[j] == '_' && j + 1 < n && is_digit(static_cast<unsigned char>(text[j + 1]))) {
          size_t k = j + 1;
          while (k < n && is_digit(static_cast<unsigned char>(text[k]))) ++k;
          out.append(text, start, j - start);
          i = k;
          matched = true;
          break;
        }
        ++j;
      }
      if (matched) continue;
    } else if (text.compare(i, 8, "__wb_fn_") == 0 && i + 8 < n &&
               is_digit(static_cast<unsigned char>(text[i + 8]))) {
      size_t k = i + 8;
      while (k < n && is_digit(static_cast<unsigned char>(text[k]))) ++k;
      out.append("function");
      i = k;
      continue;
    }
    out.push_back(text[i++]);
  }
  return out;
}

std::string display_type_name(const std::string &name) {
  if (name.rfind("__wb_deffn_", 0) == 0 || name.rfind("__wb_recfn_", 0) == 0) {
    return "function '" + display_names_in(name) + "'";
  }
  if (name.rfind("__wb_fn_", 0) == 0) return "function";
  if (name == "wb_list") return "list";
  return display_names_in(name);
}

WbCallbacks::WbCallbacks() {
  value_roles().clear();
  fn_lambda_nodes().clear();
}

Var *WbCallbacks::narrowing_test(PNode *def, Sym **arg) {
  if (!def || !def->prim || def->prim->index != P_prim_primitive || def->rvals.n < 4) return nullptr;
  Sym *name = def->rvals[1] ? def->rvals[1]->sym : nullptr;
  if (!name || !name->name || std::strcmp(name->name, "closure_is") != 0) return nullptr;
  if (!def->rvals[3] || !def->rvals[3]->sym) return nullptr;
  *arg = def->rvals[3]->sym;
  return def->rvals[2];
}
bool WbCallbacks::narrowing_test_holds(Sym *arg, CreationSet *cs) { return closure_test_holds(const_id(arg), cs); }

Sym *WbCallbacks::new_Sym(cchar *name) {
  auto *ws = new WbSymbol();
  Sym *s = new Sym();
  if1_register_sym(if1, s, name);
  s->asymbol = ws;
  ws->sym = s;
  return s;
}

namespace {

// A violation as IFA rendered it, with the guest nodes it involves.
struct PendingViolation {
  ATypeViolation *v = nullptr;
  bool is_error = true;
  diag::SourceRange range;
  std::string text;
  const syntax::SyntaxObj *node = nullptr;
  // "called from" sites, as IFA prints them (to `print_call_depth`): notes.
  std::vector<const syntax::SyntaxObj *> note_sites;
  // Every call site on the violation's call chains (for deduplication).
  std::vector<const syntax::SyntaxObj *> chain_sites;
};

std::vector<PendingViolation> *g_pending_violations = nullptr;

const syntax::SyntaxObj *ast_node(IFAAST *ast) {
  if (auto *w = dynamic_cast<WbAST *>(ast)) return w->node;
  return nullptr;
}

const syntax::SyntaxObj *code_node(PNode *p) {
  return (p && p->code) ? ast_node(p->code->ast) : nullptr;
}
static bool effect_tagged(PNode *pn) {
  const syntax::SyntaxObj *n = code_node(pn);
  if (!n) return false;
  auto it = n->props.find("effect_tag");
  return it != n->props.end() && it->second != 0;
}

// The guest node of the location IFA reports a violation at (the same
// candidates, in the same order, as `find_violation_user_loc`).
const syntax::SyntaxObj *violation_node(ATypeViolation *v, int line) {
  const syntax::SyntaxObj *cands[4] = {
      (v->send && v->send->var) ? code_node(v->send->var->def) : nullptr,
      (v->av && v->av->var) ? code_node(v->av->var->def) : nullptr,
      (v->send && v->send->var && v->send->var->sym) ? ast_node(v->send->var->sym->ast) : nullptr,
      (v->av && v->av->var && v->av->var->sym) ? ast_node(v->av->var->sym->ast) : nullptr};
  for (const syntax::SyntaxObj *n : cands) {
    if (n && line > 0 && n->line == line) return n;
  }
  for (const syntax::SyntaxObj *n : cands) {
    if (n) return n;
  }
  return nullptr;
}

std::vector<AEdge *> sorted_edges(EntrySet *es) {
  Vec<AEdge *> edges;
  if (es) {
    for (AEdge *e : es->edges) {
      if (e) edges.add(e);
    }
  }
  qsort(edges.v, edges.n, sizeof(edges[0]), compar_edge_id);
  return std::vector<AEdge *>(edges.begin(), edges.end());
}

// Mirrors `show_call_tree`: the call sites above `p` (depth > 1), up to
// `max_depth`, de-duplicated.
void collect_call_sites(PNode *p, EntrySet *es, int depth, int max_depth,
                        std::vector<const syntax::SyntaxObj *> &out,
                        std::unordered_set<const void *> &seen) {
  depth++;
  if (depth > max_depth || !p || !p->code) return;
  if (!seen.insert(p).second) return;
  if (depth > 1 && p->code->line() > 0) {
    if (const syntax::SyntaxObj *n = code_node(p)) out.push_back(n);
  }
  for (AEdge *e : sorted_edges(es)) collect_call_sites(e->pnode, e->from, depth, max_depth, out, seen);
}

std::vector<const syntax::SyntaxObj *> violation_call_sites(ATypeViolation *v, int max_depth) {
  std::vector<const syntax::SyntaxObj *> out;
  std::unordered_set<const void *> seen;
  if (v->send && v->send->var) {
    collect_call_sites(v->send->var->def, (EntrySet *)v->send->contour, 0, max_depth, out, seen);
  } else if (v->av && v->av->contour_is_entry_set) {
    for (AEdge *e : sorted_edges((EntrySet *)v->av->contour)) {
      collect_call_sites(e->pnode, e->from, 1, max_depth, out, seen);
    }
  } else if (v->av && v->av->contour != GLOBAL_CONTOUR) {
    AVar *d = ((CreationSet *)v->av->contour)->defs.first_in_set();
    if (d && d->var && d->var->def && d->contour_is_entry_set) {
      collect_call_sites(d->var->def, (EntrySet *)d->contour, 1, max_depth, out, seen);
    }
  }
  return out;
}

// A run-time error message the LLVM backend writes (a division by zero)
// names the main program by its file, as compile-time diagnostics do.
cchar *display_path(cchar *pathname) {
  return std::strcmp(pathname, "<input>") == 0 ? diag::main_file_name() : pathname;
}
[[maybe_unused]] const bool g_display_path_set = (llvm_codegen_display_path = display_path, true);

void collect_violation(void *, ATypeViolation *v, cchar *filename, int line, int col,
                       bool is_error, cchar *text) {
  PendingViolation pv;
  pv.v = v;
  pv.is_error = is_error;
  if (filename && line > 0) {
    if (std::strcmp(filename, "<input>") == 0) {
      pv.range = diag::SourceRange{nullptr, line, col};
    } else {
      pv.range = diag::SourceRange{syntax::SyntaxObj::intern_file(filename), line, col};
    }
  }
  pv.text = text ? text : "";
  pv.node = violation_node(v, line);
  if (pv.node && pv.range.line == pv.node->line && pv.range.file == pv.node->file &&
      pv.node->end_line > 0) {
    pv.range.end_line = pv.node->end_line;
    pv.range.end_col = pv.node->end_col;
  }
  pv.note_sites = violation_call_sites(v, fa ? fa->print_call_depth : 2);
  pv.chain_sites = violation_call_sites(v, 64);
  // A violation inside an imported module is usually caused by how the
  // program calls it: note the first call from the program itself too.
  if (pv.range.file && std::none_of(pv.note_sites.begin(), pv.note_sites.end(),
                                    [](const syntax::SyntaxObj *n) { return !n->file; })) {
    for (const syntax::SyntaxObj *site : pv.chain_sites) {
      if (!site->file) {
        pv.note_sites.push_back(site);
        break;
      }
    }
  }
  if (g_pending_violations) g_pending_violations->push_back(std::move(pv));
}

bool before(int l1, int c1, int l2, int c2) { return l1 < l2 || (l1 == l2 && c1 <= c2); }

// Whether `outer`'s source span contains `inner`'s (same file, both spanned).
bool span_contains(const syntax::SyntaxObj *outer, const syntax::SyntaxObj *inner) {
  if (!outer || !inner || outer->file != inner->file || outer->end_line <= 0 ||
      inner->end_line <= 0 || outer->line <= 0 || inner->line <= 0) {
    return false;
  }
  return before(outer->line, outer->col, inner->line, inner->col) &&
         before(inner->end_line, inner->end_col, outer->end_line, outer->end_col);
}

// Same node, same position, or one span inside the other.
bool related_nodes(const syntax::SyntaxObj *a, const syntax::SyntaxObj *b) {
  if (!a || !b) return false;
  if (a == b) return true;
  if (a->file == b->file && a->line > 0 && a->line == b->line && a->col == b->col) return true;
  return span_contains(a, b) || span_contains(b, a);
}

// The analysis variable of `v` in entry set `es`, if the analysis made one
// (the lookup `make_AVar` does, without creating anything).
AVar *existing_avar(Var *v, EntrySet *es) {
  if (!v || !es) return nullptr;
  void *contour = es;
  if (v->sym && v->sym->nesting_depth) {
    if (es->fun && es->fun->sym && v->sym->nesting_depth != es->fun->sym->nesting_depth + 1) {
      contour = es->display[v->sym->nesting_depth - 1];
    }
  } else if (!v->is_internal) {
    contour = GLOBAL_CONTOUR;
  }
  return contour ? v->avars.get(contour) : nullptr;
}

bool untyped(const AVar *av) {
  return av && (!av->out || av->out == fa->type_world.bottom_type || av->out->n == 0);
}

PNode *defining_pnode(const ATypeViolation *v) {
  return (v->av && v->av->var) ? v->av->var->def : nullptr;
}

PNode *violation_pnode(const ATypeViolation *v) {
  if (v->send && v->send->var && v->send->var->def) return v->send->var->def;
  return defining_pnode(v);
}

// B4 (docs/STEP12_DIAGNOSTICS.md §2.2): a "has no type" violation that is a
// consequence of another failure is dropped:
//  1. it is produced by the same IF1 node as another (not "has no type")
//     violation, or its guest node is at, around, or inside that violation's;
//  2. its value is computed from a value that itself has no type (the failure
//     upstream is reported instead; the most-upstream "has no type", whose
//     inputs are all typed, is kept unless 1 or 3 applies);
//  3. it is a call on another violation's call chain (its callee failed to
//     type).
bool is_consequential_notype(const PendingViolation &v, const std::vector<PendingViolation> &all) {
  if (v.v->kind != ATypeViolation_kind::NOTYPE) return false;
  PNode *pn = defining_pnode(v.v);
  if (pn && v.v->av && v.v->av->contour_is_entry_set) {
    auto *es = static_cast<EntrySet *>(v.v->av->contour);
    for (Var *rv : pn->rvals) {
      if (rv && rv != v.v->av->var && untyped(existing_avar(rv, es))) return true;
    }
  }
  for (const PendingViolation &w : all) {
    if (&w == &v || w.v->kind == ATypeViolation_kind::NOTYPE) continue;
    if (pn && pn == violation_pnode(w.v)) return true;
    if (related_nodes(v.node, w.node)) return true;
    for (const syntax::SyntaxObj *site : w.chain_sites) {
      if (related_nodes(v.node, site)) return true;
    }
  }
  return false;
}

// A type as the guest sees it (`display_type_name(const std::string &)`); an
// anonymous function is `function at L:C`.
std::string display_type_name(Sym *t) {
  if (!t) return "?";
  std::string name = t->name ? t->name : (t->type && t->type->name ? t->type->name : "?");
  if (name.rfind("__wb_fn_", 0) == 0) {
    const syntax::SyntaxObj *n = ast_node(t->ast);
    if (n && n->line > 0) {
      std::string where = n->file ? std::filesystem::path(n->file).filename().string() + ":" : "";
      return diag::strf("function at %s%d:%d", where.c_str(), n->line, n->col);
    }
  }
  return ifa_bridge::display_type_name(name);
}

// The offending types of a violation, as `show_illegal_type` prints them.
std::vector<std::string> violation_types(ATypeViolation *v) {
  std::vector<std::string> out;
  if (!v->type) return out;
  AType *t = (v->type->type && v->type->type->sorted.n) ? v->type->type : v->type;
  for (CreationSet *cs : t->sorted) {
    if (!cs || !cs->sym) continue;
    Sym *ty = cs->sym->type ? cs->sym->type : cs->sym;
    std::string name = display_type_name(ty);
    if (std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
  }
  return out;
}

// The binary operator whose operand a violation is about (`+` for
// `send(operator, a, +, b)`; `==` / `!=` for the `wb_eq` / `wb_ne` primitives
// they lower to), or "".
std::string operator_name(const ATypeViolation *v) {
  PNode *pn = (v->send && v->send->var) ? v->send->var->def : nullptr;
  Code *c = pn ? pn->code : nullptr;
  if (!c || c->kind != Code_SEND || c->rvals.n < 3) return {};
  if (c->rvals[0] == sym_operator && c->rvals.n == 4 && c->rvals[2] && c->rvals[2]->name) {
    return c->rvals[2]->name;
  }
  if (c->rvals[0] == sym_primitive && c->rvals[1] && c->rvals[1]->name) {
    if (std::strcmp(c->rvals[1]->name, "wb_eq") == 0) return "==";
    if (std::strcmp(c->rvals[1]->name, "wb_ne") == 0) return "!=";
  }
  return {};
}

// The primitive a violation is about (`str_concat` for
// `send(primitive, str_concat, a, b)`), or "" for an operator's primitive or
// a workbench internal.
std::string primitive_name(const ATypeViolation *v) {
  PNode *pn = (v->send && v->send->var) ? v->send->var->def : nullptr;
  Code *c = pn ? pn->code : nullptr;
  if (!c || c->kind != Code_SEND || c->rvals.n < 2) return {};
  if (c->rvals[0] != sym_primitive || !c->rvals[1] || !c->rvals[1]->name) return {};
  std::string_view name = c->rvals[1]->name;
  if (name.starts_with("wb_") || name.starts_with("__wb_")) return {};
  return std::string(name);
}

// A violation's message in the guest's terms: `<head><sep><types>`, so that
// violations at one place that differ only in the offending type merge.
struct GuestMessage {
  std::string head;
  std::string sep;
  std::vector<std::string> got;
  std::string text() const {
    std::string out = head;
    if (!got.empty()) {
      out += sep;
      for (size_t i = 0; i < got.size(); ++i) out += (i ? " or " : "") + got[i];
    }
    return out;
  }
};

// Messages for the kinds the guest can be told about in its own terms (B1-B3):
// a value with a role (`condition of 'if' must be bool, got int64`), or an
// operand (`invalid operand to '+': string`, or `... in '**'` when a macro
// wrote the operation). Returns false to keep IFA's own wording.
bool guest_message(const ATypeViolation *v, const syntax::SyntaxObj *node, GuestMessage *out) {
  if (v->kind != ATypeViolation_kind::PRIMITIVE_ARGUMENT) return false;
  std::vector<std::string> got = violation_types(const_cast<ATypeViolation *>(v));
  if (got.empty()) got.push_back("no type");
  Sym *sym = (v->av && v->av->var) ? v->av->var->sym : nullptr;
  if (auto it = value_roles().find(sym); sym && it != value_roles().end()) {
    *out = GuestMessage{it->second.desc + " must be " + it->second.expected, ", got ", got};
    return true;
  }
  if (!node) return false;
  // A computed condition (`name_literal_condition` names only literals): the
  // violation is IFA's bool check on the IF itself.
  if (PNode *pn = (v->send && v->send->var) ? v->send->var->def : nullptr;
      pn && pn->code && pn->code->kind == Code_IF) {
    if (node->core.kind == parse::CoreFormKind::BinOp && node->core.op >= 0 &&
        static_cast<size_t>(node->core.op) < node->children.size()) {
      const std::string &op = node->children[static_cast<size_t>(node->core.op)]->text;
      if (op == "&&" || op == "||") {
        *out = GuestMessage{role_desc(node, "operand", "of", "in", op) + " must be bool", ", got ",
                            got};
        return true;
      }
    }
    const char *kw = node->core.kind == parse::CoreFormKind::While ? "while" : "if";
    *out = GuestMessage{role_desc(node, "condition", "of", "in", kw) + " must be bool", ", got ",
                        got};
    return true;
  }
  if (!node->description.empty()) {
    *out = GuestMessage{"invalid " + node->description, ": ", got};
    return true;
  }
  std::string user = syntax::user_construct(node);
  if (!user.empty()) {
    *out = GuestMessage{"invalid operand in '" + user + "'", ": ", got};
    return true;
  }
  std::string op = operator_name(v);
  if (!op.empty()) {
    *out = GuestMessage{"invalid operand to '" + op + "'", ": ", got};
    return true;
  }
  std::string prim = primitive_name(v);
  // In the name the program sees it by (`provide string_concat as
  // str_concat;`).
  if (const PrimRegistry *reg = PrimRegistry::active(); reg && !prim.empty()) {
    if (const ModuleView *view = reg->view_for(node->scopes)) {
      for (const auto &[visible, target] : view->provided) {
        if (reg->canonical(target) == prim) {
          prim = visible;
          break;
        }
      }
    }
  }
  if (!prim.empty()) {
    *out = GuestMessage{"invalid argument to '" + prim + "'", ": ", got};
    return true;
  }
  return false;
}

// The message of a violation as IFA rendered it (`<file>:L:C: error: <message>`,
// then a source caret, `called from` lines, and `note: candidates are:` with one
// candidate per line): the message without its location prefix, keeping any
// continuation lines of the message itself (`  class '...'`). The candidates go
// to `*candidates`; the location, caret, and call chain are structured already.
std::string ifa_violation_message(const std::string &text, std::vector<std::string> *candidates) {
  std::vector<std::string> lines;
  size_t start = 0;
  while (start < text.size()) {
    size_t nl = text.find('\n', start);
    if (nl == std::string::npos) nl = text.size();
    lines.push_back(text.substr(start, nl - start));
    start = nl + 1;
  }
  if (lines.empty()) return {};
  std::string msg = lines[0];
  for (const char *sev : {": error: ", ": warning: "}) {
    size_t p = msg.find(sev);
    if (p != std::string::npos) {
      msg = msg.substr(p + std::strlen(sev));
      break;
    }
  }
  for (const char *sev : {"error: ", "warning: "}) {
    if (msg.rfind(sev, 0) == 0) msg = msg.substr(std::strlen(sev));
  }
  while (!msg.empty() && msg.back() == ' ') msg.pop_back();
  bool in_candidates = false;
  for (size_t i = 1; i < lines.size(); ++i) {
    const std::string &l = lines[i];
    if (l.empty() || l.rfind("    ", 0) == 0) continue;  // source caret
    if (l.find_first_not_of(' ') != 0 && l.find("called from ") != std::string::npos) continue;
    if (l == "note: candidates are:") {
      in_candidates = true;
      continue;
    }
    if (in_candidates && l[0] != ' ') {
      candidates->push_back(l);
      continue;
    }
    msg += "\n" + l;
  }
  return msg;
}

}  // namespace

void WbCallbacks::report_analysis_errors(Vec<ATypeViolation *> &) {
  if (!fa) return;
  fa->show_violation_output = false;
  std::vector<PendingViolation> pending;
  g_pending_violations = &pending;
  show_violations_each(fa, collect_violation, nullptr);
  g_pending_violations = nullptr;
  // One diagnostic per place and message; violations there that differ only
  // in the offending type (several contours of one call) are merged.
  struct Report {
    diag::Diagnostic d;
    GuestMessage msg;
    bool structured = false;
  };
  std::vector<Report> reports;
  for (const PendingViolation &pv : pending) {
    if (is_consequential_notype(pv, pending)) continue;
    GuestMessage gm;
    bool structured = guest_message(pv.v, pv.node, &gm);
    std::vector<std::string> candidates;
    std::string message = structured ? std::string() : display_names_in(ifa_violation_message(pv.text, &candidates));
    auto same_place = [&](const Report &r) {
      return r.d.range.file == pv.range.file && r.d.range.line == pv.range.line &&
             r.d.range.col == pv.range.col && r.structured == structured &&
             (structured ? r.msg.head == gm.head : r.d.message == message);
    };
    if (auto it = std::find_if(reports.begin(), reports.end(), same_place); it != reports.end()) {
      for (const std::string &g : gm.got) {
        if (std::find(it->msg.got.begin(), it->msg.got.end(), g) == it->msg.got.end()) {
          it->msg.got.push_back(g);
        }
      }
      if (pv.is_error) it->d.severity = diag::Severity::Error;
      for (const syntax::SyntaxObj *site : pv.note_sites) {
        diag::SourceRange r = syntax::range_of(site);
        bool have = std::any_of(it->d.notes.begin(), it->d.notes.end(), [&](const diag::Diagnostic &n) {
          return n.range.file == r.file && n.range.line == r.line && n.range.col == r.col;
        });
        if (have) continue;
        diag::Diagnostic n;
        n.severity = diag::Severity::Note;
        n.code = "type";
        n.range = r;
        n.message = "called from here";
        it->d.notes.push_back(std::move(n));
      }
      continue;
    }
    diag::Diagnostic d;
    d.severity = pv.is_error ? diag::Severity::Error : diag::Severity::Warning;
    d.code = "type";
    d.range = pv.range;
    d.node_id = pv.node ? pv.node->node_id : 0;
    d.message = message;
    for (diag::Diagnostic &n : syntax::expansion_notes(pv.node)) d.notes.push_back(std::move(n));
    for (const syntax::SyntaxObj *site : pv.note_sites) {
      diag::Diagnostic n;
      n.severity = diag::Severity::Note;
      n.code = "type";
      n.range = syntax::range_of(site);
      n.message = "called from here";
      d.notes.push_back(std::move(n));
    }
    for (const std::string &c : candidates) {
      diag::Diagnostic n;
      n.severity = diag::Severity::Note;
      n.code = "type";
      n.message = "candidate: " + display_names_in(c);
      d.notes.push_back(std::move(n));
    }
    reports.push_back(Report{std::move(d), gm, structured});
  }
  for (Report &r : reports) {
    if (r.structured) r.d.message = r.msg.text();
    diag::emit(std::move(r.d));
  }
  if (fruntime_errors) {
    char *buf = nullptr;
    size_t size = 0;
    if (FILE *memfp = open_memstream(&buf, &size)) {
      show_numeric_coercions(fa, memfp);
      std::fclose(memfp);
      if (buf && size > 0) diag::emit_message(diag::Severity::Warning, "type", diag::SourceRange{}, buf);
      std::free(buf);
    }
  }
}

namespace {

AnalysisRunObserver *g_run_observer = nullptr;
bool g_run_capture = false;
std::vector<std::pair<std::string, std::optional<std::string>>> g_purposes;

std::optional<std::string> current_defining_module() {
  return g_purposes.empty() ? std::nullopt : g_purposes.back().second;
}

// The run between run_ifa_analyze and end_ifa_run.
struct PendingRun {
  bool active = false;
  AnalysisRun run;
};
PendingRun g_pending;

std::string default_purpose(const char *label) {
  std::string l = label;
  if (l == "<langwb-syntax-stage>") return "syntax_stage";
  if (l == "<langwb-persistent>") return "macro-jit";
  if (l == "<langwb-aot>") return "aot";
  return "final";
}

std::vector<std::string> split_lines(const char *buf, size_t n) {
  std::vector<std::string> out;
  size_t start = 0;
  for (size_t i = 0; i < n; ++i) {
    if (buf[i] == '\n') {
      out.emplace_back(buf + start, i - start);
      start = i + 1;
    }
  }
  if (start < n) out.emplace_back(buf + start, n - start);
  return out;
}

// Every IFA run langwb makes goes through here (Step 13 M0, docs/STEP13_EXPLORER.md).
// LANGWB_IFA_RUNS=1 reports each run on stderr: its number, label, outcome,
// FA passes and time. LANGWB_IFA_RUNS_JSON=<dir> also turns on IFA's explorer
// recording and writes each run's explorer data to <dir>/run-<n>.json,
// reporting its size and the time to write it (and then the run is not
// captured for an observer: dump_html consumed the recording). Neither
// changes a result.
// `__main__`'s locals are at depth 1, and the functions local to another one
// are global (depth 0). IFA's fixup gives a still LOCALLY_NESTED Sym the depth
// of the first closure that uses it, owners first by depth (issues/169), but
// langwb's closures are themselves LOCALLY_NESTED when sorted, so a function
// that a nested closure reached first got a depth too deep for its owner, whose
// contour's display was then indexed out of bounds: a top-level helper in Step
// 17 FO-21, a local function in Step 22 MU-22. langwb closure-converts, so a
// function reads only its own locals (always at the depth IFA gives them),
// `__main__`'s, and other functions' names, which are constants: no contour of
// the owner is needed to find one, and giving a local function its real depth
// would only make a copy of it for each copy of its owner.
void assign_nesting_depths() {
  for (Sym *f : if1->allclosures) {
    if (f && f->nesting_depth == LOCALLY_NESTED && f->in != sym___main__) f->nesting_depth = 0;
  }
  for (Sym *s : if1->allsyms) {
    if (s && s->nesting_depth == LOCALLY_NESTED && s->in == sym___main__) s->nesting_depth = 1;
  }
}

int run_ifa_analyze(const char *label) {
  static const bool report = [] {
    const char *e = std::getenv("LANGWB_IFA_RUNS");
    return e && *e && std::strcmp(e, "0") != 0;
  }();
  static const char *json_dir = [] {
    const char *e = std::getenv("LANGWB_IFA_RUNS_JSON");
    return e && *e ? e : nullptr;
  }();
  static int run_no = 0;
  if (json_dir) {
    ifa_dump_json = 1;
    fa_events_enable();
    inline_events_enable();
  }
  ifa_explorer_enable(g_run_observer && g_run_capture && !json_dir);
  ++run_no;
  struct timespec t0, t1, t2;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  clear_result_copies();
  assign_nesting_depths();
  // Step 18 M3: a lambda marked `analysis_root` (a language's task) is a
  // root; the objects of the types separated by site are kept apart per
  // root too, so two tasks calling one helper get cells of their own.
  if (!g_site_types.empty()) {
    std::vector<Sym *> roots;
    for (auto &[fn, node] : fn_lambda_nodes())
      if (is_analysis_root(node)) roots.push_back(fn);
    std::sort(roots.begin(), roots.end(), [](Sym *a, Sym *b) { return a->id < b->id; });
    for (Sym *t : g_site_types)
      for (Sym *r : roots) ifa_demand_root_separation(t, r);
  }
  const int r = ifa_analyze(label);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  if (r >= 0 && pdb) compute_effects(pdb->fa, label);
  const int passes = analysis_pass;
  auto ms = [](const timespec &a, const timespec &b) {
    return (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) * 1e-6;
  };
  long long json_bytes = -1;
  if (json_dir) {
    char base[4096];
    std::snprintf(base, sizeof base, "%s/run-%03d", json_dir, run_no);
    dump_html(pdb->fa, base, base);
    std::error_code ec;
    const auto sz = std::filesystem::file_size(std::string(base) + ".json", ec);
    if (!ec) json_bytes = static_cast<long long>(sz);
  }
  clock_gettime(CLOCK_MONOTONIC, &t2);
  if (report || json_dir) {
    std::fprintf(stderr, "ifa-run %d %s %s passes=%d ms=%.1f", run_no, label,
                 r < 0 ? "failed" : "ok", passes, ms(t0, t1));
    if (json_dir) std::fprintf(stderr, " json_bytes=%lld json_ms=%.1f", json_bytes, ms(t1, t2));
    std::fputc('\n', stderr);
  }
  if (g_run_observer) {
    g_pending.active = true;
    g_pending.run = AnalysisRun{};
    g_pending.run.purpose = g_purposes.empty() ? default_purpose(label) : g_purposes.back().first;
    if (!g_purposes.empty()) g_pending.run.defining_module = g_purposes.back().second;
    g_pending.run.ok = r >= 0;
    g_pending.run.passes = passes;
    g_pending.run.pass_limit_hit = pdb && pdb->fa && pdb->fa->pass_limit_hit;
    g_pending.run.ms = ms(t0, t1);
  }
  return r;
}

// Where generated LLVM IR goes: nowhere, or (while capturing) a buffer that
// end_ifa_run attaches to the run.
struct IrSink {
  FILE *fp = nullptr;
  char *buf = nullptr;
  size_t size = 0;
  bool capturing = false;
  IrSink() {
    capturing = g_pending.active && g_run_capture;
    fp = capturing ? open_memstream(&buf, &size) : std::fopen("/dev/null", "w");
  }
  FILE *get() { return fp ? fp : stderr; }
  ~IrSink() {
    if (fp) std::fclose(fp);
    if (capturing && buf) g_pending.run.codegen_lines = split_lines(buf, size);
    std::free(buf);
  }
};

// Ends the current IFA session: hands the run (if any) to the observer,
// with its explorer data while capturing, then resets IFA.
void end_ifa_run() {
  if (g_pending.active) {
    g_pending.active = false;
    AnalysisRun run = std::move(g_pending.run);
    if (g_run_capture && ifa_explorer_recording && pdb) {
      IfaExplorerData d = ifa_explorer_data(pdb->fa, {}, "LLVM", run.codegen_lines);
      run.captured = true;
      run.liveness_computed = d.liveness_computed;
      run.explorer_json = std::move(d.document_json);
      for (IfaExplorerPass &p : d.passes) {
        run.explorer_passes.push_back(AnalysisPass{p.pass, p.summary_only, p.keyframe,
                                                   std::move(p.summary_json),
                                                   std::move(p.data_json)});
      }
    }
    if (g_run_observer) g_run_observer->analysis_run(std::move(run));
  }
  ifa_explorer_enable(false);
  // Clear all per-run global tables holding IFA / LLVM pointers before
  // `ifa_reset()` frees them, preventing UAF/ABA on subsequent runs.
  g_impure_funs.clear();
  g_es_prims_own.clear();
  g_es_prims.clear();
  g_cs_write.clear();
  g_cs_written_deep.clear();
  g_es_writes.clear();
  g_es_direct.clear();
  g_es_total.clear();
  g_group_holds.clear();
  g_param_modes.clear();
  g_probe_ranges.clear();
  g_record_printers.clear();
  g_printer_module = nullptr;
  g_wb_list_type_sym = nullptr;
  g_wb_list_type_if1 = nullptr;
  g_site_types.clear();
  g_nullary_globals.clear();
  g_nullary_init = nullptr;
  g_range_operators.clear();
  g_ended_lets.clear();
  clear_result_copies();
  ifa_reset();
}

}  // namespace

ScopedAnalysisRunObserver::ScopedAnalysisRunObserver(AnalysisRunObserver *obs, bool capture)
    : prev_(g_run_observer), prev_capture_(g_run_capture) {
  g_run_observer = obs;
  g_run_capture = obs && capture;
}

ScopedAnalysisRunObserver::~ScopedAnalysisRunObserver() {
  g_run_observer = prev_;
  g_run_capture = prev_capture_;
}

ScopedAnalysisPurpose::ScopedAnalysisPurpose(std::string purpose,
                                             std::optional<std::string> defining_module) {
  g_purposes.emplace_back(std::move(purpose), std::move(defining_module));
}

ScopedAnalysisPurpose::~ScopedAnalysisPurpose() { g_purposes.pop_back(); }

ScopedLowerPhase::ScopedLowerPhase(LowerPhase phase) : prev_(g_lower_phase) {
  g_lower_phase = phase;
}
ScopedLowerPhase::~ScopedLowerPhase() { g_lower_phase = prev_; }

void set_range_probes(bool on) { g_range_probes = on; }

bool analyze_syntax(const syntax::SyntaxObj *root, PrimRegistry *prims, AnalysisAttrs *out_attrs) {
  if (!root || !out_attrs) return false;

  PrimRegistry local_prims;
  PrimRegistry *reg = prims ? prims : &local_prims;
  ensure_wb_result_registered(reg);

  ResolutionInfo resolved;
  ResolveEnv renv;
  if (!resolve_node(root, renv, reg, resolved)) return false;

  auto *cb = new WbCallbacks();
  ifa_init(cb);
  if1->partial_default = Partial_NEVER;
  init_default_builtin_types();
  (void)wb_list_type_sym();
  new_builtin_global_variable(sym___main__, "__main__");
  reg->install_into_if1();

  Code *code = nullptr;
  Env env;
  NodeSymMap node_syms;
  RecordFieldMap record_fields;
  FnSymMap fn_syms;
  CallSymMap call_syms;
  LowerCtx lctx{.enclosing_fn = sym___main__,
                .node_syms = &node_syms,
                .record_fields = &record_fields,
                .fn_syms = &fn_syms,
                .call_syms = &call_syms,
                .resolved = &resolved};
  init_adt_types(lctx, prims);
  Sym *val = lower_expr(root, &code, env, lctx);
  code = with_nullary_init(code);
  if (!val) {
    PrimRegistry::set_active(nullptr);
    end_ifa_run();
    return false;
  }

  Sym *prim_name = if1_make_symbol(if1, "wb_result");
  Sym *discard = new_Sym();
  if1_send(if1, &code, 3, 1, sym_primitive, prim_name, val, discard);

  Sym *fn = sym___main__;
  fn->cont = new_Sym();
  fn->cont->var = new Var(fn->cont);
  fn->ret = sym_nil;
  if1_send(if1, &code, 4, 0, sym_primitive, sym_reply, fn->cont, fn->ret);
  if1_closure(if1, fn, code, 1, &fn);
  if1->top = fn;

  finalize_types(if1);
  build_type_hierarchy();

  if (run_ifa_analyze("<langwb-syntax-stage>") < 0) {
    PrimRegistry::set_active(nullptr);
    end_ifa_run();
    return false;
  }
  compute_purity(pdb->fa);
  compute_param_modes(pdb->fa);
  compute_unwritten(pdb->fa);
  out_attrs->set_group_holds(g_group_holds);
  debug_ranges(pdb->fa);

  for (const auto &[binder_node, depth] : resolved.binder_depth) {
    (void)depth;
    if (binder_node) out_attrs->add_binder(binder_node->node_id);
  }
  for (const auto &[ref_id, binder_node] : resolved.ref_to_binder) {
    if (binder_node) out_attrs->set_ref_binder(ref_id, binder_node->node_id);
  }

  Fun *top = if1->top ? if1->top->fun : nullptr;
  SymIndex sym_idx = top ? build_sym_index(pdb->fa) : SymIndex{};
  for (const auto &[node_id, sym] : node_syms) {
    out_attrs->set(node_id, extract_sym_attr(sym, top, &record_fields, &sym_idx));
  }
  set_int_attrs(pdb->fa, node_syms, call_syms, out_attrs);
  // Step 17: a function's lambda node (a `fn` definition's, whose value no
  // node holds) has its parameter modes too, so a check on the lambda can
  // ask how the function uses its parameters. Its contours are the Funs
  // written at the function's own node (for a named `fn`, its name).
  {
    std::set<const syntax::SyntaxObj *> done;
    for (Fun *g : pdb->fa->funs) {
      if (!g || !g->sym) continue;
      const syntax::SyntaxObj *fn_at = ast_node(g->sym->ast);
      auto lit = fn_lambda_nodes().find(g->sym);
      const syntax::SyntaxObj *lam = lit != fn_lambda_nodes().end() ? lit->second : nullptr;
      if (!fn_at || !lam || !g->ess.n || !done.insert(lam).second) continue;
      const NodeAttr *have = out_attrs->get(lam);
      if (have && !have->param_modes.empty()) continue;
      NodeAttr attr = have ? *have : NodeAttr{};
      attr.fn_name = fun_shown(g, false);
      attr.fn_reached = true;
      attr.fn_id = fun_origin_id(g);
      add_function_param_modes(attr, fn_at);
      out_attrs->set(lam->node_id, std::move(attr));
    }
    // FO-30: a function the workbench cloned per contour (`__c_insert_0`,
    // a syntax copy at the same place) is reached through its copies; the
    // original, left uncalled, is reached too.
    std::set<std::tuple<std::string, int, int>> reached_at;
    for (const syntax::SyntaxObj *lam : done)
      if (lam->line > 0) reached_at.emplace(lam->file ? lam->file : "", lam->line, lam->col);
    for (const auto &[sym, lam] : fn_lambda_nodes()) {
      if (!lam || done.count(lam) || lam->line <= 0) continue;
      if (!reached_at.count({lam->file ? lam->file : "", lam->line, lam->col})) continue;
      const NodeAttr *have = out_attrs->get(lam);
      NodeAttr attr = have ? *have : NodeAttr{};
      attr.fn_reached = true;
      out_attrs->set(lam->node_id, std::move(attr));
    }
  }

  // Step 17 M1: what each record type's fields may hold, by type name.
  {
    auto type_of = [](CreationSet *cs) -> Sym * {
      if (!cs || !cs->sym) return nullptr;
      return (cs->sym->type && cs->sym->type->name) ? cs->sym->type : cs->sym;
    };
    // A closure that captures, by its function: `closure:<function>`.
    auto closure_fun = [](CreationSet *cs) -> Fun * {
      if (!cs || cs->sym != sym_closure || cs->vars.n < 1 || !cs->vars[0] || !cs->vars[0]->out) return nullptr;
      for (CreationSet *f : *cs->vars[0]->out)
        if (f && f->sym && f->sym->fun) return f->sym->fun;
      return nullptr;
    };
    auto closure_name = [](Fun *g) {
      return std::string("closure:") + (g->sym && g->sym->name ? g->sym->name : "?");
    };
    auto value_type_name = [&](CreationSet *cs) -> std::string {
      if (Fun *g = closure_fun(cs)) return closure_name(g);
      Sym *t = type_of(cs);
      return t && t->name ? std::string(t->name) : std::string();
    };
    std::map<std::string, std::vector<std::set<std::string>>> table;
    std::map<std::string, std::vector<std::set<std::string>>> closures;
    std::map<std::string, std::vector<std::string>> names;
    std::map<std::string, Fun *> closure_funs;
    for (CreationSet *cs : pdb->fa->css) {
      if (Fun *g = closure_fun(cs)) {
        std::string name = closure_name(g);
        closure_funs[name] = g;
        auto &row = closures[name];
        if (row.size() + 1 < static_cast<size_t>(cs->vars.n)) row.resize(static_cast<size_t>(cs->vars.n) - 1);
        for (int k = 1; k < cs->vars.n; ++k) {
          AVar *cv = cs->vars[k];
          if (!cv || !cv->out) continue;
          for (int j = 0; j < cv->out->n; ++j) {
            if (!cv->out->v[j]) continue;
            std::string n = value_type_name(cv->out->v[j]);
            if (!n.empty()) row[static_cast<size_t>(k - 1)].insert(n);
          }
        }
        continue;
      }
      // A plain function (one that captures nothing) is, to a field's
      // drop, a closure with no captures (FO-40): its id tells it apart.
      if (cs->sym && cs->sym->fun) {
        std::string name = value_type_name(cs);
        if (!name.empty()) {
          closures[name];
          closure_funs[name] = cs->sym->fun;
        }
        continue;
      }
      Sym *t = type_of(cs);
      if (!t || !t->name || t->type_kind != Type_RECORD) continue;
      std::vector<Sym *> fields;
      for (int k = 0; k < t->has.n; ++k) {
        Sym *f = t->has[k];
        if (f && !(f->name && std::string_view(f->name) == "_tag")) fields.push_back(f);
      }
      auto &row = table[t->name];
      if (row.size() < fields.size()) row.resize(fields.size());
      if (names[t->name].size() < fields.size()) {
        std::vector<std::string> ns;
        for (Sym *f : fields) ns.push_back(f->name ? f->name : "");
        names[t->name] = std::move(ns);
      }
      for (size_t k = 0; k < fields.size(); ++k) {
        AVar *fv = fields[k]->name ? cs->var_map.get(fields[k]->name) : nullptr;
        if (!fv && static_cast<int>(k) < cs->vars.n) fv = cs->vars[static_cast<int>(k)];
        if (!fv || !fv->out) continue;
        for (int j = 0; j < fv->out->n; ++j) {
          if (!fv->out->v[j]) continue;
          std::string n = value_type_name(fv->out->v[j]);
          if (!n.empty()) row[k].insert(n);
          if (g_cs_written_deep.count(fv->out->v[j])) out_attrs->add_record_field_written(t->name, k);
        }
      }
    }
    for (auto &[name, row] : table) {
      std::vector<std::vector<std::string>> out;
      for (auto &set : row) out.emplace_back(set.begin(), set.end());
      out_attrs->set_record_field_types(name, std::move(out));
    }
    for (auto &[name, ns] : names) out_attrs->set_record_field_names(name, std::move(ns));
    // A capture's mode: the closure function's mode for that parameter
    // (captures are its first parameters), joined over its contours.
    for (auto &[name, row] : closures) {
      AnalysisAttrs::ClosureCaptures cc;
      for (auto &set : row) cc.types.emplace_back(set.begin(), set.end());
      cc.modes.assign(row.size(), -1);
      Fun *g = closure_funs[name];
      cc.fn_id = fun_origin_id(g);
      for (auto &[es, pms] : g_param_modes) {
        if (!es || !es->fun || es->fun->sym != g->sym) continue;
        for (size_t k = 0; k < row.size() && k + 1 < pms.size(); ++k)
          cc.modes[k] = std::max(cc.modes[k], pms[k + 1].mode);
      }
      out_attrs->set_closure_captures(name, std::move(cc));
    }
  }

  // Count distinct target functions (by canonical source Sym name, so IFA-cloned
  // copies of the same source lambda count as 1 target) reachable from each call site.
  std::unordered_map<uint64_t, std::set<const void *>> call_targets;
  for (Fun *f : pdb->fa->funs) {
    if (!f) continue;
    const void *target_key =
        (f->sym && f->sym->name) ? static_cast<const void *>(f->sym->name)
                                 : static_cast<const void *>(f);
    for (EntrySet *es : f->ess) {
      if (!es) continue;
      for (AEdge *e : es->edges) {
        if (!e || !e->pnode || e->pnode->lvals.n == 0 || !e->pnode->lvals[0]) continue;
        Sym *res_sym = e->pnode->lvals[0]->sym;
        if (auto cit = call_syms.find(res_sym); cit != call_syms.end()) {
          call_targets[cit->second.call_node_id].insert(target_key);
        }
      }
    }
  }
  for (const auto &[cid, targets] : call_targets) {
    out_attrs->set_call_target_count(cid, static_cast<int>(targets.size()));
  }


  // Capture per-function contours and call-site -> contour edges across ALL
  // IFA-cloned Fun instances sharing this lambda's canonical Sym name (in the
  // exact same `pdb->fa->funs` x `f->ess` order as `extract_sym_attr`).
  auto contours_of = [&](Sym *fn, std::vector<EntrySet *> &out) {
    for (Fun *f : pdb->fa->funs)
      if (f && f->sym && (f->sym == fn || (fn->name && f->sym->name == fn->name)))
        for (EntrySet *es : f->ess) if (es) out.push_back(es);
  };
  // A contour with those of the functions written in it that it makes or calls.
  auto made_by = [&](EntrySet *es, const std::vector<EntrySet *> &nested) {
    std::set<const void *> made{es};
    for (bool more = true; more;) {
      more = false;
      for (EntrySet *n : nested) {
        if (made.count(n)) continue;
        for (AEdge *e : n->edges) {
          if (!e) continue;
          AVar *def = e->closure && e->closure->defs.n == 1 ? e->closure->defs[0] : nullptr;
          const void *by = def && def->contour_is_entry_set ? def->contour : e->from;
          if (!made.count(by)) continue;
          made.insert(n);
          more = true;
          break;
        }
      }
    }
    return made;
  };
  for (const auto &[fn_node_id, fn_rec] : fn_syms) {
    if (!fn_rec.fn_sym) continue;
    FnContourInfo info;
    std::vector<EntrySet *> own, nested;
    contours_of(fn_rec.fn_sym, own);
    if (auto it = fn_lambda_nodes().find(fn_rec.fn_sym); own.size() > 1 && it != fn_lambda_nodes().end()) {
      auto walk = [&](auto &&self, const syntax::SyntaxObj *n) -> void {
        if (!n) return;
        if (n->node_id != fn_node_id)
          if (auto in = fn_syms.find(n->node_id); in != fn_syms.end() && in->second.fn_sym && in->second.fn_sym != fn_rec.fn_sym)
            contours_of(in->second.fn_sym, nested);
        for (const syntax::SyntaxObj *c : n->children) self(self, c);
      };
      walk(walk, it->second);
    }
    info.fn_node_id = fn_node_id;
    info.param_node_ids = fn_rec.param_node_ids;
    std::set<std::pair<uint64_t, int>> seen_calls;
    int contour_idx = 0;
    for (Fun *f : pdb->fa->funs) {
      if (!f || !f->sym) continue;
      bool same_fn = (f->sym == fn_rec.fn_sym) ||
                     (fn_rec.fn_sym->name && f->sym->name == fn_rec.fn_sym->name);
      if (!same_fn) continue;
      for (int ci = 0; ci < f->ess.n; ++ci) {
        EntrySet *es = f->ess[ci];
        if (!es) continue;
        info.made.push_back(made_by(es, nested));
        for (AEdge *e : es->edges) {
          if (!e || !e->pnode || e->pnode->lvals.n == 0 || !e->pnode->lvals[0]) continue;
          Sym *res_sym = e->pnode->lvals[0]->sym;
          auto cit = call_syms.find(res_sym);
          if (cit == call_syms.end()) continue;
          if (seen_calls.insert({cit->second.call_node_id, contour_idx}).second) {
            info.call_sites.push_back(FnContourInfo::CallSite{
                .call_node_id = cit->second.call_node_id,
                .contour_idx = contour_idx,
                .arg_node_ids = cit->second.arg_node_ids,
            });
          }
        }
        ++contour_idx;
      }
    }
    info.contour_count = contour_idx;
    if (info.contour_count > 0) {
      out_attrs->set_fn_info(fn_node_id, std::move(info));
    }
  }

  PrimRegistry::set_active(nullptr);
  end_ifa_run();
  return true;
}

static bool compile_and_jit_impl(const syntax::SyntaxObj *root, int64_t *out_result,
                                 PrimRegistry *prims, CompileInfo *out_info, bool in_process) {
  if (!root || !out_result) return false;
  if (out_info) *out_info = CompileInfo{};

  PrimRegistry local_prims;
  PrimRegistry *reg = prims ? prims : &local_prims;
  ensure_wb_result_registered(reg);

  ResolutionInfo resolved;
  ResolveEnv renv;
  if (!resolve_node(root, renv, reg, resolved)) return false;

  auto *cb = new WbCallbacks();
  ifa_init(cb);
  if1->partial_default = Partial_NEVER;
  init_default_builtin_types();
  (void)wb_list_type_sym();
  new_builtin_global_variable(sym___main__, "__main__");
  reg->install_into_if1();

  Code *code = nullptr;
  Env env;
  LowerCtx lctx{.enclosing_fn = sym___main__, .node_syms = nullptr, .resolved = &resolved};
  init_adt_types(lctx, prims);
  Sym *val = lower_expr(root, &code, env, lctx);
  code = with_nullary_init(code);
  if (!val) {
    PrimRegistry::set_active(nullptr);
    end_ifa_run();
    return false;
  }

  Sym *prim_name = if1_make_symbol(if1, "wb_result");
  Sym *discard = new_Sym();
  if1_send(if1, &code, 3, 1, sym_primitive, prim_name, val, discard);

  Sym *fn = sym___main__;
  fn->cont = new_Sym();
  fn->cont->var = new Var(fn->cont);
  fn->ret = sym_nil;
  if1_send(if1, &code, 4, 0, sym_primitive, sym_reply, fn->cont, fn->ret);
  if1_closure(if1, fn, code, 1, &fn);
  if1->top = fn;

  finalize_types(if1);
  build_type_hierarchy();
  if (std::getenv("LANGWB_DUMP_IF1")) {
    ifa_verbose = 3;
    if1_write(stderr, if1);
  }

  if (run_ifa_analyze("<langwb>") < 0) {
    PrimRegistry::set_active(nullptr);
    end_ifa_run();
    return false;
  }
  note_probe_ranges();
  capture_root_const_info(val, out_info);
  ifa_optimize();

  {
    IrSink ir;
    llvm_codegen_print_ir(ir.get(), pdb->fa, if1->top->fun, "<langwb>");
  }

  char arg0[] = "langwb";
  char *argv[] = {arg0, nullptr};
  int64_t result = 0;
  bool ok = false;

  if (in_process) {
    // Compile the LLJIT module outside setjmp so a compile-time failure longjmp
    // never unwinds across LLJIT's C++ stack frames.
    LLVMJitModule *mod = llvm_jit_compile_persistent();
    bool saved_mode = g_in_process_mode;
    bool saved_has = g_in_process_has_result;
    int64_t saved_res = g_in_process_result;
    g_in_process_mode = true;
    g_in_process_has_result = false;
    g_in_process_result = 0;
    int status = mod ? run_compile_time([&] { return llvm_jit_call_persistent(mod, 1, argv); }) : 1;
    if (mod) llvm_jit_free_persistent(mod);
    ok = (status == 0 && g_in_process_has_result);
    result = g_in_process_result;
    g_in_process_mode = saved_mode;
    g_in_process_has_result = saved_has;
    g_in_process_result = saved_res;
  } else {
    int fds[2];
    if (::pipe(fds) != 0) {
      PrimRegistry::set_active(nullptr);
      end_ifa_run();
      return false;
    }
    g_jit_result_fd = fds[1];
    ProgramMemory memory(PrimRegistry::active());
    int status = llvm_jit_execute(1, argv);
    g_jit_result_fd = -1;
    ::close(fds[1]);
    bool got = read_exact_fd(fds[0], &result, sizeof(result));
    ::close(fds[0]);
    ok = (status == 0 && got);
    report_program_end(status);
  }

  PrimRegistry::set_active(nullptr);
  end_ifa_run();

  if (!ok) return false;
  *out_result = result;
  return true;
}

bool compile_and_jit_i64(const syntax::SyntaxObj *root, int64_t *out_result, PrimRegistry *prims,
                         CompileInfo *out_info) {
  return compile_and_jit_impl(root, out_result, prims, out_info, false);
}

Sym *wb_list_type_sym() {
  if (if1 != g_wb_list_type_if1 || !g_wb_list_type_sym) {
    g_wb_list_type_if1 = if1;
    g_wb_list_type_sym = new_Sym("wb_list");
    g_wb_list_type_sym->num_kind = IF1_NUM_KIND_INT;
    g_wb_list_type_sym->num_index = IF1_INT_TYPE_64;
    g_wb_list_type_sym->type_kind = Type_PRIMITIVE;
    g_wb_list_type_sym->implements.add(sym_object);
    g_wb_list_type_sym->specializes.add(sym_object);
    g_wb_list_type_sym->type = g_wb_list_type_sym;
  }
  return g_wb_list_type_sym;
}

bool compile_and_jit_value(const syntax::SyntaxObj *root, EvalValue *out_value,
                           PrimRegistry *prims, CompileInfo *out_info) {
  if (!root || !out_value) return false;
  if (out_info) *out_info = CompileInfo{};

  PrimRegistry local_prims;
  PrimRegistry *reg = prims ? prims : &local_prims;
  ensure_wb_result_registered(reg);

  ResolutionInfo resolved;
  ResolveEnv renv;
  if (!resolve_node(root, renv, reg, resolved)) return false;

  auto *cb = new WbCallbacks();
  ifa_init(cb);
  if1->partial_default = Partial_NEVER;
  init_default_builtin_types();
  (void)wb_list_type_sym();
  new_builtin_global_variable(sym___main__, "__main__");
  reg->install_into_if1();

  Code *code = nullptr;
  Env env;
  LowerCtx lctx{.enclosing_fn = sym___main__, .node_syms = nullptr, .resolved = &resolved};
  init_adt_types(lctx, prims);
  Sym *val = lower_expr(root, &code, env, lctx);
  code = with_nullary_init(code);
  if (!val) {
    PrimRegistry::set_active(nullptr);
    end_ifa_run();
    return false;
  }

  Sym *emit_val_sym = if1_make_symbol(if1, "wb_emit_val");
  {
    Sym *d = new_Sym();
    if1_send(if1, &code, 3, 1, sym_primitive, emit_val_sym, val, d);
  }

  Sym *fn = sym___main__;
  fn->cont = new_Sym();
  fn->cont->var = new Var(fn->cont);
  fn->ret = sym_nil;
  if1_send(if1, &code, 4, 0, sym_primitive, sym_reply, fn->cont, fn->ret);
  if1_closure(if1, fn, code, 1, &fn);
  if1->top = fn;

  finalize_types(if1);
  build_type_hierarchy();
  if (run_ifa_analyze("<langwb>") < 0) {
    PrimRegistry::set_active(nullptr);
    end_ifa_run();
    return false;
  }
  note_probe_ranges();
  capture_root_const_info(val, out_info);
  ifa_optimize();

  g_wb_root_kind = EvalValue::Kind::Other;
  {
    IrSink ir;
    llvm_codegen_print_ir(ir.get(), pdb->fa, if1->top->fun, "<langwb>");
  }

  EvalValue::Kind root_kind = g_wb_root_kind;

  char arg0[] = "langwb";
  char *argv[] = {arg0, nullptr};
  int out_fd = make_unlinked_temp_fd();
  if (out_fd < 0) {
    PrimRegistry::set_active(nullptr);
    end_ifa_run();
    return false;
  }
  g_jit_result_fd = out_fd;
  _CG_wb_set_emit_sink(jit_emit_sink);
  ProgramMemory memory(PrimRegistry::active());
  int status = llvm_jit_execute(1, argv);
  _CG_wb_set_emit_sink(nullptr);
  g_jit_result_fd = -1;

  std::string out_str;
  if (::lseek(out_fd, 0, SEEK_SET) == 0) {
    char buf[4096];
    for (;;) {
      ssize_t n = ::read(out_fd, buf, sizeof(buf));
      if (n < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (n == 0) break;
      out_str.append(buf, static_cast<size_t>(n));
    }
  }
  ::close(out_fd);

  PrimRegistry::set_active(nullptr);
  end_ifa_run();

  out_value->exit_status = status;
  report_program_end(status);
  if (status != 0 || out_str.empty()) return false;
  out_value->stdout_dirty = false;
  if (out_str.front() == '\x01') {
    out_value->stdout_dirty = true;
    out_str.erase(out_str.begin());
  }
  if (out_str.empty()) return false;
  out_value->str = out_str;
  out_value->kind = root_kind;
  if (root_kind == EvalValue::Kind::Bool) {
    out_value->b = (out_str == "true");
  } else if (root_kind == EvalValue::Kind::Int64) {
    char *endp = nullptr;
    long long parsed = std::strtoll(out_str.c_str(), &endp, 10);
    if (endp && *endp == '\0') {
      out_value->i64 = static_cast<int64_t>(parsed);
    } else {
      out_value->kind = EvalValue::Kind::Other;
    }
  } else if (root_kind == EvalValue::Kind::Float64) {
    out_value->f64 = std::strtod(out_str.c_str(), nullptr);
  }
  return true;
}

bool compile_to_llvm_ir(const syntax::SyntaxObj *root, const std::string &out_ll_path,
                        PrimRegistry *prims) {
  if (!root || out_ll_path.empty()) return false;

  PrimRegistry local_prims;
  PrimRegistry *reg = prims ? prims : &local_prims;
  ensure_wb_result_registered(reg);

  ResolutionInfo resolved;
  ResolveEnv renv;
  if (!resolve_node(root, renv, reg, resolved)) return false;

  auto *cb = new WbCallbacks();
  ifa_init(cb);
  if1->partial_default = Partial_NEVER;
  init_default_builtin_types();
  (void)wb_list_type_sym();
  new_builtin_global_variable(sym___main__, "__main__");
  reg->install_into_if1();

  Code *code = nullptr;
  Env env;
  LowerCtx lctx{.enclosing_fn = sym___main__, .node_syms = nullptr, .resolved = &resolved};
  init_adt_types(lctx, prims);
  Sym *val = lower_expr(root, &code, env, lctx);
  code = with_nullary_init(code);
  if (!val) {
    PrimRegistry::set_active(nullptr);
    end_ifa_run();
    return false;
  }

  Sym *emit_val_sym = if1_make_symbol(if1, "wb_emit_val");
  Sym *emit_raw_sym = if1_make_symbol(if1, "wb_emit_raw");
  auto emit_raw = [&](const std::string &s) {
    Sym *sconst = if1_const(if1, sym_string, s.c_str(), nullptr, nullptr,
                            static_cast<int>(s.size()));
    Sym *d = new_Sym();
    if1_send(if1, &code, 3, 1, sym_primitive, emit_raw_sym, sconst, d);
  };

  {
    Sym *d = new_Sym();
    if1_send(if1, &code, 3, 1, sym_primitive, emit_val_sym, val, d);
    emit_raw("\n");
  }

  Sym *fn = sym___main__;
  fn->cont = new_Sym();
  fn->cont->var = new Var(fn->cont);
  fn->ret = sym_nil;
  if1_send(if1, &code, 4, 0, sym_primitive, sym_reply, fn->cont, fn->ret);
  if1_closure(if1, fn, code, 1, &fn);
  if1->top = fn;

  finalize_types(if1);
  build_type_hierarchy();
  if (run_ifa_analyze("<langwb-aot>") < 0) {
    PrimRegistry::set_active(nullptr);
    end_ifa_run();
    return false;
  }
  note_probe_ranges();
  ifa_optimize();

  FILE *ll_fp = std::fopen(out_ll_path.c_str(), "w");
  if (!ll_fp) {
    diag::emitf(diag::Severity::Error, "lower", diag::SourceRange{}, "cannot open '%s' for writing\n", out_ll_path.c_str());
    PrimRegistry::set_active(nullptr);
    end_ifa_run();
    return false;
  }
  g_last_no_collector = prims && prims->no_collector();
  llvm_codegen_print_ir(ll_fp, pdb->fa, if1->top->fun, "<langwb-aot>");
  std::fclose(ll_fp);
  if (g_pending.active && g_run_capture) {
    std::ifstream ll_in(out_ll_path);
    std::string line;
    while (std::getline(ll_in, line)) g_pending.run.codegen_lines.push_back(line);
  }

  PrimRegistry::set_active(nullptr);
  end_ifa_run();
  return true;
}

bool compile_and_run_in_process_i64(const syntax::SyntaxObj *root, int64_t *out_result,
                                    PrimRegistry *prims, CompileInfo *out_info) {
  return compile_and_jit_impl(root, out_result, prims, out_info, true);
}

// A compiled meta module (a macro, check or hook body with its helpers) is
// the same machine code whenever its expanded syntax, the primitives it can
// name, the lowering phase and langwb itself are: it is cached on disk, as
// an object file named by a hash of all but langwb (a rebuild overwrites
// its entries; the file's header has the full key, checked on loading;
// entries unused for a month are pruned, src/parse/disk_cache.h), beside
// the grammar cache
// (LANGWB_META_CACHE names the directory, `off` disables it; the default is
// $XDG_CACHE_HOME/langwb/meta or ~/.cache/langwb/meta). Loading a language like Own compiles a few large modules
// on every run, about 60% of an empty program's time. The code embeds no
// address of the process that compiled it: primitives are linked by name,
// and what they read (the environment, the compile-time store, the
// analysis) they read when they run.
namespace {
struct KeyHash {
  uint64_t a = 1469598103934665603ull, b = 0x9e3779b97f4a7c15ull;
  void add(std::string_view s) {
    for (unsigned char c : s) {
      a = (a ^ c) * 1099511628211ull;
      b = (b ^ c) * 0x100000001b3ull + 0x632be59bd9b4e019ull;
      b ^= b >> 29;
    }
    a = (a ^ 0xff) * 1099511628211ull;  // a separator, so "ab","c" != "a","bc"
    b = (b ^ 0xff) * 0x100000001b3ull;
  }
  // A word at a time: a syntax node has some twenty.
  void add(int64_t v) {
    const uint64_t w = static_cast<uint64_t>(v);
    a = (a ^ w) * 0x9fb21c651e98df25ull;
    a ^= a >> 32;
    b = (b ^ (w + 0x632be59bd9b4e019ull)) * 0xd6e8feb86659fd93ull;
    b ^= b >> 29;
  }
  std::string hex() const {
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx", (unsigned long long)a, (unsigned long long)b);
    return buf;
  }
};

// The tree as lowering sees it. Scope ids are numbered by first appearance:
// they are allocated in run order (what the program expanded first), and
// only which scopes are shared decides a binding.
void hash_syntax(const syntax::SyntaxObj *n, KeyHash &h, std::unordered_map<uint32_t, int64_t> &scope_ids,
                 std::set<std::string> &idents) {
  if (!n) {
    h.add("~");
    return;
  }
  h.add(n->is_terminal ? "T" : "N");
  h.add(std::string_view(n->symbol));
  h.add(std::string_view(n->text));
  if (n->is_terminal) idents.insert(std::string(n->text));
  h.add(n->rule_index);
  const auto &c = n->core;
  h.add(static_cast<int64_t>(c.kind));
  for (int8_t slot : {c.bind, c.rhs, c.body, c.test, c.then_b, c.else_b, c.fn, c.args, c.lhs, c.op, c.inner,
                      c.fields, c.obj, c.field})
    h.add(slot);
  h.add(c.is_const ? 1 : 0);
  h.add(c.exclusive ? 1 : 0);
  h.add(n->file ? n->file : "");
  h.add(n->line);
  h.add(n->col);
  h.add(std::string_view(n->description));
  std::string sc;
  for (uint32_t s : n->scopes.raw()) {
    auto it = scope_ids.emplace(s, static_cast<int64_t>(scope_ids.size())).first;
    sc += std::to_string(it->second) + ",";
  }
  h.add(sc);
  for (const auto &[k, v] : n->props) {
    h.add(std::string_view(k));
    h.add(v);
  }
  h.add(static_cast<int64_t>(n->children.size()));
  for (const syntax::SyntaxObj *ch : n->children) hash_syntax(ch, h, scope_ids, idents);
}

// A module view: what a module's code may name (resolution reads it).
void hash_view(const ModuleView *v, KeyHash &h) {
  if (!v) {
    h.add("noview");
    return;
  }
  h.add(v->language);
  h.add((v->restrict ? 1 : 0) | (v->allows_grammar ? 2 : 0));
  std::vector<std::string> items;
  for (const auto &[k, t] : v->provided) items.push_back("p" + k + "=" + t);
  for (const std::string &n : v->language_names) items.push_back("l" + n);
  for (const std::string &n : v->withheld) items.push_back("w" + n);
  std::sort(items.begin(), items.end());
  for (const std::string &i : items) h.add(i);
}

// langwb itself: its executable's size, modification time, and inode.
const std::string &build_identity() { return disk_cache::binary_identity(); }

const std::string &meta_cache_dir() {
  static const std::string dir = [] {
    std::string d;
    if (const char *e = std::getenv("LANGWB_META_CACHE")) {
      if (!*e || std::strcmp(e, "off") == 0) return std::string();
      d = e;
    } else if (const char *x = std::getenv("XDG_CACHE_HOME"); x && *x) {
      d = std::string(x) + "/langwb/meta";
    } else if (const char *home = std::getenv("HOME"); home && *home) {
      d = std::string(home) + "/.cache/langwb/meta";
    } else {
      return std::string();
    }
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    return ec ? std::string() : d;
  }();
  return dir;
}

// The cache file for `root` compiled with `reg` now (path "" for no cache),
// and the header that says which build wrote it.
struct MetaCacheEntry {
  std::string path, header;
};
MetaCacheEntry meta_cache_entry(const syntax::SyntaxObj *root, const PrimRegistry *reg) {
  // A recorded run (`--record`) records every analysis, the meta modules'
  // too: none is skipped.
  if (g_run_observer && g_run_capture) return {};
  const std::string &dir = meta_cache_dir();
  if (dir.empty()) return {};
  const std::string &id = build_identity();
  if (id.empty()) return {};
  KeyHash h;
  h.add("langwb-meta-v4");
  h.add(static_cast<int64_t>(g_lower_phase));
  h.add(g_for_syntax_depth);
  h.add(g_helper_api);
  if (auto mod = current_defining_module()) h.add(*mod);
  else h.add("~nomod");
  h.add((reg->assume_loops_terminate() ? 1 : 0) | (reg->no_collector() ? 2 : 0) |
        (g_range_probes ? 4 : 0));
  std::unordered_map<uint32_t, int64_t> scope_ids;
  std::set<std::string> idents;
  hash_syntax(root, h, scope_ids, idents);
  // Which of its scopes are a language's code, or a module's (with what
  // that module may name), by their canonical numbers.
  std::vector<std::pair<int64_t, uint32_t>> scopes;
  for (const auto &[s, idx] : scope_ids) scopes.emplace_back(idx, s);
  std::sort(scopes.begin(), scopes.end());
  const auto &lang_scopes = reg->language_scopes();
  for (const auto &[idx, s] : scopes) {
    if (std::find(lang_scopes.begin(), lang_scopes.end(), s) != lang_scopes.end()) h.add("L" + std::to_string(idx));
    if (auto it = reg->module_views().find(s); it != reg->module_views().end()) {
      h.add("V" + std::to_string(idx));
      hash_view(it->second.get(), h);
    }
  }
  h.add("default-view");
  hash_view(reg->default_view(), h);
  // The primitives it can name, and how (sorted: the registry is a hash map).
  std::vector<std::string> names = reg->names();
  std::sort(names.begin(), names.end());
  for (const std::string &name : names) {
    h.add(name);
    h.add(reg->canonical(name));
    if (const PrimitiveHandler *p = reg->find(name)) {
      h.add(p->arity);
      h.add(static_cast<int64_t>(p->phase));
      h.add((p->is_functional ? 1 : 0) | (p->is_visible ? 2 : 0) | (p->reads_fields ? 4 : 0) |
            (p->may_have_effects ? 8 : 0) | (p->transfer ? 16 : 0) | (p->check ? 32 : 0) |
            (p->emit_llvm ? 64 : 0));
    }
  }
  std::vector<std::pair<std::string, std::string>> aliases(reg->language_aliases().begin(),
                                                           reg->language_aliases().end());
  std::sort(aliases.begin(), aliases.end());
  for (const auto &[al, t] : aliases) {
    h.add(al);
    h.add(t);
  }
  for (const std::string &pf : reg->language_prefixes()) h.add(pf);
  // The types it names (another program's types don't change its code).
  for (const AdtDef &adt : reg->adts()) {
    bool named = idents.count(adt.name) || idents.count(adt.unqualified_name());
    for (const AdtVariant &v : adt.variants) named = named || idents.count(v.name) || idents.count(v.qualified_name());
    if (!named) continue;
    h.add(adt.name);
    h.add(adt.origin_module);
    h.add(adt.declared_name);
    for (const AdtVariant &v : adt.variants) {
      h.add(v.name);
      h.add(v.export_name);
      for (const std::string &f : v.fields) h.add(f);
    }
  }
  KeyHash full = h;
  full.add(id);
  return {dir + "/" + h.hex() + ".o", "langwb-meta 2 " + full.hex() + "\n"};
}
}  // namespace

std::shared_ptr<LLVMJitModule> compile_persistent_i64(const syntax::SyntaxObj *root,
                                                      PrimRegistry *prims) {
  if (!root) return nullptr;

  PrimRegistry local_prims;
  PrimRegistry *reg = prims ? prims : &local_prims;
  ensure_wb_result_registered(reg);

  const MetaCacheEntry cache = meta_cache_entry(root, reg);
  if (!cache.path.empty()) {
    if (LLVMJitModule *hit = llvm_jit_load_persistent_object(cache.path.c_str(), cache.header.c_str())) {
      disk_cache::touch(cache.path);
      return std::shared_ptr<LLVMJitModule>(hit, &llvm_jit_free_persistent);
    }
  }
  const size_t errors_before = diag::error_count();

  ResolutionInfo resolved;
  ResolveEnv renv;
  if (!resolve_node(root, renv, reg, resolved)) return nullptr;

  auto *cb = new WbCallbacks();
  ifa_init(cb);
  if1->partial_default = Partial_NEVER;
  init_default_builtin_types();
  (void)wb_list_type_sym();
  new_builtin_global_variable(sym___main__, "__main__");
  reg->install_into_if1();

  Code *code = nullptr;
  Env env;
  LowerCtx lctx{.enclosing_fn = sym___main__, .node_syms = nullptr, .resolved = &resolved};
  init_adt_types(lctx, prims);
  Sym *val = lower_expr(root, &code, env, lctx);
  code = with_nullary_init(code);
  if (!val) {
    PrimRegistry::set_active(nullptr);
    end_ifa_run();
    return nullptr;
  }

  Sym *prim_name = if1_make_symbol(if1, "wb_result");
  Sym *discard = new_Sym();
  if1_send(if1, &code, 3, 1, sym_primitive, prim_name, val, discard);

  Sym *fn = sym___main__;
  fn->cont = new_Sym();
  fn->cont->var = new Var(fn->cont);
  fn->ret = sym_nil;
  if1_send(if1, &code, 4, 0, sym_primitive, sym_reply, fn->cont, fn->ret);
  if1_closure(if1, fn, code, 1, &fn);
  if1->top = fn;

  finalize_types(if1);
  build_type_hierarchy();

  if (run_ifa_analyze("<langwb-persistent>") < 0) {
    PrimRegistry::set_active(nullptr);
    end_ifa_run();
    return nullptr;
  }
  ifa_optimize();

  {
    IrSink ir;
    llvm_codegen_print_ir(ir.get(), pdb->fa, if1->top->fun, "<langwb-persistent>");
  }

  // Cache only a clean compile: a hit reports nothing.
  const bool write = !cache.path.empty() && diag::error_count() == errors_before;
  if (write) llvm_jit_set_persistent_object_out(cache.path.c_str(), cache.header.c_str());
  LLVMJitModule *raw = llvm_jit_compile_persistent();
  PrimRegistry::set_active(nullptr);
  end_ifa_run();
  if (write) disk_cache::prune_once(meta_cache_dir());

  return std::shared_ptr<LLVMJitModule>(raw, &llvm_jit_free_persistent);
}

bool run_persistent_i64(const std::shared_ptr<LLVMJitModule> &mod, int64_t *out_result) {
  if (!mod) return false;
  char arg0[] = "langwb";
  char *argv[] = {arg0, nullptr};
  bool saved_mode = g_in_process_mode;
  bool saved_has = g_in_process_has_result;
  int64_t saved_res = g_in_process_result;
  g_in_process_mode = true;
  g_in_process_has_result = false;
  g_in_process_result = 0;
  int status = run_compile_time([&] { return llvm_jit_call_persistent(mod.get(), 1, argv); });
  bool ok = (status == 0 && g_in_process_has_result);
  int64_t res = g_in_process_result;
  g_in_process_mode = saved_mode;
  g_in_process_has_result = saved_has;
  g_in_process_result = saved_res;
  if (ok && out_result) *out_result = res;
  return ok;
}

bool compile_and_jit_i64(const parse::CstNode *root, int64_t *out_result, PrimRegistry *prims,
                         CompileInfo *out_info) {
  return compile_and_jit_i64(syntax::SyntaxObj::from_cst(root), out_result, prims, out_info);
}

bool compile_staged_i64(syntax::SyntaxObj *root, const parse::DynamicGrammar &gram,
                        syntax::ScopeAllocator &scopes, const macro::MacroExpander &syntax_macros,
                        const macro::MacroExpander &analysis_macros, PrimRegistry *prims,
                        int64_t *out_result, CompileInfo *out_info) {
  if (!root || !out_result) return false;

  // The syntax stage: syntax-only hygienic macro expansion.
  syntax::SyntaxObj *stx0 = syntax_macros.expand(root, gram, scopes);
  if (!stx0) return false;

  // Analysis pass: run IFA on syntax-stage output and snapshot attributes before ifa_reset().
  AnalysisAttrs attrs;
  if (!analyze_syntax(stx0, prims, &attrs)) return false;

  // The analysis stage: attribute-driven macro expansion using IFA's AnalysisAttrs.
  syntax::SyntaxObj *stx1 = analysis_macros.expand(stx0, gram, scopes, &attrs);
  if (!stx1) return false;

  // Final pass: re-analyze, optimize, emit LLVM IR, and execute via LLJIT.
  return compile_and_jit_i64(stx1, out_result, prims, out_info);
}

}  // namespace langwb::ifa_bridge

namespace langwb::ifa_bridge {
bool last_program_no_collector() { return g_last_no_collector; }
}  // namespace langwb::ifa_bridge
