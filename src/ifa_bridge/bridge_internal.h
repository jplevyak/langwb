#pragma once

#include "ifa_bridge/bridge.h"
#include "ifa_bridge/meta_abi.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "codegen_common.h"
#include "fa_internal.h"
#include "llvm.h"
#include "llvm_internal.h"

namespace langwb::ifa_bridge {

using Env = syntax::BindingEnv<Sym *>;
using ResolveEnv = syntax::BindingEnv<const syntax::SyntaxObj *>;
using NodeSymMap = std::unordered_map<uint64_t, Sym *>;
using RecordFieldMap = std::unordered_map<std::string, std::vector<std::string>>;

struct ResolutionInfo {
  std::unordered_map<uint64_t, const syntax::SyntaxObj *> ref_to_binder;
  std::unordered_map<uint64_t, std::string> prim_calls;
  std::unordered_map<const syntax::SyntaxObj *, int> binder_depth;
  std::unordered_set<const syntax::SyntaxObj *> assigned_binders;
  std::unordered_set<const syntax::SyntaxObj *> shared_binders;  // boxed (below)
  std::unordered_set<const syntax::SyntaxObj *> def_fn_binders;
  // Binders of `const` binding forms (FL-10): assigning to them is an error.
  std::unordered_set<const syntax::SyntaxObj *> const_binders;
  // `for_syntax` helpers, wrapped around a `prim … transfer` body, that call
  // the syntax or analysis API (directly or through another helper): the
  // first such call's name. The transfer body may not call them.
  std::unordered_map<const syntax::SyntaxObj *, std::string> helper_api;

  bool is_boxed(const syntax::SyntaxObj *binder) const {
    return binder && shared_binders.count(binder);
  }
  size_t clock = 0;
  std::unordered_map<const syntax::SyntaxObj *, size_t> bound_at, assigned_at;
  std::unordered_set<const syntax::SyntaxObj *> captured;  // on the way here
  std::vector<const syntax::SyntaxObj *> captures;         // each, in order
  std::vector<bool> captured_first;                        // not captured before it

  void note_bound(const syntax::SyntaxObj *binder) { bound_at[binder] = ++clock; }
  void note_capture(const syntax::SyntaxObj *binder) {
    captured_first.push_back(captured.insert(binder).second);
    captures.push_back(binder);
  }
  void note_assign(const syntax::SyntaxObj *binder, bool in_closure) {
    assigned_binders.insert(binder);
    assigned_at[binder] = last_assign = ++clock;
    if (in_closure || captured.count(binder)) shared_binders.insert(binder);
  }
  struct Read {
    uint64_t node_id;
    const syntax::SyntaxObj *binder;
    size_t clock;
  };
  std::vector<Read> reads;
  std::unordered_set<uint64_t> copied_reads;
  size_t last_assign = 0;
  void note_read(const syntax::SyntaxObj *node, const syntax::SyntaxObj *binder) {
    reads.push_back({node->node_id, binder, ++clock});
  }
  struct Operands {
    ResolutionInfo &r;
    size_t reads = r.reads.size(), clock = r.clock;
    explicit Operands(ResolutionInfo &info) : r(info) {}
    ~Operands() {
      if (r.last_assign <= clock) return;
      for (size_t i = reads; i < r.reads.size(); ++i) {
        auto a = r.assigned_at.find(r.reads[i].binder);
        if (a != r.assigned_at.end() && a->second > r.reads[i].clock)
          r.copied_reads.insert(r.reads[i].node_id);
      }
    }
  };
  void share_captured(size_t start, size_t first, size_t last) {
    for (size_t i = first; i < last; ++i) {
      const syntax::SyntaxObj *b = captures[i];
      auto a = assigned_at.find(b);
      if (a == assigned_at.end() || a->second < start) continue;
      auto at = bound_at.find(b);
      if (at == bound_at.end() || at->second < start) shared_binders.insert(b);
    }
  }
};

struct FnLowerInfo {
  Sym *fn_sym = nullptr;
  std::vector<uint64_t> param_node_ids;
};

struct CallLowerInfo {
  uint64_t call_node_id = 0;
  std::vector<uint64_t> arg_node_ids;
};

using FnSymMap = std::unordered_map<uint64_t, FnLowerInfo>;
using CallSymMap = std::unordered_map<Sym *, CallLowerInfo>;

struct CapturedVar {
  std::string name;
  syntax::ScopeSet binder_scopes;
  Sym *outer_sym = nullptr;
};

struct LowerCtx {
  Sym *enclosing_fn = nullptr;
  NodeSymMap *node_syms = nullptr;
  RecordFieldMap *record_fields = nullptr;
  FnSymMap *fn_syms = nullptr;
  CallSymMap *call_syms = nullptr;
  const ResolutionInfo *resolved = nullptr;
  std::unordered_map<Sym *, std::vector<CapturedVar>> rec_self_caps;
  std::unordered_map<Sym *, size_t> fn_arity;
  std::unordered_set<Sym *> boxed_syms;
  const PrimRegistry *prims = nullptr;
  std::unordered_map<std::string, Sym *> adt_variant_syms;
  std::unordered_set<Sym *> adt_checked_scruts;
  int anon_counter = 0;
};

struct RangeOperator {
  const syntax::SyntaxObj *whole, *lhs, *rhs;
};

struct ValueRole {
  std::string desc;
  std::string expected;
};

struct UnwrittenWrite {
  PNode *pn = nullptr;
  EntrySet *es = nullptr;
};

struct EsEffect {
  PNode *read = nullptr, *write = nullptr;
  PNode *tagged = nullptr;
  std::set<std::string> fields;
};

enum ParamMode : int { PM_Read = 0, PM_Write = 1, PM_Keep = 2 };
struct ParamModeInfo {
  int mode = PM_Read;
  bool returns = false;
  bool returns_held = false;
  int returns_borrow = 0;
  std::string reason;
  int reason_rank = 0;
  const syntax::SyntaxObj *site = nullptr;
  bool owned = false;
  bool apart = false;
};

struct IntRange {
  int64_t lo = 1, hi = 0;  // empty when lo > hi: not reached
  bool nz = false;         // not zero, which an interval around 0 can't say
  bool empty() const { return lo > hi; }
  static IntRange full() { return {INT64_MIN, INT64_MAX, false}; }
  static IntRange of(int64_t a, int64_t b, bool nz = false) { return IntRange{a, b, nz}.norm(); }
  IntRange norm() const {
    IntRange r = *this;
    if (r.lo > 0 || r.hi < 0) r.nz = true;
    if (r.nz && r.lo == 0) r.lo = 1;
    if (r.nz && r.hi == 0) r.hi = -1;
    if (r.lo > r.hi) return IntRange{};
    return r;
  }
  bool operator==(const IntRange &o) const {
    return (empty() && o.empty()) || (lo == o.lo && hi == o.hi && nz == o.nz);
  }
  IntRange join(const IntRange &o) const {
    if (empty()) return o;
    if (o.empty()) return *this;
    return IntRange{std::min(lo, o.lo), std::max(hi, o.hi), nz && o.nz};
  }
  IntRange meet(const IntRange &o) const {
    if (empty() || o.empty()) return IntRange{};
    return IntRange{std::max(lo, o.lo), std::min(hi, o.hi), nz || o.nz}.norm();
  }
  std::string text() const {
    if (empty()) return "unreached";
    auto b = [](int64_t v) {
      return v == INT64_MIN   ? std::string("min")
             : v == INT64_MAX ? std::string("max")
                              : std::to_string(v);
    };
    return "[" + b(lo) + ", " + b(hi) + "]" + (nz && lo < 0 && hi > 0 ? " not 0" : "");
  }
};

struct SymOccurrence {
  Var *var;
  PNode *pn;
  Fun *fun;
  bool is_def;
};
using SymIndex = std::unordered_map<Sym *, std::vector<SymOccurrence>>;

struct PendingRun {
  bool active = false;
  AnalysisRun run;
};

// All per-IFA-run mutable state, owned by ScopedIfaRun and torn down
// atomically alongside ifa_reset() so no stale IFA/LLVM pointers survive.
struct IfaBridgeSession {
  std::vector<Sym *> site_types;
  std::unordered_map<Sym *, Sym *> nullary_globals;
  Code *nullary_init = nullptr;
  bool separate_written = false;
  bool int_ranges = false;
  std::unordered_map<const syntax::SyntaxObj *, RangeOperator> range_operators;
  std::unordered_map<Sym *, ValueRole> value_roles;
  std::unordered_map<Sym *, const syntax::SyntaxObj *> fn_lambda_nodes;
  std::unordered_set<Fun *> impure_funs;
  std::unordered_map<EntrySet *, std::set<std::string>> es_prims_own, es_prims;
  std::unordered_map<CreationSet *, UnwrittenWrite> cs_write;
  std::unordered_map<CreationSet *, CreationSet *> cs_written_deep;
  std::unordered_map<EntrySet *, std::set<CreationSet *>> es_writes;
  std::unordered_map<EntrySet *, std::map<CreationSet *, EsEffect>> es_direct, es_total;
  std::unordered_map<int, std::set<int>> group_holds;
  std::unordered_map<EntrySet *, std::vector<ParamModeInfo>> param_modes;
  std::unordered_map<int64_t, IntRange> probe_ranges;
  llvm::Module *printer_module = nullptr;
  std::unordered_map<Sym *, llvm::Function *> record_printers;
  IF1 *wb_list_type_if1 = nullptr;
  Sym *wb_list_type_sym = nullptr;
  EvalValue::Kind wb_root_kind = EvalValue::Kind::Other;
  std::unordered_set<const syntax::SyntaxObj *> copy_results;
  std::unordered_map<const syntax::SyntaxObj *, uint64_t> kept_args;
  std::unordered_map<const syntax::SyntaxObj *, std::string> kept_says;
  std::unordered_map<const syntax::SyntaxObj *, std::pair<int, int>> lent_results;
  PendingRun pending;
};

IfaBridgeSession &ifa_session();

// RAII owner for one complete IFA initialization -> analysis/codegen -> reset
// cycle. Automatically flushes observer capture, clears PrimRegistry::active,
// destroys all per-run tables in IfaBridgeSession, and calls ifa_reset().
class ScopedIfaRun {
 public:
  explicit ScopedIfaRun(PrimRegistry *reg);
  ~ScopedIfaRun();
  ScopedIfaRun(const ScopedIfaRun &) = delete;
  ScopedIfaRun &operator=(const ScopedIfaRun &) = delete;

  IfaBridgeSession &session() { return session_; }

 private:
  IfaBridgeSession session_;
  IfaBridgeSession *prev_session_ = nullptr;
};

// Cross-run configuration flags (scoped via ScopedLowerPhase / set_range_probes).
extern LowerPhase g_lower_phase;
extern int g_for_syntax_depth;
extern std::string g_helper_api;
extern bool g_range_probes;
extern bool g_last_no_collector;

// Bridge session & observer helpers (bridge.cc)
std::optional<std::string> current_defining_module();
int run_ifa_analyze(const char *label);

// Resolution & AST utilities (resolve.cc)
void print_origin_suffix(diag::Builder &b, const syntax::SyntaxObj *node);
std::string private_variant_note(const PrimRegistry *prims, const std::string &name,
                                 const syntax::ScopeSet &scopes);
const syntax::SyntaxObj *find_located_node(const syntax::SyntaxObj *node);
WbAST *make_wb_ast(const syntax::SyntaxObj *node, Sym *sym = nullptr);
void attach_loc(Code *c, const syntax::SyntaxObj *node, Sym *sym = nullptr);
void attach_loc(Sym *s, const syntax::SyntaxObj *node);
const syntax::SyntaxObj *unwrap_ident_node(const syntax::SyntaxObj *node);
const syntax::SyntaxObj *unwrap_lambda_node(const syntax::SyntaxObj *node);
bool datum_is_float(std::string_view text);
void collect_call_args(const syntax::SyntaxObj *node,
                       std::vector<const syntax::SyntaxObj *> &out);
void collect_params(const syntax::SyntaxObj *node, std::vector<const syntax::SyntaxObj *> &out);
void collect_fields(const syntax::SyntaxObj *node,
                    std::vector<std::pair<std::string, const syntax::SyntaxObj *>> &out);
bool is_language_code(const PrimRegistry *prims, const syntax::SyntaxObj *id);
std::string resolve_language_alias(const PrimRegistry *prims, const syntax::SyntaxObj *id);
std::string fallback_name(const PrimRegistry *prims, const syntax::SyntaxObj *id);
std::string callee_name(const PrimRegistry *prims, const syntax::SyntaxObj *id);
bool resolve_node(const syntax::SyntaxObj *node, const ResolveEnv &env, const PrimRegistry *prims,
                  ResolutionInfo &out, int lambda_depth = 0);

// Lowering (lower.cc)
bool is_analysis_root(const syntax::SyntaxObj *n);
void init_adt_types(LowerCtx &lctx, const PrimRegistry *prims);
Code *with_nullary_init(Code *code);
std::string role_desc(const syntax::SyntaxObj *construct, const std::string &what,
                      const char *prep, const char *user_prep, const std::string &keyword);
Sym *lower_expr(const syntax::SyntaxObj *node, Code **code, const Env &env, LowerCtx &lctx);

// Post-IFA analyses (post_analyses.cc)
inline bool is_record_cs(CreationSet *cs) {
  return cs && cs->sym && cs->sym->type_kind == Type_RECORD;
}
bool prim_call_is_pure(Code *code);
std::string written_field(PNode *pn);
void compute_purity(FA *fa);
void compute_effects(FA *fa, const char *label);
void compute_unwritten(FA *fa);
PNode *unwritten_call_from(EntrySet *from, CreationSet *target);
std::string unwritten_type_shown(CreationSet *cs);
int64_t fun_origin_id(Fun *g);
bool closure_test_holds(int64_t id, CreationSet *cs);
Fun *member_fun(Sym *m);
int64_t const_id(Sym *s);
std::string kept_says(PNode *pn);
std::string fun_shown(Fun *g, bool quoted);
void note_probe_ranges();
void debug_ranges(FA *fa);
void set_int_attrs(FA *fa, const NodeSymMap &node_syms, const CallSymMap &call_syms,
                   AnalysisAttrs *out);
void compute_param_modes(FA *fa);

// Attribute extraction (attrs_extract.cc)
void add_function_param_modes(NodeAttr &attr, const syntax::SyntaxObj *fn_at);
SymIndex build_sym_index(FA *fa);
NodeAttr extract_sym_attr(Sym *s, Fun *top, const RecordFieldMap *record_fields = nullptr,
                          const SymIndex *sym_idx = nullptr);
void capture_root_const_info(Sym *val_sym, CompileInfo *out_info);

// LLVM value printing, WbCallbacks & AST helpers (emit_print.cc)
void ensure_wb_result_registered(PrimRegistry *reg);
const syntax::SyntaxObj *ast_node(IFAAST *ast);
const syntax::SyntaxObj *code_node(PNode *p);
bool effect_tagged(PNode *pn);

}  // namespace langwb::ifa_bridge
