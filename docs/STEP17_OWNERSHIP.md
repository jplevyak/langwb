# Step 17 — An Ownership Language: **Own**

> **Goal:** implement a third language, a small Rust-like language with
> affine ownership and borrowing but **no type or ownership declarations**,
> with **zero C++** under `examples/langs/`, and record every workaround
> and missing capability, as Steps 11 and 16 did. Programs say how they
> pass a value at each use (move it, copy it, lend it read-only or
> mutably). Nothing says what a function does with its parameters: Own
> infers that from the whole program, per contour, and rejects programs
> that use a value after moving it, keep a borrowed value, or mutate a
> value while it is shared.
>
> MLite showed the workbench can host a conventional language; Calc showed
> that IFA's types and constants can decide syntax and check units. Own uses
> a different part of IFA's results: **where values go** (escape, stores,
> call targets), which no language so far has read.
>
> **Status: proposed (2026-12-03).** Nothing is built. §1 is what the
> workbench has today, §6 the work Own needs, §7 the milestones; M0 is a
> spike whose answers may change §2–§6.

---

## 0. Why Own

Rust checks ownership one function at a time, so every function signature
must say how it takes each parameter (`T`, `&T`, `&mut T`), and generic
code needs traits to say it again for closures (`Fn`, `FnMut`, `FnOnce`)
and for copying (`Copy`, `Clone`). The workbench analyzes the whole
program, so it can work these out instead:

```text
fn push(s, x) { s.items = Cons(x, s.items); }   # s: written, x: kept
fn total(s)   { sum(s.items) }                  # s: read
fn apply(f, x) { f(x) }                         # x: whatever f does with it
```

`push` writes through `s` and stores `x` into it, so a caller must lend
`s` mutably and give up `x`. `apply`'s answer depends on `f`, and the
workbench analyzes `apply` once per kind of `f` it is called with (a
contour), so `apply(push_one, v)` moves `v` while `apply(print, &v)`
only lends it. Rust needs a signature and a trait bound to say that.

| Feature | Its job in Own |
|---|---|
| IFA types, per contour | Copy or move: numbers, booleans and strings are copied, records and variants are moved. No `Copy` trait; a generic function moves in one contour and copies in another. |
| IFA escape (`ifa/analysis/escape.cc`) | **Keep**: a parameter whose value is stored into the heap, returned or captured needs an owned argument, never a borrowed one. |
| IFA stores (the purity pass, `compute_purity`) | **Write**: a parameter whose objects are stored into needs a mutable borrow or an owned argument. |
| IFA call targets and contours | Modes through higher-order functions, closures and records of functions. |
| `check` (analysis stage) | The move and borrow checker: a flow-sensitive walk of each function, written in guest code, reading the modes. |
| Analysis macros, reflection | `copy(x)` written per type from `analysis_field_*` (as `sum_fields` does). |
| Analysis hooks (Calc's unit erasure) | References erased before code generation; drops inserted (M4). |
| Explorer, LSP | Each parameter's inferred mode and the reason for it (the line that stores or writes). |

GLR and Tier 3 are not central here: Own's grammar is unambiguous. That
is deliberate. Calc exercised them; Own exercises the analysis.

---

## 1. What the Workbench Has Today

From reading the code (not yet measured; M0 measures):

- **Escape.** `compute_escape` (`ifa/analysis/escape.cc`, ESCAPE_PLAN
  Phases 1–6, done) gives each `AVar` a two-point lattice (`ES_NoEscape`,
  `ES_Escape`) and each function `Fun::arg_escapes` per formal,
  inter-procedurally. Fresh allocations start unescaped; a store into
  the heap, a return or an unknown call escapes them. langwb does not
  read it yet.
- **Escape is joined per function, not per contour.** ESCAPE_PLAN's
  Phase 4 note: `project_to_fun` joins per-formal escape across a
  function's entry sets and feeds the join back, so two contours of one
  function always agree. `ES_FN::equivalent` (`ifa/analysis/clone.cc`)
  would split on divergence, but it never fires. For Own this means
  `apply(f, x)` keeps `x` in every contour if it keeps it in one: W2.
- **Stores and points-to.** `compute_purity` (`src/ifa_bridge/bridge.cc`)
  already maps a variable to the `CreationSet`s (allocation sites) it may
  hold (`object_avars`), finds stores into objects (`is_store`), and
  decides whether the storing function created them. Write mode is a
  variant: does a function (or one it calls) store into an object
  reachable from a parameter?
- **Checks per call site.** A `check` that needs a value constant in some
  calls of a function copies the function per call site and runs again
  (REFERENCE_MANUAL §5.6). Own needs the same for modes (W3).
- **Mutable records, ADTs, closures, `while`.** The core has them
  (`p.x = e`, `x = e`). No arrays: Own's buffers are linked structures or
  records (§9).
- **The runtime is garbage-collected.** Ownership here is a safety
  discipline first; reclaiming memory at drops is M4's stretch.

---

## 2. The Language

### 2.1 A sample (`examples/own/stack.own`)

```text
#lang own

type List   = Nil | Cons(head, tail);
type Option = None | Some(val);
type Stack  = Stack(items, size);
type Point  = Point(x, y);

fn push(s, x) {
  s.items = Cons(x, s.items);        # moves s.items out and back in
  s.size = s.size + 1;
}

fn pop(s) {
  match replace(s.items, Nil) {
    Nil => None,
    Cons(h, t) => { s.items = t; s.size = s.size - 1; Some(h) }
  }
}

fn size(s) { s.size }

fn main() {
  let s = Stack(Nil, 0);
  let p = Point(1, 2);
  push(&mut s, p);                   # p moves into the stack
  push(&mut s, Point(3, 4));
  let q = copy(&s);                  # a deep copy; s is still s's
  println(size(&s));                 # 2
  println(p.x);                      # error (below)
}
```

```text
stack.own:29:11: error: 'p' was moved into 'push' at 25:16
stack.own:25:16: note: push keeps its argument 2: it stores it into 's.items' at 9:3
```

The inferred modes, shown by the LSP on hover and on the explorer's
interface page:

```text
push(s: write, x: keep)    pop(s: write)    size(s: read)
```

### 2.2 Values and operations

| Form | Meaning |
|---|---|
| `T(a, …)`, `{ f: e }` | a new owned value |
| `x` (in a moving position) | **move**: `x` may not be used again until it is assigned |
| `copy(e)` | a deep copy (of a borrow or an owner); an analysis macro writes it per type |
| `&e` | a shared borrow: read-only, any number at once |
| `&mut e` | a mutable borrow: exclusive while it is in use |
| `replace(place, v)` | the place's value, with `v` put in its place |
| `x = e`, `p.f = e` | assignment; the old value is dropped |

`e` in a borrow is a place: a variable or a field chain (`&s.items`).
Numbers, booleans and strings are never moved: the analysis's types say
which values are which, per contour, and `copy`, `&` and `&mut` of one are
the value itself.

### 2.3 Rules

1. **Affine owners.** Every record and variant has one owner: a variable,
   a field, or a list element. Moving it leaves the source unusable until
   it is assigned again, on every path (a move in one branch of an `if`
   makes the variable unusable after the `if`; a move in a loop of a
   variable from outside it is an error unless the loop assigns it first).
2. **Fields move out only to be put back.** `s.items = Cons(x, s.items)`
   is accepted: the field is moved out and assigned before `s` is used
   again. Own has no unwinding (a failure ends the program), so this is
   sound through a mutable borrow too, where Rust needs
   `mem::replace`. Otherwise use `replace`.
3. **References are second-class.** A borrow can be passed to a call,
   bound to a local and read through; it cannot be stored in a record,
   returned, or captured by a closure that outlives the call. So a
   borrow never outlives the statement or block that made it, and Own
   needs no lifetimes. This is Hylo's mutable value semantics; returning
   a borrow derived from a parameter is M5's stretch.
4. **Exclusive mutation.** While a `&mut` borrow of a place is in use, the
   place and every place that overlaps it (its fields, the object that
   holds it) may not be used. `f(&mut s, &s)` and `f(&mut s, &mut s.items)`
   are errors.
5. **Parameter modes are inferred.** Each parameter of each contour is
   **read**, **write** or **keep** (a lattice, read < write < keep):
   - keep: a value reachable from it is stored into the heap, returned, or
     captured by an escaping closure (IFA escape);
   - write: an object reachable from it is stored into (IFA stores);
   - read: otherwise.

   A call checks each argument against its parameter's mode: a keep
   parameter needs an owned argument (moved or copied); a write
   parameter needs `&mut` or an owned argument; a read parameter accepts
   anything. An owned argument to a read or write parameter is dropped
   after the call.
6. **Drops.** An owner that is not moved by the end of its scope is
   dropped. A type may declare what dropping does (`drop File(fd) =>
   close(fd)`, M4).
7. **Matching.** `match e` on an owned `e` moves it and binds owners;
   `match &e` binds shared borrows; `match &mut e` binds mutable ones.

### 2.4 What Own leaves out (this step)

No `unsafe`, no shared ownership (`Rc`) or interior mutability (`Cell`),
no threads, no lifetimes in results (until M5), no arrays (§9). Own claims
its rules are sound for this core, and tests that with a dynamic oracle
(W7), not a proof.

### 2.5 Grammar

Brace-and-semicolon, Rust-like: `fn`, `let`, `if`/`else`, `while`,
`match`, `type`, closures `|a, b| e`, `&` and `&mut` as prefix
operators, `.` for fields, `#` comments. `&` is not also binary `and`
(`and`/`or` are words), so the grammar is unambiguous. Owners need no
`mut`: an owner is exclusive, so whoever holds it may mutate it.

The surface forms lower to core primitives that the checker reads and
that cost nothing at run time:

| Surface | Core | Transfer | After the checks |
|---|---|---|---|
| `x` moved | `own_move(x)` | `transfer_result_argument(0)` | `x` |
| `copy(e)` | the analysis macro's copy | n/a | a copy function per type |
| `&e` | `own_ref(e)` | `transfer_result_argument(0)` | `e` |
| `&mut e` | `own_mut(e)` | `transfer_result_argument(0)` | `e` |
| `replace(p, v)` | `let t = p in { p = v; t }` | n/a | the same |

Erasure uses the analysis hooks Calc's unit erasure added (Step 16 M5).

---

## 3. Target Programs (Written Before `own.lang`)

Each has a `_bad` twin with one mistake per function, and the expected
message.

| Program | Shows | Twin's errors |
|---|---|---|
| `stack.own` (§2.1) | moves, write and keep modes, rule 2, `replace`, `copy` | use after move; `push(&s, p)` (push writes `s`); `push(&mut s, &p)` (push keeps `x`) |
| `buffer.own` | a string builder (`append(&mut b, s)`), borrows in a loop, rule 4 | `append(&mut b, &b)`; a borrow used after a later `&mut` |
| `tree.own` | a binary search tree: insert and lookup through `Option` fields, recursive `&mut` | a lookup that returns a borrow (rule 3); a move out of a field without putting it back |
| `higher_order.own` | `apply`, `map_in_place(&mut l, f)`, closures that read, write or keep their captures | `apply(keep_it, &v)`; a closure capturing a borrow and stored in a record |
| `files.own` (M4) | a resource type with a `drop`, closed when its owner's scope ends, through moves into and out of functions | use after close is a use after move |

---

## 4. The Checker

An analysis-stage `check` per function body, written in guest code in
`own.lang` (`for_syntax` helpers), run on the expanded program:

- **State.** For each place (a variable, or a variable's field chain):
  owned, moved, or borrowed (shared, with a count, or mutable), and for
  each local bound to a borrow, the place it borrows.
- **Order.** It walks the body in evaluation order. At an `if` or `match`
  it checks each arm from the same state and joins the results (moved in
  either arm is moved). At a `while` it checks the body twice from the
  join of entry and end-of-body states, which reaches the fixed point for
  this lattice (two iterations suffice for a three-point lattice per
  place; M0 confirms).
- **Calls.** It reads each argument's parameter mode from the analysis
  (W1) at this call's contour and applies rule 5. A call through a
  variable or a field uses the join of the modes of every function it may
  reach (`analysis_call_target_*`).
- **Borrows end** at the last use of the local bound to them, or at the end
  of the call they are passed to.
- **Messages** in Own's terms: the use, the move (with its location), and
  for a mode error the callee's reason (the store or write that made the
  mode, from W1).

Why the checker is guest code and not IFA: the move rules are about order
in one function, which IFA (flow-insensitive over a function's variables)
does not see; the modes are about the whole program, which a per-function
walk does not see. Each does the part it is good at. If M0 shows guest
code is too slow or too awkward for the walk, the fallback is a C++
primitive that walks a function and reports states, still driven by
`own.lang`'s rules (§8).

---

## 5. Feature Matrix

| Construct | Needs | Milestone |
|---|---|---|
| moves, use after move, assignment | checker state, branches, loops | M1 |
| copy vs move by type | `analysis_has_type` per contour (exists) | M1 |
| `copy(e)` | reflection (`analysis_field_*`, exists) over records and variants | M1 |
| `&`, `&mut`, rule 4 | checker borrows | M2 |
| parameter modes | W1 | M2 |
| rule 3 (second-class borrows) | keep mode (W1) on a borrowed argument | M2 |
| modes through higher-order calls and closures | W2, call targets | M3 |
| a function checked per mode contour | W3 | M3 |
| drops, resource types | W4 | M4 |
| dynamic oracle | W7 | M4 |
| borrows in results; implicit borrows | W8 | M5 (stretch) |

---

## 6. Workbench Work Own Needs

Each item gets a minilang-only test, as Steps 11 and 16's did.

**W1. Parameter modes** (M2; prototyped in M0).
`analysis_param_mode(c, k)`: `"read"`, `"write"` or `"keep"` for
argument `k` of call `c` in the current contour, joined over the call's
targets; `analysis_param_mode_reason(c, k)`: the node that made it (the
store, the return, the capture), for messages. Keep comes from IFA's
escape (`AVar::escape` on the formal); write from a store into a
`CreationSet` reachable from the formal through fields, by the callee or
a function it calls, computed the way `compute_purity` computes rule 2,
to a fixed point over the call graph. Closures: the same for captured
variables, as `analysis_capture_mode(f, name)`.

**W2. Escape per contour** (M3; IFA). Preserve per-entry-set escape
instead of joining it per function (`project_to_fun`), so `apply(f, x)`
keeps `x` only in the contours where `f` keeps it. ESCAPE_PLAN's
Phase 4 note names the two ways: context-sensitive escape, or not
joining for callee lookups. This is an `ifa/` change (an `ifa/issues/`
entry first), and the first IFA change any language has needed since
Calc's `same_constant`. If it is too costly, Own falls back to joining
(sound, but `apply` keeps in every contour) and the friction log says
so.

**W3. Checks per mode contour** (M3). When a function's parameter has
different modes in different contours, `check` must see each contour's
body separately, as it does for constants today (copy per call site,
at most two rounds). Possibly free once W2 makes the contours differ;
M0 checks whether `check`'s copying keys on anything but constants.

**W4. Drops** (M4). An analysis-stage rewrite that inserts `drop(x)` where
an owner's scope ends unmoved, on every path (the end of a block, of each
`if` and `match` arm; the core has no `return`). A type's `drop`
declaration is a guest function. A callee that keeps an argument drops
it, a caller that lent it doesn't:
ownership-polymorphic functions need a clone per mode (W2/W3). Stretch:
`drop` frees the object (`GC_FREE`) when IFA's escape says no other
reference exists, and the explorer measures the heap saved.

**W5. Phase-1 data structures** (M1, expected friction). The checker
keeps a map from places to states; guest phase-1 code has `cons` lists
and records. A small association list may do for functions of tens of
places; M0 measures. If not, a `for_syntax`-visible map primitive.

**W6. Showing modes** (M2). The explorer's interface page and the LSP's
hover show each parameter's mode and reason. The record gets a
`param_mode` table (function, contour, parameter, mode, reason node).

**W7. A dynamic oracle** (M4). A second lowering of the same core
primitives (`own_move`, `own_ref`, `own_mut`, drops) to run-time checked
operations: every object gets a state word (owned, moved, borrowed
shared n times, borrowed mutably), and a violation traps with the source
location. Every accepted program in the test suite also runs under the
oracle; a trap is a checker bug. Cheap to write (it is the same macros
with different templates), and the strongest evidence of soundness Own
can offer without a proof.

**W8. Stretch** (M5). (a) Borrows in results: a function may return a
borrow derived from parameter `k` (`fn first(&l) => &l.head`), with IFA
telling which parameter's objects the result can hold, and the caller
treating the result as a borrow of argument `k`. (b) Implicit borrows: no
`&` at call sites; pass by move at an owner's last use and by borrow
before it (Swift, Mojo and Lobster's choice), with the modes deciding
`&` vs `&mut`.

**C++ policy** (as Step 16 §7): no Own-specific C++. W1–W3 and W6 are
general analysis attributes any language can read; W2 is an IFA change.

---

## 7. Milestones

| | Scope | Done when |
|---|---|---|
| **M0** | A spike, 3 days at most: a C++ prototype of W1 behind an env var; a guest checker for moves in straight-line code and `if`; `stack.own`, `buffer.own` and `apply` written in minilang with the core primitives by hand | §10 answers: are IFA's modes precise enough on the three programs (no false keep or write)? Does the checker in guest code run in under 0.5 s on them? Does `apply` need W2? The plan is revised (§11) |
| **M1** | the grammar; moves, copy, `replace`, rule 2; `copy(e)` by reflection; branches and loops in the checker; W5 if needed | `stack.own` without borrows runs; its twin's use-after-move errors match §2.1's text |
| **M2** | borrows, rules 3–5, W1, W6 | `stack.own`, `buffer.own`, `tree.own` and their twins pass; hover shows modes |
| **M3** | W2, W3, closures | `higher_order.own` and its twin pass; `apply` moves in one contour and lends in another (checked in the explorer's interface page) |
| **M4** | W4, W7, `files.own`, the interface, stdlib, AOT, LSP; a guide (`OWN.md`) | all target programs pass under the JIT, AOT, the LSP and the oracle; `--print-interface examples/langs/own` lists only Own's names |
| **M5** | stretch: W8 (a), then (b); `GC_FREE` at drops | the twins pass with (b)'s programs written without `&` |

Each milestone ends with its friction-log entries written (§10).

---

## 8. Alternatives Considered

- **Fully implicit ownership from the start** (W8 (b): no `&` in
  programs). The most striking demo, but every error message then
  explains an inference the user never wrote down, and the checker has
  two hard problems at once. Explicit `&` first, implicit as a stretch.
- **Region or lifetime inference** instead of second-class borrows. More
  expressive (borrows in results and in records), far more work, and
  Rust's own experience is that inferred lifetimes need annotations at
  function boundaries anyway. Rule 3 plus W8 (a) covers the common case.
- **The checker in C++** (a workbench pass reading IFA's results). Faster,
  but then the language is not built in the workbench, which is the point
  of the step. The fallback if M0's guest checker is too slow, kept
  narrow: a primitive that walks a function and returns states, with the
  rules still in `own.lang`.
- **A query language** (SQL, or GraQL from `../graqlite`). Shows compiling
  queries against a schema known at compile time, but that is LINQ and
  LMS's ground, it reuses what Calc already showed, and most of the work
  would be a storage engine. A graph store written in Own would be a good
  later test program for Own.

---

## 9. Open Questions

1. **Is IFA's escape precise enough?** Escape is flow-insensitive: a
   value stored into the heap on one path escapes on all. That is sound
   for keep, but may make a function keep a parameter it only keeps
   sometimes, and the caller can't lend it. M0 counts false keeps on the
   target programs.
2. **Write through what?** "Reachable from a parameter through fields"
   needs IFA's field `AVar`s followed from the formal's `CreationSet`s; a
   list or tree makes that the whole structure, which is right. A
   function that writes only freshly made objects it then returns must
   not count: the purity pass's "own objects" rule (Step 14 S3) handles
   the same case.
3. **Arrays.** The core has immutable `cons` lists and records. A
   growable buffer as a C-backed primitive is opaque to IFA (its elements
   are not `CreationSet`s IFA follows), so keep and write through it need
   the primitive's transfer to say what it stores. Linked structures
   first; arrays only if a target program needs them.
4. **Closures that capture by reference.** Minilang closures capture
   variables, not values. A closure that captures an owner and is called
   after the owner moves must be caught: the checker treats a closure's
   creation as a use of each capture in the closure's capture mode, and
   rule 3 stops a closure holding a borrow from escaping.
5. **Errors across modules.** A mode error's reason may be in an imported
   module; the message should name it there (Step 12.5's prefixes).
6. **Clone counts.** Modes multiply contours (type × mode). W2's per-contour
   escape adds clones; ESCAPE_PLAN plans a per-function clone budget
   (8); M0 checks whether it exists and whether Own needs a knob for it.

---

## 10. Friction Log

Same format as [STEP11_DOGFOOD_LANG.md §7](STEP11_DOGFOOD_LANG.md):
each entry names the friction, the workaround, and the fix (or why
there is none). Empty until M0.

---

## 11. Revised Plan

Written after M0.
