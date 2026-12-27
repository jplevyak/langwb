# Step 23 — Complete `match`, and `head` of Nothing: **No Silent Wrong Answers**

> **Goal:** a pattern means what it says, at any depth, in minilang, MLite
> and Own; and taking the head of an empty list is an error, not a 0.
>
> **Status: M0 to M2 done (2026-12-26).** No pattern silently means
> something else any more, `head([])` fails, and minilang's and MLite's
> patterns nest. Own's are next.

From the ROADMAP's *Deferred* list: nested patterns, negative and string
literals, and `head([])`. Looking into them turned up patterns that are
accepted today and mean something else, which come first.

---

## 0. Why

Before M1 these ran, and gave the wrong answer without a word:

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

And these were syntax errors: `Some(Some(v))`, `-1`, `"a"`, `2.5`,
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
    | [] | [pat, …] | [pat, … | pat] | { x, y: pat }     (minilang only)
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
- **`head`, `head_str`, `head_bool`, `head_list` and `tail` of an empty list
  stop the program:** `langwb: head of an empty list`, status 1, as a value of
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

**Own: (d), the test of (c), then one level at a time** (decided in M0).
Own's checker finds what an arm borrows or moves by looking for
`variant_field(__m__, …)` on a *variable* (`own_binds_borrowed_part`,
`own_shell_frees`), so (c)'s field of a field would be missed. (a) and (b)
fail for another reason: once the outer `if` has moved a part out, the
later arms can't use it. So the whole pattern is tested first, which only
reads, and then taken apart as nested one-arm matches would be:

```text
# Node(Node(a, x, b), y, c) => body
if <whole test> {
  let __p0__ = left of __m__; let y = …; let c = …;
  { let __m__ = __p0__; let a = …; let x = …; let b = …; body }
} else { later arms }
```

A nested pattern that names nothing (`Some(None)`, `7`) is `_` after the
test, so what it matched is dropped as any unnamed part is. The checker
needs no change.

## 4. `head`: What Relies on 0

Measured in a scratch copy where the four `head`s fail: 30 tests of 1761
fail, all on Own programs with closures or parallel maps. The goldens don't
change. The cause found is one line of Own's checker, not any program:

```text
for_syntax own_borrow_kind => fn(rhs, moved) => own_nth(own_find(moved, own_unwrap(rhs), 0), 4);
```

When nothing is recorded for the variable, `own_find` returns the empty
list, and `own_nth` reads past its end and gets 0, which happens to mean
"not a borrow". It needs to say so itself. **It is the only one** (M0):
with that line fixed, all 1761 tests pass with the four `head`s failing,
and `tail` too.

**At compile time the message has no place.** A macro that takes `head([])`
ends the whole compilation with no line number, and in the LSP it reads
`evaluation of this document crashed`. It should be an error at the macro's
use, naming the helper.

## 5. Questions, and M0's Answers

1. **How does Own lower a nested pattern?** By (d), above. A prototype
   (about 70 lines of `own.lang`) was right on every program tried: moving
   parts out of two levels, dropping what isn't named, shared and mutable
   borrows, numbers. The oracle and scribbled frees agree, `rebalance.own`
   frees all 12 records, and `rebalance_bad.own` gets the errors a
   hand-nested match gets. The suite passes with it.
2. **Is `head` free to move?** No, so it may fail. "No effect" lets the
   compiler remove a `head` whose result is unused, and nothing moves one:
   IFA has no such pass, and LLVM sees an unknown function. An unused
   `head([])` may therefore not fail, as an unused `head` of the wrong type
   doesn't now.
3. **`tail([])`?** It should fail too. Nothing in the suite or the goldens
   relies on it, and `head` and `tail` are easier to explain alike.
4. **Floats?** Left out, with an error that says to use `if`.
5. **`[a, b | t]`?** Included, in minilang, as `[a | [b | t]]`.

## 6. Target Programs (Written First)

They waited in `tests/step23/` until their milestone, as the golden tests run
every file in `examples/`, and are now in the folders below.

| Program | Shows |
|---|---|
| `examples/minilang/simplify.ml` | an expression simplifier: `Add(Num(0), e)`, `Mul(Num(1), e)` |
| `examples/mlite/tokens.mlite` | strings and negative numbers in patterns |
| `examples/own/rebalance.own` | a nested pattern that moves inner parts out and frees every shell, and one that borrows them; `rebalance_bad.own` breaks the rules |

And one table of small patterns, run in all three languages, so they can't
drift apart: each literal, a constructor in each position, arms in either
order, a repeated name, an unknown constructor.

## 7. Milestones

| | Work | Done when |
|---|---|---|
| **M0** (done) | Answer §5's questions by spikes; the target programs | Own's lowering is chosen, on a program that moves and one that borrows |
| **M1** (done) | The silent ones: `true`/`false`, a constructor taken for a variable, a repeated name, `head` and `tail`; the compile-time message | every row of §0 is right or an error, in all three languages |
| **M2** (done) | Nested patterns and literals in minilang and MLite, by (c) | the first two target programs run, under the JIT and as binaries |
| **M3** (done) | The same in Own | `rebalance.own` leaks nothing and passes the oracle, and its bad twin is rejected |
| **M4** (done) | Random patterns against an interpreter, in all three; README, manual, tutorial, ROADMAP | no wrong answers; planted bugs are caught |

M1 is worth having even if the rest isn't done. In minilang it can reject a
nested constructor with a message until M2 accepts it.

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

---

## 9. Friction Log

### M0: the spike (2026-12-26)

- **PM-1 (fixed in M3, older than this step). Own leaks two records** in one small
  program: `f(Some(Some(7)))` and `f(Some(Some(5)))`, with `f` a match inside
  a match. Without the collector, the second pair isn't freed; either call
  alone frees everything. It is the same with the prototype and with
  today's Own.
- **PM-2 (done in M3). What the prototype skips:** the error for a wrong number
  of fields doesn't show the pattern as written, or point at the inner one.
  Rule 13 (must-use values) wasn't tried with nested patterns.

### M1: the silent ones (2026-12-26)

- **`true` and `false`** are literals at the top of a pattern, in all three
  languages. Inside one, they and (in minilang) constructors are an error
  until M2 and M3: `'None' can't be used inside a pattern: name the part,
  and match it in the arm`. A name given twice is an error at the second,
  in Own's `drop P(x, x)` too.
- **`head`, its variants and `tail`** of an empty list stop the program.
  Only `own_borrow_kind` had to change.
- **PM-3 (fixed). A failure at compile time ended the compiler.** A macro
  or check that took `head([])`, or whose `match` had no arm for its value,
  exited with no place given, and in the LSP the document "crashed". The
  runtime now hands the failure to the compiler
  (`_CG_wb_fail_hook`, `run_compile_time`), which reports it where the
  macro is used and goes on: `3:2: error: compile-time code failed here:
  head of an empty list`. It does not name the helper that failed. A
  `comptime(...)` expression runs as a program does, and its error still has
  no place.
- **PM-4 (fixed).** A form macro that reported an error of its own was
  followed by `form macro 'match_expr' failed`; that line is now only for
  one that gave no reason.

### M2: minilang and MLite (2026-12-26)

- **By (c), as planned.** Minilang's is one recursive walk (`MatchPattern`,
  `src/workbench/workbench.cc`), MLite's is written in MLite. A one-level
  pattern compiles to what it did: the LLVM code of `aot_cli.mlite` is byte
  for byte the same, and compile times are unchanged. One table of patterns
  is tested in both.
- **Lists.** `[a, b]` (exactly two) came with `[a, b | t]`. A list's elements
  carry their type at run time, so in a list `"x"` or `1` tests the type
  first, and an element of another type just doesn't match. A *name* still
  reads a number (`head`), so `[h | t]` on a list of strings stops the
  program, as before.
- **PM-5 (open). A constructor can't be matched inside a list:** nothing
  reads an ADT value back out of one. It is an error that says so.
- **PM-6 (fixed in M4). The tutorial's language** (`examples/tutorial/`)
  has its own copy of MLite's first pattern code: one level deep, and
  `true` is a variable there still.
- MLite has no floats, so a float pattern is a syntax error there, as a
  float is anywhere.

### M3: Own (2026-12-26)

- **By (d), as planned.** The table of patterns that minilang and MLite share
  now runs in Own too. An error points at the inner pattern and shows it as
  written. The hidden variables are named by their path (`__p_0_1__`).
- **Rule 13 needed nothing.** A must-use value inside a nested pattern gets
  the errors it gets in matches nested by hand, compared pair by pair.
- **PM-1 (fixed). A field that is a number in one value and a record in
  another was never freed:** `own_set_needs_free` took only sets that are all
  records. The drop's code already asked which it has. Not where rule 8
  shares one of the types: such a set isn't counted, so it is left unfreed.
- **PM-7 (fixed, older than this step). A match leaked its value's shell**
  when one arm took the value apart and another named it whole
  (`Add(a, b) => …, w => …`): the second moves the value, so the match was
  thought to own nothing at its end. Now `w`'s arm sets a flag, as `_`'s
  did, and the others free the shell. Found by `tests/pattern_random.py`,
  the M4 tester, written early.
- **PM-8 (fixed, older than this step). A `drop` that never ran.** In
  `match p { Item(x) => match q { Hold(_, r) => … } }`, the parts the inner
  match moves out of `q` were taken for parts of `p`, so `p`'s memory was
  freed and its `drop` skipped. Neither the checker nor the oracle saw it.
  `own_binds_owned_fields` now stops at an inner match. Found the same way.

### M4: random patterns (2026-12-26)

- **`tests/pattern_random.py`** writes programs of a few `match`es with
  random nested patterns, and values made to match or nearly match them, and
  compares with a small matcher of its own: which arm ran, what it named, and
  in Own what was dropped and freed. minilang's have lists and records too.
  A few run in the suite.
- **PM-9 (fixed, much older than this step, and not about patterns). A wrong
  answer, silently.** `size(Neg(Add(…)))` gave 1: the call went to the copy
  of `size` made for another constructor. IFA stops after 200 passes (100
  at the time) when it doesn't settle, and then runs one more pass so that calls it has just split
  are analyzed. It did so when it stopped *past* the limit, but not when a
  split fell *on* pass 100, one time in three for this program. The answer is
  now the same at every limit (`IFA_PASS_LIMIT`), which is tested.
- **PM-11 (fixed, as old). A crash with the same root:** the splitter may
  move a call back to a copy it had before, and doesn't count that as
  progress, so IFA could stop there with the copy never analyzed for that
  call. `size(Leaf)` then ran the copy made for `Hold`. One program in 5000.
  The last pass is now followed by a settling pass if it moved a call.
- **PM-10 (open). Why it doesn't settle:** the splitter moves a call to a new
  copy of a recursive function and back, every third pass
  (`IFA_DBG_CHURN=1`: `churn-evict`). It costs time only (about 40 ms here at 100
  passes, the limit then; it is 200 now); `simplify.ml` and `dag_split.own` do it too.
- **The tutorial's step 2** now has MLite's own `case` code, and its test
  runs `tokens.mlite` as well (PM-6).
