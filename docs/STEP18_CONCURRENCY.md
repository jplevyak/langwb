# Step 18 — Sharing and Tasks in Own: **Immutability and Race Freedom Inferred**

> **Goal:** two additions to Own (Step 17), each inferred from the whole
> program with nothing declared:
>
> 1. **Sharing.** A value that nothing in the program ever writes may be
>    used again after it is moved, so it can have many holders. That gives
>    Own DAGs, persistent lists with shared tails and shared subtrees,
>    without `Rc` and without a declaration. For now the collector frees
>    what is shared; Own is meant to end up with no collector, and then
>    shared values are reference counted (deferred, §8).
> 2. **Tasks.** Structured concurrency (`scope`, `spawn`), plus shared
>    cells and mutexes. A program is rejected when two tasks that can run
>    at the same time can access the same cell and one of them writes it.
>    There is no `Send` or `Sync`, and no thread-safe types.
>
> Both rest on one new query: which objects a piece of code can read and
> write (W1). Step 17 asked where a parameter's value goes; this step asks
> which objects code touches. As in Steps 11, 16 and 17, the work adds
> **no Own-specific C++** and records every workaround in a friction log.
>
> **Status: M0 done (2026-12-06).** The spike answered its questions
> (§10): W1's effects are precise on the five programs and cost under
> half a millisecond; three IFA demand actuators (behind spike variables)
> keep written objects apart from unwritten ones, one task's objects apart
> from another's (two calls deep too), and Calc's records apart without
> W11's flag, with pyc's suite and corpus unchanged (FT-7). The plan is revised (§11).
>
> **M1 done (2026-12-07).** W2 is real: A language declares
> `separate written objects;` and IFA keeps the written objects of each of
> its types apart from the unwritten ones; the store walk is call-context
> matched (FT-2's helper case, `dag_helper`); a violation's reach undoes a
> parent-first join by default, and Calc has no W11 flag. Rule 8 is in
> Own's move checker: `dag`, `dag_split` and `persist` run under the JIT,
> AOT and the oracle, and the twins name the write that stops sharing
> (§10, M1).
>
> **M2 done (2026-12-07).** `scope` and `spawn` lower to closures run at
> the scope's end; a task's loans last to there (rule 9) by Own's closure
> rules, so `par_sum`'s twin is rule 4's and `par_read`'s rule 8's, each
> with a note at the spawn (§10, M2).
>
> **M3 done (2026-12-07).** Cells (`shared`, `get`, `set`) and mutexes
> (`mutex`, `lock`) are Own records with copyable handles; rule 10 is a
> guest-code check over W1's effects (`analysis_effect_*`), through calls,
> between each task and what may run with it. IFA keeps cells apart by
> site and by task (`separate objects of OwnCell by site;`, roots from
> `spawn`), and `counter.own` and its twin pass (§10, M3).
>
> **M4 done (2026-12-07).** `cells`, `par_map` and `nested` run under the
> JIT, AOT and the oracle, and their twins are rule 10's. A race found in
> some of a function's contours names the call that reaches them
> (`analysis_effect_via`); hover shows what a task reads and writes and
> whether a value is shared, and the explorer's record has an `effect`
> table (§10, M4).
>
> **M5 done (2026-12-07).** The oracle checks rule 8 (a store into a
> shared value traps) and rule 10 (two accesses to a cell that may run at
> once, one a write, trap), in the runtime's general race oracle; with
> Own's checker silenced each race twin traps. The LSP shows the twins'
> errors with their notes; OWN.md and the reference manual document
> sharing, tasks, cells and the new API (§10, M5).
>
> **M6 done (2026-12-07).** `OWN_THREADS=1` runs each task on a thread
> from its spawn to its scope's end, and `lock` takes a pthread mutex; the
> programs give the same output, sorted, under the JIT and AOT, and a
> handshake shows the tasks run at once. Rule 11 rejects a scope that ends
> inside a lock its task takes (`deadlock_bad.own`). Two general IFA
> changes: a function passed to C stays live, and a function value in a
> cloned function is the clone that function calls (§10, M6).

---

## 0. Why

### 0.1 Sharing without `Rc`

Own gives every value one owner (rule 1) and has no shared ownership, so
it can't represent a DAG directly. A node with two parents is a use after
a move. Today a program either copies the shared part (a tree, with every
update reaching one copy only) or gives nodes ids and keeps them in one
owned map (Rust's arena-and-index pattern: a lookup per edge, since Own
has no arrays, and a stale id the checker can't see).

The restriction comes from Own's checker alone. The runtime is collected,
and IFA analyzes aliased objects all the time (it is the normal case for
pyc). Aliasing can be observed only through a write. If nothing writes an
object, or anything reachable from it, its holders can't tell whether
they share it or each hold a copy. Rust makes the programmer say so
(`Rc<T>`); the whole program can show it:

```text
type List = Nil | Cons(head, tail);
type Node = Node(label, kids);

let leaf = Node("leaf", Nil);
let a = Node("a", Cons(leaf, Nil));
let b = Node("b", Cons(leaf, Nil));   # leaf has two parents
```

Nothing in the program writes a `Node` or a `List`, so `leaf` may be used
twice. If any function wrote a `Node` that `leaf` could be, the second use
would be the use after a move it is today, with a note at the write.

A value with a `drop` is never shared. Own runs a drop exactly once at a
known point, and a shared value has no such point.

### 0.2 Tasks, and why cells

Own already makes data races impossible. Every value has one owner, a
`&mut` borrow is exclusive while it is in use (rule 4), and Own has no
interior mutability. Two tasks that each hold a `&mut` to one place are a
rule 4 error. Rust needs `Send` and `Sync` only because it also has `Rc`,
`Cell` and raw pointers: values that can be aliased and mutated anyway.
So `scope` and `spawn` need little more than Own's existing checks, and
shared values (§0.1) can be read by any number of tasks with no check at
all, since nothing writes them.

Inference is needed once values can be shared **and** written. This step
adds one such value, the **shared cell**: a handle that is copied, not
moved. Rust decides by type whether a value can cross threads (an
`Rc<RefCell<T>>` never can, even to a single task). Own decides per group
of objects:

```text
fn new_tally() { shared(0) }

scope {
  spawn { let t = new_tally(); count(t, xs); }   # t is this task's own
  spawn { let t = new_tally(); count(t, ys); }   # a different cell
}
```

Each task touches only the cell it made, so the program is race-free.
Rust's per-type rule rejects it. The same program with one cell made
before the `scope` and given to both tasks is rejected, and the error
names both writes. Telling the two `new_tally()` cells apart is the hard
part (§1, W2).

| Feature | Its job here |
|---|---|
| IFA's `CreationSet`s (groups of objects), per contour | what a holder or a task can reach |
| W1: the objects a call reads and writes (like `compute_purity`'s stores) | sharing: is anything reachable from this value written anywhere? Tasks: which cells a task, or the parent during the scope, reads and writes |
| W2: separating a group on demand | precision for both: a written `Node` shouldn't stop an unwritten one being shared; two tasks' cells shouldn't look like one |
| Own's checker (guest code) | where a moved value is used again; which code runs concurrently |
| Own's borrows (rules 3, 4) | borrows captured by a task last to the scope's end; races on everything that isn't a cell |
| The object side table (Step 17 M4) | an oracle for both: a write to a shared object traps, and so does a race in the sequential schedule |

---

## 1. What the Workbench Has Today

- **Own's types are one object group each.** IFA starts every type with
  one `CreationSet` for the whole program and splits it only when an
  operation demands it (`ifa/IFA_2026.md` §3.3, `PYC_CSDCPA1=2`, the
  default). A contour's identity is never where a value came from. Record
  literals are the exception in langwb: each literal is its own type, and
  Calc's W11 gives each `clone_methods_per_cs`, so each contour that makes
  one gets its own group (`src/ifa_bridge/bridge.cc:1604`). Own's types
  are ADT variants (`init_adt_types`), which don't get that flag. So every
  `Node` in a program is one group, and so is every `Shared` cell. With no
  change, a single write to any `Node` stops every `Node` being shared,
  and two tasks' private cells look like one cell. That is W2, and the
  main risk this step carries (§9).
- **What a check can and can't do.** A `check` runs after the analysis,
  so it can't make IFA split anything. Only a violation raised during the
  analysis is a demand (STEP16 §4.1). Calc's `same_constant` is the
  precedent: a primitive whose violation starts IFA's constant splitting.
  Step 14 M3's checks per contour clone functions on a constant demand,
  but cloning a function doesn't separate its objects: their allocations
  join the type's one group again.
- **Stores and points-to.** `compute_purity` (`src/ifa_bridge/bridge.cc`)
  maps a variable to the `CreationSet`s it may hold (`object_avars`) and
  finds stores into objects (`is_store`). `compute_param_modes` follows
  values through calls per contour. W1 is the same walk, collecting
  objects instead of a yes/no answer.
- **No threads.** No langwb language has concurrency, and Own's guide says
  "no threads" (`docs/OWN.md`, *What Own leaves out*). The runtime's
  globals (`_CG_wb_set_emit_sink`, the object side table, the allocation
  statistics) are single-threaded, and Boehm is built and initialized
  without `GC_THREADS`.
- **IFA's async (pyc only).** IFA compiles Python's `async def` and
  generators as coroutines (`Sym::is_async`, `is_generator`;
  `ifa/codegen/cg_emit_llvm.cc`) on a cooperative, single-threaded event
  loop, and types `await` as the identity (`ifa/analysis/NOTES.md` §2.2).
  langwb sets neither flag, and its `_CG_event_loop_run` is a no-op
  (`src/runtime/langwb_rt.c`). A single-threaded loop can't have data
  races, so the coroutines don't help with this step (§8).
- **V's `Code_CONC`.** IF1 still has a concurrent group kind and
  `Scope_PARALLEL`, but `CONC_IMPLEMENTED` is commented out
  (`ifa/if1/pnode.h:13`), and `ifa/CFG_SSU.md` §2.5 calls the code stale.
  Tasks are closures, which IFA analyzes already (§8).

---

## 2. The Language

### 2.1 Forms

Sharing adds no forms: a value that may be shared is simply used again.
Tasks add:

| Form | Meaning |
|---|---|
| `scope { … }` | A block whose tasks are all joined at its end. A task never outlives its scope. |
| `spawn { … }` | A task, inside a `scope`, that runs concurrently with the rest of the scope. It is a closure, so its captures follow Own's closure rules (lent or moved by its own modes). |
| `shared(v)` | A new shared cell holding `v`. A handle is copied, like a number. |
| `get(c)`, `set(c, v)` | Read the cell, replace its value (the old value is dropped). `get` returns a `copy` of the value, or the value itself if it may be shared (rule 8). |
| `mutex(v)` | A new mutex owning `v`. A handle is copied. |
| `lock m as x { … }` | `x` is a `&mut` borrow of the mutex's value for the block. By rule 3 the borrow can't leave the block. |

No borrow into a cell exists, so a cell needs no borrow tracking. The
mutex is the only way to share a value that is updated in place. Because
rule 3 keeps the borrow inside `lock`, a mutex is always safe to share,
and the checker never needs to know whether two locks are the same lock
(§8).

### 2.2 Rules

Rules 1–7 are Own's (OWN.md, STEP17 §2.3).

8. **Unwritten values are shared, not moved.** Using a value moves it
   (rule 1), unless the value may be shared: nothing in the program
   writes any object it may be or reach, and no type it may reach has a
   `drop`. A shared value stays usable after it is passed, stored or
   returned, any number of times, and every holder has the same object.
   "Writes" means any store into a field after construction: `p.f = e`,
   rule 2's move-out-and-put-back, `replace`, and a `&mut` lend to a
   parameter whose mode is write. Building a value with its constructor
   is not a write. The analysis decides this per object group and per
   contour, joined (a value that may be shared in one contour but not in
   another isn't). A cell is never shared this way (`set` writes it); its
   handle is copied instead.
9. **Borrows a task captures last to its scope's end.** A `spawn` lends
   or moves each capture as a closure does (OWN.md, *Closures*), but the
   loan ends at the end of the enclosing `scope`, not after a call.
   Rule 4 then rejects `&mut a` in two tasks, and the parent using `a`
   while a task borrows it. (Rust's `thread::scope` has the same rule.)
10. **No races on shared cells.** In one scope, two pieces of code can
    run concurrently: two tasks, a task spawned in a loop and its own next
    iteration, or a task and the parent's code between that `spawn` and
    the scope's end. If two such pieces of code can access one cell and at
    least one of them writes it, the program is rejected. What each piece
    of code can touch includes every function it calls and every task it
    spawns, per contour (W1). Values shared by rule 8 are never part of a
    race: nothing writes them.
11. **Locks are per mutex.** A `lock` inside a `scope` whose tasks lock
    the same mutex is fine. A `scope` that ends inside a `lock` of a mutex
    that one of its tasks locks is a deadlock, and is an error (M6,
    stretch).

### 2.3 A sample with sharing (`examples/own/dag.own`)

```text
#lang own

type List = Nil | Cons(head, tail);
type Node = Node(label, kids);

fn size(n) {                            # nodes reached, a shared one twice
  1 + sizes(&n.kids)
}

fn sizes(l) {
  match &l { Nil => 0, Cons(k, rest) => size(&k) + sizes(&rest) }
}

fn main() {
  let leaf = Node("leaf", Nil);
  let a = Node("a", Cons(leaf, Nil));
  let b = Node("b", Cons(leaf, Nil));   # leaf is shared: nothing writes a Node
  let root = Node("root", Cons(a, Cons(b, Nil)));
  println(size(&root));                 # 5
}
```

Its twin (`dag_bad.own`) adds `fn rename(n) { n.label = "renamed"; }` and
calls `rename(&mut leaf);` right after `leaf` is made. Renaming `leaf`
would rename the leaf of both `a` and `b`, which is the aliasing rule 1
exists to prevent:

```text
dag_bad.own:23:25: error: 'leaf' was moved into 'Cons' at 22:25
dag_bad.own:22:25: note: moved here
dag_bad.own:17:17: note: it can't be shared: a Node it may be is written here
dag_bad.own:21:2: note: the write is reached through this call
```

A third program, `dag_split.own`, renames `root` instead of `leaf`. It is
race-free and alias-free, but `root` and `leaf` are in one object group
(§1), so without W2 the write to `root` stops `leaf` being shared, and it
is rejected with the same message. With W2 it is accepted. It is the
test of W2 for sharing.

### 2.4 A sample with tasks (`examples/own/counter.own`)

```text
#lang own

type List  = Nil | Cons(head, tail);
type Stats = Stats(hits, misses);

fn classify(xs, stats) {
  match xs {
    Nil => 0,
    Cons(x, rest) => {
      lock stats as s {
        if x > 0 { s.hits = s.hits + 1; } else { s.misses = s.misses + 1; }
      }
      classify(rest, stats)
    }
  }
}

fn main() {
  let left = Cons(1, Cons(0, Nil));
  let right = Cons(3, Nil);
  let stats = mutex(Stats(0, 0));
  let seen = shared(0);
  scope {
    spawn { classify(&left, stats); set(seen, get(seen) + 1); }
    spawn { classify(&right, stats); }
  }
  println(get(seen));                    # 1
  lock stats as s { println(s.hits); println(s.misses); }   # 2, 1
}
```

The program is accepted: `stats` is a mutex, and `seen` is written by one
task only. Its twin's second task also does `set(seen, get(seen) + 1)`:

```text
counter_bad.own:28:4: error: tasks may race on the shared cell made at 25:13 (rule 10)
counter_bad.own:27:36: note: written here, in the task spawned at 27:4
counter_bad.own:28:37: note: written here, in the task spawned at 28:4
counter_bad.own:25:13: note: help: make it a mutex, or give each task its own cell
```

(M3's message; a race with the parent's code after the spawn says "a task
and its parent may race", with the parent's access "in the parent's
code, while that task may run".)

### 2.5 Lowering

| Surface | Core | After the checks |
|---|---|---|
| a moved use of a value rule 8 shares | `own_move(x)`, as today | `x` (no change: a move was always the pointer) |
| `scope { b }` | `own_scope(b)`, a marker the checker reads | sequential: a list of the scope's tasks, run in order at its end (M2); threaded: `_CG_wb_scope_end` joins them (M6) |
| `spawn { b }` | `own_spawn(\|\| b)` | appends the closure to its scope's list / `_CG_wb_spawn` |
| `shared(v)` | a record `Shared(val)` made by `own_shared` | the same record |
| `get(c)`, `set(c, v)` | `own_get`, `own_set` (transfers name the field) | a field load (with `copy`, unless rule 8 shares the value) and store |
| `mutex(v)`, `lock` | a record `Mutex(val)`; `own_lock(m, \|x\| b)` | sequential: the call; threaded: a pthread mutex around it |

Sharing costs nothing at run time: a move already passes the pointer, so
rule 8 changes only what the checker accepts and where drops go (a
shared value has no `drop`, so none). Erasure uses the analysis hooks, as
Own's references do.

### 2.6 Why the sequential schedule is enough at first

If a program is race-free, running its tasks one after another is one of
its valid schedules, so the checker, the oracle and the target programs
don't need real threads. Tasks run **at the scope's end, the last spawned first** (M2's lowering nests each task around the rest of its scope),
not when they are spawned: a parent that holds a lock while spawning
would otherwise deadlock against its own task, which real threads would
not do. Running at the end deadlocks only where real threads would also
deadlock (rule 11).

Race freedom isn't determinism. Two tasks that update a mutex in turn can
leave it in an order that depends on the schedule, so §3's expected
outputs avoid printing order-dependent state, and the threaded runtime's
tests (M6) compare sorted or final output.

---

## 3. Target Programs (Written Before the Grammar)

Each has a `_bad` twin with one mistake, and the expected message.

| Program | Shows | Twin's errors |
|---|---|---|
| `dag.own` (§2.3) | a node with two parents; `size` counts it twice | the shared node renamed (§2.3) |
| `persist.own` | persistent lists: two lists share a tail; a persistent map whose `insert` returns a new tree sharing the untouched subtrees | a function that writes a list cell in place |
| `dag_split.own` (§2.3) | one `Node` written, another shared (needs W2) | none: it is W2's test |
| `par_sum.own` | two tasks sum the halves of a list (`&`) into their own `&mut` results; no cells | both tasks `&mut total` (rule 4, via rule 9); the parent reads `total` before the scope ends |
| `par_read.own` | a shared DAG (rule 8) read by four tasks, with no check needed | a task that writes a node of it (rule 8 then moves it, and rule 9 rejects the second task's use) |
| `counter.own` (§2.4) | a mutex shared by two tasks, a cell written by one | a cell written by two tasks |
| `cells.own` | per-cell precision: `new_tally()` called in each task (W2); a cell made by the parent and only read by every task | the parent writes the read-only cell between `spawn` and the scope's end |
| `par_map.own` | `par_map(&l, f)` spawns a task per element; `par_map(&l, show)` is fine and `par_map(&l, tally)` races on `tally`'s cell, which only the second contour reports | a `spawn` in a loop that writes a cell made outside the loop (it races with itself) |
| `nested.own` | a task that opens its own `scope`; the effects of its subtasks count as its own | a subtask writes a cell its parent task's sibling reads |

---

## 4. The Checker

Analysis-stage `check`s in `own.lang`.

**Sharing** (in Own's move checker, M1). Where the checker would report a
use after a move, it first asks whether the value may be shared
(`analysis_is_unwritten`, W1) at the moved use, joined over contours. If
so, the move is a share: the variable stays owned, and its drop (none,
since nothing it reaches has a `drop`) is unchanged. If not, the error
gets a note at a write that prevented sharing
(`analysis_unwritten_site`), with the call that reached it when the write
is in a callee. A value that isn't shared is never reported for that
alone: the program needs a second use for rule 8 to matter.

**Races** (per `scope`, after the move and borrow checker, M3):

- **Concurrent segments.** For each scope, the segments that may run at
  the same time: each `spawn` site's task; the parent's code from each
  `spawn` to the scope's end (a segment that grows with each spawn); and
  for a `spawn` inside a loop in the scope, a second copy of that task.
- **Effects.** For each segment, the cells it can read and write: W1 on
  each call it makes, and on the closure the task is, joined over call
  targets and contours, plus its own direct `get`s and `set`s.
- **Conflicts.** For each pair of concurrent segments and each cell group
  in both, if either segment writes it: a conflict, with where the cell is
  made and each segment's access site (W1 gives a site per effect, as
  `analysis_param_mode_site` does for modes).
- **Before reporting, demand a split** (W2). Report only a conflict that
  survives it, or one W2 can't separate (with a note saying so).
- **Messages** in Own's terms: the cell, where it is made, where each task
  reads or writes it, and the call chain when the access is in a callee.

As in Step 17, the walk over a function in order is guest code, and the
whole-program part (what code can touch) comes from IFA.

---

## 5. Feature Matrix

| Construct | Needs | Milestone |
|---|---|---|
| sharing unwritten values (rule 8), per type | W1 (whole program), the move checker | M1 |
| notes at the write that prevents sharing | W1's sites | M1 |
| sharing when only some values of a type are written | W2's `separate_from_written` | M1 |
| Calc's records split on demand, W11's flag removed | W2 | M1 |
| `scope`, `spawn`, sequential run | grammar, W4 | M2 |
| borrows captured by tasks (rule 9) | W3 | M2 |
| shared values read by tasks | rule 8 (no new check) | M2 |
| `shared`, `get`, `set`, `mutex`, `lock` | grammar, prims with transfers | M3 |
| races on cells (rule 10), direct and through calls | W1 per call, the checker's segments | M3 |
| per-contour races (`par_map`), per-call cells (`new_tally`) | W1 per contour, W2's `separate_between` | M4 |
| showing sharing and effects | W6 | M4 |
| oracle for sharing and races | W5 | M5 |
| real threads | W7 | M6 (stretch) |
| deadlock at a scope's end (rule 11) | the checker, mutexes by group | M6 (stretch) |

---

## 6. Workbench Work This Needs

Each item gets a minilang-only test, as Step 17's did.

**W1. What code reads and writes.** For a call `c` (or a closure's
creation): `analysis_effect_count(c)`, `analysis_effect_object(c, i)` (an
object group, named by a node that makes it), `analysis_effect_writes(c,
i)` and `analysis_effect_site(c, i)`: the objects the call and everything
it calls may read or write, joined over targets and contours. For a
value: `analysis_is_unwritten(n)`, true when no object `n` may hold, nor
any object reachable from one through fields, is written anywhere in the
program after construction, and `analysis_unwritten_site(n)`, a write
that makes it false. Built like `compute_purity` and
`compute_param_modes` in `src/ifa_bridge/bridge.cc`: per contour, the
`CreationSet`s each load and store reaches (`object_avars`), propagated
up the call graph to a fixed point; "unwritten" is the program's effects
(from `main`) with reachability through field `AVar`s. A type filter
keeps the per-call lists short (tasks ask only for `Shared`). This is
general: `analysis_is_pure` is W1 collapsed to "writes nothing it didn't
make", and any language can ask what code touches or whether a value is
immutable in practice.

**W2. Separate an object group on demand** (decided: an IFA demand).
Sharing and tasks both need objects of one type told apart: the written
`root` from the shared `leaf`, one task's cell from another's. IFA splits
a group only when an operation demands it (`ifa/IFA.md` §1), and this is
such a demand, so W2 is a new demand kind in IFA, not a structural
split:

- **The demand.** A primitive whose transfer raises a violation when the
  objects it sees must be apart from others in their group:
  `separate_from_written(x)` (the objects `x` may hold must not be
  written anywhere) and `separate_between(x, y)` (the objects `x` and `y`
  may hold must not share a group). IFA's partitioner
  (`CS_DEF_PARTITION`, `ifa/IFA_2026.md` §5) answers it by splitting the
  group according to which definitions reach which use, following the
  demand from a field read back to the field's setters where it has to,
  then analyzes again. A demand the partitioner can't meet (the same
  definition really does reach both uses) stays a violation, and becomes
  the user's error with the write or access it names.
- **Who raises it.** A `check` runs after the analysis and can't demand
  anything (§1). So when Own's move checker finds a second use of a value
  whose group is written, or the race check finds two tasks sharing a
  cell group, an analysis-stage rewrite wraps the use in the demand
  primitive, and the analysis stage's rounds (Step 16 W4) run the
  analysis again. The check then runs on the split result. This is
  Calc's pattern: its `same_constant` is the primitive whose violation
  is the demand.
- **Calc moves to it too.** Calc's W11 gives every record literal type
  `clone_methods_per_cs` (`src/ifa_bridge/bridge.cc:1604`), so each
  contour that makes a record makes its own group: a structural split,
  made whether or not anything needs it. With W2, Calc's `same_constant`
  violation on an exponent read from a record demands the record group's
  split instead, and the flag is removed. STEP16 §4.3 wrote and measured
  the IFA change this needs (a demand followed from a field read into the
  record's setters) and dropped it only because W11 made it unnecessary.
  Calc's programs and the `s16_units_*` and `s16_same_constant_*` tests
  are the check that the migration loses nothing.
- **Why not a structural split.** Giving Own's types `clone_methods_per_cs`
  (a group per contour), or a group per allocation site
  (`PYC_CSDCPA1=0`'s behaviour, per type), would be smaller changes, but
  they make groups nobody asked for, which IFA's principles count as a
  defect. A group per contour also wouldn't separate `dag_split.own`'s
  nodes, which are made in one contour of `main`.

**W3. Loans to a scope's end** (guest only, `own.lang`). Own's checker
ends a borrow at its last use or its call's end. A task's captures end at
the scope's end. This is like FO-49's temporaries that live to the end of
their statement.

**W4. Sequential lowering** (guest only). `scope` and `spawn` lowered in
`own.lang` to a list of closures run at the scope's end. No runtime
change.

**W5. The oracle.** Two run-time checks in the object side table
(`_CG_wb_object_state`), in the oracle lowering Own already has:

- **Sharing:** a moved use that rule 8 accepted marks the object (and
  what it reaches, lazily, at the next store) as shared; a store into a
  shared object traps. Only an analysis bug can trigger it.
- **Races:** `own_get` and `own_set` record the last scope instance, task
  and access kind for each cell, and trap when a task of the same live
  scope instance (or its parent, during it) accessed it with a write
  involved. It runs in the sequential schedule and checks rule 10 exactly,
  with no threads and no timing dependence, the way Eraser checks a lock
  discipline.

The side table's one `int64` per object may not fit a scope instance, a
task and the flags; if not, it stores a small struct, as a general change.

**W6. Showing it.** Hover on a value shows "shared: nothing writes it" or
the write that stops it; hover on `spawn` lists the cells the task reads
and writes. The explorer's record gains an `effect` table (call, contour,
object, kind, site), next to `param_mode`.

**W7. Real threads** (stretch). `_CG_wb_spawn` / `_CG_wb_scope_end` on
pthreads, Boehm built with `GC_THREADS` and threads made through
`GC_pthread_create`, a lock on the emit sink and the side table, and a way
for the runtime to call a guest closure (a generated entry per closure
type). Usable by other languages; `langwb build` links `-lpthread` only
when a program spawns.

**C++ policy** (as Step 17 §6): no Own-specific C++. W1, W2, W5's side
table and W7 are general.

---

## 7. Milestones

| | Scope | Done when |
|---|---|---|
| **M0** | A spike, 3 days at most: W1 prototyped behind an env var; `dag`, `dag_split`, `counter`, `cells` and `par_map` written in minilang with the core primitives by hand; W2's `separate_from_written` prototyped in IFA on `dag_split`, and on Calc's units with W11's flag off | §10 answers: are W1's effects precise (no false writes) on the five programs? Does the partitioner separate `dag_split`'s nodes, and Calc's records without W11? Can it follow a demand from a field read to the setters, or does that need STEP16 §4.3's walk back? What do W1 and W2 cost? The plan is revised (§11). |
| **M1** | sharing: rule 8 in the move checker, W1, notes at the write, W2's `separate_from_written`; Calc moved to W2 and W11's flag removed | `dag.own`, `persist.own`, `dag_split.own` and the twins pass under the JIT and AOT; every existing Own program and twin is unchanged (`tests/own_drop_everything.py` too: with every type dropped, nothing may be shared); Calc's programs and tests pass without W11, and `make test` takes no longer. |
| **M2** | `scope`, `spawn`, W3, W4 | `par_sum.own` and `par_read.own` run; their twins' errors are rule 4's and rule 8's, with a note at the scope. |
| **M3** | `shared`, `mutex`, `lock`; rule 10 for direct accesses and through calls | `counter.own` and its twin pass; the message is §2.4's. |
| **M4** | per contour, W2's `separate_between` for tasks, W6, nested scopes | `cells.own`, `par_map.own`, `nested.own` and their twins pass; hover shows sharing and effects. |
| **M5** | W5, the LSP, the interface, sections in OWN.md | every program runs the same under the JIT, AOT and the oracle; the LSP shows the twins' errors. |
| **M6** | stretch: W7, rule 11 | the programs run on threads with the same (sorted) output; a deadlock twin is rejected. |

Sharing (M1) is useful without tasks and lands first. Each milestone ends
with its friction-log entries written (§10).

---

## 8. Alternatives Considered

- **An explicit `share(v)`** (a copyable handle to a frozen value, read
  only through a borrow). Rejected, and to be avoided if at all possible.
  It would be easier to check and to explain (the error at the `share`,
  not at a write in another function), but it is a declaration, which Own
  exists to infer, and it splits the world into shared and plain values
  the way `Rc` does. Rule 8's errors are to be made clear by their notes
  (§9.1), not by adding it.
- **Structural splits for W2** (a group per contour or per allocation
  site for Own's types). Rejected: see W2.
- **Reference counting** (deferred, and where Own is going). Own is meant
  to end up with no collector (Step 19, [STEP19_NO_COLLECTOR.md](STEP19_NO_COLLECTOR.md)),
  and then shared values are reference counted: the share that rule 8
  accepts becomes an increment, and the end of a holder's scope a
  decrement. It needs no cycle collector: a value rule 8 shares is never
  written, and a value built only by constructors can't contain itself,
  so shared values never form cycles. Counting also lifts rule 8's
  "no `drop`" condition: a shared value's drop runs at its last release,
  which is a known point once the count is exact. Until the collector
  goes, counts would be writes on every share for nothing, so this waits
  for that ROADMAP item.
- **Build, then freeze** (deferred, recognized as something that might be
  done). A value written while it has one owner, then shared after its
  last write: common in Rust (build mutably, then wrap in `Rc`), and more
  permissive than rule 8. It needs the order of the writes and the
  shares, which the per-function move checker knows but W1
  (flow-insensitive, whole program) doesn't. With reference counting it
  also has to keep the no-cycles argument above: writes before the freeze
  could tie a value to itself. Not in this step (§9.2).
- **Async/await on IFA's coroutines.** The backend has them, but they run
  on a single-threaded cooperative loop, so there are no data races to
  find. The check there is atomicity across `await` (state read before an
  `await` assumed unchanged after it), a different analysis with a
  different runtime (langwb's event loop is a stub). A later step could
  add it on top of tasks.
- **A language with free aliasing** (MLite with `spawn`), checked with
  locksets, as RacerD or Chord do. Every mutable record is then a
  potential race, and showing that two accesses hold the *same* lock
  needs must-alias facts, which IFA's points-to (may-alias) doesn't give.
  Own's ownership removes both problems: owned values can't race, shared
  ones aren't written, and the mutex's borrow can't escape the lock. That
  leaves inference only for cells.
- **`Send` and `Sync` per type, inferred.** Simpler (a type is `Sync` if
  no task writes a cell of it), but it gives up the per-group precision
  that is the reason to use IFA: `cells.own` would be rejected.
- **Reviving `Code_CONC`.** It models concurrency inside one function's
  control flow. IFA is flow-insensitive over a function's variables, and
  tasks as closures give the analysis everything it needs.
- **Real threads first.** Every checker bug would be a nondeterministic
  one, and the collector and runtime would need to be thread-safe before
  the first program runs. The sequential schedule (§2.6) and the oracle
  (W5) test the rules first.

---

## 9. Open Questions

1. **Action at a distance.** Under rule 8, adding a write anywhere can turn
   a far-away second use into an error. The note at the write (W1's site)
   and the call that reached it are meant to make that clear; M1's twins
   check the messages read well. If they don't, the messages get better
   (the chain from the write to the shared use, hover on the value), not
   a `share(v)` declaration (§8).
2. **Values built by writes.** A list built by appending in place, or a
   tree whose fields are set after construction, is written, so it is
   never shared, even after the last write. `persist.own` is written
   without in-place building. "Build, then freeze" (§8) is deferred; M1's
   friction log records each program that wanted it.
3. **How far can the demand reach?** Every value of a type starts in one
   group (§1). The partitioner splits a group by the definitions that
   reach each use; `leaf` and `root` in `dag_split.own` are made by
   different constructor calls, which it should separate. `new_tally()`'s
   cells are made by one call in one function, reached from two tasks, so
   separating them also needs `new_tally`'s contour split per task:
   whether a group demand can drive that is M0's hardest question. Where
   the demand can't be met, sharing and races stay per group, and the
   program is rejected with a note naming the write or access that
   couldn't be told apart.
4. **Cells inside values.** A cell stored in a record that a task borrows
   is reachable from the task. W1 follows loads, so the task's effects
   include it, but only for what it actually reads. A cell inside a value
   makes the value written (`set` writes the cell), so it is never shared
   by rule 8: its handle has to be copied out. Check both in M0.
5. **Loops and recursion that spawn.** A `spawn` in a loop races with
   itself (§4). A recursive function that spawns in a scope it opens
   (`nested.own`) races only within one scope instance, but its effects
   are joined over every instance, so its siblings may conflict falsely.
   This is acceptable if conservative; M4 records it.
6. **`get` and `set` as one step.** `set(c, get(c) + 1)` from one task is
   fine, but it isn't atomic. With two writers, rule 10 rejects it, which
   is right; an `update(c, f)` under a hidden lock would be a cheaper fix
   for programs than a mutex. Only add it if a target program needs it.
7. **Errors across modules**, as in Step 17 §9.5.
8. **Cost.** W1 is a fixed point over contours like the mode pass (under
   5 ms in Step 17); conflicts are pairwise per scope. M0 measures both,
   and W2's options' cost to `make test`.

---

## 10. Friction Log

Same format as [STEP17_OWNERSHIP.md §10](STEP17_OWNERSHIP.md): each entry
names the friction, the workaround, and the fix (or why there is none).
Entries are numbered FT-1 onward.

### M0: the spike (2026-12-06)

The programs are in [`examples/own/m0_tasks/`](../examples/own/m0_tasks/),
written in minilang: `dag`, `dag_split`, `cells`, `cells_deep` (the cell
made two calls deep), `counter_bad` and `par_map`. A task is a function
named `task...` (the spike's stand-in for `spawn`), run in order; a cell
is a `Shared` record. `LANGWB_DEBUG_EFFECTS=1` prints each object group
(where it is made, and where it is written or `UNWRITTEN` deep) and each
contour's reads, writes and callees, after every analysis. The spike's
switches: `LANGWB_SPIKE_STORE_SPLIT` (the store demand on every variant
type), `LANGWB_SPIKE_ROOT_SPLIT` (the root demand, with the `task...`
functions as roots), `LANGWB_SPIKE_NO_W11` (no `clone_methods_per_cs` on
records) and `IFA_SPIKE_JOINVIOL` (a violation's reach is a JOINSPLIT
demand); `IFA_DBG_STORESPLIT` and `IFA_DBG_ROOTSPLIT` trace the two new
actuators. `tests/run_tests.sh` pins the answers (`s18_m0_*`).

**The answers.**

1. **W1 is precise.** On the five programs every group's written or
   unwritten verdict, and every contour's reads and writes, is what the
   program's comments predict, after FT-4. `par_map`'s spawned
   `task_each` reads only `Box` in its `show` contour and writes the cell
   in its `tally` contour, so a race check would report the second only.
   A store is construction when its object is the result of a `new` (how
   constructors and record literals lower), and that is enough: no
   constructor shows up as a writer.
2. **The partitioner separates them, with new keys.** IFA's
   `split_css_by_defs` keys creation points by the *types* written into a
   group, which can't tell `root` from `leaf` (both get a string label).
   Two small actuators in `ifa/analysis/fa.cc`, run in the same stage
   when nothing else acted, do it: `split_css_by_stores` (FT-2) and
   `split_css_by_roots` (FT-3). Calc needs neither: a third change lets
   a violation's backward reach undo a parent-first join (FT-5), and
   Calc passes without W11.
3. **No field-to-setter walk** (STEP16 §4.3's dropped IFA change): Calc's
   violation already reaches the merged record group.
4. **Cost.** W1: 0.05 ms on MLite's `expr_eval` (37 contours), 0.36 ms on
   Own's `tree` (202). W2: `dag_split` gains one contour (`size` sees two
   `Node` groups); `cells` goes from 8 contours to 12 (`new_tally`,
   `count`, `get` and `set` per cell); Calc's programs take the same
   passes and time with the demand as with W11, give the same output, and
   their bad twins the same errors. The whole suite passes with the store
   demand on every variant type of every program.

**Friction.**

- **FT-1. Every value of a variant type is one group.** Confirmed: the
  four `Node` constructor calls in `dag` are one `CreationSet`, and one
  `rename` of `root` makes every `Node`, and every `Cons` holding one,
  written. W2 is needed for sharing, not only for tasks.
- **FT-2. A store demand needs its own key.** `split_css_by_stores`: for a
  demanded type, walk `backward` from the object of every non-construction
  store into a group; creation points the walk reaches are written, the
  rest move to a new group. On `dag_split` it separated `root` (written)
  from `leaf`, `a` and `b`, and after re-analysis `List::Cons` became
  unwritten too. The walk is not call-context matched (as route 4's is):
  a helper that passes both kinds through would merge them. None of the
  programs does; M1's should include one. *(M1: it did merge them
  (`dag_helper`, a `pass` both nodes go through); the walk now uses route
  4's `callctx_step`, and they stay apart.)*
- **FT-3. A task demand needs its own key, too.** IFA's per-caller split
  groups callers by the types they contribute, and its comments call an
  unconditional per-caller fan-out a defect. `split_css_by_roots` keys by
  *which roots reach a contour* (a bitmask over the front end's roots,
  through live call edges): creation points in contours with different
  root sets get a group each, and a creation point reached from two
  roots climbs to the nearest contour whose callers differ in roots and
  splits it by them. `cells`: `new_tally` split, then one group per task.
  `cells_deep`: `make_counter` split on one pass, `new_tally` on the next,
  then the groups. `counter_bad`'s cell is made by the parent (reached
  from no root), so it stays one group and the race stays visible.
- **FT-4. An `EntrySet`'s incoming `edges` keep edges from before a
  split.** `task_each`'s `show` contour listed an edge to `tally`'s
  closure, so W1's first version gave it `tally`'s writes. The fix:
  callees from each caller's `out_edge_map`, and in the root actuator an
  incoming edge counts only if its caller still lists it. Any langwb pass
  that walks callers needs the same (Step 17's mode pass already used
  `out_edge_map`, FO-3).
- **FT-5. Calc without W11.** As STEP16 §4.1 found, three tests fail
  (`s16_units_helper`, `s16_units_shared_function`, `s16_w12_kinematics`:
  `invalid argument to 'same_constant'`): the constant demand splits
  `qadd`'s contours, but each split contour's record joins its parent's
  group (parent-first), so the exponents merge again. IFA's JOINSPLIT
  undoes exactly that join, but only on an unrepresentable element. With
  a violation's backward reach as a demand too, when every creation point
  is in a contour the constant demand split (`es_wants_any_constants`),
  the whole suite passes without W11. (Any violation was too broad for
  pyc: FT-7.)
- **FT-6. Naming the demand up front is enough.** The design (W2) has a
  check find the conflict, rewrite the use into a demand primitive, and
  run the analysis again. In the spike the front end names the types (and
  the roots) before the analysis, and the actuators act only where the
  program makes the distinction (some objects written and others not; two
  roots reaching one group): with every variant type demanded in every
  program, the suite passes and nothing else splits. No primitive, no
  extra round.

- **FT-7. pyc.** `IFA_SPIKE_JOINVIOL` changes IFA for every front end,
  so pyc (at `ea0c4fd7`, with the spike's IFA diff applied) was run with
  the same binary both ways. Without the variable everything is as on
  pyc's main: `ifa --test` 58/0, `test-ir` 0 failed, `test_pyc.py` 650/0
  on both backends, the explorer smoke and DParser checks
  (`test-links` needs a git checkout and was skipped). With the first
  version (any violation's reach a demand), two programs no longer
  compiled: `itertools_more` (`expression has no type` in
  `combinations`) and `pathlib_glob` (`illegal call argument type`).
  Adding `higher_stages_idle` fixed only the second. Tying it to the
  constant demand (FT-5's condition) fixed both: `test_pyc.py` 650/0 on
  both backends, and the shedskin sweep (77 programs) identical program
  for program, 76 compiled and `othello3` timing out both ways. The other
  two spike actuators are inert on pyc (it names no demands). Two compile
  timeouts in one run (`collections_dict_subclasses`,
  `collections_more`) were load: alone, each compiles in 12 s both ways.

### M1: sharing (from 2026-12-07)

**W2 made real.** The two demands are IFA's API (`ifa.h`, `IFA.md` §6,
`CS_DEF_PARTITION`), with no spike in their names. A language asks for
the store demand with a `.lang` declaration, `separate written objects;`
(`PrimRegistry::separate_written`, inherited by languages built on it),
which names every ADT variant and record type its programs declare. The
root demand stays behind `LANGWB_SPIKE_ROOT_SPLIT` until `spawn` names the
roots (M3). The violation-reach JOINSPLIT (FT-5) is IFA's default
(`PYC_JOINVIOL=0` turns it off), and Calc's record types no longer get
`clone_methods_per_cs`: W11 is gone, and `s16_units_*` and `s16_w12_*` pass
without it. `make test`'s suite: 120.8 s and 120.6 s before, 121.9 s and
124.5 s after (within the noise of one machine). `own.lang` declares
`separate written objects;`: every Own program, golden and
drop-everything twin is unchanged with it. pyc (at `ea0c4fd7`, with this
IFA): `make test` green, `test_pyc.py` 650/0 on both backends.
`collections_more` timed out once under load (as in FT-7) and compiles in
the same time alone with and without `PYC_JOINVIOL=0`.

**Rule 8** (2026-12-07). Three queries (W1 as a query, per node, joined
over contours): `analysis_is_unwritten(n)`, `analysis_unwritten_site(n)`
and `analysis_unwritten_reason(n)` (the write that stops sharing, and
"a Node it may be is written here" or "a Cons it reaches ..."), and
`analysis_unwritten_call(n)` (the call in `n`'s function that reaches the
write). `compute_unwritten` in `bridge.cc` finds each group's writes and
which groups reach a written one. In `own.lang`, `own_consume` doesn't
record a move of a value `own_shares` (unwritten, and reaching no type
with a `drop`), so the oracle (FO-43) doesn't mark it either, and
`own_report` adds the two notes. `dag.own`, `dag_split.own` and
`persist.own` run the same under the JIT, AOT and the oracle; `dag_bad`
and `persist_bad` name the write; with every type given a drop (the
drop-everything twins) nothing is shared. `make test`: 1185 passed.

- **FT-9. A primitive's result that is its argument didn't flow from it.**
  `transfer_result_argument` and `transfer_result_lends` gave the result
  the argument's types, with no link, so the store walk stopped at
  `own_mut(root)` and `dag_split` stayed one group. Now the argument flows
  into the result (`flow_vars`); `transfer_result_copy` doesn't (a copy is
  another object). With rule 8 off, the whole suite is unchanged by it.
- **FT-10. Step 17's twins moved values nothing writes.** Under rule 8
  those moves are shares, and 14 tests lost their errors: `stack_bad`'s
  `Point`s, `tree_bad`'s `Leaf` (`detach_left`) and `Entry`, the FO-43
  oracle's `Box`. Each twin now writes what it moves, on the line that
  makes it (`let p = Point(1, 2); p.y = 3;`), so every line number the
  tests name is the same; the FO-43 template's `keep` writes its `Box`. A
  write elsewhere wouldn't do: W2 keeps a written object apart from the
  twin's. Two of `push`'s notes changed: its `Point`s are now two groups,
  so it has two contours, and the join reports another true reason
  (`10:4 ... field 'items' of another object`, `11:4 ... its field
  'size'`).
- **FT-11. A borrow of a shared value is the value.** `persist.own`'s
  `insert` matches its parameter, so the parts are borrows (Step 17 M5),
  and rule 3 refused storing them in the new node. A borrow is now stored
  or kept like its value when the value may be shared, or holds no record
  (a number, a string). The checker also runs on contour copies a check's
  split made; in the copy for `insert(Leaf, ...)` the `Node` arm is never
  reached, has no analysis facts, and counts as holding no record.
- **FT-12. An error with two notes.** `syntax_error_note` takes one.
  `syntax_note(at, msg)` queues a note for the session's next error,
  after its own note.
- **FT-8. The M0 programs are minilang, and the demand is a language's.**
  `examples/own/m0_tasks/shared_ml.lang` is minilang with the declaration;
  the tests run each program with `#lang shared_ml` in place of its first
  line (a comment), so the line numbers the patterns name are the same with
  and without the demand.

### M2: scope and spawn (2026-12-07)

`scope { ... }` and `spawn { ... }` are Own grammar (`scope_e`, `sitems`);
`spawn` lowers to `{ let __task_19_4 = || { ... }; { let r = { rest of
the scope }; __task_19_4(); r } }`. `par_sum.own` and `par_read.own` run
the same under the JIT, AOT and the oracle; `par_sum_bad` is rule 4's
(two tasks' `&mut total`, the parent reading `total`), `par_read_bad`
rule 8's (a task writes `root`, so the first task moves it in). No C++.
`make test`: 1198 passed.

- **FT-13. Rule 9 and W4 are Own's closure rules.** A `let`-bound closure
  lends its captures while it is used (OWN.md, *Closures*), and a task's
  closure is used at its scope's end, so its loans last to there without
  new checker code (W3). Nesting each task around the rest of its scope
  runs the last spawned first; §2.6 is changed to say so (any order at
  the scope's end is a valid schedule of a race-free program).
- **FT-14. `spawn` only directly in a scope.** A scope's items mirror a
  block's, with `spawn` among them; a `spawn` elsewhere (in a loop, a
  branch, a nested block) is a syntax error. M4's `par_map` (a `spawn` in
  a loop) needs a task list instead of nesting.
- **FT-15. Messages name the task.** A task's closure is bound as
  `__task_<line>_<col>` and marked `own_task`; `own_who`,
  `own_task_reason` and `own_into` say "the task spawned at 19:4", and a
  conflict's note is at the spawn ("spawned here: it may run until its
  scope ends (rule 9)"), not at the scope's `}`: the spawn knows its
  location, not its scope's end.
- **FT-16. A closure that keeps a value shares it too.** Rule 8 had to be
  in `own_capture` as well as `own_consume` (`par_read`'s tasks keep
  `root`), and a borrow a closure keeps is the value when
  `own_borrow_is_value`. `higher_order_bad`'s `use_after_capture` now
  writes the `Box` it moves into its closure, on the same line (FT-10).

**Not done in M0:** the race check itself (pairs of concurrent segments,
§4), sharing in the move checker (rule 8), and the store walk through a
shared helper (FT-2).

### M3: cells, mutexes and races (2026-12-07)

`shared(v)` is an `OwnCell(v)`, `mutex(v)` an `OwnMutex(v)`; `get` and
`set` are a copied field read and a field store, and `lock m as x { b }`
lends `x` mutably to the mutex's value for the block. Rule 10 is guest
code (`own_races`, from `check core lambda`): for each task, its call's
effects against those of the rest of its scope (the parent's code after
the spawn, later tasks' calls, inner scopes). `counter.own` runs the same
under the JIT, AOT and the oracle; `counter_bad` is §2.4's error.
`run_tests.sh`: 1209 passed.

- **FT-17. W1 is a query per node.** `analysis_effect_count/group/type/
  writes/site/made`: what evaluating a node reads and writes, through
  every call (each contour's effects joined with its callees', to a fixed
  point), with an access site and where the group is made. A field
  store's effect is on its field name node (the form's value is the value
  stored, so the bridge records the store there; two dump goldens gained
  a typed field name).
- **FT-18. Cells are named by site.** Every cell is one `OwnCell` group
  until something splits it, so `c` and a cell in another variable looked
  like one. A third demand, `ifa_demand_site_separation(type)`
  (`split_css_by_sites`), keeps a type's objects made at different
  creation points apart; a language asks for it with `separate objects of
  T by site;`. The same declaration demands root separation for those
  types, with the roots the lambdas marked `analysis_root`: Own's `spawn`
  marks its closure, so `LANGWB_SPIKE_ROOT_SPLIT` and the spike's
  `task...` names are gone (as are the two M0 tests that used them; Own
  tests take their place: `s18_m3_own_cells`).
- **FT-19. The root split climbs over every caller.** It climbed from a
  creation contour only while there was one caller, so a cell made in
  `fresh`, called from `work` and from `deeper` (both under both tasks),
  never reached the contours whose callers differ. The climb is now
  breadth first over live callers (bounded at 256 contours).
- **FT-20. Handles are copied.** A cell's or a mutex's handle is not
  owned (`own_owned` is false for them, and they need no drop), so tasks
  can each use one without a move or a loan; the `__m__` name was the
  match lowering's (the lock uses `__lk__`).
- **FT-21. A cell inside a mutex is checked as if unlocked.** Rule 10
  doesn't know which accesses are under a lock, and a cell's handle can
  be copied out of a lock block, so `mutex(shared(0))` locked by two
  tasks is reported. A mutex's value should be data (a record), not a
  cell; a lockset analysis would be the fix if a program needs it.

### M4: per contour, nested scopes, and showing it (2026-12-07)

`cells.own` (a cell per task from one helper; a cell the parent makes and
the tasks only read), `par_map.own` (a task per element) and `nested.own`
(a task with its own scope) run the same under the JIT, AOT and the
oracle. `cells_bad` writes the read-only cell in the parent after the
spawns; `par_map_bad` maps a closure that counts into a cell made outside;
`nested_bad` has a subtask write a cell its parent task's sibling, and its
own sibling, read. `run_tests.sh`: 1228 passed.

- **FT-22. `par_map` without a loop.** FT-14 kept `spawn` directly in a
  scope, so `par_map` is recursive: `Cons(h, t) => scope { spawn { f(h); }
  par_map(t, f) }`. Each element's task may run with the rest of the list's
  (the recursive call is the code after the spawn), which is §3's "a spawn
  in a loop races with itself". A `spawn` in a `while` still waits for a
  task list.
- **FT-23. Effects per contour.** IFA gives `par_map` a contour per
  closure passed; W1's effect on a node joins them, so a race shows in
  `par_map`'s body whichever call causes it. `analysis_effect_via` gives,
  when only some contours have the effect, a call from outside the
  function (climbing its recursive calls) that reaches one, and the error
  says "the race is in the calls from here (not every call races)". IFA's
  clones of a function are `Fun`s of their own: the contours are counted
  by the function's sym.
- **FT-24. Where a race is reported.** At the outermost call or access in
  the code after the spawn that has the effect (the recursive `par_map(t,
  f)`), not the scope's rest as a whole (whose location is the spawn's).
  When the access is in a function that call reaches, the note says "in
  the call at 15:6 in the parent's code".
- **FT-25. Nested scopes need nothing.** A task's call carries the effects
  of the closures it runs, its subtasks' included, and each scope's tasks
  are checked where they are, so `nested_bad`'s two races are both found.
  A recursive function that spawns joins its instances' effects (§9.5): not
  seen to be false yet.
- **FT-26. W6.** Hover on a `spawn` (its task's closure, a lambda marked
  `analysis_root`) lists the groups it writes and only reads, each with
  where it is made and an access; hover on a value says "Unwritten: nothing
  writes it, or anything it reaches", or the write that stops it and the
  call that reaches it, for a language with `separate written objects;`.
  Other functions' hovers are unchanged. The record's `effect` table (run,
  node, group, type, read or write, access, where made, the call per
  contour) is in the explorer's module JSON as `effects`.

### M5: the oracle, the LSP, the documentation (2026-12-07)

Every Step 18 program runs the same under the JIT, AOT and the oracle,
which now checks sharing and races. `run_tests.sh`: 1237 passed.

- **FT-27. A race oracle in the runtime, general.** `_CG_wb_scope_begin/
  end`, `_CG_wb_spawned`, `_CG_wb_task_begin/end` keep where the program is
  (a stack of scope instance and branch: the parent's code after its
  k-th spawn, or task i); `_CG_wb_access(o, write)` records each access's
  place and compares it with the object's earlier ones: two tasks, or
  task i and the parent after spawn k >= i, at the first scope instance
  their places differ in, may run at once. It is exact for any order the
  tasks run in (no vector clocks: the structure is fork-join), so the
  sequential schedule needs no threads. Own emits the calls only under
  `OWN_ORACLE=1`; `scope_e` became a `form_macro` to (it was a
  `syntax_rule`), and `own_task_rest` skips the task number's `let`.
- **FT-28. The sharing trap.** The checker marks each use it shares
  (`syntax_annotate(u, "own_shared", 1)`, a move or a field's); under the
  oracle the identifier and field hooks give the value, and every heap
  block it reaches, state 3 (`_CG_wb_mark_reach`, conservative by words),
  and every field store checks it. Shared values have no drop, so state 3
  never meets the drop states. It can only fire on a bug: the test forces
  the checker to share every moved value.
- **FT-29. The race twins trap with the checker silenced** (FO-43's quiet
  Own): `counter_bad`, `cells_bad`, `par_map_bad` and `nested_bad` each
  stop at an access that races (the read of `seen` in the first task to
  run after the second wrote it, for `counter_bad`).
- **FT-30. The LSP needed nothing.** The twins' errors are diagnostics,
  their notes `relatedInformation`; hover is W6's (M4).
- **FT-31. Documentation.** OWN.md has *Sharing (rule 8)*, *Tasks (rule
  9)*, *Cells and mutexes (rule 10)*, the oracle's new checks and Part 2's
  *Sharing and tasks*; the reference manual has §5.12 (`separate`), the
  effect and unwritten queries, `syntax_note`, and the runtime's race
  oracle and `_CG_wb_mark_reach`.

### M6: threads and rule 11 (2026-12-07)

`OWN_THREADS=1` (when a program is compiled; not with the oracle) runs
each task on a thread from its spawn to its scope's end. The six task
programs give the same output, sorted, under the JIT and AOT; a handshake
(the task the sequential schedule runs first waits for the other) only
finishes on threads. `deadlock_bad.own` is rule 11's twin.
`run_tests.sh`: 1256 passed.

- **FT-32. The runtime calls a task through a runner.** C can't call a
  closure (its function takes its captures first, in their types), so
  each spawn binds `|t| { t(); 0 }`, a function of one pointer, and
  `_CG_wb_spawn(runner, task)` runs `runner(task)` on a thread made by the
  collector (`GC_pthread_create`, so it scans the stack); `_CG_wb_join`
  waits. The scope's end is "join, or with no thread run it here": that
  call is also what the analysis sees of the runner. One runner for every
  task fails: IFA copies it per task, and its value is one copy (the
  second task ran the first's body).
- **FT-33. The checker sees the sequential program.** Threads change the
  schedule, not what the checker must prove, so the spawn's expansion
  keeps the task's call at the scope's end, marked `own_join`, and
  `hook analysis_app` makes it the join after the checks (as drops are
  made). Rewriting it before the checks made the runner keep tasks that
  keep their captures (`par_read`), which rule 3 rejects.
- **FT-34. A function passed to C is live** (IFA,
  `RegisteredPrim::calls_functions`, set for every guest `c_call`). The
  runner's only call (the fallback) was inlined, so it had no body and its
  value was an identity token; `mark_live_funs` now keeps a function that
  is an argument of such a primitive.
- **FT-35. A function value in a clone is the clone it calls** (IFA's LLVM
  codegen, `fun_clone_called_in`). `par_map` is copied per closure, and so
  is its runner, but the clones share a Sym, and a function value was the
  Sym's first clone: the second copy passed the first copy's runner. When
  the function emitting the value calls one clone of it, that clone is the
  value. pyc's suites are unchanged.
- **FT-36. Locks are per object.** `_CG_wb_mutex_lock(m)` /
  `_CG_wb_mutex_unlock(m)` keep a pthread mutex per mutex object (a table,
  as the side table is); `lock m as x { b }` takes it around `b` with
  threads, and is the borrow alone without. `println` holds a recursive
  lock from `_CG_wb_print_begin` to `_CG_wb_print_end`, so lines don't
  interleave.
- **FT-37. Rule 11 is lexical.** A lock is `let __lk__ = m; ...
  &mut __lk__.val ...`; every lock reads the mutex's `val`, so a task locks
  `m` when its call's effects have `m`'s group. A task in a scope inside a
  lock of a mutex it locks is an error at the spawn, with notes at the
  lock and at the task's lock. `OwnMutex` is separated by site, as
  `OwnCell` is, so two mutexes aren't one. A lock in a caller of the
  function whose scope it is isn't seen.
- **FT-38. A loop that never ends was removed** (found here, older than
  Step 18; fixed after M6). `while d == 0 { d = f.set; f.spins =
  f.spins + 1 }` on a flag nothing writes, and `fn r(n) { if n == 0
  { r(n) } else { 0 } }` called for no result, were removed by IFA's
  dead-code pass, so the program ended instead of hanging. The bug is not
  about threads, and escape doesn't decide it: `f` there is a local
  `&mut` nothing else can write, and the program as written hangs. IFA
  kept code only for what it computes (a store when something reads it, a
  test when live code depends on it); whether a loop ends was not
  observable. Now a test that can leave a loop (a natural loop: a back
  edge to a node that dominates it) is live, and so is a call to a
  function in a cycle of the call graph, so the loop and the recursion
  hang. IFA no longer removes a dead loop it can't prove finite; LLVM
  still removes one it can (langwb's functions aren't `mustprogress`).
  Threads need nothing more in Own: another task's write can only be seen
  through a lock or a cell (rule 10), and those are calls IFA can't see
  into, so they keep the loop and reload each time. A language without
  Own's checks (free aliasing with threads) would need escape facts, or
  C11's rule that unsynchronized sharing is undefined.
  
  C's and C++'s rule (a loop with no I/O, `volatile` or atomic access may
  be assumed to end, C11 6.8.5p6) is an option: IFA's
  `fassume_loops_terminate`, which a `.lang` sets with `assume loops
  terminate;`. Then IFA removes such loops and recursions as before, and
  every LLVM function is `mustprogress`, so LLVM may too. pyc keeps the
  default: Python's loops don't assume it.

---

## 11. Revised Plan

After M0 (2026-12-06):

- **W2 is three IFA actuators, demanded by naming.** A front end names
  the types whose written and unwritten objects must be apart
  (`ifa_demand_store_separation`) and the roots whose objects must be
  apart (`ifa_demand_root_separation`) before the analysis; IFA splits
  only where the program makes the distinction (FT-6). This replaces
  the check, rewrite, demand primitive and extra round in W2 as written.
  The third actuator is JOINSPLIT on a violation's reach (FT-5).
- **M1 starts by making W2 real** *(done 2026-12-07, §10 M1)*: the two entry points as IFA API with
  their actuators (no `LANGWB_SPIKE_*`), a `.lang` declaration by which a
  language names its types (Own: all of them), the store walk
  call-context matched or shown not to need it (FT-2's helper case), and
  JOINSPLIT on a constant-split violation as IFA's default (pyc's suite
  and corpus are unchanged by it: FT-7). Then Calc drops W11's flag (`s18_m0_calc_*` become the
  `s16_units_*` tests again), and rule 8 goes into Own's move checker
  with `analysis_is_unwritten` (W1 as a query), as planned.
- **Roots come from `spawn`** (M3) *(done, FT-18)*: each `spawn` site's closure is a
  root. The spike's `task...` names go.
- The milestones are otherwise unchanged.
