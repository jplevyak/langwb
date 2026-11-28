#pragma once

// One evaluation's products, and a recorder that observes them as they are
// made (Step 13 R1 and R2, docs/STEP13_EXPLORER.md).
//
// A `Compilation` lives for one `Workbench::eval_impl` call. It owns what the
// pipeline produces: the modules it read, each module's top-level forms (and,
// while recording, their CSTs and source text), the program after Stage 0,
// and the program after Stage 1. Analysis runs, Stage-1 rewrites and clone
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
  // the syntax built from it, before Stage 0.
  std::string text;
  const parse::CstNode *cst = nullptr;
  syntax::SyntaxObj *parsed = nullptr;
  // Stmt / Expr: the form after Stage 0 (Expr: also the module_begin hook).
  syntax::SyntaxObj *stage0 = nullptr;
  // Import / Lang: the imported module's id.
  int imported = -1;
  // Decl, while recording: the grammar changes it made.
  struct GrammarChange {
    std::string op;  // "add", "clear" or "reserve"
    std::string production;
    std::string rhs;  // "add": the rule; "reserve": the word
  };
  std::vector<GrammarChange> grammar;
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

struct Compilation {
  CompileRecorder *recorder = nullptr;
  bool recording() const { return recorder != nullptr; }

  // [0] is the entry module, then imports in the order they were first read.
  std::vector<CompiledModule, parse::GcAlloc<CompiledModule>> modules;
  syntax::ScopeId entry_scope = 0;
  syntax::SyntaxObj *stage0_program = nullptr;
  syntax::SyntaxObj *final_program = nullptr;
  bool ok = false;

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
  // A form of module `id` is complete: parsed, applied (a declaration),
  // imported, or expanded by Stage 0.
  virtual void form(const Compilation &, int /*id*/, const CompiledForm &) {}
  virtual void module_end(const Compilation &, int /*id*/) {}
  virtual void diagnostic(const Compilation &, const diag::Diagnostic &) {}
  // The whole program after Stage 0 (imports and module_begin applied).
  virtual void stage0_program(const Compilation &) {}
  // The program after Stage 1 and contour cloning, as it is analyzed and run.
  virtual void final_program(const Compilation &) {}
  virtual void compilation_end(const Compilation &) {}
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
  void stage0_program(const Compilation &) override;
  void final_program(const Compilation &) override;
  void compilation_end(const Compilation &) override;

 private:
  FILE *fp_;
};

}  // namespace langwb
