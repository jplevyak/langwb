# Step 24 — Failure and Undo in Own: **All of It, or None of It**

> **Goal:** Own code can try something that may fail part way. If it
> fails, what it wrote is put back, and the program goes on as if it had
> not been tried. What can't be put back is an error before it runs.
>
> **Status: done, M0 to M4 (2026-12-27).** `try`, `fail` and `?` work, a
> failure undoes what was changed, and what can't be undone is an error. §9 to
> §13 say what was found and built. M5 (2026-12-28) added `?` in an expression,
> and M6 in a loop; a path that fails may use up a value the others keep (M6b).
> §14 has both.

The idea comes from Verse (Epic Games), where an expression can fail and an
`if` tries it: when any part fails, the changes made to variables are undone
(<https://verselang.github.io/book/08_failure>). There a function must
declare that it can fail (`<decides>`) and that its writes can be undone
(`<transacts>`). Own would infer both.

---

## 0. Why

Today a program that changes two things or neither saves, tests and restores
by hand. It is easy to get wrong: a field forgotten in the restore is silent.

```text
fn withdraw(a, k) { a.n = a.n - k; if a.n < 0 { Failed } else { Ok(0) } }

fn move_money(a, b, k) {
  let sa = a.n; let sb = b.n;
  let ok = match withdraw(a, k) {
    Failed => false,
    Ok(x) => match deposit(b, k) { Failed => false, Ok(y) => true }
  };
  if ok { 1 } else { a.n = sa; b.n = sb; 0 }
}
```

With this step:

```text
fn withdraw(a, k) { a.n = a.n - k; if a.n < 0 { fail } }

fn move_money(a, b, k) {
  try { withdraw(a, k)?; deposit(b, k)?; } then { 1 } else { 0 }
}
```

## 1. What Programs Show Today

| Tried | Result | So |
|---|---|---|
| the program above, by hand | right | a target program, and what the step must beat |
| save a list with `copy`, put it back on failure | right | saving by copying works for plain values |
| the same for a field with a `drop` (`File`) | `close a` printed **twice** | a value with a `drop` can't be saved by copying (§3) |
| a function giving a number or `Failed` | `match` rejects it | the result needs a wrapper: `Ok(v)` or `Failed` (§4) |
| `analysis_effect_*` on a call that prints | **0 effects** (`analysis_is_pure`: false) | output isn't visible as an effect; new workbench work (§3) |
| 2000 attempts on a list that grows to 2000 | 65 ms with copies, 2 ms without; 2 ms saved by sharing it (rule 8) | share what can be shared, copy the rest (§4) |

Also `if { let a = f(); a > 0 } { … }` is already a program (a block as the
test), so the form needs a word of its own.

## 2. The Language

- **`fail`** gives up. It has no value, so it fits where any value does.
- **`f(x)?`** calls a function that may fail; if it does, so does the code
  around it. A call that may fail with no `?` is an error, and so is `?`
  on one that can't. Which functions may fail is inferred and shown on
  hover; the `?` is so a reader sees where control may leave.
- **`try { … } then { … } else { … }`** tries the first block. The names it
  binds are visible in `then`, not in `else`. Without `then` or `else`,
  nothing is done there. Only the first block is undone: a failure in `then`
  belongs to the code around the `try`.
- `fail` and `?` are allowed in a `try` and in a function's body. One that
  can leave `main`, a task or a `drop` is an error. In a closure it leaves the
  closure (M4).
- **Failure isn't a trap.** A division by zero or a failed `match` still
  stops the program, as in Verse, whose run-time errors can't be caught.

## 3. The Rule

**Rule 14.** What a `try` may do before it fails must be possible to undo.

| In a `try` | |
|---|---|
| assign an outside variable, or a field, of numbers, booleans or strings | undone |
| write an outside record that can be copied (no `drop`, no `must`, no cell handle) | undone |
| write one that can't | error at the write, with the reason |
| move or drop an outside value | error: do it in `then` |
| `set` a cell | undone; rule 10 already rejects a race on it |
| `lock`, `scope` or `spawn` | error: others could see what is then undone. A `try` inside a `lock` is fine, and so is calling a function with a `scope` (§12) |
| print | error: do it in `then` or `else` |
| make values, and drop them | fine: a failure drops what the `try` made |

- "Outside" is decided by scope, through calls: what a call writes is known
  by its parameters' modes and its effects.
- **Must-use values (rule 13) follow without more work,** if a failure leaves
  by the ordinary ends of scopes: a `Tx` begun in a `try` that may then fail
  is dropped on that path, which rule 13 already rejects.
- The rule is stricter than needed: a print after the last thing that can
  fail would be safe. Start strict; it can be relaxed later without breaking
  programs.

Verse's pages don't say what happens to output in an attempt that fails.
Here it is an error, so the question doesn't arise.

## 4. How It Works

**Leaving.** Own has no unwinding, and this adds none. A function whose own
body has a `fail` or a `?` outside a `try` returns a hidden variant,
`OwnOk(v)` or `OwnFailed`, and `?` is a `match` on it with the rest of the
block in its arm:

```text
{ let a = f(x)?; g(a) }   →   match f(x) { OwnFailed => OwnFailed, OwnOk(a) => OwnOk(g(a)) }
```

That is what a program writes by hand today, so moves, drops, frees, borrows
and rule 13 need nothing new. Which functions these are is seen in their
text; which *calls* reach one is known by the type of the result, so it works
through closures and parameters too. A call whose result may be an `OwnOk`
with no `?` is the error of §2.

It costs an allocation and a free for each call that succeeds, about 35 ns.
`OwnFailed` is a constant.

**Undoing.** A value has one owner, so what a `try` can change is what it
names, and what it reaches from there. Before the `try`, each outside place
it may write is saved in a hidden variable; on failure the saved value is put
back, and on success dropped. A place is saved the cheapest way it can be:

| The field or variable written holds | Saved by |
|---|---|
| numbers, booleans, strings | its value |
| records nothing writes, with no `drop` (rule 8) | one more holder: no copy |
| other records that can be copied | `copy` |
| anything else | not saved: rule 14's error |

Nested `try`s need nothing special: the outer one saved first.

**Which places.** A new query, `analysis_effect_fields(n, i)`, gives the
fields effect `i` writes. With the groups an outside variable may be
(`analysis_value_group`), that names `a.n`, or `b.from.n` through a call that
is given `b`.

**Output.** Another, `analysis_call_primitives(n, direct)`, names the impure
primitives a call may reach (`println`), or that its targets call themselves.

## 5. Open Questions

Those M0 was for are answered in §9. Left for the milestones:

1. **`?` in a loop or inside an expression.** `while c { f()?; }` has to leave
   the loop, which a `match` around the rest of a block doesn't do: M1 needs a
   variable the loop's test reads. It has one since M6a (§14). `g(f()?)` is bound
   first (M5).
2. **A path through a recursive type.** For a node deep in a tree the place
   isn't one field but any, so the whole tree is saved. Is that often enough
   to matter?

## 6. Target Programs (Written First)

In [`examples/own/m0_failure/`](../examples/own/m0_failure/). All but
`move_money_bad.own` (M3) do what the table says.

| Program | Expected |
|---|---|
| `move_money.own`: two accounts, either call can fail | both change or neither |
| `move_money_bad.own`: a print, a move, a `drop` and a `lock` in a `try` | an error at each, with its reason |
| `parse.own`: a parser that tries one rule, then another, putting its position back | runs |
| `try_nested.own`: a `try` in a function called in a `try` that fails later | the inner one's writes are undone too |
| `try_owned.own`: values with a `drop` made before the failure | each dropped once |
| `try_tx_bad.own`: a must-use value begun, then a failure | rule 13's error |
| `calc.own` (M5): sums, products and brackets, with `?` inside expressions | runs |

`parse.own` is the test of whether this is pleasant to use.

## 7. Milestones

| | Work | Done when |
|---|---|---|
| **M0** (done) | A spike on five questions (§9); the target programs; `move_money` lowered by hand as §4 says | questions 1 and 2 are answered, and the step goes on or stops |
| **M1** (done, §10) | FV-3 (§9). `fail`, `?` and `try`, for attempts that write nothing outside; who may fail, inferred | `parse.own` without its position; an outside write is an error |
| **M2** (done, §11) | FV-1 and FV-2 (§9). Undo for variables, fields and cells, by value or by sharing | `move_money.own`, `parse.own` and `try_nested.own` run |
| **M3** (done, §12) | Rule 14 whole, with its messages; copied records; hover | every `_bad` program is rejected; OWN.md |
| **M4** (done, §13) | Random programs against a run-time check: the state after a failed `try` equals the state before. Closures that may fail | several hundred programs, none wrong or leaking |

M1 is worth having alone: failure without a result type to `match`.

## 8. Left Out

- **An undo log** (record each write as it happens): it costs only what is
  written, but an old value would have to be kept alive through every move
  and free until the attempt ends. Sharing covers most of what it would save.
- **Choice and backtracking:** a `try` fails once and doesn't ask for another
  answer.
- **Failing comparisons** (Verse's `x > 0` fails or gives `x`): Own's
  comparisons stay booleans.
- **Failure that carries a reason:** use a variant and `match`.
- **Atomicity between tasks:** a `try` is not a transaction in memory; mutexes
  are Own's answer.
- **minilang and MLite:** they share objects freely, so what an attempt can
  change isn't known from its names.

## 9. M0: What the Spike Found

1. **Which places to save: yes, closely enough.** With the query of §4 in a
   scratch build, `withdraw(&mut a, 5)` writes `Acct.n`, in the group of `a`
   and not of another account; `push(&mut s, 1)` writes `Stack.{items n}`;
   and `pay(&mut b, 1)`, which passes `b.from` and `b.log` on, writes those
   two and not `b.to`. The analysis already had the field at each write; it
   was left out of the summary. (Two accounts made at one place are one
   group: both are then saved, which costs a number each.)
2. **The unused value: there is none.** The first design had `fail` set a
   flag and give a value with no type. It doesn't work: the analysis copies a
   function by its callers, and in a copy that always fails nothing it returns
   has a type, an error wherever the result goes. `void` is a type and no
   better. The hidden variant of §4 has none of this. Written by hand in
   today's Own, results that are records with a `drop`, numbers and strings,
   and failures through two functions, all print the right thing, with and
   without the oracle, each file closing once. A must-use value lost to a
   failure is already rule 13's error: `'t' may not be finished`.
3. **Seeing output: yes.** The purity pass knows which primitives a function
   calls; per contour and through calls, a call of a function that calls one
   that prints says `println`.
4. **A `drop` that prints** is allowed, for a value the `try` made.
5. **The grammar fits.** `try`, `then` and `fail` as reserved words and `?`
   after an expression leave the output of all 69 programs in
   `examples/own/` unchanged. A `try`'s block needs items of its own, as a
   `scope`'s has: it may end in a `let`, whose name `then` uses.

**Bugs in today's Own,** found on the way. All are
fixed. FV-1 and FV-2 were in what saving by sharing does. Looking into FV-3 found
FV-4 to FV-9, and M2's random programs FV-10: of those, all but FV-7 (a crash of
the compiler) gave wrong answers.

- **FV-1 (fixed). A leak.** `let l = Cons(1, Nil); let old = l; l = Cons(2, l);`
  leaves one record unfreed; so does the same through a field.
- **FV-2 (fixed). A false alarm in the oracle.** `let old = s.items; push(s, 2);` is
  right and runs, but `OWN_ORACLE=1` stops it: `a shared value written:
  's.items'`.
- **FV-3. A leak of strings.** With `type Res = Ok(v) | Failed;`, a string
  taken out of an `Ok` isn't freed when another `Ok` in the program holds a
  number or a record. It matters more here, where every result that can fail
  is one type.
  *Fixed*, with FV-4.
- **FV-4 (fixed). A string freed while in use,** in code given a string by one
  call and a number or a record by another (`fn id(x) { x }`,
  `fn wrap(x) { Ok(x) }`). A call lends a string, which is counted, and gives a
  record away; where a parameter might be either, the code did what is right
  for a record, so the string was let go once too often. Now such a function
  takes a count of a string on entry and owns what it has either way, its
  drops ask which it is (`value_is_string`), and a place that holds only
  copied values (strings, handles and numbers) is counted. Of 60 random
  programs of this shape (`tests/own_mixed_random.py`) 4 were right before, and
  all are now.
- **FV-5 (fixed). A shared record freed while in use,** when a function given
  it moved it on one path and not another: both its drop flag and its count
  let it go.
- **FV-6 (fixed). A record freed while in use,** when a parameter was moved
  on two paths and not on a third: only the last move set its drop flag.
- **FV-7 (fixed). The compiler ran out of stack** on a function with some 15
  `match`es or `if`s in a row: the checker's list of moves doubled at each.
- **FV-8 (fixed). A `drop` run twice,** when a function moves a parameter on a
  path none of its calls reaches: the callers dropped it, and so did its flag.
- **FV-9 (fixed). The same between calls,** when one call reaches the move and
  another doesn't. Now a parameter with a drop flag is its function's in
  every call, so using the value after such a call is an error.
- **FV-10 (fixed). A string freed while in use,** when a call is given it by a
  block or a branch (`println({ let c = 1; s })`) or by a path of two fields or
  more (`println(a.b.name)`), or when `copy` made it (`let y = copy(s)`). The
  call or the new name let go of a count it had not taken.

Left as found, none a wrong answer: `let a = A(A(shared(3))); set(a.v.v, 4);`
(one constructor holding both itself and a cell) leaks two records; a record read straight off a call,
`f(x).v.k`, is not freed; a closure that returns a string it keeps
(`fn f(x) { || x }`) leaks it when another use of `f` keeps a record; and
`OWN_ORACLE=1` refuses `get(r.v)` as `'r.v' is moved out and never put back`.

## 10. M1: What Was Built

`fail`, `f(x)?` and `try`, as §2 has them, in `own.lang` alone.
`try_owned.own` and `try_tx_bad.own` do what §6 says; `parse_m1.own` is
`parse.own` with its position passed and returned. Different from the plan:

- **`then` is not inside the attempt.** §4's nesting put it there, where the
  names are in scope. But then `then { commit(t) } else { rollback(t) }`, the
  use this is for, is an error: `t` seems used up before the `else`. The
  attempt's result holds the names `then` uses instead. The price: a name
  bound to a borrow can't go to `then`, and two names or more cost an
  allocation each.
- **`?` on a call that can't fail is an error,** not a warning: what `?`
  becomes needs a result to look at.
- **Rule 14 so far:** no outside write or move, directly, through a call, a
  closure or an alias; no `lock` or `scope` written in the `try`. Left for M3:
  output, and a `lock` in a function the `try` calls.

Still to do here: `?` in a loop. (In an expression: M5, §14.)

## 11. M2: What Was Built

`move_money.own`, `parse.own` and `try_nested.own` run. Before a `try`, each
outside place its first block may write is saved; a failure puts them back. The
design of §4 held, with these additions:

- **Saving a place is a use of it.** A variable dropped before the `try` and
  assigned in it is an error, as any other use would be.
- **A place must be there before the `try`.** `h.o = W(1); h.o.v = 2;` writes a
  place inside one it has just written, which is an error. So is a change inside
  a variant that may be another one, or in a tree (§5's question 2).
- **A variable that is a borrow** (`cur = &l`) is put back as a borrow.
- **By type, not by group.** Below a call's argument, a field is saved if a
  record of its type is written, so a call may save, or refuse, more than it
  has to.
- **Not yet undone:** a record the program writes elsewhere, which needs a copy
  (M3), and anything changed through a closure.

`tests/own_undo_random.py` compares random programs of nested `try`s with a
model that really rolls back: over 240 programs, no wrong state and no leak. It
is the start of M4.

## 12. M3: What Was Built

`move_money_bad.own` gets an error for each of its four mistakes, with the
reason. Rule 14 is whole:

- **Output is an error,** in the `try` or in anything it calls, a closure
  included: the message names the call and the primitive it reaches
  (`analysis_call_primitives`). Two exceptions: a `drop` that prints, for a
  value the `try` made (§3 allows it), and a `match` with no arm that fits,
  which stops the program.
- **A `lock` in a function the `try` calls is an error,** found by the call's
  effects on a mutex.
- **A `scope` in a function the `try` calls is allowed,** which §3 didn't plan.
  Its tasks end before the call does, so what they wrote is undone with the
  rest. One written in the `try` itself is still an error.
- **A record the program writes is saved by copying it.** So a `try` may now
  give `h.a` another record, and may change a record inside a variant or
  anywhere in a tree: the whole of the outside place is copied. The copy is made
  before each such `try`, whatever then happens, and costs what `copy` does.
- **Hover** on the name of a function that may fail, or on a call of one, says
  `May fail.` A language shows such a line by giving a node a property named
  `hover:<text>`.

What is still refused, with its reason:

- a place that holds a `drop`, a must-use value, a closure, a cell or a mutex;
- a parameter that is lent and given another record, or one that may hold one
  of several variants and is changed inside: its caller holds the value, and a
  copy can't be put where the caller has it. Put the `try` in the caller, or
  the value in a record's field;
- a change through a closure (allowed since M4).

**FV-11 (fixed): `copy` of a record that holds a string** gave the copy the same
string without counting it, so the string was freed twice, and could be read
after it was freed. It is older than Step 24.

**FV-12 (fixed after M4): a false rule 4 error where the analysis has no
types.** In `match &mut l { R(h, t) => { h.n = 1; f(t) } }` the write to `h`
was said to conflict with `t`, in a function nothing calls and also in one
whose calls never reach that arm. `h` borrows `l.h`, but the field's name came
from the types the analysis saw in `l`; with none, `h` borrowed all of `l`. The
name is now the one the constructor declares
(`syntax_constructor_field_name`).

**FV-16 (fixed after M4): a false error for a move in code that never runs.**
If the code of a function that does run only reads `x`, `x` counts as lent, and
`let y = if c { x } else { x }`, or storing `x`, in a branch no call reaches was
refused. Were it reached, `x` would be the function's to move. (An assignment
`y = x` there is still refused: whether one runs can't be told. Found by
`tests/own_mixed_random.py`, seed 811.) A borrow made with `&` is still one.

**FV-17 (fixed after M4): a value dropped by no one.** In `fn f(x, c) { if c > 1
{ x } else { File(7) } }`, called only with `c` 1, the analysis said that `f`
keeps `x`, so the caller didn't drop it; in `f`, the `x` that is returned has no
type, so neither did `f`. Rule 13 missed it too. A parameter is now kept only by
code where it has a type.

**FV-18 (fixed after M4): so was the value a field is read from,**
`f(File(1)).k`, when the call drops an argument too. Rule 13 missed it too.

`tests/own_undo_random.py` now replaces records, and changes a list of records
in place: 150 programs with the final generator, all right.

## 13. M4: What Was Built

- **A closure may fail,** as a function may: `|x| { may(x)?; x }`. Its calls
  need `?`, also where it is passed (`fn ap(f, k) { f(k)? }`).
- **What a closure changes is undone.** Its body is walked as if it were
  written where the closure is called or passed on, or where it is made if that
  is in the `try`; each outside place it may write is saved like any other. The
  save reads what the closure has borrowed, which rule 4 would refuse, but
  nothing can happen in between.
- **Still an error:** a change through a closure this function was given, or
  through one of several closures; through one that changes a name that is bound
  more than once in the function, or not visible at the `try`; and a value a
  closure keeps that is changed inside when it may be one of several variants
  (the closure has the old value, so no copy can take its place).

Found on the way:

- **Two holes in rule 14 (fixed).** A closure made before the `try` that uses up
  an outside value (`|k| { drop(f); 0 }`) could be called in it, and a `fn` in a
  block in a `try` wasn't looked into: there the value was dropped twice, and
  changes were not undone. A closure that calls another that changes something
  wasn't seen either.
- **FV-14 (fixed). A false rule 4 error** when the analysis splits a closure into
  copies, by what its calls give: each copy counted as a second mutable borrow.
  Older than Step 24, but closures that may fail met it often.
- **FV-13 (fixed after M4). Two leaks, with or without `try`.** A variable a
  closure assigns lives in a box of 16 bytes, which was never freed; now
  `variable_box(x)` gives it to Own, which frees it at the variable's end. And
  a closure of copies only (`|k| y + k`), or a local `fn` with captures, was
  never freed; now it is, at its scope's end. Both only when every use calls
  the closure or lends it, through other closures too. **Still leaked:** a
  closure of copies that is returned or stored, and the box of a variable it
  has (`fn cnt() { let n = 0; |k| { n = n + k; n } }`): that needs a count.
  A value that only a closure assigned to a variable was not dropped either.
- **FV-15 (fixed after M4). A caller's string freed while in use,** when a
  function's closure assigned the parameter that held it
  (`fn f(s) { let g = |k| { s = st(k); 0 }; g(3); }`). Such a parameter now gets
  a variable of its own.

**Random programs.** `tests/own_undo_random.py` makes closures that change, may
fail, are passed on, and are used in nested `try`s: 290 programs with
M4's checker, none with a wrong state, and 140 more once FV-13 was fixed, with
every closure and box counted too: none wrong, none leaking.

## 14. Plan: `?` in an Expression and in a Loop (M5, M6)

**Status: M5 and M6 are built (below).** Before, `?` in
a loop was an error that said what to write instead, the loop's body in a
function, and so was one in an expression. Both are common in ordinary code:

```text
fn sum(s) { term(s)? + term(s)? }
while more(s) { l = Cons(item(s)?, l); }
```

What already works: `f(x)?` as a statement, a `let`'s or an assignment's whole
value, a block's last value, and in the branches of an `if` or a `match`.

### What was tried

By hand, as the source Own would have after expansion:

| Tried | Result |
|---|---|
| A loop with a hidden flag its test reads, for a body that changes numbers or makes values with a `drop` | right: the failing turn's values are dropped once |
| The same, where a turn that fails first uses up an outside value (`rollback(t); fail`) | **wrong error:** `'t' was moved into 'rollback' in an earlier iteration of the loop` |
| The loop as a local `fn` that calls itself | 3,000,000 turns run; the outside value is still an error, and each variable the loop assigns goes to a heap box |
| A loop without `?` in a `try` that fails after it | right: numbers, strings, a list and a record's field are put back |
| Every operand bound to a name first | **wrong errors:** `let t = x` moves an `x` that the call would only have read, and `let t = &x` keeps a borrow across the next operand |

### M5: in an expression

`g(a, f(x)?, b)` becomes `{ let __v1__ = f(x)?; g(a, __v1__, b) }`, with what §4
does for a `let`. Operands run left to right today and must still, so those
before the last `?`:

- **stay where they are** if they are a literal, a name, `&name`, `&mut name`, or
  a field path from a name: they do nothing, and binding them is what gave the
  wrong errors above;
- **are bound first, in order,** if they do something (a call, a constructor).

A name that stays is read after the `?` instead of before. That differs only if
the later operand changes it, as in `n + bump(&mut n)?`. Where the later operand
assigns the name, lends it with `&mut`, or calls a closure that assigns it, it is
an error: name the value first.

This covers calls, constructors, operators, `not`, a field's value (`b.n = f()?`), an
`if`'s test and what a `match` looks at. The right side of `and` and `or` may not
run, so they become the `if` they stand for before this.

### M6: in a loop

```text
while c { S }   =>   { let __stop__ = 0;
                       while if __stop__ == 0 { c } else { false } { S' }
                       if __stop__ == 0 { rest } else { failed } }
```

`S'` is `S` where a failure does `__stop__ = 1` and skips the rest of the turn.
`c` may have a `?` too. Nothing changes for a loop without one.

The expansion is the small part. **The checker has to know that such a path
leaves the loop:**

- What it moves isn't carried to the next turn, nor to `rest`. It joins the
  failing side of the `if` after the loop, and only that.
- So `rollback(t); fail` in the loop and `commit(t)` after it are each the one
  use of `t`. Two failing paths of which one forgets `t` are still rule 13's
  error.
- A value with a `drop` that a failing path uses up needs the drop flag a value
  moved in one branch gets now.

This is where a mistake would be a use after free and not a wrong error, so the
exits are followed only for the `__stop__` that Own writes itself, and the oracle
checks every test program.

Rule 14 needs nothing new: a `try` already looks into loops.

### Milestones

| | Work | Done when |
|---|---|---|
| **M5** (done) | `?` in an expression | a parser (`calc.own`) is written without a name for each step; each kind of operand is tested for its order; the wrong errors above don't come back |
| **M6a** (done) | `?` in a loop, for bodies that use up nothing outside; one that does is an error that says so | a parser that collects a list in a loop runs, also in a `try` that then fails |
| **M6b** (done) | Paths that leave a loop, in the checker | the hand-written loops above with `rollback(t)` run; forgetting `t` on one path is an error |
| **M6c** (done) | Random programs with loops that failures leave: `own_undo_random.py`, and `own_fail_random.py`, with `--must` for rule 13 (`own_must_random.py` tells what is right by what is printed, which a `try` can't do) | several hundred, none wrong or leaking |

M5 is useful alone and doesn't touch the checker. M6a is too, if M6b turns out
harder than it looks. `ifa` shouldn't need a change for any of them.

### Left out

- **`?` that leaves a `lock` or a `scope`:** still an error. The lock would have to
  be let go of, and the tasks waited for, on the way out.
- **`break` and `continue`:** M6b would make them easy (a second hidden flag), but
  Own doesn't have them, and this doesn't need them.

### Decided (2026-12-28)

1. **`n + bump(&mut n)?` is an error,** not the old value of `n`: that is right for a
   number, but for a record it would need a copy that the program doesn't show.
2. **M6a before M6b,** separately: M6a alone covers a loop that parses or adds up.

### M5: what was built

As planned, in `own.lang` alone: `calc.own` is a parser with no name for a step.
What the plan didn't have:

- **When the later part may change a name that stays** is decided by what is
  written: an assignment, `&mut x`, a write to a field, or any use of what the
  value is in. In `w.v.n + bump(w.v)?` the call may change `w.v.n`; in
  `w.n + bump(w.v)?` it can't. A call counts if a closure in the function changes
  the name.
- **What is bound first is the program's value**, so rule 13 and drops see it:
  `g(begin(), f(x)?)` with a must-use value is an error.
- Leaving out a `?` in an expression (`1 + f(x)`) still gives the older message,
  `invalid operand to '+'`, not "write '?' after it".

### M6a: what was built

In `own.lang` alone; `items.own` reads a list in a loop. What the plan didn't have:

- **A turn that uses up a value and gives it back** (`l = Cons(item(s)?, l)`) would
  have left `l` moved on the path that fails, if the new list were made first and
  assigned after. The assignment is made with the list, so that path never moves
  `l`.
- **No record is made for each turn:** a failure sets `__stop__` where it happens.

### M6b: what was built

Also in `own.lang` alone. The checker's list of what was moved now says which paths
it is for:

- **After a failure Own writes** (`OwnFailed`, `OwnGaveUp`, `__stop__ = 1`) nothing
  goes on, and the list keeps what was moved on that path apart, under names nothing
  looks up. The `if` Own writes next, on the result or on `__stop__`, takes one part
  in its `then` and the other in its `else`.
- **It isn't only for loops.** `if c { drop(f); fail } drop(f)` was a false error too, in
  a function and in a `try`, and `l = Cons(f(x)?, Cons(g(x)?, l))` was one.
- **A variable's end sees both parts.** One declared where a failure leaves is
  dropped there by a flag if only the failing path moved it.
- **A loop's later turns** are followed with what a turn left moved, so a failure
  at the start of the next turn knows of it.

Three more older bugs, in programs with no `?` too, are fixed:

- **FV-28: a value assigned, then moved, in each turn of a loop was dropped again by
  the next turn's assignment** (`while c { t = File(k); eat(t); }`), a double free. The
  variable has a flag now. A record's field has none, so there it is an error.
- **FV-29: a parameter moved on one path, and assigned only where the analysis
  never gets,** was not dropped, or gave the error `unbound identifier '__own_d_..'`.
- **FV-30: a closure made in a loop could take the same outside variable each turn**
  (`while c { let h = |j| { eat(a) }; h(1); }`), a double free. It is an error, as
  moving it there is.

### M6c, and what it led to

`own_fail_random.py --must` writes functions whose values must be used up, on the
failing paths too. It found one false error, and FV-31, which the closures' tester
had found, led to FV-32:

- **FV-31: a value assigned to a borrow was never dropped** (`let r = &a; r =
  File(22)`), nor to a local bound to a parameter the function only reads (`let l =
  p; look(l); l = File(22)`).
- **FV-32: a variable with a value of its own that was assigned a borrow dropped
  what it was lent** (`let r = File(9); r = &a`), and so did one given a borrow by a
  branch (`let r = if c { &a } else { &b }`): double frees.
- **FV-33: a must-use parameter that was used up, then assigned,** was "overwritten
  while it may hold" one. A local wasn't.

A drop flag that says which a variable has now was tried for the first two. It isn't
enough: `let m = r` borrows what `r` does, and a later assignment to `r` would drop
that under `m`. So **a variable is a borrow all its life, or has a value of its own
all its life**, and mixing them is an error. A branch may lend a part of what the
variable borrows already, so a cursor still walks a list
(`cur = match cur { Nil => Nil, Cons(h, t) => &t }`).

`tests/own_fail_random.py` writes functions that move, assign and read values in
branches and loops that failures leave, and knows which are right and what each
prints.

Older bugs in Own came up, all in programs with no `?` too. Three were fixed with
M5:

- **FV-19: a variable moved, then assigned on one path only, was not dropped**
  (`drop(l); if c { l = File(8); }`: the `drop` never ran), nor one assigned in a
  loop, each turn's value. Rule 13 missed it. It now gets a drop flag.
- **FV-20: a value dropped twice, and its memory read after it was freed,** when
  after such a move and assignment the variable is moved on one path and
  assigned again. Every move that reaches the assignment now sets the flag.
- **FV-22: a shared value was never freed** once taken out of a field that holds
  a number in another value of its type (`Ok(1)` and `Ok(Cons(1, Nil))`). Every
  function that may fail gives the same `OwnOk`, so `try { l = mk(1)?; }` leaked.

Two came up in closures that assign a variable from outside, and were fixed after
M5:

- **FV-21: such a closure dropped the old value again if it was already moved**
  (`drop(l); let g = |k| { l = File(k); 0 }; g(8)`), a double free, and the new
  value never. If the variable is moved anywhere, or two closures assign it, it
  has a drop flag, which the closures use and set too. A closure that ends with
  the variable moved is an error.
- **FV-23: a closure that only assigns a variable was not seen to borrow it**, so
  `let r = &l; g(8); println(r.k)` read freed memory, and the closure could be
  returned. It borrows it now, as `&mut l` does (rules 3 and 4); it may still be
  made while the variable holds no value. So reading the variable between two
  calls of the closure (`g(5); println(len(&l)); g(5)`) is an error, as it was
  when the closure read it first: make a new closure after the read.

Testing those found three more, all fixed. The programs went wrong if the closure
only read the variable too:

- **FV-24: a local `fn` was not seen to have its captures.** One that borrows a
  variable could outlive it, or have it moved or changed (`let r = &l; fn g(k) { l =
  File(k); } g(8); println(r.k)`), and what one takes was dropped twice. It is
  checked, and dropped, as the closure it is. A closure that calls another one
  borrows what that one does, a `let`'s too.
- **FV-25: nor was a closure in a call compared with the call's other
  arguments**: `two(|k| { l = File(k); 0 }, &l)`.
- **FV-26: a variable assigned after a closure took it was the closure's too**
  (`let t = |k| { drop(l); 0 }; l = File(5); t(1)`): the call dropped the new value,
  which was then dropped again. It is an error while the closure may be called.

Not freed still (16 bytes and up each, and never a memory error): a closure that owns
nothing and that something else may hold: one stored in a record, captured by another
closure (`fn comp(f, g) { |k| f(g(k)) }`), given a second name that an assignment
or a call's result has (`h = g`, `let h = id(g)`), or assigned by a closure; and one
a function gives that assigns a variable of its own, with that variable's box.

Fixed after M6:

- **FV-27: what a closure makes for a call was not dropped,** if the call used the
  closure up: `let g = |k| Cons(k, l); len(g(3))` leaked, and a `drop` in the list
  never ran. The code that frees the closure wrapped the call, and hid from the call
  around it that the value was its to drop.
- **FV-34: nor was the value of a block, an `if` or a `match` given to a call that
  only reads it** (`len({ let z = 1; Cons(File(z), Nil) })`), with no closure at all.
- **FV-35: nor the value of `match &f(x) { ... }`.** It is dropped after the match.
- **FV-36: the box of a variable** whose closure is given to a call that uses it up
  (`ap(|k| { drop(x); k }); x = File(2);`), or is dropped by name, is freed, if the
  call has nowhere to keep the closure. One stored in a record still leaks its box.
- **FV-37: a borrow could outlive what it borrows, unseen,** and read freed memory:
  one that left a block as its value (`{ let s = st(3); |k| str_concat(s, "x") }`),
  one assigned to a variable from outside the block (`{ let l = f(); r = &l; }`), and
  a closure that a branch gave, or that was assigned, once what it borrows was
  dropped. Now a block's value may not borrow the block's variables, and the end of
  a variable's scope conflicts with its borrows as a move does: an error if one is
  used after it. `r = m`, `m` a borrow, borrows what `m` does (it kept `r`'s own).
- **FV-40: an argument whose branches lend was dropped after the call**
  (`len(if c { &a } else { &b })`), a double free that FV-34's fix brought. One
  branch that lends and one that makes a value is an error; so is lending so to a
  function that keeps the value, or into a new object, which was a double free before.

- **FV-41: an argument's borrow didn't last until the call.** The arguments after it
  could drop, move or replace what it borrowed, and the function read freed memory:
  `f(&l, eat(l))`, `f(&l, l)`, `str_concat(s, { s = g(); "x" })`, and the same by a
  borrow, a closure, a branch or a block. Now it is borrowed until the call runs. A
  change inside a variable lent whole does no harm (`add(&mut b, add(&mut b, 1))`),
  so it is allowed.
- **FV-38: a borrow of a string bound to a borrow leaked one count** (`let y = x`,
  or `match &s { x => .. }`): it counted a holder that nothing drops.
- **FV-39: a field read of what a block or an `if` made** could leak it:
  `{ let q = File(3); Acct(File(1), 7) }.n`, `(if c { Acct(..) } else { Acct(..) }).n`.
  The oracle's report of `{ let f = File(1); Acct(f, 7) }.n` had the same cause.

- **FV-42: a closure that a branch or a block gives leaked,** given to a call or bound
  to a variable, and so did the cell of a variable it captured. It is freed as one
  written there is; `closure_is` asks which it was, as another branch may give one
  that is not to be freed.
- **FV-43: a field of a value one branch makes and another lends leaked the one made**
  (`(if c { Acct(f, 8) } else { &x }).n`). A string there was freed twice when the
  other branch ran. If the field is a record it is an error.
- **FV-44: a field of a value lent, but not by a variable, was freed twice:**
  `f(&x).n`, `{ &x }.n`, `(if c { &x } else { &y }).n`. It was dropped as if it had been
  made there. That is older than this step. Now a string is its holder's, counted when
  something keeps it, and a record is lent, so it can't be moved out. A block's own
  variable (`{ let x = ..; x }.n`) was dropped before its field was read; it is now
  moved out of the block, and dropped after.

- **FV-47: a string a function made and gave back as `&x` was freed twice:** `fn f(x)
  { &x }`, `println(f(g()))`. The result of a function is counted, and a lent one
  wasn't. It is now, as `x` is.
  So was one a branch lent to a field (`x.n = if c { &s } else { g() }`).
- **FV-48: `let r = &File(1)`** never dropped the file. It is an error: `let r = File(1)`
  has the value. (A string so is the variable's.)
- **FV-49: what a branch or a block makes, thrown away,** leaked, and its `drop` never
  ran: `if c { File(1) } else { File(2) };`, and a loop's body that ends in one. So did
  a field read and thrown away.
- **FV-50: a record taken out of a value just made** (`Box(l, s).l`) leaked the rest of
  that one: its other fields are dropped, and its shell freed.
- **FV-51: what is inside a call that returns a borrow, given to another call, wasn't
  checked** (`f(ref(&a, eat(b)))`): `b` could be used after, and what was made there
  leaked.
- **FV-52: nor did a variable bound to such a call borrow** what the call inside it
  does (`let r = ref(pick(&x, &y))`). And what a `match` on a value made for it takes
  apart may not be lent out of it.
- **FV-53: an argument evaluated before a temporary leaked:** `f(File(3), ref(&File(1)))`
  binds both first, and the mark that says `f`'s caller drops `File(3)` was lost.
- **FV-54: a copy of a string just made was freed twice:** `let x = Acct(1, copy(g()))`,
  and then `x.n` read freed memory. The copy is the string itself, with its one count.
- **FV-55: a closure that ends in a `match` that gives a variable it captured dropped
  it twice:** `|k| match k { 1 => x, _ => x }`. In an arm the name has the macro's
  scopes, and the capture wasn't found; nor were its borrows seen.
- **FV-56: `match &(if c { f() } else { g() })`** (or `&` a block or a `match`) never
  dropped what it was given: FV-35 was only for a call.
- **FV-57: `f(&(if c { x } else { y }))` freed what the branches give twice,** and so
  with a block. What those give is a value of its own, so `&` before one now says
  nothing more: it is as `f(if c { x } else { y })`, which moves a record.

- **FV-45: an operator didn't let go of a string made for it:** `Acct(1, g()).n == "s7"`
  leaked the string. It is let go of once the two are compared.
- **FV-58: a string lent out of a value just made leaked in a call:**
  `println(&Acct(1, g()).n)` (not without the `&`).
- **FV-59: an operator read freed memory** when a block made its operand (`{ let z = g();
  z } == "s1"` was false), and when the second operand changed the first (`s == { s =
  g(); "s1" }`): the first is now counted once more until they are compared.
- **FV-60: a closure was freed while another held it:** `comp(|k| k + n, |k| k * n)`, with
  `fn comp(f, g) { |k| f(g(k)) }`, freed both after the call, and the closure it gave
  then read freed memory. One is freed after the call only if neither the result nor
  another argument can hold it, by their types.
- **FV-61: a closure that gives another was freed twice** (`let g = |i| f; g(0)`): by the
  call, which used it up, and at its variable's end.
- **FV-46: a closure that a function gives leaked:** `let g = mk(1)`, `ap(mk(1))`,
  `mk(1)(2)`, `id(|k| k + n)`. It is freed as one written there is, if the function
  can't have it from elsewhere: it captures nothing, and no argument has a closure
  in it but new ones. A variable given one new closure after another frees each.

- **FV-62: a record rule 8 shares was freed twice** when one branch lent it and another
  moved it: `g(if c { x } else { &x })`, and `x.s` then read freed memory. What a branch
  lends is counted once more, or, if every branch lends and `g` only reads, nothing is
  let go of.
- **FV-63: a `let` in a `scope`'s own code never dropped its value** (`scope { spawn
  { .. } let x = File(2); 0 }`). It is now dropped once the code after it is done.
- **FV-64: a `match` on a shared record, which is then used again, freed its parts
  twice:** `match x { Pt(a, b) => Pt(a, Cons(2, b)) }` and then `x.q` crashed. The
  record was counted and the part taken out of it wasn't; now the types of the parts
  taken are counted with it.
- **FV-65: `println((copy(s)))` freed the string `s` has,** and a later use of `s` read
  freed memory; without the second parentheses it didn't. The copy of a string is that
  string: it is now seen as one through any wrapping, and as an operand.
- **FV-66: a copy of a new value leaked** the value (`copy(Acct(1, g()))`,
  `copy(mk(1))`) or the copy (`len(copy(x))`), and so did `get(shared(..))` and
  `f(&Cons(..))` for an `f` that keeps it.
- **FV-67: a `try` freed twice what it saved** of a place that some values of its type
  have a string in and others a record (`shared(Nil)` and `shared("a")` in one
  program): `try { set(c, g()); may(k)?; }` and then `get(c)` read freed memory. The
  saved string is now counted.
- **FV-68: a closure or a task could assign a borrow a value of its own** (`let y =
  &mut x; scope { spawn { y = File(2); 0 } 0 }`; also a `lock`'s variable), which is
  an error anywhere else: `x` was dropped twice, and `File(2)` never. Now an error
  there too.
- **FV-69: a shared record leaked** when a closure or a task that captures it bound it
  through a branch or a block (`spawn { let y = if c { x } else { x }; 0 }`). To the
  checker the closure only read `x`; once the drop of `y` was written, it kept `x`, and
  took a count of it that its free didn't give back. Now it does. A closure called where
  it is written (`(|k| ..)(1)`) is freed too.

- **FV-70: a closure that nothing calls leaked** if a variable was given it after, or
  before, another (`g = |k| len(a) + k; g(0); g = |k| len(b) + k; 0`). The analysis
  never reaches its function, so its parameters, which say what it captures, are not
  known, and it looked like one with nothing to free. Its type says so now.
- **FV-71: a good program was refused** (`'g' has no type`) when a variable was given
  closures one after another and what they capture came from a call:
  `let g = |k| n + k; g(1); g = mk(4); g(2)`. It came in with FV-46. The test for which
  closure is freed, `closure_is(g, ..)`, said "either" while the analysis did not know
  `g` yet, which reached a branch where `g` turned out to be none. It now waits. The
  wide tester left out every case that was refused; it now reports this message.

- **FV-72: a field's old value was never dropped** when the field had been moved out on
  some path, then assigned: `x.r = if c > 0 { File(2) } else { x.r }`, or
  `if c > 0 { eat(x.r) } else { 0 }; x.r = File(2)`, or a move before a loop that
  assigns the field each turn. Such a field has a flag now, as a variable has (FO-39):
  each move sets it, and the store drops the old value if it is clear. The store
  declares the flag if it holds every move, and otherwise the innermost block that
  holds them all. A field moved on every path (`replace`) needs none. Rule 13 missed
  it too: a must-use value lost this way is an error now.

- **FV-73: a value dropped twice.** A variable assigned while one of its fields was
  moved out dropped its old value whole, the moved field too: `x = B(x.r, 2)`, or
  `eat(x.r); x = B(File(2), 1)`. A list in the field went the same way, where rule 8
  didn't share it. Now all but that field is dropped, and the old value's own memory
  freed; a field moved on some paths only has FV-72's flag. Rule 13 refused
  `x = B(x.r, 2)` with a must-use `x.r`, and no longer does. Two are errors: where
  `B` has a `drop` of its own, which would find the field gone (put a value back
  first; as Rust's E0509), and where a loop moves the field out after it assigns the
  variable, so that the next turn would assign it (as for a field, FV-28).
- **FV-74: a field moved out of a value that has another holder.** With `let z = x`
  shared by rule 8, `x = B(x.r, 2)` moved the list out of `z`'s record too, which could
  then read freed memory (`x = B(Nil, 3); println(len(z.r))`). Such a field is now
  counted, as one a `match` takes is (FV-64). And `x`'s hold on its old value was
  never let go of: a leak.

- **FV-75: a false error on a parameter's second name.** `fn f(x, c) { let y = x; if
  c > 0 { None } else { Some(y) } }`, given a `File` where `c` is 1 and a string
  where it is 0, was refused at `Some(y)` ("a borrow can't be stored"), and at
  `drop(y)`; with `x` for `y` it was not. The function only reads `x`, so `y` borrows
  it; but then no record comes to where `y` is kept, only a string or a number, which
  can be. (A part of the parameter, `let z = x.a`, is still refused there.)
  `tests/own_mixed_random.py` found it.
- **FV-76: a closure's write was missed** when it was made in another closure and given
  to a call: `before(|k| { ap(|k| { l = File(k); 0 }, k); 0 }, &l, 25)` was
  accepted, and `before` read `l`'s old value, freed. The analysis gave the outer
  closure's `l` the mode "read". Making a closure that writes a capture is now a
  write of it (`compute_param_modes`, which also says so for a function's
  parameter). `tests/own_closure_random.py` found it.
- **FV-77: a value replaced in a closure was never dropped** when the function making
  the closure was called twice: `let x = Cons(File(3), Nil); let g = |k| { x = Nil; 1 };`
  then `g(1)` and a read of `x`. The scope of `x` marks each assignment whose old value
  needs a drop, and checking the closure's body again cleared the mark. Only that scope
  sets or clears it now. `tests/own_wide_random.py --nested` found it.
- **FV-78 (general, in `ifa/`): two closures of one function, each holding another
  closure, called at one place, called the wrong one:**

      fn on(f) { |k| f(k) }
      fn go(n, c) { let g = if c > 0 { on(|k| k + n) } else { on(|k| k * n) }; g(3) }

  `go(5, 0)` gave 3, not 15, or crashed; MiniLang too. A call had one edge for each
  function it reaches, and an edge took its arguments once: the second closure's
  captured values were lost. That is as old as IFA; builds until 2026-12-26 refused
  such a program for another reason. Now each closure has an edge of its own
  (`AEdge::closure`); closures that lead a call to different versions of the
  function have different types (`determine_clones`); and where a function has
  closures of several types, slot 0 of a closure says which type it is
  (`closure_slot0_token`). `tests/own_closure_leaks.py` found it. pyc has the same
  bug with bound methods (`f = a.m if c else b.m`), and needs more than this.
- **FV-79: a closure dropped what it kept as another type:** `fn kp(a) { |k| { drop(a); k } }`,
  then `kp(File(3))(8)` and `kp(G(4))(3)`: `G`'s drop ran on the `File`, and `File`'s
  on the `G`. A function used at two types gets a copy for each, and the closure in
  it was given the facts of its contour of the same number, though a closure's contours are
  numbered on their own. Each contour now names those it makes
  (`FnContourInfo::made`).
- **FV-80: a string a closure drops was freed twice,** where the function that makes the closure is
  given a string by one call and a record by another:
  `let g = if c > 0 { kp(File(3)) } else { kp(st(4)) }; g(5)`. Such a function takes a
  count of a string (FV-4). The mark for that is where the parameter is moved, here
  in the closure, and checking the closure again cleared it, as in FV-77: only the
  function's own check does now. Marks also name their function, so that a closure's
  body does not take the count again. And a copy of the function for a string, whose
  marks were kept, leaked it: its moves of such a parameter are moves there too.
- **FV-81: a closure could take a variable unseen:** in
  `let g = |k| { let f = |a| a + 1; drop(a); f(k) }` the check took `f`'s `a` for the
  one `g` takes, so `a` was dropped again at its scope's end, and `a.k` after `g(0)`
  read a dropped value with no error. A captured variable is no longer looked for in a function
  that has a parameter of that name.

Open: closures that something else may hold still leak (FV-46), and so may the box of a
variable they assign. So does a list with no drop that a closure replaces, where another
call of the same function gives one with a drop
(`fn go(y) { let x = y; let g = |k| { x = Nil; 1 }; ... }`). §15 is a plan for them.

`tests/own_lend_random.py` lends through branches and blocks, and borrows across
their ends.

`tests/own_wide_random.py` puts any expression anywhere: made, lent, taken apart,
thrown away or given to a call, in branches, blocks, closures and `match`es, with
many small cases in a program. It found FV-47 to 55, and 57; it now compares strings that
are often equal, and makes, joins and assigns closures of numbers. A case the checker refuses is
left out; `--why` counts the reasons. It now also writes `try`s that give up, tasks,
`lock`s, shared cells, and records that rule 8 shares; those found FV-62 to
69, and 72. It replaces variables whole with some of their fields moved out
(FV-73), and writes closures, and closures made in them, that change a variable
outside while it or another is lent (`--nested`: mostly these; with FV-76 not
fixed, about one case in fifteen went wrong). A case that is refused with
"has no type" is reported (FV-71).

`tests/own_closure_random.py` writes programs of closures and local `fn`s that
assign, read and take one variable. Before FV-24 to 26 were fixed, about one in
four it wrote went wrong.

`tests/own_undo_random.py` now makes `?` in expressions, `if`, `match` and loops.

## 15. Plan: Count Closures (C0 to C10 done)

**What leaked at C0** (A and B no longer do: C1 and C2, below). 16 bytes and up each, and never a memory error. A second name,
a field, a list, a cell, or a function that picks one of two closures were all
tried and are freed. These are not:

| Kind | Example | Leaks |
|---|---|---|
| A. a closure another one holds | `fn cp(f, g) { \|k\| f(g(k)) }`, `fn tw(f) { \|k\| f(f(k)) }`, `let o = g; g = \|k\| o(k) + 1` | the closures held, and at times the holder |
| B. the box of a variable a closure assigns | `fn mc() { let n = 1; \|k\| { n = n + k; n } }`, `g = \|k\| { n = k; n }` | the box, and the closure if a function gave it |
| C. a cycle | `g = \|k\| if k > 1 { k } else { g(k + n) }` | the closure and the box of `g` |

With the collector, as Own runs by default, it takes these back: a loop of a million
turns stays at 2.3 MB. Under `no collector;` (OWN.md) such a loop grows without end,
and that is the reason to do this (C0, measured 2026-12-30; `alloc` is what Own
itself didn't free, the same either way):

| Each turn makes | Leaks a turn | 1,000,000 turns, `no collector;` |
|---|---|---|
| `cp(\|k\| .., \|k\| ..)` | 32 bytes | 163 MB |
| `tw(\|k\| ..)`, `tw(mk(n))` | 16 | 92 MB |
| `cp(a, cp(a, a))` | 64 | 558 MB |
| `let o = g; g = \|k\| o(k) + 1` | 16 | 141 MB |
| `mc(n)`, a box and its closure | 32 | 163 MB |
| `g = \|k\| { m = k; m }`, a box | 16 | 92 MB |
| a cycle | 40 | 163 MB |
| `\|k\| a(k) + 1`, `a` a local; a box used only where it is made | 0 | 1.8 MB |

**The idea.** Count them, as strings are counted. The runtime needs nothing new:
`own_rt_retain` and `own_rt_release` take any heap block. A closure's free already
gives back what it counted (FV-69); a closure it holds would be one more such thing.

**What stays as it is.** A closure the checker can see one owner for is freed
there, with no count, as today. So a program that leaks nothing now must come out the
same: the goldens and the example outputs check that. A closure that keeps a value
with a `drop` moves (FO-40), and is not counted. Rules and errors don't change.

### Milestones

- **C0: tests and numbers.** The examples above as tests that expect a leak, and a
  loop of 100,000 of A and B with its memory. A tester option that fails on any leak
  but those of kind C. **Done:** `s24_leak_*` hold the bytes a turn, and
  `tests/own_closure_leaks.py` writes programs of kind A (`--kinds AB`: and B; never
  a cycle), knows what each must print, and with `--no-leaks` fails on any leak.
  It found FV-78 (fixed): about 1 kind A program in 35 was wrong for that reason.
- **C1: closures held by closures (A).** A capture that is a closure owning nothing is
  a counted part of its holder (`own_part_set`, `own_counted`): the holder takes a
  count when it is made (`hook analysis_lambda`) and gives it back when it is freed
  (`own_type_releases`), by the glue of its type, which may be recursive
  (`g = |k| o(k) + 1` in a loop). Where the maker of a closure frees it today
  (`own_rt_free_clo`, `own_free_text`), it lets go of a count, and frees at the last.
  **Done** (2026-12-30), as below.
- **C2: boxes (B).** The variable and each closure that has its box hold a count of
  it. The variable's end lets go instead of leaving it alone. Code generation makes the
  box, and `variable_box(x)` reaches it from the variable only: a closure's own free
  needs a way to reach the box of a capture, a small addition to `closure_capture`.
- **C3: tasks.** Counts are taken under a lock, so they are right in tasks. What it
  costs is measured there.
- **C4: closures kept in records, lists and cells.** Added after C3. Such a closure was
  never freed. **Done** (2026-12-30), as below.

Each milestone ends with the full suite, the ten testers with leaks reported, and
the compile time of `drop_flags.own` (9.5 s with nothing cached), which may not grow by more than 5%.

### C1: what was built

The six programs of kind A in `s24_leak_*` leak nothing now, and fourteen more were added (one, `never_called`, leaks as before).

Under `no collector;`, 1,000,000 turns of `cp(|k| .., |k| ..)`, of `cp(a, cp(a, a))` and
of `let o = g; g = |k| o(k) + 1` stay at 1.8 MB (91, 558 and 141 MB before). Compile
time is up 2-3% on `drop_flags.own` and `higher_order.own`.

- **The count is taken where the closure is written** (`own_clo_takes`), for each capture
  that is a closure in every type it may have. A boxed variable is a record there, so it
  is not counted (C2). A local `fn` takes none, as no hook sees it: what it holds is
  left as it was.
- **Each free of a closure lets go of a count** (`own_clo_let_go`). At the last, a glue
  function that calls itself gives back what the closure holds; it asks `closure_is`
  which one it has. In a program where no closure takes a count, frees are written as
  before. (Where one does, every free lets go of one: a closure that nothing calls has
  not all it holds in its types, so "none holds this one" can't be told from them, and
  a first version that did freed two twice in 400 random programs.)
- **A captured closure that the body may give away** (`|i| f`) is counted and never
  given back: a leak, not a use after free.
- **More frees are allowed:** a closure that others hold (`own_only_lent`,
  `own_arg_held`), a parameter the function only calls or lends (`own_clo_par_lent`),
  and a function whose every result is a closure written there (`own_fn_fresh`).
- **A second name** (`let o = g; g = |k| o(k) + 1`) has a count of its own.
- **Boxes keep the old rule** (`own_no_counts`): a counted closure may outlive the
  variable whose box it has.

Found on the way:

- **FV-82 (fixed).** `let h = pick(|i| f)`, where `pick` calls what it is given, freed `f`
  at `h`'s end though `f` was used later: a wrong answer, since FV-46. A closure given by
  a call is the call's own only if the function wrote it, or no argument holds another.
- **FV-83 (fixed): a closure was freed by each call that used it up.** `pick(a)` in a loop,
  where `a` is `|i| i + n` and `pick` calls what it is given: if any other call gives `pick` a closure
  that a call uses up (`|i| x`, `x` a `File`), `pick` frees what it is given, and so freed `a` each
  time. Crashes and wrong answers: 10 of 110 random programs with such a function
  (`own_closure_leaks.py --once`), and none of 440 now. A closure that owns nothing, given
  from a variable or a field, is given a count for the call (`own_up_mark`), and the free in the function
  lets go of one.
- **FV-84 (fixed, in ifa): a call took the wrong branch.** Where a variable may hold closures of
  one function that hold others of different kinds, or a closure of another function, ifa's
  `split_callees` asks first which function the closure is of. It compared the closure's
  first part with the function's address, but FV-78 put a token of the closure's type there. The test now
  accepts the tokens of that function's closure types (`emit_closure_part_is`). Wrong before
  FV-78 too: there it called one version with the other's closure.

Left:

- A function that comes after its caller in the file isn't known when the caller is checked, so
  what is given to it leaks, as before. Defined first, it doesn't.
- What a closure that is never called holds (`never_called`: 32 bytes), for the same reason.
- A closure held by a record or a list, picked by an `if` from two names, or given
  back by `id(g)`, is not counted: of 120 random programs of kind A
  (`own_closure_leaks.py`, seed 31), 94 still leak something (103 before), 16,512 bytes
  in all (27,736 before).

### C2: what was built

A box is counted only if a closure that has it may outlive the variable (`own_box_counts`);
every other box is freed at the variable's end, as it was (FV-13).

- **Each closure that has the box takes a count** when it is made
  (`own_rt_retain(variable_box(m))`), and gives it back when it is freed. No change to
  `closure_capture` was needed: of a boxed variable it reads the box.
- **The variable's end lets go of its count**, for a `let` and for a parameter.
- **A closure that assigns a counted variable can be freed** where its maker or its last
  holder is done with it. Before, any that assigned a variable was left alone.
- **Not counted:** a box that a local `fn` has, since that takes no counts. (Nor one a task has, until C3.)
- **Nor one that a closure has which assigns anything but numbers, or uses up what it
  captured.** The checks note a capture by its place. Such an assignment is written out with
  its drop and its flag, which come first in the closure then and move the places. The first
  version counted these, and two of the nested random programs freed the wrong variable.
- **A closure's counts are taken after it is made**, `{ let __k__ = |k| ..; retain(x); __k__ }`.
  Taken before, `x` became the first capture of the closure around it: the same mistake.
- **A closure that writes a new one each time** (`|k| |j| ..`) is known to, as a function is,
  so what it gives is freed too.

Left: what the box holds, if that is a closure (`f = |j| j + k`, `f` boxed); the box of a closure
that also keeps a value with a `drop`; cycles. Of 110 random programs of kinds A and B
(seed 91), 91 leak something (102 before), 19,296 bytes in all (33,552 before).

### C3: what was built

- **Counts are right in tasks**, with threads and without: each is taken and given back under the
  block table's lock. `own_closure_leaks.py --tasks` writes programs whose tasks make, hold and
  call closures, and builds each with `OWN_THREADS=1` too, and runs that five times: 240 programs
  had no wrong output, crash or block freed twice.
- **A box that a task has is counted.** A task's closure takes counts as any other does, and gives
  them back at its scope's end, once it is joined.
- **FV-85 (fixed): a closure made in two closures was never freed.** `w(f)` in each of two
  closures (or tasks): where only closures call `w`, `analysis_function_id(w)` was 0, so Own didn't
  know that what `w` gives is new. A name of a function is now that function, if anything
  reaches it.
- **FV-86: a field named as a captured variable is was taken for it.** Older than Step 24. In
  `let g = || { println(z.v); println(v.k); drop(v); 0 }` the search for the captured `v` found the
  name in `z.v`, which has no type, so Own didn't see that the closure takes `v`: it was dropped again
  where it was made, and the closure's own memory freed twice. A name after a dot is no longer looked at
  (`own_field_name_at`). `s22_m3_closure_renamed_borrows` printed the right thing, but crashed in the
  collector in about 1 run in 150 with `OWN_ORACLE=1`. `tests/own_names_random.py` builds each random
  program with fields named as variables and with names of their own, and compares them.
- **What it costs.** All tasks shared one lock: four that did nothing but make and free closures
  (300,000 turns each) took 2.9 s on threads, and 0.19 s one after another. The block table is now in 64
  parts, each with its own lock (`wb_part`). Seconds, on threads (before, after), and one after another:

  | Four tasks making | Collector: before | after | one after another | `no collector;`: before | after | one after another |
  |---|---|---|---|---|---|---|
  | closures | 2.9 | 0.86 | 0.19 | 1.89 | 0.07 | 0.13 |
  | strings | 0.28 | 0.27 | 0.06 | 0.53 | 0.02 | 0.05 |

  What was left is the collector's own lock, which each `GC_FREE` takes. While two or more threads run, a
  block of 128 bytes or less is cleared and left for the collector to find (`WB_LEAVE_MAX`); it still
  counts as freed in `LANGWB_ALLOC_STATS`. Four tasks, on threads:

  | | before | after | peak memory |
  |---|---|---|---|
  | closures | 0.85 | 0.41 | same (2 MB) |
  | strings | 0.27 | 0.05 | same (2 MB) |
  | closures, beside a list of 3 million | 2.19 | 1.89 | 110 to 148 MB |
  | strings up to 1 KB, beside that list | 2.83 | 2.92 | 110 to 116 MB |

  With no limit on the size the last one took 4.7: the garbage costs more collections than the lock did.
  With one task nothing waits for the lock, and leaving blocks only cost (12% beside a list of 1 GB).

### C4: what was built

- **A field has a count of its own** if what it may hold are closures that own nothing
  (`own_clo_part`). Storing one takes a count, unless it was just made and is given to the field
  (`own_up_on`, `own_up_store`). Dropping the record, taking it apart in a `match`, and
  storing over the field each let go of one (`own_clo_field`, `own_old_clo`); `copy` takes one.
- **A read out of a field takes a count too** (`own_clo_read`), and what it gives is then treated
  as a closure made there: the code that frees a new closure frees it. The checks mark
  these reads (`own_clo_reads`), since the hooks also see what the drops read, which must take
  none. Two kinds of read take no count:
  - one only called or lent, `(r.f)(1)`, `&r.f` (`own_clo_callee`, `own_clo_lent`);
  - one out of a parameter the function only reads, if the closure is only called or lent
    (`own_clo_steady`): `match l { Cons(h, t) => h(k) }`. The caller has the record, and rule 4 lets
    nothing change it. Without this, walking a list of closures took 9 times as long.
- **A parameter that is only stored** (`fn wr(f, n) { R(f, n) }`) is lent by the caller, which
  frees its own (`own_clo_stored`).
- **A block that gives a closure it made** (`{ let b = mk(1); println(b(1)); b }`) counts as making it
  (`own_tail_env`).
- **FV-87 (fixed): a closure that never took its count gave one back.** In the pushed code
  since C1. A function analyzed again after the checks has no captures to ask about when the hook sees
  its closures, so no count was taken, but the glue let go of one:
  `r.f = on(|k| g2(k) + 1)` freed `g2` twice. The checks now keep the captures' names
  (`own_clo_cap_name`).
- **FV-88 (fixed): a block freed the closure it gave.** `ap({ let g = |k| len(l) + k; g })`: a closure
  that borrows can't be returned by a function, so it was freed where its variable ends; but a block may
  give it to what is around it, or to a variable from outside (`h = g`). It was then called after its
  free: wrong output, or a crash. In the pushed code since Step 19. Such a closure is now freed there only if nothing
  can take it out (`own_block_keeps`).
- **FV-89 (fixed): a closure that uses up what it holds could be called through a field, again and again.**
  `let r = R(|k| { drop(x); k }, 1); (r.f)(3); (r.f)(4)` drops `x` at each call, and once more with `r`. By its
  variable's name such a call uses the closure up, and a second one is an error; through a field
  nothing was checked, in or out of a block or an `if`, and `mk(1).f(3)` crashed. Older than this step. Now even
  the first such call is an error (`own_once_held`), as the record would still have the closure. A `match` that
  takes the record apart, `match r { R(f, m) => f(3) }`, gives it to be called.
- **FV-90 (fixed): `copy` or `get` of a closure that owns what it keeps gave it two owners.** Both copy
  records, but give a closure as it is: `let h = copy(&g); h(3); g(4)` crashed or freed twice, and so did
  `get(c)(3)`. An error now, for a record that holds one too (`own_copy_clo`). A closure that owns nothing is
  counted, and may be copied. (This entry first said that `get` of any value with a `drop` was wrong. It isn't:
  `get(c)` of a `File` makes a second `File`, as `copy` does, and each is dropped.)
- **Parameters were numbered from the wrong end** (`own_clo_note_pars`, C1): `own_ids` gives them last
  to first. With two or more this only missed frees; no wrong one was found.
- **A count taken by class, let go of without asking.** A copy of a function that makes closures has
  other numbers, so the test on one side could miss a closure the other side frees. If every class
  takes a count, neither side asks now (`own_up_take`).
- **In ifa: a closure nothing calls, stored in a field that is read,** had no value to store, and the
  LLVM backend stopped with `no code generated for primitive 'prim_setter'` (ifa/issues/181).
  Older than this step, but the counts read more fields. It now stores null, as the C backend does. (Not
  storing would leave the old closure there, which may be freed.)
- **Tests.** `s24_leak_kept_*`, `s24_unused_*`, and `tests/own_stored_random.py`, which writes programs that
  keep closures in records, lists, cells and pairs, or give one that borrows out of a block
  (`--tasks`: with threads), and knows what each must print. On the code before this step, 9 of 60 crash
  and 6 don't compile; now none (seed 20).
- **What still leaks.** About 6 in 10 of the tester's programs leak something, some 90 bytes each. Seen when
  shrunk: `drop(r)` after a function gave back a closure of `&r` (`kept_t9`, fixed: FV-91), and closures nothing calls
  (`kept_never_called`; that one was freed before, while the list still had it).

- **What it costs.** A million turns that each make a record, a list of two, or a cell with closures in it
  and call one, and 100,000 walks of a list of 100 closures. Seconds, and peak memory:

  | | Collector: before | after | `no collector;`: before | after |
  |---|---|---|---|---|
  | record | 0.04, 2 MB | 0.06, 2 MB | 0.18, 82 MB | 0.05, 2 MB |
  | list of two | 0.09, 2 MB | 0.13, 2 MB | 0.40, 164 MB | 0.10, 2 MB |
  | cell | 0.09, 3 MB | 0.15, 3 MB | 0.40, 198 MB | 0.10, 2 MB |
  | walk | 0.01, 2 MB | 0.01, 2 MB | 0.01, 2 MB | 0.01, 2 MB |

  Compiling takes about 3% (`drop_flags.own`) to 4% (`higher_order.own`) longer, and `drop_flags.own` with
  nothing cached about 5%: 11.4 and 13.1 s before, 12.1 and 13.7 after.
### C5: named closures passed through and picked

- **`let h = id(g)`.** The call takes a count for `g` already; what comes back has it, so `h` is freed as a
  closure made there (`own_up_passed`, `own_clo_made_args`), and `g` at its own end.
- **`let h = if c { mk(1) } else { g }`.** A count is taken for `g` on its branch (`own_up_let`), so `h` has one
  of its own whichever it gets. The same for a branch or a block given to a call that only reads it, and for a
  block's own closure given on one branch only (`own_always_gives`): the other branch never freed it.
- Each free asks for the mark that takes the count (`own_tail_counted`): with no mark, it leaks.
- **What it saved is little:** of 200 programs of the tester (seeds 31, 33), 104 leaked before and 93 after, 7,568
  bytes and 6,688. With every closure called at the end (`--call-all`, seeds 50, 51), 85 of 140 and 78.
- A count is taken only where one of the choices is a named closure (`own_up_mix`): between two new ones there is
  nothing to count, and marking them stopped the free of one never called.
- **What still leaks** (more in C6): a closure that borrows, given to a variable from outside its block (`h = g`, FV-88), a closure picked by a function's own result, and one
  read by a local closure (`let h = |x| x.f`, `part_k6`).

### FV-91 (fixed): a function that gives a closure out of a record lost the record

`fn gf(r) { r.f }` with a closure in `r.f`: the analysis said that `gf` keeps `r`, as if the closure had moved out,
so the caller gave `r` away. The checker, for which such a closure is counted, saw a copy, and `gf` dropped nothing.
The record leaked, and **its `drop` never ran**, nor that of a `File` in it.

Now the analysis (`compute_param_modes_in`, `bridge.cc`) takes `r.f` for a copy where all it may be is closures that
own nothing (no record captured), as it does a string. So `r` is only lent. By `match`, a part still moves.

- `gf(&r)` where `r` has a `drop` was refused, and is accepted.
- `fn hh(r) { |k| { let g = r.f; .. g } }` was accepted, and leaked `r`: it borrows `r`, so it can't be returned
  (rule 3), as with a string or a number in `r.f`.
- Of the tester's programs of seeds 50 and 51 (`--call-all`), 127 build before and after: 78 leaked at each call and
  72 do, 3,704 bytes and 3,312. It refused 10 of the 140 (seeds 50, 51), and refuses none.
- **Since fixed:** some programs it refused now fail in code generation, as they did on main with `r.f` for `gf(&r)`: "the
  closure does not decide which of its two versions this calls" (tester seed 70, program 65). Fixed since (FV-95).

### C6: a function that gives one of its closures

`fn pk(f, g, c) { if c > 0 { f } else { g } }`: each caller gave up both, `pk` gave one back, and nothing freed the
other. To choose what to fix, the 77 leaking programs of the tester's seeds 50 and 51 were each reduced, with every
closure in them still called. Of the 52 that still leaked: `pk` about 26, a list walked by `all(&l, ..)` in a program
that has `nth` or a closure that borrows about 19, a block that gives a named closure (`{ let b = g; ..; b }`) about 6.

- **A parameter given at an end, and else only lent or stored, takes a count there** (`own_par_gives`). The function
  then keeps nothing of its caller's, as one that stores a closure (C4): the caller frees what it made, given or not.
- A parameter never used, or used only where nothing gets, is in nothing either: the caller frees it. An end where
  nothing gets doesn't stop a result being new.
- Which parameter an argument is now allows for a closure's captures, which come first (`own_arg_param`).
- **Of the same programs, 57 leak and 77 did:** 2,800 bytes a call and 3,536. 32 are better, none worse.
- **What still leaks:** the lists (fixed: C7) and the blocks above; a function given both records and closures (`given_mixed`); a
  variable assigned another closure (`h = g`); what a local closure gives (`let h = |f, g| ..` with a capture).

### C7: lists of closures

The second largest group of C6's count, a list of closures. Walking it was not the cause; three other things were:

- **A field that holds closures in one value and numbers in another was not counted.** A program with a list of
  numbers and one of closures freed the cells of the second and none of its closures. `own_clo_set` now leaves
  numbers out (`own_no_numbers`), so counts are taken and let go of alike; `closure_is` tells a number apart. (One
  variable can't hold both: the compiler refuses that.)
- **A copy of a function, made for other types, that the first calls.** `nth` calls the copy of itself, checked after it,
  so what it gives was not known to be new. That is now undecided (3), which a caller takes for not new, until the
  copy is checked (`own_fresh_note`). It waits for one function only.
- **A local given on some paths only**, `Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h }`: nothing let go of `h` on the
  others. It takes a count where it is given, and is freed at its end (`own_local_gives`), as a parameter does in C6.

**Of the same programs of the tester (seeds 50, 51), 32 leak and 57 did:** 1,152 bytes a call and 2,800. 38 are
better, none worse. A loop of three million `nth(&l, i)` takes 0.26 s, and took 0.22; four others are the same.

**Compiling costs more where more is freed.** Of ten of these programs, five compile in about the same time, four take
5 to 25% longer, and one half as long again (1.4 s to 2.2 s): its written-out code is 2.5 times as long, as each
drop of a list has the code that frees each kind of closure in it, one of which holds another. C8 gets part of
that back.

**What still leaks.** Of the 32, 18 leak with every closure called: about 9 give a closure with `nth` out of a list whose
closures come from two functions (fixed: C9), about 5 pass one read from a cell to a call (`ap(get(c), 3)`), and 2 are blocks. Also
functions that call each other (`list_e3`, fixed: C9), one that gives what it was given last (`list_e1`), and the mixed functions,
variables and local closures of C6.

### C8: the code that frees closures, written once

Of the program that took half as long again to compile (C7), the drops were nearly all: 38 copies of one function that
frees closures, and 38 of two that drop a list.

- **`analysis_share_functions("__own_")`** (the workbench, for any language): local functions of that name that are the
  same, whatever their variables are called, and use none of the program's, are written once at its top. A drop that
  calls the program's `drop` isn't shared, as it uses that. Done before the analysis for the hooks, and after them.
- **What frees a closure says "one less, and free it" once** and not for each kind (`own_clo_arms`), so it is shorter.

That program is a quarter of the size when written out, and **compiles in 1.7 s: 2.2 before, 1.4 before C7.** Six others
take the same or up to 15% less. Smaller than hoped: most of the time goes into writing and expanding the copies, which
comes before they are shared, and not into compiling them. What leaks is the same in all of 138 programs.

Tried and left out: one such function for a whole drop, and not one a field (slower: finding which are needed cost more
than it saved); and one copy of a macro's result less in the expander (no difference).

### C9: copies of a function that call each other

`nth` on a list whose closures have two types is copied for each, and the copies call each other. C7 waited for one
function; here each waits for the next. Three changes:

- **What a function gives is settled for all that hang on each other** (`own_fresh_note`, `own_fresh_settle`): each keeps
  the functions it calls at its ends that aren't known. One that hangs on one that isn't new isn't either; those that
  hang on none still to be checked are new, all at once. So are `ev` and `od` that a program writes itself.
- **An end that nothing gets to says nothing.** A copy given only an empty list reads `h` in an arm it never runs; and a
  call in such an arm has no type and calls no function (`analysis_call_target_count`: a type alone may be lost).
- **A closure read out of what is borrowed has a count of its own,** so a local that has it is let go of (`own_local_gives`).

**Of the same 138 programs 22 leak and 32 did:** 544 bytes a call and 1,152. 14 are better, none worse.

**What still leaks:** one that gives what it was given last (`ring_j4`, `list_e1`) or its parameter by another function
(`ring_i2`); a closure read from a cell and given to a call; the blocks, mixed functions and local closures of C6.

### C10: a closure read from a cell and given to a call

`ap(get(c), 3)` leaked the closure, 16 bytes a call, and so did `id(get(c))`, `on(get(c))` and `pk(get(c), g)`. `get(c)` is
`copy(&c.val)`. The checks marked that it was the call's to free, but marked the `copy`, and its hook leaves only the
read of the field: the call found no mark. The read is marked too now (`own_mark_copied`).

**Of the same 138 programs 17 leak and 22 did:** 416 bytes a call and 544. 7 are better, none worse.

### FV-92 (fixed): a closure read out of a record made there was used after its free

`mk(n)` a closure, `mr(n)` a record `R(mk(n), 1)`: `ap(mr(n).f, 3)`, `mr(n).f(3)` and `let h = mr(n).f` all gave a wrong answer,
or crashed. The record is dropped once its field is read, and lets go of the closure; the count for the read
was taken after that, when it was free already. **In the pushed code since C4,** which began to free such closures; before, they leaked.

- The count is taken before the record is dropped (`own_tmp_field_of`, `own_took`).
- One only called or lent took no count, as its record has one. A record made there doesn't last that long, so these
  take one (`own_clo_of_made`).
- **Left:** `&mr(n).f`, with the `&`, leaks 16 bytes.
- No tester wrote such a read. `own_stored_random.py --made` does: on the code before, 37 of 70 programs crash,
  free twice or print a wrong line (seed 81), and none do now.

### FV-93 (fixed): a field that holds a closure in one value and a record in another

`P(|k| k, 2).a` and `P(R(mk(4), 3), 1).a.f` in one program, or `shared(f)` and `shared(R(f, 8))`, as all cells are one type: a closure or
a record was freed twice, or the program didn't build. Not one fault but several:

- **A call through such a field passed none of the closure's captures** ("Incorrect number of arguments passed"), with the
  frees or without. In ifa's LLVM backend: a value that may be a closure or a record was not taken for a closure
  (`closure_member_types`, `cg_emit_llvm.cc`).
- **Read out of a value made there, it was dropped with that value** and then used: it moves out now, as a record does
  (`own_rec_or_clo`). So does a closure that owns what it keeps, `mo(n).f`, which crashed.
- **`copy` gave the closure no count,** nor did a second holder (rule 8) beside a record that has one.
- **The checks and the text written later may see different types** for a read: merged, or known better by then. What the checks
  decided goes (`own_rd_counts`, `own_mix`, `own_retain` 3).
- **A count was taken by asking which closure it is,** by numbers that are out of date once the function that makes it is copied
  for its types (`__c_mk_0`), or that don't name a closure nothing calls. The drop, written later, had the new ones. Taking one asks
  only whether it is a closure: `closure_is(v, 0)`, new (REFERENCE_MANUAL). A count too many leaks; one too few is a use after free.
- **A closure nothing calls has no type,** so the drop of a `P` called that of `R` on it, which the analysis refused
  ("unresolved member 'f' of class 'closure'"). In a program with one, the drop asks (`own_dguard`).

Copying a closure nothing calls now keeps it, and leaks it: in two of the 227 older cases, 56 and 128 bytes more over three calls,
where the optimizer used to throw it away.

**FV-94 (fixed):** with `OWN_FREE=0` only, `copy` of a pair whose field may be a record and is a closure nothing calls crashed, or never
ended. Two causes. The analysis drops a closure nothing uses (`remove_unused_closures`), and the type test, left with the record alone,
read the tag of a null: a type test that may go either way is a use of the closure now (`P_prim_isinstance`,
`ifa/analysis/fa_prims.cc`), as being beside None already was. And no check looks for closures nothing calls without the frees, so Own
wrote a `copy` for records only, which called itself for ever: it always asks now (`own_gen`).

`own_stored_random.py --made` writes such fields now. **Left:** leaks, 16 to 56 bytes: a mixed value read out of a mixed value and
called at once (`copy(&e).f.f(1)`), and closures nothing calls.

### FV-95 (fixed): "the closure does not decide which of its two versions this calls"

`fn on(f) { |k| f(k) + 1 }` and `r.f = on(r.f)` in a loop: `on`'s closure holds another function's at first and then one of its own, so it
has two versions, and a program that calls both was refused. A call of a closure picks the version by the closure's type, and the code
generator took those that type calls anywhere in the program (`closure_type_calls`). One type may call one version from inside the closure
and another from outside; at each call it is one. It asks for the edges of this call now. The inliner moves calls into other functions,
where they had no edges, or a node that had been another call's: an inlined call knows the one it was (`PNode::inlined_call`). A call
where one type does have two versions is still refused.

### FV-96 (fixed): a closure in a field that holds a record elsewhere gave a wrong answer when its call was inlined

`let c = P(R(mk(3), 5), 1).a.f; let p = P(mk(6), 1); println((p.a)(2))` printed 4, not 8. The inliner knew a call of a closure only by a
value of one closure type (`is_closure_call`, `ifa/optimize/inline.cc`). One that may be a record as well went for a call of a plain function,
and the argument was taken for what the closure holds: 2 + 2. FV-93 fixed the same in code generation. A call of a value that may be a
closure, among others, is not inlined now. Found by `own_stored_random.py --made`, seed 82, program 46.
Five of FV-93's tests had this bug's answers for the right ones (`mix_hca1`, `hda7`, `hda9`, `hea2`, `hea5`): they were the program's own
output. All 28 are checked against a model of them in Python now.

**FV-97 (fixed):** some programs that wrap closures and keep them in fields that hold a record elsewhere were refused in
code generation: "cannot resolve the call ...: a candidate's formals do not match the call's operands" (3 of 490 random
ones). A closure's type names one version of its function. When only one type of closure has that function, a call that
takes another version of it was not seen as a call of that closure. The analysis's edges for the call now say which
version it is (`emit_send_call_impl`), as they did when several types share the function.

`tests/own_wrap_random.py` writes such programs, and checks what they print against the same program in Python.

**What a test expects is checked too.** Five tests had taken down FV-96's wrong output as what to expect. `tests/own_model.py`
is a small interpreter of Own that shares nothing with the compiler. The closure, failure and undo tests of this step check
with it what each program should print, and so do `own_mixed_random.py`, `own_share_random.py`, `own_names_random.py` and
`own_wide_random.py`, which only compared one build with another. It doesn't know when a value is dropped: that each `drop`
runs once is checked, but not its place in the output.

**FV-98 (fixed):** a string leaked when a function that moves it on a path no call reaches is given a record in another call
(9 bytes; older than FV-93). `own_mixed_random.py --seed 42`, program 43. In

```text
fn f(x, c) { peek(x); if c > 1 { Ok(x) } else { Failed } }
fn main() { f(st(18), 1); f(B(1), 1); 0 }
```

`f` took a count of the string, as a function that moves what may be a string or a record does (FV-4), and nothing let go of
it: a parameter kept in no call is its caller's, and has no drop flag (FV-8). Now such a function takes no count either.

**FV-99 (fixed):** a closure that owns nothing leaked (16 bytes) when it was given to `drop`, or to a function that calls it
and then drops or stores it. `drop(g)` counted as a move, so nothing freed `g` at its end, and `drop` itself does nothing for a
closure with no `drop` to run. Now such a `drop` only looks at the closure, and whoever holds it frees it, as without the `drop`.
And C4's rule, that a parameter which is only stored is its caller's to free, now holds too where the function calls it, unless
a call uses it up (`own_not_used_up`; it was `own_not_called`).

- So such a closure is freed where its variable ends, not at the `drop`. Nothing it does shows that.
- `own_stored_random.py --used` writes such functions: on 90 programs (`--made --seed 5`) 89 leaked, 9,472 bytes; now 41,
  2,592. The rest was three things: FV-100, FV-101, and closures nothing calls (below).

**FV-100 (fixed):** `h = g`, where both are closures that own nothing, leaked (16 bytes): nothing took a count, so neither
variable could let go. Now `h` takes one, as a field does (C4), and lets go of it when it is given the next and at its end.
Only if `h` is a `let`'s that can: not a parameter, not one its block gives, nor one a closure captures (in a box).

**FV-101 (fixed):** `nth(&l, 1)` of a list of one leaked where the closure `nth` makes for the end and those in the list come
from the same function (16 bytes). The analysis copies `nth` for an empty list, and a copy has the marks of the first. One said
that `h` is given with a count, so the read of `h` was taken for one that needs none (`own_clo_steady`); the count was
then taken back, and the callers were told that what `nth` gives is not always new. The mark is now cleared before it is asked.

- `own_stored_random.py --turns` writes such assignments. With `--call-all`, seed 11, 60 programs: 17 leaked, 928 bytes; now 1, 32.
  `--used --call-all --seed 4`: 832 bytes before FV-99, 704 after it, 32 now. The 138 programs of C7: 416 and 144.
- A count costs time: 3 million turns, each with two calls of `nth` and an `h = g`, took 0.15 s and take 0.29.
- **Left: closures nothing calls,** in a record or list. Nothing calls them in the whole program, so their type isn't known where the
  record is freed. Six small programs (`ring_h6` is one) that leaked nothing now leak 16 bytes so: LLVM removed the closure, and the count keeps it.
  Freeing what may be any closure would risk one still in use. Also `h = h`.

**FV-102 (fixed in part):** a variable that a closure has, given another closure, leaked both (32 bytes). Its box was freed
at its end (FV-13), and what the box holds never was. Now the old closure is let go of when the variable is given
another, and the last at its end, where nothing can be running it (`own_box_turns`):

- the box ends with the variable: no closure that has it outlives it;
- only the variable's own function gives it another, not a closure, which what it replaces may have called;
- and not in a scope after a `spawn`: the task may call a closure that has the variable.

`own_stored_random.py --turns` writes such variables: of 60 programs (`--call-all --seed 21`) 7 leaked, 800 bytes; now 1, 32.
**Left:** the variables the rules above leave out, parameters that closures have, and cycles.

**FV-103 (fixed): the checker missed a race** on a captured variable that is copied (a number, or a closure that owns nothing):
`let g = n; scope { spawn { println(g); } g = n * 2; }` was accepted, and printed one thing with threads and another without.
Rule 4 speaks of what is lent, and a copy isn't; but a task has the variable itself, not a copy of its value. Now if the task or
what may run with it assigns the variable, the other can't use it (rule 9, `own_vrace`): "can't assign to 'g' while the task
spawned at 2:30 uses it (rule 9)". Also by a closure or a local `fn` that has it, wherever that is kept, which its type tells;
and for a string, where rule 4 missed it in nested tasks.

- `own_task_random.py` works out which of its programs race. Of 60 (seed 2) 30 do, and 24 of those were accepted. Now none is.
- Programs accepted before are refused, if they race. And some that don't: closures kept in two records of one type aren't told
  apart, so a call of one counts as a call of the other. A cell or a mutex, or two types, is the way out.

**FV-104 (fixed): a valid program wasn't built** where one variable held a closure that captures something and then one
that captures nothing, and a closure or a task had the variable (it is in a box):

```text
fn go(n) { let g = |k| k + n; let c = |k| g(k); g = |k| k; println(c(1)); 0 }
fail: mismatched field sizes: class 'record { _val }' field '_val' mixes 8- and 0-byte members ('__wb_fn_4')
```

The one that captures nothing has no size. `ifa` (`determine_layouts`, `analysis/clone.cc`) took the field's size from
whichever it saw last, and stopped if that differed from the one before, unless the one before had none: so the other
order was built. Now a function with no size is passed over, and the closure's pointer is the field's size in either
order. Found by hand: `own_stored_random.py` wrote no closure that captures nothing. It does with `--plain`.

**FV-105 (fixed): a closure leaked where a branch gives it or one that captures nothing** (found by `--plain`; older than
FV-104's fix):

```text
fn go(n) { let f = |k| k + n; let h = if n > 1 { f } else { |k| k * 8 }; println(h(2)); 0 }
```

`f` was never freed (32 bytes a call), whichever branch was taken. A variable given by a branch takes a count if each
branch gives a closure made there or a named one (`own_up_mix`), and one written there that captures nothing was neither.
It owns nothing and is never counted, so it goes with those made there. So does the end of a `match` that no arm
takes: `match o { A => f, B => |k| k * n }` leaked in the same way.

**FV-106 (fixed): a closure leaked when its variable has the name of a field** that the function reads or sets:

```text
type R = R(f, n);
fn go(n) { let f = |k| k + n; let r = R(f, 1); println((r.f)(2)); 0 }
```

`own_only_lent` took the `f` of `r.f` for the variable, used in a way it doesn't know, so nothing freed it; any other name
was right. FV-86's fault, in a place it missed. So are `own_u_vset` and `own_u_vshares` (undo), fixed too. The tester's
`--names` names variables so.

**Still open,** found by `--plain`: about 1 in 10 of its programs leak some 50 bytes. In 11 of 18 as much leaks when those
closures capture something. The other 7 give one from a list, or by a function that picks one of two
(`lu(|k| k * 7, l1)`, then `pk(nth(&l2, 1), .., c)`).

### Risks

- **A count too few is a use after free,** where today there is only a leak. Each
  place that gives a closure away must take one. Where the checker can't tell, it must
  leave the closure alone, as now.
- **What a hook writes is not seen by other hooks** (FV-69), so frees written there
  need the counts written with them.
- **Modes change once drops are written** (FV-69): whether a closure keeps a capture
  must be asked at the same time by the code that takes the count and by the code that
  gives it back.

### Left out

- **Cycles (C).** Counts can't free them. They need a closure that captures the
  variable it is assigned to; a local `fn` that calls itself is not one, and is freed.
  A warning would do, later.

### To decide

1. Is it worth doing? Suggested: C0 and C1 first, then look at the numbers. A is the
   kind ordinary programs write (`compose`, `twice`).
2. Should cycles warn? Suggested: not yet.
