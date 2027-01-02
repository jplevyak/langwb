#include "workbench/workbench.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "ifa_bridge/meta_abi.h"
#include "llvm_internal.h"
#include "codegen_common.h"

// Runtime helpers (_CG_wb_pow_i64, _CG_wb_nil/cons/head/tail/is_nil/list_len,
// _CG_wb_emit_*, _CG_wb_match_fail) are provided by src/runtime/langwb_rt.c.

extern const char *const prim_names[];  // IFA's primitives (ifa/if1/prim_data.h)

namespace langwb {

namespace {

std::string_view trim_ws(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return sv;
}

bool match_keyword(std::string_view sv, std::string_view kw) {
  if (!sv.starts_with(kw)) return false;
  if (sv.size() == kw.size()) return true;
  unsigned char next = static_cast<unsigned char>(sv[kw.size()]);
  return std::isspace(next);
}

// Finds the next `;` outside of string literals and nested parens/braces.
size_t find_decl_terminator(std::string_view sv) {
  bool in_str = false;
  int depth = 0;
  for (size_t i = 0; i < sv.size(); ++i) {
    char c = sv[i];
    if (in_str) {
      if (c == '\\' && i + 1 < sv.size()) {
        ++i;
      } else if (c == '"') {
        in_str = false;
      }
      continue;
    }
    if (c == '"') {
      in_str = true;
    } else if (c == '(' || c == '{') {
      ++depth;
    } else if (c == ')' || c == '}') {
      if (depth > 0) --depth;
    } else if (c == ';' && depth == 0) {
      return i;
    }
  }
  return std::string_view::npos;
}

bool parse_quoted_string(std::string_view &sv, std::string &out) {
  sv = trim_ws(sv);
  if (sv.empty() || sv.front() != '"') return false;
  sv.remove_prefix(1);
  out.clear();
  while (!sv.empty()) {
    char c = sv.front();
    sv.remove_prefix(1);
    if (c == '\\' && !sv.empty()) {
      char next = sv.front();
      sv.remove_prefix(1);
      out.push_back(next);
    } else if (c == '"') {
      return true;
    } else {
      out.push_back(c);
    }
  }
  return false;
}

bool parse_ident(std::string_view &sv, std::string &out) {
  sv = trim_ws(sv);
  if (sv.empty() || !(std::isalpha(static_cast<unsigned char>(sv[0])) || sv[0] == '_')) {
    return false;
  }
  size_t i = 1;
  while (i < sv.size() && (std::isalnum(static_cast<unsigned char>(sv[i])) || sv[i] == '_')) {
    ++i;
  }
  out.assign(sv.substr(0, i));
  sv.remove_prefix(i);
  return true;
}

// Directory of the running `langwb` executable (empty if unknown).
std::filesystem::path executable_dir() {
  std::filesystem::path exe_dir;
#ifdef __APPLE__
  char exe_buf[4096];
  uint32_t exe_sz = sizeof(exe_buf);
  if (_NSGetExecutablePath(exe_buf, &exe_sz) == 0) {
    exe_dir = std::filesystem::weakly_canonical(exe_buf).parent_path();
  }
#elif defined(__linux__)
  std::error_code ec;
  auto exe_p = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (!ec) exe_dir = exe_p.parent_path();
#endif
  return exe_dir;
}

// `#lang` / import search path: the working directory (and its `langs/`,
// `examples/langs/`), then each `LANGWB_LANG_PATH` entry (`:`-separated), then
// `langs/` and `examples/langs/` next to the executable, so a program run
// from any directory finds the languages that ship with `langwb`. Evaluations
// with a source file prepend that file's directory (`with_source_dir`).
std::vector<std::string> default_lang_search_paths() {
  std::vector<std::string> paths{".", "langs", "examples/langs"};
  if (const char *env = std::getenv("LANGWB_LANG_PATH")) {
    std::string_view rest(env);
    while (!rest.empty()) {
      size_t colon = rest.find(':');
      std::string_view entry = rest.substr(0, colon);
      if (!entry.empty()) paths.emplace_back(entry);
      if (colon == std::string_view::npos) break;
      rest.remove_prefix(colon + 1);
    }
  }
  std::filesystem::path exe_dir = executable_dir();
  if (!exe_dir.empty()) {
    paths.push_back((exe_dir / "langs").string());
    paths.push_back((exe_dir / "examples" / "langs").string());
  }
  return paths;
}

// `paths` with `dir` and `dir/langs` first (no duplicates of those two).
std::vector<std::string> with_source_dir(const std::vector<std::string> &paths,
                                         const std::string &dir) {
  if (dir.empty()) return paths;
  std::vector<std::string> out{dir, (std::filesystem::path(dir) / "langs").string()};
  for (const auto &p : paths) {
    if (p != out[0] && p != out[1]) out.push_back(p);
  }
  return out;
}

}  // namespace

namespace {
void advance_line_col(std::string_view chunk, int &line, int &col);
void offset_syntax_loc(syntax::SyntaxObj *node, int line_delta, int first_line_col_delta);
void set_missing_file(syntax::SyntaxObj *node, const char *file);
std::string grammar_annotations_to_dparser(std::string_view rhs);
std::vector<parse::ParseChoice> choices_at(std::optional<parse::ScopedParseChoices> &collected,
                                           int form_line, int form_col);
std::string_view skip_ws_tracking(std::string_view sv, int &line, int &col);
// FO-12: in a `grammar` declaration that doesn't parse, an empty
// alternative (`( a | )`, `| ;`): moves `line`/`col` from the
// declaration's start to it.
bool empty_grammar_alternative(std::string_view decl, int &line, int &col) {
  if (decl.substr(0, 7) != "grammar") return false;
  int l = line, c = col;
  char quote = 0;
  int bar_line = 0, bar_col = 0;
  bool after_bar = false;
  for (size_t i = 0; i < decl.size(); ++i) {
    char ch = decl[i];
    if (quote) {
      if (ch == '\\' && i + 1 < decl.size()) {
        ++i;
        ++c;
      } else if (ch == quote) {
        quote = 0;
      }
    } else if (ch == '\'' || ch == '"') {
      quote = ch;
      after_bar = false;
    } else if (ch == '|') {
      if (after_bar) break;
      after_bar = true;
      bar_line = l;
      bar_col = c;
    } else if (after_bar && (ch == ')' || ch == ';' || ch == '}')) {
      line = bar_line;
      col = bar_col;
      return true;
    } else if (!std::isspace(static_cast<unsigned char>(ch))) {
      after_bar = false;
      if (ch == '(') {
        // `( |`: an empty first alternative.
        size_t j = i + 1;
        while (j < decl.size() && std::isspace(static_cast<unsigned char>(decl[j]))) ++j;
        if (j < decl.size() && decl[j] == '|') {
          line = l;
          col = c + static_cast<int>(j - i);
          return true;
        }
      }
    }
    if (ch == '\n') {
      ++l;
      c = 0;
    } else {
      ++c;
    }
  }
  return false;
}
std::string display_module_path(const std::string &path);
}  // namespace

// A heap this size up front spares the collections a growing heap runs
// through: loading a language like Own (its macros compiled, its grammar
// built) collected often at 128 MB; 256 MB took tree.own from 1.83s to
// 1.51s for ~110 MB more resident.
void reserve_evaluation_heap() {
  parse::watch_heap();
  if (std::getenv("GC_INITIAL_HEAP_SIZE")) return;
  constexpr std::size_t kInitialHeap = std::size_t{256} << 20;
  const std::size_t heap = GC_get_heap_size();
  if (heap < kInitialHeap) GC_expand_hp(kInitialHeap - heap);
}

namespace {

// A pattern of minilang's `match`, taken apart (Step 23): the tests a value
// must pass, in order, and the names it gives to parts. Both are
// template text over the matched value, `__m__`; a test is only evaluated when those
// before it hold, so it may take apart what they found.
struct MatchPattern {
  struct Test {
    std::string text;
    syntax::SyntaxObj *at;  // where to report it; null for the whole match
  };
  std::vector<Test> tests;
  std::vector<std::pair<syntax::SyntaxObj *, std::string>> binds;

  static bool is_ctor(const std::string &t) { return !t.empty() && t[0] >= 'A' && t[0] <= 'Z'; }
  static bool is_bool(const std::string &t) { return t == "true" || t == "false"; }
  static bool is_number(const std::string &t) {
    return !t.empty() && ((t[0] >= '0' && t[0] <= '9') || t[0] == '-');
  }
  static bool fail(const syntax::SyntaxObj *at, const std::string &msg) {
    diag::emitf(diag::Severity::Error, "macro", syntax::range_of(at), "%s\n", msg.c_str());
    return false;
  }
  // The nodes of `symbol` under `n`, not those inside one.
  static std::vector<syntax::SyntaxObj *> parts(syntax::SyntaxObj *n, const char *symbol) {
    std::vector<syntax::SyntaxObj *> out;
    std::function<void(syntax::SyntaxObj *)> go = [&](syntax::SyntaxObj *c) {
      if (!c) return;
      if (c->symbol == symbol) {
        out.push_back(c);
        return;
      }
      for (syntax::SyntaxObj *k : c->children) go(k);
    };
    go(n);
    return out;
  }
  // The pattern as written, for a message about its number of fields.
  static std::string shown(const syntax::SyntaxObj *n) {
    if (n->is_terminal) return n->text == "," ? ", " : n->text == ":" ? ": " : n->text == "|" ? " | " : n->text;
    std::string s;
    for (const syntax::SyntaxObj *c : n->children) s += shown(c);
    return s;
  }
  static std::string quoted(const std::string &s) {
    std::string q = "\"";
    for (char c : s) {
      if (c == '"' || c == '\\') q += '\\';
      q += c;
    }
    return q + "\"";
  }

  bool name(syntax::SyntaxObj *id, std::string path) {
    if (id->text == "_") return true;
    for (const auto &b : binds) {
      if (b.first->text == id->text) return fail(id, "'" + id->text + "' is named twice in one pattern");
    }
    binds.emplace_back(id, std::move(path));
    return true;
  }

  // `path`: the value `pat` is matched against.
  bool walk(syntax::SyntaxObj *pat, const std::string &path) {
    const auto &kids = pat->children;
    if (kids.empty()) return fail(pat, "this pattern can't be matched");
    syntax::SyntaxObj *first = kids[0];
    const std::string &tok = first->text;
    const bool nested = path != "__m__";
    if (kids.size() == 1) {
      if (tok[0] == '"') {
        tests.push_back({path + " == " + tok, nested ? first : nullptr});
      } else if (is_number(tok)) {
        if (tok.find_first_of(".eE") != std::string::npos)
          return fail(first, "a float can't be a pattern: name the value, and compare it in the arm");
        std::string n = tok[0] == '-' ? "(0 - " + tok.substr(1) + ")" : tok;
        tests.push_back({path + " == " + n, nested ? first : nullptr});
      } else if (is_bool(tok)) {
        tests.push_back({path + " == " + tok, nested ? first : nullptr});
      } else if (is_ctor(tok)) {
        tests.push_back({"__wb_is_variant(" + path + ", \"" + tok + "\", 0)", first});
      } else {
        return name(first, path);
      }
      return true;
    }
    if (tok == "[") return walk_list(pat, path);
    if (tok == "{") {
      for (syntax::SyntaxObj *f : parts(kids[1], "pat_field")) {
        std::string field = path + "." + f->children[0]->text;
        auto sub = parts(f, "match_pat");
        if (sub.empty()) {
          const std::string &n = f->children[0]->text;
          if (is_bool(n) || is_ctor(n)) return fail(f->children[0], "'" + n + "' can't name a part: write '" + n + ": name'");
          if (!name(f->children[0], field)) return false;
        } else if (!walk(sub[0], field)) {
          return false;
        }
      }
      return true;
    }
    // `C(p, …)` or `C()`
    if (!is_ctor(tok)) return fail(first, "'" + tok + "' is no constructor");
    auto sub = kids.size() == 4 ? parts(kids[2], "match_pat") : std::vector<syntax::SyntaxObj *>{};
    std::string test = "__wb_is_variant(" + path + ", \"" + tok + "\", " + std::to_string(sub.size());
    if (!sub.empty()) test += ", " + quoted(shown(pat));
    tests.push_back({test + ")", first});
    for (size_t k = 0; k < sub.size(); ++k) {
      if (!walk(sub[k], "__wb_variant_field(" + path + ", \"" + tok + "\", " + std::to_string(k) + ")")) return false;
    }
    return true;
  }

  // `[]`, `[p, q]`, `[p, q | rest]`. A list's elements carry their type at run
  // time, so an element is tested for its type first, and one of another type
  // doesn't match.
  bool walk_list(syntax::SyntaxObj *pat, std::string path) {
    const auto &kids = pat->children;
    const bool open = kids.size() == 5;
    auto elems = kids.size() > 2 ? parts(kids[1], "match_pat") : std::vector<syntax::SyntaxObj *>{};
    for (syntax::SyntaxObj *e : elems) {
      tests.push_back({"is_nil(" + path + ") == 0", nullptr});
      const std::string &t = e->children[0]->text;
      const bool one = e->children.size() == 1;
      const char *read = "head";
      int tag = -1;
      if (t == "[") {
        read = "head_list";
        tag = 3;
      } else if (one && t[0] == '"') {
        read = "head_str";
        tag = 2;
      } else if (one && is_bool(t)) {
        read = "head_bool";
        tag = 1;
      } else if (one && is_number(t)) {
        tag = 0;
      } else if (!one || is_ctor(t)) {
        return fail(e->children[0], "a list's element can't be taken apart by '" + shown(e) + "': only numbers, strings, "
                                    "booleans and lists can be told apart in a list");
      }
      if (tag >= 0) tests.push_back({"head_tag(" + path + ") == " + std::to_string(tag), nullptr});
      if (!walk(e, std::string(read) + "(" + path + ")")) return false;
      path = "tail(" + path + ")";
    }
    if (open) return walk(parts(kids[3], "match_pat")[0], path);
    tests.push_back({"is_nil(" + path + ") != 0", nullptr});
    return true;
  }
};

// Minilang's library (Step 15 §6): its demo primitives, `c_call`, and its
// C++ call macros. Every workbench registers the primitives; only minilang
// (the default workbench) shows them to its programs.
constexpr const char *kMinilangNames[] = {
    "clamp",  "runtime_val", "cons",     "nil",     "head",       "head_str", "head_bool",
    "head_tag", "head_list", "tail",     "is_nil",  "list_len",   "pow_opt",  "if_const",
    "sum_fields", "c_call",  "with_tmp", "comptime", "is_empty",
};
}  // namespace

Workbench::Workbench()
    : cache_(std::make_shared<parse::GrammarCache>()),
      stats_(std::make_shared<EvalStats>()),
      lang_search_paths_(default_lang_search_paths()) {
  analysis_stage_.set_phase(1);
  syntax_stage_.set_program_prims(&prims_);
  analysis_stage_.set_program_prims(&prims_);
  init_decl_grammar();
  init_builtin_prims();
  init_default_minilang();
  init_using_syntax_hook();
  snapshot_builtin_macros();
}

void Workbench::snapshot_builtin_macros() {
  for (const macro::MacroExpander *e : {&syntax_stage_, &analysis_stage_}) {
    for (const auto &[k, v] : e->call_macros()) builtin_macro_names_.insert(k);
    for (const auto &[k, v] : e->form_macros()) builtin_macro_names_.insert(k);
  }
}

Workbench::Workbench(BareTag)
    : cache_(std::make_shared<parse::GrammarCache>()),
      stats_(std::make_shared<EvalStats>()),
      lang_search_paths_(default_lang_search_paths()) {
  analysis_stage_.set_phase(1);
  syntax_stage_.set_program_prims(&prims_);
  analysis_stage_.set_program_prims(&prims_);
  init_decl_grammar();
  init_builtin_prims();
  init_using_syntax_hook();
  snapshot_builtin_macros();
  // The base below minilang (§6): its programs see the workbench's own
  // primitives, not minilang's library, which init_builtin_prims registers
  // in every workbench for now.
  for (const char *n : kMinilangNames) {
    if (prims_.has(n) || syntax_stage_.call_macros().count(n)) iface_.withheld.insert(n);
  }
}

Workbench Workbench::create_bare() { return Workbench(BareTag{}); }

Workbench::Workbench(const Workbench &parent, bool /*share_cache*/)
    : grammar_def_(parent.grammar_def_),
      decl_grammar_(parent.decl_grammar_),
      cache_(parent.cache_),
      prims_(parent.prims_),
      syntax_stage_(parent.syntax_stage_),
      analysis_stage_(parent.analysis_stage_),
      stats_(parent.stats_),
      lang_search_paths_(parent.lang_search_paths_),
      for_syntax_defs_(parent.for_syntax_defs_),
      syntax_exts_(parent.syntax_exts_),
      static_checks_(parent.static_checks_),
      lang_macro_names_(parent.lang_macro_names_),
      builtin_macro_names_(parent.builtin_macro_names_),
      lang_prim_names_(parent.lang_prim_names_),
      decl_scope_(parent.decl_scope_),
      lang_scope_(parent.lang_scope_),
      cur_file_(parent.cur_file_),
      lang_base_(parent.lang_base_ ? parent.lang_base_ : &parent),
      own_lang_base_(parent.own_lang_base_),
      lang_macro_regs_(parent.lang_macro_regs_),
      lang_hook_regs_(parent.lang_hook_regs_),
      iface_(parent.iface_),
      program_decl_grammar_(parent.program_decl_grammar_),
      restrict_program_decls_(parent.restrict_program_decls_),
      language_syntax_exts_(parent.language_syntax_exts_),
      loaded_langs_(parent.loaded_langs_),
      imported_syntax_files_(parent.imported_syntax_files_),
      loaded_lang_order_(parent.loaded_lang_order_),
      program_names_(parent.program_names_),
      name_origin_(parent.name_origin_),
      module_view_(parent.module_view_),
      module_macros_(parent.module_macros_) {
  // Its stages expand its program: its constructors, not the parent's.
  syntax_stage_.set_program_prims(&prims_);
  analysis_stage_.set_program_prims(&prims_);
  init_using_syntax_hook();
}

namespace {
struct ForeignLangBase {
  std::string base;  // the `#lang` x.lang (or an ancestor) names, as written
};
std::optional<ForeignLangBase> foreign_lang_base(std::string_view lang_name,
                                                 const std::vector<std::string> &search_paths,
                                                 const std::unordered_set<std::string> &loaded);
}  // namespace

void Workbench::init_using_syntax_hook() {
  syntax_stage_.set_using_syntax_handler(
      [this](std::string_view ext_name, std::string_view body_src,
             const syntax::ScopeSet &enclosing_scopes, syntax::ScopeAllocator &scopes,
             const ifa_bridge::AnalysisAttrs *attrs, int depth, int max_depth,
             const syntax::BindingEnv<uint64_t> &lexical_env,
             const syntax::SyntaxObj *body_node) -> syntax::SyntaxObj * {
        if (depth > max_depth) {
          diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "using syntax nesting depth exceeded\n");
          return nullptr;
        }
        Workbench child(*this, /*share_cache=*/true);
        std::string ext(ext_name);
        if (iface_.restrict && !program_names_.count(ext)) {
          // Step 15 M2: under an explicit interface a program uses the
          // syntax extensions its language provides (under their provided
          // names) and its own; it doesn't load `.lang` files from disk.
          bool provided = false;
          for (const auto &[visible, target] : iface_.provided) {
            if (visible == ext && (language_syntax_exts_.count(target) || syntax_exts_.count(target))) {
              ext = target;
              provided = true;
              break;
            }
          }
          if ((!provided && language_syntax_exts_.count(ext)) || !syntax_exts_.count(ext)) {
            diag::emitf(diag::Severity::Error, "workbench",
                        body_node ? syntax::range_of(body_node) : diag::SourceRange{},
                        "unknown syntax extension '%s'\n", std::string(ext_name).c_str());
            return nullptr;
          }
        }
        auto it = syntax_exts_.find(ext);
        if (it != syntax_exts_.end()) {
          for (const auto &op : it->second.gram_ops) {
            if (!op.reserve.empty()) {
              child.grammar_def_.add_reserved(op.reserve);
            } else if (op.clear) {
              child.grammar_def_.clear_production(op.prod);
            } else {
              child.grammar_def_.add_rule(op.prod, op.rhs, "", op.core);
            }
          }
          child.syntax_stage_.merge_from(it->second.syntax_stage_delta);
          if (it->second.unscoped && child.decl_scope_ != 0) {
            for (const LangMacroReg &r : it->second.macro_regs) {
              child.register_scoped_macro(child.syntax_stage_, r.is_form, r.name, r.fn,
                                          child.lang_scope_ ? child.lang_scope_ : child.decl_scope_);
            }
          }
        } else {
          // `<ext_name>.lang` is a language: its templates resolve names at
          // the language, not in the using module. Load it unscoped, then wrap
          // what it added with the module's language scope (or a fresh one),
          // as `rescope_lang_macros` does for the module's own language.
          size_t first_macro = child.lang_macro_regs_.size();
          size_t first_hook = child.lang_hook_regs_.size();
          syntax::ScopeId saved_decl = child.decl_scope_;
          child.decl_scope_ = 0;
          diag::CollectingSink load_diags;
          bool loaded;
          {
            diag::ScopedSink collect(load_diags);
            loaded = child.load_lang(ext_name);
          }
          child.decl_scope_ = saved_decl;
          // A language built on another chain than the module's: its grammar
          // can't be merged into the module's, so say that instead of where
          // the merge failed.
          std::optional<ForeignLangBase> foreign;
          if (!loaded && !loaded_lang_order_.empty()) {
            foreign = foreign_lang_base(ext_name, lang_search_paths_, loaded_langs_);
          }
          if (foreign) {
            std::string mod_lang = std::filesystem::path(loaded_lang_order_.back()).stem().string();
            diag::SourceRange where =
                body_node ? syntax::range_of(body_node) : diag::SourceRange{};
            diag::Builder b(diag::Severity::Error, "workbench", where);
            b.printf("cannot use syntax '%.*s' here: %.*s.lang builds on '%s', which is not part "
                     "of this module's language '%s'",
                     static_cast<int>(ext_name.size()), ext_name.data(),
                     static_cast<int>(ext_name.size()), ext_name.data(), foreign->base.c_str(),
                     mod_lang.c_str());
            b.note(where, "a 'using syntax' language must build on the module's "
                                        "language or one of its parents");
            b.emit();
            return nullptr;
          }
          for (diag::Diagnostic &d : load_diags.diags) diag::emit(std::move(d));
          if (!loaded) {
            diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "unknown syntax extension '%.*s'\n",
                         static_cast<int>(ext_name.size()), ext_name.data());
            return nullptr;
          }
          if (saved_decl != 0) {
            syntax::ScopeId ext_scope =
                child.lang_scope_ ? child.lang_scope_ : scopes.fresh(syntax::ScopeKind::Lang);
            child.prims_.add_language_scope(ext_scope);
            const std::vector<LangMacroReg> regs = child.lang_macro_regs_;
            for (size_t i = first_macro; i < regs.size(); ++i) {
              const LangMacroReg &r = regs[i];
              child.register_scoped_macro(r.is_analysis_stage ? child.analysis_stage_ : child.syntax_stage_, r.is_form,
                                          r.name, r.fn, ext_scope);
            }
            for (size_t i = first_hook; i < child.lang_hook_regs_.size(); ++i) {
              const LangHookReg &h = child.lang_hook_regs_[i];
              child.set_hook(h.kind, macro::MacroExpander::with_def_scope(h.fn, ext_scope));
            }
          }
        }
        auto ext_gram = child.compiled_grammar();
        if (!ext_gram) return nullptr;
        // The body is parsed on its own; locate it where it starts in the
        // source (after `{` and leading whitespace), for syntax errors and
        // for the parsed nodes.
        std::string_view body = trim_ws(body_src);
        int body_line = 1, body_col = 0;
        bool located = body_node && body_node->line > 0;
        if (located) {
          body_line = body_node->line;
          body_col = body_node->col + 1;
          std::string_view lead =
              body.empty() ? body_src
                           : body_src.substr(0, static_cast<size_t>(body.data() - body_src.data()));
          advance_line_col(lead, body_line, body_col);
        }
        std::optional<parse::ScopedParseChoices> collected;
        if (compilation_ && compilation_->recording()) collected.emplace();
        parse::CstNode *body_cst =
            ext_gram->parse(body, "expr", /*quiet=*/false, body_line - 1, body_col);
        if (collected) {
          // The body's own decisions, in the file's coordinates; they join
          // the enclosing form when it is recorded.
          for (parse::ParseChoice &c : choices_at(collected, body_line, body_col)) {
            compilation_->pending_choices.push_back(std::move(c));
          }
          collected.reset();
        }
        if (!body_cst) {
          diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "failed to parse body of 'using syntax %.*s'\n",
                       static_cast<int>(ext_name.size()), ext_name.data());
          return nullptr;
        }
        syntax::SyntaxObj *stx = syntax::SyntaxObj::from_cst(body_cst);
        if (located) {
          offset_syntax_loc(stx, body_line - 1, body_col);
          if (body_node->file) stx->set_file(body_node->file);
        }
        if (!enclosing_scopes.empty()) {
          stx = stx->with_scopes(enclosing_scopes);
        }
        ScopedEvalSession active_child(&child);
        return child.syntax_stage_.expand_node(stx, *ext_gram, scopes, attrs, depth, max_depth,
                                         &child.grammar_def_, lexical_env);
      });
}

void Workbench::init_decl_grammar() { build_decl_grammar(decl_grammar_, nullptr); }

// The declaration grammar into `g`. With `allowed` (a program module of a
// language that declares `allow declarations`, Step 15 M3), only the heads of
// those kinds: a disallowed head isn't detected, so its words go back to the
// language's grammar. The `.lang`-only heads (provide, use primitive, allow
// declarations) are left out too.
void Workbench::build_decl_grammar(parse::GrammarDef &g, const std::set<std::string> *allowed) {
  static const std::unordered_map<std::string, std::vector<std::string>> kDeclKinds = {
      {"decl_grammar", {"grammar"}},
      {"decl_prim_simple", {"prim"}},
      {"decl_prim_transfer_head", {"prim"}},
      {"decl_hook_head", {"hook"}},
      {"decl_for_syntax_head", {"for_syntax"}},
      {"decl_syntax_rule", {"syntax_rule"}},
      {"decl_syntax_rule_head", {"syntax_rule"}},
      {"decl_syntax_ext", {"syntax_ext"}},
      {"decl_check_head", {"check"}},
      {"decl_macro_head", {"macro", "form_macro", "analysis_macro", "analysis_form_macro"}},
      {"decl_import", {"import"}},
      {"decl_import_syntax", {"import_syntax"}},
      {"decl_export", {"export"}},
      {"decl_type", {"type"}},
      {"decl_use_primitive", {}},
      {"decl_provide", {}},
      {"decl_allow", {}},
      {"decl_separate", {}},
      {"decl_separate_sites", {}},
      {"decl_assume_loops", {}},
      {"decl_no_collector", {}},
  };
  bool any_decl = false;
  auto add = [&](const std::string &prod, const std::string &rhs, const std::string &mod = "") {
    if (allowed && prod == "decl") {
      auto it = kDeclKinds.find(rhs);
      bool ok = false;
      if (it != kDeclKinds.end()) {
        for (const std::string &k : it->second) ok = ok || allowed->count(k);
      }
      if (!ok) return;
      any_decl = true;
    }
    if (allowed && prod == "decl_macro_head" && !allowed->count("macro") &&
        !allowed->count("form_macro") && !allowed->count("analysis_macro") &&
        !allowed->count("analysis_form_macro")) {
      return;  // macro_kw has no alternatives
    }
    if (allowed && prod == "macro_kw") {
      std::string kw = rhs.size() >= 2 ? rhs.substr(1, rhs.size() - 2) : rhs;
      if (!allowed->count(kw)) return;
    }
    g.add_rule(prod, rhs, mod);
  };
  add("decl", "decl_grammar");
  add("decl", "decl_prim_simple");
  add("decl", "decl_prim_transfer_head");
  add("decl", "decl_hook_head");
  add("decl", "decl_for_syntax_head");
  add("decl", "decl_syntax_rule");
  add("decl", "decl_syntax_rule_head");
  add("decl", "decl_syntax_ext");
  add("decl", "decl_check_head");
  add("decl", "decl_macro_head");
  add("decl", "decl_import");
  add("decl", "decl_import_syntax");
  add("decl", "decl_export");
  add("decl", "decl_type");
  add("decl", "decl_use_primitive");
  add("decl", "decl_provide");
  add("decl", "decl_allow");
  add("decl", "decl_separate");
  add("decl", "decl_separate_sites");
  add("decl", "decl_assume_loops");
  add("decl", "decl_no_collector");

  // Native DParser `.g`-style grammar declarations:
  //   grammar expr += expr '+' expr $left 3 core(binop, lhs=0, op=1, rhs=2);
  //   grammar int_lit : "[0-9]+" core(datum);
  //   grammar { expr += a | b; foo : 'x' expr; };
  add("decl_grammar", "'grammar' gram_rule");
  add("decl_grammar", "'grammar' '{' gram_rule+ '}' ';'?");
  add("gram_rule", "ident gram_op gram_alts ';'");
  //   grammar { reserve 'if', 'then'; ... }   (FL-4)
  add("gram_rule", "'reserve' gram_reserve_words ';'");
  add("gram_reserve_words", "sstr (',' sstr)*");
  add("gram_op", "'+='");
  add("gram_op", "':='");
  add("gram_op", "':'");
  add("gram_alts", "gram_alt ('|' gram_alt)*");
  add("gram_alt", "gram_rhs core_ann", "$right 2");
  add("gram_alt", "gram_rhs", "$right 1");
  add("gram_rhs", "gram_elem+");
  add("gram_elem", "gram_atom gram_quant?");
  add("gram_elem", "gram_mod");
  add("gram_atom", "ident");
  add("gram_atom", "sstr");
  add("gram_atom", "str");
  add("gram_atom", "'(' gram_inner ')'");
  add("gram_inner", "gram_rhs ('|' gram_rhs)*");
  add("gram_quant", "'*'");
  add("gram_quant", "'+'");
  add("gram_quant", "'?'");
  add("gram_mod", R"d("\$[a-zA-Z_][a-zA-Z0-9_]*" "-?[0-9]+")d");
  add("gram_mod", R"d("\$[a-zA-Z_][a-zA-Z0-9_]*")d");
  // Step 15 M1: `left(10)`, `op_left(20)`, `nonassoc(5)`, … in place of
  // DParser's `$left 10`, `$binary_op_left 20` and a bare priority
  // (grammar_annotations_to_dparser translates them).
  add("gram_mod", R"d(gram_assoc_kw '(' "-?[0-9]+" ')')d");
  for (const char *kw : {"left", "right", "binary_left", "binary_right", "unary_left",
                         "unary_right", "nonassoc", "op_left", "op_right", "unary_op_left",
                         "unary_op_right"}) {
    add("gram_assoc_kw", std::string("'") + kw + "'");
  }
  add("sstr", R"d("'([^'\\]|\\[^])*'")d");
  add("core_ann", "'core' '(' core_body ')'");
  add("core_body", "\"[^)]+\"");

  // `pure` (Step 14 A4): a call's value depends only on its arguments and
  // it has no effect, so `analysis_is_pure` may count it as pure.
  add("decl_prim_simple", "'prim' ident prim_pure? 'c_call' str prim_sig? ';'");
  add("decl_prim_transfer_head", "'prim' ident prim_pure? 'c_call' str prim_sig? 'transfer' '=>'");
  // W12: a primitive with only a type, for an analysis_macro of the same name
  // to replace before code generation.
  add("decl_prim_transfer_head", "'prim' ident prim_pure? 'transfer' '=>'");
  add("prim_pure", "'pure'");
  // `(float64, int64) -> float64`: the C function's parameter and result
  // types; `bool` is C's `bool`, and `void` is a result only (Step 14 C2).
  add("prim_sig", "'(' prim_types? ')' '->' prim_type");
  add("prim_types", "prim_type (',' prim_type)*");
  add("prim_type", "'int64' | 'float64' | 'string' | 'bool' | 'void'");
  add("decl_hook_head", "'hook' ident '=>'");
  add("decl_for_syntax_head", "'for_syntax' ident '=>'");
  add("decl_syntax_rule",
                         "'syntax_rule' 'form'? ident '(' slot_list? ')' '=>' str ';'");
  add("decl_syntax_rule_head",
                         "'syntax_rule' 'form'? ident '(' slot_list? ')' '=>'");
  add("decl_syntax_ext", "'syntax_ext' ident '{' nested_text? '}' ';'");
  add("decl_check_head", "'check' 'core' ident sstr* '=>'");
  add("decl_check_head", "'check' 'call' ident '=>'");
  add("decl_check_head", "'check' ident '=>'");
  // Step 15 M1 (.lang only): `use primitive print as emit;` and
  // `use primitive prefix wb_;`.
  // Step 15 M2 (.lang only): `provide println, string_concat as concat, inherited;`
  add("decl_provide", "'provide' provide_item (',' provide_item)* ';'");
  // Step 15 M3 (.lang only): `allow declarations import, export, type;`
  add("decl_allow", "'allow' 'declarations' allow_item (',' allow_item)* ';'");
  add("allow_item", "ident");
  // Step 18 M1 (.lang only): `separate written objects;`
  add("decl_separate", "'separate' 'written' 'objects' ';'");
  // Step 18 M3 (.lang only): `separate objects of OwnCell by site;`
  add("decl_separate_sites", "'separate' 'objects' 'of' separate_site_type (',' separate_site_type)* 'by' 'site' ';'");
  add("separate_site_type", "ident");
  // FT-38 (.lang only): `assume loops terminate;` (C's and C++'s rule)
  add("decl_assume_loops", "'assume' 'loops' 'terminate' ';'");
  // Step 19 (.lang only): `no collector;`
  add("decl_no_collector", "'no' 'collector' ';'");
  for (const char *kw : {"grammar", "macro", "form_macro", "analysis_macro", "analysis_form_macro",
                         "type", "import", "import_syntax", "export", "prim", "hook", "check",
                         "for_syntax", "syntax_ext", "syntax_rule"}) {
    add("allow_item", std::string("'") + kw + "'");
  }
  add("provide_item", "ident 'as' ident");
  add("provide_item", "ident");
  add("decl_use_primitive", "'use' 'primitive' 'prefix' ident ';'");
  add("decl_use_primitive", "'use' 'primitive' ident 'as' ident ';'");
  add("decl_import", "'import' str ';'");
  add("decl_import", "'import' ident ';'");
  add("decl_import_syntax", "'import_syntax' str ';'");
  add("decl_import_syntax", "'import_syntax' ident ';'");
  add("decl_export", "'export' export_list ';'");
  add("export_list", "export_item (',' export_item)*");
  add("export_item", "'grammar'");
  add("export_item", "ident");
  add("decl_type", "'type' ident '=' type_variant ('|' type_variant)* ';'");
  add("type_variant", "ident '(' type_fields ')'");
  add("type_variant", "ident");
  add("type_fields", "ident (',' ident)*");
  add("slot_list", "\"[^)]+\"");
  add("decl_macro_head", "macro_kw ident '=>'");
  add("macro_kw", "'macro'");
  add("macro_kw", "'form_macro'");
  add("macro_kw", "'analysis_macro'");
  add("macro_kw", "'analysis_form_macro'");

  add("nested_text", "nested_atom+");
  add("nested_atom", "'(' nested_text? ')'");
  add("nested_atom", "'{' nested_text? '}'");
  add("nested_atom", "str");
  add("nested_atom", "\"[^(){}\\\"]+\"");

  add("ident", R"d("[a-zA-Z_][a-zA-Z0-9_]*")d");
  add("str", R"d("\"([^\"\\]|\\[^])*\"")d");
  if (allowed && !any_decl) {
    // No declarations at all: `decl` can't match anything a program writes.
    g.add_rule("decl", "'@@no declarations@@'");
  }
}

std::shared_ptr<parse::DynamicGrammar> Workbench::compiled_decl_grammar() {
  // A program module of a language with `allow declarations` (Step 15 M3);
  // `.lang` files are never restricted.
  if (restrict_program_decls_ && loading_lang_depth_ == 0) {
    return cache_->compile_or_get(program_decl_grammar_);
  }
  return cache_->compile_or_get(decl_grammar_);
}

std::string Workbench::strip_comments(std::string_view src) {
  std::string out;
  out.reserve(src.size());
  bool in_comment = false;
  char quote = 0;
  for (size_t i = 0; i < src.size(); ++i) {
    char c = src[i];
    if (in_comment) {
      if (c == '\n') {
        in_comment = false;
        out.push_back('\n');
      }
      continue;
    }
    if (quote != 0) {
      out.push_back(c);
      if (c == '\\' && i + 1 < src.size()) {
        out.push_back(src[++i]);
      } else if (c == quote) {
        quote = 0;
      }
      continue;
    }
    if (c == '"') {
      quote = c;
      out.push_back(c);
    } else if (c == '\'') {
      // Single-quoted terminals (e.g. `'#'` in grammar rules) never follow an
      // identifier character or prime (like `x'`) and close on the same line.
      bool after_ident = i > 0 && (std::isalnum(static_cast<unsigned char>(src[i - 1])) ||
                                   src[i - 1] == '_' || src[i - 1] == '\'');
      bool has_close = false;
      if (!after_ident) {
        for (size_t j = i + 1; j < src.size() && src[j] != '\n'; ++j) {
          if (src[j] == '\\' && j + 1 < src.size() && src[j + 1] != '\n') {
            ++j;
          } else if (src[j] == '\'') {
            has_close = true;
            break;
          }
        }
      }
      if (has_close) quote = '\'';
      out.push_back(c);
    } else if (c == '#') {
      in_comment = true;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

bool Workbench::starts_with_decl(std::string_view src) {
  src = trim_ws(src);
  return match_keyword(src, "grammar") || match_keyword(src, "macro") ||
         match_keyword(src, "form_macro") || match_keyword(src, "analysis_macro") ||
         match_keyword(src, "analysis_form_macro") || match_keyword(src, "prim") ||
         match_keyword(src, "hook") || match_keyword(src, "syntax_rule") ||
         match_keyword(src, "syntax_ext") || match_keyword(src, "check") ||
         match_keyword(src, "for_syntax") || match_keyword(src, "import") ||
         match_keyword(src, "import_syntax") || match_keyword(src, "export") ||
         match_keyword(src, "type");
}

bool Workbench::extract_lang_header(std::string_view &src, std::string *out_lang) {
  std::string_view sv = src;
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' ||
                         sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  if (!sv.starts_with("#lang")) return false;
  if (sv.size() > 5 && !std::isspace(static_cast<unsigned char>(sv[5]))) return false;

  size_t eol = sv.find('\n');
  std::string_view header = (eol == std::string_view::npos) ? sv : sv.substr(0, eol);
  std::string_view rest = (eol == std::string_view::npos) ? std::string_view{} : sv.substr(eol + 1);

  header.remove_prefix(5);
  header = trim_ws(header);
  if (header.empty()) return false;
  if (out_lang) out_lang->assign(header);
  src = rest;
  return true;
}

namespace {

// The `.lang` file `#lang <lang_name>` refers to, or "" if none is found.
std::string find_lang_file(std::string_view lang_name, const std::vector<std::string> &paths) {
  namespace fs = std::filesystem;
  std::vector<fs::path> candidates;
  candidates.emplace_back(std::string(lang_name));
  candidates.emplace_back(std::string(lang_name) + ".lang");
  for (const auto &dir : paths) {
    candidates.emplace_back(fs::path(dir) / (std::string(lang_name) + ".lang"));
    candidates.emplace_back(fs::path(dir) / std::string(lang_name));
  }
  for (const auto &p : candidates) {
    std::error_code ec;
    if (fs::is_regular_file(p, ec)) return p.string();
  }
  return {};
}

// When `lang_name`'s `#lang` chain never reaches a `.lang` in `loaded`, the
// first `#lang` it names; nullopt when it does reach one, has no `#lang`
// (it builds on the root, as every language does), or can't be read.
std::optional<ForeignLangBase> foreign_lang_base(std::string_view lang_name,
                                                 const std::vector<std::string> &search_paths,
                                                 const std::unordered_set<std::string> &loaded) {
  namespace fs = std::filesystem;
  std::string path = find_lang_file(lang_name, search_paths);
  std::vector<std::string> paths = search_paths;
  std::optional<ForeignLangBase> out;
  for (int depth = 0; depth <= 8 && !path.empty(); ++depth) {
    std::ifstream ifs(path);
    if (!ifs) return std::nullopt;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string raw = oss.str();
    std::string_view sv(raw);
    std::string parent;
    if (!Workbench::extract_lang_header(sv, &parent)) return out;  // the chain's root
    if (!out) out = ForeignLangBase{parent};
    paths = with_source_dir(paths, fs::path(path).parent_path().string());
    path = find_lang_file(parent, paths);
    if (path.empty()) return std::nullopt;
    std::error_code ec;
    std::string canon = fs::weakly_canonical(path, ec).string();
    if (loaded.count(ec || canon.empty() ? path : canon)) return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace

std::shared_ptr<Workbench> Workbench::lang_snapshot(
    std::string_view lang_name, const std::vector<std::string> &search_paths,
    int *out_module_id) const {
  const Workbench &base = lang_base_ ? *lang_base_ : *this;
  std::string path = find_lang_file(lang_name, search_paths);
  if (!path.empty()) {
    std::error_code ec;
    std::string key = std::filesystem::weakly_canonical(path, ec).string();
    if (ec || key.empty()) key = path;
    if (auto it = base.lang_snapshots_.find(key); it != base.lang_snapshots_.end()) {
      if (Compilation *comp = compilation_) {
        // Loaded earlier in this evaluation: the same module. Earlier in this
        // process: a module row without source or forms.
        for (const CompiledModule &m : comp->modules) {
          if (m.path == key && !m.cached) {
            if (out_module_id) *out_module_id = m.id;
            return it->second;
          }
        }
        int id = comp->add_module(key, "", 0);
        comp->module(id).cached = true;
        comp->module(id).ok = true;
        if (comp->recorder) {
          comp->recorder->module_begin(*comp, id);
          comp->recorder->module_end(*comp, id);
        }
        if (out_module_id) *out_module_id = id;
      }
      return it->second;
    }
    std::shared_ptr<Workbench> snap(new Workbench(base, /*share_cache=*/true));
    snap->lang_search_paths_ = search_paths;
    snap->prims_.clear_adts();  // the snapshot holds only the language's own ADTs
    // The snapshot outlives this evaluation: it records into it only while loading.
    snap->compilation_ = compilation_;
    bool loaded = snap->load_lang(lang_name);
    snap->compilation_ = nullptr;
    if (out_module_id) *out_module_id = snap->lang_module_id_;
    snap->lang_module_id_ = -1;
    if (!loaded) return nullptr;
    base.lang_snapshots_[key] = snap;
    return snap;
  }
  // Not found: load_lang reports it.
  Workbench probe(base, /*share_cache=*/true);
  probe.lang_search_paths_ = search_paths;
  (void)probe.load_lang(lang_name);
  return nullptr;
}

bool Workbench::load_lang(std::string_view lang_name, int depth) {
  if (depth > 8) {
    diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "#lang inheritance cycle or depth exceeded\n");
    return false;
  }
  // A root workbench is about to be changed in place: keep its pre-`#lang`
  // state so `#lang` modules imported later start from it (FL-12).
  if (depth == 0 && loading_lang_depth_ == 0 && !lang_base_) {
    std::shared_ptr<Workbench> snapshot(new Workbench(*this, /*share_cache=*/true));
    snapshot->lang_base_ = nullptr;
    snapshot->own_lang_base_.reset();
    own_lang_base_ = std::move(snapshot);
    lang_base_ = own_lang_base_.get();
  }

  std::string found_path = find_lang_file(lang_name, lang_search_paths_);
  if (found_path.empty()) {
    diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "cannot find #lang module '%.*s'\n",
                 static_cast<int>(lang_name.size()), lang_name.data());
    return false;
  }

  std::ifstream ifs(found_path);
  if (!ifs) return false;
  std::ostringstream oss;
  oss << ifs.rdbuf();
  std::string raw = oss.str();

  std::string_view sv(raw);
  std::string parent_lang;
  bool has_parent = extract_lang_header(sv, &parent_lang);
  // During an evaluation, the `.lang` is one of its modules.
  Compilation *comp = compilation_;
  int lang_id = -1;
  std::string lang_path;
  {
    std::error_code ec;
    std::string canon = std::filesystem::weakly_canonical(found_path, ec).string();
    lang_path = ec || canon.empty() ? found_path : canon;
  }
  // Already applied here (a parent of an earlier language, or the
  // language a `using syntax` extension builds on): nothing to add.
  if (loaded_langs_.count(lang_path)) {
    lang_module_id_ = -1;
    return true;
  }
  if (comp) {
    lang_id = comp->add_module(lang_path, parent_lang, 0);
    if (comp->recording()) comp->module(lang_id).source = raw;
    if (comp->recorder) comp->recorder->module_begin(*comp, lang_id);
  }
  struct LangRecordGuard {
    Compilation *comp;
    int id;
    bool ok = false;
    ~LangRecordGuard() {
      if (!comp || id < 0) return;
      comp->module(id).ok = ok;
      if (comp->recorder) comp->recorder->module_end(*comp, id);
    }
  } lang_guard{comp, lang_id};
  if (has_parent) {
    lang_module_id_ = -1;
    // A `.lang`'s own `#lang` is looked for next to it first, as a program's
    // is, so a language built in steps can live in one directory.
    std::vector<std::string> saved_paths = lang_search_paths_;
    lang_search_paths_ =
        with_source_dir(lang_search_paths_, std::filesystem::path(found_path).parent_path().string());
    bool parent_ok = load_lang(parent_lang, depth + 1);
    lang_search_paths_ = std::move(saved_paths);
    if (!parent_ok) return false;
    if (comp) {
      CompiledForm &f = comp->add_form(lang_id, CompiledForm::Kind::Lang, 1, 0,
                                       "#lang " + parent_lang);
      f.imported = lang_module_id_;
      if (comp->recorder) comp->recorder->form(*comp, lang_id, f);
    }
  }

  // Diagnostics about the language's declarations name the `.lang` file and
  // their position in it.
  int cur_line = 1, cur_col = 0;
  advance_line_col(std::string_view(raw).substr(0, static_cast<size_t>(sv.data() - raw.data())),
                   cur_line, cur_col);
  std::string cleaned = strip_comments(sv);
  std::string_view rest = skip_ws_tracking(cleaned, cur_line, cur_col);
  while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.back()))) {
    rest.remove_suffix(1);
  }
  // `provide` in this file starts its own interface; until then it passes on
  // its parent's.
  struct IfaceFrameGuard {
    std::optional<LangInterface> &parent;
    bool &has;
    std::optional<LangInterface> saved_parent;
    bool saved_has;
    ~IfaceFrameGuard() {
      parent = std::move(saved_parent);
      has = saved_has;
    }
  } iface_frame{frame_parent_iface_, frame_has_provide_, frame_parent_iface_, frame_has_provide_};
  frame_parent_iface_ = iface_;
  frame_has_provide_ = false;
  bool saved_has_allow = frame_has_allow_;
  frame_has_allow_ = false;
  struct AllowFrameGuard {
    bool &has;
    bool saved;
    ~AllowFrameGuard() { has = saved; }
  } allow_frame{frame_has_allow_, saved_has_allow};
  ++loading_lang_depth_;
  parse::ScopedLanguageParse language_code;
  const char *saved_file = cur_file_;
  cur_file_ = syntax::SyntaxObj::intern_file(display_module_path(found_path));
  diag::ScopedDefaultFile in_lang_file(cur_file_);
  struct DepthGuard {
    int &d;
    const char *&file;
    const char *saved;
    ~DepthGuard() {
      --d;
      file = saved;
    }
  } depth_guard{loading_lang_depth_, cur_file_, saved_file};
  // What the language's declarations compile belongs to the `.lang`.
  std::optional<std::string> saved_defining = defining_module_;
  defining_module_ = lang_path;
  struct DefiningGuard {
    std::optional<std::string> &slot;
    std::optional<std::string> saved;
    ~DefiningGuard() { slot = saved; }
  } defining_guard{defining_module_, saved_defining};
  while (!rest.empty()) {
    size_t consumed = 0;
    std::vector<CompiledForm::GrammarChange> changes;
    const size_t errors_before = diag::error_count();
    if (!apply_decl_form(rest, &consumed, cur_line, cur_col,
                         comp && comp->recording() ? &changes : nullptr) ||
        consumed == 0) {
      // FO-12: a declaration that parses reported its own reason; one that
      // doesn't is reported where it stops parsing.
      if (diag::error_count() > errors_before) return false;
      diag::ScopedDefaultFile at_lang(cur_file_);
      size_t parsed = 0;
      auto decl_gram = compiled_decl_grammar();
      const bool parses = decl_gram && decl_gram->parse_prefix(rest, &parsed, "decl", /*quiet=*/true) && parsed > 0;
      if (decl_gram && !parses) {
        if (int line = cur_line, col = cur_col; empty_grammar_alternative(rest, line, col)) {
          diag::emitf(diag::Severity::Error, "grammar", diag::SourceRange{cur_file_, line, col},
                      "an empty alternative ('|' with nothing after it) is not accepted: make the group "
                      "optional instead, as '(a)?'\n");
          return false;
        }
        decl_gram->parse_prefix(rest, &parsed, "decl", /*quiet=*/false, cur_line - 1, cur_col);
      }
      std::string near(rest.substr(0, std::min<size_t>(rest.size(), 60)));
      for (char &c : near)
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{cur_file_, cur_line, cur_col},
                  "invalid declaration in '%s' near '%s'\n", found_path.c_str(), near.c_str());
      return false;
    }
    if (comp) {
      CompiledForm &f = comp->add_form(lang_id, CompiledForm::Kind::Decl, cur_line, cur_col,
                                       rest.substr(0, consumed));
      f.grammar = std::move(changes);
      if (comp->recorder) comp->recorder->form(*comp, lang_id, f);
    }
    advance_line_col(rest.substr(0, consumed), cur_line, cur_col);
    rest = skip_ws_tracking(rest.substr(consumed), cur_line, cur_col);
  }
  lang_guard.ok = true;
  lang_module_id_ = lang_id;
  iface_.language = std::filesystem::path(found_path).stem().string();
  loaded_langs_.insert(lang_path);
  loaded_lang_order_.push_back(lang_path);
  // A root workbench (`--repl`, an embedder) is itself the program's module:
  // the compile-time bodies of the declarations it applies compile against
  // its registry, under its language's view. A module's is installed when
  // its language is rescoped for it.
  if (depth == 0 && decl_scope_ == 0) install_module_view();
  return true;
}

bool Workbench::load_syntax_module(std::string_view spec, int depth) {
  if (depth > 16) {
    diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{},
                "import_syntax cycle or depth exceeded\n");
    return false;
  }
  // Resolve relative to the current `.lang` or source file first, then search paths.
  std::string found_path;
  auto try_path = [&](const std::filesystem::path &p) -> bool {
    std::error_code ec;
    if (std::filesystem::is_regular_file(p, ec)) {
      found_path = p.string();
      return true;
    }
    if (p.extension().empty()) {
      std::filesystem::path with_ext = p;
      with_ext += ".lang";
      if (std::filesystem::is_regular_file(with_ext, ec)) {
        found_path = with_ext.string();
        return true;
      }
    }
    return false;
  };
  std::filesystem::path sp(spec);
  if (sp.is_absolute()) {
    try_path(sp);
  } else {
    if (defining_module_ && !defining_module_->empty()) {
      try_path(std::filesystem::path(*defining_module_).parent_path() / sp);
    }
    if (found_path.empty()) try_path(sp);
    if (found_path.empty()) found_path = find_lang_file(spec, lang_search_paths_);
  }
  if (found_path.empty()) {
    diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{},
                "cannot find syntax module '%.*s'\n", static_cast<int>(spec.size()), spec.data());
    return false;
  }
  std::error_code ec;
  std::string canon = std::filesystem::weakly_canonical(found_path, ec).string();
  std::string mod_path = (ec || canon.empty()) ? found_path : canon;
  if (!imported_syntax_files_.insert(mod_path).second) return true;  // diamond-safe

  std::ifstream ifs(found_path);
  if (!ifs) {
    diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{},
                "cannot open syntax module '%s'\n", found_path.c_str());
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  std::string raw = oss.str();

  int cur_line = 1, cur_col = 0;
  std::string cleaned = strip_comments(raw);
  std::string_view rest = skip_ws_tracking(cleaned, cur_line, cur_col);
  while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.back()))) {
    rest.remove_suffix(1);
  }

  std::vector<std::string> saved_paths = lang_search_paths_;
  lang_search_paths_ =
      with_source_dir(lang_search_paths_, std::filesystem::path(found_path).parent_path().string());
  const char *saved_file = cur_file_;
  cur_file_ = syntax::SyntaxObj::intern_file(display_module_path(found_path));
  diag::ScopedDefaultFile in_syntax_file(cur_file_);
  std::optional<std::string> saved_defining = defining_module_;
  defining_module_ = mod_path;
  struct RestoreGuard {
    std::vector<std::string> &paths;
    std::vector<std::string> saved_paths;
    const char *&file;
    const char *saved_file;
    std::optional<std::string> &defining;
    std::optional<std::string> saved_defining;
    ~RestoreGuard() {
      paths = std::move(saved_paths);
      file = saved_file;
      defining = std::move(saved_defining);
    }
  } guard{lang_search_paths_, std::move(saved_paths), cur_file_, saved_file, defining_module_,
          saved_defining};

  while (!rest.empty()) {
    size_t consumed = 0;
    const size_t errors_before = diag::error_count();
    if (!parse_and_apply_decl_prefix(rest, &consumed, cur_line, cur_col) || consumed == 0) {
      if (diag::error_count() > errors_before) return false;
      std::string near(rest.substr(0, std::min<size_t>(rest.size(), 60)));
      for (char &c : near)
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{cur_file_, cur_line, cur_col},
                  "invalid declaration in syntax module '%s' near '%s'\n", found_path.c_str(),
                  near.c_str());
      return false;
    }
    advance_line_col(rest.substr(0, consumed), cur_line, cur_col);
    rest = skip_ws_tracking(rest.substr(consumed), cur_line, cur_col);
  }
  return true;
}

bool Workbench::apply_decl_form(std::string_view src, size_t *out_consumed, int line, int col,
                                std::vector<CompiledForm::GrammarChange> *changes) {
  if (!changes) return parse_and_apply_decl_prefix(src, out_consumed, line, col);
  // Collect the declaration's grammar operations, in addition to whoever
  // already collects them (an imported module's exports).
  std::vector<GrammarOp> local;
  std::vector<GrammarOp> *outer = recording_gram_ops_;
  const size_t before = outer ? outer->size() : 0;
  if (!outer) recording_gram_ops_ = &local;
  bool ok = parse_and_apply_decl_prefix(src, out_consumed, line, col);
  if (!outer) recording_gram_ops_ = nullptr;
  const std::vector<GrammarOp> &ops = outer ? *outer : local;
  for (size_t i = outer ? before : 0; i < ops.size(); ++i) {
    const GrammarOp &op = ops[i];
    if (!op.reserve.empty()) {
      changes->push_back({"reserve", "", op.reserve});
    } else if (op.clear) {
      changes->push_back({"clear", op.prod, ""});
    } else {
      changes->push_back({"add", op.prod, op.rhs});
    }
  }
  return ok;
}

namespace {

const parse::CstNode *find_cst_sym(const parse::CstNode *n, std::string_view sym) {
  if (!n) return nullptr;
  if (n->symbol == sym) return n;
  for (const parse::CstNode *c : n->children) {
    if (const parse::CstNode *found = find_cst_sym(c, sym)) return found;
  }
  return nullptr;
}

void collect_cst_sym(const parse::CstNode *n, std::string_view sym,
                     std::vector<const parse::CstNode *> &out) {
  if (!n) return;
  if (n->symbol == sym) {
    out.push_back(n);
    return;
  }
  for (const parse::CstNode *c : n->children) {
    collect_cst_sym(c, sym, out);
  }
}

bool unquote_cst_str(std::string_view quoted, std::string &out) {
  return parse_quoted_string(quoted, out);
}

std::string single_line_snippet(std::string_view sv, size_t max_len = 60) {
  std::string out;
  size_t n = std::min(sv.size(), max_len);
  out.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    char c = sv[i];
    out.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
  }
  return out;
}

// Step 17 M1: a top-level form that ends with `}` (Own's `fn f(x) { … }`)
// needs no `;` after it.
bool ends_with_close_brace(std::string_view form) {
  while (!form.empty() && std::isspace(static_cast<unsigned char>(form.back()))) form.remove_suffix(1);
  return !form.empty() && form.back() == '}';
}

void advance_pos(std::string_view chunk, int &line, int &col) {
  for (char c : chunk) {
    if (c == '\n') {
      ++line;
      col = 0;
    } else {
      ++col;
    }
  }
}

}  // namespace

bool Workbench::parse_and_apply_decl_prefix(std::string_view src, size_t *out_consumed,
                                            int base_line, int base_col, bool require_full,
                                            bool *out_has_trailing) {
  if (out_has_trailing) *out_has_trailing = false;
  decl_base_line_ = base_line;
  decl_base_col_ = base_col;
  auto decl_gram = compiled_decl_grammar();
  if (!decl_gram) return false;

  size_t head_consumed = 0;
  parse::CstNode *cst = decl_gram->parse_prefix(src, &head_consumed, "decl", /*quiet=*/true);
  if (!cst || head_consumed == 0) return false;

  const parse::CstNode *d =
      (cst->symbol == "decl" && cst->children.size() == 1) ? cst->children[0] : cst;
  if (!d) return false;

  if (d->symbol == "decl_syntax_rule_head") {
    size_t pos = head_consumed;
    while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) ++pos;
    int body_line = base_line;
    int body_col = base_col;
    advance_pos(src.substr(0, pos), body_line, body_col);
    std::string_view body_sv = src.substr(pos);

    // Same-length placeholders (`$x` -> `_x`, `$xs...` -> `_xs___`) so the
    // template can be parsed by the active guest grammar and any reported
    // syntax error column matches the original source 1-to-1.
    auto mask_placeholders = [](std::string_view text) {
      std::string checked;
      checked.reserve(text.size());
      for (size_t i = 0; i < text.size();) {
        if (text[i] == '"') {
          checked.push_back(text[i++]);
          while (i < text.size()) {
            checked.push_back(text[i]);
            if (text[i] == '\\' && i + 1 < text.size()) {
              checked.push_back(text[++i]);
            } else if (text[i] == '"') {
              ++i;
              break;
            }
            ++i;
          }
          continue;
        }
        if (text[i] == '$' && i + 1 < text.size() &&
            (std::isalpha(static_cast<unsigned char>(text[i + 1])) || text[i + 1] == '_')) {
          checked.push_back('_');
          ++i;
          while (i < text.size() &&
                 (std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_')) {
            checked.push_back(text[i++]);
          }
          if (i + 3 <= text.size() && text.substr(i, 3) == "...") {
            checked += "___";
            i += 3;
          }
          continue;
        }
        checked.push_back(text[i++]);
      }
      return checked;
    };
    auto guest_gram = compiled_grammar();
    if (!guest_gram) return false;

    // The template ends where the guest grammar says the expression ends (and
    // a `;` follows), so keyword-delimited blocks such as `do a; b end` may
    // contain `;`. Fall back to the first `;` outside parens/braces/strings
    // for the error report.
    size_t semi = std::string_view::npos;
    {
      std::string masked = mask_placeholders(body_sv);
      size_t tmpl_consumed = 0;
      if (guest_gram->parse_prefix(masked, &tmpl_consumed, "expr", /*quiet=*/true) &&
          tmpl_consumed > 0) {
        size_t after = tmpl_consumed;
        while (after < body_sv.size() && std::isspace(static_cast<unsigned char>(body_sv[after]))) {
          ++after;
        }
        if (after < body_sv.size() && body_sv[after] == ';') semi = after;
      }
    }
    if (semi == std::string_view::npos) semi = find_decl_terminator(body_sv);
    if (semi == std::string_view::npos) {
      std::string snip = single_line_snippet(body_sv, 40);
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{cur_file_, body_line, body_col}, "expected ';' after syntax_rule template near '%s'\n", snip.c_str());
      return false;
    }
    std::string_view raw_tmpl = body_sv.substr(0, semi);
    while (!raw_tmpl.empty() && std::isspace(static_cast<unsigned char>(raw_tmpl.back()))) {
      raw_tmpl.remove_suffix(1);
    }
    if (raw_tmpl.empty()) return false;
    if (!guest_gram->parse(mask_placeholders(raw_tmpl), "expr", /*quiet=*/false, body_line - 1,
                           body_col)) {
      return false;
    }
    const size_t total_consumed = pos + semi + 1;
    if (require_full && !trim_ws(src.substr(total_consumed)).empty()) {
      if (out_has_trailing) *out_has_trailing = true;
      return false;
    }
    if (!apply_decl_cst(cst, nullptr, raw_tmpl)) return false;
    if (out_consumed) *out_consumed = total_consumed;
    return true;
  }

  bool needs_body = d->symbol.ends_with("_head");
  if (!needs_body) {
    if (require_full && !trim_ws(src.substr(head_consumed)).empty()) {
      if (out_has_trailing) *out_has_trailing = true;
      return false;
    }
    if (!apply_decl_cst(cst, nullptr)) return false;
    if (out_consumed) *out_consumed = head_consumed;
    return true;
  }

  // Parse the declaration body eagerly at declaration time using the active guest grammar.
  size_t pos = head_consumed;
  while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) ++pos;
  int body_line = base_line;
  int body_col = base_col;
  advance_pos(src.substr(0, pos), body_line, body_col);
  std::string_view body_sv = src.substr(pos);

  auto guest_gram = compiled_grammar();
  if (!guest_gram) return false;
  size_t body_consumed = 0;
  parse::CstNode *body_cst = guest_gram->parse_prefix(body_sv, &body_consumed, "expr",
                                                      /*quiet=*/false, body_line - 1, body_col);
  if (!body_cst || body_consumed == 0) {
    return false;
  }
  pos += body_consumed;
  while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) ++pos;
  if (pos >= src.size() || src[pos] != ';') {
    // Re-parse the full body slice up to the next `;` so DParser reports the
    // actual syntax error location (e.g. `*` in `1 + * 3;`) at the real file L:C.
    size_t semi = find_decl_terminator(body_sv);
    if (semi != std::string_view::npos && semi > body_consumed) {
      (void)guest_gram->parse(body_sv.substr(0, semi), "expr", /*quiet=*/false, body_line - 1,
                              body_col);
    } else {
      int err_line = base_line;
      int err_col = base_col;
      advance_pos(src.substr(0, pos), err_line, err_col);
      std::string snip = single_line_snippet(src.substr(pos), 40);
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{cur_file_, err_line, err_col}, "expected ';' after declaration body near '%s'\n", snip.c_str());
    }
    return false;
  }
  ++pos;  // consume ';'

  syntax::SyntaxObj *body_stx = syntax::SyntaxObj::from_cst(body_cst);
  // The body was parsed on its own: put its nodes at their place in the file
  // (diagnostics in a macro, check, hook or transfer body run later, while a
  // program compiles, and would otherwise name the program's file and the
  // body's own line and column).
  offset_syntax_loc(body_stx, body_line - 1, body_col);
  if (cur_file_) set_missing_file(body_stx, cur_file_);
  if (require_full && !trim_ws(src.substr(pos)).empty()) {
    if (out_has_trailing) *out_has_trailing = true;
    return false;
  }
  if (!apply_decl_cst(cst, body_stx)) return false;
  if (out_consumed) *out_consumed = pos;
  return true;
}

bool Workbench::apply_decl_cst(const parse::CstNode *decl_cst, syntax::SyntaxObj *body_stx,
                               std::string_view raw_tmpl) {
  if (!decl_cst) return false;
  const parse::CstNode *d =
      (decl_cst->symbol == "decl" && decl_cst->children.size() == 1) ? decl_cst->children[0]
                                                                     : decl_cst;
  if (!d) return false;

  // Compile-time code that names a question about integer ranges has the
  // analysis stage compute them (Step 21): no other program pays for it.
  if (body_stx && !prims_.int_ranges()) {
    std::vector<const syntax::SyntaxObj *> st{body_stx};
    while (!st.empty()) {
      const syntax::SyntaxObj *n = st.back();
      st.pop_back();
      if (!n) continue;
      if (n->is_terminal && std::string_view(n->text.str()).starts_with("analysis_int_")) {
        prims_.set_int_ranges(true);
        break;
      }
      for (const syntax::SyntaxObj *c : n->children) st.push_back(c);
    }
  }

  // 1. Native DParser `.g`-style grammar declaration(s):
  //    grammar <prod> (+=|:|:=) <rhs> [| <rhs>]*;
  //    grammar { <prod> (+=|:|:=) <rhs> ...; ... };
  if (d->symbol == "decl_grammar") {
    std::vector<const parse::CstNode *> rules;
    collect_cst_sym(d, "gram_rule", rules);
    if (rules.empty()) return false;
    for (const parse::CstNode *rule : rules) {
      if (const parse::CstNode *words = find_cst_sym(rule, "gram_reserve_words")) {
        std::vector<const parse::CstNode *> strs;
        collect_cst_sym(words, "sstr", strs);
        for (const parse::CstNode *w : strs) {
          std::string_view q = trim_ws(w->text);
          if (q.size() < 3 || q.front() != '\'' || q.back() != '\'') return false;
          std::string word(q.substr(1, q.size() - 2));
          if (word.find('\\') != std::string::npos) return false;
          grammar_def_.add_reserved(word);
          if (recording_gram_ops_) recording_gram_ops_->push_back(GrammarOp{.reserve = word});
        }
        continue;
      }
      if (rule->children.size() < 3) return false;
      const parse::CstNode *id = rule->children[0];
      const parse::CstNode *op = rule->children[1];
      if (!id || !op) return false;
      if (op->text == ":") {
        bool already_defined = false;
        for (const auto &p : grammar_def_.productions()) {
          if (p.name == id->text && !p.rules.empty()) {
            already_defined = true;
            break;
          }
        }
        if (already_defined) {
          diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{},
                       "production '%s' already exists; use '+=' to extend or ':=' to "
                       "replace it\n",
                       id->text.c_str());
          return false;
        }
      } else if (op->text == ":=") {
        grammar_def_.clear_production(id->text);
        if (recording_gram_ops_) {
          recording_gram_ops_->push_back(GrammarOp{.clear = true, .prod = id->text});
        }
      }
      std::vector<const parse::CstNode *> alts;
      collect_cst_sym(rule, "gram_alt", alts);
      if (alts.empty()) return false;
      for (const parse::CstNode *alt : alts) {
        if (alt->core.kind == parse::CoreFormKind::Amb && !alt->children.empty()) {
          const parse::CstNode *chosen = alt->children[0];
          for (const parse::CstNode *cand : alt->children) {
            if (find_cst_sym(cand, "core_body")) {
              chosen = cand;
              break;
            }
          }
          alt = chosen;
        }
        const parse::CstNode *rhs_node = nullptr;
        for (const parse::CstNode *c : alt->children) {
          if (c->symbol == "gram_rhs") {
            rhs_node = c;
            break;
          }
        }
        if (!rhs_node) return false;
        // Catch legacy quoted-string grammar rules (e.g. `grammar expr += "when_x";` or
        // `grammar when_x += "'when' expr";`) which would silently become DParser regexes.
        {
          std::string_view rt = trim_ws(rhs_node->text);
          if (rt.size() >= 2 && rt.front() == '"' && rt.back() == '"') {
            std::string inner;
            if (unquote_cst_str(rt, inner)) {
              bool has_single_quote = (inner.find('\'') != std::string::npos);
              bool plain_ident = !inner.empty() &&
                                 (std::isalpha(static_cast<unsigned char>(inner[0])) ||
                                  inner[0] == '_');
              for (char ch : inner) {
                if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '_')) {
                  plain_ident = false;
                  break;
                }
              }
              if (has_single_quote || plain_ident) {
                diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{},
                             "grammar RHS %s looks like legacy quoted syntax; write "
                             "native .g rules without outer quotes (e.g. unquoted non-terminals "
                             "and '...' for literals)\n",
                             rhs_node->text.c_str());
                return false;
              }
            }
          }
        }
        parse::CoreRuleMeta core;
        if (const parse::CstNode *cb = find_cst_sym(alt, "core_body")) {
          // FO-12: say what is wrong, where (not only "invalid declaration").
          const diag::SourceRange at{cur_file_, decl_base_line_ - 1 + cb->line,
                                     cb->line == 1 ? decl_base_col_ + cb->col : cb->col};
          std::string why;
          if (!parse::parse_core_annotation(cb->text, &core, &why)) {
            diag::emitf(diag::Severity::Error, "grammar", at, "invalid core(%s) on '%s': %s\n",
                        std::string(trim_ws(cb->text)).c_str(), id->text.c_str(), why.c_str());
            return false;
          }
        }
        const std::string rhs_text = grammar_annotations_to_dparser(rhs_node->text);
        // Step 15: DParser's own `$left 10` / `$binary_op_left 20` were
        // replaced by `left(10)` / `op_left(20)`.
        {
          std::vector<const parse::CstNode *> mods;
          collect_cst_sym(rhs_node, "gram_mod", mods);
          for (const parse::CstNode *m : mods) {
            std::string_view mt = trim_ws(m->text);
            if (mt.empty() || mt[0] != '$') continue;
            std::string spelled(mt);
            std::string name = spelled.substr(1, spelled.find_first_of(" \t\n") - 1);
            std::string num = "N";
            if (size_t sp = spelled.find_first_of(" \t\n"); sp != std::string::npos) {
              num = std::string(trim_ws(std::string_view(spelled).substr(sp)));
            }
            if (name.rfind("binary_op_", 0) == 0) name = "op_" + name.substr(10);
            diag::emitf(diag::Severity::Error, "grammar",
                        diag::SourceRange{cur_file_, decl_base_line_ - 1 + m->line,
                                          m->line == 1 ? decl_base_col_ + m->col : m->col},
                        "'%s' is not a grammar annotation; write '%s(%s)'\n", spelled.c_str(),
                        name.c_str(), num.c_str());
            return false;
          }
        }
        grammar_def_.add_rule(id->text, rhs_text, "", core);
        {
          std::vector<const parse::CstNode *> idents;
          collect_cst_sym(rhs_node, "ident", idents);
          std::vector<parse::NontermRef> refs;
          for (const parse::CstNode *n : idents) {
            int line = decl_base_line_ - 1 + n->line;
            int col = (n->line == 1) ? decl_base_col_ + n->col : n->col;
            refs.push_back(parse::NontermRef{.name = n->text, .file = cur_file_, .line = line,
                                             .col = col});
          }
          int rline = decl_base_line_ - 1 + rhs_node->line;
          int rcol = (rhs_node->line == 1) ? decl_base_col_ + rhs_node->col : rhs_node->col;
          grammar_def_.set_last_rule_refs(
              id->text, std::move(refs),
              parse::NontermRef{.name = id->text, .file = cur_file_, .line = rline, .col = rcol});
        }
        if (recording_gram_ops_) {
          recording_gram_ops_->push_back(
              GrammarOp{.clear = false, .prod = id->text, .rhs = rhs_text, .core = core});
        }
      }
    }
    ++stats_->decls_applied;
    return true;
  }

  // 2. prim <name> c_call "<c_sym>" [transfer => <expr>];
  if (d->symbol == "decl_prim_simple" || d->symbol == "decl_prim_transfer_head") {
    if (in_syntax_ext_) {
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "'prim' is not supported inside syntax_ext\n");
      return false;
    }
    const parse::CstNode *id = find_cst_sym(d, "ident");
    const parse::CstNode *s = find_cst_sym(d, "str");
    if (!id || (!s && !body_stx)) return false;
    std::string c_sym;  // empty: a type only (W12)
    if (s && !unquote_cst_str(s->text, c_sym)) return false;
    std::string sig;
    if (const parse::CstNode *ps = find_cst_sym(d, "prim_sig")) {
      std::vector<const parse::CstNode *> types;
      collect_cst_sym(ps, "prim_type", types);
      for (size_t i = 0; i < types.size(); ++i) {
        if (i + 1 == types.size()) sig.push_back(':');
        const std::string &t = types[i]->text;
        if (t.starts_with("void") && i + 1 != types.size()) {
          diag::emitf(diag::Severity::Error, "workbench", decl_range(types[i]),
                      "'void' is only a result type: a parameter has a value\n");
          return false;
        }
        sig.push_back(t.starts_with("float")    ? 'f'
                      : t.starts_with("string") ? 's'
                      : t.starts_with("bool")   ? 'b'
                      : t.starts_with("void")   ? 'v'
                                                : 'i');
      }
    }
    const bool pure = find_cst_sym(d, "prim_pure") != nullptr;
    // FO-22: IFA matches its own primitives by name, so one declared under
    // such a name would be IFA's: its transfer and C function never ran.
    for (const char *const *n = ::prim_names; *n; ++n) {
      if (id->text == *n) {
        diag::emitf(diag::Severity::Error, "workbench", decl_range(id),
                    "'%s' is the name of one of IFA's own primitives: a primitive declared under it would be "
                    "IFA's, not this one; choose another name (a macro can give it this one)\n",
                    id->text.c_str());
        return false;
      }
    }
    if (!register_guest_prim_stx(id->text, std::move(c_sym), body_stx, std::move(sig), pure)) {
      return false;
    }
    claim_program_name(id->text);
    ++stats_->decls_applied;
    return true;
  }

  // 3. hook <module_begin|datum|app|field|record> => <expr>;
  //    hook <analysis_datum|analysis_app|analysis_field|analysis_record> => <expr>;
  if (d->symbol == "decl_hook_head") {
    const parse::CstNode *id = find_cst_sym(d, "ident");
    if (!id || !body_stx) return false;
    static const std::set<std::string> kHookKinds = {
        "module_begin", "datum", "app", "field", "record",
        "analysis_datum", "analysis_app", "analysis_field", "analysis_record", "analysis_ident",
        "analysis_lambda"};
    if (!kHookKinds.count(id->text)) {
      diag::emitf(diag::Severity::Error, "workbench", decl_range(id),
                  "'%s' is not a kind of hook (module_begin, datum, app, field, record, "
                  "analysis_datum, analysis_app, analysis_field, analysis_record, analysis_ident, "
                  "analysis_lambda)\n",
                  id->text.c_str());
      return false;
    }
    if (!register_guest_hook_stx(id->text, body_stx)) return false;
    ++stats_->decls_applied;
    return true;
  }

  // 4. for_syntax <name> => <expr>;
  if (d->symbol == "decl_for_syntax_head") {
    if (in_syntax_ext_) {
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "'for_syntax' is not supported inside syntax_ext\n");
      return false;
    }
    const parse::CstNode *id = find_cst_sym(d, "ident");
    if (!id || !body_stx) return false;
    for_syntax_defs_.emplace_back(id->text, body_stx);
    ++stats_->decls_applied;
    return true;
  }

  // 4b. import_syntax "path"; | import_syntax name;
  if (d->symbol == "decl_import_syntax") {
    if (in_syntax_ext_) {
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{},
                  "'import_syntax' is not supported inside syntax_ext\n");
      return false;
    }
    std::string spec;
    if (const parse::CstNode *s = find_cst_sym(d, "str")) {
      if (!unquote_cst_str(s->text, spec)) return false;
    } else if (const parse::CstNode *id = find_cst_sym(d, "ident")) {
      spec = id->text.str();
    } else {
      return false;
    }
    if (!load_syntax_module(spec)) return false;
    ++stats_->decls_applied;
    return true;
  }

  // 5. syntax_rule [form] <name>(<slots...>) => <template> | "<template>";
  if (d->symbol == "decl_syntax_rule" || d->symbol == "decl_syntax_rule_head") {
    bool is_form = false;
    for (const parse::CstNode *c : d->children) {
      if (c && c->text == "form") is_form = true;
    }
    const parse::CstNode *id = find_cst_sym(d, "ident");
    if (!id) return false;
    std::string tmpl;
    if (d->symbol == "decl_syntax_rule_head") {
      if (raw_tmpl.empty()) return false;
      tmpl = std::string(raw_tmpl);
    } else {
      const parse::CstNode *s = find_cst_sym(d, "str");
      if (!s || !unquote_cst_str(s->text, tmpl)) return false;
    }

    std::vector<std::pair<std::string, std::string>> slots;
    bool trailing_variadic = false;
    if (const parse::CstNode *sl = find_cst_sym(d, "slot_list")) {
      std::string_view slot_list = trim_ws(sl->text);
      while (!slot_list.empty()) {
        slot_list = trim_ws(slot_list);
        if (slot_list.empty()) break;
        if (slot_list.front() == ',') {
          slot_list.remove_prefix(1);
          continue;
        }
        if (trailing_variadic) return false;  // variadic slot must be last
        if (slot_list.front() == '_') {
          slots.emplace_back("", "");
          slot_list.remove_prefix(1);
          continue;
        }
        if (slot_list.front() == '$') {
          slot_list.remove_prefix(1);
          std::string vname;
          if (!parse_ident(slot_list, vname)) return false;
          std::string sclass;
          if (!slot_list.empty() && slot_list.front() == ':') {
            slot_list.remove_prefix(1);
            if (!parse_ident(slot_list, sclass)) return false;
          }
          if (slot_list.starts_with("...")) {
            slot_list.remove_prefix(3);
            trailing_variadic = true;
          }
          slots.emplace_back(std::move(vname), std::move(sclass));
          continue;
        }
        return false;
      }
    }
    if (!register_syntax_rule(is_form, id->text, std::move(slots), std::move(tmpl),
                              trailing_variadic)) {
      return false;
    }
    if (!is_form) claim_program_name(id->text);
    ++stats_->decls_applied;
    return true;
  }

  // 5b. syntax_ext <name> { <decls...> };
  if (d->symbol == "decl_syntax_ext") {
    const parse::CstNode *id = find_cst_sym(d, "ident");
    if (!id) return false;
    const parse::CstNode *nt = find_cst_sym(d, "nested_text");
    // Guest macros declared in the extension capture its Workbench (`this`),
    // and copies of them run wherever the extension is used: it must outlive
    // this declaration, as an imported module's does (`ImportedModule::owner`).
    std::shared_ptr<Workbench> ext_owner(new Workbench(*this, /*share_cache=*/true));
    Workbench &ext_wb = *ext_owner;
    ext_wb.defining_module_ = defining_module_;
    SyntaxExtDelta delta;
    ext_wb.recording_ext_syntax_stage_ = &delta.syntax_stage_delta;
    delta.owner = ext_owner;
    ext_wb.recording_gram_ops_ = &delta.gram_ops;
    ext_wb.in_syntax_ext_ = true;
    delta.unscoped = decl_scope_ == 0;
    ext_wb.recording_ext_macros_ = &delta.macro_regs;
    if (nt && !nt->text.empty()) {
      std::string cleaned = strip_comments(nt->text);
      std::string_view rest = trim_ws(cleaned);
      while (!rest.empty()) {
        size_t consumed = 0;
        if (!ext_wb.parse_and_apply_decl_prefix(rest, &consumed) || consumed == 0) {
          std::string snip = single_line_snippet(rest, 60);
          diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "invalid declaration in syntax_ext '%s' near '%s'\n",
                       id->text.c_str(), snip.c_str());
          return false;
        }
        rest = trim_ws(rest.substr(consumed));
      }
    }
    ext_wb.recording_gram_ops_ = nullptr;
    ext_wb.in_syntax_ext_ = false;
    ext_wb.recording_ext_macros_ = nullptr;
    ext_wb.recording_ext_syntax_stage_ = nullptr;
    if (!ext_wb.compiled_grammar()) return false;
    syntax_exts_[id->text] = std::move(delta);
    claim_program_name(id->text);
    ++stats_->decls_applied;
    return true;
  }

  // 5c. check [core|call] <target> => <expr>;
  if (d->symbol == "decl_check_head") {
    if (in_syntax_ext_) {
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "'check' is not supported inside syntax_ext\n");
      return false;
    }
    CheckKind kind = CheckKind::Any;
    for (const parse::CstNode *c : d->children) {
      if (c && c->text == "core") kind = CheckKind::Core;
      if (c && c->text == "call") kind = CheckKind::Call;
    }
    const parse::CstNode *id = find_cst_sym(d, "ident");
    if (!id || !body_stx) return false;
    // `check program => e;` (a function of that name: `check call program`).
    if (kind == CheckKind::Any && id->text == "program") kind = CheckKind::Program;
    if (kind == CheckKind::Any && id->text == "output") kind = CheckKind::Output;
    if (kind == CheckKind::Core && !parse::is_core_form_name(id->text)) {
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "unknown core form '%s' in 'check core' declaration\n",
                   id->text.c_str());
      return false;
    }
    std::vector<const parse::CstNode *> strs;
    collect_cst_sym(d, "sstr", strs);
    std::vector<std::string> ops;
    for (const parse::CstNode *o : strs) {
      std::string_view q = trim_ws(o->text);
      if (q.size() >= 2 && q.front() == '\'' && q.back() == '\'') ops.emplace_back(q.substr(1, q.size() - 2));
    }
    if (!ops.empty() && id->text != "binop") {
      diag::emitf(diag::Severity::Error, "workbench", decl_range(d),
                  "only 'check core binop' takes operators, not '%s'\n", id->text.c_str());
      return false;
    }
    if (!register_static_check_stx(id->text, body_stx, kind, std::move(ops))) return false;
    ++stats_->decls_applied;
    return true;
  }

  // 5d. export <item>, ...;
  if (d->symbol == "decl_export") {
    std::vector<const parse::CstNode *> items;
    collect_cst_sym(d, "export_item", items);
    for (const parse::CstNode *it : items) {
      if (it->text == "grammar") {
        module_export_grammar_ = true;
      } else {
        module_exports_.insert(it->text);
      }
    }
    ++stats_->decls_applied;
    return true;
  }

  if (d->symbol == "decl_allow") {
    if (!apply_allow(d)) return false;
    ++stats_->decls_applied;
    return true;
  }

  // Step 18 M1: `separate written objects;` asks IFA to keep the written
  // objects of each of this language's types apart from the unwritten ones
  // (docs/STEP18_CONCURRENCY.md, W2). Languages built on this one inherit it.
  if (d->symbol == "decl_separate") {
    if (loading_lang_depth_ == 0) {
      diag::emitf(diag::Severity::Error, "workbench", decl_range(d),
                  "'separate written objects' is a .lang declaration\n");
      return false;
    }
    prims_.set_separate_written(true);
    ++stats_->decls_applied;
    return true;
  }

  // Step 18 M3: `separate objects of T, ... by site;` asks IFA to keep the
  // objects of each named type (a variant) made at different places apart,
  // for a language that names an object by where it is made (Own's cells).
  if (d->symbol == "decl_separate_sites") {
    if (loading_lang_depth_ == 0) {
      diag::emitf(diag::Severity::Error, "workbench", decl_range(d),
                  "'separate objects ... by site' is a .lang declaration\n");
      return false;
    }
    std::vector<const parse::CstNode *> items;
    collect_cst_sym(d, "separate_site_type", items);
    for (const parse::CstNode *item : items) prims_.add_separate_sites(std::string(trim_ws(item->text)));
    ++stats_->decls_applied;
    return true;
  }

  // FT-38: `assume loops terminate;` lets the analysis and LLVM remove a
  // loop with no effect that is used, as C and C++ allow; without it such a
  // loop is kept, and one that never ends hangs. Languages built on this
  // one inherit it.
  if (d->symbol == "decl_assume_loops") {
    if (loading_lang_depth_ == 0) {
      diag::emitf(diag::Severity::Error, "workbench", decl_range(d),
                  "'assume loops terminate' is a .lang declaration\n");
      return false;
    }
    prims_.set_assume_loops_terminate(true);
    ++stats_->decls_applied;
    return true;
  }

  // Step 19: `no collector;` has the language's programs allocate with
  // calloc and free with free (docs/STEP19_NO_COLLECTOR.md). Languages
  // built on this one inherit it.
  if (d->symbol == "decl_no_collector") {
    if (loading_lang_depth_ == 0) {
      diag::emitf(diag::Severity::Error, "workbench", decl_range(d),
                  "'no collector' is a .lang declaration\n");
      return false;
    }
    prims_.set_no_collector(true);
    ++stats_->decls_applied;
    return true;
  }

  if (d->symbol == "decl_provide") {
    if (!apply_provide(d)) return false;
    ++stats_->decls_applied;
    return true;
  }

  // use primitive <name> as <alias>;  /  use primitive prefix <p>;
  if (d->symbol == "decl_use_primitive") {
    if (loading_lang_depth_ == 0) {
      diag::emitf(diag::Severity::Error, "workbench", decl_range(d),
                  "'use primitive' is a .lang declaration\n");
      return false;
    }
    std::vector<const parse::CstNode *> ids;
    collect_cst_sym(d, "ident", ids);
    bool is_prefix = false;
    for (const parse::CstNode *c : d->children) {
      if (c && c->text == "prefix") is_prefix = true;
    }
    if (is_prefix && ids.size() == 1) {
      prims_.add_language_prefix(ids[0]->text);
    } else if (!is_prefix && ids.size() == 2) {
      std::string target(prims_.canonical(ids[0]->text));
      if (!prims_.has(target) && target != "__wb_is_variant" && target != "__wb_variant_field" &&
          target != "__wb_closure_capture" && target != "__wb_variable_box") {
        diag::emitf(diag::Severity::Error, "workbench", decl_range(ids[0]),
                    "'%s' is not a workbench primitive\n", ids[0]->text.c_str());
        return false;
      }
      prims_.add_language_alias(ids[1]->text, target);
    } else {
      return false;
    }
    ++stats_->decls_applied;
    return true;
  }

  // 5e. type <Name> = <Variant> [(<fields...>)] | ...;
  if (d->symbol == "decl_type") {
    const parse::CstNode *type_id = find_cst_sym(d, "ident");
    if (!type_id) return false;
    ifa_bridge::AdtDef adt;
    adt.name = type_id->text;
    // A type a `.lang` declares belongs to the `.lang`: a module in that
    // language that imports another must not take it for its own (an empty
    // origin means "declared in the module being evaluated").
    if (loading_lang_depth_ > 0 && defining_module_) adt.origin_module = *defining_module_;
    std::vector<const parse::CstNode *> vnodes;
    collect_cst_sym(d, "type_variant", vnodes);
    if (vnodes.empty()) return false;
    std::unordered_set<std::string> seen_variants;
    for (const parse::CstNode *vn : vnodes) {
      if (vn->children.empty()) return false;
      ifa_bridge::AdtVariant var;
      var.type_name = adt.name;
      var.name = vn->children[0]->text;
      {
        diag::SourceRange r = decl_range(vn->children[0]);
        var.file = r.file;
        var.line = r.line;
        var.col = r.col;
      }
      if (!seen_variants.insert(var.name).second) {
        diag::emitf(diag::Severity::Error, "adt", decl_range(vn->children[0]), "duplicate variant '%s' in type '%s'\n", var.name.c_str(),
                     adt.name.c_str());
        return false;
      }
      // A constructor of an imported type of this name is not this type's.
      const ifa_bridge::AdtDef *same_name = prims_.find_adt(adt.name);
      bool redeclares = same_name && same_name->origin_module == adt.origin_module;
      if (const auto *prev = prims_.find_variant(var.name);
          prev && (prev->type_name != adt.name || !redeclares)) {
        const ifa_bridge::AdtDef *owner = prims_.find_adt(prev->type_name);
        std::string where = owner && !owner->origin_module.empty()
                                ? " of module '" + std::filesystem::path(owner->origin_module).filename().string() + "'"
                                : std::string();
        diag::emitf(diag::Severity::Error, "adt", decl_range(vn->children[0]), "variant '%s' is already defined by type '%s'%s\n", var.name.c_str(),
                     owner ? owner->unqualified_name().c_str() : prev->type_name.c_str(), where.c_str());
        return false;
      }
      if (const parse::CstNode *tf = find_cst_sym(vn, "type_fields")) {
        std::vector<const parse::CstNode *> fids;
        collect_cst_sym(tf, "ident", fids);
        std::unordered_set<std::string> seen_fields;
        for (const parse::CstNode *fid : fids) {
          if (fid->text == "_tag") {
            diag::emitf(diag::Severity::Error, "adt", decl_range(fid),
                         "'_tag' cannot be a field of variant '%s': it is reserved "
                         "for the variant of ADT values\n", var.name.c_str());
            return false;
          }
          if (!seen_fields.insert(fid->text).second) {
            diag::emitf(diag::Severity::Error, "adt", decl_range(fid), "duplicate field '%s' in variant '%s'\n", fid->text.c_str(), var.name.c_str());
            return false;
          }
          var.fields.push_back(fid->text);
        }
      }
      adt.variants.push_back(std::move(var));
    }
    std::vector<std::string> ctors;
    for (const ifa_bridge::AdtVariant &v : adt.variants) ctors.push_back(v.name);
    prims_.register_adt(std::move(adt));
    for (const std::string &c : ctors) claim_program_name(c);
    ++stats_->decls_applied;
    return true;
  }

  // 6. [analysis_stage_][form_]macro <name> => <expr>;
  if (d->symbol == "decl_macro_head") {
    const parse::CstNode *kw = find_cst_sym(d, "macro_kw");
    const parse::CstNode *id = find_cst_sym(d, "ident");
    if (!kw || !id || !body_stx) return false;
    if (in_syntax_ext_ && (kw->text == "analysis_macro" || kw->text == "analysis_form_macro")) {
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "'%s' is not supported inside syntax_ext\n", kw->text.c_str());
      return false;
    }
    bool ok = false;
    if (kw->text == "macro") {
      ok = register_guest_macro_stx(syntax_stage_, false, false, id->text, body_stx);
    } else if (kw->text == "form_macro") {
      ok = register_guest_macro_stx(syntax_stage_, true, false, id->text, body_stx);
    } else if (kw->text == "analysis_macro") {
      ok = register_guest_macro_stx(analysis_stage_, false, true, id->text, body_stx);
    } else if (kw->text == "analysis_form_macro") {
      ok = register_guest_macro_stx(analysis_stage_, true, true, id->text, body_stx);
    }
    if (!ok) return false;
    if (kw->text == "macro" || kw->text == "analysis_macro") claim_program_name(id->text);
    ++stats_->decls_applied;
    return true;
  }

  return false;
}

bool Workbench::apply_decl(std::string_view decl_src, bool *out_has_trailing) {
  if (out_has_trailing) *out_has_trailing = false;
  std::string_view sv = trim_ws(decl_src);
  if (sv.empty()) return false;
  std::string with_semi(sv);
  if (with_semi.back() != ';') with_semi.push_back(';');
  // With a language loaded, a declaration applied from outside it (`--repl`,
  // an embedder) is program code: only what the language allows (§3).
  if (loading_lang_depth_ == 0 && !program_may_declare(with_semi)) {
    std::string kind = declaration_kind(with_semi);
    std::string lang = iface_.language.empty() ? "this language's" : iface_.language;
    diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{},
                "'%s' declarations are not available in %s programs\n",
                kind.empty() ? "this" : kind.c_str(), lang.c_str());
    return false;
  }
  size_t consumed = 0;
  return parse_and_apply_decl_prefix(with_semi, &consumed, 1, 0, /*require_full=*/true,
                                     out_has_trailing);
}

void Workbench::init_default_minilang() {
  using namespace ifa_bridge;
  using namespace macro;
  using namespace syntax;

  // Core minilang grammar with declarative `CoreRuleMeta` role annotations.
  using parse::CoreFormKind;
  using parse::CoreRuleMeta;
  const CoreRuleMeta kBinOp{.kind = CoreFormKind::BinOp, .rhs = 2, .lhs = 0, .op = 1};

  grammar_def_.add_rule("expr", "'let' \"[a-zA-Z_][a-zA-Z0-9_]*\" '=' expr 'in' expr", "$right 0",
                        CoreRuleMeta{.kind = CoreFormKind::Let, .bind = 1, .rhs = 3, .body = 5});
  grammar_def_.add_rule("expr", "'rec' \"[a-zA-Z_][a-zA-Z0-9_]*\" '=' expr 'in' expr", "$right 0",
                        CoreRuleMeta{.kind = CoreFormKind::LetRec, .bind = 1, .rhs = 3, .body = 5});
  grammar_def_.add_rule("expr", "'if' expr 'then' expr 'else' expr", "$right 0",
                        CoreRuleMeta{.kind = CoreFormKind::If, .test = 1, .then_b = 3, .else_b = 5});
  grammar_def_.add_rule("expr", "'while' expr 'do' expr", "$right 0",
                        CoreRuleMeta{.kind = CoreFormKind::While, .body = 3, .test = 1});
  grammar_def_.add_rule("expr", R"d("[a-zA-Z_][a-zA-Z0-9_]*" '=' expr)d", "$right 0",
                        CoreRuleMeta{.kind = CoreFormKind::Assign, .rhs = 2, .lhs = 0});
  grammar_def_.add_rule("expr", R"d(field_lhs '.' "[a-zA-Z_][a-zA-Z0-9_]*" '=' expr)d", "$right 0",
                        CoreRuleMeta{.kind = CoreFormKind::SetField, .rhs = 4, .obj = 0, .field = 2});
  grammar_def_.add_rule("field_lhs", "\"[a-zA-Z_][a-zA-Z0-9_]*\"", {},
                        CoreRuleMeta{.kind = CoreFormKind::Ident});
  grammar_def_.add_rule("field_lhs", "'(' expr ')'", {},
                        CoreRuleMeta{.kind = CoreFormKind::Paren, .inner = 1});
  grammar_def_.add_rule("field_lhs", R"d(field_lhs '.' "[a-zA-Z_][a-zA-Z0-9_]*")d", {},
                        CoreRuleMeta{.kind = CoreFormKind::Field, .obj = 0, .field = 2});
  grammar_def_.add_rule("field_lhs", "field_lhs '(' args ')'", {},
                        CoreRuleMeta{.kind = CoreFormKind::App, .fn = 0, .args = 2});
  grammar_def_.add_rule("field_lhs", "field_lhs '(' ')'", {},
                        CoreRuleMeta{.kind = CoreFormKind::App, .fn = 0});
  grammar_def_.add_rule("expr", "'fn' '(' params? ')' '=>' expr", "$right 0",
                        CoreRuleMeta{.kind = CoreFormKind::Lambda, .bind = 2, .body = 5});
  grammar_def_.add_rule("expr", "'using' 'syntax' \"[a-zA-Z_][a-zA-Z0-9_]*\" 'in' raw_block",
                        "$right 0",
                        CoreRuleMeta{.kind = CoreFormKind::UsingSyntax, .bind = 2, .body = 4});
  grammar_def_.add_rule("raw_block", "'{' raw_text? '}'");
  grammar_def_.add_rule("raw_text", "raw_atom+");
  grammar_def_.add_rule("raw_atom", "'{' raw_text? '}'");
  grammar_def_.add_rule("raw_atom", "'(' raw_text? ')'");
  grammar_def_.add_rule("raw_atom", R"d("\"([^\"\\]|\\[^])*\"")d");
  grammar_def_.add_rule("raw_atom", "\"[^(){}\\\"]+\"");
  // `a || b` and `a && b` (FO-5): below `==`; the lowering evaluates `b`
  // only when `a` doesn't decide.
  grammar_def_.add_rule("expr", "expr '||' expr", "$left 1", kBinOp);
  grammar_def_.add_rule("expr", "expr '&&' expr", "$left 2", kBinOp);
  grammar_def_.add_rule("expr", "expr '==' expr", "$left 3", kBinOp);
  grammar_def_.add_rule("expr", "expr '!=' expr", "$left 3", kBinOp);
  grammar_def_.add_rule("expr", "expr '<' expr", "$left 4", kBinOp);
  grammar_def_.add_rule("expr", "expr '<=' expr", "$left 4", kBinOp);
  grammar_def_.add_rule("expr", "expr '>' expr", "$left 4", kBinOp);
  grammar_def_.add_rule("expr", "expr '>=' expr", "$left 4", kBinOp);
  grammar_def_.add_rule("expr", "expr '+' expr", "$left 5", kBinOp);
  grammar_def_.add_rule("expr", "expr '-' expr", "$left 5", kBinOp);
  grammar_def_.add_rule("expr", "expr '*' expr", "$left 6", kBinOp);
  grammar_def_.add_rule("expr", "expr '/' expr", "$left 6", kBinOp);
  grammar_def_.add_rule("expr", "expr '.' \"[a-zA-Z_][a-zA-Z0-9_]*\"", "$left 7",
                        CoreRuleMeta{.kind = CoreFormKind::Field, .obj = 0, .field = 2});
  grammar_def_.add_rule("expr", "'{' fields '}'", {},
                        CoreRuleMeta{.kind = CoreFormKind::Record, .fields = 1});
  grammar_def_.add_rule("expr", "'{' stmts '}'", {},
                        CoreRuleMeta{.kind = CoreFormKind::Seq, .inner = 1});
  grammar_def_.add_rule("expr", "expr '(' args ')'", "$left 7",
                        CoreRuleMeta{.kind = CoreFormKind::App, .fn = 0, .args = 2});
  grammar_def_.add_rule("expr", "expr '(' ')'", "$left 7",
                        CoreRuleMeta{.kind = CoreFormKind::App, .fn = 0});
  grammar_def_.add_rule("expr", "'(' expr ')'", {},
                        CoreRuleMeta{.kind = CoreFormKind::Paren, .inner = 1});
  grammar_def_.add_rule("expr", R"d("\"([^\"\\]|\\[^])*\"")d", {},
                        CoreRuleMeta{.kind = CoreFormKind::String});
  grammar_def_.add_rule("expr", "\"[0-9]+\"", {}, CoreRuleMeta{.kind = CoreFormKind::Datum});
  // float64 literals (Step 16, M0): `1.5`, `2.5e-1`, `1e3`. A digit is
  // required on both sides of `.`, so `p.x` and `1.` keep their meaning.
  grammar_def_.add_rule("expr", "\"[0-9]+\\.[0-9]+([eE][\\-+]?[0-9]+)?|[0-9]+[eE][\\-+]?[0-9]+\"", {},
                        CoreRuleMeta{.kind = CoreFormKind::Datum});
  grammar_def_.add_rule("expr", "\"[a-zA-Z_][a-zA-Z0-9_]*\"", {},
                        CoreRuleMeta{.kind = CoreFormKind::Ident});
  grammar_def_.add_rule("args", "expr (',' expr)*");
  grammar_def_.add_rule("params", "\"[a-zA-Z_][a-zA-Z0-9_]*\" (',' \"[a-zA-Z_][a-zA-Z0-9_]*\")*");
  grammar_def_.add_rule("fields", "field_init (',' field_init)*");
  grammar_def_.add_rule("field_init", "\"[a-zA-Z_][a-zA-Z0-9_]*\" ':' expr");
  grammar_def_.add_rule("stmts", "stmt (';' stmt)*");
  grammar_def_.add_rule("stmt", "'def' \"[a-zA-Z_][a-zA-Z0-9_]*\" '=' expr", "$right 0",
                        CoreRuleMeta{.kind = CoreFormKind::Define, .bind = 1, .rhs = 3});
  grammar_def_.add_rule("stmt", "expr", {},
                        CoreRuleMeta{.kind = CoreFormKind::PassThrough, .inner = 0});

  // Composable syntax extensions: `unless`, anaphoric `aif`, lists, and `match`.
  parse::GrammarDef ext;
  ext.add_rule("expr", "unless_expr", {},
               CoreRuleMeta{.kind = CoreFormKind::PassThrough, .inner = 0});
  ext.add_rule("expr", "aif_expr", {}, CoreRuleMeta{.kind = CoreFormKind::PassThrough, .inner = 0});
  ext.add_rule("expr", "list_lit", {}, CoreRuleMeta{.kind = CoreFormKind::PassThrough, .inner = 0});
  ext.add_rule("expr", "match_expr", {},
               CoreRuleMeta{.kind = CoreFormKind::PassThrough, .inner = 0});
  ext.add_rule("expr", "quasiquote_expr", {},
               CoreRuleMeta{.kind = CoreFormKind::PassThrough, .inner = 0});
  ext.add_rule("unless_expr", "'unless' expr 'then' expr 'else' expr", "$right 0");
  ext.add_rule("aif_expr", "'aif' expr 'then' expr 'else' expr", "$right 0");
  ext.add_rule("list_lit", "'[' list_elems? ']'");
  ext.add_rule("list_elems", "expr (',' expr)*");
  ext.add_rule("match_expr", "'match' expr '{' match_arms '}'");
  ext.add_rule("match_arms", "match_arm (',' match_arm)*");
  ext.add_rule("match_arm", "match_pat '=>' expr", "$right 0");
  ext.add_rule("match_pat", "\"\\-?[0-9]+\"");
  // (A float is no pattern: the rule is there to say so.)
  ext.add_rule("match_pat", "\"\\-?([0-9]+\\.[0-9]+([eE][\\-+]?[0-9]+)?|[0-9]+[eE][\\-+]?[0-9]+)\"");
  ext.add_rule("match_pat", R"d("\"([^\"\\]|\\[^])*\"")d");
  ext.add_rule("match_pat", "'[' ']'");
  ext.add_rule("match_pat", "'[' pat_args ']'");
  ext.add_rule("match_pat", "'[' pat_args '|' match_pat ']'");
  ext.add_rule("match_pat", "'{' pat_fields '}'");
  ext.add_rule("match_pat", R"d("[a-zA-Z_][a-zA-Z0-9_]*" '(' pat_args ')')d");
  ext.add_rule("match_pat", R"d("[a-zA-Z_][a-zA-Z0-9_]*" '(' ')')d");
  ext.add_rule("match_pat", "\"[a-zA-Z_][a-zA-Z0-9_]*\"");
  ext.add_rule("pat_args", "match_pat (',' match_pat)*");
  ext.add_rule("pat_fields", "pat_field (',' pat_field)*");
  ext.add_rule("pat_field", "\"[a-zA-Z_][a-zA-Z0-9_]*\" (':' match_pat)?");
  ext.add_rule("quasiquote_expr", "'`' '[' \"[a-zA-Z_][a-zA-Z0-9_]*\" '|' qq_body ']'");
  ext.add_rule("qq_body", "qq_atom+");
  ext.add_rule("qq_atom", "'[' qq_body? ']'");
  ext.add_rule("qq_atom", "'(' qq_body? ')'");
  ext.add_rule("qq_atom", "'{' qq_body? '}'");
  ext.add_rule("qq_atom", R"d("\"([^\"\\]|\\[^])*\"")d");
  ext.add_rule("qq_atom", R"d("[^\[\](){}\"]+")d");
  grammar_def_.extend(ext);

  // Minilang-specific syntax macros (can also be defined in `prelude.lang`).
  // `is_empty(l)`: `is_nil`'s test as a bool, for `if` and `&&` (FO-5).
  syntax_stage_.register_call_macro("is_empty", [](SyntaxObj *call, MacroContext &ctx) -> SyntaxObj * {
    if (call->children.size() < 3) return nullptr;
    auto args = MacroExpander::collect_call_args(call->children[2]);
    if (args.size() != 1) return nullptr;
    return ctx.parse_template("expr", "is_nil(__l__) == 1", {{"__l__", args[0]}});
  });
  syntax_stage_.register_call_macro("with_tmp", [](SyntaxObj *call, MacroContext &ctx) -> SyntaxObj * {
    auto args = MacroExpander::collect_call_args(call->children[2]);
    if (args.size() != 2) return nullptr;
    return ctx.parse_template("expr", "let tmp = __val__ in tmp + __body__",
                              {{"__val__", args[0]}, {"__body__", args[1]}});
  });

  syntax_stage_.register_form_macro("unless_expr", [](SyntaxObj *form, MacroContext &ctx) -> SyntaxObj * {
    if (form->children.size() != 6) return nullptr;
    return ctx.parse_template("expr", "if __c__ then __e__ else __t__",
                              {{"__c__", form->children[1]},
                               {"__t__", form->children[3]},
                               {"__e__", form->children[5]}});
  });

  syntax_stage_.register_form_macro("aif_expr", [](SyntaxObj *form, MacroContext &ctx) -> SyntaxObj * {
    if (form->children.size() != 6) return nullptr;
    SyntaxObj *it_id = ctx.unhygienic_ident("it");
    return ctx.parse_template("expr", "let __it__ = __c__ in if __it__ != 0 then __t__ else __e__",
                              {{"__it__", it_id},
                               {"__c__", form->children[1]},
                               {"__t__", form->children[3]},
                               {"__e__", form->children[5]}});
  });

  syntax_stage_.register_form_macro("list_lit", [](SyntaxObj *form, MacroContext &ctx) -> SyntaxObj * {
    std::vector<SyntaxObj *> elems;
    if (form->children.size() >= 3) {
      elems = MacroExpander::collect_call_args(form->children[1]);
    }
    SyntaxObj *acc = ctx.parse_template("expr", "nil()");
    for (size_t i = elems.size(); i-- > 0;) {
      acc = ctx.parse_template("expr", "cons(__h__, __t__)",
                               {{"__h__", elems[i]}, {"__t__", acc}});
    }
    return acc;
  });

  syntax_stage_.register_form_macro("match_expr", [](SyntaxObj *form, MacroContext &ctx) -> SyntaxObj * {
    if (form->children.size() < 5) return nullptr;
    SyntaxObj *scrut = form->children[1];
    std::vector<SyntaxObj *> arms;
    std::function<void(SyntaxObj *)> gather_arms = [&](SyntaxObj *n) {
      if (!n) return;
      if (n->symbol == "match_arm") {
        arms.push_back(n);
        return;
      }
      for (SyntaxObj *c : n->children) gather_arms(c);
    };
    gather_arms(form->children[3]);
    if (arms.empty()) return nullptr;
    SyntaxObj *cur = ctx.parse_template("expr", "wb_match_fail()", {}, true);
    for (size_t i = arms.size(); i-- > 0;) {
      SyntaxObj *arm = arms[i];
      if (arm->children.size() < 3) return nullptr;
      MatchPattern pat;
      if (!pat.walk(arm->children[0], "__m__")) return nullptr;
      // One test for the whole pattern, then its names (Step 23): the arms
      // after it are needed in one place only, however deep it is.
      SyntaxObj *test = nullptr;
      for (const MatchPattern::Test &t : pat.tests) {
        SyntaxObj *one = ctx.parse_template("expr", t.text, {}, true);
        if (!one) return nullptr;
        if (t.at) {  // at the pattern
          one->located = true;
          one->line = t.at->line;
          one->col = t.at->col;
          one->end_line = t.at->end_line;
          one->end_col = t.at->end_col;
          one->scopes = t.at->scopes;
        }
        test = test ? ctx.parse_template("expr", "if __a__ then __b__ else false", {{"__a__", test}, {"__b__", one}}) : one;
      }
      SyntaxObj *body = arm->children[2];
      for (size_t b = pat.binds.size(); b-- > 0;) {
        body = ctx.parse_template("expr", "let __v__ = " + pat.binds[b].second + " in __b__",
                                  {{"__v__", pat.binds[b].first}, {"__b__", body}}, true);
      }
      cur = test ? ctx.parse_template("expr", "if __t__ then __b__ else __n__",
                                      {{"__t__", test}, {"__b__", body}, {"__n__", cur}})
                 : body;
    }
    return ctx.parse_template("expr", "let __m__ = __s__ in __body__",
                              {{"__s__", scrut}, {"__body__", cur}});
  });

  syntax_stage_.register_form_macro("quasiquote_expr", [](SyntaxObj *form, MacroContext &ctx) -> SyntaxObj * {
    if (form->children.size() < 6) return nullptr;
    const std::string &nt = form->children[2]->text;
    std::string_view raw = trim_ws(form->children[4]->text);

    static uint64_t qq_counter = 0;
    uint64_t batch_id = ++qq_counter;

    std::string tmpl;
    tmpl.reserve(raw.size());
    std::vector<std::pair<std::string, SyntaxObj *>> splices;

    size_t i = 0;
    while (i < raw.size()) {
      if (raw[i] == '"') {
        tmpl.push_back(raw[i++]);
        while (i < raw.size()) {
          tmpl.push_back(raw[i]);
          if (raw[i] == '\\' && i + 1 < raw.size()) {
            tmpl.push_back(raw[++i]);
          } else if (raw[i] == '"') {
            ++i;
            break;
          }
          ++i;
        }
        continue;
      }
      if (raw[i] == ',' && i + 1 < raw.size() && raw[i + 1] == '(') {
        size_t expr_start = i + 2;
        int depth = 1;
        size_t j = expr_start;
        while (j < raw.size() && depth > 0) {
          if (raw[j] == '"') {
            ++j;
            while (j < raw.size()) {
              if (raw[j] == '\\' && j + 1 < raw.size()) {
                j += 2;
              } else if (raw[j] == '"') {
                ++j;
                break;
              } else {
                ++j;
              }
            }
            continue;
          }
          if (raw[j] == '(') ++depth;
          else if (raw[j] == ')') --depth;
          ++j;
        }
        if (depth != 0) {
          diag::emitf(diag::Severity::Error, "workbench", syntax::range_of(form), "unclosed ',(' unquote in quasiquote\n");
          return nullptr;
        }
        std::string_view splice_src = trim_ws(raw.substr(expr_start, (j - 1) - expr_start));
        parse::CstNode *scst = ctx.grammar().parse(splice_src, "expr");
        if (!scst) {
          diag::emitf(diag::Severity::Error, "workbench", syntax::range_of(form), "invalid unquote expression '%.*s' in quasiquote\n", static_cast<int>(splice_src.size()),
                       splice_src.data());
          return nullptr;
        }
        SyntaxObj *sstx = SyntaxObj::from_cst(scst)->with_scopes(form->scopes);
        std::string ph =
            "__wb_qq_" + std::to_string(batch_id) + "_" + std::to_string(splices.size()) + "__";
        tmpl += ph;
        splices.emplace_back(std::move(ph), sstx);
        i = j;
        continue;
      }
      tmpl.push_back(raw[i++]);
    }

    // Compile-time grammar check against the active DynamicGrammar at non-terminal `nt`.
    if (!ctx.grammar().parse(tmpl, nt, /*quiet=*/true)) {
      diag::emitf(diag::Severity::Error, "workbench", syntax::range_of(form),
                   "quasiquote template does not parse as '%s': %s\n", nt.c_str(), tmpl.c_str());
      return nullptr;
    }

    auto escape_str = [](std::string_view s) {
      std::string out;
      out.reserve(s.size() + 2);
      out.push_back('"');
      for (char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        out.push_back(c);
      }
      out.push_back('"');
      return out;
    };

    std::string parse_call = "syntax_parse(" + escape_str(nt) + ", " + escape_str(tmpl) + ")";
    SyntaxObj *acc = ctx.parse_template("expr", parse_call);
    if (!acc) return nullptr;
    for (const auto &[ph, sstx] : splices) {
      std::string sp_call = "syntax_replace(__acc__, " + escape_str(ph) + ", __val__)";
      acc = ctx.parse_template("expr", sp_call, {{"__acc__", acc}, {"__val__", sstx}});
      if (!acc) return nullptr;
    }
    return acc;
  });
}


namespace {
// ADT variant classes are records named `Type::Variant` (or
// `module::Type::Variant`); nullary variants carry only the synthesized `_tag`.
bool is_adt_variant_class(Sym *c) {
  return c && c->type_kind == Type_RECORD && c->name && std::strstr(c->name, "::");
}
bool is_nullary_variant_class(Sym *c) {
  return is_adt_variant_class(c) && c->has.n == 1 && c->has[0] && c->has[0]->name &&
         std::strcmp(c->has[0]->name, "_tag") == 0;
}
std::string adt_type_of(Sym *c) {
  std::string_view n(c->name);
  return std::string(n.substr(0, n.rfind("::")));
}

// What an `==` operand can be, for the constructor-equality rule.
struct AdtEqShape {
  bool any_adt = false;      // some value is an ADT constructor
  bool all_adt = true;       // every value is a constructor of one ADT
  bool all_nullary = true;   // every value is a nullary constructor
  std::string type_name;
};
AdtEqShape adt_eq_shape(AVar *av) {
  AdtEqShape sh;
  for (CreationSet *cs : *av->out) {
    if (!cs || !cs->sym) continue;
    Sym *c = cs->sym;
    if (!is_adt_variant_class(c)) {
      sh.all_adt = false;
      sh.all_nullary = false;
      continue;
    }
    sh.any_adt = true;
    std::string t = adt_type_of(c);
    if (sh.type_name.empty()) {
      sh.type_name = t;
    } else if (sh.type_name != t) {
      sh.all_adt = false;
    }
    if (!is_nullary_variant_class(c)) sh.all_nullary = false;
  }
  if (!sh.any_adt) sh.all_adt = false;
  return sh;
}

// The variant classes a codegen-time type can hold, or {} if it is not an ADT.
std::vector<Sym *> adt_variant_members(Sym *ty) {
  std::vector<Sym *> out;
  if (!ty) return out;
  if (ty->type_kind == Type_SUM) {
    for (Sym *m : ty->has) {
      if (!is_adt_variant_class(m)) return {};
      out.push_back(m);
    }
  } else if (is_adt_variant_class(ty)) {
    out.push_back(ty);
  }
  return out;
}

// `v1 == v2` for ADT values where one side is only nullary constructors: true
// iff both are the same nullary variant. A side whose variant is statically
// known is decided at compile time; otherwise its classtag is tested.
llvm::Value *emit_adt_variant_eq(Var *v1, const std::vector<Sym *> &m1, Var *v2,
                                 const std::vector<Sym *> &m2) {
  llvm::Type *i1_ty = llvm::Type::getInt1Ty(*TheContext);
  auto all_nullary = [](const std::vector<Sym *> &ms) {
    for (Sym *m : ms) if (!is_nullary_variant_class(m)) return false;
    return true;
  };
  const std::vector<Sym *> &cands = all_nullary(m1) ? m1 : m2;
  llvm::Value *lv = nullptr, *rv = nullptr;
  auto is_variant = [&](Var *v, const std::vector<Sym *> &ms, llvm::Value *&val,
                        Sym *m) -> llvm::Value * {
    // By name, not Sym identity: every clone of a variant class is that variant,
    // and each is tested by its own classtag.
    std::vector<Sym *> hits;
    for (Sym *x : ms) {
      if (x == m || std::strcmp(x->name, m->name) == 0) hits.push_back(x);
    }
    if (hits.empty()) return llvm::ConstantInt::getFalse(i1_ty);
    if (hits.size() == ms.size()) return llvm::ConstantInt::getTrue(i1_ty);
    if (!val) val = llvm_emit_get_var(v);
    llvm::Value *any = llvm::ConstantInt::getFalse(i1_ty);
    for (Sym *x : hits) {
      llvm::Value *t = val ? llvm_emit_classtag_eq(x, val) : nullptr;
      if (t) any = Builder->CreateOr(any, t);
    }
    return any;
  };
  llvm::Value *res = llvm::ConstantInt::getFalse(i1_ty);
  for (Sym *m : cands) {
    llvm::Value *both = Builder->CreateAnd(is_variant(v1, m1, lv, m), is_variant(v2, m2, rv, m));
    res = Builder->CreateOr(res, both);
  }
  return res;
}
}  // namespace
namespace {

// Step 15: the workbench's primitives under full-word names (§5.4 of
// docs/STEP15_LANGUAGE_INTERFACE.md). The old names are retired: written in
// source they are unbound, and the error names the new one.
//
// - Meta: the compile-time API, registered under the new name; it still
//   calls its C entry point `_CG_<old>`.
// - Predicate: the new name returns `bool` (the C entry point returns int64).
// - RunTime: registered under the new name.
// - Internal: names the lowering emits or matches (`wb_eq`,
//   `__wb_is_variant`) keep their spelling, which resolves only in the
//   workbench's own templates (`kWorkbenchInternalScope`); source writes the
//   new name (`equal`).
enum class RenameKind { Meta, Predicate, RunTime, Internal };
struct Rename {
  const char *old_name;
  const char *new_name;
  RenameKind kind;
};
constexpr Rename kRenames[] = {
    {"stx_call", "syntax_form", RenameKind::Meta},
    {"stx_arg", "syntax_argument", RenameKind::Meta},
    {"stx_num_args", "syntax_argument_count", RenameKind::Meta},
    {"stx_child", "syntax_child", RenameKind::Meta},
    {"stx_num_children", "syntax_child_count", RenameKind::Meta},
    {"stx_children", "syntax_children", RenameKind::Meta},
    {"stx_children_named", "syntax_children_named", RenameKind::Meta},
    {"stx_text", "syntax_text", RenameKind::Meta},
    {"stx_text_eq", "syntax_text_is", RenameKind::Predicate},
    {"stx_symbol_eq", "syntax_production_is", RenameKind::Predicate},
    {"stx_is_core", "syntax_core_form_is", RenameKind::Predicate},
    {"stx_is_ident", "syntax_is_identifier", RenameKind::Predicate},
    {"stx_identifier_kind", "syntax_identifier_kind", RenameKind::Meta},
    {"stx_constructor_field_name", "syntax_constructor_field_name", RenameKind::Meta},
    {"stx_parse", "syntax_parse", RenameKind::Meta},
    {"stx_splice", "syntax_replace", RenameKind::Meta},
    {"stx_replace_marked", "syntax_replace_marked", RenameKind::Meta},
    {"stx_int", "syntax_int64", RenameKind::Meta},
    {"stx_float", "syntax_float64", RenameKind::Meta},
    {"stx_make_call", "syntax_call", RenameKind::Meta},
    {"stx_unhygienic_id", "syntax_unhygienic_identifier", RenameKind::Meta},
    {"stx_copy_loc", "syntax_copy_location", RenameKind::Meta},
    {"stx_describe", "syntax_describe", RenameKind::Meta},
    {"stx_error", "syntax_error", RenameKind::Meta},
    {"stx_error_note", "syntax_error_note", RenameKind::Meta},
    {"stx_note", "syntax_note", RenameKind::Meta},
    {"stx_warning", "syntax_warning", RenameKind::Meta},
    {"stx_core_child", "syntax_core_child", RenameKind::Meta},
    {"stx_location", "syntax_location", RenameKind::Meta},
    {"stx_set_prop", "syntax_set_property", RenameKind::Meta},
    {"stx_annotate", "syntax_annotate", RenameKind::Meta},
    {"stx_ident_like", "syntax_identifier_like", RenameKind::Meta},
    {"ct_set", "compile_time_set", RenameKind::Meta},
    {"ct_get", "compile_time_get", RenameKind::Meta},
    {"ct_separate_contents", "analysis_separate_contents", RenameKind::Meta},
    {"ct_set_syntax", "compile_time_set_syntax", RenameKind::Meta},
    {"ct_get_syntax", "compile_time_get_syntax", RenameKind::Meta},
    {"ct_getenv", "compile_time_environment", RenameKind::Meta},
    {"ct_set_str", "compile_time_set_string", RenameKind::Meta},
    {"ct_get_str", "compile_time_get_string", RenameKind::Meta},
    {"ct_has_str", "compile_time_has_string", RenameKind::Predicate},
    {"ct_map_new", "compile_time_map_new", RenameKind::Meta},
    {"ct_map_set", "compile_time_map_set", RenameKind::Meta},
    {"ct_map_get", "compile_time_map_get", RenameKind::Meta},
    {"ct_map_has", "compile_time_map_has", RenameKind::Predicate},
    {"ct_map_remove", "compile_time_map_remove", RenameKind::Predicate},
    {"ct_map_size", "compile_time_map_size", RenameKind::Meta},
    {"ct_map_set_str", "compile_time_map_set_string", RenameKind::Meta},
    {"ct_map_get_str", "compile_time_map_get_string", RenameKind::Meta},
    {"ct_map_keys", "compile_time_map_keys", RenameKind::Meta},
    {"ct_set_new", "compile_time_set_new", RenameKind::Meta},
    {"ct_set_add", "compile_time_set_add", RenameKind::Predicate},
    {"ct_set_has", "compile_time_set_has", RenameKind::Predicate},
    {"ct_set_remove", "compile_time_set_remove", RenameKind::Predicate},
    {"ct_set_size", "compile_time_set_size", RenameKind::Meta},
    {"ct_set_elements", "compile_time_set_elements", RenameKind::Meta},
    {"attr_emit_def", "analysis_emit_definition", RenameKind::Meta},
    {"attr_has_def", "analysis_has_definition", RenameKind::Predicate},
    {"stx_get_prop", "syntax_property", RenameKind::Meta},
    {"stx_has_prop", "syntax_has_property", RenameKind::Predicate},
    {"stx_local_expand", "syntax_expand", RenameKind::Meta},
    {"stx_has_same_scopes", "syntax_same_scopes", RenameKind::Predicate},
    {"stx_bound_id_eq", "syntax_bound_identifiers_equal", RenameKind::Predicate},
    {"stx_free_id_eq", "syntax_free_identifiers_equal", RenameKind::Predicate},
    {"attr_is_const_i64", "analysis_is_constant_int64", RenameKind::Predicate},
    {"attr_const_i64", "analysis_constant_int64", RenameKind::Meta},
    {"attr_is_type", "analysis_has_type", RenameKind::Predicate},
    {"attr_has_field", "analysis_has_field", RenameKind::Predicate},
    {"attr_is_monomorphic", "analysis_is_monomorphic", RenameKind::Predicate},
    {"attr_num_fields", "analysis_field_count", RenameKind::Meta},
    {"attr_field_name", "analysis_field_name", RenameKind::Meta},
    {"attr_contour_count", "analysis_contour_count", RenameKind::Meta},
    {"attr_contour_is_const_i64", "analysis_contour_is_constant_int64", RenameKind::Predicate},
    {"attr_contour_const_i64", "analysis_contour_constant_int64", RenameKind::Meta},
    {"attr_contour_num_fields", "analysis_contour_field_count", RenameKind::Meta},
    {"attr_call_target_count", "analysis_call_target_count", RenameKind::Meta},
    {"attr_call_target_is", "analysis_call_target_is", RenameKind::Predicate},
    {"attr_is_live", "analysis_is_live", RenameKind::Predicate},
    {"attr_is_pure", "analysis_is_pure", RenameKind::Predicate},
    {"attr_param_mode", "analysis_param_mode", RenameKind::Meta},
    {"attr_param_mode_reason", "analysis_param_mode_reason", RenameKind::Meta},
    {"attr_param_mode_site", "analysis_param_mode_site", RenameKind::Meta},
    {"attr_fn_param_count", "analysis_function_param_count", RenameKind::Meta},
    {"attr_fn_reached", "analysis_function_reached", RenameKind::Meta},
    {"attr_fn_capture_count", "analysis_function_capture_count", RenameKind::Meta},
    {"attr_result_borrow", "analysis_result_borrow", RenameKind::Meta},
    {"attr_fn_param_name", "analysis_function_param_name", RenameKind::Meta},
    {"attr_fn_param_mode", "analysis_function_param_mode", RenameKind::Meta},
    {"attr_fn_param_mode_reason", "analysis_function_param_mode_reason", RenameKind::Meta},
    {"attr_fn_param_mode_site", "analysis_function_param_mode_site", RenameKind::Meta},
    {"attr_is_unwritten", "analysis_is_unwritten", RenameKind::Predicate},
    {"attr_effect_count", "analysis_effect_count", RenameKind::Meta},
    {"attr_effect_group", "analysis_effect_group", RenameKind::Meta},
    {"attr_effect_type", "analysis_effect_type", RenameKind::Meta},
    {"attr_effect_fields", "analysis_effect_fields", RenameKind::Meta},
    {"attr_call_primitives", "analysis_call_primitives", RenameKind::Meta},
    {"attr_effect_writes", "analysis_effect_writes", RenameKind::Meta},
    {"attr_effect_site", "analysis_effect_site", RenameKind::Meta},
    {"attr_effect_made", "analysis_effect_made", RenameKind::Meta},
    {"attr_effect_via", "analysis_effect_via", RenameKind::Meta},
    {"attr_effects_meet", "analysis_effects_meet", RenameKind::Predicate},
    {"attr_effect_is_tagged", "analysis_effect_is_tagged", RenameKind::Predicate},
    {"attr_check_output", "analysis_check_output", RenameKind::Meta},
    {"attr_share_functions", "analysis_share_functions", RenameKind::Meta},
    {"attr_value_group_count", "analysis_value_group_count", RenameKind::Meta},
    {"attr_value_group", "analysis_value_group", RenameKind::Meta},
    {"attr_value_group_type", "analysis_value_group_type", RenameKind::Meta},
    {"attr_group_reaches", "analysis_group_reaches", RenameKind::Meta},
    {"attr_int_minimum", "analysis_int_minimum", RenameKind::Meta},
    {"attr_int_maximum", "analysis_int_maximum", RenameKind::Meta},
    {"attr_int_zero", "analysis_int_zero", RenameKind::Meta},
    {"attr_int_zero_call", "analysis_int_zero_call", RenameKind::Meta},
    {"attr_unwritten_site", "analysis_unwritten_site", RenameKind::Meta},
    {"attr_unwritten_call", "analysis_unwritten_call", RenameKind::Meta},
    {"attr_unwritten_reason", "analysis_unwritten_reason", RenameKind::Meta},
    {"attr_type_count", "analysis_type_count", RenameKind::Meta},
    {"attr_type_name", "analysis_type_name", RenameKind::Meta},
    {"attr_type_field_count", "analysis_type_field_count", RenameKind::Meta},
    {"attr_record_field_count", "analysis_record_field_count", RenameKind::Meta},
    {"attr_record_field_type_count", "analysis_record_field_type_count", RenameKind::Meta},
    {"attr_record_field_is_unwritten", "analysis_record_field_is_unwritten", RenameKind::Predicate},
    {"attr_record_field_type_name", "analysis_record_field_type_name", RenameKind::Meta},
    {"attr_record_field_name", "analysis_record_field_name", RenameKind::Meta},
    {"attr_closure_capture_count", "analysis_closure_capture_count", RenameKind::Meta},
    {"attr_fn_id", "analysis_function_id", RenameKind::Meta},
    {"attr_closure_capture_type_count", "analysis_closure_capture_type_count", RenameKind::Meta},
    {"attr_closure_fn_id", "analysis_closure_function_id", RenameKind::Meta},
    {"attr_closure_capture_type_name", "analysis_closure_capture_type_name", RenameKind::Meta},
    {"attr_closure_capture_mode", "analysis_closure_capture_mode", RenameKind::Meta},
    {"attr_closure_type_name", "analysis_closure_type_name", RenameKind::Meta},
    {"attr_is_const_bool", "analysis_is_constant_bool", RenameKind::Predicate},
    {"attr_const_bool", "analysis_constant_bool", RenameKind::Predicate},
    {"fa_arg_is_const_bool", "transfer_argument_is_constant_bool", RenameKind::Predicate},
    {"fa_arg_const_bool", "transfer_argument_constant_bool", RenameKind::Predicate},
    {"fa_emit_const_bool", "transfer_result_constant_bool", RenameKind::Meta},
    {"fa_emit_bool", "transfer_result_bool", RenameKind::Meta},
    {"attr_is_const_f64", "analysis_is_constant_float64", RenameKind::Predicate},
    {"attr_const_f64", "analysis_constant_float64", RenameKind::Meta},
    {"attr_contour_is_const_f64", "analysis_contour_is_constant_float64", RenameKind::Predicate},
    {"attr_contour_const_f64", "analysis_contour_constant_float64", RenameKind::Meta},
    {"fa_num_args", "transfer_argument_count", RenameKind::Meta},
    {"fa_arg_is_const_i64", "transfer_argument_is_constant_int64", RenameKind::Predicate},
    {"fa_arg_const_i64", "transfer_argument_constant_int64", RenameKind::Meta},
    {"fa_emit_const_i64", "transfer_result_constant_int64", RenameKind::Meta},
    {"fa_emit_i64", "transfer_result_int64", RenameKind::Meta},
    {"fa_arg_is_const_f64", "transfer_argument_is_constant_float64", RenameKind::Predicate},
    {"fa_arg_const_f64", "transfer_argument_constant_float64", RenameKind::Meta},
    {"fa_emit_const_f64", "transfer_result_constant_float64", RenameKind::Meta},
    {"fa_emit_f64", "transfer_result_float64", RenameKind::Meta},
    {"fa_emit_arg", "transfer_result_argument", RenameKind::Meta},
    {"fa_emit_copy", "transfer_result_copy", RenameKind::Meta},
    {"fa_keeps", "transfer_keeps", RenameKind::Meta},
    {"fa_keeps_as", "transfer_keeps_as", RenameKind::Meta},
    {"fa_emit_lends", "transfer_result_lends", RenameKind::Meta},
    {"attr_field_is_const_i64", "analysis_field_is_constant_int64", RenameKind::Meta},
    {"attr_is_final_round", "analysis_is_final_round", RenameKind::Meta},
    {"attr_field_const_i64", "analysis_field_constant_int64", RenameKind::Meta},
    {"fa_arg_is_known", "transfer_argument_is_known", RenameKind::Meta},
    {"fa_arg_has_field", "transfer_argument_has_field", RenameKind::Meta},
    {"fa_emit_operator", "transfer_result_operator", RenameKind::Meta},
    {"fa_arg_error", "transfer_argument_error", RenameKind::Meta},
    {"fa_arg_is_number", "transfer_argument_is_number", RenameKind::Meta},
    {"fa_arg_is_int64", "transfer_argument_is_int64", RenameKind::Meta},
    {"fa_emit_field", "transfer_result_field", RenameKind::Meta},
    {"str_concat", "string_concat", RenameKind::RunTime},
    {"str_len", "string_length", RenameKind::RunTime},
    {"str_eq", "string_equal", RenameKind::RunTime},
    {"str_slice", "string_slice", RenameKind::RunTime},
    {"int_to_str", "int64_to_string", RenameKind::RunTime},
    {"str_to_int", "string_to_int64", RenameKind::RunTime},
    {"wb_eq", "equal", RenameKind::Internal},
    {"wb_ne", "not_equal", RenameKind::Internal},
    {"wb_match_fail", "match_failure", RenameKind::Internal},
    {"__wb_is_variant", "variant_matches", RenameKind::Internal},
    {"__wb_variant_field", "variant_field", RenameKind::Internal},
    {"__wb_closure_capture", "closure_capture", RenameKind::Internal},
    {"__wb_variable_box", "variable_box", RenameKind::Internal},
};

// A predicate's bool-returning primitive: calls its C entry point
// (`_CG_<old>`, returning int64) and tests it against 0.
ifa_bridge::PrimitiveHandler bool_predicate(const ifa_bridge::PrimitiveHandler &old,
                                            std::string old_name) {
  ifa_bridge::PrimitiveHandler h;
  h.transfer = [](PNode *pn, EntrySet *es) {
    ifa_bridge::prim_emit_result(pn, es, make_abstract_type(sym_bool));
  };
  h.emit_llvm = [c_sym = "_CG_" + old_name](PNode *pn, Fun * /*f*/) {
    llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
    std::vector<llvm::Type *> ptys;
    std::vector<llvm::Value *> args;
    for (int i = 2; i < pn->rvals.n; ++i) {
      llvm::Value *v = llvm_emit_get_var(pn->rvals[i]);
      if (!v) return;
      args.push_back(v);
      ptys.push_back(v->getType());
    }
    llvm::FunctionType *ft = llvm::FunctionType::get(i64_ty, ptys, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction(c_sym, ft);
    llvm::Value *res = Builder->CreateCall(ft, fn.getCallee(), args, "pred");
    llvm::Value *b = Builder->CreateICmpNE(res, llvm::ConstantInt::get(i64_ty, 0), "pred.bool");
    llvm::Type *dst_ty = llvm_emit_type(sym_bool);
    if (dst_ty && dst_ty != b->getType()) b = Builder->CreateZExt(b, dst_ty, "pred.zext");
    if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], b);
  };
  h.is_functional = old.is_functional;
  h.is_visible = true;
  h.phase = old.phase;
  return h;
}

// A compile-time function registered under a name other than its C entry
// point's: calls `c_sym` with the call's arguments, returning its result.
void call_c_entry(ifa_bridge::PrimitiveHandler &h, std::string c_sym) {
  h.emit_llvm = [c_sym = std::move(c_sym)](PNode *pn, Fun * /*f*/) {
    std::vector<llvm::Type *> ptys;
    std::vector<llvm::Value *> args;
    for (int i = 2; i < pn->rvals.n; ++i) {
      llvm::Value *v = llvm_emit_get_var(pn->rvals[i]);
      if (!v) return;
      args.push_back(v);
      ptys.push_back(v->getType());
    }
    llvm::Type *ret_ty = nullptr;
    if (pn->lvals.n > 0 && pn->lvals[0]->type) ret_ty = llvm_emit_type(pn->lvals[0]->type);
    if (!ret_ty) ret_ty = llvm::Type::getVoidTy(*TheContext);
    llvm::FunctionType *ft = llvm::FunctionType::get(ret_ty, ptys, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction(c_sym, ft);
    llvm::Value *res = Builder->CreateCall(ft, fn.getCallee(), args);
    if (pn->lvals.n > 0 && !ret_ty->isVoidTy()) llvm_emit_put_result(pn->lvals[0], res);
  };
}

void register_primitive_names(ifa_bridge::PrimRegistry &prims) {
  // Every entry names something that exists: a registered primitive, or one
  // of the ADT helpers lower_expr matches by name.
  auto exists = [&](const char *name) {
    return prims.has(name) || std::string_view(name) == "__wb_is_variant" ||
           std::string_view(name) == "__wb_variant_field" || std::string_view(name) == "__wb_closure_capture" ||
           std::string_view(name) == "__wb_variable_box";
  };
  for (const Rename &r : kRenames) {
    const char *registered = r.kind == RenameKind::RunTime ? r.new_name : r.old_name;
    if (!exists(registered)) {
      std::fprintf(stderr, "langwb: internal error: kRenames names unregistered '%s'\n",
                   registered);
      std::abort();
    }
  }
  for (const Rename &r : kRenames) {
    switch (r.kind) {
      case RenameKind::Meta: {
        prims.rename_prim(r.old_name, r.new_name);
        ifa_bridge::PrimitiveHandler h = *prims.find(r.new_name);
        if (!h.emit_llvm) {
          call_c_entry(h, std::string("_CG_") + r.old_name);
          prims.register_prim(r.new_name, std::move(h));
        }
        break;
      }
      case RenameKind::Predicate: {
        ifa_bridge::PrimitiveHandler old = *prims.find(r.old_name);
        prims.rename_prim(r.old_name, r.new_name);
        prims.register_prim(r.new_name, bool_predicate(old, r.old_name));
        break;
      }
      case RenameKind::Internal:
        // The lowering's spelling stays registered, for its own templates.
        prims.add_alias(r.new_name, r.old_name);
        prims.mark_internal(r.old_name, r.new_name);
        continue;
      case RenameKind::RunTime:
        break;
    }
    prims.retire(r.old_name, r.new_name);
  }
  prims.retire("stx_binding_eq", "syntax_free_identifiers_equal");
}

}  // namespace

void Workbench::init_builtin_prims() {
  using namespace ifa_bridge;
  using namespace macro;
  using namespace syntax;

  // Builtin frontend-injected primitives.
  prims_.register_prim(
      "clamp",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                int64_t x = 0, lo = 0, hi = 0;
                if (try_get_const_i64(prim_arg_avar(pn, es, 0), &x) &&
                    try_get_const_i64(prim_arg_avar(pn, es, 1), &lo) &&
                    try_get_const_i64(prim_arg_avar(pn, es, 2), &hi)) {
                  prim_emit_result(pn, es, make_const_i64_type(std::clamp(x, lo, hi)));
                } else {
                  prim_emit_result(pn, es, make_abstract_type(sym_int64));
                }
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                llvm::Value *x = llvm_emit_get_var(pn->rvals[2]);
                llvm::Value *lo = llvm_emit_get_var(pn->rvals[3]);
                llvm::Value *hi = llvm_emit_get_var(pn->rvals[4]);
                llvm::Value *lt_lo = Builder->CreateICmpSLT(x, lo, "clamp.lt");
                llvm::Value *clamped_lo = Builder->CreateSelect(lt_lo, lo, x, "clamp.lo");
                llvm::Value *gt_hi = Builder->CreateICmpSGT(clamped_lo, hi, "clamp.gt");
                llvm::Value *res = Builder->CreateSelect(gt_hi, hi, clamped_lo, "clamp.res");
                if (pn->lvals.n > 0) {
                  llvm_emit_put_result(pn->lvals[0], res);
                }
              },
          .is_functional = true,
          .is_visible = true,
      });

  prims_.register_prim(
      "runtime_val",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                prim_emit_result(pn, es, make_abstract_type(sym_int64));
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                llvm::Value *v = llvm_emit_get_var(pn->rvals[2]);
                if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], v);
              },
          .is_functional = true,
          .is_visible = true,
      });

  prims_.register_prim(
      "c_call",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                prim_emit_result(pn, es, make_abstract_type(sym_int64));
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                if (pn->rvals.n < 3 || !pn->rvals[2] || !pn->rvals[2]->sym ||
                    !pn->rvals[2]->sym->constant) {
                  return;
                }
                cchar *fn_name = pn->rvals[2]->sym->constant;
                std::vector<llvm::Type *> param_tys;
                std::vector<llvm::Value *> args;
                for (int i = 3; i < pn->rvals.n; ++i) {
                  llvm::Value *v = llvm_emit_get_var(pn->rvals[i]);
                  if (!v) return;
                  args.push_back(v);
                  param_tys.push_back(v->getType());
                }
                llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                llvm::FunctionType *ft = llvm::FunctionType::get(i64_ty, param_tys, false);
                llvm::FunctionCallee fn = TheModule->getOrInsertFunction(fn_name, ft);
                llvm::Value *res = Builder->CreateCall(ft, fn.getCallee(), args, "ccall");
                if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], res);
              },
          .is_functional = false,
          .is_visible = true,
      });

  auto reg_rt_typed = [&](std::string name, std::string c_sym, bool is_pure, bool returns_list) {
    prims_.register_prim(
        std::move(name),
        PrimitiveHandler{
            .transfer =
                [returns_list](PNode *pn, EntrySet *es) {
                  prim_emit_result(
                      pn, es,
                      make_abstract_type(returns_list ? wb_list_type_sym() : sym_int64));
                },
            .emit_llvm =
                [c_sym = std::move(c_sym)](PNode *pn, Fun * /*f*/) {
                  llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                  std::vector<llvm::Type *> ptys;
                  std::vector<llvm::Value *> args;
                  for (int i = 2; i < pn->rvals.n; ++i) {
                    llvm::Value *v = llvm_emit_get_var(pn->rvals[i]);
                    if (!v) return;
                    args.push_back(v);
                    ptys.push_back(v->getType());
                  }
                  llvm::FunctionType *ft = llvm::FunctionType::get(i64_ty, ptys, false);
                  llvm::FunctionCallee fn = TheModule->getOrInsertFunction(c_sym, ft);
                  llvm::Value *res = Builder->CreateCall(ft, fn.getCallee(), args, "rtcall");
                  if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], res);
                },
            .is_functional = is_pure,
            .is_visible = true,
        });
  };
  reg_rt_typed("nil", "_CG_wb_nil", true, true);
  // Tagged heterogeneous cons: records element tag (INT/BOOL/STR/LIST/OBJ) in WbCons.
  prims_.register_prim(
      "cons",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                prim_emit_result(pn, es, make_abstract_type(wb_list_type_sym()));
              },
          .check =
              [](PNode *pn, EntrySet *es) {
                if (AVar *av = prim_arg_avar(pn, es, 0); av && av->out) {
                  for (CreationSet *cs : *av->out) {
                    if (!cs || !cs->sym) continue;
                    Sym *t = cs->sym->type ? cs->sym->type : cs->sym;
                    if (t == sym_float64 || t == sym_float32 ||
                        t->num_kind == IF1_NUM_KIND_FLOAT) {
                      if (AVar *res = prim_result_avar(pn, es)) {
                        type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, av, av->out, res);
                      }
                      return;
                    }
                  }
                }
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                if (pn->rvals.n < 4) return;
                Var *elem_var = pn->rvals[2];
                llvm::Value *elem_v = llvm_emit_get_var(elem_var);
                llvm::Value *tail_v = llvm_emit_get_var(pn->rvals[3]);
                if (!elem_v || !tail_v) return;
                llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                int64_t tag = 4;  // WB_TAG_OBJ
                Sym *esym = elem_var->type;
                if (esym == wb_list_type_sym()) {
                  tag = 3;  // WB_TAG_LIST
                } else if (esym == sym_bool) {
                  tag = 1;  // WB_TAG_BOOL
                } else if (esym == sym_string) {
                  tag = 2;  // WB_TAG_STR
                } else if (esym && (esym == sym_int64 || esym == sym_int ||
                                    esym->num_kind == IF1_NUM_KIND_INT)) {
                  tag = 0;  // WB_TAG_INT
                } else if (!esym && elem_v->getType()->isIntegerTy(64)) {
                  tag = 0;  // WB_TAG_INT
                } else if (!esym && elem_v->getType()->isIntegerTy(1)) {
                  tag = 1;  // WB_TAG_BOOL
                }
                llvm::Value *payload = elem_v;
                if (payload->getType()->isPointerTy()) {
                  payload = Builder->CreatePtrToInt(payload, i64_ty, "cons_p2i");
                } else if (payload->getType()->isIntegerTy() &&
                           payload->getType()->getIntegerBitWidth() < 64) {
                  payload = (tag == 1) ? Builder->CreateZExt(payload, i64_ty, "cons_zext")
                                       : Builder->CreateSExt(payload, i64_ty, "cons_sext");
                }
                llvm::FunctionType *ft =
                    llvm::FunctionType::get(i64_ty, {i64_ty, i64_ty, i64_ty}, false);
                llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_cons_tagged", ft);
                llvm::Value *res = Builder->CreateCall(
                    ft, fn.getCallee(), {llvm::ConstantInt::get(i64_ty, tag), payload, tail_v},
                    "cons");
                if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], res);
              },
          .is_functional = false,
          .is_visible = true,
      });
  reg_rt_typed("head", "_CG_wb_head", true, false);
  reg_rt_typed("head_tag", "_CG_wb_head_tag", true, false);
  reg_rt_typed("head_list", "_CG_wb_head_list", true, true);
  reg_rt_typed("tail", "_CG_wb_tail", true, true);
  reg_rt_typed("is_nil", "_CG_wb_is_nil", true, false);
  reg_rt_typed("list_len", "_CG_wb_list_len", true, false);
  reg_rt_typed("wb_match_fail", "_CG_wb_match_fail", false, false);

  prims_.register_prim(
      "head_str",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                prim_emit_result(pn, es, make_abstract_type(sym_string));
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                llvm::Value *xs = llvm_emit_get_var(pn->rvals[2]);
                if (!xs) return;
                llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
                llvm::FunctionType *ft = llvm::FunctionType::get(ptr_ty, {i64_ty}, false);
                llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_head_str", ft);
                llvm::Value *res = Builder->CreateCall(ft, fn.getCallee(), {xs}, "head_str");
                if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], res);
              },
          .is_functional = true,
          .is_visible = true,
      });
  prims_.register_prim(
      "head_bool",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                prim_emit_result(pn, es, make_abstract_type(sym_bool));
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                llvm::Value *xs = llvm_emit_get_var(pn->rvals[2]);
                if (!xs) return;
                llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                llvm::Type *i8_ty = llvm::Type::getInt8Ty(*TheContext);
                llvm::FunctionType *ft = llvm::FunctionType::get(i8_ty, {i64_ty}, false);
                llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_head_bool", ft);
                llvm::Value *res = Builder->CreateCall(ft, fn.getCallee(), {xs}, "head_bool");
                llvm::Type *dst_ty = llvm_emit_type(sym_bool);
                if (dst_ty && dst_ty != i8_ty) {
                  res = Builder->CreateICmpNE(res, llvm::ConstantInt::get(i8_ty, 0), "hb_i1");
                }
                if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], res);
              },
          .is_functional = true,
          .is_visible = true,
      });

  // I/O primitives: `print(x)` and `println(x)` (write to stdout in both JIT and AOT).
  auto reg_print = [&](const char *name, int64_t newline) {
    prims_.register_prim(
        name,
        PrimitiveHandler{
            .transfer =
                [](PNode *pn, EntrySet *es) {
                  prim_emit_result(pn, es, make_abstract_type(sym_int64));
                },
            .emit_llvm =
                [newline](PNode *pn, Fun * /*f*/) {
                  if (pn->rvals.n < 3) return;
                  Var *arg_var = pn->rvals[2];
                  llvm::Value *v = llvm_emit_get_var(arg_var);
                  if (!v) return;
                  llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                  llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
                  llvm::FunctionType *begin_ft = llvm::FunctionType::get(ptr_ty, {}, false);
                  llvm::FunctionCallee begin_fn =
                      TheModule->getOrInsertFunction("_CG_wb_print_begin", begin_ft);
                  llvm::Value *saved = Builder->CreateCall(begin_ft, begin_fn.getCallee(), {}, "pr_beg");
                  ifa_bridge::emit_llvm_wb_value(arg_var->type, v, /*quote_strings=*/false, 0);
                  llvm::FunctionType *end_ft =
                      llvm::FunctionType::get(i64_ty, {ptr_ty, i64_ty}, false);
                  llvm::FunctionCallee end_fn =
                      TheModule->getOrInsertFunction("_CG_wb_print_end", end_ft);
                  llvm::Value *res = Builder->CreateCall(
                      end_ft, end_fn.getCallee(),
                      {saved, llvm::ConstantInt::get(i64_ty, newline)}, "pr_end");
                  if (pn->lvals.n > 0 && res) llvm_emit_put_result(pn->lvals[0], res);
                },
            .is_functional = false,
            .is_visible = true,
            .reads_fields = true,
        });
  };
  reg_print("print", 0);
  reg_print("println", 1);

  // String primitives: str_concat, str_len, str_eq, str_slice, int_to_str, str_to_int.
  enum class StrRet { String, Int64, Bool };
  // `params`: one letter per argument, 's' for string and 'i' for int64; an
  // argument of another type is a type error (`invalid argument to
  // 'str_concat': int64`), not a call the C function can't take.
  auto reg_str_prim = [&](const char *name, const char *c_sym, StrRet ret_kind,
                          std::string params) {
    prims_.register_prim(
        name,
        PrimitiveHandler{
            .transfer =
                [ret_kind](PNode *pn, EntrySet *es) {
                  Sym *rs = (ret_kind == StrRet::String) ? sym_string
                            : (ret_kind == StrRet::Bool) ? sym_bool
                                                         : sym_int64;
                  prim_emit_result(pn, es, make_abstract_type(rs));
                },
            .check =
                [params](PNode *pn, EntrySet *es) {
                  if (pn->lvals.n < 1) return;
                  for (int i = 2; i < pn->rvals.n && static_cast<size_t>(i - 2) < params.size(); ++i) {
                    AVar *av = make_AVar(pn->rvals[i], es);
                    if (!av || !av->out || !av->out->n) continue;
                    bool want_string = params[static_cast<size_t>(i - 2)] == 's';
                    for (CreationSet *cs : *av->out) {
                      if (!cs || !cs->sym) continue;
                      Sym *s = cs->sym->type ? cs->sym->type : cs->sym;
                      bool is_string = cs->sym == sym_string || s == sym_string;
                      bool is_int = s == sym_int64 || s == sym_int ||
                                    (s != sym_bool && s->num_kind == IF1_NUM_KIND_INT &&
                                     s != wb_list_type_sym());
                      if (want_string ? !is_string : !is_int) {
                        type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, av, av->out,
                                       make_AVar(pn->lvals[0], es));
                        break;
                      }
                    }
                  }
                },
            .emit_llvm =
                [c_sym, ret_kind](PNode *pn, Fun * /*f*/) {
                  llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                  llvm::Type *i8_ty = llvm::Type::getInt8Ty(*TheContext);
                  llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
                  std::vector<llvm::Type *> ptys;
                  std::vector<llvm::Value *> args;
                  for (int i = 2; i < pn->rvals.n; ++i) {
                    llvm::Value *v = llvm_emit_get_var(pn->rvals[i]);
                    if (!v) return;
                    args.push_back(v);
                    ptys.push_back(v->getType());
                  }
                  llvm::Type *c_ret_ty = (ret_kind == StrRet::String) ? ptr_ty
                                         : (ret_kind == StrRet::Bool) ? i8_ty
                                                                      : i64_ty;
                  llvm::FunctionType *ft = llvm::FunctionType::get(c_ret_ty, ptys, false);
                  llvm::FunctionCallee fn = TheModule->getOrInsertFunction(c_sym, ft);
                  llvm::Value *res = Builder->CreateCall(ft, fn.getCallee(), args, "strcall");
                  if (ret_kind == StrRet::Bool) {
                    llvm::Type *dst_ty = llvm_emit_type(sym_bool);
                    if (dst_ty && dst_ty != i8_ty) {
                      res = Builder->CreateICmpNE(res, llvm::ConstantInt::get(i8_ty, 0), "streq");
                    }
                  }
                  if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], res);
                },
            .is_functional = true,
            .is_visible = true,
        });
  };
  reg_str_prim("string_concat", "_CG_wb_str_concat", StrRet::String, "ss");
  reg_str_prim("string_length", "_CG_wb_str_len", StrRet::Int64, "s");
  reg_str_prim("string_equal", "_CG_wb_str_eq", StrRet::Bool, "ss");
  reg_str_prim("string_slice", "_CG_wb_str_slice", StrRet::String, "sii");
  reg_str_prim("int64_to_string", "_CG_wb_int_to_str", StrRet::String, "i");
  reg_str_prim("string_to_int64", "_CG_wb_str_to_int", StrRet::Int64, "s");
  reg_str_prim("string_index", "_CG_wb_str_index", StrRet::Int64, "ssi");

  // `string_split(s, sep)` -> list of strings (Phase 4).
  prims_.register_prim(
      "string_split",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                prim_emit_result(pn, es, make_abstract_type(ifa_bridge::wb_list_type_sym()));
              },
          .check =
              [](PNode *pn, EntrySet *es) {
                for (int i = 2; i < 4 && i < pn->rvals.n; ++i) {
                  AVar *av = make_AVar(pn->rvals[i], es);
                  if (!av || !av->out) continue;
                  for (CreationSet *cs : *av->out) {
                    if (!cs || !cs->sym) continue;
                    Sym *s = cs->sym->type ? cs->sym->type : cs->sym;
                    if (cs->sym != sym_string && s != sym_string) {
                      type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, av, av->out,
                                     make_AVar(pn->lvals[0], es));
                      break;
                    }
                  }
                }
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
                llvm::Value *s = llvm_emit_get_var(pn->rvals[2]);
                llvm::Value *sep = llvm_emit_get_var(pn->rvals[3]);
                if (!s || !sep) return;
                llvm::FunctionType *ft = llvm::FunctionType::get(i64_ty, {ptr_ty, ptr_ty}, false);
                llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_str_split", ft);
                llvm::Value *res = Builder->CreateCall(ft, fn.getCallee(), {s, sep}, "strsplit");
                if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], res);
              },
          .is_functional = true,
          .is_visible = true,
          .arity = 2,
      });

  // `bool_not(b)` -> `!b` (Phase 4: pure boolean negation for Phase-1 & runtime).
  prims_.register_prim(
      "bool_not",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                if (pn->rvals.n < 3) return;
                AVar *av = make_AVar(pn->rvals[2], es);
                if (av && av->out && av->out->n == 1) {
                  CreationSet *cs = av->out->v[0];
                  if (cs && cs->sym == sym_true) {
                    prim_emit_result(pn, es, pdb->fa->type_world.false_type);
                    return;
                  }
                  if (cs && cs->sym == sym_false) {
                    prim_emit_result(pn, es, pdb->fa->type_world.true_type);
                    return;
                  }
                }
                prim_emit_result(pn, es, make_abstract_type(sym_bool));
              },
          .check =
              [](PNode *pn, EntrySet *es) {
                if (pn->rvals.n < 3) return;
                AVar *av = make_AVar(pn->rvals[2], es);
                if (!av || !av->out) return;
                for (CreationSet *cs : *av->out) {
                  if (!cs || !cs->sym) continue;
                  Sym *s = cs->sym->type ? cs->sym->type : cs->sym;
                  if (cs->sym != sym_bool && cs->sym != sym_true && cs->sym != sym_false &&
                      s != sym_bool) {
                    type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, av, av->out,
                                   make_AVar(pn->lvals[0], es));
                    break;
                  }
                }
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                llvm::Value *v = llvm_emit_get_var(pn->rvals[2]);
                if (!v) return;
                llvm::Value *b = v->getType()->isIntegerTy(1)
                                     ? v
                                     : Builder->CreateICmpNE(
                                           v, llvm::ConstantInt::get(v->getType(), 0), "not.b");
                llvm::Value *inv = Builder->CreateNot(b, "bnot");
                llvm::Type *dst_ty = llvm_emit_type(sym_bool);
                if (dst_ty && dst_ty != inv->getType()) {
                  inv = Builder->CreateZExt(inv, dst_ty, "bnot.zext");
                }
                if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], inv);
              },
          .is_functional = true,
          .is_visible = true,
          .arity = 1,
      });

  // Phase 4: uniform runtime drop-function slot primitives (`object_set_drop_fn`,
  // `object_drop`, `object_retain`, internal `__wb_set_drop_fn`).
  prims_.register_prim(
      "__wb_set_drop_fn",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                ifa_bridge::prim_uses_closures(pn, es);
                prim_emit_result(pn, es, make_abstract_type(sym_int64));
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
                llvm::Value *obj = llvm_emit_get_var(pn->rvals[2]);
                llvm::Value *fn = llvm_emit_get_var(pn->rvals[3]);
                if (!obj || !fn) return;
                if (obj->getType()->isIntegerTy()) obj = Builder->CreateIntToPtr(obj, ptr_ty);
                if (fn->getType()->isIntegerTy()) fn = Builder->CreateIntToPtr(fn, ptr_ty);
                llvm::FunctionType *ft = llvm::FunctionType::get(i64_ty, {ptr_ty, ptr_ty}, false);
                llvm::FunctionCallee callee =
                    TheModule->getOrInsertFunction("_CG_wb_set_drop_fn", ft);
                llvm::Value *res = Builder->CreateCall(ft, callee.getCallee(), {obj, fn}, "setdrop");
                if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], res);
              },
          .is_functional = false,
          .is_visible = true,
          .may_have_effects = true,
          .calls_functions = true,
          .arity = 2,
      });
  prims_.register_prim(
      "object_set_drop_fn",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                ifa_bridge::prim_uses_closures(pn, es);
                if (pn->rvals.n >= 3 && pn->lvals.n >= 1) {
                  flow_vars(make_AVar(pn->rvals[2], es), make_AVar(pn->lvals[0], es));
                }
              },
          .is_functional = false,
          .is_visible = true,
          .may_have_effects = true,
          .calls_functions = true,
          .arity = 2,
      });
  prims_.register_prim(
      "object_drop",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                ifa_bridge::prim_uses_closures(pn, es);
                prim_emit_result(pn, es, make_abstract_type(sym_int64));
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
                llvm::Value *obj = llvm_emit_get_var(pn->rvals[2]);
                if (!obj) return;
                if (obj->getType()->isIntegerTy()) obj = Builder->CreateIntToPtr(obj, ptr_ty);
                llvm::FunctionType *ft = llvm::FunctionType::get(i64_ty, {ptr_ty}, false);
                llvm::FunctionCallee callee =
                    TheModule->getOrInsertFunction("_CG_wb_drop_with_fn", ft);
                llvm::Value *res = Builder->CreateCall(ft, callee.getCallee(), {obj}, "objdrop");
                if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], res);
              },
          .is_functional = false,
          .is_visible = true,
          .may_have_effects = true,
          .arity = 1,
      });
  prims_.register_prim(
      "object_retain",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                ifa_bridge::prim_uses_closures(pn, es);
                if (pn->rvals.n >= 3 && pn->lvals.n >= 1) {
                  flow_vars(make_AVar(pn->rvals[2], es), make_AVar(pn->lvals[0], es));
                }
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
                llvm::Value *obj = llvm_emit_get_var(pn->rvals[2]);
                if (!obj) return;
                llvm::Value *arg =
                    obj->getType()->isIntegerTy() ? Builder->CreateIntToPtr(obj, ptr_ty) : obj;
                llvm::FunctionType *ft = llvm::FunctionType::get(i64_ty, {ptr_ty}, false);
                llvm::FunctionCallee callee = TheModule->getOrInsertFunction("_CG_wb_retain", ft);
                Builder->CreateCall(ft, callee.getCallee(), {arg});
                if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], obj);
              },
          .is_functional = false,
          .is_visible = true,
          .may_have_effects = true,
          .arity = 1,
      });

  // `same_constant(a, b)` is `a`, and a type violation in any contour where
  // `a` and `b` are not one and the same int64 constant (Step 16, W10). The
  // violation blames the argument that isn't constant, which is where IFA's
  // constant demand (ifa/151) starts the walk that splits contours until
  // the constants are apart; only a real disagreement is left as an error.
  prims_.register_prim(
      "same_constant",
      PrimitiveHandler{
          // The result is `a` itself, constant included: `qadd`'s exponent
          // field stays the constant its callers can be checked against.
          .transfer =
              [](PNode *pn, EntrySet *es) {
                if (pn->rvals.n < 3 || pn->lvals.n < 1) return;
                flow_vars(make_AVar(pn->rvals[2], es), make_AVar(pn->lvals[0], es));
              },
          .check =
              [](PNode *pn, EntrySet *es) {
                if (pn->rvals.n < 4 || pn->lvals.n < 1) return;
                AVar *args[2] = {make_AVar(pn->rvals[2], es), make_AVar(pn->rvals[3], es)};
                if (!args[0] || !args[1] || !args[0]->out || !args[1]->out || !args[0]->out->n ||
                    !args[1]->out->n) {
                  return;
                }
                std::set<int64_t> constants;
                bool nonconst[2] = {false, false};
                for (int i = 0; i < 2; ++i) {
                  for (CreationSet *cs : *args[i]->out) {
                    if (!cs || !cs->sym) continue;
                    if (cs->sym->constant && cs->sym->imm.const_kind == IF1_NUM_KIND_INT) {
                      constants.insert(cs->sym->imm.v_int64);
                    } else {
                      nonconst[i] = true;
                    }
                  }
                }
                AVar *result = make_AVar(pn->lvals[0], es);
                if (nonconst[0] || nonconst[1]) {
                  for (int i = 0; i < 2; ++i) {
                    if (nonconst[i]) {
                      type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, args[i], args[i]->out,
                                     result);
                    }
                  }
                } else if (constants.size() > 1) {
                  type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, args[0], args[0]->out,
                                 result);
                }
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                if (pn->rvals.n < 4 || pn->lvals.n < 1) return;
                if (llvm::Value *v = llvm_emit_get_var(pn->rvals[2])) {
                  llvm_emit_put_result(pn->lvals[0], v);
                }
              },
          .is_functional = true,
          .is_visible = true,
      });

  // Polymorphic `==` / `!=` supporting int64, bool, and string (via `_CG_wb_str_eq`).
  auto reg_eq = [&](const char *name, bool is_ne) {
    prims_.register_prim(
        name,
        PrimitiveHandler{
            .transfer =
                [](PNode *pn, EntrySet *es) {
                  prim_emit_result(pn, es, make_abstract_type(sym_bool));
                },
            .check =
                [](PNode *pn, EntrySet *es) {
                  if (pn->rvals.n < 4 || pn->lvals.n < 1) return;
                  AVar *a1 = make_AVar(pn->rvals[2], es);
                  AVar *a2 = make_AVar(pn->rvals[3], es);
                  if (!a1 || !a2 || !a1->out || !a2->out || !a1->out->n || !a2->out->n) return;
                  // Constructors of one ADT compare by variant when at least one
                  // side can only be a nullary constructor (`x == None`).
                  AdtEqShape e1 = adt_eq_shape(a1);
                  AdtEqShape e2 = adt_eq_shape(a2);
                  if (e1.any_adt || e2.any_adt) {
                    bool ok = e1.all_adt && e2.all_adt && e1.type_name == e2.type_name &&
                              (e1.all_nullary || e2.all_nullary);
                    if (!ok) {
                      AVar *bad = (!e1.all_adt || (e2.all_adt && !e1.all_nullary)) ? a1 : a2;
                      if (e1.all_adt && e2.all_adt && e1.type_name == e2.type_name) {
                        bad = e1.all_nullary ? a2 : a1;
                      }
                      type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, bad, bad->out,
                                     make_AVar(pn->lvals[0], es));
                    }
                    return;
                  }
                  // Numbers (int64 and float64, compared after coercion),
                  // strings and bools each compare only with their own kind.
                  auto classify = [](AVar *av, bool &has_str, bool &has_bool, bool &has_int,
                                     bool &has_other) {
                    for (CreationSet *cs : *av->out) {
                      if (!cs || !cs->sym) continue;
                      Sym *s = cs->sym->type ? cs->sym->type : cs->sym;
                      if (cs->sym == sym_string || s == sym_string) {
                        has_str = true;
                      } else if (s == sym_bool) {
                        has_bool = true;
                      } else if (s == sym_int64 || s == sym_int ||
                                 (s->num_kind == IF1_NUM_KIND_INT && s != wb_list_type_sym()) ||
                                 s->num_kind == IF1_NUM_KIND_FLOAT) {
                        has_int = true;
                      } else {
                        has_other = true;
                      }
                    }
                  };
                  bool s1 = false, b1 = false, i1 = false, o1 = false;
                  bool s2 = false, b2 = false, i2 = false, o2 = false;
                  classify(a1, s1, b1, i1, o1);
                  classify(a2, s2, b2, i2, o2);
                  bool ok = !o1 && !o2 &&
                            ((s1 && s2 && !b1 && !b2 && !i1 && !i2) ||
                             (b1 && b2 && !s1 && !s2 && !i1 && !i2) ||
                             (i1 && i2 && !s1 && !s2 && !b1 && !b2));
                  if (!ok) {
                    AVar *bad = (o1 || (!s1 && !b1 && !i1)) ? a1 : a2;
                    type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, bad, bad->out,
                                   make_AVar(pn->lvals[0], es));
                  }
                },
            .emit_llvm =
                [is_ne](PNode *pn, Fun * /*f*/) {
                  if (pn->rvals.n < 4) return;
                  Var *v1 = pn->rvals[2];
                  Var *v2 = pn->rvals[3];
                  std::vector<Sym *> m1 = adt_variant_members(v1->type);
                  std::vector<Sym *> m2 = adt_variant_members(v2->type);
                  if (!m1.empty() && !m2.empty()) {
                    if (pn->lvals.n > 0) {
                      llvm::Value *eq = emit_adt_variant_eq(v1, m1, v2, m2);
                      if (eq) {
                        llvm_emit_put_result(pn->lvals[0], is_ne ? Builder->CreateNot(eq) : eq);
                      }
                    }
                    return;
                  }
                  llvm::Value *lv = llvm_emit_get_var(v1);
                  llvm::Value *rv = llvm_emit_get_var(v2);
                  if (!lv || !rv) return;
                  llvm::Value *res = nullptr;
                  if (v1->type == sym_string && v2->type == sym_string) {
                    llvm::Type *i8_ty = llvm::Type::getInt8Ty(*TheContext);
                    llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
                    llvm::FunctionType *ft = llvm::FunctionType::get(i8_ty, {ptr_ty, ptr_ty}, false);
                    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_str_eq", ft);
                    llvm::Value *eq8 = Builder->CreateCall(ft, fn.getCallee(), {lv, rv}, "streq");
                    llvm::Value *eq1 =
                        Builder->CreateICmpNE(eq8, llvm::ConstantInt::get(i8_ty, 0), "streq1");
                    res = is_ne ? Builder->CreateNot(eq1, "strne1") : eq1;
                  } else if (lv->getType()->isFloatingPointTy() || rv->getType()->isFloatingPointTy()) {
                    // A float with an int or a float: compare as doubles.
                    llvm::Type *f64_ty = llvm::Type::getDoubleTy(*TheContext);
                    auto to_f64 = [&](llvm::Value *x) -> llvm::Value * {
                      if (x->getType()->isDoubleTy()) return x;
                      if (x->getType()->isFloatingPointTy()) return Builder->CreateFPExt(x, f64_ty);
                      return Builder->CreateSIToFP(x, f64_ty);
                    };
                    lv = to_f64(lv);
                    rv = to_f64(rv);
                    res = is_ne ? Builder->CreateFCmpUNE(lv, rv, "fne")
                                : Builder->CreateFCmpOEQ(lv, rv, "feq");
                  } else {
                    if (lv->getType() != rv->getType()) {
                      llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                      if (lv->getType()->isIntegerTy() && !lv->getType()->isIntegerTy(64)) {
                        lv = lv->getType()->isIntegerTy(1) ? Builder->CreateZExt(lv, i64_ty)
                                                           : Builder->CreateSExt(lv, i64_ty);
                      }
                      if (rv->getType()->isIntegerTy() && !rv->getType()->isIntegerTy(64)) {
                        rv = rv->getType()->isIntegerTy(1) ? Builder->CreateZExt(rv, i64_ty)
                                                           : Builder->CreateSExt(rv, i64_ty);
                      }
                    }
                    res = is_ne ? Builder->CreateICmpNE(lv, rv, "ne")
                                : Builder->CreateICmpEQ(lv, rv, "eq");
                  }
                  if (pn->lvals.n > 0 && res) llvm_emit_put_result(pn->lvals[0], res);
                },
            .is_functional = true,
            .is_visible = false,
        });
  };
  reg_eq("wb_eq", false);
  reg_eq("wb_ne", true);

  auto make_i64_placeholder = []() {
    return PrimitiveHandler{
        .transfer =
            [](PNode *pn, EntrySet *es) {
              prim_emit_result(pn, es, make_abstract_type(sym_int64));
            },
        .is_functional = true,
        .is_visible = true,
    };
  };
  prims_.register_prim(
      "pow_opt",
      PrimitiveHandler{
          .transfer =
              [](PNode *pn, EntrySet *es) {
                prim_emit_result(pn, es, make_abstract_type(sym_int64));
              },
          .emit_llvm =
              [](PNode *pn, Fun * /*f*/) {
                llvm::Value *b = llvm_emit_get_var(pn->rvals[2]);
                llvm::Value *e = llvm_emit_get_var(pn->rvals[3]);
                if (!b || !e) return;
                llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
                llvm::FunctionType *ft = llvm::FunctionType::get(i64_ty, {i64_ty, i64_ty}, false);
                llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_pow_i64", ft);
                llvm::Value *res = Builder->CreateCall(ft, fn.getCallee(), {b, e}, "pow.fallback");
                if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], res);
              },
          .is_functional = true,
          .is_visible = true,
      });
  prims_.register_prim("if_const", make_i64_placeholder());
  prims_.register_prim("sum_fields", make_i64_placeholder());
  register_meta_abi_prims(prims_);
  register_primitive_names(prims_);
  {
    // The workbench's own primitives, for the reserved-word note: a language
    // that reserves one of their names calls it through `use primitive`. Not
    // minilang's library (§6) or the lowering's internal spellings.
    static std::unordered_set<std::string> *names = [this] {
      auto *set = new std::unordered_set<std::string>();
      for (std::string &n : prims_.names()) {
        if (n.starts_with("wb_") || n.starts_with("__wb_")) continue;
        set->insert(std::move(n));
      }
      for (const char *n : kMinilangNames) set->erase(n);
      set->insert("variant_matches");
      set->insert("variant_field");
      return set;
    }();
    parse::set_reserved_word_note([](std::string_view word) -> std::string {
      std::string w(word);
      if (!names->count(w)) return {};
      return "'" + w + "' is a keyword in this language; to call the workbench primitive, add "
             "'use primitive " + w + " as <alias>;' to the .lang and call <alias>";
    });
  }

  // `syntax_template(production, "text with $1 … $9", a1, …)` (Step 14 B1):
  // one template with several holes, for compile-time code. It becomes
  // `syntax_replace(…syntax_replace(syntax_parse(production, text'),
  // "__wb_t1__", a1)…, "__wb_tN__", aN)`, the holes renamed in `text'`. The
  // calls are built as core `app` nodes, not parsed, because a `.lang`'s
  // bodies expand under its programs' grammar.
  syntax_stage_.register_call_macro("syntax_template", [](SyntaxObj *call, MacroContext &ctx) -> SyntaxObj * {
    if (call->core.args < 0) return nullptr;
    auto args = MacroExpander::collect_call_args(call->children[static_cast<size_t>(call->core.args)]);
    const SyntaxObj *callee = call->children[static_cast<size_t>(call->core.fn)];
    while (callee && !callee->is_terminal && callee->children.size() == 1) callee = callee->children[0];
    auto fail = [&](const char *msg) -> SyntaxObj * {
      diag::emitf(diag::Severity::Error, "workbench", syntax::range_of(call), "%s\n", msg);
      return nullptr;
    };
    if (!callee || args.size() < 2) {
      return fail("syntax_template expects a production, a template text and its holes' values");
    }
    const SyntaxObj *text = args[1];
    while (text && !text->is_terminal && text->children.size() == 1) text = text->children[0];
    if (!text || !text->is_terminal || text->text.size() < 2 || text->text.front() != '"') {
      return fail("syntax_template's template text must be a string literal");
    }
    const size_t holes = args.size() - 2;
    if (holes > 9) return fail("syntax_template takes at most 9 holes ($1 … $9)");
    // The text, its `$k` holes renamed; each hole must be used.
    std::string body = text->text;
    std::vector<bool> used(holes, false);
    std::string renamed;
    for (size_t i = 0; i < body.size(); ++i) {
      if (body[i] == '$' && i + 1 < body.size() && body[i + 1] >= '1' && body[i + 1] <= '9') {
        size_t k = static_cast<size_t>(body[i + 1] - '1');
        if (k >= holes) {
          return fail(diag::strf("syntax_template's text uses $%zu, but only %zu value%s given",
                                 k + 1, holes, holes == 1 ? " is" : "s are").c_str());
        }
        used[k] = true;
        renamed += "__wb_t" + std::to_string(k + 1) + "__";
        ++i;
        continue;
      }
      renamed += body[i];
    }
    for (size_t k = 0; k < holes; ++k) {
      if (!used[k]) {
        return fail(diag::strf("syntax_template's text does not use $%zu", k + 1).c_str());
      }
    }
    auto located = [&](SyntaxObj *n) {
      n->node_id = SyntaxObj::next_node_id();
      n->scopes = callee->scopes;
      n->file = call->file;
      n->line = call->line;
      n->col = call->col;
      n->end_line = call->end_line;
      n->end_col = call->end_col;
      return n;
    };
    // A copy of the text literal (with its `core(string)` wrappers) whose
    // terminal says `quoted`.
    auto string_lit = [&](const std::string &quoted) {
      SyntaxObj *top = located(args[1]->clone());
      SyntaxObj *t = top;
      while (true) {
        t->text = quoted;
        if (t->is_terminal || t->children.size() != 1) break;
        t->children[0] = located(t->children[0]);
        t = t->children[0];
      }
      return top;
    };
    auto ident = [&](const char *name) {
      SyntaxObj *id = located(callee->clone_shallow());
      id->text = name;
      id->children.clear();
      return id;
    };
    auto app = [&](const char *fn, std::vector<SyntaxObj *> fargs) {
      SyntaxObj *list = located(new SyntaxObj());
      list->symbol = "__call_args";
      auto paren = [&](const char *p) {
        SyntaxObj *t = located(new SyntaxObj());
        t->symbol = p;
        t->text = p;
        t->is_terminal = true;
        return t;
      };
      list->children.push_back(paren("("));
      for (SyntaxObj *a : fargs) list->children.push_back(a);
      list->children.push_back(paren(")"));
      SyntaxObj *n = located(new SyntaxObj());
      n->symbol = "expr";
      n->text = std::string(fn) + "(…)";
      n->core.kind = parse::CoreFormKind::App;
      n->core.fn = 0;
      n->core.args = 1;
      n->children.push_back(ident(fn));
      n->children.push_back(list);
      return n;
    };
    SyntaxObj *acc = app("syntax_parse", {args[0], string_lit(renamed)});
    for (size_t k = 0; k < holes; ++k) {
      acc = app("syntax_replace",
                {acc, string_lit("\"__wb_t" + std::to_string(k + 1) + "__\""), args[k + 2]});
    }
    (void)ctx;
    return acc;
  });

  // Builtin syntax-stage comptime macro (LLJIT compile-time evaluation).
  syntax_stage_.register_call_macro("comptime", [this](SyntaxObj *call, MacroContext &ctx) -> SyntaxObj * {
    auto args = MacroExpander::collect_call_args(call->children[2]);
    if (args.size() != 1) return nullptr;

    Workbench *wb = active_session();
    ScopeAllocator ct_scopes;
    SyntaxObj *ct_expanded = wb->syntax_stage_.expand(args[0]->clone(), ctx.grammar(), ct_scopes);
    if (!ct_expanded) return nullptr;

    int64_t val = 0;
    ifa_bridge::ScopedAnalysisPurpose run_purpose("comptime");
    if (!compile_and_jit_i64(ct_expanded, &val, &wb->prims_)) {
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "comptime evaluation failed\n");
      return nullptr;
    }
    ++wb->stats_->comptime_evals;
    if (val == INT64_MIN) {
      return ctx.parse_template("expr", "((0 - 9223372036854775807) - 1)");
    }
    if (val < 0) {
      return ctx.parse_template("expr", "(0 - " + std::to_string(-val) + ")");
    }
    return ctx.parse_template("expr", std::to_string(val));
  });

  // Analysis-stage attribute-driven macros (controlled by IFA AnalysisAttrs).
  analysis_stage_.register_call_macro("pow_opt", [this](SyntaxObj *call, MacroContext &ctx) -> SyntaxObj * {
    auto args = MacroExpander::collect_call_args(call->children[2]);
    if (args.size() != 2 || !ctx.attrs()) {
      diag::emitf(diag::Severity::Error, "workbench", syntax::range_of(call), "analysis macro 'pow_opt' expects 2 arguments\n");
      return nullptr;
    }

    int64_t exp_val = 0;
    if (ctx.attrs()->is_const_i64(args[1], &exp_val) && exp_val >= 0 && exp_val <= 16) {
      ++active_session()->stats_->analysis_unrolls;
      if (exp_val == 0) return ctx.parse_template("expr", "1");
      std::string body = "b";
      for (int64_t i = 1; i < exp_val; ++i) body += " * b";
      return ctx.parse_template("expr", "let b = __base__ in " + body, {{"__base__", args[0]}});
    }
    // Decline rewrite: leave `pow_opt(base, exp)` in place for the generic runtime fallback.
    return call;
  });

  analysis_stage_.register_call_macro("if_const", [](SyntaxObj *call, MacroContext &ctx) -> SyntaxObj * {
    auto args = MacroExpander::collect_call_args(call->children[2]);
    if (args.size() != 3 || !ctx.attrs()) {
      diag::emitf(diag::Severity::Error, "workbench", syntax::range_of(call), "analysis macro 'if_const' expects 3 arguments\n");
      return nullptr;
    }
    return ctx.attrs()->is_const_i64(args[0]) ? args[1]->clone() : args[2]->clone();
  });

  analysis_stage_.register_call_macro(
      "sum_fields", [this](SyntaxObj *call, MacroContext &ctx) -> SyntaxObj * {
        auto args = MacroExpander::collect_call_args(call->children[2]);
        if (args.size() != 1 || !ctx.attrs()) {
          diag::emitf(diag::Severity::Error, "workbench", syntax::range_of(call), "analysis macro 'sum_fields' expects 1 argument\n");
          return nullptr;
        }
        const auto *attr = ctx.attrs()->get(args[0]);
        if (!attr || attr->field_names.empty()) {
          diag::emitf(diag::Severity::Error, "workbench", syntax::range_of(call),
                       "analysis macro 'sum_fields' declined: argument has no known "
                       "record fields\n");
          return nullptr;
        }

        ++active_session()->stats_->analysis_reflections;
        std::string sum;
        for (size_t i = 0; i < attr->field_names.size(); ++i) {
          if (i > 0) sum += " + ";
          sum += "r." + attr->field_names[i];
        }
        return ctx.parse_template("expr", "let r = __rec__ in " + sum, {{"__rec__", args[0]}});
      });
}

// The result shares `body_stx` and the helpers' own trees: it is only for
// `MacroExpander::expand`, which copies what it reads.
syntax::SyntaxObj *Workbench::wrap_for_syntax_stx(syntax::SyntaxObj *body_stx, size_t declared) const {
  if (!body_stx || for_syntax_defs_.empty()) return body_stx;
  // Helpers declared after the body, under a name it could already see,
  // redefine that name for later bodies only.
  std::unordered_set<std::string> before;
  for (size_t i = 0; i < for_syntax_defs_.size() && i < declared; ++i) before.insert(for_syntax_defs_[i].first);
  auto visible = [&](size_t i) { return i < declared || !before.count(for_syntax_defs_[i].first); };
  // Only the helpers the body names, directly or through another helper:
  // a language with many helpers would otherwise expand and compile all of
  // them for every macro and transfer function (Step 16 M3).
  std::unordered_set<std::string> needed;
  auto collect = [&needed](const syntax::SyntaxObj *root) {
    std::vector<const syntax::SyntaxObj *> st{root};
    while (!st.empty()) {
      const syntax::SyntaxObj *n = st.back();
      st.pop_back();
      if (!n) continue;
      if (n->is_terminal) {
        if (!n->text.empty()) needed.insert(n->text);
        continue;
      }
      for (const syntax::SyntaxObj *c : n->children) st.push_back(c);
    }
  };
  collect(body_stx);
  // A helper may name one declared after it (Step 14 B3), so this is a
  // fixed point, not one pass from the last helper back.
  std::vector<bool> keep(for_syntax_defs_.size(), false);
  for (bool grew = true; grew;) {
    grew = false;
    for (size_t i = 0; i < for_syntax_defs_.size(); ++i) {
      if (keep[i] || !visible(i) || !needed.count(for_syntax_defs_[i].first)) continue;
      keep[i] = true;
      grew = true;
      collect(for_syntax_defs_[i].second);
    }
  }
  auto make_binder = [](const std::string &name, const syntax::SyntaxObj *at) {
    auto *binder = new syntax::SyntaxObj();
    binder->node_id = syntax::SyntaxObj::next_node_id();
    binder->symbol = "ident";
    binder->text = name;
    binder->is_terminal = true;
    binder->file = at->file;
    binder->line = at->line;
    binder->col = at->col;
    binder->end_line = at->end_line;
    binder->end_col = at->end_col;
    binder->core.kind = parse::CoreFormKind::Ident;
    return binder;
  };
  auto locate = [](syntax::SyntaxObj *n, const syntax::SyntaxObj *at) {
    n->node_id = syntax::SyntaxObj::next_node_id();
    n->file = at->file;
    n->line = at->line;
    n->col = at->col;
    n->end_line = at->end_line;
    n->end_col = at->end_col;
  };
  auto is_lambda_stx = [](const syntax::SyntaxObj *n) {
    while (n) {
      if (n->core.kind == parse::CoreFormKind::Lambda) return true;
      if (n->core.kind == parse::CoreFormKind::Paren && n->core.inner >= 0 &&
          static_cast<size_t>(n->core.inner) < n->children.size()) {
        n = n->children[static_cast<size_t>(n->core.inner)];
        continue;
      }
      if (n->core.kind == parse::CoreFormKind::PassThrough && n->children.size() == 1) {
        n = n->children[0];
        continue;
      }
      break;
    }
    return false;
  };
  // The helpers are blocks of definitions, `{ def f = …; def g = …; body }`,
  // in declaration order, so each function sees all the others in its block
  // (mutual recursion, MLite FL-8, Calc FC-39) and a value sees what is
  // declared before it. A helper that redefines a name ends the block: a
  // function starts the next one, and a value is a `let`, whose right-hand
  // side sees the earlier definition (`for_syntax k => k + 41`).
  struct Segment {
    std::vector<syntax::SyntaxObj *> defs;  // a block
    syntax::SyntaxObj *let = nullptr;       // or a `let` (body: child 2)
  };
  std::vector<Segment> segments(1);
  std::unordered_set<std::string> declared_names;
  for (size_t i = 0; i < for_syntax_defs_.size(); ++i) {
    if (!keep[i]) continue;
    const auto &[name, rhs_stx] = for_syntax_defs_[i];
    if (!rhs_stx) return nullptr;
    bool redefines = !declared_names.insert(name).second;
    bool fn = is_lambda_stx(rhs_stx);
    if (redefines && !fn) {
      auto *let_stx = new syntax::SyntaxObj();
      locate(let_stx, rhs_stx);
      let_stx->symbol = "for_syntax_def";
      let_stx->core = parse::CoreRuleMeta{
          .kind = parse::CoreFormKind::Let, .bind = 0, .rhs = 1, .body = 2};
      let_stx->children = {make_binder(name, rhs_stx), rhs_stx};
      segments.push_back(Segment{.let = let_stx});
      segments.emplace_back();
      continue;
    }
    if (redefines) segments.emplace_back();
    auto *def = new syntax::SyntaxObj();
    locate(def, rhs_stx);
    def->symbol = "for_syntax_def";
    def->core = parse::CoreRuleMeta{.kind = parse::CoreFormKind::Define, .bind = 0, .rhs = 1};
    def->children = {make_binder(name, rhs_stx), rhs_stx};
    segments.back().defs.push_back(def);
  }
  syntax::SyntaxObj *cur = body_stx;
  for (size_t i = segments.size(); i-- > 0;) {
    Segment &seg = segments[i];
    if (seg.let) {
      seg.let->children.push_back(cur);
      cur = seg.let;
    } else if (!seg.defs.empty()) {
      auto *block = new syntax::SyntaxObj();
      locate(block, body_stx);
      block->symbol = "for_syntax_block";
      block->core = parse::CoreRuleMeta{.kind = parse::CoreFormKind::Seq, .inner = -1};
      block->children.assign(seg.defs.begin(), seg.defs.end());
      block->children.push_back(cur);
      cur = block;
    }
  }
  return cur;
}

std::function<const char *(const syntax::SyntaxObj *, const syntax::BindingEnv<uint64_t> *)>
Workbench::identifier_kind_fn() const {
  return [this](const syntax::SyntaxObj *id, const syntax::BindingEnv<uint64_t> *env) -> const char * {
    if (env && env->resolve(id->text, id->scopes)) return "bound";
    if (syntax_stage_.find_call_macro(id) || analysis_stage_.find_call_macro(id)) return "macro";
    // A primitive, under the name the program's interface gives it.
    std::string name = id->text;
    if (const macro::MacroExpander::Interface *iface = syntax_stage_.interface_for(id)) {
      if (!iface->is_language_code(id) && !syntax_stage_.carries_language_scope(id)) {
        if (auto it = iface->provided.find(name); it != iface->provided.end()) {
          name = it->second;
        } else if ((iface->restrict && iface->hidden.count(name)) || iface->withheld.count(name)) {
          return "";
        }
      }
    }
    if (prims_.has(name)) return "primitive";
    return "";
  };
}

void Workbench::add_for_syntax(std::string name, std::string expr_src) {
  auto gram = compiled_grammar();
  if (!gram) return;
  parse::CstNode *cst = gram->parse(expr_src, "expr");
  if (!cst) return;
  for_syntax_defs_.emplace_back(std::move(name), syntax::SyntaxObj::from_cst(cst));
}

bool Workbench::register_syntax_rule(
    bool is_form, std::string name,
    std::vector<std::pair<std::string, std::string>> pattern_slots, std::string template_src,
    bool trailing_variadic) {
  auto matches_class = [](const syntax::SyntaxObj *node, const std::string &sclass) -> bool {
    if (!node) return false;
    if (sclass.empty()) return true;
    if (sclass == "ident") {
      const syntax::SyntaxObj *t =
          (!node->is_terminal && node->children.size() == 1) ? node->children[0] : node;
      return t->is_terminal && !t->text.empty() &&
             (std::isalpha(static_cast<unsigned char>(t->text[0])) || t->text[0] == '_');
    }
    if (sclass == "int") {
      const syntax::SyntaxObj *t =
          (!node->is_terminal && node->children.size() == 1) ? node->children[0] : node;
      return t->is_terminal && !t->text.empty() &&
             std::isdigit(static_cast<unsigned char>(t->text[0]));
    }
    return node->symbol == sclass;
  };

  auto fn = [is_form, slots = std::move(pattern_slots), raw_tmpl = std::move(template_src),
             trailing_variadic, matches_class](syntax::SyntaxObj *node,
                                               macro::MacroContext &ctx) -> syntax::SyntaxObj * {
    std::vector<syntax::SyntaxObj *> items;
    if (is_form) {
      items.assign(node->children.begin(), node->children.end());
    } else if (node->core.kind == parse::CoreFormKind::App) {
      if (node->core.args >= 0 && static_cast<size_t>(node->core.args) < node->children.size()) {
        items = macro::MacroExpander::collect_call_args(
            node->children[static_cast<size_t>(node->core.args)]);
      }
    } else {
      if (node->children.size() == 4) {
        items = macro::MacroExpander::collect_call_args(node->children[2]);
      } else if (node->children.size() != 3) {
        return nullptr;
      }
    }

    size_t fixed_count = trailing_variadic && !slots.empty() ? slots.size() - 1 : slots.size();
    if (trailing_variadic) {
      if (items.size() < fixed_count) {
        diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "syntax_rule arity mismatch (got %zu, expected >= %zu)\n",
                     items.size(), fixed_count);
        return nullptr;
      }
    } else if (items.size() != slots.size()) {
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "syntax_rule arity mismatch (got %zu, expected %zu)\n",
                   items.size(), slots.size());
      return nullptr;
    }

    // Choose a placeholder prefix guaranteed absent from `raw_tmpl` so generated
    // splice keys can never collide with user identifiers in the template.
    std::string pfx = "__wb_h_";
    int pfx_id = 0;
    while (raw_tmpl.find(pfx) != std::string::npos) {
      pfx = "__wb_h" + std::to_string(++pfx_id) + "_";
    }

    std::string expanded_tmpl = raw_tmpl;
    std::unordered_map<std::string, syntax::SyntaxObj *> splices;

    // Finds the next occurrence of `needle` at or after `from` that is outside
    // double-quoted string literals and not a prefix of a longer identifier.
    auto find_placeholder = [](std::string_view s, std::string_view needle,
                               size_t from) -> size_t {
      bool in_str = false;
      for (size_t i = 0; i < s.size(); ++i) {
        if (in_str) {
          if (s[i] == '\\' && i + 1 < s.size()) {
            ++i;
          } else if (s[i] == '"') {
            in_str = false;
          }
          continue;
        }
        if (s[i] == '"') {
          in_str = true;
          continue;
        }
        if (i >= from && s.substr(i).starts_with(needle)) {
          size_t end = i + needle.size();
          if (end == s.size() ||
              !(std::isalnum(static_cast<unsigned char>(s[end])) || s[end] == '_')) {
            return i;
          }
        }
      }
      return std::string_view::npos;
    };

    // 1. Expand trailing variadic slot `$var <sep> ...` or `$var...` if present.
    if (trailing_variadic && !slots.empty()) {
      const auto &[vname, sclass] = slots.back();
      size_t var_count = items.size() - fixed_count;
      for (size_t k = 0; k < var_count; ++k) {
        syntax::SyntaxObj *it = items[fixed_count + k];
        if (!matches_class(it, sclass)) {
          diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "syntax_rule class mismatch for $%s:%s...\n", vname.c_str(),
                       sclass.c_str());
          return nullptr;
        }
        splices[pfx + vname + "_" + std::to_string(k) + "__"] = it;
      }

      std::string needle = "$" + vname;
      size_t pos = 0;
      while ((pos = find_placeholder(expanded_tmpl, needle, pos)) != std::string_view::npos) {
        size_t end = pos + needle.size();
        // Look ahead for optional separator + `...` (e.g. `$xs + ...` or `$xs...`),
        // without crossing string literals, newlines, closing delimiters, or another `$`.
        size_t dots = std::string::npos;
        for (size_t j = end; j + 3 <= expanded_tmpl.size(); ++j) {
          if (expanded_tmpl[j] == '.' && expanded_tmpl[j + 1] == '.' &&
              expanded_tmpl[j + 2] == '.') {
            dots = j;
            break;
          }
          char ch = expanded_tmpl[j];
          if (ch == '"' || ch == '\n' || ch == ')' || ch == ']' || ch == '}' || ch == '$') {
            break;
          }
        }
        if (dots == std::string::npos) {
          pos = end;
          continue;
        }
        std::string_view between =
            trim_ws(std::string_view(expanded_tmpl).substr(end, dots - end));
        std::string sep = between.empty() ? ", " : (" " + std::string(between) + " ");
        std::string joined;
        if (var_count == 0) {
          if (between == "+") joined = "0";
          else if (between == "*") joined = "1";
        } else {
          for (size_t k = 0; k < var_count; ++k) {
            if (k > 0) joined += sep;
            joined += pfx + vname + "_" + std::to_string(k) + "__";
          }
        }
        expanded_tmpl.replace(pos, (dots + 3) - pos, joined);
        pos += joined.size();
      }
    }

    // 2. Bind fixed slots `$var` -> `<pfx>var__`.
    for (size_t i = 0; i < fixed_count; ++i) {
      const auto &[vname, sclass] = slots[i];
      if (vname.empty()) continue;  // `_` wildcard
      if (!matches_class(items[i], sclass)) {
        diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "syntax_rule class mismatch for $%s:%s (got %s '%s')\n",
                     vname.c_str(), sclass.c_str(), items[i]->symbol.c_str(),
                     items[i]->text.c_str());
        return nullptr;
      }
      std::string repl = pfx + vname + "__";
      splices[repl] = items[i];
      std::string needle = "$" + vname;
      size_t pos = 0;
      while ((pos = find_placeholder(expanded_tmpl, needle, pos)) != std::string_view::npos) {
        expanded_tmpl.replace(pos, needle.size(), repl);
        pos += repl.size();
      }
    }
    return ctx.parse_template("expr", expanded_tmpl, splices);
  };

  register_scoped_macro(syntax_stage_, is_form, std::move(name), std::move(fn));
  return true;
}

bool Workbench::register_guest_macro_stx(macro::MacroExpander &target, bool is_form,
                                         bool is_analysis_stage, std::string name,
                                         syntax::SyntaxObj *body_stx) {
  if (!body_stx) return false;
  if (is_analysis_stage && !is_form && !prims_.has(name)) {
    prims_.register_prim(name, ifa_bridge::PrimitiveHandler{
                                   .transfer =
                                       [](PNode *pn, EntrySet *es) {
                                         ifa_bridge::prim_emit_result(
                                             pn, es, make_abstract_type(sym_int64));
                                       },
                                   .is_functional = true,
                                   .is_visible = true,
                               });
  }
  // Its helpers are gathered at its first use: one declared below it counts
  // (FO-42), as a macro declared below it does.
  const size_t helpers_declared = for_syntax_defs_.size();
  // Body is already parsed at declaration time (locking syntax/precedence and
  // reporting syntax errors immediately). Expansion + LLJIT compilation stay lazy
  // so macros may call other macros declared later in the same module.
  auto cached_mod = std::make_shared<std::shared_ptr<LLVMJitModule>>();
  // Its first use compiles it: that IFA run is named after it (Step 13 R5).
  std::string purpose = std::string(is_analysis_stage ? "analysis-" : "") + (is_form ? "form-macro-jit " : "macro-jit ") + name;
  auto fn = [this, body_stx, helpers_declared, cached_mod = std::move(cached_mod), purpose = std::move(purpose), is_analysis_stage,
             defining = defining_module_](
                syntax::SyntaxObj *call, macro::MacroContext &ctx) -> syntax::SyntaxObj * {
    if (!*cached_mod) {
      ScopedEvalSession compiling_def(this);
      syntax::SyntaxObj *wrapped_stx = wrap_for_syntax_stx(body_stx, helpers_declared);
      if (!wrapped_stx) return {};
      syntax::ScopeAllocator m_scopes;
      syntax::SyntaxObj *mstx = syntax_stage_.expand(
          wrapped_stx, ctx.grammar(), m_scopes, nullptr, 64,
          /*run_hooks=*/false, /*run_module_begin=*/false, ctx.active_grammar_def());
      if (!mstx) return nullptr;
      ifa_bridge::ScopedAnalysisPurpose run_purpose(purpose, defining);
      ifa_bridge::ScopedLowerPhase lower_phase(is_analysis_stage ? ifa_bridge::LowerPhase::AnalysisStage
                                                         : ifa_bridge::LowerPhase::SyntaxStage);
      *cached_mod = ifa_bridge::compile_persistent_i64(mstx, &prims_);
      if (!*cached_mod) return nullptr;
    }
    Workbench *act = active_session();
    parse::GrammarDef *active_gdef =
        ctx.active_grammar_def() ? ctx.active_grammar_def() : &act->grammar_def_;
    ifa_bridge::MetaSession session(call, &ctx, active_gdef);
    session.identifier_kind = act->identifier_kind_fn();
    session.syntax_stage = !is_analysis_stage;
    ifa_bridge::ScopedMetaSession guard(&session);
    int64_t handle = 0;
    if (!ifa_bridge::run_persistent_i64(*cached_mod, &handle)) return nullptr;
    if (session.had_error) return nullptr;
    return session.lookup(handle);
  };
  // Wrap with the defining file's scope so template identifiers resolve to that
  // file's top-level `def`s. This holds for analysis-stage too: the analysis-stage pass walks
  // the syntax-stage output with `expand_head` and adds no scopes of its own, so
  // top-level binders still carry exactly the file scope there.
  register_scoped_macro(target, is_form, std::move(name), std::move(fn));
  return true;
}

void Workbench::rescope_lang_macros(syntax::ScopeAllocator &scopes) {
  if (decl_scope_ == 0) return;
  lang_scope_ = scopes.fresh(syntax::ScopeKind::Lang);
  prims_.add_language_scope(lang_scope_);
  syntax_stage_.add_language_scope(lang_scope_);
  analysis_stage_.add_language_scope(lang_scope_);
  const std::vector<LangMacroReg> regs = lang_macro_regs_;
  for (const LangMacroReg &r : regs) {
    register_scoped_macro(r.is_analysis_stage ? analysis_stage_ : syntax_stage_, r.is_form, r.name, r.fn, lang_scope_);
  }
  for (const LangHookReg &h : lang_hook_regs_) {
    set_hook(h.kind, macro::MacroExpander::with_def_scope(h.fn, lang_scope_));
  }
  install_module_view();
}

void Workbench::install_module_view() {
  if (iface_.restrict_decls) {
    program_decl_grammar_ = parse::GrammarDef();
    build_decl_grammar(program_decl_grammar_, &iface_.allowed_decls);
    restrict_program_decls_ = true;
  }
  if (!iface_.restrict && iface_.provided.empty() && iface_.withheld.empty()) {
    // Nothing hidden. Recorded, so the module's code isn't judged by an
    // importer's view (every module's code is lowered and analysis-stage expanded
    // together, in the entry's session).
    auto open_view = std::make_shared<ifa_bridge::ModuleView>();
    open_view->allows_grammar = !iface_.restrict_decls || iface_.allowed_decls.count("grammar");
    prims_.set_module_view(decl_scope_, open_view);
    prims_.set_default_view(open_view);
    auto open = std::make_shared<macro::MacroExpander::Interface>();
    syntax_stage_.set_module_interface(decl_scope_, open);
    analysis_stage_.set_module_interface(decl_scope_, open);
    module_view_.reset();
    module_macros_.reset();
    return;
  }
  auto view = std::make_shared<ifa_bridge::ModuleView>();
  view->withheld.insert(iface_.withheld.begin(), iface_.withheld.end());
  view->language = iface_.language;
  view->restrict = iface_.restrict;
  view->allows_grammar = !iface_.restrict_decls || iface_.allowed_decls.count("grammar");
  for (const auto &[visible, target] : iface_.provided) view->provided[visible] = target;
  // What the language and the workbench define now: hidden from the
  // program unless provided. Not what the program itself declared outside a
  // module (`--repl`, an embedder's `apply_decl`).
  view->language_names = defined_names();
  for (const std::string &n : program_names_) view->language_names.erase(n);
  for (const char *n : {"true", "false", "__wb_is_variant", "__wb_variant_field",
                        "__wb_closure_capture", "__wb_variable_box", "__wb_set_drop_fn"}) {
    view->language_names.insert(n);
  }
  language_syntax_exts_.clear();
  for (const auto &[n, _] : syntax_exts_) {
    if (!program_names_.count(n)) language_syntax_exts_.insert(n);
  }
  prims_.set_module_view(decl_scope_, view);
  prims_.set_default_view(view);
  auto macros = std::make_shared<macro::MacroExpander::Interface>();
  macros->restrict = view->restrict;
  macros->provided = view->provided;
  macros->hidden = view->language_names;
  macros->withheld = view->withheld;
  if (lang_scope_ != 0) macros->language_scopes.push_back(lang_scope_);
  syntax_stage_.set_module_interface(decl_scope_, macros);
  analysis_stage_.set_module_interface(decl_scope_, macros);
  syntax_stage_.set_interface(macros);
  analysis_stage_.set_interface(macros);
  module_view_ = view;
  module_macros_ = macros;
}

void Workbench::claim_program_name(const std::string &name) {
  if (in_syntax_ext_) return;
  if (loading_lang_depth_ > 0) {
    if (defining_module_) name_origin_[name] = *defining_module_;
    return;
  }
  program_names_.insert(name);
  language_syntax_exts_.erase(name);
  if (module_view_) {
    auto view = std::make_shared<ifa_bridge::ModuleView>(*module_view_);
    view->language_names.erase(name);
    view->withheld.erase(name);
    view->provided.erase(name);
    prims_.set_module_view(decl_scope_, view);
    prims_.set_default_view(view);
    module_view_ = view;
  }
  if (module_macros_) {
    auto macros = std::make_shared<macro::MacroExpander::Interface>(*module_macros_);
    macros->hidden.erase(name);
    macros->withheld.erase(name);
    macros->provided.erase(name);
    syntax_stage_.set_module_interface(decl_scope_, macros);
    analysis_stage_.set_module_interface(decl_scope_, macros);
    syntax_stage_.set_interface(macros);
    analysis_stage_.set_interface(macros);
    module_macros_ = macros;
  }
}

bool Workbench::print_interface(std::string_view lang_name, FILE *out) {
  std::vector<std::string> paths = with_source_dir(lang_search_paths_, ".");
  std::shared_ptr<Workbench> lang = lang_snapshot(lang_name, paths);
  if (!lang) return false;
  const LangInterface &iface = lang->iface_;
  std::string shown = iface.language.empty() ? std::string(lang_name) : iface.language;
  if (!iface.restrict) {
    std::fprintf(out, "%s: no explicit interface: its programs see every name of the language and "
                      "the workbench\n", shown.c_str());
    if (!iface.withheld.empty()) {
      std::fprintf(out, "except minilang's library:");
      for (const std::string &n : iface.withheld) std::fprintf(out, " %s", n.c_str());
      std::fprintf(out, "\n");
    }
    if (iface.provided.empty()) return true;
    std::fprintf(out, "and also:\n");
  } else {
    std::fprintf(out, "%s: explicit interface: its programs see these names (and their own)\n",
                 shown.c_str());
  }
  for (const InspectResult::ProvidedName &r : lang->interface_rows()) {
    std::string what = r.kind + (r.target != r.visible ? " " + r.target : "");
    std::fprintf(out, "  %-24s %-32s from %s\n", r.visible.c_str(), what.c_str(), r.origin.c_str());
  }
  return true;
}

std::vector<InspectResult::ProvidedName> Workbench::interface_rows() const {
  std::vector<std::pair<std::string, std::string>> rows = iface_.provided;
  std::sort(rows.begin(), rows.end());
  rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
  std::vector<InspectResult::ProvidedName> out;
  for (const auto &[visible, target] : rows) {
    InspectResult::ProvidedName r;
    r.visible = visible;
    r.target = std::string(prims_.canonical(target));
    r.kind = name_kind(target);
    std::string origin = name_origin(target);
    r.origin = origin.empty() ? "workbench"
               : origin == "minilang" ? origin
                                      : std::filesystem::path(origin).stem().string();
    out.push_back(std::move(r));
  }
  return out;
}

std::string Workbench::name_kind(const std::string &name) const {
  if (name == "true" || name == "false") return "literal";
  if (const ifa_bridge::AdtVariant *v = prims_.find_variant(name)) {
    return "constructor of " + v->type_name;
  }
  if (syntax_stage_.call_macros().count(name) || analysis_stage_.call_macros().count(name)) return "macro";
  if (syntax_exts_.count(name)) return "syntax extension";
  return "primitive";
}

std::string Workbench::name_origin(const std::string &name) const {
  if (auto it = name_origin_.find(name); it != name_origin_.end()) return it->second;
  // A `use primitive` alias is the workbench's primitive.
  std::string canon(prims_.canonical(name));
  if (canon != name) {
    if (auto it = name_origin_.find(canon); it != name_origin_.end()) return it->second;
  }
  for (const char *n : kMinilangNames) {
    if (name == n) return "minilang";
  }
  return "";
}

CompiledInterface Workbench::interface_report() const {
  CompiledInterface out;
  // With no `.lang`: the default workbench is minilang (§6); the bare base
  // below it withholds minilang's library and stays unnamed.
  out.language = !iface_.language.empty() ? iface_.language
                 : iface_.withheld.empty() ? "minilang"
                                           : "";
  out.restrict = iface_.restrict;
  out.restrict_decls = iface_.restrict_decls;
  out.allowed_decls.assign(iface_.allowed_decls.begin(), iface_.allowed_decls.end());
  auto add = [&](const std::string &name, const std::string &visible) {
    CompiledInterface::Name n;
    n.name = name;
    n.visible = visible;
    std::string canon(prims_.canonical(name));
    if (canon != name) n.canonical = canon;
    n.kind = name_kind(name);
    if (n.kind == "primitive") {
      if (const ifa_bridge::PrimitiveHandler *h = prims_.find(canon)) {
        switch (h->phase) {
          case ifa_bridge::PrimPhase::Any: n.phase = "run time"; break;
          case ifa_bridge::PrimPhase::Syntax: n.phase = "syntax"; break;
          case ifa_bridge::PrimPhase::Analysis: n.phase = "analysis"; break;
          case ifa_bridge::PrimPhase::Transfer: n.phase = "transfer"; break;
        }
      }
    }
    n.origin = name_origin(name);
    out.names.push_back(std::move(n));
  };
  // As `install_module_view` builds the module's view: what the language and
  // the workbench define, less what the program itself declared.
  std::unordered_set<std::string> defined = defined_names();
  for (const std::string &n : program_names_) defined.erase(n);
  defined.insert("true");
  defined.insert("false");
  std::unordered_set<std::string> provided_targets;
  for (const auto &[visible, target] : iface_.provided) {
    provided_targets.insert(target);
    add(target, visible);
  }
  for (const std::string &n : defined) {
    bool hidden = iface_.restrict ? !provided_targets.count(n) : iface_.withheld.count(n) > 0;
    // Under an explicit interface a provided name shows only as provided;
    // without one, a renamed name is visible under its own name too (and
    // `unique` below drops a `provide n` row's twin).
    if (iface_.restrict && !hidden) continue;
    if (hidden && provided_targets.count(n)) continue;
    add(n, hidden ? "" : n);
  }
  std::sort(out.names.begin(), out.names.end(),
            [](const CompiledInterface::Name &a, const CompiledInterface::Name &b) {
              if (a.visible.empty() != b.visible.empty()) return b.visible.empty();
              const std::string &ka = a.visible.empty() ? a.name : a.visible;
              const std::string &kb = b.visible.empty() ? b.name : b.visible;
              return ka != kb ? ka < kb : a.name < b.name;
            });
  out.names.erase(std::unique(out.names.begin(), out.names.end(),
                              [](const CompiledInterface::Name &a, const CompiledInterface::Name &b) {
                                return a.name == b.name && a.visible == b.visible;
                              }),
                  out.names.end());
  return out;
}

bool Workbench::apply_allow(const parse::CstNode *d) {
  if (loading_lang_depth_ == 0) {
    diag::emitf(diag::Severity::Error, "workbench", decl_range(d),
                "'allow declarations' is a .lang declaration\n");
    return false;
  }
  if (!frame_has_allow_) {
    iface_.restrict_decls = true;
    iface_.allowed_decls.clear();
    frame_has_allow_ = true;
  }
  static const std::set<std::string> kKinds = {
      "import", "import_syntax", "export", "type", "syntax_rule", "macro", "form_macro",
      "analysis_macro", "analysis_form_macro", "for_syntax", "check", "grammar", "syntax_ext",
      "hook", "prim"};
  std::vector<const parse::CstNode *> items;
  collect_cst_sym(d, "allow_item", items);
  for (const parse::CstNode *item : items) {
    std::string kind(trim_ws(item->text));
    if (kind == "none") continue;
    if (kind == "inherited") {
      if (frame_parent_iface_) {
        if (!frame_parent_iface_->restrict_decls) iface_.restrict_decls = false;
        iface_.allowed_decls.insert(frame_parent_iface_->allowed_decls.begin(),
                                    frame_parent_iface_->allowed_decls.end());
      }
      continue;
    }
    if (!kKinds.count(kind)) {
      diag::emitf(diag::Severity::Error, "workbench", decl_range(item),
                  "'%s' is not a kind of declaration (import, export, type, syntax_rule, macro, "
                  "form_macro, analysis_macro, analysis_form_macro, for_syntax, check, grammar, "
                  "syntax_ext, hook, prim)\n",
                  kind.c_str());
      return false;
    }
    iface_.allowed_decls.insert(kind);
  }
  return true;
}

// After a program's top-level form failed to parse: when it starts with a
// declaration its language doesn't allow, a note says so (Step 15 M3).
// Every name this workbench defines: primitives, constructors, call macros
// and syntax extensions.
std::unordered_set<std::string> Workbench::defined_names() const {
  std::unordered_set<std::string> out;
  for (std::string &n : prims_.names()) out.insert(std::move(n));
  for (const ifa_bridge::AdtDef &adt : prims_.adts()) {
    for (const ifa_bridge::AdtVariant &v : adt.variants) out.insert(v.name);
  }
  for (const auto &[n, _] : syntax_stage_.call_macros()) out.insert(n);
  for (const auto &[n, _] : analysis_stage_.call_macros()) out.insert(n);
  for (const auto &[n, _] : syntax_exts_) out.insert(n);
  return out;
}

// The kind (`prim`, `macro`, `analysis_macro`, …) of the declaration `rest`
// starts with, under the full declaration grammar, or "".
std::string Workbench::declaration_kind(std::string_view rest) const {
  auto full = cache_->compile_or_get(decl_grammar_);
  if (!full) return {};
  size_t consumed = 0;
  parse::CstNode *cst = full->parse_prefix(rest, &consumed, "decl", /*quiet=*/true);
  if (!cst || consumed == 0) return {};
  const parse::CstNode *head =
      (cst->symbol == "decl" && cst->children.size() == 1) ? cst->children[0] : cst;
  if (const parse::CstNode *kw = find_cst_sym(head, "macro_kw")) {
    return std::string(trim_ws(kw->text));
  }
  if (!head->children.empty()) return std::string(trim_ws(head->children[0]->text));
  return {};
}

bool Workbench::program_may_declare(std::string_view src) const {
  if (!iface_.restrict_decls) return true;
  std::string kind = declaration_kind(src);
  return !kind.empty() && iface_.allowed_decls.count(kind);
}

void Workbench::note_disallowed_declaration(std::string_view rest, diag::SourceRange at) {
  if (!restrict_program_decls_) return;
  std::string kind = declaration_kind(rest);
  if (kind.empty() || iface_.allowed_decls.count(kind)) return;
  std::string lang = iface_.language.empty() ? "this language's" : iface_.language;
  diag::emitf(diag::Severity::Note, "workbench", at, "'%s' declarations are not available in %s programs\n",
              kind.c_str(), lang.c_str());
}

bool Workbench::apply_provide(const parse::CstNode *d) {
  if (loading_lang_depth_ == 0) {
    diag::emitf(diag::Severity::Error, "workbench", decl_range(d), "'provide' is a .lang declaration\n");
    return false;
  }
  if (!frame_has_provide_) {
    iface_.restrict = true;
    iface_.provided.clear();
    iface_.withheld.clear();
    frame_has_provide_ = true;
  }
  std::vector<const parse::CstNode *> items;
  collect_cst_sym(d, "provide_item", items);
  auto is_special = [](const std::string &n) {
    return n == "__wb_is_variant" || n == "__wb_variant_field" || n == "__wb_closure_capture" ||
           n == "__wb_variable_box";
  };
  for (const parse::CstNode *item : items) {
    std::vector<const parse::CstNode *> ids;
    collect_cst_sym(item, "ident", ids);
    if (ids.empty()) return false;
    const std::string &name = ids[0]->text;
    const std::string &visible = ids.size() > 1 ? ids[1]->text.str() : name;
    if (ids.size() == 1 && name == "none") continue;
    if (ids.size() == 1 && name == "inherited") {
      if (frame_parent_iface_) {
        if (!frame_parent_iface_->restrict) {
          iface_.restrict = false;
          iface_.withheld.insert(frame_parent_iface_->withheld.begin(),
                                 frame_parent_iface_->withheld.end());
        }
        for (const auto &e : frame_parent_iface_->provided) iface_.provided.push_back(e);
      }
      continue;
    }
    // A type: all of its constructors.
    if (const ifa_bridge::AdtDef *adt = prims_.find_adt(name)) {
      if (visible != name) {
        diag::emitf(diag::Severity::Error, "workbench", decl_range(ids[1]),
                    "a type can't be provided under another name; provide its constructors\n");
        return false;
      }
      for (const ifa_bridge::AdtVariant &v : adt->variants) iface_.provided.emplace_back(v.name, v.name);
      continue;
    }
    if (prims_.find_variant(name) && visible != name) {
      diag::emitf(diag::Severity::Error, "workbench", decl_range(ids[1]),
                  "constructor '%s' can't be provided under another name\n", name.c_str());
      return false;
    }
    std::string canonical(prims_.canonical(name));
    bool known = name == "true" || name == "false" || prims_.has(canonical) || is_special(canonical) ||
                 prims_.find_variant(name) || syntax_stage_.call_macros().count(name) ||
                 analysis_stage_.call_macros().count(name) || syntax_exts_.count(name);
    if (!known) {
      diag::emitf(diag::Severity::Error, "workbench", decl_range(ids[0]),
                  "'%s' is not defined by this language, so it can't be provided\n", name.c_str());
      return false;
    }
    iface_.provided.emplace_back(visible, name);
  }
  return true;
}

std::vector<uint32_t> Workbench::module_visibility(syntax::ScopeId scope) const {
  std::vector<uint32_t> out{scope};
  if (lang_scope_ != 0 && scope == decl_scope_) out.push_back(lang_scope_);
  return out;
}

void Workbench::register_scoped_macro(macro::MacroExpander &target, bool is_form, std::string name,
                                      macro::MacroFn fn, std::optional<syntax::ScopeId> def_scope) {
  if (loading_lang_depth_ > 0) {
    lang_macro_names_.insert(name);
    lang_macro_regs_.push_back(LangMacroReg{.is_analysis_stage = &target == &analysis_stage_,
                                            .is_form = is_form,
                                            .name = name,
                                            .fn = fn});
  }
  if (recording_ext_macros_ && &target == &syntax_stage_) {
    recording_ext_macros_->push_back(
        LangMacroReg{.is_analysis_stage = false, .is_form = is_form, .name = name, .fn = fn});
  }
  macro::MacroFn scoped_fn =
      macro::MacroExpander::with_def_scope(std::move(fn), def_scope.value_or(decl_scope_));
  if (recording_ext_syntax_stage_ && &target == &syntax_stage_) {
    if (is_form) {
      recording_ext_syntax_stage_->register_form_macro(name, scoped_fn);
    } else {
      recording_ext_syntax_stage_->register_call_macro(name, scoped_fn);
    }
  }
  if (is_form) {
    target.register_form_macro(std::move(name), std::move(scoped_fn));
  } else {
    if (decl_scope_ != 0 && &target == &syntax_stage_) declared_call_macros_.push_back(name);
    target.register_call_macro(std::move(name), std::move(scoped_fn));
  }
}

void Workbench::register_guest_macro_impl(macro::MacroExpander &target, bool is_form,
                                          bool is_analysis_stage, std::string name,
                                          std::string guest_src) {
  auto gram = compiled_grammar();
  if (!gram) return;
  parse::CstNode *cst = gram->parse(guest_src, "expr");
  if (!cst) return;
  register_guest_macro_stx(target, is_form, is_analysis_stage, std::move(name),
                           syntax::SyntaxObj::from_cst(cst));
}

void Workbench::register_guest_syntax_macro(std::string name, std::string guest_src) {
  register_guest_macro_impl(syntax_stage_, false, false, std::move(name), std::move(guest_src));
}

void Workbench::register_guest_analysis_macro(std::string name, std::string guest_src) {
  register_guest_macro_impl(analysis_stage_, false, true, std::move(name), std::move(guest_src));
}

void Workbench::register_guest_syntax_form_macro(std::string symbol_name, std::string guest_src) {
  register_guest_macro_impl(syntax_stage_, true, false, std::move(symbol_name), std::move(guest_src));
}

void Workbench::register_guest_analysis_form_macro(std::string symbol_name, std::string guest_src) {
  register_guest_macro_impl(analysis_stage_, true, true, std::move(symbol_name), std::move(guest_src));
}

bool Workbench::register_static_check_stx(std::string target_name, syntax::SyntaxObj *body_stx,
                                          CheckKind kind, std::vector<std::string> ops) {
  if (!body_stx) return false;
  // Its helpers are gathered at its first use: one declared below it counts
  // (FO-42), as a macro declared below it does.
  const size_t helpers_declared = for_syntax_defs_.size();
  auto cached_mod = std::make_shared<std::shared_ptr<LLVMJitModule>>();
  StaticCheckFn fn = [this, body_stx, helpers_declared, cached_mod = std::move(cached_mod),
                      purpose = "check-jit " + target_name, defining = defining_module_](
                         syntax::SyntaxObj *node, macro::MacroContext &ctx) -> bool {
    if (!*cached_mod) {
      ScopedEvalSession compiling_def(this);
      syntax::SyntaxObj *wrapped_stx = wrap_for_syntax_stx(body_stx, helpers_declared);
      if (!wrapped_stx) return {};
      syntax::ScopeAllocator m_scopes;
      syntax::SyntaxObj *mstx = syntax_stage_.expand(
          wrapped_stx, ctx.grammar(), m_scopes, nullptr, 64,
          /*run_hooks=*/false, /*run_module_begin=*/false, ctx.active_grammar_def());
      if (!mstx) return false;
      ifa_bridge::ScopedAnalysisPurpose run_purpose(purpose, defining);
      ifa_bridge::ScopedLowerPhase lower_phase(ifa_bridge::LowerPhase::AnalysisStage);
      *cached_mod = ifa_bridge::compile_persistent_i64(mstx, &prims_);
      if (!*cached_mod) return false;
    }
    Workbench *act = active_session();
    parse::GrammarDef *active_gdef =
        ctx.active_grammar_def() ? ctx.active_grammar_def() : &act->grammar_def_;
    ifa_bridge::MetaSession session(node, &ctx, active_gdef);
    session.identifier_kind = act->identifier_kind_fn();
    ifa_bridge::ScopedMetaSession guard(&session);
    int64_t unused = 0;
    if (!ifa_bridge::run_persistent_i64(*cached_mod, &unused)) return false;
    return !session.had_error;
  };
  static_checks_[std::move(target_name)].push_back(
      StaticCheckEntry{kind, std::move(fn), /*from_lang=*/loading_lang_depth_ > 0, std::move(ops)});
  return true;
}

void Workbench::register_static_check(std::string target_name, std::string guest_src) {
  auto gram = compiled_grammar();
  if (!gram) return;
  parse::CstNode *cst = gram->parse(guest_src, "expr");
  if (!cst) return;
  register_static_check_stx(std::move(target_name), syntax::SyntaxObj::from_cst(cst));
}

namespace {

bool set_hook_on(macro::MacroExpander &target, std::string_view kind, macro::MacroFn fn) {
  if (kind == "module_begin") target.set_module_begin_hook(std::move(fn));
  else if (kind == "datum") target.set_datum_hook(std::move(fn));
  else if (kind == "app") target.set_app_hook(std::move(fn));
  else if (kind == "field") target.set_field_hook(std::move(fn));
  else if (kind == "record") target.set_record_hook(std::move(fn));
  else if (kind == "ident") target.set_ident_hook(std::move(fn));
  else if (kind == "lambda") target.set_lambda_hook(std::move(fn));
  else return false;
  return true;
}

}  // namespace

bool Workbench::register_guest_hook_stx(std::string_view hook_kind, syntax::SyntaxObj *body_stx) {
  if (!body_stx) return false;
  // `hook analysis_record` / `analysis_field` / `analysis_datum` / `analysis_app`
  // (Step 16 M5): an analysis hook. It runs once, in a round of its own after
  // The analysis stage's final round, and reads that program's analysis.
  const bool is_analysis_stage = hook_kind.starts_with("analysis_");
  if (is_analysis_stage && hook_kind == "analysis_module_begin") return false;
  // Its helpers are gathered at its first use: one declared below it counts
  // (FO-42), as a macro declared below it does.
  const size_t helpers_declared = for_syntax_defs_.size();
  auto cached_mod = std::make_shared<std::shared_ptr<LLVMJitModule>>();
  auto fn = [this, body_stx, helpers_declared, cached_mod = std::move(cached_mod),
             purpose = "hook-jit " + std::string(hook_kind), is_analysis_stage, defining = defining_module_](
                syntax::SyntaxObj *node, macro::MacroContext &ctx) -> syntax::SyntaxObj * {
    if (!*cached_mod) {
      ScopedEvalSession compiling_def(this);
      syntax::SyntaxObj *wrapped_stx = wrap_for_syntax_stx(body_stx, helpers_declared);
      if (!wrapped_stx) return {};
      syntax::ScopeAllocator m_scopes;
      syntax::SyntaxObj *mstx = syntax_stage_.expand(
          wrapped_stx, ctx.grammar(), m_scopes, nullptr, 64,
          /*run_hooks=*/false, /*run_module_begin=*/false, ctx.active_grammar_def());
      if (!mstx) return nullptr;
      ifa_bridge::ScopedAnalysisPurpose run_purpose(purpose, defining);
      ifa_bridge::ScopedLowerPhase lower_phase(is_analysis_stage ? ifa_bridge::LowerPhase::AnalysisStage
                                                         : ifa_bridge::LowerPhase::SyntaxStage);
      *cached_mod = ifa_bridge::compile_persistent_i64(mstx, &prims_);
      if (!*cached_mod) return nullptr;
    }
    Workbench *act = active_session();
    parse::GrammarDef *active_gdef =
        ctx.active_grammar_def() ? ctx.active_grammar_def() : &act->grammar_def_;
    ifa_bridge::MetaSession session(node, &ctx, active_gdef);
    session.identifier_kind = act->identifier_kind_fn();
    session.syntax_stage = !is_analysis_stage;
    ifa_bridge::ScopedMetaSession guard(&session);
    int64_t handle = 0;
    if (!ifa_bridge::run_persistent_i64(*cached_mod, &handle)) return nullptr;
    if (session.had_error) return nullptr;
    return session.lookup(handle);
  };

  if (recording_ext_syntax_stage_ && !is_analysis_stage) {
    set_hook_on(*recording_ext_syntax_stage_, hook_kind, fn);
  }
  if (!set_hook(hook_kind, fn)) return false;
  if (loading_lang_depth_ > 0) {
    lang_hook_regs_.push_back(LangHookReg{.kind = std::string(hook_kind), .fn = std::move(fn)});
  }
  return true;
}

bool Workbench::set_hook(std::string_view kind, macro::MacroFn fn) {
  constexpr std::string_view kAnalysisPrefix = "analysis_";
  if (kind.starts_with(kAnalysisPrefix)) {
    kind.remove_prefix(kAnalysisPrefix.size());
    return kind != "module_begin" && set_hook_on(analysis_stage_, kind, std::move(fn));
  }
  // An identifier hook needs the expanded program's binders (FO-43).
  if (kind == "ident" || kind == "lambda") return false;
  return set_hook_on(syntax_stage_, kind, std::move(fn));
}

bool Workbench::register_guest_hook(std::string_view hook_kind, std::string guest_src) {
  auto gram = compiled_grammar();
  if (!gram) return false;
  parse::CstNode *cst = gram->parse(guest_src, "expr");
  if (!cst) return false;
  return register_guest_hook_stx(hook_kind, syntax::SyntaxObj::from_cst(cst));
}

bool Workbench::register_guest_prim_stx(std::string name, std::string c_sym,
                                        syntax::SyntaxObj *transfer_stx, std::string sig,
                                        bool pure) {
  if (loading_lang_depth_ > 0) lang_prim_names_.insert(name);
  std::shared_ptr<LLVMJitModule> jit_tfn;
  if (transfer_stx) {
    auto gram = compiled_grammar();
    if (!gram) return false;
    syntax::SyntaxObj *wrapped = wrap_for_syntax_stx(transfer_stx);
    if (!wrapped) return false;
    syntax::ScopeAllocator t_scopes;
    syntax::SyntaxObj *tstx =
        syntax_stage_.expand(wrapped, *gram, t_scopes, nullptr, 64, /*run_hooks=*/false);
    if (!tstx) return false;
    ifa_bridge::ScopedAnalysisPurpose run_purpose("prim-transfer " + name, defining_module_);
    ifa_bridge::ScopedLowerPhase lower_phase(ifa_bridge::LowerPhase::Transfer);
    jit_tfn = ifa_bridge::compile_persistent_i64(tstx, &prims_);
    if (!jit_tfn) return false;
  }

  ifa_bridge::PrimitiveHandler handler;
  handler.is_functional = true;
  handler.is_visible = true;
  handler.may_have_effects = !pure;

  // The signature's types (Step 16, M0): `params` one letter per
  // parameter, `ret` the result's; `has_sig` false keeps the old behaviour.
  const bool has_sig = !sig.empty();
  const std::string params = has_sig ? sig.substr(0, sig.find(':')) : std::string();
  const char ret = has_sig ? sig.back() : 'i';

  if (jit_tfn) {
    handler.transfer = [jit_tfn](PNode *pn, EntrySet *es) {
      ifa_bridge::TransferSession session{pn, es};
      ifa_bridge::ScopedTransferSession guard(&session);
      ifa_bridge::run_persistent_i64(jit_tfn);
    };
  } else {
    // IFA's builtin type Syms are made per analysis: look them up per call.
    handler.transfer = [ret](PNode *pn, EntrySet *es) {
      Sym *t = ret == 'f'   ? sym_float64
               : ret == 's' ? sym_string
               : ret == 'b' ? sym_bool
               : ret == 'v' ? sym_void
                            : sym_int64;
      ifa_bridge::prim_emit_result(pn, es, make_abstract_type(t));
    };
  }

  if (has_sig) handler.arity = static_cast<int>(params.size());
  if (has_sig) {
    // An argument must be of its parameter's type; an int64 is also a
    // float64 (it is converted at the call). The count is checked when the
    // call is lowered (`arity`).
    handler.check = [params](PNode *pn, EntrySet *es) {
      if (pn->lvals.n < 1) return;
      AVar *result = make_AVar(pn->lvals[0], es);
      const int nargs = std::min(pn->rvals.n - 2, static_cast<int>(params.size()));
      for (int i = 0; i < nargs; ++i) {
        AVar *a = make_AVar(pn->rvals[2 + i], es);
        if (!a || !a->out) continue;
        for (CreationSet *cs : *a->out) {
          if (!cs || !cs->sym) continue;
          Sym *t = cs->sym->type ? cs->sym->type : cs->sym;
          bool is_int = t == sym_int64 || t == sym_int || t->num_kind == IF1_NUM_KIND_INT;
          bool is_float = t->num_kind == IF1_NUM_KIND_FLOAT;
          bool is_bool = t == sym_bool;
          bool ok = params[i] == 'f'   ? (is_int || is_float) && !is_bool
                    : params[i] == 's' ? (cs->sym == sym_string || t == sym_string)
                    : params[i] == 'b' ? is_bool
                                       : is_int && !is_bool;
          if (!ok) {
            type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, a, a->out, result);
            break;
          }
        }
      }
    };
  }

  if (c_sym.empty()) {
    // A type only: a call left for code generation is an error (its
    // analysis_macro should have replaced it).
    handler.emit_llvm = [name](PNode *pn, Fun * /*f*/) {
      codegen_fail(pn, "'%s' has no run-time definition: it is a type for an analysis_macro of that "
                   "name, which left this call in place", name.c_str());
    };
    prims_.register_prim(std::move(name), std::move(handler));
    return true;
  }

  handler.transfer = [transfer = std::move(handler.transfer)](PNode *pn, EntrySet *es) {
    ifa_bridge::prim_uses_closures(pn, es);
    transfer(pn, es);
  };
  // C may call a function passed to it (Step 18 W7: Own's thread spawn).
  handler.calls_functions = true;
  handler.emit_llvm = [sym_name = std::move(c_sym), has_sig, params, ret](PNode *pn, Fun * /*f*/) {
    llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
    llvm::Type *f64_ty = llvm::Type::getDoubleTy(*TheContext);
    llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
    llvm::Type *i1_ty = llvm::Type::getInt1Ty(*TheContext);
    llvm::Type *void_ty = llvm::Type::getVoidTy(*TheContext);
    auto llvm_of = [&](char t) -> llvm::Type * {
      return t == 'f'   ? f64_ty
             : t == 's' ? ptr_ty
             : t == 'b' ? i1_ty
             : t == 'v' ? void_ty
                        : i64_ty;
    };
    std::vector<llvm::Type *> param_tys;
    std::vector<llvm::Value *> args;
    for (int i = 2; i < pn->rvals.n; ++i) {
      llvm::Value *v = llvm_emit_get_var(pn->rvals[i]);
      if (!v) return;
      if (has_sig && static_cast<size_t>(i - 2) < params.size()) {
        llvm::Type *want = llvm_of(params[static_cast<size_t>(i - 2)]);
        if (want == f64_ty && v->getType()->isIntegerTy()) {
          v = Builder->CreateSIToFP(v, f64_ty);
        } else if (want == f64_ty && v->getType()->isFloatingPointTy() && !v->getType()->isDoubleTy()) {
          v = Builder->CreateFPExt(v, f64_ty);
        } else if (want == i64_ty && v->getType()->isIntegerTy() && !v->getType()->isIntegerTy(64)) {
          v = Builder->CreateSExt(v, i64_ty);
        } else if (want == i1_ty && v->getType()->isIntegerTy() && !v->getType()->isIntegerTy(1)) {
          v = Builder->CreateICmpNE(v, llvm::ConstantInt::get(v->getType(), 0));
        }
      }
      args.push_back(v);
      param_tys.push_back(v->getType());
    }
    llvm::FunctionType *ft = llvm::FunctionType::get(llvm_of(ret), param_tys, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction(sym_name, ft);
    llvm::CallInst *call = Builder->CreateCall(ft, fn.getCallee(), args, ret == 'v' ? "" : "fprim");
    // A C `bool` is passed and returned zero-extended (the C ABI).
    auto *decl = llvm::dyn_cast<llvm::Function>(fn.getCallee());
    for (unsigned i = 0; i < param_tys.size(); ++i) {
      if (!param_tys[i]->isIntegerTy(1)) continue;
      call->addParamAttr(i, llvm::Attribute::ZExt);
      if (decl) decl->addParamAttr(i, llvm::Attribute::ZExt);
    }
    if (ret == 'v') return;  // no value (Step 14 C2)
    llvm::Value *res = call;
    if (ret == 'b') {
      call->addRetAttr(llvm::Attribute::ZExt);
      if (decl) decl->addRetAttr(llvm::Attribute::ZExt);
      llvm::Type *dst_ty = llvm_emit_type(sym_bool);
      if (dst_ty && dst_ty != res->getType()) res = Builder->CreateZExt(res, dst_ty);
    }
    if (pn->lvals.n > 0) llvm_emit_put_result(pn->lvals[0], res);
  };

  prims_.register_prim(std::move(name), std::move(handler));
  return true;
}

bool Workbench::register_guest_prim(std::string name, std::string c_sym, std::string transfer_src) {
  syntax::SyntaxObj *tstx = nullptr;
  if (!transfer_src.empty()) {
    auto gram = compiled_grammar();
    if (!gram) return false;
    parse::CstNode *cst = gram->parse(transfer_src, "expr");
    if (!cst) return false;
    tstx = syntax::SyntaxObj::from_cst(cst);
  }
  return register_guest_prim_stx(std::move(name), std::move(c_sym), tstx);
}

std::shared_ptr<parse::DynamicGrammar> Workbench::compiled_grammar() {
  return cache_->compile_or_get(grammar_def_);
}

namespace {

void advance_line_col(std::string_view chunk, int &line, int &col) {
  for (char c : chunk) {
    if (c == '\n') {
      ++line;
      col = 0;
    } else {
      ++col;
    }
  }
}

// Reports a syntax error in the top-level form at the start of `rest`.
// Parsing the whole remainder as `stmts` (`stmt (';' stmt)*`) puts the error
// where the form actually breaks, instead of where a shorter `stmt` / `expr`
// prefix happened to end (which, with unreserved keywords, can be just the
// leading keyword parsed as an identifier).
//
// `fallback_msg` is reported when `rest` does parse as `stmts`, i.e. the form
// is well-formed but not acceptable where it appears.
void report_top_level_form_error(const parse::DynamicGrammar &gram, std::string_view rest,
                                 int line, int col, const char *file,
                                 const char *fallback_msg = "expected ';' between top-level forms") {
  std::string_view start;
  if (gram.has_start_symbol("stmts")) {
    start = "stmts";
  } else if (gram.has_start_symbol("stmt")) {
    start = "stmt";
  }
  if (gram.parse(rest, start, /*quiet=*/true) == nullptr) {
    (void)gram.parse(rest, start, /*quiet=*/false, line - 1, col);
    return;
  }
  diag::emitf(diag::Severity::Error, "syntax", diag::SourceRange{file, line, col}, "%s\n",
              fallback_msg);
}

std::string_view skip_ws_tracking(std::string_view sv, int &line, int &col) {
  size_t i = 0;
  while (i < sv.size() && std::isspace(static_cast<unsigned char>(sv[i]))) ++i;
  advance_line_col(sv.substr(0, i), line, col);
  return sv.substr(i);
}

// The parser's decisions for a form parsed at (form_line, form_col), moved
// into the file's coordinates as offset_syntax_loc moves its nodes.
std::vector<parse::ParseChoice> choices_at(std::optional<parse::ScopedParseChoices> &collected,
                                           int form_line, int form_col) {
  std::vector<parse::ParseChoice> out;
  if (!collected) return out;
  out = std::move(collected->choices);
  for (parse::ParseChoice &c : out) {
    if (c.line == 1) c.col += form_col;
    if (c.end_line == 1) c.end_col += form_col;
    c.line += form_line - 1;
    c.end_line += form_line - 1;
  }
  return out;
}

void offset_syntax_loc(syntax::SyntaxObj *node, int line_delta, int first_line_col_delta) {
  if (!node) return;
  if (node->line == 1) node->col += first_line_col_delta;
  node->line += line_delta;
  if (node->end_line > 0) {
    if (node->end_line == 1) node->end_col += first_line_col_delta;
    node->end_line += line_delta;
  }
  for (syntax::SyntaxObj *c : node->children) {
    offset_syntax_loc(c, line_delta, first_line_col_delta);
  }
}

// A grammar rule's right-hand side with the Step 15 M1 annotations written
// as DParser modifiers: `left(10)` -> `$left 10`, `op_left(20)` ->
// `$binary_op_left 20`, `nonassoc(5)` -> `5` (a priority with no
// associativity is DParser's non-associative one). Quoted text is kept.
std::string grammar_annotations_to_dparser(std::string_view rhs) {
  static const std::pair<std::string_view, std::string_view> kAnnotations[] = {
      {"left", "$left"},
      {"right", "$right"},
      {"binary_left", "$binary_left"},
      {"binary_right", "$binary_right"},
      {"unary_left", "$unary_left"},
      {"unary_right", "$unary_right"},
      {"nonassoc", ""},
      {"op_left", "$binary_op_left"},
      {"op_right", "$binary_op_right"},
      {"unary_op_left", "$unary_op_left"},
      {"unary_op_right", "$unary_op_right"},
  };
  auto is_ident_char = [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
  };
  std::string out;
  size_t i = 0;
  while (i < rhs.size()) {
    char c = rhs[i];
    if (c == '\'' || c == '"') {
      size_t j = i + 1;
      while (j < rhs.size() && rhs[j] != c) j += (rhs[j] == '\\') ? 2 : 1;
      j = std::min(j + 1, rhs.size());
      out.append(rhs.substr(i, j - i));
      i = j;
      continue;
    }
    if (is_ident_char(c) && (i == 0 || !is_ident_char(rhs[i - 1]))) {
      size_t j = i;
      while (j < rhs.size() && is_ident_char(rhs[j])) ++j;
      std::string_view word = rhs.substr(i, j - i);
      for (const auto &[name, modifier] : kAnnotations) {
        if (word != name) continue;
        size_t k = j;
        while (k < rhs.size() && std::isspace(static_cast<unsigned char>(rhs[k]))) ++k;
        if (k >= rhs.size() || rhs[k] != '(') break;
        size_t close = rhs.find(')', k);
        if (close == std::string_view::npos) break;
        std::string_view num = trim_ws(rhs.substr(k + 1, close - k - 1));
        if (num.empty()) break;
        out.append(modifier);
        if (!modifier.empty()) out.push_back(' ');
        out.append(num);
        i = close + 1;
        word = {};
        break;
      }
      if (!word.empty()) {
        out.append(word);
        i = j;
      }
      continue;
    }
    out.push_back(c);
    ++i;
  }
  return out;
}

void set_missing_file(syntax::SyntaxObj *node, const char *file) {
  if (!node) return;
  if (!node->file) node->file = file;
  for (syntax::SyntaxObj *c : node->children) set_missing_file(c, file);
}

}  // namespace

bool Workbench::eval_i64(std::string_view src, int64_t *out_result, const EvalOptions &opts,
                         ifa_bridge::CompileInfo *out_info) {
  return eval_impl(src, out_result, nullptr, opts, out_info, nullptr);
}

bool Workbench::eval_value(std::string_view src, ifa_bridge::EvalValue *out_value,
                           const EvalOptions &opts, ifa_bridge::CompileInfo *out_info) {
  return eval_impl(src, nullptr, out_value, opts, out_info, nullptr);
}

bool Workbench::build_aot(std::string_view src, const std::string &output_path,
                          bool emit_llvm_only, const EvalOptions &opts) {
  std::string ll_path;
  if (emit_llvm_only) {
    ll_path = output_path;
  } else {
    const char *tmpdir = std::getenv("TMPDIR");
    std::string dir = (tmpdir && *tmpdir) ? tmpdir : "/tmp";
    if (!dir.empty() && dir.back() == '/') dir.pop_back();
    std::string tmpl = dir + "/langwb_XXXXXX.ll";
    int fd = ::mkstemps(tmpl.data(), 3);
    if (fd < 0) {
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "cannot create temporary LLVM IR file in '%s'\n", dir.c_str());
      return false;
    }
    ::close(fd);
    ll_path = std::move(tmpl);
  }
  if (!eval_impl(src, nullptr, nullptr, opts, nullptr, &ll_path)) {
    if (!emit_llvm_only) std::filesystem::remove(ll_path);
    return false;
  }
  if (emit_llvm_only) return true;

  // Locate liblangwb_rt.a: prefer next to the running `langwb` executable, then
  // fall back to compile-time LANGWB_RT_LIB and the current working directory.
  std::string rt_lib;
  {
    std::filesystem::path exe_dir = executable_dir();
    if (!exe_dir.empty() && std::filesystem::exists(exe_dir / "liblangwb_rt.a")) {
      rt_lib = (exe_dir / "liblangwb_rt.a").string();
    }
  }
#ifdef LANGWB_RT_LIB
  if (rt_lib.empty() && std::filesystem::exists(LANGWB_RT_LIB)) {
    rt_lib = LANGWB_RT_LIB;
  }
#endif
  if (rt_lib.empty() && std::filesystem::exists("liblangwb_rt.a")) {
    rt_lib = "liblangwb_rt.a";
  }
  // Step 19: a language with no collector links the runtime built without
  // it, and no libgc.
  const bool no_collector = prims_.no_collector() || ifa_bridge::last_program_no_collector();
  if (no_collector && !rt_lib.empty()) {
    std::string nc = (std::filesystem::path(rt_lib).parent_path() / "liblangwb_rt_nc.a").string();
#ifdef LANGWB_RT_NC_LIB
    if (!std::filesystem::exists(nc) && std::filesystem::exists(LANGWB_RT_NC_LIB)) nc = LANGWB_RT_NC_LIB;
#endif
    if (!std::filesystem::exists(nc)) {
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{},
                  "AOT runtime archive 'liblangwb_rt_nc.a' (no collector) not found\n");
      std::filesystem::remove(ll_path);
      return false;
    }
    rt_lib = nc;
  }
  if (rt_lib.empty()) {
    diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "AOT runtime archive 'liblangwb_rt.a' not found\n");
    std::filesystem::remove(ll_path);
    return false;
  }

  // The clang of the LLVM this binary links (LANGWB_CLANG): the .ll is that
  // LLVM's text, which an older clang may not parse. $LANGWB_CLANG overrides;
  // `clang` on PATH is the fallback.
  std::string clang = "clang";
  if (const char *env = std::getenv("LANGWB_CLANG"); env && *env) {
    clang = env;
  }
#ifdef LANGWB_CLANG
  else if (std::filesystem::exists(LANGWB_CLANG)) {
    clang = LANGWB_CLANG;
  }
#endif

  std::vector<std::string> args = {
      clang,
      "-O2",
      "-Wno-override-module",
      ll_path,
      rt_lib,
      "-o",
      output_path,
      "-L/opt/homebrew/lib",
      "-L/usr/local/lib",
      "-lm",  // libm primitives (`prim sqrt c_call "sqrt" (float64) -> float64;`)
      "-lpthread",
  };
  if (!no_collector) args.push_back("-lgc");
  std::vector<char *> argv;
  argv.reserve(args.size() + 1);
  for (auto &a : args) argv.push_back(a.data());
  argv.push_back(nullptr);

  GC_atfork_prepare();
  pid_t pid = ::fork();
  if (pid < 0) {
    GC_atfork_parent();
    diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "fork() failed invoking clang\n");
    std::filesystem::remove(ll_path);
    return false;
  }
  if (pid == 0) {
    GC_atfork_child();
    ::execvp(clang.c_str(), argv.data());
    const char msg[] = "langwb: failed to exec clang\n";
    (void)::write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(127);
  }
  GC_atfork_parent();
  int status = 0;
  pid_t waited = -1;
  do {
    waited = ::waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  bool ok = (waited == pid) && WIFEXITED(status) && (WEXITSTATUS(status) == 0);
  std::filesystem::remove(ll_path);
  return ok;
}

namespace {

syntax::SyntaxObj *make_import_alias_def(const std::string &name, syntax::ScopeId importer_scope,
                                         syntax::ScopeId mod_scope) {
  auto *lhs = new syntax::SyntaxObj();
  lhs->node_id = syntax::SyntaxObj::next_node_id();
  lhs->symbol = "ident";
  lhs->text = name;
  lhs->is_terminal = true;
  lhs->core.kind = parse::CoreFormKind::Ident;
  lhs->scopes.add(importer_scope);

  auto *rhs = new syntax::SyntaxObj();
  rhs->node_id = syntax::SyntaxObj::next_node_id();
  rhs->symbol = "ident";
  rhs->text = name;
  rhs->is_terminal = true;
  rhs->core.kind = parse::CoreFormKind::Ident;
  rhs->scopes.add(mod_scope);

  auto *def = new syntax::SyntaxObj();
  def->node_id = syntax::SyntaxObj::next_node_id();
  def->symbol = "import_alias";
  def->core = parse::CoreRuleMeta{.kind = parse::CoreFormKind::Define, .bind = 0, .rhs = 1};
  def->children.push_back(lhs);
  def->children.push_back(rhs);
  return def;
}

}  // namespace

namespace {
// How diagnostics name an imported module: relative to the working directory
// when it is below it, otherwise the absolute path.
std::string display_module_path(const std::string &path) {
  std::error_code ec;
  std::filesystem::path rel = std::filesystem::proximate(path, ec);
  if (ec || rel.empty() || *rel.begin() == "..") return path;
  return rel.string();
}
}  // namespace

std::vector<std::string> Workbench::missing_analysis_decls(const Workbench &mod_lang) const {
  std::vector<std::string> missing;
  // Built on the same languages: everything is here.
  bool subset = true;
  for (const std::string &l : mod_lang.loaded_langs_) {
    if (!loaded_langs_.count(l)) {
      subset = false;
      break;
    }
  }
  if (subset) return missing;
  std::set<std::string> seen;
  auto add = [&](std::string s) {
    if (seen.insert(s).second) missing.push_back(std::move(s));
  };
  std::vector<std::string> checks;
  for (const auto &[target, entries] : mod_lang.static_checks_) {
    bool from_lang = false;
    for (const auto &e : entries) from_lang = from_lang || e.from_lang;
    if (from_lang && !static_checks_.count(target)) checks.push_back(target);
  }
  std::sort(checks.begin(), checks.end());
  for (const std::string &c : checks) add("check '" + c + "'");
  for (const LangMacroReg &r : mod_lang.lang_macro_regs_) {
    if (!r.is_analysis_stage) continue;
    const auto &have = r.is_form ? analysis_stage_.form_macros() : analysis_stage_.call_macros();
    if (!have.count(r.name)) add("analysis macro '" + r.name + "'");
  }
  for (const LangHookReg &h : mod_lang.lang_hook_regs_) {
    if (h.kind.rfind("analysis_", 0) == 0) add("hook " + h.kind);
  }
  std::vector<std::string> prims;
  for (const std::string &p : mod_lang.lang_prim_names_) {
    if (!prims_.has(p)) prims.push_back(p);
  }
  std::sort(prims.begin(), prims.end());
  for (const std::string &p : prims) add("primitive '" + p + "'");
  return missing;
}

bool Workbench::import_module_file(
    std::string_view spec, const std::string &importer_dir, syntax::ScopeAllocator &scopes,
    syntax::ScopeId importer_scope, std::vector<syntax::SyntaxObj *> &out_stmts,
    std::unordered_map<std::string, ImportedModule> &imported_cache,
    std::vector<std::string> &import_stack,
    std::unordered_map<std::string, std::string> &imported_val_sources, int *out_module_id) {
  namespace fs = std::filesystem;
  std::string found_path;
  auto try_path = [&](const fs::path &p) -> bool {
    std::error_code ec;
    if (fs::exists(p, ec) && fs::is_regular_file(p, ec)) {
      found_path = fs::weakly_canonical(p, ec).string();
      return !found_path.empty();
    }
    return false;
  };

  std::string spec_str(spec);
  fs::path spec_path(spec_str);
  bool found = false;
  if (!importer_dir.empty() && spec_path.is_relative()) {
    fs::path base(importer_dir);
    found = try_path(base / spec_str) || try_path(base / (spec_str + ".ml")) ||
            try_path(base / (spec_str + ".lang"));
  }
  if (!found) {
    found = try_path(spec_str) || try_path(spec_str + ".ml") || try_path(spec_str + ".lang");
  }
  if (!found) {
    for (const auto &dir : lang_search_paths_) {
      fs::path base(dir);
      if (try_path(base / spec_str) || try_path(base / (spec_str + ".ml")) ||
          try_path(base / (spec_str + ".lang"))) {
        found = true;
        break;
      }
    }
  }
  if (found_path.empty()) {
    diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "cannot find imported module '%.*s'\n",
                 static_cast<int>(spec.size()), spec.data());
    return false;
  }

  auto apply_exports = [&](const ImportedModule &mod) -> bool {
    // Its code is lowered with this module's: its view of its language goes
    // with it.
    if (mod.owner) {
      prims_.merge_language_info(mod.owner->prims_);
      syntax_stage_.merge_interfaces(mod.owner->syntax_stage_);
      analysis_stage_.merge_interfaces(mod.owner->analysis_stage_);
    }
    if (mod.export_grammar) {
      for (const auto &op : mod.gram_ops) {
        if (!op.reserve.empty()) {
          grammar_def_.add_reserved(op.reserve);
        } else if (op.clear) {
          grammar_def_.clear_production(op.prod);
        } else {
          grammar_def_.add_rule(op.prod, op.rhs, "", op.core);
        }
      }
    }
    syntax_stage_.merge_from(mod.syntax_stage_exports);
    for (const auto &[k, _] : mod.syntax_stage_exports.call_macros()) {
      if (decl_scope_ != 0) declared_call_macros_.push_back(k);
      claim_program_name(k);
    }
    for (const auto &[k, delta] : mod.syntax_ext_exports) {
      syntax_exts_[k] = delta;
      claim_program_name(k);
    }
    for (const auto &raw_adt : mod.adt_defs) {
      bool same_module_type = false;
      bool name_collision = false;
      // Compare declared names: an earlier import edge may have qualified this
      // very type (`stem::Name`) when it collided with another `Name`.
      for (const auto &existing : prims_.adts()) {
        if (existing.unqualified_name() == raw_adt.unqualified_name() &&
            existing.origin_module == raw_adt.origin_module) {
          same_module_type = true;
          break;
        }
        if (existing.unqualified_name() == raw_adt.unqualified_name()) {
          name_collision = true;
        }
      }
      if (same_module_type) {
        // Reached again by another edge: the module's own code (and its
        // importers') keep the scopes they had, and this importer is added
        // where `mod` exports the constructor.
        for (const auto &v : raw_adt.variants) {
          std::vector<uint32_t> add = v.visible_in;
          if (mod.exported_ctors.count(v.name)) {
            for (uint32_t s : module_visibility(importer_scope)) add.push_back(s);
          }
          prims_.add_variant_visibility(v.name, add);
        }
        continue;
      }
      for (const auto &v : raw_adt.variants) {
        if (const auto *prev = prims_.find_variant(v.name)) {
          diag::emitf(diag::Severity::Error, "adt", diag::SourceRange{},
                       "variant '%s' imported from '%s' conflicts with existing variant "
                       "of type '%s'\n",
                       v.name.c_str(), fs::path(mod.path).filename().c_str(),
                       prev->type_name.c_str());
          return false;
        }
      }
      ifa_bridge::AdtDef adt = raw_adt;
      for (auto &v : adt.variants) {
        if (!v.visible_in.empty() && mod.exported_ctors.count(v.name)) {
          for (uint32_t s : module_visibility(importer_scope)) v.add_visible_in(s);
        }
      }
      if (name_collision) {
        std::string qual = ifa_bridge::PrimRegistry::qualified_type_name(
            raw_adt.origin_module, raw_adt.unqualified_name());
        adt.declared_name = raw_adt.unqualified_name();
        adt.name = qual;
        for (auto &v : adt.variants) v.type_name = qual;
      }
      for (const auto &v : adt.variants) {
        if (mod.exported_ctors.count(v.name)) claim_program_name(v.name);
      }
      prims_.register_adt(std::move(adt));
    }
    for (const auto &name : mod.exported_def_names) {
      auto re = mod.reexported_from.find(name);
      const std::string &origin = re != mod.reexported_from.end() ? re->second : mod.path;
      auto prev = imported_val_sources.find(name);
      if (prev != imported_val_sources.end() && prev->second != origin) {
        diag::emitf(diag::Severity::Warning, "workbench", diag::SourceRange{},
                     "ambiguous import of '%s' (already imported from '%s', "
                     "shadowed by '%s')\n",
                     name.c_str(), fs::path(prev->second).filename().c_str(),
                     fs::path(origin).filename().c_str());
      }
      imported_val_sources[name] = origin;
      out_stmts.push_back(make_import_alias_def(name, importer_scope, mod.mod_scope));
    }
    return true;
  };

  if (auto it = imported_cache.find(found_path); it != imported_cache.end()) {
    if (out_module_id) *out_module_id = it->second.compiled_id;
    if (it->second.in_progress) {
      diag::Builder b(diag::Severity::Error, "import", diag::SourceRange{});
      b.printf("import cycle: ");
      bool started = false;
      for (const auto &p : import_stack) {
        if (p == found_path) started = true;
        if (started) b.printf("%s -> ", fs::path(p).filename().c_str());
      }
      b.printf("%s\n", fs::path(found_path).filename().c_str());
      return false;
    }
    return apply_exports(it->second);
  }

  std::ifstream ifs(found_path);
  if (!ifs) {
    diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "cannot open imported module '%s'\n", found_path.c_str());
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  std::string mod_src = oss.str();

  // Insert in-progress sentinel before recursing to detect circular imports.
  syntax::ScopeId mod_scope = scopes.fresh(syntax::ScopeKind::Module);
  Compilation *comp = compilation_;
  int compiled_id = -1;
  if (comp) {
    std::string_view lang_sv = mod_src;
    std::string lang;
    extract_lang_header(lang_sv, &lang);
    compiled_id = comp->add_module(found_path, lang, mod_scope);
    if (comp->recording()) comp->module(compiled_id).source = mod_src;
    if (comp->recorder) comp->recorder->module_begin(*comp, compiled_id);
  }
  if (out_module_id) *out_module_id = compiled_id;
  // Ends the module's record on every return; `ok` once it is imported.
  struct ModuleRecordGuard {
    Compilation *comp;
    int id;
    bool ok = false;
    ~ModuleRecordGuard() {
      if (!comp || id < 0) return;
      comp->module(id).ok = ok;
      if (comp->recorder) comp->recorder->module_end(*comp, id);
    }
  } record_guard{comp, compiled_id};
  imported_cache[found_path] = ImportedModule{
      .mod_scope = mod_scope, .in_progress = true, .path = found_path, .compiled_id = compiled_id};
  import_stack.push_back(found_path);
  struct ImportStackGuard {
    std::vector<std::string> &stack;
    std::unordered_map<std::string, ImportedModule> &cache;
    const std::string &key;
    bool committed = false;
    ~ImportStackGuard() {
      if (!stack.empty() && stack.back() == key) stack.pop_back();
      if (!committed) cache.erase(key);
    }
  } stack_guard{import_stack, imported_cache, found_path};

  // A module with its own `#lang` header is in that language regardless of
  // the importer's: start it from the pre-`#lang` base rather than loading
  // the language on top of the importer's (possibly the same, already loaded)
  // one. A header-less module is in the base language itself, whoever
  // imports it: starting it from its importer would expand it with the
  // importer's declarations, and the first importer's would be cached.
  std::string_view mod_after_lang = mod_src;
  std::string mod_lang_name;
  bool mod_has_lang = extract_lang_header(mod_after_lang, &mod_lang_name);
  std::vector<std::string> mod_search_paths =
      with_source_dir(lang_search_paths_, fs::path(found_path).parent_path().string());
  std::shared_ptr<Workbench> mod_lang;
  if (mod_has_lang) {
    int lang_id = -1;
    mod_lang = lang_snapshot(mod_lang_name, mod_search_paths, &lang_id);
    if (!mod_lang) return false;
    if (comp) {
      CompiledForm &f = comp->add_form(compiled_id, CompiledForm::Kind::Lang, 1, 0,
                                       "#lang " + mod_lang_name);
      f.imported = lang_id;
      if (comp->recorder) comp->recorder->form(*comp, compiled_id, f);
    }
  }
  const Workbench &base = lang_base_ ? *lang_base_ : *this;
  std::shared_ptr<Workbench> mod_wb_owner(
      new Workbench(mod_lang ? *mod_lang : base, /*share_cache=*/true));
  Workbench &mod_wb = *mod_wb_owner;
  if (!mod_lang && mod_wb.grammar_def_.empty()) {
    // Under `--bare` the base language has no grammar.
    diag::emitf(diag::Severity::Error, "import",
                diag::SourceRange{syntax::SyntaxObj::intern_file(display_module_path(found_path)), 1, 0},
                "module has no '#lang' header and the base language has no grammar (add "
                "'#lang prelude')\n");
    return false;
  }
  const Workbench &entry = entry_session_ ? *entry_session_ : *this;
  if (mod_lang) {
    // A language's analysis macros, checks, primitives and analysis hooks
    // run in the program's session only, so a module whose language has
    // some the program's language lacks would lose them: its checks would
    // not run on it (Own's ownership rules), or its code would not compile
    // (Calc's operators). Say so here.
    std::vector<std::string> missing = entry.missing_analysis_decls(*mod_lang);
    if (!missing.empty()) {
      auto lang_of = [](const Workbench &w) {
        return w.loaded_lang_order_.empty()
                   ? std::string("minilang")
                   : fs::path(w.loaded_lang_order_.back()).stem().string();
      };
      std::string what;
      for (size_t i = 0; i < missing.size() && i < 3; ++i) what += (i ? ", " : "") + missing[i];
      if (missing.size() > 3) what += ", …";
      diag::emitf(diag::Severity::Error, "import",
                  diag::SourceRange{syntax::SyntaxObj::intern_file(display_module_path(found_path)), 1, 0},
                  "a module in '%s' can't be imported into a program in '%s': %s's %s would not "
                  "run on it (a language's analysis macros, checks, primitives and analysis hooks "
                  "run only in the program's own language)\n",
                  lang_of(*mod_lang).c_str(), lang_of(entry).c_str(), lang_of(*mod_lang).c_str(),
                  what.c_str());
      return false;
    }
  }
  mod_wb.entry_session_ = &entry;
  mod_wb.lang_search_paths_ = std::move(mod_search_paths);
  mod_wb.module_exports_.clear();
  mod_wb.module_export_grammar_ = false;
  mod_wb.decl_scope_ = mod_scope;
  mod_wb.compilation_ = comp;
  mod_wb.defining_module_ = found_path;
  mod_wb.cur_file_ = syntax::SyntaxObj::intern_file(display_module_path(found_path));
  diag::ScopedDefaultFile in_module_file(mod_wb.cur_file_);
  ScopedEvalSession active_mod(&mod_wb);
  // As if the language had been loaded into this module (see LangMacroReg).
  mod_wb.rescope_lang_macros(scopes);
  if (comp && comp->recorder) {
    comp->recorder->module_interface(*comp, compiled_id, mod_wb.interface_report());
  }
  if (!mod_lang) mod_wb.prims_.clear_adts();  // a `#lang` snapshot already holds only its own
  ImportedModule mod;
  mod.mod_scope = mod_scope;
  mod.in_progress = false;
  mod.path = found_path;
  mod.compiled_id = compiled_id;
  mod_wb.recording_gram_ops_ = &mod.gram_ops;

  std::string mod_dir = fs::path(found_path).parent_path().string();
  std::unordered_map<std::string, std::string> mod_imported_vals;

  std::string_view after_lang = mod_after_lang;

  std::string cleaned = strip_comments(after_lang);
  // Positions are in the module file: start after its `#lang` header line.
  int cur_line = 1, cur_col = 0;
  if (mod_has_lang) {
    advance_line_col(std::string_view(mod_src).substr(
                         0, static_cast<size_t>(mod_after_lang.data() - mod_src.data())),
                     cur_line, cur_col);
  }
  std::string_view rest = skip_ws_tracking(cleaned, cur_line, cur_col);
  while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.back()))) {
    rest.remove_suffix(1);
  }

  auto decl_gram = mod_wb.compiled_decl_grammar();
  if (!decl_gram) return false;

  std::vector<syntax::SyntaxObj *> mod_stmts;
  // The module's top-level bindings so far (its imports and definitions): a
  // call to one of them is not a macro use (see MacroExpander::expand).
  syntax::BindingEnv<uint64_t> top_env;
  while (!rest.empty()) {
    size_t imp_consumed = 0;
    if (parse::CstNode *imp_cst =
            decl_gram->parse_prefix(rest, &imp_consumed, "decl_import", /*quiet=*/true);
        imp_cst && imp_consumed > 0) {
      std::string child_spec;
      if (const parse::CstNode *s = find_cst_sym(imp_cst, "str")) {
        if (!unquote_cst_str(s->text, child_spec)) return false;
      } else if (const parse::CstNode *id = find_cst_sym(imp_cst, "ident")) {
        child_spec = id->text;
      }
      int child_id = -1;
      size_t stmts_before = out_stmts.size();
      if (child_spec.empty() ||
          !mod_wb.import_module_file(child_spec, mod_dir, scopes, mod_scope, out_stmts,
                                     imported_cache, import_stack, mod_imported_vals, &child_id)) {
        return false;
      }
      for (size_t i = stmts_before; i < out_stmts.size(); ++i) {
        macro::MacroExpander::bind_definition(out_stmts[i], top_env);
      }
      if (comp) {
        CompiledForm &f = comp->add_form(compiled_id, CompiledForm::Kind::Import, cur_line,
                                         cur_col, rest.substr(0, imp_consumed));
        f.imported = child_id;
        if (comp->recorder) comp->recorder->form(*comp, compiled_id, f);
      }
      advance_line_col(rest.substr(0, imp_consumed), cur_line, cur_col);
      rest = skip_ws_tracking(rest.substr(imp_consumed), cur_line, cur_col);
      continue;
    }

    size_t head_probe = 0;
    if (decl_gram->parse_prefix(rest, &head_probe, "decl", /*quiet=*/true) && head_probe > 0) {
      size_t consumed = 0;
      std::size_t errors_before = diag::error_count();
      std::vector<CompiledForm::GrammarChange> changes;
      if (!mod_wb.apply_decl_form(rest, &consumed, cur_line, cur_col,
                                  comp && comp->recording() ? &changes : nullptr) ||
          consumed == 0) {
        if (diag::error_count() != errors_before) return false;  // already reported
        std::string snip = single_line_snippet(rest, 60);
        diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{mod_wb.cur_file_, cur_line, cur_col}, "invalid declaration near '%s'\n",
                     snip.c_str());
        return false;
      }
      if (comp) {
        CompiledForm &f = comp->add_form(compiled_id, CompiledForm::Kind::Decl, cur_line, cur_col,
                                         rest.substr(0, consumed));
        f.grammar = std::move(changes);
        if (comp->recorder) comp->recorder->form(*comp, compiled_id, f);
      }
      advance_line_col(rest.substr(0, consumed), cur_line, cur_col);
      rest = skip_ws_tracking(rest.substr(consumed), cur_line, cur_col);
      continue;
    }

    auto gram = mod_wb.compiled_grammar();
    if (!gram) return false;
    size_t consumed = 0;
    std::optional<parse::ScopedParseChoices> collected;
    if (comp && comp->recording()) collected.emplace();
    parse::CstNode *cst = gram->parse_prefix(rest, &consumed, "stmt", /*quiet=*/true);
    if (!cst || consumed == 0) {
      if (collected) collected->clear();  // the `stmt` attempt's decisions
      cst = gram->parse_prefix(rest, &consumed, "expr", /*quiet=*/true);
    }
    // Only this parse's decisions: macros parse their templates while the form expands.
    std::vector<parse::ParseChoice> form_choices = choices_at(collected, cur_line, cur_col);
    collected.reset();
    if (!cst || consumed == 0) {
      report_top_level_form_error(*gram, rest, cur_line, cur_col, mod_wb.cur_file_);
      mod_wb.note_disallowed_declaration(rest, diag::SourceRange{mod_wb.cur_file_, cur_line, cur_col});
      if (comp && comp->recording() && !form_choices.empty()) {
        // The decisions that may explain the syntax error ($nonassoc ...).
        CompiledForm &f = comp->add_form(compiled_id, CompiledForm::Kind::Stmt, cur_line, cur_col,
                                         rest.substr(0, rest.find('\n')));
        f.choices = std::move(form_choices);
        if (comp->recorder) comp->recorder->form(*comp, compiled_id, f);
      }
      return false;
    }
    int form_line = cur_line, form_col = cur_col;
    std::string_view form_rest = rest;
    advance_line_col(rest.substr(0, consumed), cur_line, cur_col);
    rest = skip_ws_tracking(rest.substr(consumed), cur_line, cur_col);
    if (!rest.empty() && rest.front() == ';') {
      advance_line_col(rest.substr(0, 1), cur_line, cur_col);
      rest = skip_ws_tracking(rest.substr(1), cur_line, cur_col);
    } else if (!rest.empty() && !ends_with_close_brace(form_rest.substr(0, consumed))) {
      report_top_level_form_error(*gram, form_rest, form_line, form_col, mod_wb.cur_file_);
      mod_wb.note_disallowed_declaration(form_rest,
                                         diag::SourceRange{mod_wb.cur_file_, form_line, form_col});
      if (comp && comp->recording() && !form_choices.empty()) {
        // A prefix parsed, and the rest does not follow: the decisions may
        // explain where it stopped ($nonassoc ...).
        CompiledForm &f = comp->add_form(compiled_id, CompiledForm::Kind::Stmt, form_line, form_col,
                                         form_rest.substr(0, form_rest.find('\n')));
        f.choices = std::move(form_choices);
        if (comp->recorder) comp->recorder->form(*comp, compiled_id, f);
      }
      return false;
    }

    syntax::SyntaxObj *stx = syntax::SyntaxObj::from_cst(cst);
    offset_syntax_loc(stx, form_line - 1, form_col);
    stx->set_file(mod_wb.cur_file_);
    stx = stx->add_scope(mod_scope);
    syntax::SyntaxObj *parsed = stx;
    syntax::SyntaxObj *stx0 = mod_wb.syntax_stage_.expand(
        stx, *gram, scopes, nullptr, 64, /*run_hooks=*/true, /*run_module_begin=*/false,
        &mod_wb.grammar_def_, &top_env);
    if (!stx0) return false;
    mod_stmts.push_back(stx0);
    if (comp) {
      CompiledForm &f = comp->add_form(compiled_id, CompiledForm::Kind::Stmt, form_line, form_col,
                                       form_rest.substr(0, consumed), cst, parsed);
      f.syntax_stage = stx0;
      f.choices = std::move(form_choices);
      comp->attach_pending_choices(f);
      if (comp->recorder) comp->recorder->form(*comp, compiled_id, f);
    }
  }

  mod_wb.recording_gram_ops_ = nullptr;
  mod.exported_names = mod_wb.module_exports_;
  mod.export_grammar = mod_wb.module_export_grammar_;

  // Constructor visibility follows import edges (FL-15). A type declared
  // here is visible in this module; an importer also sees the constructors
  // this module exports (the type or the constructor by name). An imported
  // type is passed through with the scopes it already has (its defining
  // module's and the importers' along the way, which their own code needs);
  // naming it in `export` re-exports the constructors this module can see.
  std::unordered_set<std::string> mod_adt_names;
  auto visible_here = [&](const ifa_bridge::AdtVariant &v) {
    if (v.visible_in.empty()) return true;
    for (uint32_t s : v.visible_in) {
      if (s == mod_scope) return true;
    }
    return false;
  };
  for (ifa_bridge::AdtDef adt : mod_wb.prims_.adts()) {
    bool defined_here = adt.origin_module.empty() || adt.origin_module == found_path;
    if (adt.origin_module.empty()) adt.origin_module = found_path;
    const std::string &type_name = adt.unqualified_name();
    bool type_exported = mod.exported_names.count(type_name) > 0;
    bool any_visible = false;
    for (auto &v : adt.variants) {
      if (defined_here) {
        if (v.visible_in.empty()) v.visible_in = mod_wb.module_visibility(mod_scope);
        bool exported = type_exported || mod.exported_names.count(v.name);
        if (exported && v.export_name.empty()) v.export_name = type_exported ? type_name : v.name;
        if (exported) mod.exported_ctors.insert(v.name);
      } else if (visible_here(v) &&
                 (type_exported || mod.exported_names.count(v.name))) {
        mod.exported_ctors.insert(v.name);
      }
      if (defined_here || visible_here(v)) {
        mod_adt_names.insert(v.name);
        any_visible = true;
      }
    }
    if (any_visible) mod_adt_names.insert(type_name);
    mod.adt_defs.push_back(std::move(adt));
  }

  std::unordered_set<std::string> exported_macro_names;
  for (const auto &exp_name : mod.exported_names) {
    // The module's macros were wrapped with `mod_scope` when registered
    // (`decl_scope_`), so they are hygienic in the importer without rewrapping.
    if (mod.syntax_stage_exports.copy_macro_from(mod_wb.syntax_stage_, exp_name)) {
      exported_macro_names.insert(exp_name);
    }
    if (auto sit = mod_wb.syntax_exts_.find(exp_name); sit != mod_wb.syntax_exts_.end()) {
      mod.syntax_ext_exports[exp_name] = sit->second;
    }
  }

  // The module's own (and imported) unexported call macros stay usable by its
  // exported macros: their templates' identifiers carry `mod_scope`, and only
  // those see these copies (importer code cannot call them). Also forward any
  // transitively imported scoped helper macros.
  for (const auto &name : mod_wb.declared_call_macros_) {
    if (!exported_macro_names.count(name)) {
      mod.syntax_stage_exports.copy_scoped_call_macro_from(mod_wb.syntax_stage_, name, mod_scope);
    }
  }
  mod.syntax_stage_exports.merge_scoped_call_macros_from(mod_wb.syntax_stage_);
  mod.owner = mod_wb_owner;

  // `export grammar` also exports the form macros that expand the module's
  // productions; without them the importer could parse the new syntax but not
  // expand it.
  if (mod.export_grammar) {
    for (const auto &op : mod.gram_ops) {
      if (!op.clear && mod.syntax_stage_exports.copy_form_macro_from(mod_wb.syntax_stage_, op.prod)) {
        exported_macro_names.insert(op.prod);
      }
    }
  }

  // Emit the module's own statements (tagged with `mod_scope`) once, and record
  // which `def` binders are explicitly exported.
  for (syntax::SyntaxObj *st : mod_stmts) {
    out_stmts.push_back(st);
    const syntax::SyntaxObj *u = st;
    while (u && u->core.kind == parse::CoreFormKind::PassThrough && u->children.size() == 1) {
      u = u->children[0];
    }
    if (u && u->core.kind == parse::CoreFormKind::Define && u->core.bind >= 0 &&
        static_cast<size_t>(u->core.bind) < u->children.size()) {
      const syntax::SyntaxObj *b = u->children[static_cast<size_t>(u->core.bind)];
      while (b && !b->is_terminal && b->children.size() == 1) b = b->children[0];
      if (b && b->is_terminal && mod.exported_names.count(b->text)) {
        mod.exported_def_names.insert(b->text);
      }
    }
  }

  // An exported name the module imported (a value of another module) is
  // re-exported: the import bound it in this module's scope, and importers
  // alias that binding as they alias the module's own `def`s.
  for (const auto &exp_name : mod.exported_names) {
    if (mod.exported_def_names.count(exp_name)) continue;
    if (auto it = mod_imported_vals.find(exp_name); it != mod_imported_vals.end()) {
      mod.exported_def_names.insert(exp_name);
      mod.reexported_from[exp_name] = it->second;
    }
  }

  for (const auto &exp_name : mod.exported_names) {
    if (!mod.exported_def_names.count(exp_name) && !exported_macro_names.count(exp_name) &&
        !mod.syntax_ext_exports.count(exp_name) && !mod_adt_names.count(exp_name)) {
      diag::emitf(diag::Severity::Warning, "workbench", diag::SourceRange{}, "'%s' exported from '%s' is not defined\n",
                   exp_name.c_str(), fs::path(found_path).filename().c_str());
    }
  }

  imported_cache[found_path] = mod;
  stack_guard.committed = true;
  record_guard.ok = true;
  return apply_exports(mod);
}

bool Workbench::eval_impl(std::string_view src, int64_t *out_i64, ifa_bridge::EvalValue *out_value,
                          const EvalOptions &opts, ifa_bridge::CompileInfo *out_info,
                          const std::string *aot_ll_path, InspectResult *out_inspect) {
  diag::ScopedMainFile main_file(opts.source_path);
  ifa_bridge::ScopedCompileTimeStore compile_time_store;
  Compilation comp;
  comp.recorder = opts.recorder;
  std::optional<RecordingSink> recording_sink;
  if (comp.recording()) {
    recording_sink.emplace(comp);
    comp.recorder->compilation_begin(comp);
  }
  // Every IFA run of the evaluation joins it (R5); while recording, with
  // IFA's explorer data.
  struct RunObserver : ifa_bridge::AnalysisRunObserver {
    Compilation &comp;
    explicit RunObserver(Compilation &c) : comp(c) {}
    void analysis_run(ifa_bridge::AnalysisRun &&run) override {
      int id = static_cast<int>(comp.runs.size());
      comp.runs.push_back(CompiledRun{id, run.purpose, run.ok, run.passes, run.ms, run.pass_limit_hit});
      // The module that defined what was compiled, by path (a cached
      // language's row when it was not read this time); none for a
      // whole-program run.
      if (run.defining_module) {
        for (const CompiledModule &m : comp.modules) {
          if (m.path == *run.defining_module && (comp.runs.back().module_id < 0 || !m.cached)) {
            comp.runs.back().module_id = m.id;
          }
        }
      }
      if (comp.recorder) comp.recorder->analysis_run(comp, id, run);
    }
  } run_observer(comp);
  ifa_bridge::ScopedAnalysisRunObserver observing_runs(&run_observer, comp.recording());
  Compilation *outer = compilation_;
  compilation_ = &comp;
  bool ok = eval_program(src, out_i64, out_value, opts, out_info, aot_ll_path, out_inspect);
  compilation_ = outer;
  comp.ok = ok;
  if (out_inspect) {
    out_inspect->expanded = comp.final_program;
    out_inspect->entry_scope = comp.entry_scope;
  }
  if (!comp.modules.empty()) {
    comp.module(0).ok = ok;
    if (comp.recorder) comp.recorder->module_end(comp, 0);
  }
  if (comp.recorder) comp.recorder->compilation_end(comp);
  return ok;
}

bool Workbench::eval_program(std::string_view src, int64_t *out_i64,
                             ifa_bridge::EvalValue *out_value, const EvalOptions &opts,
                             ifa_bridge::CompileInfo *out_info, const std::string *aot_ll_path,
                             InspectResult *out_inspect) {
  Compilation &comp = *compilation_;
  auto begin_entry = [&](syntax::ScopeId scope, const std::string &lang) {
    comp.add_module(opts.source_path, lang, scope);
    if (comp.recording()) comp.module(0).source = std::string(src);
    comp.entry_scope = scope;
    if (comp.recorder) comp.recorder->module_begin(comp, 0);
  };
  std::string lang_name;
  std::string_view after_lang = src;
  bool has_lang = extract_lang_header(after_lang, &lang_name);

  int base_line = 1;
  int base_col = 0;
  if (has_lang) {
    advance_line_col(src.substr(0, static_cast<size_t>(after_lang.data() - src.data())), base_line,
                     base_col);
  }

  std::string cleaned = strip_comments(after_lang);
  std::string_view rest = skip_ws_tracking(cleaned, base_line, base_col);
  while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.back()))) {
    rest.remove_suffix(1);
  }

  // If the input has a `#lang` header, declarations, or multiple `;`-separated
  // top-level forms, parse and apply form-by-form inside a hermetic per-evaluation
  // Workbench clone (sharing the GrammarCache).
  bool has_top_semi = (find_decl_terminator(rest) != std::string_view::npos);
  // A workbench with a language interface evaluates even a single expression
  // as a module, so it sees that interface (§2.3 rule 3: `--repl`,
  // embedders), never an unrestricted fallback.
  bool has_interface = iface_.restrict || !iface_.provided.empty() ||
                       !iface_.withheld.empty() || iface_.restrict_decls;
  if (has_lang || has_interface || starts_with_decl(rest) || has_top_semi) {
    std::vector<std::string> session_paths = lang_search_paths_;
    if (!opts.source_path.empty()) {
      session_paths = with_source_dir(
          session_paths, std::filesystem::path(opts.source_path).parent_path().string());
    }
    // The entry is module 0: it begins before its language is loaded (which
    // does not use this allocator).
    syntax::ScopeAllocator scopes;
    scopes.set_observer(comp.expansion_observer());
    syntax::ScopeId mod_scope = scopes.fresh(syntax::ScopeKind::Module);
    begin_entry(mod_scope, lang_name);
    std::shared_ptr<Workbench> session_lang;
    if (has_lang) {
      int lang_id = -1;
      session_lang = lang_snapshot(lang_name, session_paths, &lang_id);
      if (!session_lang) return false;
      CompiledForm &f = comp.add_form(0, CompiledForm::Kind::Lang, 1, 0, "#lang " + lang_name);
      f.imported = lang_id;
      if (comp.recorder) comp.recorder->form(comp, 0, f);
    }
    Workbench session(session_lang ? *session_lang : *this, /*share_cache=*/true);
    ScopedEvalSession active_prog(&session);
    session.lang_search_paths_ = std::move(session_paths);
    session.compilation_ = &comp;
    session.defining_module_ = opts.source_path;
    if (session_lang) {
      // The snapshot holds only the language's ADTs; keep this workbench's too.
      for (const ifa_bridge::AdtDef &adt : prims_.adts()) {
        bool present = false;
        for (const ifa_bridge::AdtDef &have : session.prims_.adts()) {
          if (have.name == adt.name && have.origin_module == adt.origin_module) present = true;
        }
        if (!present) session.prims_.register_adt(adt);
      }
    }
    // Imported modules' statements and this module's `import_alias`
    // definitions, in import order, kept apart from the entry module's own
    // forms: `module_begin` wraps only the latter (FL-18), and every import
    // runs before them wherever its `import` appears.
    std::vector<syntax::SyntaxObj *> imported_stmts;
    std::vector<syntax::SyntaxObj *> own_stmts;
    session.decl_scope_ = mod_scope;
    // As for an imported `#lang` module: the language's macros carry this
    // module's scope, so constructors they name (`case` patterns) are
    // resolved as this module's (FL-15). The language is the `#lang` header's
    // or, with none, the one loaded into this workbench (`--repl`, embedders).
    session.rescope_lang_macros(scopes);
    if (comp.recorder) comp.recorder->module_interface(comp, 0, session.interface_report());
    // After the language's interface is installed: a program's declaration
    // grammar may be restricted (Step 15 M3).
    auto decl_gram = session.compiled_decl_grammar();
    if (!decl_gram) return false;
    if (out_inspect) {
      out_inspect->language = session.iface_.language;
      out_inspect->provided = session.interface_rows();
    }
    std::unordered_map<std::string, ImportedModule> imported_cache;
    std::vector<std::string> import_stack;
    std::unordered_map<std::string, std::string> imported_val_sources;
    std::string importer_dir;
    if (!opts.source_path.empty()) {
      importer_dir = std::filesystem::path(opts.source_path).parent_path().string();
    }

    int cur_line = base_line;
    int cur_col = base_col;
    // The entry's top-level bindings so far (its imports and definitions): a
    // call to one of them is not a macro use (see MacroExpander::expand).
    syntax::BindingEnv<uint64_t> top_env;

    while (!rest.empty()) {
      size_t imp_consumed = 0;
      if (parse::CstNode *imp_cst =
              decl_gram->parse_prefix(rest, &imp_consumed, "decl_import", /*quiet=*/true);
          imp_cst && imp_consumed > 0) {
        std::string mod_spec;
        if (const parse::CstNode *s = find_cst_sym(imp_cst, "str")) {
          if (!unquote_cst_str(s->text, mod_spec)) return false;
        } else if (const parse::CstNode *id = find_cst_sym(imp_cst, "ident")) {
          mod_spec = id->text;
        }
        int imported_id = -1;
        size_t stmts_before = imported_stmts.size();
        if (mod_spec.empty() ||
            !session.import_module_file(mod_spec, importer_dir, scopes, mod_scope, imported_stmts,
                                        imported_cache, import_stack, imported_val_sources,
                                        &imported_id)) {
          return false;
        }
        for (size_t i = stmts_before; i < imported_stmts.size(); ++i) {
          macro::MacroExpander::bind_definition(imported_stmts[i], top_env);
        }
        CompiledForm &f = comp.add_form(0, CompiledForm::Kind::Import, cur_line, cur_col,
                                        rest.substr(0, imp_consumed));
        f.imported = imported_id;
        if (comp.recorder) comp.recorder->form(comp, 0, f);
        advance_line_col(rest.substr(0, imp_consumed), cur_line, cur_col);
        rest = skip_ws_tracking(rest.substr(imp_consumed), cur_line, cur_col);
        continue;
      }

      // Grammar-driven declaration detection: only treat the next form as a
      // declaration when `decl_grammar_` matches a valid declaration head, so
      // keywords like `check`, `hook`, or `syntax_ext` remain usable as ordinary
      // identifiers in guest expressions (e.g. `def check = 2; check * 21`).
      size_t head_probe = 0;
      if (decl_gram->parse_prefix(rest, &head_probe, "decl", /*quiet=*/true) && head_probe > 0) {
        size_t consumed = 0;
        std::size_t errors_before = diag::error_count();
        std::vector<CompiledForm::GrammarChange> changes;
        if (!session.apply_decl_form(rest, &consumed, cur_line, cur_col,
                                     comp.recording() ? &changes : nullptr) ||
            consumed == 0) {
          if (diag::error_count() != errors_before) return false;  // already reported
          std::string snip = single_line_snippet(rest, 60);
          diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{nullptr, cur_line, cur_col}, "invalid declaration near '%s'\n",
                       snip.c_str());
          return false;
        }
        CompiledForm &f = comp.add_form(0, CompiledForm::Kind::Decl, cur_line, cur_col,
                                        rest.substr(0, consumed));
        f.grammar = std::move(changes);
        if (comp.recorder) comp.recorder->form(comp, 0, f);
        advance_line_col(rest.substr(0, consumed), cur_line, cur_col);
        rest = skip_ws_tracking(rest.substr(consumed), cur_line, cur_col);
        continue;
      }

      // Fast path: if no prior top-level statements exist and either there is no `;`
      // or the entire remainder parses as a single expression under the current grammar,
      // evaluate directly.
      auto gram = session.compiled_grammar();
      if (!gram) return false;
      if (imported_stmts.empty() && own_stmts.empty()) {
        bool single = find_decl_terminator(rest) == std::string_view::npos || gram->parse_check(rest);
        if (single && !gram->parse_check(rest)) {
          // No `;`, and not one expression: forms that end with `}` (Own's
          // `fn f(x) { … }`) need no `;` between them (Step 17 M1).
          size_t c = 0;
          if (gram->parse_prefix(rest, &c, "stmt", /*quiet=*/true) && c > 0 &&
              ends_with_close_brace(rest.substr(0, c))) {
            single = false;
          }
        }
        if (single) {
          return session.eval_single_expr(rest, out_i64, out_value, opts, out_info, aot_ll_path,
                                          out_inspect, cur_line - 1, cur_col, &scopes, mod_scope);
        }
      }

      // Grammar-driven prefix parse: parse one complete `stmt` (or `expr`) prefix
      // using the active grammar rather than splitting on `;` beforehand.
      size_t consumed = 0;
      std::optional<parse::ScopedParseChoices> collected;
      if (comp.recording()) collected.emplace();
      parse::CstNode *cst = gram->parse_prefix(rest, &consumed, "stmt", /*quiet=*/true);
      if (!cst || consumed == 0) {
        if (collected) collected->clear();  // the `stmt` attempt's decisions
        cst = gram->parse_prefix(rest, &consumed, "expr", /*quiet=*/true);
      }
      // Only this parse's decisions: macros parse their templates while the form expands.
      std::vector<parse::ParseChoice> form_choices = choices_at(collected, cur_line, cur_col);
      collected.reset();
      if (!cst || consumed == 0) {
        report_top_level_form_error(*gram, rest, cur_line, cur_col, nullptr);
        session.note_disallowed_declaration(rest, diag::SourceRange{nullptr, cur_line, cur_col});
        if (comp.recording() && !form_choices.empty()) {
          // The decisions that may explain the syntax error ($nonassoc ...).
          CompiledForm &f = comp.add_form(0, CompiledForm::Kind::Stmt, cur_line, cur_col,
                                          rest.substr(0, rest.find('\n')));
          f.choices = std::move(form_choices);
          if (comp.recorder) comp.recorder->form(comp, 0, f);
        }
        return false;
      }

      int form_line = cur_line;
      int form_col = cur_col;
      std::string_view form_rest = rest;
      advance_line_col(rest.substr(0, consumed), cur_line, cur_col);
      rest = skip_ws_tracking(rest.substr(consumed), cur_line, cur_col);
      if (!rest.empty() && rest.front() == ';') {
        advance_line_col(rest.substr(0, 1), cur_line, cur_col);
        rest = skip_ws_tracking(rest.substr(1), cur_line, cur_col);
      } else if (!rest.empty() && !ends_with_close_brace(form_rest.substr(0, consumed))) {
        report_top_level_form_error(*gram, form_rest, form_line, form_col, nullptr);
        session.note_disallowed_declaration(form_rest,
                                            diag::SourceRange{nullptr, form_line, form_col});
        if (comp.recording() && !form_choices.empty()) {
          // A prefix parsed, and the rest does not follow: the decisions may
          // explain where it stopped ($nonassoc ...).
          CompiledForm &f = comp.add_form(0, CompiledForm::Kind::Stmt, form_line, form_col,
                                          form_rest.substr(0, form_rest.find('\n')));
          f.choices = std::move(form_choices);
          if (comp.recorder) comp.recorder->form(comp, 0, f);
        }
        return false;
      }

      syntax::SyntaxObj *stx = syntax::SyntaxObj::from_cst(cst);
      offset_syntax_loc(stx, form_line - 1, form_col);
      stx = stx->add_scope(mod_scope);
      syntax::SyntaxObj *parsed = stx;
      // Run datum/app/field/record hooks per form, but defer module_begin to the assembled Seq.
      syntax::SyntaxObj *stx0 = session.syntax_stage_.expand(
          stx, *gram, scopes, nullptr, 64, /*run_hooks=*/true, /*run_module_begin=*/false,
          &session.grammar_def_, &top_env);
      if (!stx0) return false;
      own_stmts.push_back(stx0);
      CompiledForm &f = comp.add_form(0, CompiledForm::Kind::Stmt, form_line, form_col,
                                      form_rest.substr(0, consumed), cst, parsed);
      f.syntax_stage = stx0;
      f.choices = std::move(form_choices);
      comp.attach_pending_choices(f);
      if (comp.recorder) comp.recorder->form(comp, 0, f);
    }

    if (own_stmts.empty()) {
      diag::emitf(diag::Severity::Error, "workbench", diag::SourceRange{}, "expected expression after declarations\n");
      return false;
    }

    auto *seq = new syntax::SyntaxObj();
    seq->node_id = syntax::SyntaxObj::next_node_id();
    seq->symbol = "module";
    seq->core = parse::CoreRuleMeta{.kind = parse::CoreFormKind::Seq, .inner = -1};
    for (syntax::SyntaxObj *s : own_stmts) seq->children.push_back(s);

    auto gram = session.compiled_grammar();
    if (!gram) return false;
    // Apply module_begin hook once to the entry module's own forms (so prelude
    // lets wrap the whole module rather than individual `def` statements).
    // Imported code is outside the wrapper: it neither sees the hook's
    // bindings nor is expanded again by this module's macros.
    syntax::SyntaxObj *mod_stx =
        session.syntax_stage_.apply_module_begin(seq, *gram, scopes, nullptr, &session.grammar_def_);
    if (!mod_stx) return false;
    if (mod_stx != seq) {
      mod_stx = session.syntax_stage_.expand(mod_stx, *gram, scopes, nullptr, 64, /*run_hooks=*/false,
                                       /*run_module_begin=*/false, &session.grammar_def_);
      if (!mod_stx) return false;
    }
    if (!imported_stmts.empty()) {
      auto *program = new syntax::SyntaxObj();
      program->node_id = syntax::SyntaxObj::next_node_id();
      program->symbol = "program";
      program->core = parse::CoreRuleMeta{.kind = parse::CoreFormKind::Seq, .inner = -1};
      for (syntax::SyntaxObj *s : imported_stmts) program->children.push_back(s);
      program->children.push_back(mod_stx);
      mod_stx = program;
    }

    comp.syntax_stage_program = mod_stx;
    if (comp.recorder) comp.recorder->syntax_stage_program(comp);
    return session.run_staged_and_jit(mod_stx, *gram, scopes, out_i64, out_value, opts, out_info,
                                      aot_ll_path, out_inspect);
  }

  begin_entry(0, "");
  // Not a module, but its code sees this workbench's names all the same.
  if (comp.recorder) comp.recorder->module_interface(comp, 0, interface_report());
  return eval_single_expr(rest, out_i64, out_value, opts, out_info, aot_ll_path, out_inspect,
                          base_line - 1, base_col);
}

bool Workbench::eval_single_expr(std::string_view rest, int64_t *out_i64,
                                 ifa_bridge::EvalValue *out_value, const EvalOptions &opts,
                                 ifa_bridge::CompileInfo *out_info, const std::string *aot_ll_path,
                                 InspectResult *out_inspect, int line_offset, int col_offset,
                                 syntax::ScopeAllocator *scopes_in, syntax::ScopeId file_scope) {
  auto gram = compiled_grammar();
  if (!gram) return false;

  std::optional<parse::ScopedParseChoices> collected;
  if (compilation_ && compilation_->recording()) collected.emplace();
  parse::CstNode *cst = gram->parse(rest, {}, /*quiet=*/true);
  std::vector<parse::ParseChoice> form_choices = choices_at(collected, line_offset + 1, col_offset);
  collected.reset();
  if (!cst) {
    report_top_level_form_error(*gram, rest, line_offset + 1, col_offset, nullptr,
                                "expected an expression (a program must end with one)");
    if (compilation_ && compilation_->recording() && !form_choices.empty()) {
      // The decisions that may explain the syntax error ($nonassoc ...).
      CompiledForm &f = compilation_->add_form(0, CompiledForm::Kind::Expr, line_offset + 1, col_offset,
                                               rest.substr(0, rest.find('\n')));
      f.choices = std::move(form_choices);
      if (compilation_->recorder) compilation_->recorder->form(*compilation_, 0, f);
    }
    return false;
  }
  if (opts.dump_cst) {
    std::fprintf(opts.diag_fp, "=== CST ===\n");
    parse::dump_cst(cst, opts.diag_fp);
  }

  // Inside a multi-form evaluation the caller passes its allocator and file
  // scope: scopes it already handed out (the file's, imported modules', the
  // ones its macros were wrapped with) must not be reissued here, or an
  // expansion's intro scope can collide with one and flip it away.
  syntax::ScopeAllocator own_scopes;
  if (!scopes_in && compilation_) own_scopes.set_observer(compilation_->expansion_observer());
  syntax::ScopeAllocator &scopes = scopes_in ? *scopes_in : own_scopes;
  syntax::SyntaxObj *stx = syntax::SyntaxObj::from_cst(cst);
  if (line_offset != 0 || col_offset != 0) {
    offset_syntax_loc(stx, line_offset, col_offset);
  }
  if (file_scope != 0) stx = stx->add_scope(file_scope);
  syntax::SyntaxObj *parsed = stx;
  ScopedEvalSession active_single(this);
  syntax::SyntaxObj *stx0 = syntax_stage_.expand(stx, *gram, scopes, nullptr, 64, /*run_hooks=*/true,
                                           /*run_module_begin=*/true, &grammar_def_);
  if (!stx0) return false;
  if (Compilation *comp = compilation_) {
    CompiledForm &f =
        comp->add_form(0, CompiledForm::Kind::Expr, line_offset + 1, col_offset, rest, cst, parsed);
    f.syntax_stage = stx0;
    f.choices = std::move(form_choices);
    comp->attach_pending_choices(f);
    comp->syntax_stage_program = stx0;
    if (comp->recorder) {
      comp->recorder->form(*comp, 0, f);
      comp->recorder->syntax_stage_program(*comp);
    }
  }

  return run_staged_and_jit(stx0, *gram, scopes, out_i64, out_value, opts, out_info, aot_ll_path,
                            out_inspect);
}

}  // namespace langwb
