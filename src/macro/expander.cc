#include "macro/expander.h"
#include "ifa_bridge/attrs.h"

#include <algorithm>
#include <cstdio>

#include "parse/grammar_def.h"

namespace langwb::macro {

namespace {

syntax::SyntaxObj *apply_splices(
    syntax::SyntaxObj *node,
    const std::unordered_map<std::string, syntax::SyntaxObj *> &splices) {
  if (!node) return nullptr;

  // Direct terminal match (e.g., an identifier placeholder in a binder slot).
  if (node->is_terminal) {
    auto it = splices.find(node->text);
    if (it != splices.end() && it->second) {
      return it->second->clone();
    }
    return node;
  }

  // Expression wrapper holding a single terminal placeholder.
  if (node->children.size() == 1 && node->children[0]->is_terminal) {
    auto it = splices.find(node->children[0]->text);
    if (it != splices.end() && it->second) {
      return it->second->clone();
    }
  }

  for (size_t i = 0; i < node->children.size(); ++i) {
    node->children[i] = apply_splices(node->children[i], splices);
  }
  return node;
}

void collect_args_rec(syntax::SyntaxObj *node, std::vector<syntax::SyntaxObj *> &out) {
  if (!node) return;
  // `syntax_call`'s argument list: each non-terminal child is an argument,
  // whatever expansion has made of it.
  if (node->symbol == "__call_args") {
    for (syntax::SyntaxObj *c : node->children) {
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
  for (syntax::SyntaxObj *c : node->children) {
    if (c->is_terminal && c->text == ",") continue;
    collect_args_rec(c, out);
  }
}

// Collect statement nodes from a `stmts` list subtree (skipping `;` separators).
// Stops at any complete statement/expression/define node identified via core
// metadata or registered form macros (works for any statement nonterminal name).
void collect_seq_stmts(syntax::SyntaxObj *node,
                       const std::unordered_map<std::string, MacroFn> &form_macros,
                       std::vector<syntax::SyntaxObj *> &out) {
  if (!node || node->is_terminal) return;
  if (node->core.kind != parse::CoreFormKind::None ||
      form_macros.find(node->symbol) != form_macros.end()) {
    out.push_back(node);
    return;
  }
  for (syntax::SyntaxObj *c : node->children) {
    if (c && c->is_terminal && c->text == ";") continue;
    collect_seq_stmts(c, form_macros, out);
  }
}

void collect_param_binders(syntax::SyntaxObj *node, std::vector<syntax::SyntaxObj *> &out) {
  if (!node) return;
  if (node->is_terminal) {
    if (node->text != ",") out.push_back(node);
    return;
  }
  for (syntax::SyntaxObj *c : node->children) collect_param_binders(c, out);
}

}  // namespace

syntax::SyntaxObj *MacroContext::parse_template(
    std::string_view start_symbol, std::string_view template_src,
    const std::unordered_map<std::string, syntax::SyntaxObj *> &splices, bool internal) const {
  parse::grow_tight_heap();
  parse::CstNode *cst = grammar_.parse(template_src, start_symbol);
  if (!cst) {
    diag::emitf(diag::Severity::Error, "macro", diag::SourceRange{},
                "failed to parse macro template '%.*s' as '%.*s'\n",
                 static_cast<int>(template_src.size()), template_src.data(),
                 static_cast<int>(start_symbol.size()), start_symbol.data());
    return nullptr;
  }
  syntax::SyntaxObj *stx = syntax::SyntaxObj::from_cst(cst);
  stx->mark_synthetic();
  if (internal) {
    std::function<void(syntax::SyntaxObj *)> mark = [&](syntax::SyntaxObj *n) {
      if (n->is_terminal && (n->text.starts_with("wb_") || n->text.starts_with("__wb_"))) {
        n->scopes.add(syntax::kWorkbenchInternalScope);
      }
      for (syntax::SyntaxObj *c : n->children) {
        if (c) mark(c);
      }
    };
    mark(stx);
  }
  if (!splices.empty()) {
    stx = apply_splices(stx, splices);
  }
  return stx;
}

const MacroFn *MacroExpander::find_call_macro(const syntax::SyntaxObj *callee,
                                              const syntax::BindingEnv<uint64_t> *env,
                                              const ifa_bridge::AnalysisAttrs *attrs) const {
  if (!callee) return nullptr;
  if (env && env->resolve(callee->text, callee->scopes)) return nullptr;
  if (attrs && attrs->binder_of(callee->node_id) != 0) return nullptr;
  return find_call_macro(callee);
}

void MacroContext::note_unhygienic_site() {
  chained_ = false;
  if (def_scope_ == 0 || intro_scope_ == 0) return;
  const int phase = expander_ ? expander_->phase() : 0;
  // A call the template of an earlier expansion in the same stage wrote carries
  // that expansion's introduction scope and the definition scope (spliced user
  // syntax has neither). Its unhygienic names are that expansion's, seen
  // through this step's introduction scope instead of that one's.
  if (call_site_scopes_.contains(def_scope_)) {
    for (syntax::ScopeId s : call_site_scopes_.raw()) {
      if (s == intro_scope_) continue;
      const syntax::ScopeAllocator::UnhygienicSite *site = scopes_.unhygienic_site(s);
      if (!site || site->def_scope != def_scope_ || site->phase != phase) continue;
      unhygienic_scopes_ = site->scopes;
      unhygienic_scopes_.flip(s);
      unhygienic_scopes_.flip(intro_scope_);
      chained_ = true;
      break;
    }
  }
  scopes_.record_unhygienic_site(intro_scope_, def_scope_, phase,
                                 chained_ ? unhygienic_scopes_ : call_site_scopes_);
}

syntax::SyntaxObj *MacroContext::unhygienic_ident(std::string_view name) const {
  auto *id = new syntax::SyntaxObj();
  id->node_id = syntax::SyntaxObj::next_node_id();
  id->symbol = "[a-zA-Z_][a-zA-Z0-9_]*";
  id->text = std::string(name);
  id->is_terminal = true;
  id->scopes = chained_ ? unhygienic_scopes_ : call_site_scopes_;
  // `with_def_scope` flips the macro's output by its definition scope; flip
  // it here too, so the identifier comes out with the call site's scopes and
  // not the definition's (a `.lang` hook's `mlite_version` stays the user's).
  if (def_scope_ != 0) id->scopes.flip(def_scope_);
  return id;
}

syntax::SyntaxObj *MacroContext::local_expand(syntax::SyntaxObj *stx) const {
  if (!stx || !expander_) return stx;
  // Unflip the enclosing macro's definition and introduction scopes before
  // expanding (Racket's syntax-local-introduce) so user syntax retains its own
  // interface/lexical scopes while template syntax sees the macro's def scope,
  // then re-flip on return so the outer macro's exit flips cancel cleanly.
  syntax::SyntaxObj *in = stx;
  if (def_scope_ != 0) in = in->flip_scope(def_scope_);
  if (intro_scope_ != 0) in = in->flip_scope(intro_scope_);
  syntax::BindingEnv<uint64_t> empty_env;
  const auto &env = lexical_env_ ? *lexical_env_ : empty_env;
  syntax::SyntaxObj *out = expander_->expand_node(in, grammar_, scopes_, attrs_, depth_ + 1,
                                                  max_depth_, active_gdef_, env);
  if (!out) return nullptr;
  if (intro_scope_ != 0) out = out->flip_scope(intro_scope_);
  if (def_scope_ != 0) out = out->flip_scope(def_scope_);
  return out;
}

void MacroExpander::register_form_macro(std::string symbol_name, MacroFn fn) {
  form_macros_[std::move(symbol_name)] = std::move(fn);
}

void MacroExpander::register_call_macro(std::string callee_name, MacroFn fn) {
  call_macros_[std::move(callee_name)] = std::move(fn);
}

AnalysisRound &analysis_round() {
  static thread_local AnalysisRound r;
  return r;
}

std::unordered_map<std::string, std::unordered_set<std::string>> &form_origin_symbols() {
  static thread_local std::unordered_map<std::string, std::unordered_set<std::string>> m;
  return m;
}

std::vector<syntax::SyntaxObj *> MacroExpander::collect_call_args(syntax::SyntaxObj *args_node) {
  std::vector<syntax::SyntaxObj *> out;
  collect_args_rec(args_node, out);
  return out;
}

namespace {

// Unwrap transparent single-child wrappers (`Ident`, `PassThrough`) to see if
// an expression in callee position is a bare identifier (for call macros).
const syntax::SyntaxObj *unwrap_ident(const syntax::SyntaxObj *node) {
  while (node && !node->is_terminal && node->children.size() == 1 &&
         (node->core.kind == parse::CoreFormKind::Ident ||
          node->core.kind == parse::CoreFormKind::PassThrough ||
          node->core.kind == parse::CoreFormKind::None)) {
    node = node->children[0];
  }
  return (node && node->is_terminal) ? node : nullptr;
}

// A copy of `node` whose children at `replaced` are null, for the caller to
// fill in; the others are copied whole. (Copying the whole subtree at each
// level, to replace most of it, costs its size times its depth.)
syntax::SyntaxObj *copy_except(const syntax::SyntaxObj *node, std::initializer_list<size_t> replaced) {
  syntax::SyntaxObj *out = node->clone_shallow();
  out->children.reserve(node->children.size());
  for (size_t i = 0; i < node->children.size(); ++i) {
    const syntax::SyntaxObj *c = node->children[i];
    const bool skip = std::find(replaced.begin(), replaced.end(), i) != replaced.end();
    out->children.push_back(c && !skip ? c->clone() : nullptr);
  }
  return out;
}

// The same, with every child to be filled in.
syntax::SyntaxObj *copy_no_children(const syntax::SyntaxObj *node) {
  syntax::SyntaxObj *out = node->clone_shallow();
  out->children.resize(node->children.size(), nullptr);
  return out;
}

// One macro or hook step, reported to the allocator's observer (Step 13 R3)
// when there is one. A step that is not ended as rewritten or declined is
// reported as failed.
class StepRecord {
 public:
  StepRecord(syntax::ScopeAllocator &scopes, int phase, const char *kind, std::string_view name,
             const syntax::SyntaxObj *call, syntax::ScopeId intro)
      : obs_(scopes.observer()) {
    if (obs_) id_ = obs_->step_begin(phase, kind, name, call, intro);
  }
  ~StepRecord() {
    if (obs_ && !ended_) obs_->step_end(id_, syntax::ExpansionObserver::Outcome::Failed, nullptr);
  }
  StepRecord(const StepRecord &) = delete;
  StepRecord &operator=(const StepRecord &) = delete;
  syntax::SyntaxObj *rewrote(syntax::SyntaxObj *res) {
    if (obs_ && res) {
      ended_ = true;
      obs_->step_end(id_, syntax::ExpansionObserver::Outcome::Rewrote, res);
    }
    return res;
  }
  void declined() {
    if (obs_) {
      ended_ = true;
      obs_->step_end(id_, syntax::ExpansionObserver::Outcome::Declined, nullptr);
    }
  }

 private:
  syntax::ExpansionObserver *obs_;
  uint32_t id_ = 0;
  bool ended_ = false;
};

}  // namespace

syntax::SyntaxObj *MacroExpander::apply_datum_and_app_hooks(
    syntax::SyntaxObj *node, const parse::DynamicGrammar &grammar, syntax::ScopeAllocator &scopes,
    const ifa_bridge::AnalysisAttrs *attrs, parse::GrammarDef *active_gdef,
    const syntax::BindingEnv<uint64_t> *lexical_env) const {
  if (!node) return nullptr;

  using parse::CoreFormKind;

  // Datum interposition (`#%datum`).
  if (datum_hook_ && node->core.kind == CoreFormKind::Datum) {
    syntax::ScopeId intro = scopes.fresh(syntax::ScopeKind::MacroIntro);
    StepRecord step(scopes, phase_, "hook", "datum", node, intro);
    syntax::SyntaxObj *flipped_in = node->flip_scope(intro);
    MacroContext ctx(grammar, scopes, flipped_in->scopes, attrs, this, 0, 64, active_gdef,
                     lexical_env);
    ctx.set_intro_scope(intro);
    syntax::SyntaxObj *rewritten = datum_hook_(flipped_in, ctx);
    return rewritten ? step.rewrote(rewritten->flip_scope(intro)->with_origin("hook:datum", node))
                     : nullptr;
  }

  // Record interposition (`#%record`).
  if (record_hook_ && node->core.kind == CoreFormKind::Record && node->core.fields >= 0 &&
      static_cast<size_t>(node->core.fields) < node->children.size()) {
    size_t fidx = static_cast<size_t>(node->core.fields);
    syntax::SyntaxObj *with_children = copy_except(node, {fidx});
    with_children->children[fidx] = apply_datum_and_app_hooks(
        node->children[fidx], grammar, scopes, attrs, active_gdef, lexical_env);
    if (!with_children->children[fidx]) return nullptr;
    syntax::ScopeId intro = scopes.fresh(syntax::ScopeKind::MacroIntro);
    StepRecord step(scopes, phase_, "hook", "record", with_children, intro);
    syntax::SyntaxObj *flipped_in = with_children->flip_scope(intro);
    MacroContext ctx(grammar, scopes, flipped_in->scopes, attrs, this, 0, 64, active_gdef,
                     lexical_env);
    ctx.set_intro_scope(intro);
    syntax::SyntaxObj *rewritten = record_hook_(flipped_in, ctx);
    return rewritten
               ? step.rewrote(rewritten->flip_scope(intro)->with_origin("hook:record", node))
               : nullptr;
  }

  // Field interposition (`#%field`).
  if (field_hook_ && node->core.kind == CoreFormKind::Field && node->core.obj >= 0 &&
      static_cast<size_t>(node->core.obj) < node->children.size()) {
    size_t oidx = static_cast<size_t>(node->core.obj);
    syntax::SyntaxObj *with_children = copy_except(node, {oidx});
    with_children->children[oidx] = apply_datum_and_app_hooks(
        node->children[oidx], grammar, scopes, attrs, active_gdef, lexical_env);
    if (!with_children->children[oidx]) return nullptr;
    syntax::ScopeId intro = scopes.fresh(syntax::ScopeKind::MacroIntro);
    StepRecord step(scopes, phase_, "hook", "field", with_children, intro);
    syntax::SyntaxObj *flipped_in = with_children->flip_scope(intro);
    MacroContext ctx(grammar, scopes, flipped_in->scopes, attrs, this, 0, 64, active_gdef,
                     lexical_env);
    ctx.set_intro_scope(intro);
    syntax::SyntaxObj *rewritten = field_hook_(flipped_in, ctx);
    return rewritten ? step.rewrote(rewritten->flip_scope(intro)->with_origin("hook:field", node))
                     : nullptr;
  }

  // App interposition (`#%app`): non-macro application (supports 0-arg calls where core.args < 0).
  if (app_hook_ && node->core.kind == CoreFormKind::App && node->core.fn >= 0 &&
      static_cast<size_t>(node->core.fn) < node->children.size()) {
    size_t fn_idx = static_cast<size_t>(node->core.fn);
    const syntax::SyntaxObj *callee_id = unwrap_ident(node->children[fn_idx]);
    bool is_call_macro = find_call_macro(callee_id, lexical_env, attrs) != nullptr;
    if (!is_call_macro) {
      const bool has_args = node->core.args >= 0 && static_cast<size_t>(node->core.args) < node->children.size();
      const size_t args_idx = has_args ? static_cast<size_t>(node->core.args) : fn_idx;
      syntax::SyntaxObj *with_children = copy_except(node, {fn_idx, args_idx});
      with_children->children[fn_idx] = apply_datum_and_app_hooks(
          node->children[fn_idx], grammar, scopes, attrs, active_gdef, lexical_env);
      if (!with_children->children[fn_idx]) return nullptr;
      if (has_args && args_idx != fn_idx) {
        with_children->children[args_idx] = apply_datum_and_app_hooks(
            node->children[args_idx], grammar, scopes, attrs, active_gdef, lexical_env);
        if (!with_children->children[args_idx]) return nullptr;
      }
      syntax::ScopeId intro = scopes.fresh(syntax::ScopeKind::MacroIntro);
      StepRecord step(scopes, phase_, "hook", "app", with_children, intro);
      syntax::SyntaxObj *flipped_in = with_children->flip_scope(intro);
      MacroContext ctx(grammar, scopes, flipped_in->scopes, attrs, this, 0, 64, active_gdef,
                       lexical_env);
      ctx.set_intro_scope(intro);
      syntax::SyntaxObj *rewritten = app_hook_(flipped_in, ctx);
      return rewritten ? step.rewrote(rewritten->flip_scope(intro)->with_origin("hook:app", node))
                       : nullptr;
    }
  }

  syntax::SyntaxObj *out = copy_no_children(node);
  for (size_t i = 0; i < out->children.size(); ++i) {
    out->children[i] = apply_datum_and_app_hooks(node->children[i], grammar, scopes, attrs,
                                                 active_gdef, lexical_env);
    if (!out->children[i]) return nullptr;
  }
  return out;
}

syntax::SyntaxObj *MacroExpander::apply_ident_hook(syntax::SyntaxObj *node, const parse::DynamicGrammar &grammar,
                                                   syntax::ScopeAllocator &scopes,
                                                   const ifa_bridge::AnalysisAttrs *attrs,
                                                   parse::GrammarDef *active_gdef) const {
  if (!node) return nullptr;
  using parse::CoreFormKind;
  if (node->core.kind == CoreFormKind::Ident) {
    if (!ident_hook_) return node->clone();
    syntax::ScopeId intro = scopes.fresh(syntax::ScopeKind::MacroIntro);
    StepRecord step(scopes, phase_, "hook", "ident", node, intro);
    syntax::SyntaxObj *flipped_in = node->flip_scope(intro);
    MacroContext ctx(grammar, scopes, flipped_in->scopes, attrs, this, 0, 64, active_gdef);
    ctx.set_intro_scope(intro);
    syntax::SyntaxObj *rewritten = ident_hook_(flipped_in, ctx);
    return rewritten ? step.rewrote(rewritten->flip_scope(intro)->with_origin("hook:ident", node)) : nullptr;
  }
  // The children that name rather than refer: binders, an assignment's
  // target, a field's name, a record field's name.
  auto skips = [&](size_t i) {
    auto at = [&](int8_t slot) { return slot >= 0 && static_cast<size_t>(slot) == i; };
    switch (node->core.kind) {
      case CoreFormKind::Let:
      case CoreFormKind::LetRec:
      case CoreFormKind::Define:
      case CoreFormKind::Lambda:
      case CoreFormKind::UsingSyntax: return at(node->core.bind);
      case CoreFormKind::Assign: return at(node->core.lhs);
      case CoreFormKind::Field:
      case CoreFormKind::SetField: return at(node->core.field);
      default: return node->symbol == "field_init" && i == 0;
    }
  };
  syntax::SyntaxObj *out = copy_no_children(node);
  for (size_t i = 0; i < out->children.size(); ++i) {
    if (skips(i)) {
      if (node->children[i]) out->children[i] = node->children[i]->clone();
      continue;
    }
    out->children[i] = apply_ident_hook(node->children[i], grammar, scopes, attrs, active_gdef);
    if (!out->children[i]) return nullptr;
  }
  if (lambda_hook_ && node->core.kind == CoreFormKind::Lambda) {
    syntax::ScopeId intro = scopes.fresh(syntax::ScopeKind::MacroIntro);
    StepRecord step(scopes, phase_, "hook", "lambda", out, intro);
    syntax::SyntaxObj *flipped_in = out->flip_scope(intro);
    MacroContext ctx(grammar, scopes, flipped_in->scopes, attrs, this, 0, 64, active_gdef);
    ctx.set_intro_scope(intro);
    syntax::SyntaxObj *rewritten = lambda_hook_(flipped_in, ctx);
    return rewritten ? step.rewrote(rewritten->flip_scope(intro)->with_origin("hook:lambda", node)) : nullptr;
  }
  return out;
}

syntax::SyntaxObj *MacroExpander::apply_module_begin(syntax::SyntaxObj *root,
                                                     const parse::DynamicGrammar &grammar,
                                                     syntax::ScopeAllocator &scopes,
                                                     const ifa_bridge::AnalysisAttrs *attrs,
                                                     parse::GrammarDef *active_gdef) const {
  if (!root || !module_begin_hook_) return root;
  syntax::ScopeId intro = scopes.fresh(syntax::ScopeKind::MacroIntro);
  StepRecord step(scopes, phase_, "hook", "module_begin", root, intro);
  syntax::SyntaxObj *flipped_in = root->flip_scope(intro);
  MacroContext ctx(grammar, scopes, flipped_in->scopes, attrs, this, 0, 64, active_gdef);
  ctx.set_intro_scope(intro);
  syntax::SyntaxObj *wrapped = module_begin_hook_(flipped_in, ctx);
  if (!wrapped) return nullptr;
  return step.rewrote(wrapped->flip_scope(intro));
}

syntax::SyntaxObj *MacroExpander::expand(syntax::SyntaxObj *root,
                                         const parse::DynamicGrammar &grammar,
                                         syntax::ScopeAllocator &scopes,
                                         const ifa_bridge::AnalysisAttrs *attrs, int max_depth,
                                         bool run_hooks, bool run_module_begin,
                                         parse::GrammarDef *active_gdef,
                                         syntax::BindingEnv<uint64_t> *top_env) const {
  if (!root) return nullptr;
  syntax::SyntaxObj *cur = root;

  if (run_hooks) {
    // Apply datum / app / field / record interposition hooks once over the original surface AST
    // (before macro expansion, so macro-introduced literals/calls aren't re-hooked).
    if (datum_hook_ || app_hook_ || field_hook_ || record_hook_) {
      cur = apply_datum_and_app_hooks(cur, grammar, scopes, attrs, active_gdef, top_env);
      if (!cur) return nullptr;
    }

    // Apply module_begin interposition hook once at the root.
    if (run_module_begin && module_begin_hook_) {
      cur = apply_module_begin(cur, grammar, scopes, attrs, active_gdef);
      if (!cur) return nullptr;
    }
  }

  syntax::BindingEnv<uint64_t> lexical_env;
  if (top_env) lexical_env = *top_env;
  // A top-level definition is in scope in its own right-hand side, as in a
  // block (3d): `fun f(n) = … f(n - 1)` calls `f`, not a macro named `f`.
  // A statement whose head is a macro use (a language's `deffn` form macro
  // that becomes a `def`) is head-expanded first, as a block's statements
  // are, so the definition it becomes is bound before its body expands.
  if (top_env) {
    // The statement's pass-through wrappers (`stmt -> expr`), kept around the
    // expanded head so the statement keeps its shape.
    std::vector<syntax::SyntaxObj *> wrappers;
    syntax::SyntaxObj *head = cur;
    while (head && !head->is_terminal && head->children.size() == 1 &&
           (head->core.kind == parse::CoreFormKind::PassThrough ||
            head->core.kind == parse::CoreFormKind::None) &&
           !head->children[0]->is_terminal) {
      wrappers.push_back(head);
      head = head->children[0];
    }
    bool macro_head = head && head->core.kind != parse::CoreFormKind::Define &&
                      form_macros_.count(head->symbol);
    if (head && !macro_head && head->core.kind == parse::CoreFormKind::App && head->core.fn >= 0 &&
        static_cast<size_t>(head->core.fn) < head->children.size()) {
      const syntax::SyntaxObj *callee = unwrap_ident(head->children[static_cast<size_t>(head->core.fn)]);
      macro_head = callee && find_call_macro(callee, &lexical_env, attrs);
    }
    if (macro_head) {
      syntax::SyntaxObj *expanded =
          expand_head(head, grammar, scopes, attrs, 0, max_depth, active_gdef, &lexical_env);
      if (!expanded) return nullptr;
      for (size_t i = wrappers.size(); i-- > 0;) {
        syntax::SyntaxObj *w = wrappers[i]->clone_shallow();
        w->children.push_back(expanded);
        expanded = w;
      }
      cur = expanded;
    }
    bind_definition(cur, lexical_env);
  }
  syntax::SyntaxObj *out =
      expand_node(cur, grammar, scopes, attrs, 0, max_depth, active_gdef, lexical_env);
  if (out && top_env) bind_definition(out, *top_env);
  return out;
}

void MacroExpander::bind_definition(const syntax::SyntaxObj *stmt,
                                    syntax::BindingEnv<uint64_t> &env) {
  using parse::CoreFormKind;
  while (stmt && !stmt->is_terminal && stmt->children.size() == 1 &&
         (stmt->core.kind == CoreFormKind::PassThrough || stmt->core.kind == CoreFormKind::None)) {
    stmt = stmt->children[0];
  }
  if (!stmt || stmt->core.kind != CoreFormKind::Define || stmt->core.bind < 0 ||
      static_cast<size_t>(stmt->core.bind) >= stmt->children.size()) {
    return;
  }
  if (const syntax::SyntaxObj *bid = unwrap_ident(stmt->children[static_cast<size_t>(stmt->core.bind)])) {
    env.bind(bid->text, bid->scopes, bid->node_id);
  }
}

syntax::SyntaxObj *MacroExpander::expand_node(
    syntax::SyntaxObj *node, const parse::DynamicGrammar &grammar, syntax::ScopeAllocator &scopes,
    const ifa_bridge::AnalysisAttrs *attrs, int depth, int max_depth,
    parse::GrammarDef *active_gdef, const syntax::BindingEnv<uint64_t> &lexical_env) const {
  if (!node) return nullptr;
  if (depth > max_depth) {
    diag::emitf(diag::Severity::Error, "macro", syntax::range_of(node),
                "macro expansion exceeded max depth (%d)\n", max_depth);
    return nullptr;
  }

  // 1. Check form-based macro (e.g. dynamically added grammar non-terminal).
  if (auto it = form_macros_.find(node->symbol); it != form_macros_.end()) {
    syntax::ScopeId intro = scopes.fresh(syntax::ScopeKind::MacroIntro);
    StepRecord step(scopes, phase_, "form", node->symbol, node, intro);
    syntax::SyntaxObj *flipped_in = node->flip_scope(intro);
    MacroContext ctx(grammar, scopes, flipped_in->scopes, attrs, this, depth, max_depth,
                     active_gdef, &lexical_env);
    ctx.set_intro_scope(intro);
    AnalysisRound &r1 = analysis_round();
    const bool asked_before = r1.asked_final;
    const size_t errors_before = diag::error_count();
    syntax::SyntaxObj *expanded = it->second(flipped_in, ctx);
    if (phase_ == 1 && r1.active && !asked_before && r1.asked_final) {
      r1.note_waiting(syntax::form_display_name(node), node);
    }
    form_origin_symbols()[syntax::form_display_name(node)].insert(node->symbol);
    if (!expanded) {
      // (The macro's own error says why, if it gave one.)
      if (diag::error_count() == errors_before) {
        diag::emitf(diag::Severity::Error, "macro", syntax::range_of(node),
                    "form macro '%s' failed\n", node->symbol.c_str());
      }
      return nullptr;
    }
    if (expanded != flipped_in) {
      syntax::SyntaxObj *res = step.rewrote(
          expanded->flip_scope(intro)->with_origin(syntax::form_display_name(node), node));
      return expand_node(res, grammar, scopes, attrs, depth + 1, max_depth, active_gdef,
                         lexical_env);
    }
    // Macro declined rewrite (returned its input unchanged): fall through to expand children.
    step.declined();
  }

  using parse::CoreFormKind;

  // 2. Check call-based macro via CoreFormKind::App.
  if (node->core.kind == CoreFormKind::App && node->core.fn >= 0 &&
      static_cast<size_t>(node->core.fn) < node->children.size()) {
    const syntax::SyntaxObj *callee =
        unwrap_ident(node->children[static_cast<size_t>(node->core.fn)]);
    if (callee) {
      if (const MacroFn *macro_fn = find_call_macro(callee, &lexical_env, attrs)) {
        syntax::ScopeId intro = scopes.fresh(syntax::ScopeKind::MacroIntro);
        StepRecord step(scopes, phase_, "macro", callee->text, node, intro);
        syntax::SyntaxObj *flipped_in = node->flip_scope(intro);
        MacroContext ctx(grammar, scopes, flipped_in->scopes, attrs, this, depth, max_depth,
                         active_gdef, &lexical_env);
        ctx.set_intro_scope(intro);
        AnalysisRound &r1 = analysis_round();
        const std::size_t errors_before = diag::error_count();
        const bool asked_before = r1.asked_final;
        syntax::SyntaxObj *expanded = (*macro_fn)(flipped_in, ctx);
        if (phase_ == 1 && r1.active && !asked_before && r1.asked_final) {
          r1.note_waiting(callee->text, node);
        }
        if (!expanded) {
          // A macro that reported why (`syntax_error`) needs no second line.
          if (diag::error_count() == errors_before) {
            diag::emitf(diag::Severity::Error, "macro", syntax::range_of(node),
                        "macro '%s' failed\n", callee->text.c_str());
          }
          return nullptr;
        }
        if (expanded != flipped_in) {
          syntax::SyntaxObj *res =
              step.rewrote(expanded->flip_scope(intro)->with_origin(callee->text, node));
          return expand_node(res, grammar, scopes, attrs, depth + 1, max_depth, active_gdef,
                             lexical_env);
        }
        // Macro declined rewrite (returned its input unchanged): fall through to expand children.
        step.declined();
      }
    }
  }

  // 2.5. Lexically scoped syntax region: `using syntax <ext> in { <body> }`.
  if (node->core.kind == CoreFormKind::UsingSyntax && using_syntax_handler_ &&
      node->core.bind >= 0 && node->core.body >= 0) {
    size_t bi = static_cast<size_t>(node->core.bind);
    size_t bodyi = static_cast<size_t>(node->core.body);
    if (bi < node->children.size() && bodyi < node->children.size()) {
      const syntax::SyntaxObj *ext_id = unwrap_ident(node->children[bi]);
      std::string_view raw = node->children[bodyi]->text;
      if (raw.size() >= 2 && raw.front() == '{' && raw.back() == '}') {
        raw.remove_prefix(1);
        raw.remove_suffix(1);
      }
      if (ext_id) {
        // The handler parses the body with the extension's grammar and expands
        // it: one step whose result is the expanded body, so the macro steps
        // inside it are its children (Step 13 R3).
        StepRecord step(scopes, phase_, "region", ext_id->text, node, 0);
        return step.rewrote(using_syntax_handler_(ext_id->text, raw, node->scopes, scopes, attrs,
                                                  depth + 1, max_depth, lexical_env,
                                                  node->children[bodyi]));
      }
    }
  }

  // 2.6. Tier-2 (Expansion-tier) GLR ambiguity resolution (`CoreFormKind::Amb`).
  // Expand each parse alternative with GrammarDef snapshot/rollback so losing
  // alternatives cannot leak grammar mutations; deduplicate alpha-equivalent
  // surviving expansions so duplicate derivations collapse cleanly.
  if (node->core.kind == CoreFormKind::Amb) {
    // W9 guard: an alternative whose expansion re-creates the `Amb` it came
    // from (the same alternatives, over every leaf of that alternative, as a
    // call template `__a__(__b__)` does under a grammar where that is a
    // juxtaposition) would expand forever; report it instead.
    // The production an alternative stands for (`label_of`): the innermost
    // node of its chain of single children (`jux` -> `jcall`).
    struct AmbFrame {
      std::vector<std::string> labels;
      std::vector<std::vector<uint64_t>> alt_leaves;  // per alternative, sorted terminal ids
      size_t expanding = 0;                           // the alternative being expanded
      std::string text;
    };
    static thread_local std::vector<AmbFrame> amb_stack;
    auto leaf_ids = [](const syntax::SyntaxObj *n) {
      std::vector<uint64_t> ids;
      std::vector<const syntax::SyntaxObj *> st{n};
      while (!st.empty()) {
        const syntax::SyntaxObj *x = st.back();
        st.pop_back();
        if (!x) continue;
        if (x->is_terminal) ids.push_back(x->node_id);
        for (const syntax::SyntaxObj *c : x->children) st.push_back(c);
      }
      std::sort(ids.begin(), ids.end());
      ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
      return ids;
    };
    auto label_of = [](const syntax::SyntaxObj *n) {
      std::string label = n ? n->symbol.str() : std::string();
      while (n && !n->is_terminal && n->children.size() == 1 && !n->children[0]->is_terminal) {
        n = n->children[0];
        label = n->symbol;
      }
      return label;
    };
    AmbFrame frame;
    for (const syntax::SyntaxObj *c : node->children) frame.labels.push_back(label_of(c));
    for (const syntax::SyntaxObj *c : node->children) frame.alt_leaves.push_back(leaf_ids(c));
    frame.text = node->text;
    const std::vector<uint64_t> leaves = leaf_ids(node);
    for (const AmbFrame &outer : amb_stack) {
      const auto &from = outer.alt_leaves[outer.expanding];
      if (outer.labels == frame.labels &&
          std::includes(leaves.begin(), leaves.end(), from.begin(), from.end())) {
        diag::emitf(diag::Severity::Error, "ambiguity-loop", syntax::range_of(node),
                    "expanding '%s' re-creates the ambiguity it came from ('%s'); build the "
                    "result with core forms (syntax_call) rather than surface syntax\n",
                    outer.labels[outer.expanding].c_str(), outer.text.c_str());
        return nullptr;
      }
    }
    amb_stack.push_back(std::move(frame));
    struct PopFrame {
      ~PopFrame() { amb_stack.pop_back(); }
    } pop_frame;

    auto is_expanded_core = [](const syntax::SyntaxObj *n) {
      while (n && !n->is_terminal && n->children.size() == 1 &&
             (n->core.kind == CoreFormKind::PassThrough || n->core.kind == CoreFormKind::None)) {
        n = n->children[0];
      }
      if (!n) return false;
      return n->is_terminal || n->core.kind != CoreFormKind::None;
    };

    std::function<void(const syntax::SyntaxObj *,
                       std::unordered_map<syntax::ScopeId, uint32_t> &, std::string &)>
        sig_rec = [&](const syntax::SyntaxObj *n,
                      std::unordered_map<syntax::ScopeId, uint32_t> &sn, std::string &out) {
          if (!n) {
            out += "null;";
            return;
          }
          out += n->symbol;
          out.push_back(':');
          if (n->is_terminal) {
            out += n->text;
            out.push_back('{');
            const auto &raw = n->scopes.raw();
            for (size_t i = 0; i < raw.size(); ++i) {
              if (i > 0) out.push_back(',');
              auto [it, ins] = sn.emplace(raw[i], static_cast<uint32_t>(sn.size()));
              out += std::to_string(it->second);
            }
            out.push_back('}');
          } else {
            out.push_back('(');
            for (const syntax::SyntaxObj *c : n->children) {
              sig_rec(c, sn, out);
              out.push_back(',');
            }
            out.push_back(')');
          }
        };

    parse::GrammarDef saved_gdef;
    if (active_gdef) saved_gdef = *active_gdef;
    parse::GrammarDef winning_gdef;
    bool has_winning_gdef = false;

    std::vector<syntax::SyntaxObj *> surviving;
    std::vector<std::string> seen_sigs;
    syntax::ExpansionObserver *amb_obs = scopes.observer();
    // Each alternative's diagnostics (W8, Step 16): an alternative that loses
    // is silent; when none survives, they become notes of one error.
    std::vector<std::vector<diag::Diagnostic>> alt_diags(node->children.size());
    std::vector<bool> alt_survived(node->children.size(), false);
    for (size_t alt_i = 0; alt_i < node->children.size(); ++alt_i) {
      syntax::SyntaxObj *alt = node->children[alt_i];
      if (active_gdef) *active_gdef = saved_gdef;
      syntax::SyntaxObj *exp = nullptr;
      amb_stack.back().expanding = alt_i;
      {
        diag::CollectingSink collect;
        diag::ScopedSink quiet(collect, /*isolate_error_count=*/true);
        exp = expand_node(alt, grammar, scopes, attrs, depth, max_depth, active_gdef, lexical_env);
        alt_diags[alt_i] = std::move(collect.diags);
      }
      // A loop is the language's bug, not a reading that loses: report it
      // whatever the other alternatives do.
      for (auto &d : alt_diags[alt_i]) {
        if (d.code == "ambiguity-loop") {
          if (active_gdef) *active_gdef = saved_gdef;
          diag::emit(std::move(d));
          return nullptr;
        }
      }
      if (amb_obs && !(exp && is_expanded_core(exp))) {
        std::string reason;
        for (const auto &d : alt_diags[alt_i]) {
          if (d.severity == diag::Severity::Error) {
            reason = d.message;
            break;
          }
        }
        amb_obs->amb_alternative(node, alt_i, "failed", reason.c_str());
      }
      if (exp && is_expanded_core(exp)) {
        alt_survived[alt_i] = true;
        std::string sig;
        std::unordered_map<syntax::ScopeId, uint32_t> sn;
        sig_rec(exp, sn, sig);
        bool dup = false;
        for (const auto &s : seen_sigs) {
          if (s == sig) {
            dup = true;
            break;
          }
        }
        if (amb_obs) amb_obs->amb_alternative(node, alt_i, dup ? "duplicate" : "survived");
        if (!dup) {
          seen_sigs.push_back(std::move(sig));
          surviving.push_back(exp);
          if (active_gdef && surviving.size() == 1) {
            winning_gdef = *active_gdef;
            has_winning_gdef = true;
          }
        }
      }
    }
    if (active_gdef) {
      *active_gdef = (surviving.size() == 1 && has_winning_gdef) ? winning_gdef : saved_gdef;
    }
    if (surviving.empty()) {
      diag::Diagnostic err;
      err.severity = diag::Severity::Error;
      err.code = "ambiguity";
      err.range = syntax::range_of(node);
      err.node_id = node->node_id;
      err.message = diag::strf("no reading of '%s' is valid (unresolved syntax ambiguity: "
                               "none of its %zu alternatives expands)",
                               node->text.c_str(), node->children.size());
      for (size_t i = 0; i < node->children.size(); ++i) {
        std::string label = amb_stack.back().labels[i];
        bool any = false;
        for (auto &d : alt_diags[i]) {
          if (d.severity != diag::Severity::Error) continue;
          // "macro 'm' failed" only repeats the error before it.
          if (any && d.message.ends_with("' failed")) continue;
          diag::Diagnostic note;
          note.severity = diag::Severity::Note;
          note.code = d.code;
          note.range = d.range;
          note.node_id = d.node_id;
          note.message = "as " + label + ": " + d.message;
          err.notes.push_back(std::move(note));
          for (auto &n : d.notes) err.notes.push_back(std::move(n));
          any = true;
        }
        if (!any) {
          diag::Diagnostic note;
          note.severity = diag::Severity::Note;
          note.code = "ambiguity";
          note.range = syntax::range_of(node->children[i]);
          note.message = "as " + label + ": it does not expand to a core form";
          err.notes.push_back(std::move(note));
        }
      }
      diag::emit(std::move(err));
      return nullptr;
    }
    // A surviving alternative's warnings and notes still count.
    for (size_t i = 0; i < node->children.size(); ++i) {
      if (!alt_survived[i]) continue;
      for (auto &d : alt_diags[i]) diag::emit(std::move(d));
    }
    if (surviving.size() == 1) {
      return surviving[0];
    }
    syntax::SyntaxObj *out = node->clone_shallow();
    for (syntax::SyntaxObj *s : surviving) out->children.push_back(s);
    // Exclusive when every reading's rule says so (`core(..., exclusive)`,
    // anywhere on its chain of single children); Tier 3 sees only the
    // expanded readings, so the mark goes on the `Amb` now.
    auto marked = [](const syntax::SyntaxObj *n) {
      for (; n; n = (!n->is_terminal && n->children.size() == 1) ? n->children[0] : nullptr) {
        if (n->core.exclusive) return true;
      }
      return false;
    };
    out->core.exclusive = std::all_of(node->children.begin(), node->children.end(), marked);
    return out;
  }

  // 3a. Core binding form: Let (fresh scope on binder and body, NOT on RHS).
  if (node->core.kind == CoreFormKind::Let && node->core.bind >= 0 && node->core.rhs >= 0 &&
      node->core.body >= 0) {
    size_t bi = static_cast<size_t>(node->core.bind);
    size_t ri = static_cast<size_t>(node->core.rhs);
    size_t bodyi = static_cast<size_t>(node->core.body);
    if (bi < node->children.size() && ri < node->children.size() && bodyi < node->children.size()) {
      syntax::SyntaxObj *out = copy_except(node, {bi, ri, bodyi});
      out->children[ri] = expand_node(node->children[ri], grammar, scopes, attrs, depth, max_depth,
                                      active_gdef, lexical_env);
      if (!out->children[ri]) return nullptr;

      syntax::ScopeId let_scope = scopes.fresh(syntax::ScopeKind::Let);
      out->children[bi] = node->children[bi]->add_scope(let_scope);
      syntax::BindingEnv<uint64_t> inner_env(&lexical_env);
      if (const syntax::SyntaxObj *bid = unwrap_ident(out->children[bi])) {
        inner_env.bind(bid->text, bid->scopes, bid->node_id);
      }
      syntax::SyntaxObj *scoped_body = node->children[bodyi]->add_scope(let_scope);
      out->children[bodyi] = expand_node(scoped_body, grammar, scopes, attrs, depth, max_depth,
                                         active_gdef, inner_env);
      if (!out->children[bodyi]) return nullptr;
      return out;
    }
  }

  // 3b. Core binding form: LetRec (fresh scope on binder, RHS, AND body).
  if (node->core.kind == CoreFormKind::LetRec && node->core.bind >= 0 && node->core.rhs >= 0 &&
      node->core.body >= 0) {
    size_t bi = static_cast<size_t>(node->core.bind);
    size_t ri = static_cast<size_t>(node->core.rhs);
    size_t bodyi = static_cast<size_t>(node->core.body);
    if (bi < node->children.size() && ri < node->children.size() && bodyi < node->children.size()) {
      syntax::SyntaxObj *out = copy_except(node, {bi, ri, bodyi});
      syntax::ScopeId rec_scope = scopes.fresh(syntax::ScopeKind::LetRec);
      out->children[bi] = node->children[bi]->add_scope(rec_scope);
      syntax::BindingEnv<uint64_t> inner_env(&lexical_env);
      if (const syntax::SyntaxObj *bid = unwrap_ident(out->children[bi])) {
        inner_env.bind(bid->text, bid->scopes, bid->node_id);
      }
      syntax::SyntaxObj *scoped_rhs = node->children[ri]->add_scope(rec_scope);
      out->children[ri] = expand_node(scoped_rhs, grammar, scopes, attrs, depth, max_depth,
                                      active_gdef, inner_env);
      if (!out->children[ri]) return nullptr;
      syntax::SyntaxObj *scoped_body = node->children[bodyi]->add_scope(rec_scope);
      out->children[bodyi] = expand_node(scoped_body, grammar, scopes, attrs, depth, max_depth,
                                         active_gdef, inner_env);
      if (!out->children[bodyi]) return nullptr;
      return out;
    }
  }

  // 3c. Core binding form: Lambda (fresh scope on parameters and body).
  if (node->core.kind == CoreFormKind::Lambda && node->core.bind >= 0 && node->core.body >= 0) {
    size_t pi = static_cast<size_t>(node->core.bind);
    size_t bodyi = static_cast<size_t>(node->core.body);
    if (pi < node->children.size() && bodyi < node->children.size()) {
      syntax::SyntaxObj *out = copy_except(node, {pi, bodyi});
      syntax::ScopeId fn_scope = scopes.fresh(syntax::ScopeKind::Lambda);
      out->children[pi] = node->children[pi]->add_scope(fn_scope);
      syntax::BindingEnv<uint64_t> inner_env(&lexical_env);
      std::vector<syntax::SyntaxObj *> pbinders;
      collect_param_binders(out->children[pi], pbinders);
      for (syntax::SyntaxObj *pb : pbinders) {
        inner_env.bind(pb->text, pb->scopes, pb->node_id);
      }
      syntax::SyntaxObj *scoped_body = node->children[bodyi]->add_scope(fn_scope);
      out->children[bodyi] = expand_node(scoped_body, grammar, scopes, attrs, depth, max_depth,
                                         active_gdef, inner_env);
      if (!out->children[bodyi]) return nullptr;
      return out;
    }
  }

  // 3d. Core binding form: Seq / definition context with Racket-style partial expansion.
  if (node->core.kind == CoreFormKind::Seq) {
    std::vector<syntax::SyntaxObj *> raw_stmts;
    if (node->core.inner >= 0 && static_cast<size_t>(node->core.inner) < node->children.size()) {
      collect_seq_stmts(node->children[static_cast<size_t>(node->core.inner)], form_macros_,
                        raw_stmts);
    } else {
      for (syntax::SyntaxObj *c : node->children) {
        if (c) raw_stmts.push_back(c);
      }
    }

    syntax::ScopeId block_scope = scopes.fresh(syntax::ScopeKind::Block);
    std::vector<syntax::SyntaxObj *> partial;
    std::vector<int> partial_depths;
    partial.reserve(raw_stmts.size());
    partial_depths.reserve(raw_stmts.size());
    syntax::BindingEnv<uint64_t> inner_env(&lexical_env);
    for (syntax::SyntaxObj *s : raw_stmts) {
      syntax::SyntaxObj *scoped = s->add_scope(block_scope);
      // The block's definitions so far are in scope: a call named like a
      // macro but bound by an earlier definition here is not a macro use.
      int stmt_depth = depth;
      syntax::SyntaxObj *head = expand_head(scoped, grammar, scopes, attrs, depth, max_depth,
                                            active_gdef, &inner_env, &stmt_depth);
      if (!head) return nullptr;
      if (head->core.kind == CoreFormKind::Define && head->core.bind >= 0 &&
          static_cast<size_t>(head->core.bind) < head->children.size()) {
        if (const syntax::SyntaxObj *bid =
                unwrap_ident(head->children[static_cast<size_t>(head->core.bind)])) {
          inner_env.bind(bid->text, bid->scopes, bid->node_id);
        }
      }
      partial.push_back(head);
      partial_depths.push_back(stmt_depth);
    }

    auto *out = node->clone_shallow();
    out->core = parse::CoreRuleMeta{.kind = CoreFormKind::Seq, .inner = -1};
    out->children.reserve(partial.size());
    for (size_t si = 0; si < partial.size(); ++si) {
      syntax::SyntaxObj *s = partial[si];
      int stmt_depth = partial_depths[si];
      if (s->core.kind == CoreFormKind::Define && s->core.bind >= 0 && s->core.rhs >= 0 &&
          static_cast<size_t>(s->core.bind) < s->children.size() &&
          static_cast<size_t>(s->core.rhs) < s->children.size()) {
        size_t ri = static_cast<size_t>(s->core.rhs);
        syntax::SyntaxObj *def_out = copy_except(s, {ri});
        def_out->children[ri] = expand_node(s->children[ri], grammar, scopes, attrs, stmt_depth,
                                            max_depth, active_gdef, inner_env);
        if (!def_out->children[ri]) return nullptr;
        out->children.push_back(def_out);
      } else {
        syntax::SyntaxObj *exp_s =
            expand_node(s, grammar, scopes, attrs, stmt_depth, max_depth, active_gdef, inner_env);
        if (!exp_s) return nullptr;
        out->children.push_back(exp_s);
      }
    }
    return out;
  }

  // 4. Default: recursively expand children.
  syntax::SyntaxObj *out = copy_no_children(node);
  for (size_t i = 0; i < out->children.size(); ++i) {
    out->children[i] = expand_node(node->children[i], grammar, scopes, attrs, depth, max_depth,
                                   active_gdef, lexical_env);
    if (!out->children[i]) return nullptr;
  }
  return out;
}

syntax::SyntaxObj *MacroExpander::expand_head(
    syntax::SyntaxObj *node, const parse::DynamicGrammar &grammar, syntax::ScopeAllocator &scopes,
    const ifa_bridge::AnalysisAttrs *attrs, int depth, int max_depth,
    parse::GrammarDef *active_gdef, const syntax::BindingEnv<uint64_t> *lexical_env,
    int *out_depth) const {
  if (out_depth) *out_depth = depth;
  if (!node) return nullptr;
  if (depth > max_depth) {
    diag::emitf(diag::Severity::Error, "macro", syntax::range_of(node),
                "macro expansion exceeded max depth (%d)\n", max_depth);
    return nullptr;
  }

  using parse::CoreFormKind;

  // Unwrap PassThrough wrappers (e.g. `stmt -> expr`) so head macros are visible.
  if (node->core.kind == CoreFormKind::PassThrough && node->children.size() == 1) {
    return expand_head(node->children[0], grammar, scopes, attrs, depth, max_depth, active_gdef,
                       lexical_env, out_depth);
  }
  if (node->core.kind == CoreFormKind::None && !node->is_terminal && node->children.size() == 1 &&
      !node->children[0]->is_terminal) {
    return expand_head(node->children[0], grammar, scopes, attrs, depth, max_depth, active_gdef,
                       lexical_env, out_depth);
  }

  // Stop at Define or any non-App core form.
  if (node->core.kind == CoreFormKind::Define) return node;

  // Form macro at head?
  if (auto it = form_macros_.find(node->symbol); it != form_macros_.end()) {
    syntax::ScopeId intro = scopes.fresh(syntax::ScopeKind::MacroIntro);
    StepRecord step(scopes, phase_, "form", node->symbol, node, intro);
    syntax::SyntaxObj *flipped_in = node->flip_scope(intro);
    MacroContext ctx(grammar, scopes, flipped_in->scopes, attrs, this, depth, max_depth,
                     active_gdef, lexical_env);
    ctx.set_intro_scope(intro);
    AnalysisRound &r1 = analysis_round();
    const bool asked_before = r1.asked_final;
    const size_t errors_before = diag::error_count();
    syntax::SyntaxObj *expanded = it->second(flipped_in, ctx);
    if (phase_ == 1 && r1.active && !asked_before && r1.asked_final) {
      r1.note_waiting(syntax::form_display_name(node), node);
    }
    form_origin_symbols()[syntax::form_display_name(node)].insert(node->symbol);
    if (!expanded) {
      // (The macro's own error says why, if it gave one.)
      if (diag::error_count() == errors_before) {
        diag::emitf(diag::Severity::Error, "macro", syntax::range_of(node),
                    "form macro '%s' failed\n", node->symbol.c_str());
      }
      return nullptr;
    }
    if (expanded != flipped_in) {
      if (phase_ == 1) ++analysis_round().rewrites;
      syntax::SyntaxObj *res = step.rewrote(
          expanded->flip_scope(intro)->with_origin(syntax::form_display_name(node), node));
      return expand_head(res, grammar, scopes, attrs, depth + 1, max_depth, active_gdef,
                         lexical_env, out_depth);
    }
    step.declined();
  }

  // Call macro at head?
  if (node->core.kind == CoreFormKind::App && node->core.fn >= 0 &&
      static_cast<size_t>(node->core.fn) < node->children.size()) {
    const syntax::SyntaxObj *callee =
        unwrap_ident(node->children[static_cast<size_t>(node->core.fn)]);
    if (callee) {
      if (const MacroFn *macro_fn = find_call_macro(callee, lexical_env, attrs)) {
        AnalysisRound &r1 = analysis_round();
        if (phase_ == 1 && attrs && r1.active && !r1.final && node->core.args >= 0 &&
            static_cast<size_t>(node->core.args) < node->children.size()) {
          for (syntax::SyntaxObj *a :
               collect_call_args(node->children[static_cast<size_t>(node->core.args)])) {
            if (a && !attrs->get_raw(a->node_id)) {
              ++r1.deferred;
              r1.note_waiting(callee->text, node);
              return node;
            }
          }
        }
        syntax::ScopeId intro = scopes.fresh(syntax::ScopeKind::MacroIntro);
        StepRecord step(scopes, phase_, "macro", callee->text, node, intro);
        syntax::SyntaxObj *flipped_in = node->flip_scope(intro);
        MacroContext ctx(grammar, scopes, flipped_in->scopes, attrs, this, depth, max_depth,
                         active_gdef, lexical_env);
        ctx.set_intro_scope(intro);
        const std::size_t errors_before = diag::error_count();
        const bool asked_before = r1.asked_final;
        syntax::SyntaxObj *expanded = (*macro_fn)(flipped_in, ctx);
        if (phase_ == 1 && r1.active && !asked_before && r1.asked_final) {
          r1.note_waiting(callee->text, node);
        }
        if (!expanded) {
          // A macro that reported why (`syntax_error`) needs no second line.
          if (diag::error_count() == errors_before) {
            diag::emitf(diag::Severity::Error, "macro", syntax::range_of(node),
                        "macro '%s' failed\n", callee->text.c_str());
          }
          return nullptr;
        }
        if (expanded != flipped_in) {
          if (phase_ == 1) ++analysis_round().rewrites;
          syntax::SyntaxObj *res =
              step.rewrote(expanded->flip_scope(intro)->with_origin(callee->text, node));
          return expand_head(res, grammar, scopes, attrs, depth + 1, max_depth, active_gdef,
                             lexical_env, out_depth);
        }
        step.declined();
      }
    }
  }

  return node;
}

bool MacroExpander::may_expand(const syntax::SyntaxObj *root) const {
  if (module_begin_hook_ || datum_hook_ || app_hook_ || field_hook_ || record_hook_ || ident_hook_ || lambda_hook_) return true;
  if (form_macros_.empty() && call_macros_.empty() && scoped_call_macros_.empty()) return false;
  std::vector<const syntax::SyntaxObj *> work{root};
  while (!work.empty()) {
    const syntax::SyntaxObj *n = work.back();
    work.pop_back();
    if (!n) continue;
    if (!n->is_terminal && form_macros_.count(n->symbol)) return true;
    if (n->core.kind == parse::CoreFormKind::App && n->core.fn >= 0 &&
        static_cast<size_t>(n->core.fn) < n->children.size() &&
        find_call_macro(unwrap_ident(n->children[static_cast<size_t>(n->core.fn)]))) {
      return true;
    }
    for (const syntax::SyntaxObj *c : n->children) work.push_back(c);
  }
  return false;
}

}  // namespace langwb::macro
