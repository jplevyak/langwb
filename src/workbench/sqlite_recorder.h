#pragma once

// Records an evaluation into a compilation record (Step 13 M2,
// docs/STEP13_EXPLORER.md §3): the neutral tables through `RecordDb`, and
// langwb's own: forms, syntax nodes of each stage and each expansion step,
// scopes, expansion steps and Tier-2 `Amb` resolution.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "explore/record_db.h"
#include "workbench/compilation.h"

namespace langwb {

class SqliteRecorder : public CompileRecorder, public syntax::ExpansionObserver {
 public:
  // `db` has been `create`d; the caller `finish`es it after the evaluation.
  SqliteRecorder(explore::RecordDb &db, std::string argv);

  void compilation_begin(const Compilation &) override;
  void module_begin(const Compilation &, int id) override;
  void module_interface(const Compilation &, int id, const CompiledInterface &iface) override;
  void form(const Compilation &, int id, const CompiledForm &f) override;
  void module_end(const Compilation &, int id) override;
  void diagnostic(const Compilation &, const diag::Diagnostic &d) override;
  void syntax_stage_program(const Compilation &) override;
  void final_program(const Compilation &) override;
  void compilation_end(const Compilation &) override;
  syntax::ExpansionObserver *expansion_observer() override { return this; }
  void analysis_run(const Compilation &, int id, const ifa_bridge::AnalysisRun &run) override;
  void analysis_attrs(const Compilation &, int id, const ifa_bridge::AnalysisAttrs &attrs) override;
  void clone_decision(const Compilation &, const CloneDecision &d) override;
  void amb_probe(const Compilation &, uint64_t amb_syntax_id, size_t alt, const char *outcome,
                 const std::string &reason, int run) override;

  void scope_allocated(syntax::ScopeId id, syntax::ScopeKind kind) override;
  uint32_t step_begin(int phase, const char *kind, std::string_view name,
                      const syntax::SyntaxObj *call, syntax::ScopeId intro) override;
  void step_def_scope(syntax::ScopeId def_scope) override;
  void step_end(uint32_t step, Outcome outcome, syntax::SyntaxObj *result) override;
  void amb_alternative(const syntax::SyntaxObj *amb, size_t alt, const char *outcome,
                       const char *reason = "") override;

 private:
  // Writes the tree as `node` rows of `stage` and returns its root's occ_id.
  int64_t insert_tree(const char *stage, int64_t step_id, int64_t module_id,
                      const syntax::SyntaxObj *root);
  int64_t insert_node(const char *stage, int64_t step_id, int64_t module_id,
                      const syntax::SyntaxObj *n, int64_t parent, int child_index);
  void write_cache_keys(const Compilation &c);
  int64_t current_module() const { return modules_.empty() ? -1 : modules_.back(); }

  explore::RecordDb &db_;
  std::string argv_;
  explore::RecordDb::Stmt form_, grammar_, choice_, node_, node_scope_, step_, amb_;
  explore::RecordDb::Stmt run_, pass_, attr_, param_mode_, effect_, clone_, probe_;
  int64_t next_clone_ = 1;
  int64_t next_occ_ = 1;
  std::vector<int64_t> modules_;  // modules being read, innermost last
  // Each distinct interface recorded (by its contents) and its id.
  std::unordered_map<std::string, int64_t> interfaces_;

  struct Step {
    int phase = 0;
    std::string kind, name;
    int64_t before_occ = -1;
    syntax::ScopeId intro = 0, def_scope = 0;
    int64_t parent = -1;
    int64_t module = -1;
    std::unordered_set<uint64_t> call_ids;  // node ids in the call: not introduced by it
  };
  std::vector<Step> steps_;            // [id - 1]
  std::vector<uint32_t> open_steps_;   // running steps, innermost last
  struct Scope {
    syntax::ScopeKind kind;
    int64_t step;
  };
  std::unordered_map<syntax::ScopeId, Scope> scopes_;
  std::vector<syntax::ScopeId> scope_order_;
};

}  // namespace langwb
