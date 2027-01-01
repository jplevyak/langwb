#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "syntax/syntax.h"

namespace langwb::ifa_bridge {

// Step 17 M2 (W1, W6): what one contour of a function does with one of its
// parameters (`compute_param_modes`): 0 read, 1 write, 2 keep; why, and the
// node that made it so (a store, a return, a call).
struct ParamModeAttr {
  int contour = 0;  // the contour's index among the function's
  int param = 0;    // the parameter's position
  std::string name;
  int mode = 0;
  bool returns = false;
  std::string reason;
  const syntax::SyntaxObj *site = nullptr;
  bool owned = false;  // it may hold a record: a value ownership moves
};

// Per-contour IFA analysis facts for a single SyntaxObj node.
struct ContourAttr {
  const void *id = nullptr;  // which contour (its EntrySet), as FnContourInfo::made names it
  bool is_monomorphic = false;
  bool has_const_i64 = false;
  int64_t const_i64 = 0;
  bool has_const_f64 = false;  // Step 16, M0
  double const_f64 = 0.0;
  bool live = false;  // Step 14 A2: some value of the node is used
  std::vector<std::string> call_targets;  // Step 14 A1 (see NodeAttr)
  bool impure_call = false;               // Step 14 A4 (see NodeAttr)
  std::vector<int> arg_modes;             // Step 17 M0 (see NodeAttr)
  std::vector<std::string> arg_mode_reasons;
  std::vector<const syntax::SyntaxObj *> arg_mode_sites;  // Step 17 M2
  std::vector<int> arg_result_borrows;                    // Step 17 M5 (see NodeAttr)
  std::vector<std::string> type_names;
  std::vector<std::string> field_names;
};

// Pure C++ snapshot of IFA analysis facts for a single SyntaxObj node.
// Survives ifa_reset() so analysis-stage attribute-driven macros can inspect IFA results.
struct NodeAttr {
  bool analyzed = false;
  bool is_monomorphic = false;
  bool has_const_i64 = false;
  int64_t const_i64 = 0;
  bool has_const_f64 = false;  // Step 16, M0
  double const_f64 = 0.0;
  std::vector<std::string> type_names;
  std::vector<std::string> field_names;  // populated when inferred type is a Type_RECORD
  // Step 17 M1: per `type_names` entry, its field count when it is a record
  // type (an ADT variant: `List::Cons` 2, `List::Nil` 0), else -1.
  std::vector<int> type_field_counts;
  // Step 16 M3: a record field whose value is one int64 constant in every
  // record the node may hold (`analysis_field_constant_int64`); a field that
  // is not is absent.
  std::vector<std::pair<std::string, int64_t>> field_const_i64;
  int contour_count = 0;
  std::vector<ContourAttr> contours;
  // Step 14 A2: `live_known` when the node defines a value IFA tracked
  // (not a literal or a plain reference); then `live` when some value of
  // it is used (IFA's `AVar::live`: it reaches an effect or the result).
  bool live_known = false;
  bool live = false;
  // Step 14 A1: for a call, the functions it may reach, by IFA function
  // name (also the type name of a value that is that function); not
  // primitives.
  std::vector<std::string> call_targets;
  // Step 14 A4: for a call, `pure_known`; then `pure` when every function
  // it may reach (or the primitive) is pure.
  bool pure_known = false;
  bool pure = false;
  // Step 17 M0 (a prototype of W1): for a call, what the functions it may
  // reach do with each argument (0 read, 1 write, 2 keep; -1 unknown),
  // joined over targets and contours, and why (`compute_param_modes`).
  std::vector<int> arg_modes;
  std::vector<std::string> arg_mode_reasons;
  std::vector<const syntax::SyntaxObj *> arg_mode_sites;  // Step 17 M2: the reason's node
  // Step 17 M5 (W8 a): for a call, whether its result is a borrow of
  // argument k: 1 shared, 2 mutable (or both), joined over its targets.
  std::vector<int> arg_result_borrows;
  // Step 17 M2 (W6): for a node whose value is a function, its name and
  // each contour's parameter modes (hover and the explorer show them).
  std::string fn_name;
  std::vector<ParamModeAttr> param_modes;
  // Step 17 (FO-29): how many of its first parameters are a closure's
  // captures (0 for a function that captures nothing; -1 not a function).
  int fn_captures = -1;
  // Step 17 (FO-30): a lambda node whose function the analysis reached (a
  // contour), parameters or not (`analysis_function_reached`).
  bool fn_reached = false;
  // FO-40: for a node whose value is one function, the id of the node it
  // is written at, which its contours share (`analysis_function_id`,
  // which `closure_is` tests against); 0 if none.
  int64_t fn_id = 0;
  // Step 17 (FO-40): a capturing closure's types, as a record field's types
  // name them (`closure:<function>`, space-separated when it may be a
  // closure of several functions; `analysis_closure_type_name`).
  std::string closure_type;
  // Step 18 (W1, rule 8): `unwritten_known` when the node's value may be a
  // record; then `unwritten` when no object it may be, nor any it reaches
  // through fields, is written after construction anywhere in the program
  // (joined over contours). Otherwise a write that prevents it, why ("a
  // Node it may be is written here"), and the call in the node's own
  // function that reaches the write (null when the write is there).
  // Step 18 W1: what evaluating the node reads and writes, through every
  // function it calls (joined over contours and targets): an object group
  // (a CreationSet id), its type, whether it is written, the access (a
  // node; the write when there is one), and where the group is made.
  struct Effect {
    int group = 0;
    std::string type;
    bool writes = false;
    std::string fields;  // the fields written, space-separated (Step 24)
    const syntax::SyntaxObj *site = nullptr;
    const syntax::SyntaxObj *made = nullptr;
    // When only some contours of the function have it: a call reaching one.
    const syntax::SyntaxObj *via = nullptr;
    // Step 20: the contours of the node's function that have it, sorted
    // (their addresses, only compared: `analysis_effects_meet`).
    std::vector<const void *> contours;
    // A read marked `effect_tag` (M4; `analysis_effect_is_tagged`).
    bool tagged = false;
  };
  std::vector<Effect> effects;
  // Step 24: for a call, the impure primitives its targets call themselves,
  // and through what they call, by name.
  std::string call_prims_own, call_prims;
  // Step 19: the record groups the node's value may be (ids, as an
  // effect's), with their types' names.
  std::vector<std::pair<int, std::string>> value_groups;
  // Step 18 W6: for a node that is one function, what calling it reads and
  // writes (its contours joined), for hover.
  std::vector<Effect> fn_effects;
  // Step 21: for an operator's operand or result and a call's argument or
  // result, when it is an int64 the analysis reaches: its range there,
  // joined over contours; whether it is never (0), always (1) or perhaps (2)
  // zero; and for a divisor that is perhaps zero, a call in which it always is.
  bool int_known = false;
  int64_t int_lo = INT64_MIN;
  int64_t int_hi = INT64_MAX;
  int int_zero = 2;
  const syntax::SyntaxObj *int_zero_call = nullptr;
  bool unwritten_known = false;
  bool unwritten_shown = false;  // hover shows it (the language shares, W6)
  bool unwritten = false;
  const syntax::SyntaxObj *unwritten_site = nullptr;
  const syntax::SyntaxObj *unwritten_call = nullptr;
  std::string unwritten_reason;
  const int64_t *field_const(const std::string &name) const {
    for (const auto &[n, v] : field_const_i64) {
      if (n == name) return &v;
    }
    return nullptr;
  }
};

// Per-function contour & call-site metadata captured from IFA's EntrySet call graph.
struct FnContourInfo {
  uint64_t fn_node_id = 0;
  int contour_count = 0;
  std::vector<uint64_t> param_node_ids;
  struct CallSite {
    uint64_t call_node_id = 0;
    int contour_idx = 0;
    std::vector<uint64_t> arg_node_ids;
  };
  std::vector<CallSite> call_sites;
  // For each contour, itself and those of the functions written in this one
  // that it makes (as closures) or calls. A nested function's contours are
  // numbered on their own, so an index says nothing about them (FV-79).
  std::vector<std::set<const void *>> made;
};

class AnalysisAttrs {
 public:
  void set(uint64_t node_id, NodeAttr attr) { attrs_[node_id] = std::move(attr); }
  void set_fn_info(uint64_t fn_node_id, FnContourInfo info) {
    fn_infos_[fn_node_id] = std::move(info);
  }
  const FnContourInfo *get_fn_info(uint64_t fn_node_id) const {
    auto it = fn_infos_.find(fn_node_id);
    return it != fn_infos_.end() ? &it->second : nullptr;
  }

  void set_ref_binder(uint64_t ref_node_id, uint64_t binder_node_id) {
    ref_to_binder_[ref_node_id] = binder_node_id;
  }
  // Every binding occurrence (a `let`'s, a definition's, a parameter's),
  // referred to or not.
  void add_binder(uint64_t binder_node_id) { binders_.insert(binder_node_id); }
  // The binder identifier `node_id` names: its own id when it is one, 0
  // when the lowering resolved it to none (a primitive, or a node made since).
  uint64_t binding_of(uint64_t node_id) const {
    return binders_.count(node_id) ? node_id : binder_of(node_id);
  }
  uint64_t binder_of(uint64_t ref_node_id) const {
    auto it = ref_to_binder_.find(ref_node_id);
    return it != ref_to_binder_.end() ? it->second : 0;
  }
  // Step 17 M1: for each record type (by IFA name, `List::Cons`), the type
  // names each of its fields may hold, across the program
  // (`analysis_record_field_*`).
  // Step 17: each record type's field names, in order (by type name).
  void set_record_field_names(std::string type, std::vector<std::string> names) {
    record_field_names_[std::move(type)] = std::move(names);
  }
  const std::vector<std::string> *record_field_names(const std::string &type) const {
    auto it = record_field_names_.find(type);
    return it != record_field_names_.end() ? &it->second : nullptr;
  }
  void set_record_field_types(std::string type, std::vector<std::vector<std::string>> fields) {
    record_field_types_[std::move(type)] = std::move(fields);
  }
  // Step 24: `type`'s fields that may hold a record that is written, or that
  // reaches one, after construction.
  void add_record_field_written(const std::string &type, size_t k) { record_fields_written_.insert({type, k}); }
  bool record_field_written(const std::string &type, size_t k) const { return record_fields_written_.count({type, k}) != 0; }
  const std::vector<std::vector<std::string>> *record_field_types(const std::string &type) const {
    auto it = record_field_types_.find(type);
    return it != record_field_types_.end() ? &it->second : nullptr;
  }
  // Step 17 (FO-40): for each closure type (`closure:<function>`, as a
  // record field's types name it), what each capture may hold and the
  // closure's mode for it (0 read, 1 write, 2 keep; -1 unknown), joined
  // over the closures of that function (`analysis_closure_capture_*`).
  struct ClosureCaptures {
    std::vector<std::vector<std::string>> types;
    std::vector<int> modes;
    int64_t fn_id = 0;  // its function's node (`analysis_closure_function_id`)
  };
  void set_closure_captures(std::string type, ClosureCaptures c) { closure_captures_[std::move(type)] = std::move(c); }
  const ClosureCaptures *closure_captures(const std::string &type) const {
    auto it = closure_captures_.find(type);
    return it != closure_captures_.end() ? &it->second : nullptr;
  }
  void set_group_holds(std::unordered_map<int, std::set<int>> holds) {
    group_holds_ = std::move(holds);
  }
  bool group_reaches(int from, int to) const {
    std::vector<int> todo{from};
    std::set<int> seen{from};
    while (!todo.empty()) {
      int g = todo.back();
      todo.pop_back();
      auto it = group_holds_.find(g);
      if (it == group_holds_.end()) continue;
      for (int x : it->second) {
        if (x == to) return true;
        if (seen.insert(x).second) todo.push_back(x);
      }
    }
    return false;
  }
  void set_call_target_count(uint64_t call_node_id, int count) {
    call_target_counts_[call_node_id] = count;
  }
  int call_target_count(uint64_t call_node_id) const {
    auto it = call_target_counts_.find(call_node_id);
    return it != call_target_counts_.end() ? it->second : 0;
  }

  // Raw (unscoped) attribute lookup.
  const NodeAttr *get_raw(uint64_t node_id) const {
    auto it = attrs_.find(node_id);
    return it != attrs_.end() ? &it->second : nullptr;
  }

  // Context-aware attribute lookup: when a contour view or demand-split override
  // is active (during per-contour analysis-stage specialization), returns the active
  // contour's exact facts; otherwise returns the merged NodeAttr.
  const NodeAttr *get(uint64_t node_id) const {
    if (auto ov = active_overrides_.find(node_id); ov != active_overrides_.end()) {
      return &ov->second;
    }
    if (uint64_t b = binder_of(node_id); b != 0) {
      if (auto ov = active_overrides_.find(b); ov != active_overrides_.end()) {
        return &ov->second;
      }
    }
    const NodeAttr *raw = get_raw(node_id);
    if (!raw) return nullptr;
    if (const ContourAttr *only = active_made_ ? active_contour_of(*raw) : nullptr) {
      if (auto cit = contour_views_.find(node_id); cit != contour_views_.end()) {
        return &cit->second;
      }
      const ContourAttr &c = *only;
      NodeAttr &cached = contour_views_[node_id];
      cached = *raw;
      cached.is_monomorphic = c.is_monomorphic;
      cached.has_const_i64 = c.has_const_i64;
      cached.const_i64 = c.const_i64;
      cached.has_const_f64 = c.has_const_f64;
      cached.const_f64 = c.const_f64;
      cached.type_names = c.type_names;
      cached.type_field_counts.clear();
      for (const std::string &t : c.type_names) {
        int n = -1;
        for (size_t k = 0; k < raw->type_names.size() && k < raw->type_field_counts.size(); ++k) {
          if (raw->type_names[k] == t) n = raw->type_field_counts[k];
        }
        cached.type_field_counts.push_back(n);
      }
      cached.field_names = c.field_names;
      cached.live = c.live;
      cached.call_targets = c.call_targets;
      cached.pure = raw->pure_known && !c.impure_call;
      cached.arg_modes = c.arg_modes;
      cached.arg_mode_reasons = c.arg_mode_reasons;
      cached.arg_mode_sites = c.arg_mode_sites;
      cached.arg_result_borrows = c.arg_result_borrows;
      cached.contour_count = 1;
      cached.contours.clear();
      return &cached;
    }
    if (record_const_demands_ && !raw->is_monomorphic && !raw->field_names.empty()) {
      const_demands_.insert(node_id);
    }
    return raw;
  }

  const NodeAttr *get(const syntax::SyntaxObj *stx) const {
    return stx ? get(stx->node_id) : nullptr;
  }

  // As `get`, recording no demand: for a question splitting can't sharpen.
  // Which types a node's values may have is one: a record of a union type
  // (Leaf|Node) is not monomorphic in any contour, so asking would split
  // its function by caller, round after round, for nothing (Step 19 M2:
  // Own's glue asks at every drop).
  const NodeAttr *get_without_demand(const syntax::SyntaxObj *stx) const {
    if (!stx) return nullptr;
    bool was = record_const_demands_;
    record_const_demands_ = false;
    const NodeAttr *a = get(stx->node_id);
    record_const_demands_ = was;
    return a;
  }

  bool is_const_i64(const syntax::SyntaxObj *stx, int64_t *out = nullptr) const {
    const NodeAttr *a = get(stx);
    if (!a || !a->has_const_i64 ||
        (a->type_names.size() == 1 && a->type_names[0] == "bool")) {
      if (stx && record_const_demands_) {
        const_demands_.insert(stx->node_id);
      }
      return false;
    }
    if (out) *out = a->const_i64;
    return true;
  }

  // A bool constant (Step 14 C1): IFA's `true` and `false` are int-kind
  // constants of type bool, so this is an int64 constant whose only type
  // is `bool`.
  bool is_const_bool(const syntax::SyntaxObj *stx, bool *out = nullptr) const {
    const NodeAttr *a = get(stx);
    if (!a || !a->has_const_i64 || a->type_names.size() != 1 || a->type_names[0] != "bool") {
      if (stx && record_const_demands_) const_demands_.insert(stx->node_id);
      return false;
    }
    if (out) *out = a->const_i64 != 0;
    return true;
  }

  bool is_const_f64(const syntax::SyntaxObj *stx, double *out = nullptr) const {
    const NodeAttr *a = get(stx);
    if (!a || !a->has_const_f64) {
      if (stx && record_const_demands_) const_demands_.insert(stx->node_id);
      return false;
    }
    if (out) *out = a->const_f64;
    return true;
  }

  bool is_monomorphic(const syntax::SyntaxObj *stx) const {
    const NodeAttr *a = get(stx);
    return a && a->is_monomorphic;
  }

  size_t size() const { return attrs_.size(); }

  // RAII guard activating a specific contour index and/or formal-parameter
  // constant overrides for per-contour analysis-stage specialization.
  class ScopedView {
   public:
    ScopedView(const AnalysisAttrs *attrs, const FnContourInfo &fn, int contour_idx,
               std::unordered_map<uint64_t, NodeAttr> overrides = {})
        : attrs_(attrs),
          prev_made_(attrs->active_made_),
          prev_overrides_(std::move(attrs->active_overrides_)),
          prev_views_(std::move(attrs->contour_views_)) {
      attrs_->active_made_ = static_cast<size_t>(contour_idx) < fn.made.size() ? &fn.made[static_cast<size_t>(contour_idx)] : nullptr;
      attrs_->active_overrides_ = std::move(overrides);
      attrs_->contour_views_.clear();
    }
    ~ScopedView() {
      attrs_->active_made_ = prev_made_;
      attrs_->active_overrides_ = std::move(prev_overrides_);
      attrs_->contour_views_ = std::move(prev_views_);
    }

   private:
    const AnalysisAttrs *attrs_;
    const std::set<const void *> *prev_made_;
    std::unordered_map<uint64_t, NodeAttr> prev_overrides_;
    std::unordered_map<uint64_t, NodeAttr> prev_views_;
  };

  void begin_demand_recording() const {
    record_const_demands_ = true;
    const_demands_.clear();
  }
  // Every node's attributes and every reference's binder, for the
  // compilation record (Step 13).
  const std::unordered_map<uint64_t, NodeAttr> &all() const { return attrs_; }
  // A node's parameter modes, from another analysis of the program (the
  // one its checks and hooks saw: Step 17 M4).
  void set_param_modes(uint64_t node_id, std::vector<ParamModeAttr> modes) {
    if (auto it = attrs_.find(node_id); it != attrs_.end()) it->second.param_modes = std::move(modes);
  }
  const std::unordered_map<uint64_t, uint64_t> &all_ref_binders() const { return ref_to_binder_; }
  int fn_info_count() const { return static_cast<int>(fn_infos_.size()); }

  std::unordered_set<uint64_t> end_demand_recording() const {
    record_const_demands_ = false;
    auto out = std::move(const_demands_);
    const_demands_.clear();
    return out;
  }

 private:
  std::unordered_map<uint64_t, NodeAttr> attrs_;
  std::unordered_map<uint64_t, FnContourInfo> fn_infos_;
  std::unordered_map<uint64_t, uint64_t> ref_to_binder_;
  std::unordered_set<uint64_t> binders_;
  std::unordered_map<uint64_t, int> call_target_counts_;
  std::unordered_map<std::string, std::vector<std::vector<std::string>>> record_field_types_;
  std::set<std::pair<std::string, size_t>> record_fields_written_;
  std::unordered_map<std::string, ClosureCaptures> closure_captures_;
  std::unordered_map<std::string, std::vector<std::string>> record_field_names_;
  std::unordered_map<int, std::set<int>> group_holds_;
  // The one contour in view that has this node; null if several do (what they
  // have in common is the merged attribute) or none.
  const ContourAttr *active_contour_of(const NodeAttr &raw) const {
    const ContourAttr *only = nullptr;
    for (const ContourAttr &c : raw.contours) {
      if (!c.id || !active_made_->count(c.id)) continue;
      if (only) return nullptr;
      only = &c;
    }
    return only;
  }
  mutable const std::set<const void *> *active_made_ = nullptr;  // the contours in view (ScopedView)
  mutable std::unordered_map<uint64_t, NodeAttr> active_overrides_;
  mutable std::unordered_map<uint64_t, NodeAttr> contour_views_;
  mutable bool record_const_demands_ = false;
  mutable std::unordered_set<uint64_t> const_demands_;
};

}  // namespace langwb::ifa_bridge
