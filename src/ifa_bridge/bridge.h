#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ifa.h"
#include "ifa_bridge/attrs.h"
#include "ifa_bridge/prim_registry.h"
#include "macro/expander.h"
#include "parse/parse.h"
#include "syntax/syntax.h"

struct LLVMJitModule;
namespace llvm {
class Value;
}

namespace langwb::ifa_bridge {

class WbSymbol : public IFASymbol {
 public:
  cchar *filename = "<input>";
  int line_no = 0;
  int col_no = 0;

  WbSymbol() = default;
  cchar *pathname() override { return filename; }
  int column() override { return col_no; }
  int line() override { return line_no; }
  int source_line() override { return line_no; }
  IFASymbol *copy() override;
};

class WbAST : public IFAAST {
 public:
  cchar *filename = "<input>";
  int line_no = 0;
  int col_no = 0;
  Sym *sym_ptr = nullptr;
  // The guest syntax node this IF1 location was lowered from (its located
  // descendant, as `filename` / `line_no` / `col_no` report).
  const syntax::SyntaxObj *node = nullptr;

  WbAST() = default;
  cchar *pathname() override { return filename; }
  int column() override { return col_no; }
  int line() override { return line_no; }
  int source_line() override { return line_no; }
  Sym *symbol() override { return sym_ptr; }
  IFAAST *copy_tree(ASTCopyContext *context) override;
  IFAAST *copy_node(ASTCopyContext *context) override;
};

// Internal names as the guest sees them (B2, B7), shared by diagnostics and
// LSP hover: `__wb_deffn_f_1` / `__wb_recfn_f_1` are `f` in text and
// `function 'f'` as a type; `__wb_fn_3` is `function`; `wb_list` is `list`.
std::string display_names_in(std::string text);
std::string display_type_name(const std::string &name);

class WbCallbacks : public IFACallbacks {
 public:
  // One per analysis (created before lowering).
  WbCallbacks();
  Sym *new_Sym(cchar *name) override;
  // Emits IFA's type violations as structured diagnostics in the guest
  // language's terms (IFA's own `show_violations` is turned off).
  void report_analysis_errors(Vec<ATypeViolation *> &type_violations) override;
  // `closure_is(v, id)` narrows `v` (FO-40).
  Var *narrowing_test(PNode *def, Sym **arg) override;
  bool narrowing_test_holds(Sym *arg, CreationSet *cs) override;
};

// Optional analysis facts captured before ifa_reset().
struct CompileInfo {
  bool has_inferred_const_i64 = false;
  int64_t inferred_const_i64 = 0;
};

// General runtime value returned by top-level evaluation.
struct EvalValue {
  enum class Kind { Int64, Bool, String, List, Record, Function, Other, Float64 };
  Kind kind = Kind::Int64;
  int64_t i64 = 0;
  double f64 = 0.0;
  bool b = false;
  bool stdout_dirty = false;
  std::string str;
  // The program's exit status when it ended on its own (exit(n), a trap)
  // or by a signal (128 + its number); 0 when it returned a value.
  int exit_status = 0;

  std::string to_string() const {
    if (kind == Kind::Int64) return std::to_string(i64);
    if (kind == Kind::Bool) return b ? "true" : "false";
    return str;
  }
};

// Returns the nominal IFA type symbol for immutable runtime lists (backed by i64).
Sym *wb_list_type_sym();

// Runs IFA whole-program flow analysis on `root`, snapshots inferred attributes
// for every lowered SyntaxObj::node_id into *out_attrs, and calls ifa_reset().
bool analyze_syntax(const langwb::syntax::SyntaxObj *root, PrimRegistry *prims,
                    AnalysisAttrs *out_attrs);

// Lowers a hygienic SyntaxObj expression tree to IF1, installs any
// frontend-registered primitives from `prims`, runs IFA analysis + optimization,
// emits LLVM IR, executes via LLJIT, writes the int64_t result to *out_result,
// and calls ifa_reset().
bool compile_and_jit_i64(const langwb::syntax::SyntaxObj *root, int64_t *out_result,
                         PrimRegistry *prims = nullptr, CompileInfo *out_info = nullptr);

// General-value top-level JIT execution supporting int64, string, record, and function results.
bool compile_and_jit_value(const langwb::syntax::SyntaxObj *root, EvalValue *out_value,
                           PrimRegistry *prims = nullptr, CompileInfo *out_info = nullptr);

// Emits optimized LLVM IR for `root` to `out_ll_path` for AOT native compilation.
// Step 21: whether the program compiled next tests its integers against the
// ranges the analysis gives them (`LANGWB_CHECK_RANGES=1`).
void set_range_probes(bool on);
// Step 19: whether the program compile_to_llvm_ir last wrote is of a
// language with no collector (`no collector;`): `langwb build` links the
// runtime without libgc then.
bool last_program_no_collector();
bool compile_to_llvm_ir(const langwb::syntax::SyntaxObj *root, const std::string &out_ll_path,
                        PrimRegistry *prims = nullptr);

// In-process (non-forking) LLJIT execution for Phase-1 guest macros and
// transfer functions that call `_CG_*` host Meta-ABI primitives directly.
bool compile_and_run_in_process_i64(const langwb::syntax::SyntaxObj *root, int64_t *out_result,
                                    PrimRegistry *prims = nullptr,
                                    CompileInfo *out_info = nullptr);

// Called, if set, with true as a meta module is about to be compiled (not loaded from
// the cache), and with false when it has been: the language server's time limit waits.
extern void (*on_meta_module_compile)(bool);

// Pre-compiles `root` through IFA + LLVM LLJIT into a persistent native handle
// (calling ifa_reset() before returning) so it can be invoked repeatedly inside
// FA::analyze without re-entering IFA.
std::shared_ptr<LLVMJitModule> compile_persistent_i64(const langwb::syntax::SyntaxObj *root,
                                                      PrimRegistry *prims = nullptr);
bool run_persistent_i64(const std::shared_ptr<LLVMJitModule> &mod, int64_t *out_result = nullptr);

// Convenience overload accepting a raw CstNode* directly.
bool compile_and_jit_i64(const langwb::parse::CstNode *root, int64_t *out_result,
                         PrimRegistry *prims = nullptr, CompileInfo *out_info = nullptr);

// Emits LLVM IR to print/format a value of IFA type `ty` through `_CG_wb_emit_*`.
// Used by both the top-level result printer (`wb_emit_val`) and `print`/`println`.
void emit_llvm_wb_value(Sym *ty, llvm::Value *v, bool quote_strings, int depth = 0);

// Full staged analysis-driven metaprogramming pipeline:
//   Syntax Macros -> IFA Analyze (extract AnalysisAttrs) ->
//   Analysis (Attribute-Driven) Macros -> Final IFA + LLVM LLJIT.
bool compile_staged_i64(langwb::syntax::SyntaxObj *root, const langwb::parse::DynamicGrammar &gram,
                        langwb::syntax::ScopeAllocator &scopes,
                        const langwb::macro::MacroExpander &syntax_macros,
                        const langwb::macro::MacroExpander &analysis_macros, PrimRegistry *prims,
                        int64_t *out_result, CompileInfo *out_info = nullptr);

// ---- Analysis runs (Step 13 R5) ---------------------------------------------
// Every ifa_analyze langwb makes is one run. Its purpose says who asked for
// it ("syntax_stage", "clone-round 1", "macro-jit pick", "comptime", "final", ...):
// the innermost ScopedAnalysisPurpose, or one derived from the entry point.
struct AnalysisPass {
  int pass = 0;
  bool summary_only = false;
  bool keyframe = false;
  std::string summary_json;
  std::string data_json;
};
struct AnalysisRun {
  std::string purpose;
  // The module that defined what was compiled (a macro's, hook's, check's or
  // transfer function's own module: its path); empty for a whole-program run.
  std::optional<std::string> defining_module;
  bool ok = false;
  int passes = 0;   // FA passes
  bool pass_limit_hit = false;  // FA stopped at its pass cap
  double ms = 0;    // ifa_analyze's time
  // While capturing only: IFA's explorer data for the run (document without
  // its passes, then the passes) and the code generated from it.
  bool captured = false;
  bool liveness_computed = true;
  std::string explorer_json;
  std::vector<AnalysisPass> explorer_passes;
  std::vector<std::string> codegen_lines;
};
class AnalysisRunObserver {
 public:
  virtual ~AnalysisRunObserver() = default;
  // Called as each run ends (before ifa_reset).
  virtual void analysis_run(AnalysisRun &&run) = 0;
};
// Installs `obs` for its lifetime (nests); `capture` also records IFA's
// explorer data and the generated code for each run.
class ScopedAnalysisRunObserver {
 public:
  ScopedAnalysisRunObserver(AnalysisRunObserver *obs, bool capture);
  ~ScopedAnalysisRunObserver();
  ScopedAnalysisRunObserver(const ScopedAnalysisRunObserver &) = delete;
  ScopedAnalysisRunObserver &operator=(const ScopedAnalysisRunObserver &) = delete;

 private:
  AnalysisRunObserver *prev_;
  bool prev_capture_;
};
// What is being lowered (Step 15 M0), which decides the compile-time API it
// may call (`PrimPhase`): program code (and `comptime(...)`), a syntax-stage
// macro or hook body, an analysis macro or check body, or a transfer body.
enum class LowerPhase : uint8_t { Program, SyntaxStage, AnalysisStage, Transfer };
class ScopedLowerPhase {
 public:
  explicit ScopedLowerPhase(LowerPhase phase);
  ~ScopedLowerPhase();
  ScopedLowerPhase(const ScopedLowerPhase &) = delete;
  ScopedLowerPhase &operator=(const ScopedLowerPhase &) = delete;

 private:
  LowerPhase prev_;
};

class ScopedAnalysisPurpose {
 public:
  explicit ScopedAnalysisPurpose(std::string purpose,
                                 std::optional<std::string> defining_module = std::nullopt);
  ~ScopedAnalysisPurpose();
  ScopedAnalysisPurpose(const ScopedAnalysisPurpose &) = delete;
  ScopedAnalysisPurpose &operator=(const ScopedAnalysisPurpose &) = delete;
};

}  // namespace langwb::ifa_bridge
