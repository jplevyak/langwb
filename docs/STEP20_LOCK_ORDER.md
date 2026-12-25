# Step 20 — Lock Order in Own: **Deadlock Freedom Inferred**

> **Goal:** Own rejects a program whose mutexes can be locked in a cyclic
> order, the way it rejects a race (rule 10): inferred from the whole
> program, with no lock levels or other declarations.
>
> **Status: done (M0–M4, 2026-12-25).** Rule 12 is `check program` and
> `check output` in `own.lang`, with small general additions to the
> workbench and none to IFA (§9). Left open: FK-4, FK-6 and FK-7, valid
> programs that are rejected.

The idea comes from Rattle (<https://github.com/anthropics/rattle>), whose
`Mutex<T, Leveled>` gives each lock a numeric level and makes the program
prove that locks are taken from the highest level down. Own infers the
order instead: levels exist exactly when the "locked while holding" graph
has no cycle.

---

## 0. Why

Rule 11 rejects one deadlock: a scope that ends inside a lock one of its
tasks takes. Two others were accepted before this step:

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
  locks nested in a lock of the *same* mutex. `own_relocks` rejected them on
  purpose, when both were written in one function (rule 12 replaced it).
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

The graph spans functions, while a `check` sees one function at a time, so
the rule is a `check program` (§9, FK-1): it walks every lock of the
program, collects the edges and looks for a cycle.

## 4. Open Questions (before M0; answers in §9)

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
| **M4** | Locks taken by a `drop` (FK-5). The oracle records lock order (`_CG_wb_mutex_lock`'s calls, without threads too) and traps on a cycle; OWN.md | the oracle, with the check disabled, traps on each `_bad` program |

M1 is worth having alone: it closes the hang and the double `&mut`. M4's
oracle finds an inverted order in any run that takes both, whether or not
that run deadlocks.

## 7. Left Out

- **Declared lock levels** (Rattle's design): Own declares nothing.
- **`try_lock`, condition variables, reader-writer locks:** Own has none.
- **Liveness in general:** a task that loops forever holding a lock still
  blocks the others.

## 8. Found on the Way, Not Lock Order

Both predate this step:

1. **A shared value freed while in use.** *Fixed (2026-12-25): Step 19's
   FN-39 to FN-41.* It had three causes, and didn't need an explicit
   `drop`.
2. **A store through a stale borrow wasn't checked.** *Fixed
   (2026-12-25).* After `let x = &mut k.val; let y = &mut k.val;`, reading
   `x.n` was a rule 4 error but `x.n = 7` was accepted. A field store now
   uses the borrow it goes through and writes the place that borrow is of,
   at any depth (`k.val.n = 7` while `r` borrows `k.val`), and a store
   through a shared borrow is an error. A borrow through another borrow
   (`&x.w`, `x` a borrow of `k`) counts as one of all of `k`, for a store as
   it already did for a lend.

## 9. Friction Log

### M0–M3: the spike, kept (2026-12-25)

All five target programs come out as §5 says, with threads and without.
Compile time is unchanged (`tree.own` 1.0 s, `transfer.own` 0.5 s, with the
check and without).

- **FK-1. The graph needs no store: the check sees the whole program**
  (question 1). `check program => e;` runs once, after the other checks
  passed, on the root of the tree. Own walks it itself, so an edge holds
  syntax nodes, and every note has its place. Group ids are compared within
  one analysis only.
- **FK-2. Effects that meet in one call** (question 2). The analysis
  computes effects per contour and joins them for a check.
  `analysis_effects_meet` compares the contours of two effects, so
  `both(a, b); both(b, c)` has the edges `a → b` and `b → c` and not
  `b → b`. It is langwb's (`bridge.cc`), not IFA's.
- **FK-3. Relocks are cycles of one edge.** `own_relocks` is gone. Rule 11
  stays: it runs first, and its message fits its case better.
- **FK-4. Mutexes made by one helper** (question 3) are still one group. No
  target program needed more. Telling them apart means separating objects
  by call as well as by place, an IFA change; it waits for a program.
- **FK-5. A lock taken by a `drop` isn't seen.** With `drop L(m) { lock m
  as y { … } }`, an `L(a)` dropped inside a lock of `a` is accepted, and
  hangs with threads. Drops are written into the program after the checks
  run, so no check saw what they do (rule 10 still doesn't). *Fixed in M4
  (FK-8).*
- **FK-6. A parent can't lock a mutex a running task uses** (older than
  this step). `scope { spawn { put(a); } lock a as y { … } }` is rejected
  by rule 4: the task's closure writes through the handle `a`, so it counts
  as borrowing it mutably until the scope ends, though a handle is meant to
  be copied. Two tasks that lock one mutex are fine. A program can spawn
  the parent's part as a task.

### M4: drops and the oracle (2026-12-25)

- **FK-7. Mutexes held in records of one type may count as one.** `let r =
  R(a); let s = R(b); lock a as x { put(s.m); }` is rejected as a relock of
  `a`: the analysis keeps written objects apart by where they are made, and
  nothing writes an `R`, so both are one group whose field is `a` or `b`.
  Safe, but a valid program is refused; it needs more separation in IFA, as
  FK-4 does.
- **FK-8. Drops are checked in the final program.** `check output` runs on
  the program as compiled, where a drop is a call like any other, so a
  `drop` that locks is found at a `let`'s end, after a call, at an
  assignment, in a closure. It needs one more analysis, so Own asks for it
  only when a program has both a lock and a `drop`; on a small program the
  time didn't change measurably (0.5 s).
- **FK-9. A lock isn't the only read of a mutex.** Dropping a handle reads
  it too, which the final program shows. The lock's read is marked
  (`effect_tag`), and is an effect apart (`analysis_effect_is_tagged`).
- **FK-10. The oracle** keeps the locks held and what was locked inside
  each, and traps at a relock or at a lock that reverses an order, though
  the run (one task after another) never stops. With the checks silenced it
  traps on every `_bad` program, and not on `transfer.own` or
  `lock_chain.own`.
