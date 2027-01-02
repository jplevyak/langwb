#include "ifa_bridge/meta_abi.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ifa_bridge/attrs.h"
#include "ifa_bridge/bridge.h"
#include <set>
#include "fa_internal.h"
#include "num.h"

namespace {

langwb::ifa_bridge::MetaSession *g_meta_session = nullptr;
langwb::ifa_bridge::TransferSession *g_transfer_session = nullptr;

langwb::syntax::SyntaxObj *splice_in_place(langwb::syntax::SyntaxObj *node,
                                           const std::string &placeholder,
                                           langwb::syntax::SyntaxObj *repl) {
  if (!node) return nullptr;
  if (node->is_terminal) {
    if (node->text == placeholder) return repl->clone();
    return node;
  }
  if (node->children.size() == 1 && node->children[0]->is_terminal &&
      node->children[0]->text == placeholder) {
    return repl->clone();
  }
  for (size_t i = 0; i < node->children.size(); ++i) {
    node->children[i] = splice_in_place(node->children[i], placeholder, repl);
  }
  return node;
}

}  // namespace

// ============================================================================
// Exported Phase-1 Host ABI (`extern "C"` symbols resolved by LLVM LLJIT)
// ============================================================================

extern "C" int64_t _CG_stx_call() {
  if (!g_meta_session || !g_meta_session->call_site) return 0;
  return 1;  // handle 1 is always call_site
}

static langwb::syntax::SyntaxObj *get_app_args_node(langwb::syntax::SyntaxObj *call) {
  if (!call) return nullptr;
  if (call->core.kind == langwb::parse::CoreFormKind::App) {
    if (call->core.args < 0 || static_cast<size_t>(call->core.args) >= call->children.size()) {
      return nullptr;
    }
    return call->children[static_cast<size_t>(call->core.args)];
  }
  return call->children.size() == 4 ? call->children[2] : nullptr;
}

extern "C" int64_t _CG_stx_arg(int64_t call_h, int64_t idx) {
  if (!g_meta_session || idx < 0) return 0;
  auto *args_node = get_app_args_node(g_meta_session->lookup(call_h));
  if (!args_node) return 0;
  auto args = langwb::macro::MacroExpander::collect_call_args(args_node);
  if (static_cast<size_t>(idx) >= args.size()) return 0;
  return g_meta_session->intern(args[static_cast<size_t>(idx)]);
}

extern "C" int64_t _CG_stx_child(int64_t h, int64_t idx) {
  if (!g_meta_session || idx < 0) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx || static_cast<size_t>(idx) >= stx->children.size()) return 0;
  return g_meta_session->intern(stx->children[static_cast<size_t>(idx)]);
}

extern "C" int64_t _CG_stx_num_children(int64_t h) {
  if (!g_meta_session) return 0;
  auto *stx = g_meta_session->lookup(h);
  return stx ? static_cast<int64_t>(stx->children.size()) : 0;
}

extern "C" int64_t _CG_wb_cons(int64_t h, int64_t t);

// `syntax_children(e)` (Step 14 B2): `e`'s children as a `cons` list of
// syntax handles, in order (terminals included, as `syntax_child` counts
// them). Not syntax: `nil()`.
extern "C" int64_t _CG_stx_children(int64_t h) {
  if (!g_meta_session) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) return 0;
  int64_t list = 0;
  for (size_t i = stx->children.size(); i-- > 0;) {
    list = _CG_wb_cons(g_meta_session->intern(stx->children[i]), list);
  }
  return list;
}

// `syntax_children_named(e, production)` (Step 14 B2): the nodes under `e`
// whose production is `production`, in order, as a `cons` list. It looks
// through every other node (repeater groups, wrappers, separators) but not
// into a match, so a nested form's own nodes are left to it.
extern "C" int64_t _CG_stx_children_named(int64_t h, const char *production) {
  if (!g_meta_session || !production) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) return 0;
  std::vector<langwb::syntax::SyntaxObj *> found;
  std::function<void(langwb::syntax::SyntaxObj *)> walk = [&](langwb::syntax::SyntaxObj *n) {
    for (auto *c : n->children) {
      if (!c || c->is_terminal) continue;
      if (c->symbol == production) {
        found.push_back(c);
      } else {
        walk(c);
      }
    }
  };
  walk(stx);
  int64_t list = 0;
  for (size_t i = found.size(); i-- > 0;) list = _CG_wb_cons(g_meta_session->intern(found[i]), list);
  return list;
}

extern "C" int64_t _CG_stx_parse(const char *start_sym, const char *tmpl) {
  if (!g_meta_session || !g_meta_session->macro_ctx || !start_sym || !tmpl) return 0;
  langwb::parse::ScopedLanguageParse language_code;
  auto *stx = g_meta_session->macro_ctx->parse_template(start_sym, tmpl);
  return g_meta_session->intern(stx);
}

extern "C" int64_t _CG_stx_splice(int64_t tmpl_h, const char *placeholder, int64_t repl_h) {
  if (!g_meta_session || !placeholder) return 0;
  auto *tmpl = g_meta_session->lookup(tmpl_h);
  auto *repl = g_meta_session->lookup(repl_h);
  if (!tmpl || !repl) return 0;
  auto *cloned = tmpl->clone();
  auto *res = splice_in_place(cloned, placeholder, repl);
  return g_meta_session->intern(res);
}

// `syntax_replace_marked(t, key, v, n)`: `t` with each node whose property
// `key` is `v` replaced by `n` (FO-49: a node a check marked, found again
// after the hooks rewrote around it). The nodes on the way are copied.
extern "C" int64_t _CG_stx_replace_marked(int64_t tmpl_h, const char *key, int64_t val,
                                          int64_t repl_h) {
  if (!g_meta_session || !key) return 0;
  auto *tmpl = g_meta_session->lookup(tmpl_h);
  auto *repl = g_meta_session->lookup(repl_h);
  if (!tmpl || !repl) return 0;
  const langwb::syntax::Str k(key);
  bool replaced_once = false;
  std::function<langwb::syntax::SyntaxObj *(const langwb::syntax::SyntaxObj *)> clone_fresh =
      [&](const langwb::syntax::SyntaxObj *src) -> langwb::syntax::SyntaxObj * {
    if (!src) return nullptr;
    auto *copy = src->clone_shallow();
    copy->node_id = langwb::syntax::SyntaxObj::next_node_id();
    copy->children.reserve(src->children.size());
    for (const auto *c : src->children) copy->children.push_back(clone_fresh(c));
    return copy;
  };
  std::function<langwb::syntax::SyntaxObj *(langwb::syntax::SyntaxObj *)> walk =
      [&](langwb::syntax::SyntaxObj *n) -> langwb::syntax::SyntaxObj * {
    if (!n) return n;
    if (auto it = n->props.find(k); it != n->props.end() && it->second == val) {
      if (!replaced_once) {
        replaced_once = true;
        return repl;
      }
      return clone_fresh(repl);
    }
    langwb::syntax::SyntaxObj *out = nullptr;
    for (size_t i = 0; i < n->children.size(); ++i) {
      langwb::syntax::SyntaxObj *c = walk(n->children[i]);
      if (c == n->children[i]) continue;
      if (!out) out = n->clone_shallow(), out->children = n->children;
      out->children[i] = c;
    }
    return out ? out : n;
  };
  return g_meta_session->intern(walk(tmpl));
}

extern "C" int64_t _CG_stx_unhygienic_id(const char *name) {
  if (!g_meta_session || !g_meta_session->macro_ctx || !name) return 0;
  auto *id = g_meta_session->macro_ctx->unhygienic_ident(name);
  return g_meta_session->intern(id);
}

// `syntax_identifier_like(n, name)`: an identifier `name` with `n`'s scopes,
// so it refers as a name written where `n` was would (Racket's
// `datum->syntax`). An analysis macro whose call a language's macro wrote
// can still name a definition of the program, by a node the program wrote
// (Step 17 M4: Own's drop glue calls the program's `drop` declarations).
extern "C" int64_t _CG_stx_ident_like(int64_t h, const char *name) {
  if (!g_meta_session || !name) return 0;
  const langwb::syntax::SyntaxObj *n = g_meta_session->lookup(h);
  if (!n) return 0;
  while (!n->is_terminal && !n->children.empty() && n->children[0]) n = n->children[0];
  auto *id = new langwb::syntax::SyntaxObj();
  id->node_id = langwb::syntax::SyntaxObj::next_node_id();
  id->symbol = "[a-zA-Z_][a-zA-Z0-9_]*";
  id->text = std::string(name);
  id->is_terminal = true;
  id->scopes = n->scopes;
  // The macro's output is flipped by its definition scope; flip it here too,
  // so the identifier comes out with `n`'s scopes.
  const auto *ctx = g_meta_session->macro_ctx;
  if (ctx && ctx->def_scope()) id->scopes.flip(ctx->def_scope());
  return g_meta_session->intern(id);
}

extern "C" int64_t _CG_stx_int(int64_t val) {
  if (!g_meta_session || !g_meta_session->macro_ctx) return 0;
  std::string src;
  if (val == INT64_MIN) {
    src = "((0 - 9223372036854775807) - 1)";
  } else if (val < 0) {
    src = "(0 - " + std::to_string(-val) + ")";
  } else {
    src = std::to_string(val);
  }
  auto *stx = g_meta_session->macro_ctx->parse_template("expr", src);
  return g_meta_session->intern(stx);
}

// `syntax_call(callee, args)` (W9, Step 16): a core `app` node, built without
// surface syntax, so a macro under a grammar where `f(x)` means something
// else (Calc's juxtaposition) can still make a call. `args` is a tuple (its
// `expr` children are the arguments) or one expression (the argument).
extern "C" int64_t _CG_stx_make_call(int64_t callee_h, int64_t args_h) {
  if (!g_meta_session) return 0;
  langwb::syntax::SyntaxObj *callee = g_meta_session->lookup(callee_h);
  langwb::syntax::SyntaxObj *args = g_meta_session->lookup(args_h);
  if (!callee) return 0;
  using langwb::syntax::SyntaxObj;
  auto make = [&](const std::string &symbol, const SyntaxObj *loc) {
    auto *n = new SyntaxObj();
    n->node_id = SyntaxObj::next_node_id();
    n->symbol = symbol;
    n->scopes = callee->scopes;
    n->line = loc->line;
    n->col = loc->col;
    n->end_line = loc->end_line;
    n->end_col = loc->end_col;
    return n;
  };
  // The argument list is a `__call_args` node, whose non-terminal children
  // are the arguments to every collector (`collect_call_args`), however
  // expansion rewrites them; `(` and `)` keep it from being a single-child
  // wrapper that expansion would unwrap.
  auto paren = [&](const char *text, const SyntaxObj *loc) {
    SyntaxObj *p = make(text, loc);
    p->text = text;
    p->is_terminal = true;
    return p;
  };
  SyntaxObj *arg_list = make("__call_args", args ? args : callee);
  arg_list->children.push_back(paren("(", args ? args : callee));
  if (args) {
    // A tuple: some node on its chain of single children has a `,` child.
    SyntaxObj *t = args;
    while (t && !t->is_terminal && t->children.size() == 1) t = t->children[0];
    // A `,` outside any `expr`: directly, or in a `(',' expr)*` group.
    std::function<bool(const SyntaxObj *)> has_comma = [&](const SyntaxObj *n) {
      for (const SyntaxObj *c : n->children) {
        if (c->is_terminal ? c->text == "," : (c->symbol != "expr" && has_comma(c))) return true;
      }
      return false;
    };
    bool tuple = t && !t->is_terminal && has_comma(t);
    if (tuple) {
      // The tuple's `expr` children, also those in `(',' expr)*` groups.
      std::vector<SyntaxObj *> stack(t->children.rbegin(), t->children.rend());
      while (!stack.empty()) {
        SyntaxObj *g = stack.back();
        stack.pop_back();
        if (g->is_terminal) continue;
        if (g->symbol == "expr") {
          arg_list->children.push_back(g);
          continue;
        }
        for (auto it = g->children.rbegin(); it != g->children.rend(); ++it) stack.push_back(*it);
      }
    } else {
      arg_list->children.push_back(args);
    }
    arg_list->text = args->text;
  }
  arg_list->children.push_back(paren(")", args ? args : callee));
  SyntaxObj *app = make("expr", callee);
  if (args) {
    app->end_line = args->end_line;
    app->end_col = args->end_col;
  }
  app->text = callee->text + "(" + (args ? args->text.str() : std::string()) + ")";
  app->core.kind = langwb::parse::CoreFormKind::App;
  app->core.fn = 0;
  app->core.args = 1;
  app->children.push_back(callee);
  app->children.push_back(arg_list);
  return g_meta_session->intern(app);
}

// `syntax_float64(v)`: a float64 literal (Step 16, M0). Not a number or
// infinite: 0 (no syntax).
extern "C" int64_t _CG_stx_float(double val) {
  if (!g_meta_session || !g_meta_session->macro_ctx || !std::isfinite(val)) return 0;
  std::string text = langwb::ifa_bridge::f64_text(std::fabs(val));
  std::string src = std::signbit(val) ? "(0.0 - " + text + ")" : text;
  auto *stx = g_meta_session->macro_ctx->parse_template("expr", src);
  return g_meta_session->intern(stx);
}

extern "C" int64_t _CG_stx_set_prop(int64_t h, const char *key, int64_t val) {
  if (!g_meta_session || !key) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) return 0;
  auto *cloned = stx->clone();
  cloned->props[key] = val;
  return g_meta_session->intern(cloned);
}

// `syntax_annotate(n, key, v)`: sets a property on `n` itself, not a copy,
// so a later stage sees it: a check (which runs on round 0's tree, before
// the analysis stage rewrites it) can leave what it found for an analysis
// macro or hook (Step 17 M4: Own's checker marks where drops go). Returns `n`.
extern "C" int64_t _CG_stx_annotate(int64_t h, const char *key, int64_t val) {
  if (!g_meta_session || !key) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) return 0;
  stx->props[key] = val;
  return h;
}

// A compilation's compile-time store (Step 17 M4): integers by name, which
// one compile-time function leaves for another (a declaration's macro for
// a check or an analysis macro: Own's `drop` declarations). One per
// compilation (`ScopedCompileTimeStore`); a nested one (a language being
// loaded) has its own.
extern "C" int64_t _CG_wb_cons_tagged(int64_t tag, int64_t h, int64_t t);

namespace {
char *gc_dup_string(const std::string &s) {
  char *buf = static_cast<char *>(GC_MALLOC_ATOMIC(s.size() + 1));
  std::memcpy(buf, s.data(), s.size());
  buf[s.size()] = '\0';
  return buf;
}

int64_t make_sorted_string_list(std::vector<std::string> items) {
  std::sort(items.begin(), items.end());
  int64_t list = 0;
  for (size_t i = items.size(); i-- > 0;) {
    char *copy = gc_dup_string(items[i]);
    list = _CG_wb_cons_tagged(2 /* WB_TAG_STR */,
                              static_cast<int64_t>(reinterpret_cast<uintptr_t>(copy)), list);
  }
  return list;
}
}  // namespace

namespace langwb::ifa_bridge {
namespace {
std::vector<std::unordered_map<std::string, int64_t>> g_compile_time_stores;
// Syntax by name (Step 22): each node in a cell the collector sees.
std::vector<std::unordered_map<std::string, langwb::syntax::SyntaxObj **>> g_compile_time_syntax;
// Strings by name (Phase 4): eliminates storing strings as quoted syntax nodes.
std::vector<std::unordered_map<std::string, std::string>> g_compile_time_strings;
// Native Phase-1 maps and sets (Phase 4), 1-based handles scoped per compilation.
struct CtMap {
  std::unordered_map<std::string, int64_t> ints;
  std::unordered_map<std::string, std::string> strs;
};
std::vector<std::vector<CtMap>> g_compile_time_maps;
std::vector<std::vector<std::unordered_set<std::string>>> g_compile_time_sets;
// Module-level definitions emitted by analysis macros/hooks (Phase 4).
std::vector<std::vector<langwb::syntax::SyntaxObj **>> g_pending_emitted_defs;
std::vector<std::unordered_set<std::string>> g_emitted_def_keys;
// The types named by `analysis_separate_contents`, per compilation.
std::vector<std::unordered_set<std::string>> g_separate_contents;
}
void report_compile_time_failure(const char *msg) {
  syntax::SyntaxObj *at = g_meta_session ? g_meta_session->call_site : nullptr;
  {
    diag::Builder b(diag::Severity::Error, "macro", at ? syntax::range_of(at) : diag::SourceRange{},
                    at ? at->node_id : 0);
    b.printf("compile-time code failed here: %s", msg);
    if (at) {
      for (diag::Diagnostic &n : syntax::expansion_notes(at)) b.note(std::move(n));
    }
  }
  if (g_meta_session) g_meta_session->had_error = true;
}
bool separate_contents(const std::string &type) {
  return !g_separate_contents.empty() && g_separate_contents.back().count(type) != 0;
}
std::vector<syntax::SyntaxObj *> take_pending_emitted_definitions() {
  std::vector<syntax::SyntaxObj *> out;
  if (g_pending_emitted_defs.empty()) return out;
  auto &pending = g_pending_emitted_defs.back();
  out.reserve(pending.size());
  for (auto **cell : pending) {
    if (cell && *cell) out.push_back(*cell);
    if (cell) GC_FREE(cell);
  }
  pending.clear();
  return out;
}
ScopedCompileTimeStore::ScopedCompileTimeStore() {
  g_compile_time_stores.emplace_back();
  g_compile_time_syntax.emplace_back();
  g_compile_time_strings.emplace_back();
  g_compile_time_maps.emplace_back();
  g_compile_time_sets.emplace_back();
  g_pending_emitted_defs.emplace_back();
  g_emitted_def_keys.emplace_back();
  g_separate_contents.emplace_back();
}
ScopedCompileTimeStore::~ScopedCompileTimeStore() {
  for (auto &kv : g_compile_time_syntax.back()) GC_FREE(kv.second);
  for (auto **cell : g_pending_emitted_defs.back()) GC_FREE(cell);
  g_compile_time_syntax.pop_back();
  g_compile_time_strings.pop_back();
  g_compile_time_maps.pop_back();
  g_compile_time_sets.pop_back();
  g_pending_emitted_defs.pop_back();
  g_emitted_def_keys.pop_back();
  g_separate_contents.pop_back();
  g_compile_time_stores.pop_back();
}
}  // namespace langwb::ifa_bridge
extern "C" int64_t _CG_ct_set(const char *key, int64_t val) {
  using langwb::ifa_bridge::g_compile_time_stores;
  if (!key || g_compile_time_stores.empty()) return 0;
  g_compile_time_stores.back()[key] = val;
  return val;
}
// `compile_time_set_syntax(key, n)`, `compile_time_get_syntax(key)`: the same
// for a node (a handle is one call's, so an integer can't carry it): 0 when
// unset. Step 22: Own's glue names a `drop` declaration as its binder does.
extern "C" int64_t _CG_ct_set_syntax(const char *key, int64_t h) {
  using langwb::ifa_bridge::g_compile_time_syntax;
  if (!key || !g_meta_session || g_compile_time_syntax.empty()) return 0;
  langwb::syntax::SyntaxObj *n = g_meta_session->lookup(h);
  if (!n) return 0;
  auto *&cell = g_compile_time_syntax.back()[key];
  if (!cell) cell = static_cast<langwb::syntax::SyntaxObj **>(GC_MALLOC_UNCOLLECTABLE(sizeof(*cell)));
  *cell = n;
  return h;
}
extern "C" int64_t _CG_ct_get_syntax(const char *key) {
  using langwb::ifa_bridge::g_compile_time_syntax;
  if (!key || !g_meta_session || g_compile_time_syntax.empty()) return 0;
  auto &m = g_compile_time_syntax.back();
  auto it = m.find(key);
  return it != m.end() ? g_meta_session->intern(*it->second) : 0;
}
// `compile_time_environment(name)`: the environment variable, or "" (Step
// 17 M4: a language's switch, as Own's `OWN_ORACLE`).
extern "C" const char *_CG_ct_getenv(const char *name) {
  const char *v = name ? std::getenv(name) : nullptr;
  if (!v) v = "";
  size_t n = std::strlen(v);
  char *buf = static_cast<char *>(GC_MALLOC_ATOMIC(n + 1));
  std::memcpy(buf, v, n + 1);
  return buf;
}

// `analysis_separate_contents(type)`: asks the analyses after this one to
// keep the objects that may hold a `type` apart by what they hold.
extern "C" int64_t _CG_ct_separate_contents(const char *type) {
  using langwb::ifa_bridge::g_separate_contents;
  if (!type || g_separate_contents.empty()) return 0;
  g_separate_contents.back().insert(type);
  return 1;
}

extern "C" int64_t _CG_ct_get(const char *key) {
  using langwb::ifa_bridge::g_compile_time_stores;
  if (!key || g_compile_time_stores.empty()) return 0;
  auto &m = g_compile_time_stores.back();
  auto it = m.find(key);
  return it != m.end() ? it->second : 0;
}

extern "C" int64_t _CG_ct_set_str(const char *key, const char *val) {
  using langwb::ifa_bridge::g_compile_time_strings;
  if (!key || g_compile_time_strings.empty()) return 0;
  g_compile_time_strings.back()[key] = val ? val : "";
  return 0;
}

extern "C" const char *_CG_ct_get_str(const char *key) {
  using langwb::ifa_bridge::g_compile_time_strings;
  if (!key || g_compile_time_strings.empty()) return gc_dup_string("");
  auto &m = g_compile_time_strings.back();
  auto it = m.find(key);
  return gc_dup_string(it != m.end() ? it->second : std::string());
}

extern "C" int64_t _CG_ct_has_str(const char *key) {
  using langwb::ifa_bridge::g_compile_time_strings;
  if (!key || g_compile_time_strings.empty()) return 0;
  return g_compile_time_strings.back().count(key) ? 1 : 0;
}

namespace {
langwb::ifa_bridge::CtMap *lookup_ct_map(int64_t handle) {
  using langwb::ifa_bridge::g_compile_time_maps;
  if (g_compile_time_maps.empty() || handle <= 0) return nullptr;
  auto &v = g_compile_time_maps.back();
  if (static_cast<size_t>(handle) > v.size()) return nullptr;
  return &v[static_cast<size_t>(handle - 1)];
}

std::unordered_set<std::string> *lookup_ct_set(int64_t handle) {
  using langwb::ifa_bridge::g_compile_time_sets;
  if (g_compile_time_sets.empty() || handle <= 0) return nullptr;
  auto &v = g_compile_time_sets.back();
  if (static_cast<size_t>(handle) > v.size()) return nullptr;
  return &v[static_cast<size_t>(handle - 1)];
}
}  // namespace

extern "C" int64_t _CG_ct_map_new() {
  using langwb::ifa_bridge::g_compile_time_maps;
  if (g_compile_time_maps.empty()) return 0;
  g_compile_time_maps.back().emplace_back();
  return static_cast<int64_t>(g_compile_time_maps.back().size());
}

extern "C" int64_t _CG_ct_map_set(int64_t h, const char *key, int64_t val) {
  auto *m = lookup_ct_map(h);
  if (!m || !key) return 0;
  m->ints[key] = val;
  return val;
}

extern "C" int64_t _CG_ct_map_get(int64_t h, const char *key, int64_t def) {
  auto *m = lookup_ct_map(h);
  if (!m || !key) return def;
  auto it = m->ints.find(key);
  return it != m->ints.end() ? it->second : def;
}

extern "C" int64_t _CG_ct_map_has(int64_t h, const char *key) {
  auto *m = lookup_ct_map(h);
  if (!m || !key) return 0;
  return (m->ints.count(key) || m->strs.count(key)) ? 1 : 0;
}

extern "C" int64_t _CG_ct_map_remove(int64_t h, const char *key) {
  auto *m = lookup_ct_map(h);
  if (!m || !key) return 0;
  size_t n = m->ints.erase(key) + m->strs.erase(key);
  return n > 0 ? 1 : 0;
}

extern "C" int64_t _CG_ct_map_size(int64_t h) {
  auto *m = lookup_ct_map(h);
  if (!m) return 0;
  size_t count = m->ints.size();
  for (const auto &[k, _] : m->strs) {
    if (!m->ints.count(k)) ++count;
  }
  return static_cast<int64_t>(count);
}

extern "C" int64_t _CG_ct_map_set_str(int64_t h, const char *key, const char *val) {
  auto *m = lookup_ct_map(h);
  if (!m || !key) return 0;
  m->strs[key] = val ? val : "";
  return 0;
}

extern "C" const char *_CG_ct_map_get_str(int64_t h, const char *key) {
  auto *m = lookup_ct_map(h);
  if (!m || !key) return gc_dup_string("");
  auto it = m->strs.find(key);
  return gc_dup_string(it != m->strs.end() ? it->second : std::string());
}

extern "C" int64_t _CG_ct_map_keys(int64_t h) {
  auto *m = lookup_ct_map(h);
  if (!m) return 0;
  std::unordered_set<std::string> seen;
  std::vector<std::string> keys;
  for (const auto &[k, _] : m->ints) {
    if (seen.insert(k).second) keys.push_back(k);
  }
  for (const auto &[k, _] : m->strs) {
    if (seen.insert(k).second) keys.push_back(k);
  }
  return make_sorted_string_list(std::move(keys));
}

extern "C" int64_t _CG_ct_set_new() {
  using langwb::ifa_bridge::g_compile_time_sets;
  if (g_compile_time_sets.empty()) return 0;
  g_compile_time_sets.back().emplace_back();
  return static_cast<int64_t>(g_compile_time_sets.back().size());
}

extern "C" int64_t _CG_ct_set_add(int64_t h, const char *elem) {
  auto *s = lookup_ct_set(h);
  if (!s || !elem) return 0;
  return s->insert(elem).second ? 1 : 0;
}

extern "C" int64_t _CG_ct_set_has(int64_t h, const char *elem) {
  auto *s = lookup_ct_set(h);
  if (!s || !elem) return 0;
  return s->count(elem) ? 1 : 0;
}

extern "C" int64_t _CG_ct_set_remove(int64_t h, const char *elem) {
  auto *s = lookup_ct_set(h);
  if (!s || !elem) return 0;
  return s->erase(elem) > 0 ? 1 : 0;
}

extern "C" int64_t _CG_ct_set_size(int64_t h) {
  auto *s = lookup_ct_set(h);
  return s ? static_cast<int64_t>(s->size()) : 0;
}

extern "C" int64_t _CG_ct_set_elements(int64_t h) {
  auto *s = lookup_ct_set(h);
  if (!s) return 0;
  std::vector<std::string> elems(s->begin(), s->end());
  return make_sorted_string_list(std::move(elems));
}

// Phase 4: emit a module-level helper definition once per unique `key` during
// an analysis macro or analysis hook. Applies the active macro's exit flips so
// scopes match a directly returned expansion.
extern "C" int64_t _CG_attr_emit_def(const char *key, int64_t h) {
  using langwb::ifa_bridge::g_emitted_def_keys;
  using langwb::ifa_bridge::g_pending_emitted_defs;
  if (!key || !*key || !g_meta_session || g_emitted_def_keys.empty()) return 0;
  if (g_emitted_def_keys.back().count(key)) return 0;
  langwb::syntax::SyntaxObj *def = g_meta_session->lookup(h);
  if (!def) return 0;
  // Flip only `def_scope` (not this call site's `intro_scope`) so the emitted
  // helper belongs to the defining language/module and is hygienically visible
  // to every expansion of that language's macros across the module.
  if (const auto *ctx = g_meta_session->macro_ctx) {
    if (ctx->def_scope() != 0) def = def->flip_scope(ctx->def_scope());
  }
  g_emitted_def_keys.back().insert(key);
  auto **cell = static_cast<langwb::syntax::SyntaxObj **>(
      GC_MALLOC_UNCOLLECTABLE(sizeof(langwb::syntax::SyntaxObj *)));
  *cell = def;
  g_pending_emitted_defs.back().push_back(cell);
  return 1;
}

extern "C" int64_t _CG_attr_has_def(const char *key) {
  using langwb::ifa_bridge::g_emitted_def_keys;
  if (!key || g_emitted_def_keys.empty()) return 0;
  return g_emitted_def_keys.back().count(key) ? 1 : 0;
}

extern "C" int64_t _CG_stx_get_prop(int64_t h, const char *key) {
  if (!g_meta_session || !key) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) return 0;
  auto it = stx->props.find(key);
  return it != stx->props.end() ? it->second : 0;
}

extern "C" int64_t _CG_stx_has_prop(int64_t h, const char *key) {
  if (!g_meta_session || !key) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) return 0;
  return stx->props.find(key) != stx->props.end() ? 1 : 0;
}

extern "C" int64_t _CG_stx_local_expand(int64_t h) {
  if (!g_meta_session || !g_meta_session->macro_ctx) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) return 0;
  auto *expanded = g_meta_session->macro_ctx->local_expand(stx);
  return g_meta_session->intern(expanded);
}

extern "C" int64_t _CG_stx_is_core(int64_t h, const char *kind_name) {
  if (!g_meta_session || !kind_name) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) return 0;
  return std::string_view(langwb::parse::core_form_name(stx->core.kind)) == kind_name ? 1 : 0;
}

static void append_leaf_text(const langwb::syntax::SyntaxObj *n, std::string &out) {
  if (!n) return;
  if (n->is_terminal) {
    if (n->text.empty()) return;
    if (!out.empty()) out.push_back(' ');
    out += n->text;
    return;
  }
  for (const auto *c : n->children) append_leaf_text(c, out);
}

// The node's own token is `expected`; a node without one (a wrapper around an
// identifier, say) is compared by its source text, as `syntax_text` gives it.
extern "C" int64_t _CG_stx_text_eq(int64_t h, const char *expected) {
  if (!g_meta_session || !expected) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) return 0;
  if (!stx->text.empty()) return stx->text == expected ? 1 : 0;
  std::string out;
  append_leaf_text(stx, out);
  return out == expected ? 1 : 0;
}

// Source text of a syntax node as a GC-allocated string: an identifier's name,
// a literal's spelling (string literals keep their quotes), or the terminals of
// a larger node joined by single spaces. Returns "" for a null handle.
extern "C" const char *_CG_stx_text(int64_t h) {
  std::string out;
  if (g_meta_session) append_leaf_text(g_meta_session->lookup(h), out);
  char *buf = static_cast<char *>(GC_MALLOC_ATOMIC(out.size() + 1));
  std::memcpy(buf, out.data(), out.size());
  buf[out.size()] = '\0';
  return buf;
}

// Gives node `dst` (not its subtree) the source location of `src`, in place,
// so diagnostics on a template node produced by `stx_parse` point at the user
// syntax it stands for. Returns `dst`, or 0 if either handle is invalid.
extern "C" int64_t _CG_stx_copy_loc(int64_t dst_h, int64_t src_h) {
  if (!g_meta_session) return 0;
  auto *dst = g_meta_session->lookup(dst_h);
  auto *src = g_meta_session->lookup(src_h);
  if (!dst || !src) return 0;
  dst->line = src->line;
  dst->col = src->col;
  dst->end_line = src->end_line;
  dst->end_col = src->end_col;
  dst->file = src->file;
  // Only the position: `dst`'s provenance is the expansion that produces it.
  dst->located = true;
  return dst_h;
}

// Names node `h`'s role in diagnostics (see `SyntaxObj::description`), in
// place. Returns `h`, or 0 if the handle is invalid.
extern "C" int64_t _CG_stx_describe(int64_t h, const char *text) {
  if (!g_meta_session) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) return 0;
  stx->description = text ? text : "";
  return h;
}

extern "C" int64_t _CG_stx_symbol_eq(int64_t h, const char *expected) {
  if (!g_meta_session || !expected) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) return 0;
  return stx->symbol == expected ? 1 : 0;
}

extern "C" int64_t _CG_stx_num_args(int64_t h) {
  if (!g_meta_session) return 0;
  auto *args_node = get_app_args_node(g_meta_session->lookup(h));
  if (!args_node) return 0;
  return static_cast<int64_t>(langwb::macro::MacroExpander::collect_call_args(args_node).size());
}

static const langwb::syntax::SyntaxObj *unwrap_id_for_abi(const langwb::syntax::SyntaxObj *n) {
  while (n && !n->is_terminal && n->children.size() == 1 &&
         (n->core.kind == langwb::parse::CoreFormKind::None ||
          n->core.kind == langwb::parse::CoreFormKind::PassThrough ||
          n->core.kind == langwb::parse::CoreFormKind::Ident)) {
    n = n->children[0];
  }
  return (n && n->is_terminal) ? n : nullptr;
}

extern "C" int64_t _CG_stx_is_ident(int64_t h) {
  if (!g_meta_session) return 0;
  auto *stx = unwrap_id_for_abi(g_meta_session->lookup(h));
  if (!stx || stx->text.empty()) return 0;
  unsigned char c = static_cast<unsigned char>(stx->text[0]);
  return (std::isalpha(c) || c == '_') ? 1 : 0;
}

extern "C" const char *_CG_stx_identifier_kind(int64_t h) {
  const char *kind = "";
  if (g_meta_session && g_meta_session->identifier_kind) {
    auto *stx = unwrap_id_for_abi(g_meta_session->lookup(h));
    if (stx && !stx->text.empty() &&
        (std::isalpha(static_cast<unsigned char>(stx->text[0])) || stx->text[0] == '_')) {
      const auto *ctx = g_meta_session->macro_ctx;
      // Resolve in the environment's view: undo the macro's definition-scope flip.
      langwb::syntax::SyntaxObj probe = *stx;
      if (ctx && ctx->def_scope()) probe.scopes.flip(ctx->def_scope());
      kind = g_meta_session->identifier_kind(&probe, ctx ? ctx->lexical_env() : nullptr);
      // FO-17: a constructor the name's code can see, among the program's
      // (the macro's own Workbench is its language's).
      if (!*kind && ctx && ctx->expander()) {
        if (const langwb::ifa_bridge::PrimRegistry *reg = ctx->expander()->program_prims()) {
          if (const langwb::ifa_bridge::AdtVariant *v = reg->find_variant(probe.text); v && v->visible_to(probe.scopes))
            kind = "constructor";
        }
      }
    }
  }
  size_t n = std::strlen(kind);
  char *buf = static_cast<char *>(GC_MALLOC_ATOMIC(n + 1));
  std::memcpy(buf, kind, n + 1);
  return buf;
}

extern "C" int64_t _CG_stx_has_same_scopes(int64_t a, int64_t b) {
  if (!g_meta_session) return 0;
  auto *sa = g_meta_session->lookup(a);
  auto *sb = g_meta_session->lookup(b);
  if (!sa || !sb) return 0;
  return (sa->scopes == sb->scopes) ? 1 : 0;
}

extern "C" int64_t _CG_stx_bound_id_eq(int64_t a, int64_t b) {
  if (!g_meta_session) return 0;
  auto *sa = unwrap_id_for_abi(g_meta_session->lookup(a));
  auto *sb = unwrap_id_for_abi(g_meta_session->lookup(b));
  if (!sa || !sb) return 0;
  return (sa->text == sb->text && sa->scopes == sb->scopes) ? 1 : 0;
}

extern "C" int64_t _CG_stx_free_id_eq(int64_t a, int64_t b) {
  if (!g_meta_session) return 0;
  auto *sa = unwrap_id_for_abi(g_meta_session->lookup(a));
  auto *sb = unwrap_id_for_abi(g_meta_session->lookup(b));
  if (!sa || !sb) return 0;
  const auto *env =
      g_meta_session->macro_ctx ? g_meta_session->macro_ctx->lexical_env() : nullptr;
  if (env) {
    // Resolve in the environment's view: undo the macro's definition-scope flip.
    langwb::syntax::ScopeSet ssa = sa->scopes, ssb = sb->scopes;
    if (langwb::syntax::ScopeId ds = g_meta_session->macro_ctx->def_scope()) {
      ssa.flip(ds);
      ssb.flip(ds);
    }
    auto ra = env->resolve(sa->text, ssa);
    auto rb = env->resolve(sb->text, ssb);
    if (ra.has_value() != rb.has_value()) return 0;
    if (ra.has_value()) return (*ra == *rb) ? 1 : 0;
  } else if (g_meta_session->macro_ctx && g_meta_session->macro_ctx->attrs()) {
    // The analysis stage has no environment, but the lowering resolved the
    // analyzed program's names: a shadowing `x` is not the `x` it shadows.
    // A name made since (by a macro) has no binder, and compares by text.
    const auto *attrs = g_meta_session->macro_ctx->attrs();
    uint64_t ba = attrs->binding_of(sa->node_id), bb = attrs->binding_of(sb->node_id);
    if (ba && bb) return ba == bb ? 1 : 0;
  }
  return (sa->text == sb->text) ? 1 : 0;
}


// True (after reporting it once) when a syntax macro or hook reads analysis
// results, which exist only for analysis macros and checks.
static bool syntax_stage_reads_analysis(const char *name) {
  if (!g_meta_session || !g_meta_session->syntax_stage) return false;
  if (!g_meta_session->had_error) {
    langwb::syntax::SyntaxObj *at = g_meta_session->call_site;
    langwb::diag::emitf(langwb::diag::Severity::Error, "phase",
                        at ? langwb::syntax::range_of(at) : langwb::diag::SourceRange{},
                        "'%s' reads analysis results, which a syntax macro or hook doesn't "
                        "have: use an analysis_macro, analysis_form_macro or check\n",
                        name);
    g_meta_session->had_error = true;
  }
  return true;
}

extern "C" int64_t _CG_attr_is_const_i64(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_is_constant_int64")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  return g_meta_session->macro_ctx->attrs()->is_const_i64(stx) ? 1 : 0;
}

extern "C" int64_t _CG_attr_const_i64(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_constant_int64")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  int64_t val = 0;
  g_meta_session->macro_ctx->attrs()->is_const_i64(stx, &val);
  return val;
}

// bool constants (Step 14 C1): `analysis_is_constant_bool`,
// `analysis_constant_bool` (false when not a constant).
extern "C" int64_t _CG_attr_is_const_bool(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_is_constant_bool")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return 0;
  }
  return g_meta_session->macro_ctx->attrs()->is_const_bool(g_meta_session->lookup(h)) ? 1 : 0;
}

extern "C" int64_t _CG_attr_const_bool(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_constant_bool")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return 0;
  }
  bool val = false;
  g_meta_session->macro_ctx->attrs()->is_const_bool(g_meta_session->lookup(h), &val);
  return val ? 1 : 0;
}

// Call targets (Step 14 A1). The call's node: the form a `check call`
// matches, or a call a macro builds or finds. Primitives are not targets.
static const std::vector<std::string> *call_targets_of(int64_t h) {
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return nullptr;
  }
  auto *stx = g_meta_session->lookup(h);
  // Through single-child wrappers to the call node; in the contour being
  // expanded, as the other queries.
  const auto *attrs = g_meta_session->macro_ctx->attrs();
  while (stx) {
    const auto *a = attrs->get(stx);
    if (a && !a->call_targets.empty()) return &a->call_targets;
    if (stx->is_terminal || stx->children.size() != 1 ||
        stx->core.kind == langwb::parse::CoreFormKind::App) break;
    stx = stx->children[0];
  }
  return nullptr;
}

extern "C" int64_t _CG_attr_call_target_count(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_call_target_count")) return 0;
  const auto *t = call_targets_of(h);
  return t ? static_cast<int64_t>(t->size()) : 0;
}

// Whether the call may reach the function `f` names: `f`'s value is one
// function, and it is among the call's targets.
extern "C" int64_t _CG_attr_call_target_is(int64_t call_h, int64_t f_h) {
  if (syntax_stage_reads_analysis("analysis_call_target_is")) return 0;
  const auto *t = call_targets_of(call_h);
  if (!t) return 0;
  const auto *fa = g_meta_session->macro_ctx->attrs()->get(g_meta_session->lookup(f_h));
  if (!fa || fa->type_names.size() != 1) return 0;
  for (const auto &name : *t) {
    if (name == fa->type_names[0]) return 1;
  }
  return 0;
}

// Liveness (Step 14 A2): false only when the expression's value is known
// to be unused (IFA found no use of it in any contour, or in this one);
// an expression IFA tracks no value for (a literal, a plain reference)
// counts as live.
extern "C" int64_t _CG_attr_is_live(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_is_live")) return 1;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return 1;
  }
  const auto *a = g_meta_session->macro_ctx->attrs()->get(g_meta_session->lookup(h));
  if (!a || !a->live_known) return 1;
  return a->live ? 1 : 0;
}

// Purity (Step 14 A4): the call reaches only pure functions (see
// `compute_purity` in bridge.cc), or is a functional primitive's. Not a
// call, or not analyzed: false.
extern "C" int64_t _CG_attr_is_pure(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_is_pure")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *attrs = g_meta_session->macro_ctx->attrs();
  while (stx) {
    const auto *a = attrs->get(stx);
    if (a && a->pure_known) return a->pure ? 1 : 0;
    if (stx->is_terminal || stx->children.size() != 1 ||
        stx->core.kind == langwb::parse::CoreFormKind::App) break;
    stx = stx->children[0];
  }
  return 0;
}

// Parameter modes (Step 17 M0, a prototype of W1): what the functions call
// `h` may reach do with its argument `k` (0 read, 1 write, 2 keep), joined
// over targets (and contours, outside a contour view); -1 when unknown (not
// a call, not analyzed, or the argument is not of a record type anywhere).
static const langwb::ifa_bridge::NodeAttr *call_attr(int64_t h) {
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return nullptr;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *attrs = g_meta_session->macro_ctx->attrs();
  while (stx) {
    const auto *a = attrs->get(stx);
    if (a && !a->arg_modes.empty()) return a;
    if (stx->is_terminal || stx->children.size() != 1 ||
        stx->core.kind == langwb::parse::CoreFormKind::App) break;
    stx = stx->children[0];
  }
  return nullptr;
}

extern "C" int64_t _CG_attr_param_mode(int64_t h, int64_t k) {
  if (syntax_stage_reads_analysis("analysis_param_mode")) return -1;
  const auto *a = call_attr(h);
  if (!a || k < 0 || static_cast<size_t>(k) >= a->arg_modes.size()) return -1;
  return a->arg_modes[static_cast<size_t>(k)];
}

// Step 17 M5 (W8 a): whether call `h`'s result is a borrow of argument `k`:
// 0 no, 1 shared, 2 mutable (3: either, by target).
extern "C" int64_t _CG_attr_result_borrow(int64_t h, int64_t k) {
  if (syntax_stage_reads_analysis("analysis_result_borrow")) return 0;
  const auto *a = call_attr(h);
  if (!a || k < 0 || static_cast<size_t>(k) >= a->arg_result_borrows.size()) return 0;
  return a->arg_result_borrows[static_cast<size_t>(k)];
}

// Why argument `k` has its mode: "push stores it into field 'items' ...", or "".
extern "C" const char *_CG_attr_param_mode_reason(int64_t h, int64_t k) {
  std::string out;
  if (!syntax_stage_reads_analysis("analysis_param_mode_reason")) {
    const auto *a = call_attr(h);
    if (a && k >= 0 && static_cast<size_t>(k) < a->arg_mode_reasons.size()) {
      out = a->arg_mode_reasons[static_cast<size_t>(k)];
    }
  }
  char *buf = static_cast<char *>(GC_MALLOC_ATOMIC(out.size() + 1));
  std::memcpy(buf, out.data(), out.size());
  buf[out.size()] = '\0';
  return buf;
}

// Step 17 M2: where argument `k`'s mode comes from: the store, return or
// call in the callee that made it (a node), or 0.
extern "C" int64_t _CG_attr_param_mode_site(int64_t h, int64_t k) {
  if (syntax_stage_reads_analysis("analysis_param_mode_site")) return 0;
  const auto *a = call_attr(h);
  if (!a || k < 0 || static_cast<size_t>(k) >= a->arg_mode_sites.size()) return 0;
  const auto *site = a->arg_mode_sites[static_cast<size_t>(k)];
  return site ? g_meta_session->intern(const_cast<langwb::syntax::SyntaxObj *>(site)) : 0;
}

// Step 18 W1: what evaluating `h` reads and writes (`analysis_effect_*`):
// the count, and for effect `i` its object group (an id), the group's type
// name, 1 when it is written, the access (a node) and where the group is
// made (a node).
static const langwb::ifa_bridge::NodeAttr *effect_attr(int64_t h) {
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) return nullptr;
  auto *stx = g_meta_session->lookup(h);
  const auto *attrs = g_meta_session->macro_ctx->attrs();
  while (stx) {
    const auto *a = attrs->get(stx);
    if (a && !a->effects.empty()) return a;
    if (stx->is_terminal || stx->children.size() != 1 ||
        stx->core.kind == langwb::parse::CoreFormKind::App) break;
    stx = stx->children[0];
  }
  return nullptr;
}
static const langwb::ifa_bridge::NodeAttr::Effect *effect_at(int64_t h, int64_t i) {
  const auto *a = effect_attr(h);
  if (!a || i < 0 || static_cast<size_t>(i) >= a->effects.size()) return nullptr;
  return &a->effects[static_cast<size_t>(i)];
}
extern "C" int64_t _CG_attr_effect_count(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_effect_count")) return 0;
  const auto *a = effect_attr(h);
  return a ? static_cast<int64_t>(a->effects.size()) : 0;
}
extern "C" int64_t _CG_attr_effect_group(int64_t h, int64_t i) {
  if (syntax_stage_reads_analysis("analysis_effect_group")) return 0;
  const auto *e = effect_at(h, i);
  return e ? e->group : 0;
}
extern "C" int64_t _CG_attr_effect_writes(int64_t h, int64_t i) {
  if (syntax_stage_reads_analysis("analysis_effect_writes")) return 0;
  const auto *e = effect_at(h, i);
  return e && e->writes ? 1 : 0;
}
extern "C" int64_t _CG_attr_effect_site(int64_t h, int64_t i) {
  if (syntax_stage_reads_analysis("analysis_effect_site")) return 0;
  const auto *e = effect_at(h, i);
  return e && e->site ? g_meta_session->intern(const_cast<langwb::syntax::SyntaxObj *>(e->site)) : 0;
}
extern "C" int64_t _CG_attr_effect_made(int64_t h, int64_t i) {
  if (syntax_stage_reads_analysis("analysis_effect_made")) return 0;
  const auto *e = effect_at(h, i);
  return e && e->made ? g_meta_session->intern(const_cast<langwb::syntax::SyntaxObj *>(e->made)) : 0;
}
extern "C" int64_t _CG_attr_effect_via(int64_t h, int64_t i) {
  if (syntax_stage_reads_analysis("analysis_effect_via")) return 0;
  const auto *e = effect_at(h, i);
  return e && e->via ? g_meta_session->intern(const_cast<langwb::syntax::SyntaxObj *>(e->via)) : 0;
}
// Step 20 M4: whether effect `i` is of the reads marked with the property
// `effect_tag` (they are effects apart from the group's others).
extern "C" int64_t _CG_attr_effect_is_tagged(int64_t h, int64_t i) {
  if (syntax_stage_reads_analysis("analysis_effect_is_tagged")) return 0;
  const auto *e = effect_at(h, i);
  return e && e->tagged ? 1 : 0;
}
// `analysis_check_output()`: asks for `check output` on the final program.
extern "C" int64_t _CG_attr_check_output() {
  if (syntax_stage_reads_analysis("analysis_check_output")) return 0;
  langwb::macro::analysis_round().check_output = true;
  return 1;
}
// `analysis_share_functions(prefix)`: asks that the local functions whose names
// start with `prefix`, use nothing around them and are the same be written once.
extern "C" int64_t _CG_attr_share_functions(const char *prefix) {
  if (syntax_stage_reads_analysis("analysis_share_functions")) return 0;
  if (!prefix || !*prefix) return 0;
  langwb::macro::analysis_round().share_prefix = prefix;
  return 1;
}
// Step 20: whether some contour of the function `a` and `b` are both in has
// `a`'s effect `i` and `b`'s effect `j`: joined over its calls, a function
// has pairs of effects that no one call has.
extern "C" int64_t _CG_attr_effects_meet(int64_t a, int64_t i, int64_t b, int64_t j) {
  if (syntax_stage_reads_analysis("analysis_effects_meet")) return 0;
  const auto *x = effect_at(a, i), *y = effect_at(b, j);
  if (!x || !y) return 0;
  for (const void *c : x->contours)
    if (std::binary_search(y->contours.begin(), y->contours.end(), c, std::less<const void *>())) return 1;
  return 0;
}
// Step 19: the record groups `h`'s value may be (`analysis_value_group_*`),
// and whether a group's objects may reach another's through fields, one
// or more (`analysis_group_reaches`).
static const langwb::ifa_bridge::NodeAttr *value_group_attr(int64_t h) {
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) return nullptr;
  auto *stx = g_meta_session->lookup(h);
  const auto *attrs = g_meta_session->macro_ctx->attrs();
  while (stx) {
    const auto *a = attrs->get(stx);
    if (a && !a->value_groups.empty()) return a;
    if (stx->is_terminal || stx->children.size() != 1) break;
    stx = stx->children[0];
  }
  return nullptr;
}
extern "C" int64_t _CG_attr_value_group_count(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_value_group_count")) return 0;
  const auto *a = value_group_attr(h);
  return a ? static_cast<int64_t>(a->value_groups.size()) : 0;
}
extern "C" int64_t _CG_attr_value_group(int64_t h, int64_t i) {
  if (syntax_stage_reads_analysis("analysis_value_group")) return 0;
  const auto *a = value_group_attr(h);
  if (!a || i < 0 || static_cast<size_t>(i) >= a->value_groups.size()) return 0;
  return a->value_groups[static_cast<size_t>(i)].first;
}
extern "C" int64_t _CG_attr_group_reaches(int64_t g, int64_t to) {
  if (syntax_stage_reads_analysis("analysis_group_reaches")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) return 0;
  return g_meta_session->macro_ctx->attrs()->group_reaches(static_cast<int>(g), static_cast<int>(to))
             ? 1
             : 0;
}
static const char *gc_string(const std::string &out);
extern "C" const char *_CG_attr_value_group_type(int64_t h, int64_t i) {
  std::string out;
  if (!syntax_stage_reads_analysis("analysis_value_group_type")) {
    const auto *a = value_group_attr(h);
    if (a && i >= 0 && static_cast<size_t>(i) < a->value_groups.size()) out = a->value_groups[static_cast<size_t>(i)].second;
  }
  return gc_string(out);
}
extern "C" const char *_CG_attr_effect_type(int64_t h, int64_t i) {
  std::string out;
  if (!syntax_stage_reads_analysis("analysis_effect_type")) {
    const auto *e = effect_at(h, i);
    if (e) out = e->type;
  }
  return gc_string(out);
}

// Step 24: the fields effect `i` writes, by name, space-separated ("[]": an
// element).
extern "C" const char *_CG_attr_effect_fields(int64_t h, int64_t i) {
  std::string out;
  if (!syntax_stage_reads_analysis("analysis_effect_fields")) {
    const auto *e = effect_at(h, i);
    if (e) out = e->fields;
  }
  return gc_string(out);
}

// Step 24: the impure primitives call `h`'s targets call, by name,
// space-separated: through any calls, or (`direct`) in their own bodies.
extern "C" const char *_CG_attr_call_primitives(int64_t h, int64_t direct) {
  std::string out;
  if (!syntax_stage_reads_analysis("analysis_call_primitives") && g_meta_session && g_meta_session->macro_ctx &&
      g_meta_session->macro_ctx->attrs()) {
    auto *stx = g_meta_session->lookup(h);
    const auto *attrs = g_meta_session->macro_ctx->attrs();
    while (stx) {
      const auto *a = attrs->get(stx);
      if (a && !a->call_prims.empty()) { out = direct ? a->call_prims_own : a->call_prims; break; }
      if (stx->is_terminal || stx->children.size() != 1) break;
      stx = stx->children[0];
    }
  }
  return gc_string(out);
}

// Step 18 (W1, rule 8): whether the value of `h` may be shared because
// nothing in the program writes any object it may be, or reaches, after
// construction (joined over contours): 1 yes, 0 no or not a record value.
static const langwb::ifa_bridge::NodeAttr *unwritten_attr(int64_t h) {
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) return nullptr;
  auto *stx = g_meta_session->lookup(h);
  const auto *attrs = g_meta_session->macro_ctx->attrs();
  while (stx) {
    const auto *a = attrs->get(stx);
    if (a && a->unwritten_known) return a;
    if (stx->is_terminal || stx->children.size() != 1) break;
    stx = stx->children[0];
  }
  return nullptr;
}
extern "C" int64_t _CG_attr_is_unwritten(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_is_unwritten")) return 0;
  const auto *a = unwritten_attr(h);
  return a && a->unwritten ? 1 : 0;
}
// A write that stops it (a node), or 0.
extern "C" int64_t _CG_attr_unwritten_site(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_unwritten_site")) return 0;
  const auto *a = unwritten_attr(h);
  if (!a || a->unwritten || !a->unwritten_site) return 0;
  return g_meta_session->intern(const_cast<langwb::syntax::SyntaxObj *>(a->unwritten_site));
}
// The call in `h`'s function that reaches that write, or 0 (the write is
// there, or not reached from it).
extern "C" int64_t _CG_attr_unwritten_call(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_unwritten_call")) return 0;
  const auto *a = unwritten_attr(h);
  if (!a || a->unwritten || !a->unwritten_call) return 0;
  return g_meta_session->intern(const_cast<langwb::syntax::SyntaxObj *>(a->unwritten_call));
}
static const char *gc_string(const std::string &out);
// Why: "a Node it may be is written here", "a Cons it reaches is written here", or "".
extern "C" const char *_CG_attr_unwritten_reason(int64_t h) {
  std::string out;
  if (!syntax_stage_reads_analysis("analysis_unwritten_reason")) {
    const auto *a = unwritten_attr(h);
    if (a && !a->unwritten) out = a->unwritten_reason;
  }
  return gc_string(out);
}

// Step 21: an integer's range where it is an operand, an argument or a result
// (joined over contours); all of int64 when nothing is known.
static const langwb::ifa_bridge::NodeAttr *int_attr(int64_t h) {
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) return nullptr;
  auto *stx = g_meta_session->lookup(h);
  const auto *attrs = g_meta_session->macro_ctx->attrs();
  while (stx) {
    const auto *a = attrs->get_without_demand(stx);
    if (a && a->int_known) return a;
    if (stx->is_terminal || stx->children.size() != 1) break;
    stx = stx->children[0];
  }
  return nullptr;
}
extern "C" int64_t _CG_attr_int_minimum(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_int_minimum")) return INT64_MIN;
  const auto *a = int_attr(h);
  return a ? a->int_lo : INT64_MIN;
}
extern "C" int64_t _CG_attr_int_maximum(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_int_maximum")) return INT64_MAX;
  const auto *a = int_attr(h);
  return a ? a->int_hi : INT64_MAX;
}
// 0 never zero, 1 always, 2 perhaps (or not an int64, or never reached).
extern "C" int64_t _CG_attr_int_zero(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_int_zero")) return 2;
  const auto *a = int_attr(h);
  return a ? a->int_zero : 2;
}
// For a divisor that is perhaps zero: a call in which it always is, or 0.
extern "C" int64_t _CG_attr_int_zero_call(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_int_zero_call")) return 0;
  const auto *a = int_attr(h);
  if (!a || !a->int_zero_call) return 0;
  return g_meta_session->intern(const_cast<langwb::syntax::SyntaxObj *>(a->int_zero_call));
}

// Step 17 M3: what a function does with each of its parameters, by a node
// whose value is the function (a lambda, or a name bound to one): the
// count, names and modes (joined over its contours: the strictest), why,
// and where. A closure's captures come first, as parameters named like
// the captured variables (langwb passes them so).
static const char *gc_string(const std::string &out);
static const langwb::ifa_bridge::NodeAttr *fn_attr(int64_t h) {
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) return nullptr;
  auto *stx = g_meta_session->lookup(h);
  const auto *attrs = g_meta_session->macro_ctx->attrs();
  while (stx) {
    const auto *a = attrs->get(stx);
    if (a && (!a->param_modes.empty() || a->fn_reached)) return a;
    if (stx->is_terminal || stx->children.size() != 1 ||
        stx->core.kind == langwb::parse::CoreFormKind::App) break;
    stx = stx->children[0];
  }
  return nullptr;
}
// The contour-joined entry for parameter `i`: the one with the highest mode.
static const langwb::ifa_bridge::ParamModeAttr *fn_param(int64_t h, int64_t i) {
  const auto *a = fn_attr(h);
  if (!a) return nullptr;
  const langwb::ifa_bridge::ParamModeAttr *best = nullptr;
  for (const auto &pm : a->param_modes) {
    if (pm.param != i) continue;
    if (!best || pm.mode > best->mode) best = &pm;
  }
  return best;
}
extern "C" int64_t _CG_attr_fn_param_count(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_function_param_count")) return -1;
  const auto *a = fn_attr(h);
  if (!a) return -1;
  int64_t n = 0;
  for (const auto &pm : a->param_modes) n = std::max<int64_t>(n, pm.param + 1);
  return n;
}
// Step 17 (FO-30): did the analysis reach the function written at lambda
// `h` (give it a contour)? A function or closure nothing calls has none.
extern "C" int64_t _CG_attr_fn_reached(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_function_reached")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) return 0;
  auto *stx = g_meta_session->lookup(h);
  const auto *attrs = g_meta_session->macro_ctx->attrs();
  while (stx) {
    const auto *a = attrs->get(stx);
    if (a && (a->fn_reached || !a->param_modes.empty())) return 1;
    if (stx->is_terminal || stx->children.size() != 1 ||
        stx->core.kind == langwb::parse::CoreFormKind::App) break;
    stx = stx->children[0];
  }
  return 0;
}
// FO-40: the id of the node a function value is written at, shared by its
// contours: what `closure_is(v, id)` tests against. 0 when `h` is not one
// function.
extern "C" int64_t _CG_attr_fn_id(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_function_id")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) return 0;
  auto *stx = g_meta_session->lookup(h);
  const auto *attrs = g_meta_session->macro_ctx->attrs();
  while (stx) {
    const auto *a = attrs->get(stx);
    if (a && a->fn_id) return a->fn_id;
    if (stx->is_terminal || stx->children.size() != 1 ||
        stx->core.kind == langwb::parse::CoreFormKind::App) break;
    stx = stx->children[0];
  }
  return 0;
}
// How many of a function value's first parameters are a closure's captures
// (Step 17, FO-29); -1 when `h` is not one function.
extern "C" int64_t _CG_attr_fn_capture_count(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_function_capture_count")) return -1;
  const auto *a = fn_attr(h);
  return a ? a->fn_captures : -1;
}
// Step 17 (FO-40): a capturing closure value's type (`closure:<function>`,
// for `analysis_closure_capture_*`), or "".
extern "C" const char *_CG_attr_closure_type_name(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_closure_type_name")) return gc_string("");
  // (Not fn_attr: a closure nothing calls has no parameter modes, but it
  // has a type.)
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) return gc_string("");
  auto *stx = g_meta_session->lookup(h);
  const auto *attrs = g_meta_session->macro_ctx->attrs();
  while (stx) {
    const auto *a = attrs->get(stx);
    if (a && !a->closure_type.empty()) return gc_string(a->closure_type);
    if (stx->is_terminal || stx->children.size() != 1 ||
        stx->core.kind == langwb::parse::CoreFormKind::App) break;
    stx = stx->children[0];
  }
  return gc_string("");
}
extern "C" const char *_CG_attr_fn_param_name(int64_t h, int64_t i) {
  if (syntax_stage_reads_analysis("analysis_function_param_name")) return gc_string("");
  const auto *pm = fn_param(h, i);
  return gc_string(pm ? pm->name : std::string());
}
extern "C" int64_t _CG_attr_fn_param_mode(int64_t h, int64_t i) {
  if (syntax_stage_reads_analysis("analysis_function_param_mode")) return -1;
  const auto *pm = fn_param(h, i);
  return pm ? pm->mode : -1;
}
extern "C" const char *_CG_attr_fn_param_mode_reason(int64_t h, int64_t i) {
  if (syntax_stage_reads_analysis("analysis_function_param_mode_reason")) return gc_string("");
  const auto *a = fn_attr(h);
  const auto *pm = fn_param(h, i);
  return gc_string(a && pm && !pm->reason.empty() ? a->fn_name + " " + pm->reason : std::string());
}
extern "C" int64_t _CG_attr_fn_param_mode_site(int64_t h, int64_t i) {
  if (syntax_stage_reads_analysis("analysis_function_param_mode_site")) return 0;
  const auto *pm = fn_param(h, i);
  return pm && pm->site ? g_meta_session->intern(const_cast<langwb::syntax::SyntaxObj *>(pm->site)) : 0;
}

// float64 constants (Step 16, M0): `analysis_is_constant_float64`, ...
extern "C" int64_t _CG_attr_is_const_f64(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_is_constant_float64")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  return g_meta_session->macro_ctx->attrs()->is_const_f64(stx) ? 1 : 0;
}

extern "C" double _CG_attr_const_f64(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_constant_float64")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  double val = 0;
  g_meta_session->macro_ctx->attrs()->is_const_f64(stx, &val);
  return val;
}

extern "C" int64_t _CG_stx_error(int64_t h, const char *msg) {
  if (!g_meta_session) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) stx = g_meta_session->call_site;
  if (stx) {
    langwb::diag::Builder b(langwb::diag::Severity::Error, "check", langwb::syntax::range_of(stx),
                            stx->node_id);
    b.printf("%s", msg ? msg : "static check failed");
    for (langwb::diag::Diagnostic &n : g_meta_session->pending_notes) b.note(std::move(n));
    g_meta_session->pending_notes.clear();
    for (langwb::diag::Diagnostic &n : langwb::syntax::expansion_notes(stx)) b.note(std::move(n));
  } else {
    langwb::diag::emitf(langwb::diag::Severity::Error, "check", langwb::diag::SourceRange{},
                        "%s\n", msg ? msg : "static check failed");
  }
  g_meta_session->had_error = true;
  return 0;
}

// Step 17 (FO-30): a warning at `h` (`syntax_warning`); expansion and
// checking go on.
extern "C" int64_t _CG_stx_warning(int64_t h, const char *msg) {
  if (!g_meta_session) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) stx = g_meta_session->call_site;
  langwb::diag::Builder b(langwb::diag::Severity::Warning, "check", langwb::syntax::range_of(stx),
                          stx ? stx->node_id : 0);
  b.printf("%s", msg ? msg : "static check warning");
  if (stx) {
    for (langwb::diag::Diagnostic &n : langwb::syntax::expansion_notes(stx)) b.note(std::move(n));
  }
  return 0;
}

// A GC copy of `out`, for the string-returning queries.
static const char *gc_string(const std::string &out) {
  char *buf = static_cast<char *>(GC_MALLOC_ATOMIC(out.size() + 1));
  std::memcpy(buf, out.data(), out.size());
  buf[out.size()] = '\0';
  return buf;
}

// Step 17 M1 (W9): the child in a core form's slot (`syntax_core_child(n,
// "rhs")`), whatever position the language's grammar puts it at; 0 when the
// node has no such slot.
extern "C" int64_t _CG_stx_core_child(int64_t h, const char *slot) {
  if (!g_meta_session || !slot) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) return 0;
  const auto &c = stx->core;
  const std::string_view sv(slot);
  int idx = -1;
  if (sv == "bind") idx = c.bind;
  else if (sv == "rhs") idx = c.rhs;
  else if (sv == "body") idx = c.body;
  else if (sv == "test") idx = c.test;
  else if (sv == "then" || sv == "then_b") idx = c.then_b;
  else if (sv == "else" || sv == "else_b") idx = c.else_b;
  else if (sv == "fn") idx = c.fn;
  else if (sv == "args") idx = c.args;
  else if (sv == "lhs") idx = c.lhs;
  else if (sv == "op") idx = c.op;
  else if (sv == "inner") idx = c.inner;
  else if (sv == "fields") idx = c.fields;
  else if (sv == "obj") idx = c.obj;
  else if (sv == "field") idx = c.field;
  if (idx < 0 || static_cast<size_t>(idx) >= stx->children.size()) return 0;
  return g_meta_session->intern(stx->children[static_cast<size_t>(idx)]);
}

// Step 17 M1: "line:column" of a node, as diagnostics print it.
extern "C" const char *_CG_stx_location(int64_t h) {
  std::string out;
  if (g_meta_session) {
    if (auto *stx = g_meta_session->lookup(h); stx && stx->line > 0) {
      out = std::to_string(stx->line) + ":" + std::to_string(stx->col);
    }
  }
  return gc_string(out);
}

// Step 18: a note at `at` for the next error this session reports
// (`syntax_note`), after that error's own note: an error with several.
extern "C" int64_t _CG_stx_note(int64_t at, const char *msg) {
  if (!g_meta_session || !msg || !*msg) return 0;
  langwb::diag::Diagnostic n;
  n.severity = langwb::diag::Severity::Note;
  n.code = "check";
  n.range = langwb::syntax::range_of(g_meta_session->lookup(at));
  n.message = msg;
  g_meta_session->pending_notes.push_back(std::move(n));
  return 0;
}

// Step 17 M1: an error at `h` with a note at `at` (`syntax_error_note`).
extern "C" int64_t _CG_stx_error_note(int64_t h, const char *msg, int64_t at, const char *note) {
  if (!g_meta_session) return 0;
  auto *stx = g_meta_session->lookup(h);
  if (!stx) stx = g_meta_session->call_site;
  auto *nstx = g_meta_session->lookup(at);
  {
    langwb::diag::Builder b(langwb::diag::Severity::Error, "check", langwb::syntax::range_of(stx),
                            stx ? stx->node_id : 0);
    b.printf("%s", msg ? msg : "static check failed");
    if (note && *note) {
      langwb::diag::Diagnostic n;
      n.severity = langwb::diag::Severity::Note;
      n.code = "check";
      n.range = langwb::syntax::range_of(nstx);
      n.message = note;
      b.note(std::move(n));
    }
    for (langwb::diag::Diagnostic &n : g_meta_session->pending_notes) b.note(std::move(n));
    g_meta_session->pending_notes.clear();
    if (stx) {
      for (langwb::diag::Diagnostic &n : langwb::syntax::expansion_notes(stx)) b.note(std::move(n));
    }
  }
  g_meta_session->had_error = true;
  return 0;
}

// Step 17 M1: the types a node's values may have (`analysis_type_count`,
// `analysis_type_name`), and a record type's field count
// (`analysis_type_field_count`: an ADT variant `List::Cons` has 2).
// (Asking which types a node may have demands no split: AnalysisAttrs::
// get_without_demand.)
static const langwb::ifa_bridge::NodeAttr *attr_of(int64_t h) {
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) return nullptr;
  return g_meta_session->macro_ctx->attrs()->get_without_demand(g_meta_session->lookup(h));
}
extern "C" int64_t _CG_attr_type_count(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_type_count")) return 0;
  const auto *a = attr_of(h);
  return a ? static_cast<int64_t>(a->type_names.size()) : 0;
}
extern "C" const char *_CG_attr_type_name(int64_t h, int64_t i) {
  std::string out;
  if (!syntax_stage_reads_analysis("analysis_type_name")) {
    const auto *a = attr_of(h);
    if (a && i >= 0 && static_cast<size_t>(i) < a->type_names.size()) out = a->type_names[static_cast<size_t>(i)];
  }
  return gc_string(out);
}
extern "C" int64_t _CG_attr_type_field_count(int64_t h, int64_t i) {
  if (syntax_stage_reads_analysis("analysis_type_field_count")) return -1;
  const auto *a = attr_of(h);
  if (!a || i < 0 || static_cast<size_t>(i) >= a->type_field_counts.size()) return -1;
  return a->type_field_counts[static_cast<size_t>(i)];
}

// Step 17 M1: a record type's fields, across the program, by type name:
// `analysis_record_field_count("List::Cons")` is 2 (-1 for a type that is
// not a record), and field k may hold `analysis_record_field_type_name(t,
// k, j)` for j below `analysis_record_field_type_count(t, k)`.
static const std::vector<std::vector<std::string>> *record_fields_of(const char *t) {
  if (!t || !g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) return nullptr;
  return g_meta_session->macro_ctx->attrs()->record_field_types(t);
}
extern "C" int64_t _CG_attr_record_field_count(const char *t) {
  if (syntax_stage_reads_analysis("analysis_record_field_count")) return -1;
  const auto *r = record_fields_of(t);
  return r ? static_cast<int64_t>(r->size()) : -1;
}
extern "C" int64_t _CG_attr_record_field_type_count(const char *t, int64_t k) {
  if (syntax_stage_reads_analysis("analysis_record_field_type_count")) return 0;
  const auto *r = record_fields_of(t);
  if (!r || k < 0 || static_cast<size_t>(k) >= r->size()) return 0;
  return static_cast<int64_t>((*r)[static_cast<size_t>(k)].size());
}
// Step 24: whether nothing writes, after construction, any record field `k` of
// type `t` may hold, nor what one reaches (1 for a field that holds none).
extern "C" int64_t _CG_attr_record_field_is_unwritten(const char *t, int64_t k) {
  if (syntax_stage_reads_analysis("analysis_record_field_is_unwritten")) return 0;
  const auto *r = record_fields_of(t);
  if (!r || k < 0 || static_cast<size_t>(k) >= r->size()) return 0;
  return g_meta_session->macro_ctx->attrs()->record_field_written(t, static_cast<size_t>(k)) ? 0 : 1;
}
extern "C" const char *_CG_attr_record_field_type_name(const char *t, int64_t k, int64_t j) {
  std::string out;
  if (!syntax_stage_reads_analysis("analysis_record_field_type_name")) {
    const auto *r = record_fields_of(t);
    if (r && k >= 0 && static_cast<size_t>(k) < r->size() && j >= 0 &&
        static_cast<size_t>(j) < (*r)[static_cast<size_t>(k)].size()) {
      out = (*r)[static_cast<size_t>(k)][static_cast<size_t>(j)];
    }
  }
  return gc_string(out);
}

// Constructor `ctor`'s field `k`'s name, as its type declares it, or "" (no
// analysis needed: code it never reached has no types, FV-12).
extern "C" const char *_CG_stx_constructor_field_name(const char *ctor, int64_t k) {
  std::string out;
  const auto *ctx = g_meta_session ? g_meta_session->macro_ctx : nullptr;
  if (const langwb::ifa_bridge::PrimRegistry *reg = ctx && ctx->expander() ? ctx->expander()->program_prims() : nullptr; reg && ctor) {
    const langwb::ifa_bridge::AdtVariant *v = reg->find_variant(ctor);
    if (v && k >= 0 && static_cast<size_t>(k) < v->fields.size()) out = v->fields[static_cast<size_t>(k)];
  }
  return gc_string(out);
}

// Step 17: record type `t`'s field `k`'s name (`analysis_record_field_name`),
// or "".
extern "C" const char *_CG_attr_record_field_name(const char *t, int64_t k) {
  std::string out;
  if (!syntax_stage_reads_analysis("analysis_record_field_name") && t && g_meta_session &&
      g_meta_session->macro_ctx && g_meta_session->macro_ctx->attrs()) {
    const auto *ns = g_meta_session->macro_ctx->attrs()->record_field_names(t);
    if (ns && k >= 0 && static_cast<size_t>(k) < ns->size()) out = (*ns)[static_cast<size_t>(k)];
  }
  return gc_string(out);
}

// Step 17 (FO-40): a closure type (`closure:<function>`, as a record
// field's types name one): its captures, what each may hold, and the
// closure's mode for each (`closure_capture(c, k)` reads one).
static const langwb::ifa_bridge::AnalysisAttrs::ClosureCaptures *closure_of(const char *t) {
  if (!t || !g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) return nullptr;
  return g_meta_session->macro_ctx->attrs()->closure_captures(t);
}
extern "C" int64_t _CG_attr_closure_capture_count(const char *t) {
  if (syntax_stage_reads_analysis("analysis_closure_capture_count")) return -1;
  const auto *c = closure_of(t);
  return c ? static_cast<int64_t>(c->types.size()) : -1;
}
// FO-40: the id of the node closure type `t`'s function is written at, as
// `analysis_function_id` gives it (`closure_is` tests against it); 0 if
// `t` is not a closure type.
extern "C" int64_t _CG_attr_closure_fn_id(const char *t) {
  if (syntax_stage_reads_analysis("analysis_closure_function_id")) return 0;
  const auto *c = closure_of(t);
  return c ? c->fn_id : 0;
}
extern "C" int64_t _CG_attr_closure_capture_type_count(const char *t, int64_t k) {
  if (syntax_stage_reads_analysis("analysis_closure_capture_type_count")) return 0;
  const auto *c = closure_of(t);
  if (!c || k < 0 || static_cast<size_t>(k) >= c->types.size()) return 0;
  return static_cast<int64_t>(c->types[static_cast<size_t>(k)].size());
}
extern "C" const char *_CG_attr_closure_capture_type_name(const char *t, int64_t k, int64_t j) {
  std::string out;
  if (!syntax_stage_reads_analysis("analysis_closure_capture_type_name")) {
    const auto *c = closure_of(t);
    if (c && k >= 0 && static_cast<size_t>(k) < c->types.size() && j >= 0 &&
        static_cast<size_t>(j) < c->types[static_cast<size_t>(k)].size())
      out = c->types[static_cast<size_t>(k)][static_cast<size_t>(j)];
  }
  return gc_string(out);
}
extern "C" int64_t _CG_attr_closure_capture_mode(const char *t, int64_t k) {
  if (syntax_stage_reads_analysis("analysis_closure_capture_mode")) return -1;
  const auto *c = closure_of(t);
  if (!c || k < 0 || static_cast<size_t>(k) >= c->modes.size()) return -1;
  return c->modes[static_cast<size_t>(k)];
}

extern "C" int64_t _CG_attr_is_type(int64_t h, const char *tname) {
  if (syntax_stage_reads_analysis("analysis_has_type")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs() ||
      !tname) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *a = g_meta_session->macro_ctx->attrs()->get(stx);
  return (a && a->is_monomorphic && a->type_names.size() == 1 && a->type_names[0] == tname) ? 1 : 0;
}

// Step 16 M3: is the record field `fname` of the value at `h` one int64
// constant (in every record it may be), and which?
static const int64_t *attr_field_const(int64_t h, const char *fname) {
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs() ||
      !fname) {
    return nullptr;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *a = g_meta_session->macro_ctx->attrs()->get(stx);
  return a ? a->field_const(fname) : nullptr;
}
extern "C" int64_t _CG_attr_field_is_const_i64(int64_t h, const char *fname) {
  if (syntax_stage_reads_analysis("analysis_field_is_constant_int64")) return 0;
  return attr_field_const(h, fname) ? 1 : 0;
}
extern "C" int64_t _CG_attr_field_const_i64(int64_t h, const char *fname) {
  if (syntax_stage_reads_analysis("analysis_field_constant_int64")) return 0;
  const int64_t *v = attr_field_const(h, fname);
  return v ? *v : 0;
}

// W4: is this the analysis stage's final round (a macro that waits for its operands to
// settle must decide now)? Outside the analysis stage's rounds, always.
extern "C" int64_t _CG_attr_is_final_round() {
  auto &r = langwb::macro::analysis_round();
  if (!r.active || r.final) return 1;
  r.asked_final = true;
  return 0;
}

extern "C" int64_t _CG_attr_has_field(int64_t h, const char *fname) {
  if (syntax_stage_reads_analysis("analysis_has_field")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs() ||
      !fname) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *a = g_meta_session->macro_ctx->attrs()->get(stx);
  if (!a) return 0;
  for (const auto &f : a->field_names) {
    if (f == fname) return 1;
  }
  return 0;
}

extern "C" int64_t _CG_attr_is_monomorphic(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_is_monomorphic")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *a = g_meta_session->macro_ctx->attrs()->get(stx);
  return (a && a->is_monomorphic) ? 1 : 0;
}

extern "C" int64_t _CG_attr_num_fields(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_field_count")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *a = g_meta_session->macro_ctx->attrs()->get(stx);
  return a ? static_cast<int64_t>(a->field_names.size()) : 0;
}

extern "C" int64_t _CG_attr_field_name(int64_t h, int64_t idx) {
  if (syntax_stage_reads_analysis("analysis_field_name")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs() ||
      idx < 0) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *a = g_meta_session->macro_ctx->attrs()->get(stx);
  if (!a || static_cast<size_t>(idx) >= a->field_names.size()) return 0;
  auto *id = new langwb::syntax::SyntaxObj();
  id->node_id = langwb::syntax::SyntaxObj::next_node_id();
  id->symbol = "[a-zA-Z_][a-zA-Z0-9_]*";
  id->text = a->field_names[static_cast<size_t>(idx)];
  id->is_terminal = true;
  return g_meta_session->intern(id);
}

extern "C" int64_t _CG_attr_contour_count(int64_t h) {
  if (syntax_stage_reads_analysis("analysis_contour_count")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs()) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *a = g_meta_session->macro_ctx->attrs()->get_raw(stx ? stx->node_id : 0);
  return a ? static_cast<int64_t>(a->contours.size()) : 0;
}

extern "C" int64_t _CG_attr_contour_is_const_i64(int64_t h, int64_t c) {
  if (syntax_stage_reads_analysis("analysis_contour_is_constant_int64")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs() || c < 0) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *a = g_meta_session->macro_ctx->attrs()->get_raw(stx ? stx->node_id : 0);
  if (!a || static_cast<size_t>(c) >= a->contours.size()) return 0;
  const auto &ca = a->contours[static_cast<size_t>(c)];
  if (!ca.has_const_i64 || (ca.type_names.size() == 1 && ca.type_names[0] == "bool")) return 0;
  return 1;
}

extern "C" int64_t _CG_attr_contour_const_i64(int64_t h, int64_t c) {
  if (syntax_stage_reads_analysis("analysis_contour_constant_int64")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs() || c < 0) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *a = g_meta_session->macro_ctx->attrs()->get_raw(stx ? stx->node_id : 0);
  if (!a || static_cast<size_t>(c) >= a->contours.size()) return 0;
  return a->contours[static_cast<size_t>(c)].const_i64;
}

extern "C" int64_t _CG_attr_contour_is_const_f64(int64_t h, int64_t c) {
  if (syntax_stage_reads_analysis("analysis_contour_is_constant_float64")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs() || c < 0) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *a = g_meta_session->macro_ctx->attrs()->get_raw(stx ? stx->node_id : 0);
  if (!a || static_cast<size_t>(c) >= a->contours.size()) return 0;
  return a->contours[static_cast<size_t>(c)].has_const_f64 ? 1 : 0;
}

extern "C" double _CG_attr_contour_const_f64(int64_t h, int64_t c) {
  if (syntax_stage_reads_analysis("analysis_contour_constant_float64")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs() || c < 0) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *a = g_meta_session->macro_ctx->attrs()->get_raw(stx ? stx->node_id : 0);
  if (!a || static_cast<size_t>(c) >= a->contours.size()) return 0;
  return a->contours[static_cast<size_t>(c)].const_f64;
}

extern "C" int64_t _CG_attr_contour_num_fields(int64_t h, int64_t c) {
  if (syntax_stage_reads_analysis("analysis_contour_field_count")) return 0;
  if (!g_meta_session || !g_meta_session->macro_ctx || !g_meta_session->macro_ctx->attrs() || c < 0) {
    return 0;
  }
  auto *stx = g_meta_session->lookup(h);
  const auto *a = g_meta_session->macro_ctx->attrs()->get_raw(stx ? stx->node_id : 0);
  if (!a || static_cast<size_t>(c) >= a->contours.size()) return 0;
  return static_cast<int64_t>(a->contours[static_cast<size_t>(c)].field_names.size());
}

namespace {

// Rewrites bare non-terminal identifiers in a DParser RHS string (outside '...'
// and "..." literals) according to `rename_map`.
std::string rewrite_rhs_nterms(std::string_view rhs,
                               const std::unordered_map<std::string, std::string> &rename_map) {
  if (rename_map.empty()) return std::string(rhs);
  std::string out;
  out.reserve(rhs.size());
  size_t i = 0;
  while (i < rhs.size()) {
    char c = rhs[i];
    if (c == '\'' || c == '"') {
      char quote = c;
      out.push_back(c);
      ++i;
      while (i < rhs.size()) {
        out.push_back(rhs[i]);
        if (rhs[i] == '\\' && i + 1 < rhs.size()) {
          out.push_back(rhs[++i]);
        } else if (rhs[i] == quote) {
          ++i;
          break;
        }
        ++i;
      }
      continue;
    }
    if (c == '[') {
      out.push_back(c);
      ++i;
      while (i < rhs.size()) {
        out.push_back(rhs[i]);
        if (rhs[i] == '\\' && i + 1 < rhs.size()) {
          out.push_back(rhs[++i]);
        } else if (rhs[i] == ']') {
          ++i;
          break;
        }
        ++i;
      }
      continue;
    }
    if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
      size_t start = i;
      while (i < rhs.size() && (std::isalnum(static_cast<unsigned char>(rhs[i])) || rhs[i] == '_')) {
        ++i;
      }
      std::string tok(rhs.substr(start, i - start));
      auto it = rename_map.find(tok);
      out += (it != rename_map.end()) ? it->second : tok;
      continue;
    }
    out.push_back(c);
    ++i;
  }
  return out;
}

}  // namespace

extern "C" int64_t _CG_grammar_add_rule(const char *prod, const char *rhs, const char *mod) {
  if (!g_meta_session || !prod || !rhs) return 0;
  langwb::parse::GrammarDef *gdef =
      (g_meta_session->macro_ctx && g_meta_session->macro_ctx->active_grammar_def())
          ? g_meta_session->macro_ctx->active_grammar_def()
          : g_meta_session->grammar_def;
  if (!gdef) return 0;

  std::string prod_name(prod);
  auto &hmap = g_meta_session->hygienic_nterms;
  if (auto it = hmap.find(prod_name); it != hmap.end()) {
    prod_name = it->second;
  } else if (!gdef->has_production(prod_name)) {
    const auto *exp = g_meta_session->macro_ctx ? g_meta_session->macro_ctx->expander() : nullptr;
    if (!exp || !exp->has_form_macro(prod_name)) {
      if (g_meta_session->macro_ctx) {
        langwb::syntax::ScopeId sid = g_meta_session->macro_ctx->scopes().fresh(langwb::syntax::ScopeKind::Meta);
        std::string mangled = prod_name + "__s" + std::to_string(sid);
        hmap[prod_name] = mangled;
        prod_name = std::move(mangled);
      }
    }
  }

  std::string rewritten_rhs = rewrite_rhs_nterms(rhs, hmap);
  gdef->add_rule(prod_name, rewritten_rhs, mod ? mod : "");
  return 1;
}

// ============================================================================
// Exported IFA Transfer-Function Lattice ABI (`_CG_fa_*`)
// ============================================================================

extern "C" int64_t _CG_fa_num_args() {
  if (!g_transfer_session || !g_transfer_session->pn) return 0;
  int n = g_transfer_session->pn->rvals.n - 2;
  return n > 0 ? n : 0;
}

extern "C" int64_t _CG_fa_arg_is_const_i64(int64_t idx) {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return 0;
  int64_t val = 0;
  AVar *av = langwb::ifa_bridge::prim_arg_avar(g_transfer_session->pn, g_transfer_session->es,
                                               static_cast<int>(idx));
  return langwb::ifa_bridge::try_get_const_i64(av, &val) ? 1 : 0;
}

extern "C" int64_t _CG_fa_arg_const_i64(int64_t idx) {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return 0;
  int64_t val = 0;
  AVar *av = langwb::ifa_bridge::prim_arg_avar(g_transfer_session->pn, g_transfer_session->es,
                                               static_cast<int>(idx));
  langwb::ifa_bridge::try_get_const_i64(av, &val);
  return val;
}

extern "C" int64_t _CG_fa_emit_const_i64(int64_t val) {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return 0;
  langwb::ifa_bridge::prim_emit_result(g_transfer_session->pn, g_transfer_session->es,
                                       langwb::ifa_bridge::make_const_i64_type(val));
  return 1;
}

// Step 14 C1: bool constants in a transfer function.
extern "C" int64_t _CG_fa_arg_is_const_bool(int64_t idx) {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return 0;
  bool val = false;
  AVar *av = langwb::ifa_bridge::prim_arg_avar(g_transfer_session->pn, g_transfer_session->es,
                                               static_cast<int>(idx));
  return langwb::ifa_bridge::try_get_const_bool(av, &val) ? 1 : 0;
}

extern "C" int64_t _CG_fa_arg_const_bool(int64_t idx) {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return 0;
  bool val = false;
  AVar *av = langwb::ifa_bridge::prim_arg_avar(g_transfer_session->pn, g_transfer_session->es,
                                               static_cast<int>(idx));
  langwb::ifa_bridge::try_get_const_bool(av, &val);
  return val ? 1 : 0;
}

extern "C" int64_t _CG_fa_emit_const_bool(int64_t val) {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return 0;
  langwb::ifa_bridge::prim_emit_result(g_transfer_session->pn, g_transfer_session->es,
                                       make_abstract_type(val ? sym_true : sym_false));
  return 1;
}

extern "C" int64_t _CG_fa_emit_bool() {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return 0;
  langwb::ifa_bridge::prim_emit_result(g_transfer_session->pn, g_transfer_session->es,
                                       make_abstract_type(sym_bool));
  return 1;
}

extern "C" int64_t _CG_fa_emit_i64() {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return 0;
  langwb::ifa_bridge::prim_emit_result(g_transfer_session->pn, g_transfer_session->es,
                                       make_abstract_type(sym_int64));
  return 1;
}

extern "C" int64_t _CG_fa_arg_is_const_f64(int64_t idx) {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return 0;
  double val = 0;
  AVar *av = langwb::ifa_bridge::prim_arg_avar(g_transfer_session->pn, g_transfer_session->es,
                                               static_cast<int>(idx));
  return langwb::ifa_bridge::try_get_const_f64(av, &val) ? 1 : 0;
}

extern "C" double _CG_fa_arg_const_f64(int64_t idx) {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return 0;
  double val = 0;
  AVar *av = langwb::ifa_bridge::prim_arg_avar(g_transfer_session->pn, g_transfer_session->es,
                                               static_cast<int>(idx));
  langwb::ifa_bridge::try_get_const_f64(av, &val);
  return val;
}

extern "C" int64_t _CG_fa_emit_const_f64(double val) {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return 0;
  langwb::ifa_bridge::prim_emit_result(g_transfer_session->pn, g_transfer_session->es,
                                       langwb::ifa_bridge::make_const_f64_type(val));
  return 1;
}

extern "C" int64_t _CG_fa_emit_f64() {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return 0;
  langwb::ifa_bridge::prim_emit_result(g_transfer_session->pn, g_transfer_session->es,
                                       make_abstract_type(sym_float64));
  return 1;
}

// W12 (Step 16 M3): a transfer that passes an argument through, and asks
// what an argument holds. An argument whose value IFA has not reached yet
// is unknown: a transfer that answers before both arguments are known
// commits to a result it cannot take back (a result only grows).
namespace {
AVar *transfer_arg(int64_t idx) {
  if (!g_transfer_session || !g_transfer_session->pn || !g_transfer_session->es) return nullptr;
  return langwb::ifa_bridge::prim_arg_avar(g_transfer_session->pn, g_transfer_session->es,
                                           static_cast<int>(idx));
}
}  // namespace

// The result is argument `idx`'s value. When it is the same value (not a
// copy), it also flows there (Step 18): a walk back from the result, as
// IFA's store demand makes, reaches where the argument was made.
static int64_t emit_arg(int64_t idx, bool same_value) {
  AVar *av = transfer_arg(idx);
  if (!av || !av->out || av->out->n == 0) return 0;
  PNode *pn = g_transfer_session->pn;
  EntrySet *es = g_transfer_session->es;
  langwb::ifa_bridge::prim_emit_result(pn, es, av->out);
  if (same_value)
    if (AVar *res = langwb::ifa_bridge::prim_result_avar(pn, es, 0)) flow_vars(av, res);
  return 1;
}
extern "C" int64_t _CG_fa_emit_arg(int64_t idx) { return emit_arg(idx, true); }

// Step 17 M2: `transfer_result_copy(k)`: argument `k`'s value, as a copy.
extern "C" int64_t _CG_fa_emit_copy(int64_t idx) {
  if (g_transfer_session && g_transfer_session->pn) langwb::ifa_bridge::note_result_is_copy(g_transfer_session->pn);
  return emit_arg(idx, false);
}

// Step 17 M5: `transfer_result_lends(k, mutable)`: the result is argument
// `k`, lent (shared, or mutably when `mutable` is 1). A function that
// returns it returns a borrow of its parameter, not the parameter
// (`analysis_result_borrow`).
extern "C" int64_t _CG_fa_emit_lends(int64_t idx, int64_t mut) {
  if (g_transfer_session && g_transfer_session->pn)
    langwb::ifa_bridge::note_result_lends(g_transfer_session->pn, static_cast<int>(idx), mut ? 2 : 1);
  return _CG_fa_emit_arg(idx);
}

// Step 17 M4: `transfer_keeps(k)`: the call keeps argument `k` (the mode
// pass counts the argument as kept: Own's `drop`). Emits no result.
extern "C" int64_t _CG_fa_keeps(int64_t idx) {
  if (g_transfer_session && g_transfer_session->pn)
    langwb::ifa_bridge::note_keeps_argument(g_transfer_session->pn, static_cast<int>(idx));
  return 1;
}

// `transfer_keeps_as(k, says)`: the same, and the mode's reason is `says`
// (Own's `drop`: "drops it", not "passes it to 'own_kept'"; FO-44).
extern "C" int64_t _CG_fa_keeps_as(int64_t idx, const char *says) {
  if (g_transfer_session && g_transfer_session->pn)
    langwb::ifa_bridge::note_keeps_argument_as(g_transfer_session->pn, static_cast<int>(idx), says);
  return 1;
}

extern "C" int64_t _CG_fa_arg_is_known(int64_t idx) {
  AVar *av = transfer_arg(idx);
  return av && av->out && av->out->n > 0 ? 1 : 0;
}

// Does some value argument `idx` may hold have the field `fname`?
extern "C" int64_t _CG_fa_arg_has_field(int64_t idx, const char *fname) {
  AVar *av = transfer_arg(idx);
  if (!av || !av->out || !fname) return 0;
  for (int i = 0; i < av->out->n; ++i) {
    CreationSet *cs = av->out->v[i];
    if (!cs || !cs->sym) continue;
    for (Sym *ty : {cs->sym, cs->sym->type}) {
      if (!ty || ty->type_kind != Type_RECORD) continue;
      for (int k = 0; k < ty->has.n; ++k) {
        if (ty->has[k] && ty->has[k]->name && std::strcmp(ty->has[k]->name, fname) == 0) return 1;
      }
    }
    for (int k = 0; k < cs->vars.n; ++k) {
      AVar *v = cs->vars[k];
      if (v && v->var && v->var->sym && v->var->sym->name &&
          std::strcmp(v->var->sym->name, fname) == 0) {
        return 1;
      }
    }
  }
  return 0;
}

namespace {
bool cs_is_number(CreationSet *cs) {
  if (!cs || !cs->sym) return false;
  Sym *t = cs->sym->type ? cs->sym->type : cs->sym;
  return t->num_kind == IF1_NUM_KIND_INT || t->num_kind == IF1_NUM_KIND_FLOAT ||
         cs->sym->num_kind == IF1_NUM_KIND_INT || cs->sym->num_kind == IF1_NUM_KIND_FLOAT;
}
AVar *transfer_result() {
  PNode *pn = g_transfer_session->pn;
  return pn->lvals.n > 0 ? make_AVar(pn->lvals[0], g_transfer_session->es) : nullptr;
}
}  // namespace

// The result `a <op> b` has for two numbers (`+ - * /`, IFA's own folding:
// two constants give a constant), and a type error on an argument that may
// hold anything else. Nothing until both arguments are known.
extern "C" int64_t _CG_fa_emit_operator(const char *op) {
  AVar *a = transfer_arg(0);
  AVar *b = transfer_arg(1);
  if (!a || !b || !a->out || !b->out || a->out->n == 0 || b->out->n == 0 || !op) return 0;
  Prim *prim = if1->primitives->prim_map[1][1].get(if1_cannonicalize_string(if1, op));
  if (!prim) return 0;
  AVar *res = transfer_result();
  bool ok = true;
  for (AVar *x : {a, b}) {
    bool any = false;
    for (int i = 0; i < x->out->n; ++i) {
      CreationSet *cs = x->out->v[i];
      if (!cs) continue;
      any = true;
      if (!cs_is_number(cs)) {
        if (res) type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, x, x->out, res);
        ok = false;
        break;
      }
    }
    if (!any) ok = false;
  }
  if (!ok || !res) return 0;
  AType *nt = type_num_fold(prim, a->out, b->out);
  if (!nt || !nt->n) return 0;
  if (a->out->n == 1 && b->out->n == 1 && a->out->v[0] && b->out->v[0] &&
      a->out->v[0]->sym && b->out->v[0]->sym && a->out->v[0]->sym->imm.const_kind &&
      b->out->v[0]->sym->imm.const_kind) {
    Immediate imm;
    if (!fold_constant(prim->index, &a->out->v[0]->sym->imm, &b->out->v[0]->sym->imm, &imm)) {
      Sym *rt = (nt->v[0] && nt->v[0]->sym)
                    ? (nt->v[0]->sym->type ? nt->v[0]->sym->type : nt->v[0]->sym)
                    : nullptr;
      // As IFA's own operators do (fa.cc): the constant goes in with
      // `update_in`, which recursion does not split on.
      if (rt == sym_int64 && imm.const_kind == IF1_NUM_KIND_INT) {
        update_in(res, langwb::ifa_bridge::make_const_i64_type(imm.v_int64));
        return 1;
      }
      if (rt == sym_float64 && imm.const_kind == IF1_NUM_KIND_FLOAT) {
        update_in(res, langwb::ifa_bridge::make_const_f64_type(imm.v_float64));
        return 1;
      }
    }
  }
  update_in(res, nt);
  return 1;
}

// Is argument `idx` known, and every value it may hold a number?
extern "C" int64_t _CG_fa_arg_is_number(int64_t idx) {
  AVar *av = transfer_arg(idx);
  if (!av || !av->out || av->out->n == 0) return 0;
  bool any = false;
  for (int i = 0; i < av->out->n; ++i) {
    CreationSet *cs = av->out->v[i];
    if (!cs) continue;
    any = true;
    if (!cs_is_number(cs)) return 0;
  }
  return any ? 1 : 0;
}

// The result is field `fname` of the records argument `idx` may hold: a
// flow from each such field, so the result grows as the fields do.
extern "C" int64_t _CG_fa_emit_field(int64_t idx, const char *fname) {
  AVar *av = transfer_arg(idx);
  AVar *res = av ? transfer_result() : nullptr;
  if (!av || !av->out || !res || !fname) return 0;
  int64_t found = 0;
  for (int i = 0; i < av->out->n; ++i) {
    CreationSet *cs = av->out->v[i];
    if (!cs) continue;
    for (int k = 0; k < cs->vars.n; ++k) {
      AVar *v = cs->vars[k];
      if (v && v->var && v->var->sym && v->var->sym->name &&
          std::strcmp(v->var->sym->name, fname) == 0) {
        flow_vars(v, res);
        found = 1;
      }
    }
  }
  return found;
}

// Is argument `idx` known, and every value it may hold an integer?
extern "C" int64_t _CG_fa_arg_is_int64(int64_t idx) {
  AVar *av = transfer_arg(idx);
  if (!av || !av->out || av->out->n == 0) return 0;
  bool any = false;
  for (int i = 0; i < av->out->n; ++i) {
    CreationSet *cs = av->out->v[i];
    if (!cs) continue;
    any = true;
    if (!cs->sym) return 0;
    Sym *t = cs->sym->type ? cs->sym->type : cs->sym;
    if (t->num_kind != IF1_NUM_KIND_INT && cs->sym->num_kind != IF1_NUM_KIND_INT) return 0;
  }
  return any ? 1 : 0;
}

// A type error on argument `idx`: this call cannot take what it may hold.
extern "C" int64_t _CG_fa_arg_error(int64_t idx) {
  AVar *av = transfer_arg(idx);
  AVar *res = av ? transfer_result() : nullptr;
  if (!av || !av->out || !res) return 0;
  type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, av, av->out, res);
  return 1;
}

namespace langwb::ifa_bridge {

MetaSession::MetaSession(syntax::SyntaxObj *call, macro::MacroContext *ctx,
                         parse::GrammarDef *gdef)
    : call_site(call), macro_ctx(ctx), grammar_def(gdef) {
  handles.push_back(nullptr);  // handle 0 = null
  handles.push_back(call);     // handle 1 = call_site
}

int64_t MetaSession::intern(syntax::SyntaxObj *stx) {
  if (!stx) return 0;
  int64_t h = static_cast<int64_t>(handles.size());
  handles.push_back(stx);
  return h;
}

syntax::SyntaxObj *MetaSession::lookup(int64_t handle) const {
  if (handle <= 0 || static_cast<size_t>(handle) >= handles.size()) return nullptr;
  return handles[static_cast<size_t>(handle)];
}

ScopedMetaSession::ScopedMetaSession(MetaSession *session) : prev_(g_meta_session) {
  g_meta_session = session;
}

ScopedMetaSession::~ScopedMetaSession() { g_meta_session = prev_; }

ScopedTransferSession::ScopedTransferSession(TransferSession *session)
    : prev_(g_transfer_session) {
  g_transfer_session = session;
}

ScopedTransferSession::~ScopedTransferSession() { g_transfer_session = prev_; }

void register_meta_abi_prims(PrimRegistry &reg) {
  auto reg_i64 = [&](const char *name, bool functional) {
    reg.register_prim(name, PrimitiveHandler{
                                .transfer =
                                    [](PNode *pn, EntrySet *es) {
                                      prim_emit_result(pn, es, make_abstract_type(sym_int64));
                                    },
                                .is_functional = functional,
                                .is_visible = true,
                            });
  };

  auto reg_f64 = [&](const char *name, bool functional) {
    reg.register_prim(name, PrimitiveHandler{
                                .transfer =
                                    [](PNode *pn, EntrySet *es) {
                                      prim_emit_result(pn, es, make_abstract_type(sym_float64));
                                    },
                                .is_functional = functional,
                                .is_visible = true,
                            });
  };

  reg.register_prim("stx_text", PrimitiveHandler{
                                   .transfer =
                                       [](PNode *pn, EntrySet *es) {
                                         prim_emit_result(pn, es, make_abstract_type(sym_string));
                                       },
                                   .is_functional = true,
                                   .is_visible = true,
                               });
  reg.register_prim("ct_getenv",
                    PrimitiveHandler{
                        .transfer =
                            [](PNode *pn, EntrySet *es) {
                              prim_emit_result(pn, es, make_abstract_type(sym_string));
                            },
                        .is_functional = false,
                        .is_visible = true,
                    });
  reg.register_prim("stx_identifier_kind",
                    PrimitiveHandler{
                        .transfer =
                            [](PNode *pn, EntrySet *es) {
                              prim_emit_result(pn, es, make_abstract_type(sym_string));
                            },
                        .is_functional = true,
                        .is_visible = true,
                    });
  reg_i64("stx_call", true);
  reg_i64("stx_arg", true);
  reg_i64("stx_child", true);
  reg_i64("stx_num_children", true);
  // Step 14 B2: lists of syntax handles.
  for (const char *name : {"stx_children", "stx_children_named"}) {
    reg.register_prim(name, PrimitiveHandler{
                                .transfer =
                                    [](PNode *pn, EntrySet *es) {
                                      prim_emit_result(pn, es,
                                                       make_abstract_type(
                                                           langwb::ifa_bridge::wb_list_type_sym()));
                                    },
                                .is_functional = true,
                                .is_visible = true,
                            });
  }
  reg_i64("stx_parse", false);
  reg_i64("stx_splice", false);
  reg_i64("stx_replace_marked", false);
  reg_i64("stx_unhygienic_id", false);
  reg_i64("stx_int", false);
  reg_i64("stx_ident_like", false);
  reg_i64("stx_float", false);
  reg_i64("stx_make_call", false);
  reg_i64("stx_set_prop", false);
  reg_i64("stx_annotate", false);
  reg_i64("ct_set", false);
  reg_i64("ct_get", false);
  reg_i64("ct_separate_contents", false);
  reg_i64("ct_set_syntax", false);
  reg_i64("ct_get_syntax", false);
  reg_i64("ct_set_str", false);
  reg_i64("ct_has_str", false);
  for (const char *name : {"ct_get_str", "ct_map_get_str"}) {
    reg.register_prim(name, PrimitiveHandler{
                                .transfer =
                                    [](PNode *pn, EntrySet *es) {
                                      prim_emit_result(pn, es, make_abstract_type(sym_string));
                                    },
                                .is_functional = false,
                                .is_visible = true,
                            });
  }
  for (const char *name : {"ct_map_keys", "ct_set_elements"}) {
    reg.register_prim(name, PrimitiveHandler{
                                .transfer =
                                    [](PNode *pn, EntrySet *es) {
                                      prim_emit_result(pn, es,
                                                       make_abstract_type(
                                                           langwb::ifa_bridge::wb_list_type_sym()));
                                    },
                                .is_functional = false,
                                .is_visible = true,
                            });
  }
  reg_i64("ct_map_new", false);
  reg_i64("ct_map_set", false);
  reg_i64("ct_map_get", false);
  reg_i64("ct_map_has", false);
  reg_i64("ct_map_remove", false);
  reg_i64("ct_map_size", false);
  reg_i64("ct_map_set_str", false);
  reg_i64("ct_set_new", false);
  reg_i64("ct_set_add", false);
  reg_i64("ct_set_has", false);
  reg_i64("ct_set_remove", false);
  reg_i64("ct_set_size", false);
  reg_i64("attr_emit_def", false);
  reg_i64("attr_has_def", false);
  reg_i64("stx_get_prop", true);
  reg_i64("stx_has_prop", true);
  reg_i64("stx_local_expand", false);
  reg_i64("stx_is_core", true);
  reg_i64("stx_copy_loc", false);
  reg_i64("stx_describe", false);
  reg_i64("stx_text_eq", true);
  reg_i64("stx_symbol_eq", true);
  reg_i64("stx_num_args", true);
  reg_i64("stx_is_ident", true);
  reg_i64("stx_has_same_scopes", true);
  reg_i64("stx_bound_id_eq", true);
  reg_i64("stx_free_id_eq", true);
  reg_i64("stx_error", false);
  reg_i64("stx_error_note", false);
  reg_i64("stx_note", false);
  reg_i64("stx_warning", false);
  reg_i64("stx_core_child", true);
  reg_i64("attr_type_count", true);
  reg_i64("attr_type_field_count", true);
  reg_i64("attr_record_field_count", true);
  reg_i64("attr_record_field_type_count", true);
  reg_i64("attr_record_field_is_unwritten", true);
  reg_i64("attr_closure_capture_count", true);
  reg_i64("attr_fn_id", true);
  reg_i64("attr_closure_fn_id", true);
  reg_i64("attr_closure_capture_type_count", true);
  reg_i64("attr_closure_capture_mode", true);
  for (const char *name : {"stx_location", "stx_constructor_field_name", "attr_type_name", "attr_record_field_type_name", "attr_closure_capture_type_name", "attr_closure_type_name", "attr_record_field_name",
                           "attr_fn_param_name", "attr_fn_param_mode_reason", "attr_unwritten_reason", "attr_effect_type", "attr_effect_fields", "attr_call_primitives",
                           "attr_value_group_type"}) {
    reg.register_prim(name, PrimitiveHandler{
                                .transfer =
                                    [](PNode *pn, EntrySet *es) {
                                      prim_emit_result(pn, es, make_abstract_type(sym_string));
                                    },
                                .is_functional = true,
                                .is_visible = true,
                            });
  }
  reg_i64("attr_is_const_i64", true);
  reg_i64("attr_const_i64", true);
  reg_i64("attr_is_type", true);
  reg_i64("attr_has_field", true);
  reg_i64("attr_field_is_const_i64", true);
  reg_i64("attr_is_final_round", false);
  reg_i64("attr_field_const_i64", true);
  reg_i64("attr_is_monomorphic", true);
  reg_i64("attr_num_fields", true);
  reg_i64("attr_field_name", true);
  reg_i64("attr_contour_count", true);
  reg_i64("attr_contour_is_const_i64", true);
  reg_i64("attr_contour_const_i64", true);
  reg_i64("attr_contour_num_fields", true);
  reg_i64("attr_call_target_count", true);
  reg_i64("attr_call_target_is", true);
  reg_i64("attr_is_live", true);
  reg_i64("attr_is_pure", true);
  reg_i64("attr_param_mode", true);
  reg_i64("attr_param_mode_site", true);
  reg_i64("attr_fn_param_count", true);
  reg_i64("attr_fn_reached", true);
  reg_i64("attr_fn_capture_count", true);
  reg_i64("attr_result_borrow", true);
  reg_i64("attr_fn_param_mode", true);
  reg_i64("attr_fn_param_mode_site", true);
  reg_i64("attr_is_unwritten", true);
  reg_i64("attr_effect_count", true);
  reg_i64("attr_effect_group", true);
  reg_i64("attr_effect_writes", true);
  reg_i64("attr_effect_site", true);
  reg_i64("attr_effect_made", true);
  reg_i64("attr_effect_via", true);
  reg_i64("attr_effects_meet", true);
  reg_i64("attr_effect_is_tagged", true);
  reg_i64("attr_check_output", false);
  reg_i64("attr_share_functions", false);
  reg_i64("attr_value_group_count", true);
  reg_i64("attr_value_group", true);
  reg_i64("attr_group_reaches", true);
  reg_i64("attr_unwritten_site", true);
  reg_i64("attr_unwritten_call", true);
  reg_i64("attr_int_minimum", true);
  reg_i64("attr_int_maximum", true);
  reg_i64("attr_int_zero", true);
  reg_i64("attr_int_zero_call", true);
  reg.register_prim("attr_param_mode_reason", PrimitiveHandler{
                                                  .transfer =
                                                      [](PNode *pn, EntrySet *es) {
                                                        prim_emit_result(pn, es, make_abstract_type(sym_string));
                                                      },
                                                  .is_functional = true,
                                                  .is_visible = true,
                                              });
  reg_i64("attr_is_const_bool", true);
  reg_i64("attr_const_bool", true);
  reg_i64("fa_arg_is_const_bool", true);
  reg_i64("fa_arg_const_bool", true);
  reg_i64("fa_emit_const_bool", false);
  reg_i64("fa_emit_bool", false);
  reg_i64("attr_is_const_f64", true);
  reg_f64("attr_const_f64", true);
  reg_i64("attr_contour_is_const_f64", true);
  reg_f64("attr_contour_const_f64", true);
  reg_i64("grammar_add_rule", false);

  // Transfer-function lattice ABI primitives.
  reg_i64("fa_num_args", true);
  reg_i64("fa_arg_is_const_i64", true);
  reg_i64("fa_arg_const_i64", true);
  reg_i64("fa_emit_const_i64", false);
  reg_i64("fa_emit_i64", false);
  reg_i64("fa_arg_is_const_f64", true);
  reg_f64("fa_arg_const_f64", true);
  reg_i64("fa_emit_const_f64", false);
  reg_i64("fa_emit_f64", false);
  reg_i64("fa_emit_arg", false);
  reg_i64("fa_emit_copy", false);
  reg_i64("fa_keeps", false);
  reg_i64("fa_keeps_as", false);
  reg_i64("fa_emit_lends", false);
  reg_i64("fa_arg_is_known", true);
  reg_i64("fa_arg_has_field", true);
  reg_i64("fa_emit_operator", false);
  reg_i64("fa_arg_error", false);
  reg_i64("fa_arg_is_number", true);
  reg_i64("fa_arg_is_int64", true);
  reg_i64("fa_emit_field", false);

  // Where each may be called (Step 15 M0): resolve_node rejects a call
  // outside it instead of letting it evaluate to 0.
  reg.set_phase_by_prefix("stx_", PrimPhase::Syntax);
  reg.set_phase_by_prefix("ct_", PrimPhase::Syntax);
  reg.set_phase("grammar_add_rule", PrimPhase::Syntax);
  reg.set_phase_by_prefix("attr_", PrimPhase::Analysis);
  reg.set_phase_by_prefix("fa_", PrimPhase::Transfer);
}

}  // namespace langwb::ifa_bridge
