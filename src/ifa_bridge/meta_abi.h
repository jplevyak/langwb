#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "diag/diagnostic.h"
#include "ifa_bridge/prim_registry.h"
#include "macro/expander.h"
#include "parse/grammar_def.h"
#include "parse/parse.h"
#include "syntax/syntax.h"

namespace langwb::ifa_bridge {

// Active Phase-1 metaprogramming session bridging in-process LLJIT-compiled
// guest code to host SyntaxObj, MacroContext, AnalysisAttrs, and GrammarDef.
// What an identifier names where it occurs, for `syntax_identifier_kind`:
// "bound" (a lexical binding: a parameter, a `let`, a definition), "macro",
// "primitive", or "" (nothing). The workbench supplies it: it knows both
// stages' macros and the primitives.
using IdentifierKindFn = std::function<const char *(const syntax::SyntaxObj *id,
                                                    const syntax::BindingEnv<uint64_t> *env)>;

struct MetaSession {
  syntax::SyntaxObj *call_site = nullptr;
  macro::MacroContext *macro_ctx = nullptr;
  parse::GrammarDef *grammar_def = nullptr;
  // GC-allocated handle table (index 0 = null, 1..N = live SyntaxObj handles).
  std::vector<syntax::SyntaxObj *, parse::GcAlloc<syntax::SyntaxObj *>> handles;
  // Hygiene map for helper non-terminals introduced via `grammar_add_rule` in this macro call.
  std::unordered_map<std::string, std::string> hygienic_nterms;
  // Set by `stx_error(node, msg)` to abort expansion or static checking cleanly.
  bool had_error = false;
  // Step 18: notes `syntax_note` queued for the next error this session
  // reports (`syntax_error`, `syntax_error_note`), after its own note.
  std::vector<diag::Diagnostic> pending_notes;
  // Running a syntax macro or hook, which has no analysis results: an
  // `attr_*` call (through a `for_syntax` helper, which may use them) is an
  // error rather than a silent 0.
  bool syntax_stage = false;
  IdentifierKindFn identifier_kind;

  MetaSession(syntax::SyntaxObj *call, macro::MacroContext *ctx, parse::GrammarDef *gdef = nullptr);
  int64_t intern(syntax::SyntaxObj *stx);
  syntax::SyntaxObj *lookup(int64_t handle) const;
};

// RAII guard installing a MetaSession as the active Phase-1 session (supports nesting).
// A compilation's compile-time store (`compile_time_set`/`_get`).
struct ScopedCompileTimeStore {
  ScopedCompileTimeStore();
  ~ScopedCompileTimeStore();
  ScopedCompileTimeStore(const ScopedCompileTimeStore &) = delete;
  ScopedCompileTimeStore &operator=(const ScopedCompileTimeStore &) = delete;
};

// A macro, hook or check failed as it ran (`head` of an empty list, a `match`
// no arm takes): an error where it is used.
void report_compile_time_failure(const char *msg);

// Whether this compilation asked `analysis_separate_contents(type)`: the
// objects that may hold a `type` are kept apart by what they hold.
bool separate_contents(const std::string &type);

// Drains any module-level helper definitions emitted during the current
// analysis round or hook pass via `analysis_emit_definition(key, def_stx)`.
std::vector<syntax::SyntaxObj *> take_pending_emitted_definitions();

class ScopedMetaSession {
 public:
  explicit ScopedMetaSession(MetaSession *session);
  ~ScopedMetaSession();

  ScopedMetaSession(const ScopedMetaSession &) = delete;
  ScopedMetaSession &operator=(const ScopedMetaSession &) = delete;

 private:
  MetaSession *prev_ = nullptr;
};

// Active IFA transfer-function session bridging a pre-compiled LLJIT guest
// transfer function to the current (PNode*, EntrySet*) inside FA::analyze.
struct TransferSession {
  PNode *pn = nullptr;
  EntrySet *es = nullptr;
};

class ScopedTransferSession {
 public:
  explicit ScopedTransferSession(TransferSession *session);
  ~ScopedTransferSession();

  ScopedTransferSession(const ScopedTransferSession &) = delete;
  ScopedTransferSession &operator=(const ScopedTransferSession &) = delete;

 private:
  TransferSession *prev_ = nullptr;
};

// Registers all Phase-1 `_CG_wb_*` and `_CG_fa_*` host primitives into `reg`.
void register_meta_abi_prims(PrimRegistry &reg);

}  // namespace langwb::ifa_bridge
