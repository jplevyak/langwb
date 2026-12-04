#pragma once

#include "diag/diagnostic.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "gc/gc_cpp.h"
#include "parse/parse.h"

namespace langwb::syntax {

using ScopeId = uint32_t;
// Carried by the lowering's internal names (`wb_match_fail`,
// `__wb_is_variant`) in the workbench's own templates
// (`MacroContext::parse_template(..., internal)`), so only those resolve:
// source writes `match_failure` and `variant_matches`. No allocator reaches
// it.
constexpr ScopeId kWorkbenchInternalScope = UINT32_MAX;

// What a scope was made for (Step 13 R3), as the compilation record shows it.
enum class ScopeKind : uint8_t { Other, Module, MacroIntro, Let, LetRec, Lambda, Block, Clone, Meta, Lang };
const char *scope_kind_name(ScopeKind k);

struct SyntaxObj;

// Watches one evaluation's expansion (Step 13 R3): the scopes its allocator
// hands out and each macro or hook step. It is attached to the evaluation's
// `ScopeAllocator`, so expansions that use another allocator (compiling a
// macro's own body, `comptime`) are not reported.
class ExpansionObserver {
 public:
  virtual ~ExpansionObserver() = default;
  virtual void scope_allocated(ScopeId id, ScopeKind kind) = 0;
  // A macro or hook (`kind`: "macro", "form" or "hook") is about to rewrite
  // `call`, with `intro` as its introduction scope, in phase 0 (the syntax stage) or 1.
  // Returns the step's id (> 0).
  virtual uint32_t step_begin(int phase, const char *kind, std::string_view name,
                              const SyntaxObj *call, ScopeId intro) = 0;
  // The running step's macro was defined in `def_scope` (`with_def_scope`).
  virtual void step_def_scope(ScopeId def_scope) = 0;
  enum class Outcome { Rewrote, Declined, Failed };
  // `result` is the rewrite (Rewrote only), before it is expanded further.
  virtual void step_end(uint32_t step, Outcome outcome, SyntaxObj *result) = 0;
  // Tier 2 of GLR disambiguation: alternative `alt` of the `Amb` node `amb`
  // "survived", was a "duplicate" of an earlier one, or "failed" to expand
  // (`reason`: its first error, or empty).
  virtual void amb_alternative(const SyntaxObj *amb, size_t alt, const char *outcome,
                               const char *reason = "") = 0;
};

class ScopeAllocator {
 public:
  ScopeId fresh(ScopeKind kind = ScopeKind::Other) {
    ScopeId id = ++next_id_;
    if (observer_) observer_->scope_allocated(id, kind);
    return id;
  }
  ExpansionObserver *observer() const { return observer_; }
  void set_observer(ExpansionObserver *o) { observer_ = o; }

 private:
  ScopeId next_id_ = 0;
  ExpansionObserver *observer_ = nullptr;
};

// An interned, immutable string (Step 16 M5, FC-37). A syntax node's names
// and text are interned so that the node owns no `malloc` memory and needs
// no finalizer: finalizers kept every dead node alive for one more
// collection and cost half of the analysis stage's time. Interned strings live for
// the process. Reads convert to `const std::string &`; equality of two
// `Str`s is a pointer comparison.
class Str {
 public:
  Str() : p_(empty_ptr()) {}
  Str(const std::string &s) : p_(intern(s)) {}
  Str(std::string_view s) : p_(intern(s)) {}
  Str(const char *s) : p_(s ? intern(std::string_view(s)) : empty_ptr()) {}

  const std::string &str() const { return *p_; }
  operator const std::string &() const { return *p_; }
  operator std::string_view() const { return *p_; }

  bool empty() const { return p_->empty(); }
  size_t size() const { return p_->size(); }
  size_t length() const { return p_->size(); }
  const char *c_str() const { return p_->c_str(); }
  const char *data() const { return p_->data(); }
  char operator[](size_t i) const { return (*p_)[i]; }
  char front() const { return p_->front(); }
  char back() const { return p_->back(); }
  std::string::const_iterator begin() const { return p_->begin(); }
  std::string::const_iterator end() const { return p_->end(); }
  size_t find(std::string_view t, size_t pos = 0) const { return p_->find(t, pos); }
  size_t find(char c, size_t pos = 0) const { return p_->find(c, pos); }
  size_t rfind(std::string_view t, size_t pos = std::string::npos) const { return p_->rfind(t, pos); }
  size_t rfind(char c, size_t pos = std::string::npos) const { return p_->rfind(c, pos); }
  size_t find_first_of(std::string_view t, size_t pos = 0) const { return p_->find_first_of(t, pos); }
  size_t find_first_not_of(std::string_view t, size_t pos = 0) const {
    return p_->find_first_not_of(t, pos);
  }
  size_t find_last_of(std::string_view t, size_t pos = std::string::npos) const {
    return p_->find_last_of(t, pos);
  }
  std::string substr(size_t pos = 0, size_t n = std::string::npos) const { return p_->substr(pos, n); }
  bool starts_with(std::string_view t) const { return p_->starts_with(t); }
  bool starts_with(char c) const { return p_->starts_with(c); }
  bool ends_with(std::string_view t) const { return p_->ends_with(t); }
  bool ends_with(char c) const { return p_->ends_with(c); }
  int compare(std::string_view t) const { return p_->compare(t); }
  int compare(size_t pos, size_t n, std::string_view t) const { return p_->compare(pos, n, t); }
  Str &operator+=(std::string_view t) {
    p_ = intern(*p_ + std::string(t));
    return *this;
  }
  Str &operator+=(char c) {
    p_ = intern(*p_ + c);
    return *this;
  }

  friend bool operator==(const Str &a, const Str &b) { return a.p_ == b.p_; }
  friend bool operator==(const Str &a, const std::string &b) { return *a.p_ == b; }
  friend bool operator==(const std::string &a, const Str &b) { return a == *b.p_; }
  friend bool operator==(const Str &a, std::string_view b) { return *a.p_ == b; }
  friend bool operator==(const Str &a, const char *b) { return *a.p_ == b; }
  friend bool operator<(const Str &a, const Str &b) { return *a.p_ < *b.p_; }
  friend std::string operator+(const Str &a, const Str &b) { return *a.p_ + *b.p_; }
  friend std::string operator+(const Str &a, const std::string &b) { return *a.p_ + b; }
  friend std::string operator+(const std::string &a, const Str &b) { return a + *b.p_; }
  friend std::string operator+(const Str &a, const char *b) { return *a.p_ + b; }
  friend std::string operator+(const char *a, const Str &b) { return a + *b.p_; }
  friend std::string operator+(const Str &a, char b) { return *a.p_ + b; }
  friend std::string operator+(char a, const Str &b) { return a + *b.p_; }

 private:
  static const std::string *intern(std::string_view s);
  static const std::string *empty_ptr();
  const std::string *p_;
};

// A set of lexical / macro-introduction scopes (Racket sets-of-scopes
// model), interned: each distinct set exists once, and adding, removing or
// flipping a scope is memoized, so the copies of a large subtree that
// expansion makes share their sets and compare them by pointer.
class ScopeSet {
 public:
  ScopeSet();
  void add(ScopeId s);
  void remove(ScopeId s);
  void flip(ScopeId s);
  bool contains(ScopeId s) const;
  bool is_subset_of(const ScopeSet &other) const;

  size_t size() const;
  bool empty() const;
  const std::vector<ScopeId> &raw() const;

  bool operator==(const ScopeSet &other) const { return rep_ == other.rep_; }

  struct Rep;

 private:
  const Rep *rep_;
};

// Hygienic syntax tree node carrying source span, grammar symbol, ScopeSet,
// and Racket-style key-value syntax properties.
struct SyntaxObj : public gc {
  uint64_t node_id = 0;
  // While an evaluation is recorded: the expansion step that introduced this
  // node (0 for a node from the source), kept by every copy (Step 13 R3).
  uint32_t derived_step = 0;
  Str symbol;
  Str text;
  int line = 0;
  int col = 0;
  // Position just past the node's source text (0 when unknown, e.g. for nodes
  // built by macros rather than parsed).
  int end_line = 0;
  int end_col = 0;
  int rule_index = -1;
  parse::CoreRuleMeta core;
  // Macro provenance: the innermost expansion that produced (or contained)
  // this node and that macro's call site, then the expansions enclosing that
  // call (outermost last), so each step can be reported as a note.
  Str origin_macro;
  int origin_line = 0;
  int origin_col = 0;
  struct Origin {
    Str macro;
    const char *file = nullptr;
    int line = 0;
    int col = 0;
  };
  std::vector<Origin, parse::GcAlloc<Origin>> outer_origins;
  // Introduced by a macro template (`parse_template`): its own position is
  // relative to the template text, so the expansion that introduces it gives
  // it the macro call's range (FL-11), unless the macro `located` it
  // explicitly (`stx_copy_loc`). LSP lookups prefer the user's own nodes.
  bool synthetic = false;
  bool located = false;
  // How diagnostics name this node's role (`stx_describe`): e.g. "operand of
  // 'not'" on the `if` a `not` macro generates, used instead of "condition of
  // 'if'". Not inherited by children.
  Str description;
  // Source file of an imported module or `.lang` (interned; see `intern_file`).
  // Null for the program being evaluated (`diag::main_file_name()`).
  const char *file = nullptr;
  bool is_terminal = false;
  ScopeSet scopes;
  // Syntax properties (`syntax_property`): a few per node at most.
  struct Props {
    using Entry = std::pair<Str, int64_t>;
    std::vector<Entry, parse::GcAlloc<Entry>> entries;
    using iterator = decltype(entries)::iterator;
    using const_iterator = decltype(entries)::const_iterator;
    iterator begin() { return entries.begin(); }
    iterator end() { return entries.end(); }
    const_iterator begin() const { return entries.begin(); }
    const_iterator end() const { return entries.end(); }
    bool empty() const { return entries.empty(); }
    iterator find(const Str &k) {
      for (auto it = entries.begin(); it != entries.end(); ++it)
        if (it->first == k) return it;
      return entries.end();
    }
    const_iterator find(const Str &k) const {
      for (auto it = entries.begin(); it != entries.end(); ++it)
        if (it->first == k) return it;
      return entries.end();
    }
    size_t count(const Str &k) const { return find(k) != end() ? 1 : 0; }
    int64_t &operator[](const Str &k) {
      if (auto it = find(k); it != end()) return it->second;
      entries.emplace_back(k, 0);
      return entries.back().second;
    }
  };
  Props props;
  std::vector<SyntaxObj *, parse::GcAlloc<SyntaxObj *>> children;

  static uint64_t next_node_id();
  static SyntaxObj *from_cst(const parse::CstNode *cst);

  SyntaxObj *clone() const;
  // A copy of this node alone, with no children.
  SyntaxObj *clone_shallow() const;
  SyntaxObj *add_scope(ScopeId s) const;
  SyntaxObj *flip_scope(ScopeId s) const;
  // Explicit hygiene escape (datum->syntax): replace scopes on this subtree.
  SyntaxObj *with_scopes(const ScopeSet &s) const;
  // Records the expansion of macro `macro_name` at `call` on the subtree:
  // nodes lacking an origin get this one (with `call`'s own provenance as the
  // enclosing steps), nodes without a `file` get `call`'s, and template nodes
  // (`synthetic`, or without a position) get `call`'s range.
  SyntaxObj *with_origin(std::string macro_name, const SyntaxObj *call) const;
  // Marks this subtree as template-introduced (in place).
  void mark_synthetic();
  // Sets `file` on this subtree (in place).
  void set_file(const char *f);
  // Returns a stable, process-lifetime copy of `path` for `SyntaxObj::file`.
  static const char *intern_file(const std::string &path);
};

void dump_syntax(const SyntaxObj *stx, FILE *fp = stdout, int indent = 0);

// Where a diagnostic about `node` is reported (its own position and file).
inline diag::SourceRange range_of(const SyntaxObj *node) {
  if (!node) return {};
  return diag::SourceRange{node->file, node->line, node->col, node->end_line, node->end_col};
}

// "in expansion of 'M'" notes for `node`'s macro provenance, innermost first
// (interposition hooks are not named).
std::vector<diag::Diagnostic> expansion_notes(const SyntaxObj *node);

// The construct the user wrote that produced `node`: for a node a macro
// template introduced, the outermost macro of its expansion chain (`case`,
// `not`, `**`); "" for the user's own nodes.
std::string user_construct(const SyntaxObj *node);

// The name a form macro is reported under: its first keyword (the first
// terminal among the form's children, e.g. `case`, `not`, `**`), else its
// production name.
std::string form_display_name(const SyntaxObj *form);

// Hygienic lexical binding environment using Flatt's maximal-subset rule:
// a reference with `use_scopes` resolves to the unique binding with the same
// name whose `binding.scopes ⊆ use_scopes` and whose `binding.scopes.size()`
// is maximal.
template <typename T>
class BindingEnv {
 public:
  struct Entry {
    ScopeSet scopes;
    T value;
  };

  void bind(std::string name, ScopeSet scopes, T value) {
    auto &entries = table_[std::move(name)];
    for (auto &e : entries) {
      if (e.scopes == scopes) {
        e.value = std::move(value);
        return;
      }
    }
    entries.push_back(Entry{.scopes = std::move(scopes), .value = std::move(value)});
  }

  // Calls `f(name)` for each name with a binding visible from `use_scopes`.
  template <class F>
  void for_each_visible(const ScopeSet &use_scopes, F &&f) const {
    for (const auto &[name, entries] : table_) {
      for (const auto &e : entries) {
        if (e.scopes.is_subset_of(use_scopes)) {
          f(name);
          break;
        }
      }
    }
  }

  std::optional<T> resolve(const std::string &name, const ScopeSet &use_scopes) const {
    auto it = table_.find(name);
    if (it == table_.end()) return std::nullopt;

    const Entry *best = nullptr;
    bool ambiguous = false;
    for (const auto &entry : it->second) {
      if (!entry.scopes.is_subset_of(use_scopes)) continue;
      if (!best || entry.scopes.size() > best->scopes.size()) {
        best = &entry;
        ambiguous = false;
      } else if (entry.scopes.size() == best->scopes.size() && !(entry.scopes == best->scopes)) {
        ambiguous = true;
      }
    }
    if (!best || ambiguous) return std::nullopt;
    return best->value;
  }

 private:
  std::unordered_map<std::string, std::vector<Entry>> table_;
};

}  // namespace langwb::syntax
