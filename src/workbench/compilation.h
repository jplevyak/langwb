#pragma once

// One evaluation's products, and a recorder that observes them as they are
// made (Step 13 R1 and R2, docs/STEP13_EXPLORER.md).
//
// A `Compilation` lives for one `Workbench::eval_impl` call. It owns what the
// pipeline produces: the modules it read, each module's top-level forms (and,
// while recording, their CSTs and source text), the program after the syntax stage,
// and the program after the analysis stage. Analysis runs, analysis-stage rewrites and clone
// decisions join it in M3.
//
// A `CompileRecorder` is optional (`EvalOptions::recorder`, null by default).
// Its hooks are called at stage boundaries; with none set the only cost is a
// pointer check, and with one set no result changes (tests/golden.sh checks
// both).

#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

#include "diag/diagnostic.h"
#include "ifa_bridge/attrs.h"
#include "ifa_bridge/bridge.h"
#include "parse/parse.h"
#include "syntax/syntax.h"

namespace langwb {

class CompileRecorder;

// One top-level form of a module, in source order.
struct CompiledForm {
  // Lang: the module's `#lang` (a `.lang`'s parent language), `imported`
  // being the language's module.
  enum class Kind { Import, Decl, Stmt, Expr, Lang };
  Kind kind = Kind::Stmt;
  int line = 0;  // where the form starts (1-based line, 0-based column)
  int col = 0;
  // While recording only: the form's text and (for Stmt / Expr) its CST and
  // the syntax built from it, before the syntax stage.
  std::string text;
  const parse::CstNode *cst = nullptr;
  syntax::SyntaxObj *parsed = nullptr;
  // Stmt / Expr: the form after the syntax stage (Expr: also the module_begin hook).
  syntax::SyntaxObj *syntax_stage = nullptr;
  // Import / Lang: the imported module's id.
  int imported = -1;
  // Decl, while recording: the grammar changes it made.
  struct GrammarChange {
    std::string op;  // "add", "clear" or "reserve"
    std::string production;
    std::string rhs;  // "add": the rule; "reserve": the word
  };
  std::vector<GrammarChange> grammar;
  // Stmt / Expr, while recording: the parser's own disambiguation decisions
  // (Tier 1), in the module's coordinates.
  std::vector<parse::ParseChoice> choices;
};

struct CompiledModule {
  int id = 0;
  std::string path;    // the module's file; for the entry, `EvalOptions::source_path`
  std::string lang;    // its `#lang`, or empty
  std::string source;  // while recording only
  syntax::ScopeId scope = 0;
  // A `.lang` this process had already loaded (a cached snapshot): its
  // source and declarations were recorded by the evaluation that read it.
  bool cached = false;
  std::vector<CompiledForm, parse::GcAlloc<CompiledForm>> forms;
  bool ok = false;
};

// One IFA run of the evaluation (Step 13 R5), in order.
struct CompiledRun {
  int id = 0;
  std::string purpose;
  bool ok = false;
  int passes = 0;
  double ms = 0;
  bool pass_limit_hit = false;
  // The module that defined what this run compiled (a macro's, hook's,
  // check's or transfer function's), or -1 for a whole-program run.
  int module_id = -1;
};

// An analysis-stage contour-cloning decision (contour_clone.cc): a function some
// analysis gave several call sites or contours, and what was done with it.
struct CloneDecision {
  std::string strategy;  // value-split-{let,record,def} or contour-{let,record,def}
  std::string function;
  int call_sites = 0;
  int groups = 0;          // distinct constant tuples, or distinct expansions of its contours
  int redirected = 0;      // call sites sent to a clone
  bool cloned = false;
  std::string reason;      // why not, when not cloned
  std::vector<std::string> keys;  // the value-split tuples ("C:3;D;")
  std::vector<std::string> clone_names;
  int run = -1;            // the analysis run whose attributes it used
};

// What a program module's language lets it name and declare (Step 15 §9.1,
// the explorer's interface view): every name the language and the workbench
// define when the module starts, and what the module's code calls it.
struct CompiledInterface {
  std::string language;  // the `.lang`'s name; empty for the workbench's own
  bool restrict = false;  // an explicit interface (`provide`)
  bool restrict_decls = false;  // `allow declarations`
  std::vector<std::string> allowed_decls;
  struct Name {
    std::string name;       // the language's name for it (a `provide` target)
    std::string visible;    // what the module's code writes; empty: hidden from it
    std::string canonical;  // the registered primitive it stands for, if another
    std::string kind;       // "primitive", "macro", "constructor of T", …
    std::string phase;      // a primitive's: "run time", "syntax", "analysis", "transfer"
    std::string origin;     // the defining `.lang`'s path, "minilang", or "" (the workbench)
  };
  std::vector<Name> names;  // sorted by visible name, then hidden ones by name
};

struct Compilation {
  CompileRecorder *recorder = nullptr;
  bool recording() const { return recorder != nullptr; }

  // [0] is the entry module, then imports in the order they were first read.
  std::vector<CompiledModule, parse::GcAlloc<CompiledModule>> modules;
  syntax::ScopeId entry_scope = 0;
  syntax::SyntaxObj *syntax_stage_program = nullptr;
  syntax::SyntaxObj *final_program = nullptr;
  bool ok = false;
  std::vector<CompiledRun> runs;
  // While recording: the parser's decisions inside `using syntax` bodies,
  // which are parsed while their form expands, until the form is recorded.
  std::vector<parse::ParseChoice> pending_choices;
  // Moves `pending_choices` onto `f` (after its own parse's decisions).
  void attach_pending_choices(CompiledForm &f) {
    for (parse::ParseChoice &c : pending_choices) f.choices.push_back(std::move(c));
    pending_choices.clear();
  }
  // The run whose attributes the analysis stage is expanding with (the latest `syntax_stage`
  // or `clone-round`), for clone decisions.
  int attrs_run = -1;
  int last_run() const { return runs.empty() ? -1 : runs.back().id; }

  int add_module(std::string path, std::string lang, syntax::ScopeId scope);
  CompiledModule &module(int id) { return modules[static_cast<size_t>(id)]; }
  const CompiledModule &module(int id) const { return modules[static_cast<size_t>(id)]; }
  // Appends a form to module `id`; `text` and `cst` are kept only while recording.
  CompiledForm &add_form(int id, CompiledForm::Kind kind, int line, int col,
                         std::string_view text = {}, const parse::CstNode *cst = nullptr,
                         syntax::SyntaxObj *parsed = nullptr);
  // The observer to attach to the evaluation's scope allocator, if any.
  syntax::ExpansionObserver *expansion_observer() const;
};

// Observes a compilation. Every hook has an empty default.
class CompileRecorder {
 public:
  virtual ~CompileRecorder() = default;
  virtual void compilation_begin(const Compilation &) {}
  // Module `id` starts being read (the entry first, then each import).
  virtual void module_begin(const Compilation &, int /*id*/) {}
  // Program module `id`'s language interface, once its language is installed.
  virtual void module_interface(const Compilation &, int /*id*/, const CompiledInterface &) {}
  // A form of module `id` is complete: parsed, applied (a declaration),
  // imported, or expanded by the syntax stage.
  virtual void form(const Compilation &, int /*id*/, const CompiledForm &) {}
  virtual void module_end(const Compilation &, int /*id*/) {}
  virtual void diagnostic(const Compilation &, const diag::Diagnostic &) {}
  // The whole program after the syntax stage (imports and module_begin applied).
  virtual void syntax_stage_program(const Compilation &) {}
  // The program after the analysis stage and contour cloning, as it is analyzed and run.
  virtual void final_program(const Compilation &) {}
  virtual void compilation_end(const Compilation &) {}
  // An IFA run ended (`run` is `c.runs[id]`; `data` carries IFA's explorer
  // data and the generated code).
  virtual void analysis_run(const Compilation &, int /*id*/, const ifa_bridge::AnalysisRun &) {}
  // The attributes run `id` produced for the syntax it analyzed.
  virtual void analysis_attrs(const Compilation &, int /*id*/, const ifa_bridge::AnalysisAttrs &) {}
  virtual void clone_decision(const Compilation &, const CloneDecision &) {}
  // Tier 3 of GLR disambiguation: an alternative of `Amb` node `amb_syntax_id`
  // probed with IFA (run `run`, or -1 when it was resolved through a nested
  // `Amb`): "valid" or "invalid" (`reason`: the probe's first error).
  virtual void amb_probe(const Compilation &, uint64_t /*amb_syntax_id*/, size_t /*alt*/,
                         const char * /*outcome*/, const std::string & /*reason*/, int /*run*/) {}
  // Attached to the evaluation's scope allocator, it sees each scope and
  // macro step (R3). Null: steps are not recorded.
  virtual syntax::ExpansionObserver *expansion_observer() { return nullptr; }
};

// Passes each diagnostic to the recorder, then on to the sink that was
// current when it was installed.
class RecordingSink : public diag::Sink {
 public:
  explicit RecordingSink(const Compilation &comp);
  ~RecordingSink() override;
  void emit(diag::Diagnostic d) override;

 private:
  const Compilation &comp_;
  diag::Sink *outer_;  // before `scoped_`, which makes this sink current
  diag::ScopedSink scoped_;
};

// Writes one line per hook to `fp`: a readable trace for tests
// (LANGWB_RECORD_TRACE=<file>, see tests/golden.sh).
class TraceRecorder : public CompileRecorder {
 public:
  explicit TraceRecorder(FILE *fp) : fp_(fp) {}
  void compilation_begin(const Compilation &) override;
  void module_begin(const Compilation &, int id) override;
  void form(const Compilation &, int id, const CompiledForm &f) override;
  void module_end(const Compilation &, int id) override;
  void diagnostic(const Compilation &, const diag::Diagnostic &d) override;
  void syntax_stage_program(const Compilation &) override;
  void final_program(const Compilation &) override;
  void compilation_end(const Compilation &) override;
  void analysis_run(const Compilation &, int id, const ifa_bridge::AnalysisRun &run) override;
  void clone_decision(const Compilation &, const CloneDecision &d) override;
  void amb_probe(const Compilation &, uint64_t amb_syntax_id, size_t alt, const char *outcome,
                 const std::string &reason, int run) override;

 private:
  FILE *fp_;
};

}  // namespace langwb
