# Step 20 — Lock Order in Own: **Deadlock Freedom Inferred**

> **Goal:** Own rejects a program whose mutexes can be locked in a cyclic
> order, the way it rejects a race (rule 10): inferred from the whole
> program, with no lock levels or other declarations.
>
> **Status: planned.** Two parts are done (2026-12-25, §1): nested locks
> work, and a lock written inside a lock of the same mutex is an error.

The idea comes from Rattle (<https://github.com/anthropics/rattle>), whose
`Mutex<T, Leveled>` gives each lock a numeric level and makes the program
prove that locks are taken from the highest level down. Own infers the
order instead: levels exist exactly when the "locked while holding" graph
has no cycle.

---

## 0. Why

Rule 11 rejects one deadlock: a scope that ends inside a lock one of its
tasks takes. Two others are accepted today:

```text
type B = B(n);
fn bump(m) { lock m as y { y.n = y.n + 1; } }

# 1. A relock through a call. With OWN_THREADS=1 this hangs.
fn relock(a) { lock a as x { x.n = 5; bump(a); } }

# 2. Two tasks, two orders. This can hang, depending on the schedule.
fn cross(a, b) {
  scope {
    spawn { lock a as x { x.n = 5; bump(b); } }
    spawn { lock b as x { x.n = 6; bump(a); } }
  }
}
```

The first is also unsound without threads: `x` and `y` are both `&mut` to
one value.

## 1. Done Before the Step (2026-12-25)

- **Shadowing in checks.** `lock` expands to `let __lk__ = m; …`, and a lock
  nested in another was rejected by rule 4, as if both `__lk__`s were one
  variable. `syntax_free_identifiers_equal` compared names by text in the
  analysis stage, where there is no lexical environment. It now compares
  the binders the lowering resolved (`AnalysisAttrs::binding_of`). Own
  programs that shadow a moved or borrowed name are fixed too.
- **Lexical relocks.** The old error had also, by accident, rejected most
  locks nested in a lock of the *same* mutex. `own_relocks` rejects them on
  purpose, when both are written in one function.
- **Every mutex a lock may take is held** (`own_held_from`), not only the
  first. Rule 11 uses the same list.

## 2. The Rule

**Rule 12.** While a mutex is locked, code may lock another only if no
chain of such pairs, anywhere in the program, leads back to the first.

- A **node** is a mutex group: where it is made (`separate objects of
  OwnMutex by site;`).
- An **edge** `g → h` is a lock of `h` that may run while `g` is held,
  directly, through calls, or in a task whose scope ends inside the lock.
- A **cycle** is an error, reported at one edge with a note for each other.
  A self-edge is a relock.

Why this is enough: locks are lexical, so what is held at a point is the
locks around it in this function and its callers. A caller's locks are
covered at the caller, because a call's effects include everything it
reaches. If every thread takes locks along an acyclic order, the holder of
the greatest lock never waits for a mutex. Waiting for a task at a scope's
end is covered by the third kind of edge, which includes rule 11.

It is conservative: a cycle is rejected even if its two edges can never run
at the same time.

## 3. The Checker

Every lock reads its mutex's `val`, so the locks a piece of code may take
are its `OwnMutex` effects (`analysis_effect_*`), as rule 11 already
assumes. For each lock, the checker adds an edge from each group it may
hold to each `OwnMutex` group in its body's effects. `own_effects_of` is
the walk rule 10 uses; it keeps only `OwnCell` today and needs a type
parameter.

The graph spans functions, while a `check` sees one function at a time.
`compile_time_set` / `compile_time_get` hold integers for the whole
compilation, which is enough for numbered edges, and each new edge can be
tested for closing a cycle as it is added. What doesn't fit is listed as
question 1.

## 4. Open Questions (for M0)

1. **Where the graph lives.** Group ids belong to one analysis, and checks
   run again after a new one, so edges need a round in their key, or to be
   keyed by where the mutex is made. The notes need syntax nodes, which the
   integer store can't hold. The alternative is general workbench work: a
   check that runs once on the whole program after the per-function ones.
2. **Calls joined together.** `both(a, b); both(b, c)` with `both` locking
   its arguments in order is safe, but effects are joined over a function's
   contours, so it looks like `b → b`. It is rejected today when the locks
   are in one function (`own_relocks`). Edges need pairing per contour;
   `analysis_effect_via` shows only which calls have an effect.
3. **Mutexes made at one site.** Two from one helper, or a list of them,
   are one node, so nesting them is a self-edge and an error. Is splitting
   the site per call enough for real programs? An ordered
   `lock2(a, b)` primitive is the fallback for the rest.
4. **Which programs break?** None in `examples/own/` nests locks, so the
   target programs have to be written first.

## 5. Target Programs (Written First)

| Program | Expected |
|---|---|
| `transfer.own`: two accounts, always locked in one order, from two tasks | runs, with and without threads |
| `transfer_bad.own`: opposite orders in two tasks | error at one lock, note at the other |
| `relock_bad.own`: a relock through a call | error at the call, note at the inner lock |
| `lock_chain.own`: `both(a, b); both(b, c)` | runs (question 2) |
| `lock_cycle_bad.own`: `a → b → c → a` across three functions | error with every edge noted |

## 6. Milestones

| | Work | Done when |
|---|---|---|
| **M0** | A spike on questions 1 and 2; the target programs | the design of §3 is settled in the friction log |
| **M1** | Relocks through calls | `relock_bad.own` is rejected; every accepted program still is |
| **M2** | The graph and its cycles | the other `_bad` twins are rejected; `transfer.own` runs |
| **M3** | Per-contour pairing | `lock_chain.own` is accepted |
| **M4** | The oracle records lock order (`_CG_wb_mutex_lock`'s calls, without threads too) and traps on a cycle; OWN.md | the oracle, with the check disabled, traps on each `_bad` program |

M1 is worth having alone: it closes the hang and the double `&mut`. M4's
oracle finds an inverted order in any run that takes both, whether or not
that run deadlocks.

## 7. Left Out

- **Declared lock levels** (Rattle's design): Own declares nothing.
- **`try_lock`, condition variables, reader-writer locks:** Own has none.
- **Liveness in general:** a task that loops forever holding a lock still
  blocks the others.

## 8. Found on the Way, Not Lock Order

Both predate this step and need their own fixes, preferably before M1:

1. **A shared value freed while in use.** With `fn eat(b) { drop(b); 0 }`
   and a `B` with no `drop`, `let a = B(1); eat(a); let c = B(2);
   println(c.n); println(a.n)` prints `2` and then `0`; it should print `1`.
   Rule 8 accepts the use after the move, but the explicit `drop(b)` in the
   callee frees the value although the caller still holds it.
   `OWN_ORACLE=1` prints `1`, so the oracle doesn't catch it.
2. **A store through a stale borrow isn't checked.** After `let x = &mut
   k.val; let y = &mut k.val;`, reading `x.n` is a rule 4 error, but
   `x.n = 7` is accepted. The checker's `set_field` case doesn't count the
   store as a use of `x`.

## 9. Friction Log

(Entries from M0 on.)
