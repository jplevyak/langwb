#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <vector>

#include "ifa.h"

namespace langwb::ifa_bridge {

// Frontend-injected primitive specification backed by C++23 callables.
// Where a primitive may be called (Step 15 M0). The compile-time API works
// only while a macro, check, hook or transfer function runs: elsewhere it has
// no form, analysis or arguments to read.
enum class PrimPhase : uint8_t {
  Any,       // run-time primitives
  Syntax,    // syntax_*, grammar_add_rule: macro, check, hook and for_syntax bodies
  Analysis,  // analysis_*: analysis macro and check bodies (and for_syntax helpers)
  Transfer,  // transfer_*: prim … transfer bodies
};

struct PrimitiveHandler {
  std::function<void(PNode *, EntrySet *)> transfer;
  std::function<void(PNode *, EntrySet *)> check;
  std::function<void(FILE *, PNode *, Fun *)> emit_c;
  std::function<void(PNode *, Fun *)> emit_llvm;
  bool is_functional = true;
  bool is_visible = false;
  bool reads_fields = false;
  // Step 14 A4: the purity pass counts a call as effectful even when IFA
  // counts it as functional: a guest `prim` not declared `pure` (a C
  // function's effects, or the code a type-only primitive stands for, are
  // not known).
  bool may_have_effects = false;
  // Step 18 W7: a C function may call a function value passed to it (a
  // task's runner, given to the runtime's thread spawn): IFA keeps such a
  // function emitted (RegisteredPrim::calls_functions).
  bool calls_functions = false;
  // The number of arguments a call must pass, checked when it is lowered
  // ("wrong number of arguments"); -1 for any (Step 16: a `c_call` with a
  // signature).
  int arity = -1;
  PrimPhase phase = PrimPhase::Any;
};

// Algebraic Data Type (Sum Type) variant and type declaration metadata.
struct AdtVariant {
  std::string type_name;    // e.g. "Option"
  std::string name;         // e.g. "Some"
  std::vector<std::string> fields;  // e.g. {"val"} (empty for nullary variants like None)
  // The module scopes whose code can name the constructor (FL-15): its
  // defining module's, plus each importer's along import edges that export
  // or re-export it. Empty = public (declared in the entry module or a
  // `.lang`).
  std::vector<uint32_t> visible_in;
  // What the defining module exports to make it visible ('Name' for the
  // type, or the constructor's own name); empty when it is private.
  std::string export_name;
  template <class Scopes>
  bool visible_to(const Scopes &scopes) const {
    if (visible_in.empty()) return true;
    for (uint32_t s : visible_in) {
      if (scopes.contains(s)) return true;
    }
    return false;
  }
  void add_visible_in(uint32_t s) {
    for (uint32_t have : visible_in) {
      if (have == s) return;
    }
    visible_in.push_back(s);
  }
  // Where the `type` declaration names the constructor (for LSP definition).
  const char *file = nullptr;
  int line = 0;
  int col = 0;
  std::string qualified_name() const { return type_name + "::" + name; }
};

struct AdtDef {
  std::string name;
  std::string origin_module;
  // The name in the `type` declaration when an import qualified `name` to
  // `stem::Name` (a type of the same name was already visible); else empty.
  std::string declared_name;
  const std::string &unqualified_name() const {
    return declared_name.empty() ? name : declared_name;
  }
  std::vector<AdtVariant> variants;
};

// Manages frontend-injected primitives across ifa_reset() boundaries and
// bridges IFA's bare C function pointers (prim_reg) to C++23 handlers,
// with a debug-mode monotonicity check on custom transfer functions.
// What a module's program code sees of its language (Step 15 M2, §2): the
// names its language `provide`s (visible name -> the name the `.lang` uses),
// and, when the interface is explicit (`restrict`), which names are hidden:
// those the language and the workbench defined when the module started
// (`language_names`). A name the program adds later (its own definitions,
// imports, `prim`s) is not among them and stays visible.
struct ModuleView {
  std::string language;  // the `.lang`'s name, for messages
  bool restrict = false;
  std::unordered_map<std::string, std::string> provided;
  std::unordered_set<std::string> language_names;
  // Hidden even without an explicit interface (Step 15 M4: minilang's
  // library, under a base that isn't minilang), unless provided.
  std::unordered_set<std::string> withheld;
  // `grammar_add_rule` in the module's own compile-time bodies needs
  // `grammar` among the language's `allow declarations` (§2.5).
  bool allows_grammar = true;
  // Hidden from the module's code: `name` is a language or workbench name it
  // may not use.
  bool hides(const std::string &name) const {
    if (provided.count(name)) return false;
    return (restrict && language_names.count(name)) || withheld.count(name);
  }
};

class PrimRegistry {
 public:
  void register_prim(std::string name, PrimitiveHandler handler);
  bool has(std::string_view name) const;
  const PrimitiveHandler *find(std::string_view name) const;
  void set_phase(std::string_view name, PrimPhase phase) {
    if (auto it = handlers_.find(name); it != handlers_.end()) it->second.phase = phase;
  }
  // `name` (a source name, e.g. `equal`) resolves to the registered
  // primitive `target` (the lowering's internal spelling, `wb_eq`).
  void add_alias(std::string name, std::string target) { aliases_[std::move(name)] = std::move(target); }
  // The registered name `name` stands for, or `name` itself. A primitive
  // registered under `name` (a `.lang`'s `prim equal`) is itself, whatever
  // the workbench's alias of that spelling.
  std::string_view canonical(std::string_view name) const {
    if (handlers_.contains(name)) return name;
    auto it = aliases_.find(name);
    return it != aliases_.end() ? std::string_view(it->second) : name;
  }
  // Registers `from`'s handler as `to` instead (Step 15's renames).
  void rename_prim(const std::string &from, std::string to) {
    auto it = handlers_.find(from);
    if (it == handlers_.end()) return;
    PrimitiveHandler h = std::move(it->second);
    handlers_.erase(it);
    handlers_[std::move(to)] = std::move(h);
  }
  // `old` is a name Step 15 retired in favor of `replacement`: written in
  // source it is unbound, and the error says what it became.
  void retire(std::string old, std::string replacement) {
    retired_[std::move(old)] = std::move(replacement);
  }
  const std::string *renamed_to(std::string_view name) const {
    auto it = retired_.find(name);
    return it != retired_.end() ? &it->second : nullptr;
  }
  // `name` is the lowering's internal spelling of `source_name` (`wb_eq` of
  // `equal`): it resolves only for an identifier carrying
  // `kWorkbenchInternalScope`.
  void mark_internal(std::string name, std::string source_name) {
    internal_[std::move(name)] = std::move(source_name);
  }
  const std::string *internal_source_name(std::string_view name) const {
    auto it = internal_.find(name);
    return it != internal_.end() ? &it->second : nullptr;
  }
  // Step 15 M1 `use primitive`: names a language's own code (identifiers
  // carrying one of `language_scopes`, or written in a `.lang`) may use for a
  // workbench primitive, in addition to its name.
  void add_language_alias(std::string alias, std::string target) {
    language_aliases_[std::move(alias)] = std::move(target);
  }
  void add_language_prefix(std::string prefix) {
    if (std::find(language_prefixes_.begin(), language_prefixes_.end(), prefix) ==
        language_prefixes_.end()) {
      language_prefixes_.push_back(std::move(prefix));
    }
  }
  const std::unordered_map<std::string, std::string> &language_aliases() const {
    return language_aliases_;
  }
  const std::vector<std::string> &language_prefixes() const { return language_prefixes_; }
  // Step 18 M1 (`separate written objects;` in a `.lang`): the analysis keeps
  // the written objects of every type this language's programs declare apart
  // from the unwritten ones (IFA's store-separation demand), so a value can
  // be shared when nothing writes what it reaches.
  void set_separate_written(bool on) { separate_written_ = on; }
  bool separate_written() const { return separate_written_; }
  // Step 21: compile-time code asks for integer ranges (`analysis_int_zero`
  // and the like), so the analysis stage computes them.
  void set_int_ranges(bool on) { int_ranges_ = on; }
  bool int_ranges() const { return int_ranges_; }
  // FT-38 (`assume loops terminate;` in a `.lang`): the language's loops may
  // be assumed to finish, as C's and C++'s are, so IFA (and LLVM, by
  // `mustprogress`) may remove a loop with no effect that is used. Without
  // it a loop that never ends hangs, as written.
  void set_assume_loops_terminate(bool on) { assume_loops_terminate_ = on; }
  bool assume_loops_terminate() const { return assume_loops_terminate_; }
  // Step 19 (`no collector;` in a `.lang`): the language's programs allocate
  // with calloc and free with free, not from Boehm's collector; a built one
  // links the runtime without libgc (liblangwb_rt_nc.a).
  void set_no_collector(bool on) { no_collector_ = on; }
  bool no_collector() const { return no_collector_; }
  // Step 18 M3: types whose objects IFA keeps apart by creation site.
  void add_separate_sites(const std::string &type) { separate_sites_.insert(type); }
  bool separate_sites(const std::string &type) const { return separate_sites_.count(type) != 0; }
  // Every registered name and alias.
  std::vector<std::string> names() const {
    std::vector<std::string> out;
    for (const auto &[n, h] : handlers_) out.push_back(n);
    for (const auto &[n, t] : aliases_) out.push_back(n);
    return out;
  }
  void add_language_scope(uint32_t scope) { language_scopes_.push_back(scope); }
  // Step 15 M2: each module's view of its language, by module scope, and
  // the view of syntax with no module scope (a single expression, --repl).
  void set_module_view(uint32_t module_scope, std::shared_ptr<const ModuleView> view) {
    module_views_[module_scope] = std::move(view);
  }
  void set_default_view(std::shared_ptr<const ModuleView> view) { default_view_ = std::move(view); }
  const ModuleView *default_view() const { return default_view_.get(); }
  template <class Scopes>
  const ModuleView *view_for(const Scopes &scopes) const {
    for (const auto &[s, v] : module_views_) {
      if (scopes.contains(s)) return v.get();
    }
    return default_view_.get();
  }
  const std::unordered_map<uint32_t, std::shared_ptr<const ModuleView>> &module_views() const {
    return module_views_;
  }
  // An imported module's views, language scopes and language aliases join
  // its importer's (the entry's registry lowers every module's code).
  void merge_language_info(const PrimRegistry &other) {
    for (const auto &[s, v] : other.module_views_) module_views_.emplace(s, v);
    for (uint32_t s : other.language_scopes_) {
      if (std::find(language_scopes_.begin(), language_scopes_.end(), s) == language_scopes_.end()) {
        language_scopes_.push_back(s);
      }
    }
    for (const auto &[a, t] : other.language_aliases_) language_aliases_.emplace(a, t);
    for (const std::string &p : other.language_prefixes_) add_language_prefix(p);
  }
  const std::vector<uint32_t> &language_scopes() const { return language_scopes_; }

  void set_phase_by_prefix(std::string_view prefix, PrimPhase phase) {
    for (auto &[name, h] : handlers_) {
      if (std::string_view(name).starts_with(prefix)) h.phase = phase;
    }
  }

  // Registers `adt`, replacing a type of the same name from the same module
  // (a redeclaration). Two same-named types from different modules are both
  // kept: the imported one is qualified to `stem::Name` (the incoming one when
  // both are imported), so declaring a type after importing a module with a
  // type of that name is the same as declaring it before.
  void register_adt(AdtDef adt) {
    AdtDef *clash = nullptr;
    for (auto &existing : adts_) {
      if (existing.name != adt.name) continue;
      if (existing.origin_module == adt.origin_module) {
        for (const auto &old_v : existing.variants) {
          variant_map_.erase(old_v.name);
        }
        for (const auto &v : adt.variants) {
          variant_map_[v.name] = v;
        }
        existing = std::move(adt);
        return;
      }
      clash = &existing;
    }
    if (clash) qualify(adt.origin_module.empty() ? *clash : adt);
    for (const auto &v : adt.variants) {
      variant_map_[v.name] = v;
    }
    adts_.push_back(std::move(adt));
  }
  // The type named `name` (as qualified, if it was), or null.
  const AdtDef *find_adt(std::string_view name) const {
    for (const auto &adt : adts_) {
      if (adt.name == name) return &adt;
    }
    return nullptr;
  }
  // `stem::Name` for a type `Name` of module `origin_module` (`mod::Name`
  // when the module has no path).
  static std::string qualified_type_name(const std::string &origin_module,
                                         const std::string &name) {
    std::string stem = origin_module;
    if (size_t slash = stem.find_last_of('/'); slash != std::string::npos) stem.erase(0, slash + 1);
    if (size_t dot = stem.find_last_of('.'); dot != std::string::npos && dot > 0) stem.erase(dot);
    if (stem.empty()) stem = "mod";
    return stem + "::" + name;
  }
  void clear_adts() {
    adts_.clear();
    variant_map_.clear();
  }
  const std::vector<AdtDef> &adts() const { return adts_; }
  // Adds `scopes` to the visibility of constructor `ctor_name` (both copies:
  // the one in its `AdtDef` and the by-name lookup).
  void add_variant_visibility(std::string_view ctor_name, const std::vector<uint32_t> &scopes) {
    auto it = variant_map_.find(ctor_name);
    if (it == variant_map_.end() || it->second.visible_in.empty()) return;  // public
    for (uint32_t s : scopes) it->second.add_visible_in(s);
    for (auto &adt : adts_) {
      for (auto &v : adt.variants) {
        if (v.name == ctor_name) {
          for (uint32_t s : scopes) v.add_visible_in(s);
        }
      }
    }
  }
  // Qualifies `adt` (and its registered constructors) to `stem::Name`.
  void qualify(AdtDef &adt) {
    if (!adt.declared_name.empty()) return;
    adt.declared_name = adt.name;
    adt.name = qualified_type_name(adt.origin_module, adt.declared_name);
    for (auto &v : adt.variants) {
      v.type_name = adt.name;
      if (auto it = variant_map_.find(v.name);
          it != variant_map_.end() && it->second.type_name == adt.declared_name) {
        it->second.type_name = adt.name;
      }
    }
  }
  const AdtVariant *find_variant(std::string_view ctor_name) const {
    auto it = variant_map_.find(ctor_name);
    return (it != variant_map_.end()) ? &it->second : nullptr;
  }

  // Installs all registered primitives into the currently active IF1 instance
  // (call after ifa_init() and before ifa_analyze()).
  void install_into_if1();

  static PrimRegistry *active();
  static void set_active(PrimRegistry *reg);

 private:
  struct SvHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
      return std::hash<std::string_view>{}(sv);
    }
  };
  struct SvEq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
  };
  template <typename V>
  using StrMap = std::unordered_map<std::string, V, SvHash, SvEq>;

  StrMap<PrimitiveHandler> handlers_;
  StrMap<std::string> aliases_;
  StrMap<std::string> retired_;
  StrMap<std::string> internal_;
  std::unordered_map<std::string, std::string> language_aliases_;
  std::vector<std::string> language_prefixes_;
  bool separate_written_ = false;
  bool int_ranges_ = false;
  bool assume_loops_terminate_ = false;
  bool no_collector_ = false;
  std::set<std::string> separate_sites_;
  std::vector<uint32_t> language_scopes_;
  std::unordered_map<uint32_t, std::shared_ptr<const ModuleView>> module_views_;
  std::shared_ptr<const ModuleView> default_view_;
  std::vector<AdtDef> adts_;
  StrMap<AdtVariant> variant_map_;
};

// Convenience helpers for writing custom IFA transfer functions.
// Note: for sym_primitive SENDs, rvals[0] = sym_primitive, rvals[1] = name,
// and user arguments start at rvals[2].
AVar *prim_arg_avar(PNode *pn, EntrySet *es, int arg_index);
AVar *prim_result_avar(PNode *pn, EntrySet *es, int res_index = 0);
void prim_emit_result(PNode *pn, EntrySet *es, AType *t, int res_index = 0);
// `pn` looks at its arguments (tests one, or hands it to C): a closure among
// them is used though nothing calls it, so IFA keeps it (MU-37).
void prim_uses_closures(PNode *pn, EntrySet *es);
// Step 17 M2: a primitive call whose result is a copy of an argument
// (`transfer_result_copy`): the same types, but a new value, to the
// parameter-mode pass. By the call's guest node, so IFA's clones share it.
void note_result_is_copy(PNode *pn);
bool result_is_copy(PNode *pn);
void clear_result_copies();
// Step 17 M4: a primitive call that keeps argument `k` (`transfer_keeps`).
void note_keeps_argument(PNode *pn, int k);
// `transfer_keeps_as(k, says)`: the same, and a parameter-mode reason says
// `says` ("drops it") instead of naming the primitive (FO-44).
void note_keeps_argument_as(PNode *pn, int k, const char *says);
uint64_t kept_arguments(PNode *pn);
// Step 17 M5: a primitive call whose result is argument `k`, lent
// (`transfer_result_lends`): `how` 1 shared, 2 mutable.
void note_result_lends(PNode *pn, int k, int how);
int lent_result(PNode *pn, int *how);

// Extracts a compile-time constant int64 if `av->out` is a singleton constant
// integer CreationSet.
bool try_get_const_i64(AVar *av, int64_t *out);
// A bool constant, `true` or `false` (Step 14 C1).
bool try_get_const_bool(AVar *av, bool *out);
// A float64 (or float32) constant (Step 16, M0).
bool try_get_const_f64(AVar *av, double *out);
bool imm_const_f64(Sym *s, double *out);
AType *make_const_f64_type(double value);
// A float64 as the shortest text that reads back as the same value, with a
// `.0` when it would otherwise read as an int64 (`2.0`, `0.1`, `1e+20`).
std::string f64_text(double value);

// Constructs an AType representing a singleton constant int64 value.
AType *make_const_i64_type(int64_t value);

}  // namespace langwb::ifa_bridge
