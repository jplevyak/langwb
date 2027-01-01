#pragma once

#include <algorithm>
#include <functional>
#include <cstdlib>
#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <vector>

#include "parse/parse.h"
#include "syntax/syntax.h"

namespace langwb::parse {
class GrammarDef;
}

namespace langwb::ifa_bridge {
class AnalysisAttrs;
class PrimRegistry;
}

namespace langwb::macro {

class MacroExpander;

// Analysis-stage rounds (W4, Step 16 M3). The analysis stage expands, analyzes the result and
// expands again while that makes progress. Within a round, an analysis-stage call
// whose arguments the round's analysis has not seen (syntax another
// analysis macro just wrote) waits for the next round (`deferred`), and
// `rewrites` counts the calls that were rewritten. In the `final` round
// nothing waits, and `analysis_is_final_round()` tells a macro that it must
// decide now.
struct AnalysisRound {
  bool check_output = false;  // a check asked for `check output` (Step 20 M4)
  // Local functions the language named with this prefix are written once for the
  // program, where they are the same (`analysis_share_functions`, Step 24 C8).
  std::string share_prefix;
  bool active = false;
  bool final = false;
  int deferred = 0;
  int rewrites = 0;
  bool asked_final = false;  // a macro waited for the final round
  // The first macro call this round that waited (its operands not yet
  // analyzed, or for the final round), for the round limit's warning.
  std::string waiting;
  const syntax::SyntaxObj *waiting_at = nullptr;
  void note_waiting(const std::string &name, const syntax::SyntaxObj *at) {
    if (waiting.empty()) {
      waiting = name;
      waiting_at = at;
    }
  }
};
AnalysisRound &analysis_round();

// Provenance names a form macro by its form (`form_display_name`: `let` for
// Own's `let_items`). The form macros each such name has stood for, so a
// name in a provenance chain can be traced back to its macros.
std::unordered_map<std::string, std::unordered_set<std::string>> &form_origin_symbols();

class MacroContext {
 public:
  MacroContext(const parse::DynamicGrammar &grammar, syntax::ScopeAllocator &scopes,
               const syntax::ScopeSet &call_site_scopes,
               const ifa_bridge::AnalysisAttrs *attrs = nullptr,
               const MacroExpander *expander = nullptr, int depth = 0, int max_depth = 64,
               parse::GrammarDef *active_gdef = nullptr,
               const syntax::BindingEnv<uint64_t> *lexical_env = nullptr)
      : grammar_(grammar),
        scopes_(scopes),
        call_site_scopes_(call_site_scopes),
        attrs_(attrs),
        expander_(expander),
        depth_(depth),
        max_depth_(max_depth),
        active_gdef_(active_gdef),
        lexical_env_(lexical_env) {}

  // Parses `template_src` using the active grammar starting at `start_symbol`,
  // then replaces any identifier whose text matches a key in `splices` with
  // the corresponding SyntaxObj* (preserving the spliced node's ScopeSet).
  // `internal`: a workbench template, whose `wb_` / `__wb_` identifiers get
  // `kWorkbenchInternalScope` (the lowering's internal names resolve only
  // there).
  syntax::SyntaxObj *parse_template(
      std::string_view start_symbol, std::string_view template_src,
      const std::unordered_map<std::string, syntax::SyntaxObj *> &splices = {},
      bool internal = false) const;

  // Explicit hygiene opt-out (datum->syntax): constructs an identifier node
  // carrying the macro call-site's flipped scopes so that after the expander's
  // post-expansion flip it lands in the caller's lexical scope.
  syntax::SyntaxObj *unhygienic_ident(std::string_view name) const;

  // Racket-style `local-expand`: expands a sub-expression on demand using the
  // active MacroExpander, sharing the caller's depth budget.
  syntax::SyntaxObj *local_expand(syntax::SyntaxObj *stx) const;

  const parse::DynamicGrammar &grammar() const { return grammar_; }
  syntax::ScopeAllocator &scopes() const { return scopes_; }
  // IFA analysis attributes (non-null during analysis-stage attribute-driven expansion).
  const ifa_bridge::AnalysisAttrs *attrs() const { return attrs_; }
  parse::GrammarDef *active_grammar_def() const { return active_gdef_; }
  const MacroExpander *expander() const { return expander_; }
  const syntax::BindingEnv<uint64_t> *lexical_env() const { return lexical_env_; }
  // The definition-site scope `with_def_scope` flipped onto this macro's input
  // (0 if none). Syntax the macro sees is in that flipped view; flip it back
  // before resolving it against `lexical_env()`, whose binders are unflipped.
  syntax::ScopeId def_scope() const { return def_scope_; }
  void set_def_scope(syntax::ScopeId s) { def_scope_ = s; }
  // This step's introduction scope (0 if none).
  syntax::ScopeId intro_scope() const { return intro_scope_; }
  void set_intro_scope(syntax::ScopeId s) { intro_scope_ = s; }
  // The scopes `unhygienic_ident` starts from (FO-15): the call site's, or,
  // for a call an earlier expansion of a macro of the same definition scope
  // wrote (a macro that writes calls to itself or its siblings), that
  // expansion's: its unhygienic names are the user's at the first call.
  // Records them for the calls this step writes. `with_def_scope` calls it.
  void note_unhygienic_site();

 private:
  const parse::DynamicGrammar &grammar_;
  syntax::ScopeAllocator &scopes_;
  syntax::ScopeSet call_site_scopes_;
  const ifa_bridge::AnalysisAttrs *attrs_ = nullptr;
  const MacroExpander *expander_ = nullptr;
  int depth_ = 0;
  int max_depth_ = 64;
  parse::GrammarDef *active_gdef_ = nullptr;
  const syntax::BindingEnv<uint64_t> *lexical_env_ = nullptr;
  syntax::ScopeId def_scope_ = 0;
  syntax::ScopeId intro_scope_ = 0;
  bool chained_ = false;
  syntax::ScopeSet unhygienic_scopes_;
};

using MacroFn = std::function<syntax::SyntaxObj *(syntax::SyntaxObj *call_site, MacroContext &ctx)>;
using UsingSyntaxFn = std::function<syntax::SyntaxObj *(
    std::string_view ext_name, std::string_view body_src, const syntax::ScopeSet &enclosing_scopes,
    syntax::ScopeAllocator &scopes, const ifa_bridge::AnalysisAttrs *attrs, int depth,
    int max_depth, const syntax::BindingEnv<uint64_t> &lexical_env,
    const syntax::SyntaxObj *body_node)>;  // the raw `{ ... }` block (for its location)

// Hygienic procedural macro expander over SyntaxObj trees using Flatt's
// sets-of-scopes algorithm (flip intro scope on input and output; add fresh
// lexical scope on binding forms).
class MacroExpander {
 public:
  // The registry of the program this expander expands: its constructors
  // (FO-17). Set by the Workbench that owns the expander.
  void set_program_prims(const ifa_bridge::PrimRegistry *p) { program_prims_ = p; }
  const ifa_bridge::PrimRegistry *program_prims() const { return program_prims_; }
  // Matches any SyntaxObj whose grammar symbol == `symbol_name`.
  void register_form_macro(std::string symbol_name, MacroFn fn);
  bool has_form_macro(const std::string &symbol_name) const {
    return form_macros_.find(symbol_name) != form_macros_.end();
  }

  // Matches call syntax `ident '(' args ')'` where ident == `callee_name`.
  void register_call_macro(std::string callee_name, MacroFn fn);

  // Racket-style core interposition hooks:
  // - module_begin: transforms the top-level root SyntaxObj once before expansion.
  // - datum: transforms each original integer literal SyntaxObj once.
  // - app: transforms each non-macro call SyntaxObj once.
  // - field: transforms each field access `expr.ident` once.
  // - record: transforms each record literal `{ ... }` once.
  void set_module_begin_hook(MacroFn fn) { module_begin_hook_ = std::move(fn); }
  void set_datum_hook(MacroFn fn) { datum_hook_ = std::move(fn); }
  void set_app_hook(MacroFn fn) { app_hook_ = std::move(fn); }
  void set_field_hook(MacroFn fn) { field_hook_ = std::move(fn); }
  void set_record_hook(MacroFn fn) { record_hook_ = std::move(fn); }
  // An identifier that refers (not a binder, an assignment's target or a
  // field's name), after the other hooks (FO-43; analysis stage only).
  void set_ident_hook(MacroFn fn) { ident_hook_ = std::move(fn); }
  // Each function expression, in the identifier hook's pass, after its body
  // (MU-36; analysis stage only).
  void set_lambda_hook(MacroFn fn) { lambda_hook_ = std::move(fn); }
  void set_using_syntax_handler(UsingSyntaxFn fn) { using_syntax_handler_ = std::move(fn); }
  // The phase its steps are recorded in: 0 for the syntax stage, 1 for the analysis stage (R3).
  void set_phase(int phase) { phase_ = phase; }
  int phase() const { return phase_; }

  void merge_scoped_call_macros_from(const MacroExpander &other) {
    for (const auto &[k, v] : other.scoped_call_macros_) {
      auto &dst = scoped_call_macros_[k];
      for (const ScopedMacro &sm : v) {
        bool dup = false;
        for (const ScopedMacro &d : dst) dup = dup || d.scope == sm.scope;
        if (!dup) dst.push_back(sm);
      }
    }
  }

  const std::unordered_map<std::string, MacroFn> &call_macros() const { return call_macros_; }
  const std::unordered_map<std::string, MacroFn> &form_macros() const { return form_macros_; }

  // Overlays all macros and non-empty hooks from `other` onto this expander.
  void merge_from(const MacroExpander &other) {
    for (const auto &[k, v] : other.form_macros_) form_macros_[k] = v;
    for (const auto &[k, v] : other.call_macros_) call_macros_[k] = v;
    merge_scoped_call_macros_from(other);
    if (other.module_begin_hook_) module_begin_hook_ = other.module_begin_hook_;
    if (other.datum_hook_) datum_hook_ = other.datum_hook_;
    if (other.app_hook_) app_hook_ = other.app_hook_;
    if (other.field_hook_) field_hook_ = other.field_hook_;
    if (other.record_hook_) record_hook_ = other.record_hook_;
    if (other.ident_hook_) ident_hook_ = other.ident_hook_;
    if (other.lambda_hook_) lambda_hook_ = other.lambda_hook_;
  }

  // Wraps `fn` with Flatt's flip_scope hygiene for its definition-site scope
  // `def_scope`: template-introduced identifiers gain `def_scope` (so they
  // resolve to the defining file's top-level bindings), while spliced use-site
  // syntax is flipped twice and keeps its own scopes. `def_scope == 0` is a no-op.
  static MacroFn with_def_scope(MacroFn fn, syntax::ScopeId def_scope) {
    if (def_scope == 0) return fn;
    return [fn = std::move(fn), def_scope](syntax::SyntaxObj *in,
                                           MacroContext &ctx) -> syntax::SyntaxObj * {
      syntax::SyntaxObj *flipped_in = in->flip_scope(def_scope);
      if (syntax::ExpansionObserver *obs = ctx.scopes().observer()) obs->step_def_scope(def_scope);
      syntax::ScopeId saved = ctx.def_scope();
      ctx.set_def_scope(def_scope);
      ctx.note_unhygienic_site();
      syntax::SyntaxObj *expanded = fn(flipped_in, ctx);
      ctx.set_def_scope(saved);
      if (!expanded) return nullptr;
      if (expanded == flipped_in) return in;
      return expanded->flip_scope(def_scope);
    };
  }

  // Copies a single named macro (call or form) from `other` if present.
  // Macros are wrapped with their definition-site scope when registered
  // (`with_def_scope`), so the copy needs no further wrapping.
  bool copy_macro_from(const MacroExpander &other, const std::string &name) {
    bool copied = false;
    if (auto it = other.form_macros_.find(name); it != other.form_macros_.end()) {
      form_macros_[name] = it->second;
      copied = true;
    }
    if (auto it = other.call_macros_.find(name); it != other.call_macros_.end()) {
      call_macros_[name] = it->second;
      copied = true;
    }
    return copied;
  }

  // Copies call macro `name` from `other`, visible only to identifiers whose
  // scopes contain `scope` (see `scoped_call_macros_`).
  bool copy_scoped_call_macro_from(const MacroExpander &other, const std::string &name,
                                   syntax::ScopeId scope) {
    auto it = other.call_macros_.find(name);
    if (it == other.call_macros_.end() || scope == 0) return false;
    scoped_call_macros_[name].push_back(ScopedMacro{scope, it->second});
    return true;
  }

  // Whether expanding `root` could run anything of this expander's: a hook,
  // a form macro on one of its productions, or a call macro its callee
  // names. Conservative (a lexical binding that shadows a macro still
  // counts), so a false result means expansion would return `root` as is.
  bool may_expand(const syntax::SyntaxObj *root) const;

  // Whether a datum, app, field or record hook is set.
  bool has_node_hooks() const {
    return datum_hook_ || app_hook_ || field_hook_ || record_hook_ || ident_hook_ || lambda_hook_;
  }
  // Runs the datum, app, field and record hooks once over `root`, innermost
  // first, with `attrs` for the hooks to read (the analysis stage's hook
  // round); then the identifier and lambda hooks, over what they left.
  syntax::SyntaxObj *apply_node_hooks(syntax::SyntaxObj *root, const parse::DynamicGrammar &grammar,
                                      syntax::ScopeAllocator &scopes,
                                      const ifa_bridge::AnalysisAttrs *attrs,
                                      parse::GrammarDef *active_gdef) const {
    syntax::SyntaxObj *cur = root;
    if (datum_hook_ || app_hook_ || field_hook_ || record_hook_)
      cur = apply_datum_and_app_hooks(cur, grammar, scopes, attrs, active_gdef);
    if (cur && (ident_hook_ || lambda_hook_)) cur = apply_ident_hook(cur, grammar, scopes, attrs, active_gdef);
    return cur;
  }

  // The call macro an application with callee identifier `callee` invokes: a
  // scoped one whose scope the identifier carries, else the ordinary one.
  // The call macro `callee` names, unless it is bound: a lexical binding (a
  // parameter, a `let`, a definition) shadows a macro of the same name. In
  // The syntax stage `env` holds the bindings in scope; the analysis stage has no environment but
  // the analysis's resolution of every reference (`attrs`).
  const MacroFn *find_call_macro(const syntax::SyntaxObj *callee,
                                 const syntax::BindingEnv<uint64_t> *env,
                                 const ifa_bridge::AnalysisAttrs *attrs = nullptr) const;
  const MacroFn *find_call_macro(const syntax::SyntaxObj *callee) const {
    if (!callee) return nullptr;
    const std::string *name = &callee->text.str();
    const Interface *iface = interface_for(callee);
    if (iface && !iface->is_language_code(callee) && !carries_language_scope(callee)) {
      if (auto pit = iface->provided.find(callee->text); pit != iface->provided.end()) {
        name = &pit->second;
      } else if ((iface->restrict && iface->hidden.count(callee->text)) ||
                 iface->withheld.count(callee->text)) {
        return nullptr;
      }
    }
    if (auto it = scoped_call_macros_.find(*name); it != scoped_call_macros_.end()) {
      for (const ScopedMacro &sm : it->second) {
        if (callee->scopes.contains(sm.scope)) return &sm.fn;
      }
    }
    auto it = call_macros_.find(*name);
    return it == call_macros_.end() ? nullptr : &it->second;
  }

  // Step 15 M2: which of the language's call macros a module's program code
  // may use (`provide`), and under which names. Language code (carrying one
  // of `language_scopes`, or written in a `.lang`) sees them all.
  struct Interface {
    bool restrict = false;
    std::unordered_map<std::string, std::string> provided;  // visible -> macro
    std::unordered_set<std::string> hidden;  // the language's names, unless provided
    std::unordered_set<std::string> withheld;  // hidden even when not restricted
    std::vector<syntax::ScopeId> language_scopes;
    bool is_language_code(const syntax::SyntaxObj *id) const {
      for (syntax::ScopeId s : language_scopes) {
        if (id->scopes.contains(s)) return true;
      }
      return id->file && std::string_view(id->file).ends_with(".lang");
    }
  };
  // Each module's interface, by module scope (its language's: the analysis stage runs
  // once over every module's code), and the interface of syntax with no
  // module scope.
  void set_module_interface(syntax::ScopeId module_scope, std::shared_ptr<const Interface> iface) {
    module_interfaces_[module_scope] = std::move(iface);
  }
  void set_interface(std::shared_ptr<const Interface> iface) { interface_ = std::move(iface); }
  // An imported module's interfaces join its importer's, with its language's
  // scope: a template of its language's (introducing no module scope) is
  // language code wherever it expands.
  void merge_interfaces(const MacroExpander &other) {
    for (const auto &[s, i] : other.module_interfaces_) module_interfaces_.emplace(s, i);
    for (syntax::ScopeId s : other.language_scopes_) add_language_scope(s);
  }
  // A scope of a module's language (`Workbench::lang_scope_`).
  void add_language_scope(syntax::ScopeId s) {
    if (s != 0 && std::find(language_scopes_.begin(), language_scopes_.end(), s) ==
                      language_scopes_.end()) {
      language_scopes_.push_back(s);
    }
  }
  bool carries_language_scope(const syntax::SyntaxObj *id) const {
    for (syntax::ScopeId s : language_scopes_) {
      if (id->scopes.contains(s)) return true;
    }
    return false;
  }
  const Interface *interface_for(const syntax::SyntaxObj *id) const {
    for (const auto &[s, i] : module_interfaces_) {
      if (id->scopes.contains(s)) return i.get();
    }
    return interface_.get();
  }

  // Copies only the form macro for grammar production `symbol` from `other`.
  bool copy_form_macro_from(const MacroExpander &other, const std::string &symbol) {
    auto it = other.form_macros_.find(symbol);
    if (it == other.form_macros_.end()) return false;
    form_macros_[symbol] = it->second;
    return true;
  }

  // `top_env`, when given, holds the module's top-level definitions so far:
  // `root` (one top-level form) is expanded with them in scope, and a
  // definition `root` expands to is added to it.
  syntax::SyntaxObj *expand(syntax::SyntaxObj *root, const parse::DynamicGrammar &grammar,
                            syntax::ScopeAllocator &scopes,
                            const ifa_bridge::AnalysisAttrs *attrs = nullptr, int max_depth = 64,
                            bool run_hooks = true, bool run_module_begin = true,
                            parse::GrammarDef *active_gdef = nullptr,
                            syntax::BindingEnv<uint64_t> *top_env = nullptr) const;
  // Binds the name `stmt` defines (through pass-through wrappers) in `env`.
  static void bind_definition(const syntax::SyntaxObj *stmt, syntax::BindingEnv<uint64_t> &env);

  // Applies the module_begin interposition hook once at `root` (no-op if unset).
  syntax::SyntaxObj *apply_module_begin(syntax::SyntaxObj *root,
                                        const parse::DynamicGrammar &grammar,
                                        syntax::ScopeAllocator &scopes,
                                        const ifa_bridge::AnalysisAttrs *attrs = nullptr,
                                        parse::GrammarDef *active_gdef = nullptr) const;

  // Expands only head macros on `node` until a non-macro head is reached (does not
  // recurse into children). Used by Seq partial expansion and head-first analysis-stage.
  syntax::SyntaxObj *expand_head(syntax::SyntaxObj *node, const parse::DynamicGrammar &grammar,
                                 syntax::ScopeAllocator &scopes,
                                 const ifa_bridge::AnalysisAttrs *attrs, int depth, int max_depth,
                                 parse::GrammarDef *active_gdef = nullptr,
                                 const syntax::BindingEnv<uint64_t> *lexical_env = nullptr) const;

  // Helper to extract call arguments from an `args` subtree.
  static std::vector<syntax::SyntaxObj *> collect_call_args(syntax::SyntaxObj *args_node);

  // FO-15: the scopes each expansion's unhygienic names start from, by its
  // introduction scope, with its macro's definition scope.
  struct UnhygienicSite {
    syntax::ScopeId def_scope = 0;
    syntax::ScopeSet scopes;
  };
  const UnhygienicSite *unhygienic_site(syntax::ScopeId intro) const {
    auto it = unhygienic_sites_.find(intro);
    return it == unhygienic_sites_.end() ? nullptr : &it->second;
  }
  void record_unhygienic_site(syntax::ScopeId intro, syntax::ScopeId def_scope,
                              const syntax::ScopeSet &scopes) const {
    unhygienic_sites_[intro] = UnhygienicSite{def_scope, scopes};
  }

  // Internal recursive entry point shared by MacroContext::local_expand.
  syntax::SyntaxObj *expand_node(syntax::SyntaxObj *node, const parse::DynamicGrammar &grammar,
                                 syntax::ScopeAllocator &scopes,
                                 const ifa_bridge::AnalysisAttrs *attrs, int depth, int max_depth,
                                 parse::GrammarDef *active_gdef,
                                 const syntax::BindingEnv<uint64_t> &lexical_env) const;

 private:
  syntax::SyntaxObj *apply_ident_hook(syntax::SyntaxObj *node, const parse::DynamicGrammar &grammar,
                                      syntax::ScopeAllocator &scopes, const ifa_bridge::AnalysisAttrs *attrs,
                                      parse::GrammarDef *active_gdef) const;
  syntax::SyntaxObj *apply_datum_and_app_hooks(syntax::SyntaxObj *node,
                                               const parse::DynamicGrammar &grammar,
                                               syntax::ScopeAllocator &scopes,
                                               const ifa_bridge::AnalysisAttrs *attrs,
                                               parse::GrammarDef *active_gdef) const;

  std::unordered_map<std::string, MacroFn> form_macros_;
  std::unordered_map<std::string, MacroFn> call_macros_;
  std::shared_ptr<const Interface> interface_;
  std::unordered_map<syntax::ScopeId, std::shared_ptr<const Interface>> module_interfaces_;
  std::vector<syntax::ScopeId> language_scopes_;
  const ifa_bridge::PrimRegistry *program_prims_ = nullptr;
  // Call macros visible only to identifiers carrying `scope`: an imported
  // module's unexported macros, reachable from its exported macros' templates
  // (whose identifiers carry the module's scope) but not from importer code.
  struct ScopedMacro {
    syntax::ScopeId scope;
    MacroFn fn;
  };
  std::unordered_map<std::string, std::vector<ScopedMacro>> scoped_call_macros_;
  MacroFn module_begin_hook_;
  MacroFn datum_hook_;
  MacroFn app_hook_;
  MacroFn field_hook_;
  MacroFn record_hook_;
  MacroFn ident_hook_;
  MacroFn lambda_hook_;
  UsingSyntaxFn using_syntax_handler_;
  int phase_ = 0;
  mutable std::unordered_map<syntax::ScopeId, UnhygienicSite> unhygienic_sites_;
};

}  // namespace langwb::macro
