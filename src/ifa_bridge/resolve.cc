#include "ifa_bridge/bridge_internal.h"

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace langwb::ifa_bridge {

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

WbAST *make_wb_ast(const syntax::SyntaxObj *node, Sym *sym) {
  SourceLoc loc = extract_source_loc(node);
  auto *ast = new WbAST();
  ast->filename = loc.filename;
  ast->line_no = loc.line;
  ast->col_no = loc.col;
  ast->sym_ptr = sym;
  ast->node = find_located_node(node);
  return ast;
}

void attach_loc(Code *c, const syntax::SyntaxObj *node, Sym *sym) {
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
                  ResolutionInfo &out, int lambda_depth) {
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


}  // namespace langwb::ifa_bridge
