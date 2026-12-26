# Step 23 — Complete `match`, and `head` of Nothing: **No Silent Wrong Answers**

> **Goal:** a pattern means what it says, at any depth, in minilang, MLite
> and Own; and taking the head of an empty list is an error, not a 0.
>
> **Status: planned (2026-12-26).** Nothing is built. The results below
> are from `e420f8b9` and a scratch copy of it.

From the ROADMAP's *Deferred* list: nested patterns, negative and string
literals, and `head([])`. Looking into them turned up patterns that are
accepted today and mean something else, which come first.

---

## 0. Why

These run, and give the wrong answer without a word:

| Program | Prints | Should print |
|---|---|---|
| `match false { true => 1, false => 0 }` | 1 | 0 |
| `match Some(Some(1)) { Some(None) => 1, _ => 2 }` | 1 | 2 |
| `match Cons(1, Cons(2, Nil)) { Cons(h, Nil) => h, _ => 0 }` | 1 | 0 |
| `match P(1, 2) { P(a, a) => a }` | 2 | an error |
| `head(tail([1]))` | 0 | an error |

- **`true` and `false` are taken as variables,** in minilang, MLite and Own
  alike, so the first arm always wins.
- **A constructor inside a pattern is taken as a variable** in minilang,
  though the README says a capitalized name never is. MLite and Own reject
  it as a syntax error.

And these are syntax errors: `Some(Some(v))`, `-1`, `"a"`, `2.5`,
`{x: {y: b}}`, `[a, b | t]`.

## 1. What Exists

Each language has its own grammar and lowering for patterns, all to the
same shape: an `if` per arm on the matched value `__m__`, the later arms in
its `else`.

| Language | Where | Patterns |
|---|---|---|
| minilang | `match_expr`, `src/workbench/workbench.cc` (C++) | integer, variable, `C(x, _)`, `[]`, `[h \| t]`, `{x, y: z}` |
| MLite | `case_arm_lower`, `examples/langs/mlite.lang` | integer, variable, `C(x, _)` |
| Own | `own_arm_lower`, `examples/langs/own.lang` | the same as MLite |

They share the primitives `variant_matches`, `variant_field` and
`match_failure`. So completing minilang's `match` does **not** complete the
others: this is three pieces of work, and Own's is the hard one.

## 2. The Rules

```text
pat : integer | -integer | "string" | true | false
    | name | _
    | C | C(pat, …)
    | [] | [pat | pat] | { x, y: pat }        (minilang only)
```

- **A capitalized name is a constructor at any depth.** An unknown one is an
  error at its own place in the pattern, as at the top now.
- **`true` and `false` are literals,** never variables.
- **A name may appear once in a pattern** (`_` any number of times).
- **Arms are tried in order,** and a value no arm takes fails at run time,
  as now.
- **Types are as strict as now.** Matching a value that may be a number
  with a constructor is an error (`value matched by 'match' must be O, got
  int64`), and so is a string literal on a number. At depth, that means a
  field holding `Some(5)` in one place and `Some(None)` in another can't be
  matched by `Some(None)`.
- **`head`, `head_str`, `head_bool` and `head_list` of an empty list stop
  the program:** `langwb: head of an empty list`, status 1, as a value of
  the wrong type does now. `head_tag` stays -1, which is how to ask.

## 3. The Lowering

The obvious lowering of a nested pattern is an `if` inside an `if`. The
later arms are then needed in both `else`s, so they are copied, once per
level, and copies of copies grow quickly. Tried by hand in minilang:

| | Shape | Result |
|---|---|---|
| (a) | nested `if`s, the later arms copied | right; code grows |
| (b) | later arms in a local function, called from each `else` | right; in Own that function captures variables, which are then moved or lent |
| (c) | one test for the whole pattern, `if (if A then B else false) then …`, then the bindings | right; nothing copied |

**(c), for minilang and MLite.** The analysis still knows what the fields
hold: it was right for `Add(Num(x), Num(y))` beside `Neg` and `Num`, and
for a string field beside an integer one.

**Own is open** (§5, question 1). Its checker finds what an arm borrows or
moves by looking for `variant_field(__m__, …)` on a *variable*
(`own_binds_borrowed_part`, `own_shell_frees`). A field of a field is
neither recognized nor, when moved out, are the shells around it freed.

## 4. `head`: What Relies on 0

Measured in a scratch copy where the four `head`s fail: 30 tests of 1761
fail, all on Own programs with closures or parallel maps. The goldens don't
change. The cause found is one line of Own's checker, not any program:

```text
for_syntax own_borrow_kind => fn(rhs, moved) => own_nth(own_find(moved, own_unwrap(rhs), 0), 4);
```

When nothing is recorded for the variable, `own_find` returns the empty
list, and `own_nth` reads past its end and gets 0, which happens to mean
"not a borrow". It needs to say so itself. More such lines may show once
this one is fixed, as the first failure ends the run.

**At compile time the message has no place.** A macro that takes `head([])`
ends the whole compilation with no line number, and in the LSP it reads
`evaluation of this document crashed`. It should be an error at the macro's
use, naming the helper.

## 5. Open Questions (before M0)

1. **How does Own lower a nested pattern?** Candidates: teach the checker
   that a field of a field is a place, with (c); or bind each level to its
   own hidden variable, as if the program had written nested `match`es,
   with (a) and a limit on size. Leaning to the second: it needs nothing
   new from the checker, and the hand-written form works today.
2. **Is `head` free to move?** It is registered as having no effect, so an
   unused or repeated call can be removed. Can one be moved above the
   `is_nil` test that guards it? That must be ruled out before it can fail.
3. **`tail([])`?** It gives `[]` today. Leaning to keep: it is often
   harmless, and it wasn't measured. Measure it in M0.
4. **Floats?** `2.5` as a pattern is easy and rarely wise. Leaning to leave
   it out, with an error that says to use `if`.
5. **`[a, b | t]`?** It is `[a | [b | t]]`, so it is nearly free once
   patterns nest. Leaning to include it, in minilang.

## 6. Target Programs (Written First)

| Program | Shows |
|---|---|
| `examples/minilang/simplify.ml` | an expression simplifier: `Add(Num(0), e)`, `Mul(Num(1), e)` |
| `examples/mlite/tokens.mlite` | strings and negative numbers in patterns |
| `examples/own/rebalance.own` | a nested pattern that moves inner parts out and frees every shell, and one that borrows them |

And one table of small patterns, run in all three languages, so they can't
drift apart: each literal, a constructor in each position, arms in either
order, a repeated name, an unknown constructor.

## 7. Milestones

| | Work | Done when |
|---|---|---|
| **M0** | Answer §5's questions by spikes; the target programs | Own's lowering is chosen, on a program that moves and one that borrows |
| **M1** | The silent ones: `true`/`false`, a constructor taken for a variable, a repeated name, `head`; the compile-time message | every row of §0 is right or an error, in all three languages |
| **M2** | Nested patterns and literals in minilang and MLite, by (c) | the first two target programs run, under the JIT and as binaries |
| **M3** | The same in Own | `rebalance.own` leaks nothing and passes the oracle, and its bad twin is rejected |
| **M4** | Random patterns against an interpreter, in all three; README, manual, tutorial, ROADMAP | no wrong answers; planted bugs are caught |

M1 is worth having even if the rest isn't done. In minilang it can reject a
nested constructor with a message until M2 accepts it.

**Stop after M2** if M0 finds no lowering for Own that keeps its rules
simple: Own would keep one-level patterns, which it already reports as an
error, not a wrong answer.

**What may break:** a program that names a pattern variable `true`, or with
a capital inside a constructor pattern. Such a program is probably already
wrong. The examples and the suite will show.

## 8. Left Out

- **Reporting a `match` that misses a case.** Useful, and the analysis knows
  which constructors arrive, but it is a rule of its own.
- **Testing a record's shape at run time** (`{x}` against a value that may
  have no `x`). What it should mean is a design question.
- **`or` patterns, guards, and naming a whole match** (`x as Some(_)`).
- **A decision tree** (testing each field once): the arms are tried in
  order. LLVM may merge the repeated tests; no one has needed more.
