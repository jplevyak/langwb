#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "ifa_bridge/attrs.h"
#include "ifa_bridge/bridge.h"
#include "ifa_bridge/prim_registry.h"
#include "macro/expander.h"
#include "parse/grammar_def.h"
#include "parse/parse.h"
#include "syntax/syntax.h"
#include "workbench/compilation.h"

namespace langwb {

struct EvalOptions {
  bool staged = true;
  bool dump_cst = false;
  bool dump_expanded = false;
  bool dump_attrs = false;
  FILE *diag_fp = stderr;
  std::string source_path;
  // Observes the evaluation's stages (Step 13 R2); null records nothing.
  CompileRecorder *recorder = nullptr;
};

struct EvalStats {
  int comptime_evals = 0;
  int analysis_unrolls = 0;
  int analysis_reflections = 0;
  int contour_clones = 0;
  int decls_applied = 0;
};

struct InspectResult {
  bool ok = false;
  syntax::SyntaxObj *expanded = nullptr;
  ifa_bridge::AnalysisAttrs attrs;
  std::vector<diag::Diagnostic> diagnostics;
  // The program's constructors, with where they are declared.
  std::vector<ifa_bridge::AdtVariant> variants;
  // The entry module's scope (0 for a single expression): the constructors
  // its own code can name are those `visible_to` it.
  syntax::ScopeId entry_scope = 0;
  // What the entry module's language provides (Step 15 M2), for hover.
  struct ProvidedName {
    std::string visible;
    std::string kind;    // "primitive", "macro", "constructor of T", ...
    std::string target;  // the language's (canonical) name
    std::string origin;  // where it is defined: a `.lang`'s name, "minilang" or "workbench"
  };
  std::string language;
  std::vector<ProvidedName> provided;
};

// Reusable workbench engine packaging an extensible DParser grammar,
// PrimRegistry, syntax-stage hygienic/comptime macros, IFA analysis-attribute
// extraction, analysis-stage attribute-driven macros, and LLVM LLJIT execution.
// Most of what an evaluation allocates stays live (a `#lang`'s grammar and
// macros, the trees of every stage), so from Boehm's small default heap it
// collects over and over, freeing little each time. Call before evaluating:
// it starts the heap at 128 MB (MLite evaluations ~1.4x faster for ~30 MB
// more resident memory; Step 13 M0). GC_INITIAL_HEAP_SIZE overrides.
void reserve_evaluation_heap();

class Workbench {
 public:
  Workbench();
  // Creates a bare Workbench with zero C++ grammar rules (only runtime prims
  // and Phase-1 Meta-ABI), intended to boot completely from `#lang prelude`.
  static Workbench create_bare();
  // Its stages point at its own registry (FO-17): built in place, never
  // copied or moved.
  Workbench(const Workbench &) = delete;
  Workbench(Workbench &&) = delete;

  parse::GrammarDef &grammar_def() { return grammar_def_; }
  parse::GrammarDef &decl_grammar() { return decl_grammar_; }
  ifa_bridge::PrimRegistry &prims() { return prims_; }
  macro::MacroExpander &syntax_macros() { return syntax_stage_; }
  macro::MacroExpander &analysis_macros() { return analysis_stage_; }
  const EvalStats &stats() const { return *stats_; }
  void reset_stats() { *stats_ = EvalStats{}; }

  // Registers a procedural macro written purely in the guest language (minilang)
  // that executes in-process via IFA + LLVM LLJIT using the Phase-1 Meta-ABI.
  void register_guest_syntax_macro(std::string name, std::string guest_src);
  void register_guest_analysis_macro(std::string name, std::string guest_src);
  void register_guest_syntax_form_macro(std::string symbol_name, std::string guest_src);
  void register_guest_analysis_form_macro(std::string symbol_name, std::string guest_src);

  // Registers a declarative analysis-stage static check (`check <target> => <expr>;`)
  // evaluated over IFA AnalysisAttrs; `<target>` matches a core form name
  // (`binop`, `app`, `field`, `record`, ...) or a called function name.
  void register_static_check(std::string target_name, std::string guest_src);

  // Registers a foreign C-backed primitive with an optional custom IFA transfer
  // function written purely in minilang (pre-compiled once to native LLJIT code).
  bool register_guest_prim(std::string name, std::string c_sym, std::string transfer_src = {});

  // Registers a Racket-style core interposition hook (`module_begin`, `datum`,
  // `app`, `field`, or `record`) written purely in minilang.
  bool register_guest_hook(std::string_view hook_kind, std::string guest_src);

  // Registers a declarative pattern-matching macro (`syntax_rule`), using
  // DParser non-terminals as optional syntax classes (`$x:expr`, `$id:ident`,
  // and trailing variadic `$xs:expr...`).
  bool register_syntax_rule(bool is_form, std::string name,
                            std::vector<std::pair<std::string, std::string>> pattern_slots,
                            std::string template_src, bool trailing_variadic = false);

  // Adds a shared Phase-1 helper binding (`for_syntax name => expr;`) visible
  // to all subsequent guest macros, hooks, and transfer functions.
  void add_for_syntax(std::string name, std::string expr_src);

  // Loads a `#lang <name>` language module file along `lang_search_paths_`
  // (supporting nested `#lang` inheritance) and applies all of its declarations.
  bool load_lang(std::string_view lang_name, int depth = 0);
  // Imports a Phase-1 syntax/macro module (`import_syntax "path";`) into this
  // workbench without resetting its interface or language identity.
  bool load_syntax_module(std::string_view spec, int depth = 0);
  // Step 15 M2: writes what programs in `lang_name` see (`--print-interface`):
  // each provided name, its kind and the language's name for it.
  bool print_interface(std::string_view lang_name, FILE *out);
  // This workbench's language's interface, one row per provided name.
  std::vector<InspectResult::ProvidedName> interface_rows() const;
  // Every name this workbench's language and the workbench define, and what
  // a program module started from it sees of each (the explorer's record).
  CompiledInterface interface_report() const;
  void add_lang_search_path(std::string dir) { lang_search_paths_.push_back(std::move(dir)); }

  // Applies a single top-level declaration (`grammar`, `macro`, `form_macro`,
  // `analysis_macro`, `analysis_form_macro`, `prim`, `hook`). If `decl_src`
  // has non-whitespace tokens after the declaration, does not mutate state,
  // sets `*out_has_trailing = true` (if non-null), and returns false.
  bool apply_decl(std::string_view decl_src, bool *out_has_trailing = nullptr);

  // Returns true if `src` starts with a top-level declaration keyword.
  static bool starts_with_decl(std::string_view src);
  // Whether a program of the loaded language may make the declaration `src`
  // starts with (its `allow declarations`, Step 15 §3).
  bool program_may_declare(std::string_view src) const;
  // If `src` begins with a `#lang <name>` header line, writes `<name>` to
  // *out_lang, advances `src` past the header line, and returns true.
  static bool extract_lang_header(std::string_view &src, std::string *out_lang);

  // Compiles (or fetches from cache) the current GrammarDef.
  std::shared_ptr<parse::DynamicGrammar> compiled_grammar();
  size_t grammar_cache_size() const { return cache_->size(); }

  // End-to-end: apply any leading in-language grammar/macro declarations on a
  // hermetic per-evaluation session, then parse -> syntax-stage (incl. comptime LLJIT)
  // -> IFA analyze -> analysis-stage (attr-driven) -> final IFA + LLVM LLJIT.
  bool eval_i64(std::string_view src, int64_t *out_result, const EvalOptions &opts = {},
                ifa_bridge::CompileInfo *out_info = nullptr);

  // General-value top-level evaluation supporting int64, string, record, and function results.
  bool eval_value(std::string_view src, ifa_bridge::EvalValue *out_value,
                  const EvalOptions &opts = {}, ifa_bridge::CompileInfo *out_info = nullptr);

  // AOT compiler driver: compiles `src` through the full staged pipeline and emits
  // either LLVM IR (`emit_llvm_only == true`) or a standalone native executable.
  bool build_aot(std::string_view src, const std::string &output_path,
                 bool emit_llvm_only = false, const EvalOptions &opts = {});

  // Runs parsing, syntax-stage expansion, and IFA analysis without JIT execution,
  // returning the expanded SyntaxObj tree, AnalysisAttrs (types/constants/fields/binders),
  // and any captured diagnostics (used by `langwb --lsp`).
  bool inspect_document(std::string_view src, InspectResult *out,
                        const std::string &source_path = "");

  // Utility: strips `# ...` line comments from source text.
  static std::string strip_comments(std::string_view src);

 private:
  struct BareTag {};
  explicit Workbench(BareTag);
  // Internal cloning ctor sharing the GrammarCache for hermetic per-file sessions.
  Workbench(const Workbench &parent, bool share_cache);

  void init_decl_grammar();
  void init_builtin_prims();
  void init_default_minilang();
  void init_using_syntax_hook();
  // What an identifier names, for `syntax_identifier_kind` (meta_abi.h).
  std::function<const char *(const syntax::SyntaxObj *, const syntax::BindingEnv<uint64_t> *)>
  identifier_kind_fn() const;
  std::shared_ptr<parse::DynamicGrammar> compiled_decl_grammar();
  bool parse_and_apply_decl_prefix(std::string_view src, size_t *out_consumed, int base_line = 1,
                                   int base_col = 0, bool require_full = false,
                                   bool *out_has_trailing = nullptr);
  bool apply_decl_cst(const parse::CstNode *decl_cst, syntax::SyntaxObj *body_stx = nullptr,
                      std::string_view raw_tmpl = {});
  // `body_stx` in the `for_syntax` helpers it names. `declared`: how many
  // helpers were declared when the body was (a macro, check or hook is
  // wrapped at its first use, FO-42): those, and any declared since under a
  // name none of them has (a redefinition after the body is not its).
  syntax::SyntaxObj *wrap_for_syntax_stx(syntax::SyntaxObj *body_stx,
                                         size_t declared = static_cast<size_t>(-1)) const;
  bool register_guest_hook_stx(std::string_view hook_kind, syntax::SyntaxObj *body_stx);
  // `sig` is a C signature, one letter per type (`i` int64, `f` float64,
  // `s` string): the parameters, `:`, the result (`"f:f"` for
  // `(float64) -> float64`). Empty: no signature (arguments as they are,
  // an int64 result).
  bool register_guest_prim_stx(std::string name, std::string c_sym,
                               syntax::SyntaxObj *transfer_stx, std::string sig = {},
                               bool pure = false);
  // `Program`: once, on the whole program, after the others passed.
  // `Output`: once, on the program as compiled (what analysis macros and
  // hooks wrote is in it), if a check asked (`analysis_check_output`).
  enum class CheckKind { Any, Core, Call, Program, Output };
  bool register_static_check_stx(std::string target_name, syntax::SyntaxObj *body_stx,
                                 CheckKind kind = CheckKind::Any, std::vector<std::string> ops = {});
  bool register_guest_macro_stx(macro::MacroExpander &target, bool is_form, bool is_analysis_stage,
                                std::string name, syntax::SyntaxObj *body_stx);
  bool eval_impl(std::string_view src, int64_t *out_i64, ifa_bridge::EvalValue *out_value,
                 const EvalOptions &opts, ifa_bridge::CompileInfo *out_info,
                 const std::string *aot_ll_path = nullptr, InspectResult *out_inspect = nullptr);
  // `eval_impl`'s work, with `compilation_` set.
  bool eval_program(std::string_view src, int64_t *out_i64, ifa_bridge::EvalValue *out_value,
                    const EvalOptions &opts, ifa_bridge::CompileInfo *out_info,
                    const std::string *aot_ll_path, InspectResult *out_inspect);
  bool eval_single_expr(std::string_view expr_src, int64_t *out_i64,
                        ifa_bridge::EvalValue *out_value, const EvalOptions &opts,
                        ifa_bridge::CompileInfo *out_info,
                        const std::string *aot_ll_path = nullptr,
                        InspectResult *out_inspect = nullptr, int line_offset = 0,
                        int col_offset = 0,
                        syntax::ScopeAllocator *scopes_in = nullptr,
                        syntax::ScopeId file_scope = 0);
  bool prepare_staged_syntax(syntax::SyntaxObj *stx0, const parse::DynamicGrammar &gram,
                             syntax::ScopeAllocator &scopes, const EvalOptions &opts,
                             syntax::SyntaxObj **out_final);
  // `param_binders`: the node ids of function parameters' binders (computed
  // from `node` when null); a `check call f` skips calls through them.
  bool run_program_checks(syntax::SyntaxObj *root, const parse::DynamicGrammar &gram,
                          syntax::ScopeAllocator &scopes, const ifa_bridge::AnalysisAttrs &attrs,
                          CheckKind kind = CheckKind::Program);
  bool run_static_checks(syntax::SyntaxObj *node, const parse::DynamicGrammar &gram,
                         syntax::ScopeAllocator &scopes, const ifa_bridge::AnalysisAttrs &attrs,
                         const std::unordered_set<uint64_t> *param_binders = nullptr);
  bool run_staged_and_jit(syntax::SyntaxObj *stx0, const parse::DynamicGrammar &gram,
                          syntax::ScopeAllocator &scopes, int64_t *out_i64,
                          ifa_bridge::EvalValue *out_value, const EvalOptions &opts,
                          ifa_bridge::CompileInfo *out_info,
                          const std::string *aot_ll_path = nullptr,
                          InspectResult *out_inspect = nullptr);
  syntax::SyntaxObj *expand_analysis_stage_contour_aware(syntax::SyntaxObj *node,
                                                 const parse::DynamicGrammar &gram,
                                                 syntax::ScopeAllocator &scopes,
                                                 const ifa_bridge::AnalysisAttrs &attrs,
                                                 bool allow_demand_reanalyze = false,
                                                 bool *out_did_reanalyze_split = nullptr);
  // Transient per-evaluation analysis/cloning state, scoped to one
  // `run_staged_and_jit` run via `ScopedEvalContext`.
  struct CloneCall {
    diag::SourceRange at;
    std::string in_copy;  // the split copy the call is in, if any
  };
 public:
  struct CheckedNodes {
    std::unordered_set<uint64_t> ids;
    std::unordered_set<std::string> places;
    static std::string place(const syntax::SyntaxObj *n);
    void add(const syntax::SyntaxObj *n);
    bool seen(const syntax::SyntaxObj *n) const;
    bool empty() const { return ids.empty(); }
  };

 private:
  struct EvalContext {
    // While set, the demand-driven split clones only these functions (their
    // lambdas' node ids), and groups their calls by constant arguments only,
    // not by record type: a check's demands are for constants, so it splits
    // only what can make one (Step 14 C3).
    const std::unordered_set<uint64_t> *split_only_lambdas = nullptr;
    // The calls each split copy was made for (by the copy's name), so an
    // error a check reports inside a copy can name them (Step 14 C3); and
    // the copy the checks are inside while they run.
    std::unordered_map<std::string, std::vector<CloneCall>> clone_call_sites;
    // Parameter modes as the analysis before the analysis hooks found them,
    // by definition node: what LSP hover and the record show, since a hook
    // may erase what made a mode (Own's `drop` keeps its argument).
    std::unordered_map<uint64_t, std::vector<ifa_bridge::ParamModeAttr>> pre_hook_param_modes;
    const std::vector<CloneCall> *checking_clone_calls = nullptr;
    // Checks on what analysis macros wrote: the nodes checks have already
    // seen (only nodes not among them, and made by a macro, are checked
    // again).
    const CheckedNodes *checked_nodes = nullptr;

    void clear() {
      split_only_lambdas = nullptr;
      clone_call_sites.clear();
      pre_hook_param_modes.clear();
      checking_clone_calls = nullptr;
      checked_nodes = nullptr;
    }
  };
  EvalContext eval_ctx_;

  // Tracks the Workbench actively expanding or checking a module/program so
  // macros, hooks, checks, and `comptime` cloned from a cached `#lang`
  // snapshot always inspect the active session instead of the stale snapshot.
  class ScopedEvalSession {
   public:
    explicit ScopedEvalSession(Workbench *wb) : prev_(s_active_) { s_active_ = wb; }
    ~ScopedEvalSession() { s_active_ = prev_; }
    ScopedEvalSession(const ScopedEvalSession &) = delete;
    ScopedEvalSession &operator=(const ScopedEvalSession &) = delete;
    static Workbench *current() { return s_active_; }

   private:
    Workbench *prev_;
    static inline thread_local Workbench *s_active_ = nullptr;
  };
  Workbench *active_session() const {
    return ScopedEvalSession::current() ? ScopedEvalSession::current()
                                        : const_cast<Workbench *>(this);
  }
  bool made_by_language_only(const syntax::SyntaxObj *n) const;
  bool is_language_macro_name(const std::string &name) const;
  void snapshot_builtin_macros();
  bool has_new_check_target(const syntax::SyntaxObj *n, const CheckedNodes &seen) const;
  bool check_analysis_stage_output(syntax::SyntaxObj *final_stx, const parse::DynamicGrammar &gram,
                                   syntax::ScopeAllocator &scopes, const CheckedNodes &seen,
                                   const ifa_bridge::AnalysisAttrs *attrs);
  // Records a contour-cloning decision while recording (Step 13 M3).
  void note_clone_decision(CloneDecision d) const;
  bool recording_clones() const { return compilation_ && compilation_->recorder; }
  void register_guest_macro_impl(macro::MacroExpander &target, bool is_form, bool is_analysis_stage,
                                 std::string name, std::string guest_src);

  parse::GrammarDef grammar_def_;
  parse::GrammarDef decl_grammar_;
  std::shared_ptr<parse::GrammarCache> cache_;
  ifa_bridge::PrimRegistry prims_;
  macro::MacroExpander syntax_stage_;
  macro::MacroExpander analysis_stage_;
  std::shared_ptr<EvalStats> stats_;
  using StaticCheckFn = std::function<bool(syntax::SyntaxObj *, macro::MacroContext &)>;
  struct StaticCheckEntry {
    CheckKind kind = CheckKind::Any;
    StaticCheckFn fn;
    // Declared by a `#lang` module: a language's checks may target library
    // functions a given program never calls, so no unused-target warning.
    bool from_lang = false;
    // `check core binop '/' '%'`: only these operators' nodes (none: all).
    std::vector<std::string> ops;
    bool wants(const syntax::SyntaxObj *n) const;
  };

  struct GrammarOp {
    bool clear = false;
    std::string prod;
    std::string rhs;
    parse::CoreRuleMeta core;
    std::string reserve;  // non-empty: `reserve '<word>'` instead of a rule
  };
  // Macros registered while a `.lang` was being loaded, unwrapped. A module
  // started from a language snapshot re-registers them wrapped with its own
  // file scope, as loading the language into the module did before snapshots
  // (macro-built code then carries the module's scope, e.g. for its private
  // constructors).
  struct LangMacroReg {
    bool is_analysis_stage = false;
    bool is_form = false;
    std::string name;
    macro::MacroFn fn;
  };
  // A hook a `.lang` declares (`hook datum => …`), re-installed with each
  // module's fresh `lang_scope_` as the language's macros are.
  // A language's interface (Step 15 M2, `provide`): the names its programs
  // see, as `visible -> the name the .lang uses`. Not `restrict`ed: every
  // name is visible (a language without `provide`, and the root).
  struct LangInterface {
    std::string language;
    bool restrict = false;
    std::vector<std::pair<std::string, std::string>> provided;
    // Hidden from programs even when not `restrict`ed (unless provided):
    // minilang's library under a base without minilang (Step 15 M4, §6).
    std::set<std::string> withheld;
    // `allow declarations` (Step 15 M3): restricted to `allowed_decls`.
    bool restrict_decls = false;
    std::set<std::string> allowed_decls;
  };
  struct LangHookReg {
    std::string kind;
    macro::MacroFn fn;
  };
  struct SyntaxExtDelta {
    std::vector<GrammarOp> gram_ops;
    macro::MacroExpander syntax_stage_delta;
    // Declared outside any module (in a `.lang`, or at the top of a
    // workbench): its macros, unwrapped, for `using syntax` to register
    // wrapped with the using module's scope instead.
    bool unscoped = false;
    std::vector<LangMacroReg> macro_regs;
    // The extension's Workbench, which its guest macros capture.
    std::shared_ptr<Workbench> owner;
  };
  struct ImportedModule {
    syntax::ScopeId mod_scope = 0;
    bool in_progress = false;
    std::string path;
    // Ordered: imports create alias definitions (and node ids) in this
    // order, which must not depend on the standard library's hashing.
    std::set<std::string> exported_names;
    bool export_grammar = false;
    std::vector<GrammarOp> gram_ops;
    macro::MacroExpander syntax_stage_exports;
    std::unordered_map<std::string, SyntaxExtDelta> syntax_ext_exports;
    std::set<std::string> exported_def_names;
    // Exported names the module imported rather than defined (re-exports),
    // with the module that defines each: importing it both ways is not an
    // ambiguity.
    std::unordered_map<std::string, std::string> reexported_from;
    std::vector<ifa_bridge::AdtDef> adt_defs;
    // Constructors an importer of this module can name (FL-15): the
    // module's own exported ones and the imported ones it re-exports.
    std::unordered_set<std::string> exported_ctors;
    // The module's Workbench. Guest macros it declared capture it (`this`), and
    // copies of them run in the importer, so it must outlive the import.
    std::shared_ptr<Workbench> owner;
    // Its id in the evaluation's `Compilation`.
    int compiled_id = -1;
  };
  // `out_module_id`, when given, receives the module's `Compilation` id.
  bool import_module_file(std::string_view spec, const std::string &importer_dir,
                          syntax::ScopeAllocator &scopes, syntax::ScopeId importer_scope,
                          std::vector<syntax::SyntaxObj *> &out_stmts,
                          std::unordered_map<std::string, ImportedModule> &imported_cache,
                          std::vector<std::string> &import_stack,
                          std::unordered_map<std::string, std::string> &imported_val_sources,
                          int *out_module_id = nullptr);

  std::vector<std::string> lang_search_paths_;
  std::vector<std::pair<std::string, syntax::SyntaxObj *>> for_syntax_defs_;
  std::unordered_map<std::string, SyntaxExtDelta> syntax_exts_;
  std::unordered_map<std::string, std::vector<StaticCheckEntry>> static_checks_;
  // Macros a `#lang` module declared, and the workbench's own (C++) macros:
  // what a language's checks don't re-check (`made_by_language_only`).
  std::unordered_set<std::string> lang_macro_names_;
  std::unordered_set<std::string> builtin_macro_names_;
  std::unordered_set<std::string> lang_prim_names_;  // primitives a `#lang` module declared
  std::vector<GrammarOp> *recording_gram_ops_ = nullptr;
  bool in_syntax_ext_ = false;
  std::vector<LangMacroReg> *recording_ext_macros_ = nullptr;
  // While a `syntax_ext` body is applied: its syntax macros and hooks, which are
  // also registered on `syntax_stage_` (kept whole so their Phase-1 bodies can use the
  // outer macros), go here too and become `SyntaxExtDelta::syntax_stage_delta`.
  macro::MacroExpander *recording_ext_syntax_stage_ = nullptr;
  // Nesting depth of `load_lang` calls currently applying declarations.
  int loading_lang_depth_ = 0;
  // Source position where the declaration being applied starts (its CST's
  // positions are relative to it).
  int decl_base_line_ = 1;
  int decl_base_col_ = 0;
  // The source range of a node of the declaration being applied.
  diag::SourceRange decl_range(const parse::CstNode *n) const {
    if (!n) return {};
    int line = decl_base_line_ - 1 + n->line;
    int col = (n->line == 1) ? decl_base_col_ + n->col : n->col;
    return diag::SourceRange{cur_file_, line, col};
  }
  // Scope of the file whose declarations are being applied (the evaluated
  // program's or an imported module's `mod_scope`). Syntax macros declared
  // while it is set are wrapped with it, so their templates resolve to that
  // file's top-level `def`s. 0 (e.g. while loading a `.lang`) means no wrapping.
  syntax::ScopeId decl_scope_ = 0;
  // The definition-site scope of this module's language: its macros (and a
  // `.lang` `syntax_ext`'s) are wrapped with it, not with `decl_scope_`, so
  // their templates' free identifiers cannot be captured by the module's
  // top-level definitions (they fall back to the workbench's primitives),
  // while constructors visible in the module are visible to it too (the
  // nodes `case` builds name the user's constructors). 0 outside a module.
  syntax::ScopeId lang_scope_ = 0;
  // Call macros declared while `decl_scope_` is set (this file's own), so an
  // import can make the unexported ones visible to the module's exported macros.
  std::vector<std::string> declared_call_macros_;
  // Display name of the imported module whose source is being processed (null
  // for the evaluated program); prefixes declaration diagnostics.
  const char *cur_file_ = nullptr;
  // The evaluation in progress (set by `eval_impl` on the workbenches it
  // uses: the session's and each imported module's); null otherwise.
  Compilation *compilation_ = nullptr;
  // The module whose declarations this workbench is applying (a `.lang`, an
  // imported module or the entry: its path), so the code they compile is
  // attributed to it (analysis_run.module_id); unset outside one.
  std::optional<std::string> defining_module_;
  std::set<std::string> module_exports_;
  bool module_export_grammar_ = false;
  // The workbench this one was (transitively) cloned from before any `#lang`
  // was loaded: an imported module with its own `#lang` header starts from it
  // instead of from the importer, whose language is already loaded. Null for
  // a root workbench (which is its own base). Only valid while that root is
  // alive, i.e. during the evaluation that created this clone.
  const Workbench *lang_base_ = nullptr;
  // Owns the pre-`#lang` snapshot taken when `load_lang` is applied directly
  // to a root workbench (`--repl`, embedders), which is then mutated in place;
  // `lang_base_` points into it. Clones share it.
  std::shared_ptr<const Workbench> own_lang_base_;
  // Per-process cache of `#lang` languages loaded onto this (pre-`#lang` base)
  // workbench, keyed by the resolved `.lang` path: the main program and every
  // `#lang` module start from a clone of the same loaded snapshot, so a
  // language (and its lazily JIT-compiled Phase-1 code) is loaded once per
  // process instead of once per module.
  mutable std::unordered_map<std::string, std::shared_ptr<Workbench>> lang_snapshots_;
  std::vector<LangMacroReg> lang_macro_regs_;
  std::vector<LangHookReg> lang_hook_regs_;
  LangInterface iface_;
  // While a `.lang` loads: its parent's interface (for `provide inherited`)
  // and whether it declared `provide` yet (the first one starts its own).
  std::optional<LangInterface> frame_parent_iface_;
  bool frame_has_provide_ = false;
  bool frame_has_allow_ = false;
  bool apply_allow(const parse::CstNode *d);
  void build_decl_grammar(parse::GrammarDef &g, const std::set<std::string> *allowed);
  // The declaration grammar of a program module whose language restricts
  // declarations (built when it starts).
  parse::GrammarDef program_decl_grammar_;
  bool restrict_program_decls_ = false;
 public:
  void note_disallowed_declaration(std::string_view rest, diag::SourceRange at);
  std::string declaration_kind(std::string_view rest) const;
  std::unordered_set<std::string> defined_names() const;
 private:
  // What `name` is ("primitive", "macro", "constructor of T", …).
  std::string name_kind(const std::string &name) const;
  // Where `name` is defined: its `.lang`'s path, "minilang", or "" (the workbench).
  std::string name_origin(const std::string &name) const;
  // The syntax extensions the module's language defined when it started:
  // under an explicit interface, the program may use only provided ones.
  std::unordered_set<std::string> language_syntax_exts_;
  bool apply_provide(const parse::CstNode *d);
  void install_module_view();
  // A name the program declared or imported (`syntax_rule head`, `prim
  // head`, `syntax_ext power`, an imported macro): its own, so no longer
  // hidden or mapped by its language's interface (Step 15 Principle 1).
  void claim_program_name(const std::string &name);
  // Installs `fn` as the hook `kind` (`datum`, `app`, `field`, `record` or
  // `module_begin`) on the syntax stage, or on the analysis stage for an `analysis_` kind; false
  // for an unknown kind.
  bool set_hook(std::string_view kind, macro::MacroFn fn);
  // Registers `fn` wrapped with `def_scope` (by default `decl_scope_`).
  void register_scoped_macro(macro::MacroExpander &target, bool is_form, std::string name,
                             macro::MacroFn fn, std::optional<syntax::ScopeId> def_scope = {});
  // Re-registers `lang_macro_regs_` and `lang_hook_regs_` wrapped with a
  // fresh `lang_scope_` (a module started from a workbench with a loaded
  // language).
  void rescope_lang_macros(syntax::ScopeAllocator &scopes);
  // The scope a module's constructors are visible in, plus its language's
  // scope when `scope` is this module's (see `lang_scope_`).
  std::vector<uint32_t> module_visibility(syntax::ScopeId scope) const;
  // `out_module_id`, during an evaluation: the language's module in its
  // `Compilation` (recorded as `cached` when the snapshot already existed).
  std::shared_ptr<Workbench> lang_snapshot(std::string_view lang_name,
                                           const std::vector<std::string> &search_paths,
                                           int *out_module_id = nullptr) const;
  // Applies one declaration as `parse_and_apply_decl_prefix` does; with
  // `changes`, also returns the grammar changes it made.
  bool apply_decl_form(std::string_view src, size_t *out_consumed, int line, int col,
                       std::vector<CompiledForm::GrammarChange> *changes);
  // Set by `load_lang` while recording: the loaded language's module id.
  int lang_module_id_ = -1;
  // The canonical paths of the `.lang` files applied to this workbench
  // (with their `#lang` parents): `load_lang` applies each one once, so
  // `using syntax x` in an MLite module, where x.lang is `#lang mlite`,
  // adds only x's own declarations.
  std::unordered_set<std::string> loaded_langs_;
  // Canonical paths already loaded via `import_syntax` (diamond-safe).
  std::unordered_set<std::string> imported_syntax_files_;
  // The same paths in the order they finished loading: the last is the
  // language the workbench's modules are written in.
  std::vector<std::string> loaded_lang_order_;
  // In an imported module's workbench: the program's (whose analysis stage,
  // checks and primitives are the ones that run).
  const Workbench *entry_session_ = nullptr;
  // What of `mod_lang`'s analysis-stage declarations the program's session
  // lacks ("check 'x'", …): a module in that language can't be imported.
  std::vector<std::string> missing_analysis_decls(const Workbench &mod_lang) const;
  // Names the program declared or imported (in a module, or applied to this
  // workbench directly by `--repl` or an embedder's `apply_decl`): the
  // program's, not the language's.
  std::unordered_set<std::string> program_names_;
  // The `.lang` (canonical path) that last declared each name, for the
  // interface's "where it comes from" (`claim_program_name` while loading).
  std::unordered_map<std::string, std::string> name_origin_;
  // The view and macro interface `install_module_view` installed for this
  // module (null when its language hides nothing); `claim_program_name`
  // replaces them with copies without the claimed name.
  std::shared_ptr<const ifa_bridge::ModuleView> module_view_;
  std::shared_ptr<const macro::MacroExpander::Interface> module_macros_;
};

struct LspOptions {
  bool bare = false;  // workers use `Workbench::create_bare()`
};

// Runs the JSON-RPC 2.0 Language Server Protocol (LSP) loop over stdio. The
// server process never builds a Workbench: each document evaluation runs in
// a forked worker with a timeout (`LANGWB_LSP_TIMEOUT_MS`, default 10000).
int run_lsp_server(const LspOptions &opts);

}  // namespace langwb
