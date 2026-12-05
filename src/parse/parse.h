#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gc/gc.h"
#include "gc/gc_cpp.h"

struct BinaryTables;
struct D_ParseNode;
struct D_Parser;

namespace langwb::parse {

// Core form identity & child-role metadata attached to grammar rules via `core(...)`.
// Expander, interposition hooks, name resolution, and IF1 lowering dispatch on
// this metadata rather than literal minilang surface token text.
enum class CoreFormKind : uint8_t {
  None = 0,
  Let,          // bind, rhs, body
  LetRec,       // bind, rhs, body (binder visible in both rhs and body)
  Lambda,       // bind (params), body
  If,           // test, then_b, else_b
  App,          // fn, args
  BinOp,        // lhs, op, rhs
  Paren,        // inner
  Record,       // fields
  Field,        // obj, field
  Datum,        // integer literal
  String,       // string literal
  Ident,        // identifier
  PassThrough,  // single-child transparent wrapper (e.g. expr -> custom form)
  Seq,          // block / sequence of statements (inner = stmts list)
  Define,       // definition inside a Seq (bind, rhs)
  UsingSyntax,  // lexically scoped syntax region (bind = ext name, body = raw_block)
  Amb,          // GLR ambiguity node (children = parse alternatives)
  Assign,       // local variable assignment (lhs = target ident, rhs = value)
  SetField,     // mutable record field assignment (obj, field, rhs)
  While,        // loop (test, body)
};

struct CoreRuleMeta {
  CoreFormKind kind = CoreFormKind::None;
  int8_t bind = -1;
  int8_t rhs = -1;
  int8_t body = -1;
  int8_t test = -1;
  int8_t then_b = -1;
  int8_t else_b = -1;
  int8_t fn = -1;
  int8_t args = -1;
  int8_t lhs = -1;
  int8_t op = -1;
  int8_t inner = -1;
  int8_t fields = -1;
  int8_t obj = -1;
  int8_t field = -1;
  // `core(define|let|letrec, ..., const)`: the binder cannot be assigned.
  bool is_const = false;
  // `core(..., exclusive)` (Step 16, M2): the language promises that at most
  // one of an ambiguity's readings type-checks when every alternative is
  // marked, so Tier 3 may decide many such ambiguities with one analysis.
  bool exclusive = false;

  bool operator==(const CoreRuleMeta &) const = default;
};

const char *core_form_name(CoreFormKind kind);
bool is_core_form_name(std::string_view name);
// `why`, when set, says what is wrong with a spec it rejects (FO-12).
bool parse_core_annotation(std::string_view spec, CoreRuleMeta *out, std::string *why = nullptr);

// Exception-free Boehm GC allocator for STL containers holding GC pointers.
template <typename T>
struct GcAlloc {
  using value_type = T;
  GcAlloc() noexcept = default;
  template <typename U>
  GcAlloc(const GcAlloc<U> &) noexcept {}
  T *allocate(std::size_t n) {
    void *p = GC_MALLOC(n * sizeof(T));
    if (!p) std::abort();
    return static_cast<T *>(p);
  }
  void deallocate(T *, std::size_t) noexcept {}
  template <typename U>
  bool operator==(const GcAlloc<U> &) const noexcept {
    return true;
  }
};

// A GC-allocated object whose destructor runs when it is collected, like
// `gc_cleanup`, but registered with *unordered* finalization
// (`GC_register_finalizer_no_order`). `gc_cleanup`'s ordered finalization
// makes every collection mark from each finalizable object, which with
// hundreds of thousands of syntax and CST nodes dominated an evaluation's
// time (Step 13 M0), and warns about cycles among them (FL-16). Ordering is
// not needed here: these destructors only release the malloc'd storage of
// their own strings and maps, and never touch another GC object.
struct GcFinalized : public gc {
  GcFinalized() { register_self(); }
  GcFinalized(const GcFinalized &) : gc() { register_self(); }
  GcFinalized &operator=(const GcFinalized &) { return *this; }
  virtual ~GcFinalized() {
    if (void *base = GC_base(this)) GC_register_finalizer_no_order(base, nullptr, nullptr, nullptr, nullptr);
  }

 private:
  void register_self() {
    if (void *base = GC_base(this)) {
      GC_register_finalizer_no_order(base, cleanup,
                                     reinterpret_cast<void *>(reinterpret_cast<char *>(this) -
                                                              static_cast<char *>(base)),
                                     nullptr, nullptr);
    }
  }
  static void GC_CALLBACK cleanup(void *obj, void *displ) {
    reinterpret_cast<GcFinalized *>(static_cast<char *>(obj) + reinterpret_cast<std::ptrdiff_t>(displ))
        ->~GcFinalized();
  }
};

// Concrete syntax tree node produced by an in-memory DParser grammar.
// GC-allocated so it can live seamlessly alongside IFA and DParser objects.
struct CstNode : public GcFinalized {
  std::string symbol;
  std::string text;
  int line = 0;
  int col = 0;
  // Position just past the node's text (same line/column conventions).
  int end_line = 0;
  int end_col = 0;
  int rule_index = -1;
  CoreRuleMeta core;
  bool is_terminal = false;
  std::vector<CstNode *, GcAlloc<CstNode *>> children;
};

void dump_cst(const CstNode *node, FILE *fp = stdout, int indent = 0);

// A decision the parser made by itself (DParser's D_Disambiguation): which
// derivation of a span it kept, or which reduction it refused, and why.
// Positions are in the parsed text (1-based lines, 0-based columns, like a
// CstNode's).
struct ParseChoice {
  // operator-priority, rule-priority, deep-priority, greediness, height,
  // stack-priority (DParser's D_DisambiguationKind).
  std::string kind;
  // Production and rule text of what was kept: for rule-priority, the child
  // that could not appear there; empty for operator-priority.
  std::string kept, kept_rule;
  int kept_index = -1;
  std::string dropped, dropped_rule;
  int dropped_index = -1;
  int kept_priority = 0, dropped_priority = 0;
  std::string child;  // rule-priority: "left" or "right" (the child that could not appear there)
  int line = 0, col = 0, end_line = 0, end_col = 0;
  std::string text;  // the span's text (its first line, shortened)
};

// While one is alive, DynamicGrammar's parses report their decisions into
// `choices` (each distinct decision once). Used only while recording.
class ScopedParseChoices {
 public:
  ScopedParseChoices();
  ~ScopedParseChoices();
  ScopedParseChoices(const ScopedParseChoices &) = delete;
  ScopedParseChoices &operator=(const ScopedParseChoices &) = delete;
  void clear();
  void add(ParseChoice c);
  std::vector<ParseChoice> choices;

 private:
  ScopedParseChoices *prev_;
  std::unordered_set<std::string> seen_;
};
ScopedParseChoices *active_parse_choices();

// Compiles a DParser grammar from an in-memory string into relocatable binary
// tables and parses input strings into a CstNode tree.
// A note for a syntax error blamed on reserved word `word` ("" for none):
// the workbench installs one that points at `use primitive` when the word
// is a primitive's name (Step 15 M1).
using ReservedWordNote = std::string (*)(std::string_view word);
void set_reserved_word_note(ReservedWordNote fn);
// While one is alive, the text parsed is a language's own code (a `.lang`
// being loaded, a macro's `syntax_parse` template): only there does a
// syntax error get the reserved-word note.
struct ScopedLanguageParse {
  ScopedLanguageParse();
  ~ScopedLanguageParse();
  ScopedLanguageParse(const ScopedLanguageParse &) = delete;
  ScopedLanguageParse &operator=(const ScopedLanguageParse &) = delete;
};

class DynamicGrammar {
 public:
  DynamicGrammar() = default;
  ~DynamicGrammar();

  DynamicGrammar(const DynamicGrammar &) = delete;
  DynamicGrammar &operator=(const DynamicGrammar &) = delete;

  // `reserved`: words no regex terminal (an identifier) may match (FL-4).
  bool compile(std::string_view grammar_src, std::vector<std::string> reserved = {});
  bool is_reserved(std::string_view word) const {
    return reserved_.count(std::string(word)) != 0;
  }
  void set_rule_meta(std::string prod_name, int rule_index, CoreRuleMeta meta);
  CoreRuleMeta lookup_rule_meta(const std::string &prod_name, int rule_index) const;
  // The text of rule `rule_index` of `prod_name` (its right-hand side and
  // modifier), for explaining the parser's choices; "" when unknown.
  void set_rule_text(std::string prod_name, int rule_index, std::string text);
  std::string rule_text(const std::string &prod_name, int rule_index) const;

  // DParser's message when `compile` failed (e.g. "unresolved identifier: 'x'").
  const std::string &last_error() const { return last_error_; }
  CstNode *parse(std::string_view input, std::string_view start_symbol = {},
                 bool quiet = false, int line_offset = 0, int col_offset = 0) const;
  CstNode *parse_prefix(std::string_view input, size_t *out_consumed,
                        std::string_view start_symbol = {}, bool quiet = false,
                        int line_offset = 0, int col_offset = 0) const;
  bool parse_check(std::string_view input) const;
  // True when `sym` is a non-terminal usable as a `start_symbol`.
  bool has_start_symbol(std::string_view sym) const;

 private:
  BinaryTables *tables_ = nullptr;
  std::unordered_map<std::string, std::vector<CoreRuleMeta>> rule_meta_;
  std::unordered_map<std::string, std::vector<std::string>> rule_text_;
  std::string last_error_;
  std::unordered_set<std::string> reserved_;
  bool compile_tables(std::string &grammar_src);
  bool load_tables(unsigned char *buf, unsigned int buf_len);
  static int reject_reserved(void *new_ps, void **children, int n_children, int pn_offset,
                             D_Parser *parser);
  std::string syntax_error_suffix(const std::string &src, const char *err_pos) const;
  // After a failed parse: whether it succeeds (past `err_pos`) with no word
  // reserved, and if so the first reserved word it read as an identifier.
  bool blame_reserved(std::string &copy, int start_state, bool partial, const char *err_pos,
                      int *line, int *col, std::string *word) const;
};

}  // namespace langwb::parse
