# Step 24 — Failure and Undo in Own: **All of It, or None of It**

> **Goal:** Own code can try something that may fail part way. If it
> fails, what it wrote is put back, and the program goes on as if it had
> not been tried. What can't be put back is an error before it runs.
>
> **Status: a plan (2026-12-27).** Nothing is built. §1 is what programs
> run today showed.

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
| a function giving a number or `Failed` | `match` rejects it | failure can't be a value beside the result (§4) |
| `analysis_effect_*` on a call that prints | **0 effects** (`analysis_is_pure`: false) | output isn't visible as an effect; new workbench work (§3) |
| 2000 attempts on a list that grows to 2000 | 65 ms with copies, 2 ms without | copying everything is too slow for large values (§5) |

Also `if { let a = f(); a > 0 } { … }` is already a program (a block as the
test), so the form needs a word of its own.

## 2. The Language

- **`fail`** gives up. It has no value, so it fits where any value does.
- **`f(x)?`** calls a function that may fail; if it does, so does the code
  around it. A call that may fail with no `?` is an error, and `?` on one
  that can't is a warning. Which functions may fail is inferred and shown on
  hover; the `?` is so a reader sees where control may leave.
- **`try { … } then { … } else { … }`** tries the first block. The names it
  binds are visible in `then`, not in `else`. Without `then` or `else`,
  nothing is done there. Only the first block is undone: a failure in `then`
  belongs to the code around the `try`.
- `fail` and `?` are allowed in a `try` and in a function's body. One that
  can leave `main`, a task, a `drop` or a closure is an error (closures: M4).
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
| `lock`, `scope` or `spawn` | error: others could see what is then undone. A `try` inside a `lock` is fine |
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

**Leaving.** Own has no unwinding, and this adds none. `fail` sets a flag and
gives a value that is never used (as `match_failure()` has no type today).
After a call with `?`, the flag is tested, and the rest of the block goes in
the branch where it is clear:

```text
{ let a = f(x)?; g(a) }   →   { let a = f(x); if <failed> { <no value> } else { g(a) } }
```

Every scope then ends in the ordinary way, so drops, drop flags and frees are
those Own already writes. This is how a nested `match` is lowered. The flag is
per thread, so a task's `try` doesn't see another's.

**Undoing.** Ownership makes this simple: a value has one owner, so what a
`try` can change is what it names, and what it reaches from there. Before the
`try`, each outside place it may write is saved in a hidden variable; on
failure the saved value is put back, and on success dropped. Nested `try`s
need nothing special: the outer one saved first.

**Who may fail.** `fail` writes a hidden object, as a lock reads its mutex,
so "may fail" is an effect like any other and comes through calls by itself.

## 5. Open Questions (for M0)

1. **Which places to save.** `analysis_effect_*` gives the type and group
   written, not the field, though the analysis has it. Does the parameter's
   mode plus a new `analysis_effect_field` give "`a.n`", not "all of `a`"?
   This decides whether the step is worth doing: saving a whole list to
   change its count would be useless.
2. **Does the unused value stay unused?** A result with no type on the
   failing path must not be dropped, counted or freed. Drop flags may be
   needed where none are now.
3. **Seeing output.** An effect for "does I/O", or a reason from
   `analysis_is_pure`. It should be general: the roadmap's `total` and
   `never_panics` need the same facts.
4. **A `drop` that prints,** for a value the `try` made: allow it, as Rust
   does, or count it as output? Allowing seems right: the file was opened, so
   it should close.
5. **Does `?` fit the grammar** only after a call, and `try`, `then`, `fail`
   as reserved words? (No example uses them as names.)

## 6. Target Programs (Written First)

| Program | Expected |
|---|---|
| `move_money.own`: two accounts, either call can fail | both change or neither |
| `move_money_bad.own`: a print, a move, a `drop` and a `lock` in a `try` | an error at each, with its reason |
| `parse.own`: a parser that tries one rule, then another, putting its position back | runs |
| `try_nested.own`: a `try` in a function called in a `try` that fails later | the inner one's writes are undone too |
| `try_owned.own`: values with a `drop` made before the failure | each dropped once |
| `try_tx_bad.own`: a must-use value begun, then a failure | rule 13's error |

`parse.own` is the test of whether this is pleasant to use.

## 7. Milestones

| | Work | Done when |
|---|---|---|
| **M0** | A spike on §5's questions; the target programs; `move_money` lowered by hand as §4 says | questions 1 and 2 are answered, and the step goes on or stops |
| **M1** | `fail`, `?` and `try`, for attempts that write nothing outside; who may fail, inferred | `parse.own` without its position; an outside write is an error |
| **M2** | Undo for variables, fields and cells of plain values | `move_money.own`, `parse.own` and `try_nested.own` run |
| **M3** | Rule 14 whole, with its messages; copied records; hover | every `_bad` program is rejected; OWN.md |
| **M4** | Random programs against a run-time check: the state after a failed `try` equals the state before. Closures that may fail | several hundred programs, none wrong or leaking |

M1 is worth having alone: failure without a result type to `match`. If M0
finds that places can't be named closely enough, the step stops there, with
every outside write in a `try` an error.

## 8. Left Out

- **An undo log** (record each write as it happens): it costs only what is
  written, but an old value would have to be kept alive through every move
  and free until the attempt ends. Look again if copying proves too slow in a
  real program.
- **Choice and backtracking:** a `try` fails once and doesn't ask for another
  answer.
- **Failing comparisons** (Verse's `x > 0` fails or gives `x`): Own's
  comparisons stay booleans.
- **Failure that carries a reason:** use a variant and `match`.
- **Atomicity between tasks:** a `try` is not a transaction in memory; mutexes
  are Own's answer.
- **minilang and MLite:** they share objects freely, so what an attempt can
  change isn't known from its names.
