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
> a different part of IFA's results: **where values go** (stores, returns,
> call targets, per contour), which no language so far has read.
>
> **Status: M5 done (2026-12-04); Step 17 is complete.** Own is a language
> ([`examples/langs/own.lang`](../examples/langs/own.lang), zero Own-specific
> C++): its grammar, the move checker (branches, loops, fields moved out and
> put back), `replace`, `copy` by reflection, and borrows: never stored or
> returned (rule 3), no use of a place, nor a second lend of it, that
> conflicts with a borrow still in use (rule 4), and each argument against
> its parameter's inferred mode (rule 5), with a note at the callee's store
> or call that made the mode. Closures move or lend each capture by their
> own inferred mode for it. A type may declare a `drop`, run exactly once
> when its owner's scope ends; `OWN_ORACLE=1` checks that at run time.
> LSP hover and the explorer show each function's modes per contour.
> `stack`, `buffer`, `apply`, `tree`, `higher_order` and `files` run the
> same under the JIT, AOT and the oracle; their twins' mistakes are each
> reported, in the LSP too (§10, M1–M4). A function may return a borrow
> of a parameter, and `&` at a call site is optional: an owner passed to a
> parameter that reads or writes it is lent (M5);
> [`examples/own/implicit/`](../examples/own/implicit/) is every program
> and twin without it. The guide is [OWN.md](OWN.md).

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
| IFA's per-contour values and stores (`compute_param_modes`, next to the purity pass) | **Keep**: a parameter whose value is stored into any object, returned or passed on to a keeper needs an owned argument. **Write**: a parameter whose objects are stored into needs a mutable borrow or an owned argument. (IFA's own escape analysis answers a different question: §1.) |
| IFA call targets and contours | Modes through higher-order functions, closures and records of functions. |
| `check` (analysis stage) | The move and borrow checker: a flow-sensitive walk of each function, written in guest code, reading the modes. |
| Analysis macros, reflection | `copy(x)` written per type from `analysis_field_*` (as `sum_fields` does). |
| Analysis hooks (Calc's unit erasure) | References erased before code generation; drops inserted (M4). |
| Explorer, LSP | Each parameter's inferred mode and the reason for it (the line that stores or writes). |

GLR and Tier 3 are not central here: Own's grammar is unambiguous. That
is deliberate. Calc exercised them; Own exercises the analysis.

---

## 1. What the Workbench Has Today

As planned, then as M0 found (§10):

- **Escape is not keep.** `compute_escape` (`ifa/analysis/escape.cc`)
  gives each `AVar` a two-point lattice, but it asks whether a value
  outlives the frame that *allocated* it: a value stored into an object
  that doesn't escape doesn't escape either. So `push(s, x)` storing `x`
  into the caller's `s` leaves `x` unescaped, while ownership must call
  it kept. Escape is also joined per function, not per contour
  (ESCAPE_PLAN's Phase 4 note). M0 does not use it: keep and write come
  from a langwb pass over IFA's per-contour values (W1).
- **Stores and points-to.** `compute_purity` (`src/ifa_bridge/bridge.cc`)
  already maps a variable to the `CreationSet`s (allocation sites) it may
  hold (`object_avars`), finds stores into objects (`is_store`), and
  decides whether the storing function created them. Write mode is a
  variant: does a function (or one it calls) store into an object
  reachable from a parameter?
- **Checks per call site.** A `check` that needs a value constant in some
  calls of a function copies the function per call site and runs again
  (REFERENCE_MANUAL §5.6). M0 found modes need no such copies (W3, dropped).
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
stack.own:29:10: error: 'p' was moved into 'push' at 25:15
stack.own:9:17: note: push stores it into field 'head' of a new object
```

(The messages as M2 prints them for this program. The note is the
mode's reason, from W1, at the store that made it.)

The inferred modes, shown by the LSP on hover and on the explorer's
source page (**Parameter modes**):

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
   needs no lifetimes. This is Hylo's mutable value semantics. *M5:* a
   function may return a borrow of a parameter (or of a part of one); the
   caller's result then borrows the argument (§10, M5).
4. **Exclusive mutation.** While a `&mut` borrow of a place is in use, the
   place and every place that overlaps it (its fields, the object that
   holds it) may not be used. `f(&mut s, &s)` and `f(&mut s, &mut s.items)`
   are errors.
5. **Parameter modes are inferred.** Each parameter of each contour is
   **read**, **write** or **keep** (a lattice, read < write < keep):
   - keep: its value is stored into any object (a new one too), returned,
     assigned to another scope's variable, or passed to a keeping
     parameter; or a part of it (a value loaded from its fields) is moved
     out of a field the function never stores into (it takes the
     parameter apart);
   - write: an object reachable from it is stored into, or a part of it is
     moved out of a field the function also stores into (`replace`);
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
no threads, no lifetimes beyond "a borrow of this parameter" (M5), no
arrays (§9). Own claims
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
| `&`, `&mut`, rule 4 | checker borrows | M2 (done) |
| parameter modes | W1 | M2 (done) |
| rule 3 (second-class borrows) | keep mode (W1) on a borrowed argument; the checker for stores and results | M2 (done) |
| modes through higher-order calls and closures | W1 per contour (M0: works without W2) | M3 (done) |
| closure creation as a borrow of its captures | the checker; captures are the closure's parameters to W1 | M3 (done) |
| drops, resource types | W4 | M4 (done) |
| dynamic oracle | W7 | M4 (done, for drops) |
| borrows in results; implicit borrows | W8 | M5 (done) |

---

## 6. Workbench Work Own Needs

Each item gets a minilang-only test, as Steps 11 and 16's did.

**W1. Parameter modes** (prototyped in M0; done in M2).
`analysis_param_mode(c, k)` (`0` read, `1` write, `2` keep, `-1`
unknown) for argument `k` of call `c`, joined over the call's targets and
contours; `analysis_param_mode_reason(c, k)` says why, as text. Built in
M0 as `compute_param_modes` (`src/ifa_bridge/bridge.cc`), a pass after
each analysis: per contour, which variables may be a parameter (an
alias), a part of one (loaded from its fields, with the field), or a new
object (and what it holds); then the places values go (stores, returns,
calls) raise the parameter's mode, to a fixed point over contours. Under
5 ms on the largest examples. M2 added the reason's location
(`analysis_param_mode_site(c, k)`, a node) and names closures by where they
are written ("the function at 12:5"). Closures need no
query of their own: a captured variable is a parameter of the closure's
function (M0: `bag=write` for `fn(x) => put(own_mut(bag), x)`).

**W2. Escape per contour** (dropped). M0 found IFA already analyzes
`apply2(f, a, x)` and `each(l, f)` once per `f`, and W1's modes are per
contour, so `apply2(put, …)` keeps `x` and `apply2(show, …)` reads it
with no IFA change. A call whose `f` IFA merges (functions chosen at run
time) gets the join, which is conservative.

**W3. Checks per mode contour** (dropped as a correctness item). A call
inside a function with several contours gets the join of their modes,
the strictest, so an error in any contour is reported. What is lost is
which contour; M2's messages can name the caller's function value when
the modes differ.

**W4. Drops** (done in M4: see §10, M4). An analysis-stage rewrite that inserts `drop(x)` where
an owner's scope ends unmoved, on every path (the end of a block, of each
`if` and `match` arm; the core has no `return`). A type's `drop`
declaration is a guest function. A callee that keeps an argument drops
it, a caller that lent it doesn't:
ownership-polymorphic functions may need a clone per mode. Stretch:
`drop` frees the object (`GC_FREE`) when IFA's escape says no other
reference exists, and the explorer measures the heap saved.

**W5. Phase-1 data structures** (M1, if needed). M0's checker keeps an
association list of moved variables and was fast enough (§10); a map
primitive only if M1's places (field chains) make the lists long.

**W9. Core slots by name** (M1). The checker finds a `let`'s right-hand
side as `syntax_child(n, 3)` and its body as `syntax_child(n, 5)`:
positions in minilang's grammar, which Own's grammar will change.
`syntax_core_child(n, "rhs")` would read the core form's slot (§6.2 of
the reference manual) whatever the grammar.

**W6. Showing modes** (done in M2). LSP hover on a function shows each
contour's modes (`apply2(f, a: write, x: keep)`) and each mode's reason
and line; the explorer's source page shows them for the module and for a
node clicked. The record has a `param_mode` table (function, contour,
parameter, mode, reason, site). Only functions with a parameter that may
hold a record are shown; a parameter that can't is shown without a mode.

**W7. A dynamic oracle** (done in M4 for drops; moves and borrows not
yet: see §10, M4). A second lowering of the same core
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

**C++ policy** (as Step 16 §7): no Own-specific C++. W1, W6 and W9 are
general analysis or syntax queries any language can read.

---

## 7. Milestones

| | Scope | Done when |
|---|---|---|
| **M0** | A spike, 3 days at most: a C++ prototype of W1 behind an env var; a guest checker for moves in straight-line code and `if`; `stack.own`, `buffer.own` and `apply` written in minilang with the core primitives by hand | §10 answers: are IFA's modes precise enough on the three programs (no false keep or write)? Does the checker in guest code run in under 0.5 s on them? Does `apply` need W2? The plan is revised (§11). **Done** (FO-1–FO-9; the pass is not gated: it costs under 5 ms) |
| **M1** | the grammar; moves, copy, `replace`, rule 2; `copy(e)` by reflection; branches and loops in the checker; W5 if needed | `stack.own` without borrows runs; its twin's use-after-move errors match §2.1's text. **Done** (FO-10–FO-20; with `&`/`&mut` and M0's mode checks too, so §2.1 runs as written) |
| **M2** | borrows, rules 3–5, W1, W6 | `stack.own`, `buffer.own`, `tree.own` and their twins pass; hover shows modes. **Done** (FO-21–FO-27) |
| **M3** | closures: creating one borrows or moves its captures, by the closure's own modes | `higher_order.own` and its twin pass; `apply` moves in one contour and lends in another (checked in the explorer's interface page). **Done** (FO-28–FO-33; the explorer's source page and hover show `apply`'s two contours) |
| **M4** | W4, W7, `files.own`, the interface, stdlib, AOT, LSP; a guide (`OWN.md`) | all target programs pass under the JIT, AOT, the LSP and the oracle; `--print-interface examples/langs/own` lists only Own's names. **Done** (FO-34–FO-44; no stdlib: Own's interface is its `provide` list) |
| **M5** | stretch: W8 (a), then (b); `GC_FREE` at drops | the twins pass with (b)'s programs written without `&`. **Done** (FO-45–FO-50; no `GC_FREE`, FO-50) |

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

1. **Are the modes precise enough?** **Answered in M0:** on the three
   programs, every mode matched what the programs' comments (and §2.1)
   predict, after FO-1–FO-4. The pass is flow-insensitive, like
   IFA: a function that keeps a parameter on one path keeps it on all,
   and a field stored into anywhere counts as put back (the checker must
   check the order: rule 2, M1).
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
6. **Clone counts.** **Answered in M0:** modes add no contours: they are
   computed on the contours IFA makes for types and function values.
   Drops (W4) may need clones per mode; revisit then.

---

## 10. Friction Log

Same format as [STEP11_DOGFOOD_LANG.md §7](STEP11_DOGFOOD_LANG.md):
each entry names the friction, the workaround, and the fix (or why
there is none).

Each milestone's **Not yet** list (and M0's "does not do") is what was
left when that milestone ended; later milestones did it. What is still
open is in the entries themselves (FO-24's first half, FO-30's by-design
limit) and in the [ROADMAP](ROADMAP.md)'s Deferred list.

### M0: the spike (2026-12-03)

The programs are in [`examples/own/m0/`](../examples/own/m0/), written in
minilang with Own's core primitives by hand: `own_prims.ml` (`own_ref`,
`own_mut`, `own_move` as type-only prims the analysis stage erases, zero
C++), `own_check.ml` (the checker), and `stack`, `buffer`, `apply` with
`stack_bad` and `apply_bad`. To run one: `cat examples/own/m0/own_prims.ml
examples/own/m0/own_check.ml examples/own/m0/stack.ml > /tmp/s.ml &&
./langwb /tmp/s.ml`; `LANGWB_DEBUG_MODES=1` prints every contour's modes.
`tests/run_tests.sh` runs them (`s17_m0_*`).

**The answers.**

1. **Precise enough.** Every parameter of the three programs got the
   mode their comments (and §2.1) predict, and both bad twins report every marked
   mistake and nothing else (7 errors). Per call site: `apply2(put, …)`
   keeps `x` and `apply2(show, …)` reads it; `each(l, bump)` writes `l`
   and `each(l, peek)` reads it.
2. **Fast enough.** The checker adds about 0.17 s to each program (0.35–0.38 s
   in all, under the 0.5 s budget), and the same on a generated 400-line
   program: the cost is compiling the checker's helpers, not checking.
   The mode pass takes under 5 ms on every example (37 contours for
   MLite's `expr_eval`).
3. **No W2.** IFA already makes a contour of `apply2` and `each` per
   function passed in, and the modes are per contour.

**Friction.**

- **FO-1. IFA's escape analysis is not ownership's keep.** It asks whether
  a value outlives the frame that made it, so a value stored into a
  caller's object stays unescaped. *Fix:* `compute_param_modes`, a langwb
  pass over IFA's per-contour values (W1).
- **FO-2. Aliases, parts and new objects differ.** A first version marked
  `push`'s `s` as kept (it stores `s.items` into a new `Cons`) and `pop`'s
  too (it returns a value loaded from `s`). *Fix:* track, per variable,
  the parameters it may be, the parameters it may be a part of (with the
  field), and the parameters a new object holds; a part moved out of a
  field the function stores into is a write (`replace`), otherwise keep.
- **FO-3. IFA's clones keep the original's call edges and phi lists.** In
  a contour IFA cloned, `es->fun`'s nodes are copies, but the contour's
  call edges are keyed by the original's nodes, and the function-level
  `fa_phi_PNodes` / `fa_phy_PNodes` lists are empty (each node's own
  `phi` / `phy` are copied). So `each`'s second contour saw no calls and
  no flow through `match`. *Fix:* look edges up through `nmap` inverted,
  walk each node's `phi` / `phy`, and match a call's arguments by
  position when the Var differs. Any langwb pass over clones needs the
  same; `extract_sym_attr` had half of it.
- **FO-4. `make_AVar` crashes on a variable the contour can't see.** A
  node list can hold another nesting level's variables, and `make_AVar`
  indexes the contour's display without a bound (MLite's `expr_eval`
  crashed). *Fix:* check the depth first and count such a variable as
  unknown.
- **FO-5. Phase-1 minilang.** No `nil` (`[]`), `is_nil` returns `int64`,
  no `&&` / `||` (nested `if`s), no zero-parameter `fn`. Known; small.
  *Fixed (after M5, general):* `a || b` and `a && b` (priorities 1 and 2,
  below `==`, which moved up two with the rest), lowered as nested `if`s,
  so `b` runs only when `a` doesn't decide and both are `bool`; `fn() =>
  e`; and `is_empty(l)`, `is_nil` as a `bool`. They work in compile-time
  code too. `is_nil` still returns `int64`, as existing code expects.
- **FO-6. Core slots by position.** The checker reads a `let`'s parts as
  children 3 and 5 of minilang's grammar. *Fix (M1):* W9.
- **FO-7. Messages.** Reasons name IFA's function (`push`, after
  `display_names_in`; a closure is "function"), give no location, and
  keep the first reason found at the highest mode. *Fix (M2):* the reason
  as a node, and closures named where they are written.
- **FO-8. A borrowed parameter must be lent on explicitly.** Passing `dst`
  on to `append` moves it, so `move_all` writes `append(own_mut(dst),
  h)`. That is Own's rule (`&mut dst` in the surface syntax), not a
  workaround, but the checker must know a local bound to a borrow never
  moves (M0 marks such locals).
- **FO-9. Markers cost nothing.** `prim own_ref transfer =>
  transfer_result_argument(0)` plus `analysis_macro own_ref =>
  syntax_argument(syntax_form(), 0)` types the marker for IFA, leaves it
  for the checks, and erases it before code generation, with no C++.

**What M0's checker does not do** (M1–M3): field moves and rule 2's order,
loops (a `while` body is walked once), borrows and rule 4, closure
captures, and copies.

---

### M1: the language (2026-12-04)

[`examples/langs/own.lang`](../examples/langs/own.lang): the grammar
(Rust-like: `fn`, blocks with `let …;`, `if`/`else if`, `while`, `match`,
`&`, `&mut`, `and`/`or`/`not`), `match` lowered as MLite's `case` is,
`replace`, `copy`, and the checker, 300 lines of guest code. The programs
are [`examples/own/`](../examples/own/): `stack`, `buffer` and `apply`
(M0's three, in Own) and the twins `stack_bad` (7 mistakes, one per
function) and `apply_bad` (2). Each runs in 0.2–0.35 s. M0's spike stays
in `examples/own/m0/`.

What the checker does now: moves through `let`, calls (by the callee's
mode), constructors, field assignments and both arms of an `if` (a move in
either is a move after it); a field moved out (`let i = s.items`) must be
put back (`s.items = …`) before the owner is used whole or its scope ends
(rule 2); a `while` body is walked once, then once more for the places it
moved and did not put back, which are errors where the next iteration uses
them first; and at a call, `&`/`&mut` against the parameter's mode (M0).

**Friction.**

- **FO-10. A top-level `fn f(x) { … }` needed a `;` after it.** *Fixed*
  (general): a top-level form that ends with `}` needs none, and a module
  with no `;` at all is no longer taken for one expression when it starts
  with such a form.
- **FO-11. Only the first failing check was reported.** The traversal
  stopped at the first function whose check failed, so `stack_bad.own`
  showed one of its seven mistakes. *Fixed* (general): every check runs.
- **FO-12. Grammar authoring.** `core(passthrough)` needs exactly one
  child (a `{ … }` block is `core(paren, inner=1)`; a trailing `e;` is a
  `seq` over a helper production, which `seq`'s statement collector
  flattens); `if`'s slots are `then`/`else` (not the `then_b` the
  reference manual's table said: fixed there); empty alternatives and
  `','?` inside a group are not accepted (an optional separator is a
  right-recursive list); and a `.lang` production may not be named like
  one of minilang's extensions (`match_arm`). Each cost a bisection of the
  grammar block, because the error is only "invalid declaration".
  *Fix (later):* name the rule and the reason in that error. *Fixed (after M5, general):* a `.lang`
  declaration that doesn't parse is reported where it stops parsing, and an
  empty alternative says so ("make the group optional instead"); a bad
  `core(...)` names the form or slot and lists the valid ones; a
  `passthrough` rule with tokens says tokens count and suggests
  `core(paren, inner=N)` (checked where it is lowered, since a
  `form_macro` may rewrite the node first). A production named like an
  existing one already said so; `','?` inside a group is now accepted.
- **FO-13. Arguments a macro wrote were miscounted.** The argument
  collector took only nodes of the production `expr`; a macro's output
  spliced into an argument (a block, a call `syntax_call` made) was split
  into its parts ("expected 2, got 3"). *Fixed* (general): a node with a
  core form, or a lone token, is an argument too.
- **FO-14. A spliced identifier could not be a constructor.**
  `syntax_unhygienic_identifier("Nil")` in expression position resolved
  only to bindings. *Fixed* (general): it resolves as an `ident` does.
- **FO-15. Hygiene: macro-made syntax through a second expansion of the
  same macro loses its bindings.** `copy` first wrote nested `copy(…)`
  calls on fields; the second expansion flips the definition scope again,
  so the first one's `variant_field` went unbound. *Workaround:* `copy`
  writes every copy function it needs in one expansion. *Fixed (after M5,
  general):* the lost names were the constructors, which `copy` names with
  `syntax_unhygienic_identifier`: in the nested call, the call site was the
  first expansion's template, so they resolved in the language, not in the
  program. Each expansion now records the scopes its unhygienic names start
  from, and a call written by an earlier expansion of a macro with the
  same definition scope starts from that expansion's, so they are the
  user's at the first call (at both stages, at any depth). `copy` keeps
  its one expansion: a call an analysis macro writes is never analyzed, so
  a nested `own_copy` would find no types.
- **FO-16. Reflection needed types by name.** To write the copy functions
  at once, `copy` needs what each field of each variant may hold, not only
  a node's. *Fixed* (general): `analysis_type_name(e, i)` (`List::Cons`),
  `analysis_type_field_count`, and `analysis_record_field_*` by type name.
- **FO-17. Telling a constructor from a variable or a primitive.**
  `syntax_identifier_kind` says `""` for a constructor, a local function
  and an internal primitive alike (and once `"bound"` for an unbound
  generated name). *Workaround:* a constructor is a node whose one type is
  `T::C` with `C` its text. *Fixed (after M5, general):*
  `syntax_identifier_kind` says `"constructor"` for a constructor the
  name's code can see, looked up in the program's registry (each macro
  expander points at its Workbench's); Own's checker uses it.
- **FO-18. `syntax_text_is` compares a node's own token.** On a wrapper
  node it is empty, so comparing an identifier's wrapper against `"Nil"`
  was always false. *Workaround:* `string_equal(syntax_text(n), …)`;
  the reference manual now says so. *Fixed (after M5, general):* a node
  without its own token is compared by its source text, as `syntax_text`
  gives it; Own's checker uses `syntax_text_is` again.
- **FO-19. Messages need locations and notes.** *Fixed* (general):
  `syntax_location(n)` and `syntax_error_note(n, msg, m, note)`.
- **FO-20. W9.** *Done:* `syntax_core_child(n, slot)`; the checker reads
  no child positions, except `match`'s own productions.

**Not yet:** borrow conflicts (rule 4: `f(&mut s, &s)`), a borrow kept
past its use, closures (their captures), moves out of deeper places than
`x.f`, drops, and copies of plain records (`{ x: 1 }`, which Own has no
syntax for).

### M2: borrows (2026-12-04)

[`tree.own`](../examples/own/tree.own) (a binary search tree: insert
through `&mut` on a field, recursively; lookup through shared borrows,
returning a copy) and the twins [`tree_bad.own`](../examples/own/tree_bad.own)
(6 mistakes) and [`buffer_bad.own`](../examples/own/buffer_bad.own) (5) join
M1's programs. Each program runs in 0.34–0.61 s; the checker, 830 lines of
`own.lang` in all now, costs about 0.1 s more than M1's to compile.

What the checker does now, besides M1's: a local bound to `&e` or `&mut e`
is a borrow of `e`'s place (a variable or a field; a borrow of a borrow is
of the same place). Each action on a place (a lend, a move, an
assignment, or a use while a `&mut` is live) is recorded on every live
borrow of an overlapping place it conflicts with, and is reported when
that borrow is used again (rule 4: the action is the error, the later use
the note), so a borrow ends at its last use. A call's lends and moves are
actions before its arguments are looked at, so `f(r, &mut b)` and
`f(&mut b, r)` are both caught; two lends in one call conflict directly
(`extend(&mut b, &b)`, `f(&mut b, &b.pieces)`). `&mut r` through a shared
`r` is an error. Rule 3: a lend or a borrow stored into a record or a field,
or in a function's result position, is an error. Rule 5's notes are now at
the callee's store, return or call that made the mode (W1's site).

**Friction.**

- **FO-21. A crash in IFA on helpers that name later helpers.** `for_syntax`
  helpers are one block of `def`s in `__main__`; IFA gives a
  still-LOCALLY_NESTED Sym the depth of the first closure that uses it,
  sorting owners first (issues/169), but the closures' own depths are not
  known yet when sorted, so a helper a nested closure reached first got
  depth 2, and `make_AVar` indexed its contour's display out of bounds
  (four helpers `a`→`b`→`c`, `d`, called from a `check`, were enough).
  *Fixed* (general, `run_ifa_analyze`): `__main__`'s locals are given
  depth 1 before the analysis. *Fix (later, `ifa/`):* order the fixup by
  each Sym's owner (`in`), not by the closures' unset depths.
  Local functions had the same fault, fixed as Step 22's MU-22.
- **FO-22. A `.lang` primitive named like one of IFA's.** `prim copy …`
  bound to IFA's own `copy`, silently: its transfer never ran. *Workaround:*
  `copy(e)` is a macro for `own_copy(e)`. *Fix (later):* warn when a
  `prim` declaration's name is an IFA primitive's. *Fixed (after M5, general):* that
  declaration is an error naming the reason (IFA's primitives' names are
  listed by `prim_names` in `ifa/if1/prim_data.cc`).
- **FO-23. Checks see the analysis before analysis macros.** Modes were
  computed with `copy` still the identity, so `find` returning
  `Some(copy(&e))` "kept" its parameter. *Fixed* (general):
  `transfer_result_copy(k)`, a result with argument `k`'s types that the
  mode pass treats as a new value. *Later* (general): checks also run on
  what analysis macros write, once they have all decided, with a new
  analysis (or the analysis hooks'): nodes a macro made that the checks
  had not seen (by id, or by place, form, callee and macro, for a copy
  rebuilt under a new id). A language's checks skip a node only the
  language's macros made: Own's checker on Own's own glue and oracle code
  reported it (its `let_items` glue around a `match`'s `let __m__` names
  `let` ← `match`: both Own's). Provenance names a form macro by its form
  (`let`, not `let_items`), so the workbench records which form macros
  each such name stood for. A first rule, "re-check only what names a
  program macro", missed a program's `analysis_form_macro` for that
  reason. The policy limit is in the [ROADMAP](ROADMAP.md) (Deferred:
  "What a language's checks don't see").
- **FO-24. Matching a field doesn't narrow the field.** After `match &n.left
  { Leaf => …, Node(…) => … }`, IFA narrows the match's own variable, not
  `n.left`, so storing into a field of `n.left` in the `Node` arm is a type
  error on `Leaf`. *Workaround (and the better Own):* `match &mut n.left {
  Leaf => …, sub => insert_below(&mut sub, …) }`. *The other half, fixed
  (after M5):* an arm's binding of a part of a borrowed value is a borrow
  of the part's place (`l.head`; the whole place when the value's is
  deeper), shared or mutable as the value's borrow is, so rule 4 holds
  while it is in use; and a match on a parameter the function reads or
  writes is a match on a borrow (see FO-51).
- **FO-25. Mode reasons need places.** "`push` stores it into field 'head'
  of a new object" said what, not where. *Fixed* (W1): the reason's node,
  `analysis_param_mode_site`; notes go there.
- **FO-26. Modes on every hover.** Every function in every language got a
  "Parameter modes" section. *Fixed:* only a function with a parameter that
  may hold a record; others are shown without a mode (`fold_l(xs: read,
  acc, f)`).
- **FO-27. Minilang's `let … in a; b`** scopes the binder over `a` only
  (as before: FO-5's kind). Two checker functions failed with an unbound
  identifier until their bodies were braced. *After M5:* still the rule
  (a `let`'s body is one expression), but the error now says so: a name
  used after the `;` that ended its `let`'s body gets a note at the `let`
  ("a 'let ... in' body ends at the first ';': brace it").

**Not yet:** closures (their captures: M3), a borrow kept in a loop across
iterations (a conflict is recorded only on borrows live at the action),
borrows of places deeper than `x.f`, `match` arms binding borrows of a
borrowed value's parts (`match &t { Node(k, v, l, r) => … }` binds `l`
as an owner the checker does not tie to `t`), and drops.

### M3: closures (2026-12-04)

[`higher_order.own`](../examples/own/higher_order.own): `apply` and
`map_in_place` with functions and closures that read, write or keep what
they capture; a closure bound to a local and called twice; one that keeps a
capture. Its twin [`higher_order_bad.own`](../examples/own/higher_order_bad.own)
has 7 mistakes. `apply` keeps `x` in one contour (`|x| put(&mut bag, x)`)
and reads it in another (`peek`): hover on `apply`, and the record's
`param_mode` rows, show both.

What the checker does now: a closure's captures are its function's first
parameters, named like the variables (`analysis_function_param_*`; the
closure's own parameters, counted in its syntax, follow). Making a closure
is an action on each capture that holds a record, by the closure's mode for
it: keep moves it in (a later use is a use after a move "into the closure
at L:C", noted at what keeps it); write and read lend it, mutably or not.
A closure bound to a local is a borrow of each place it lends, until its
last use (rule 4 applies to them all), and a closure that lends is a borrow
for rule 3: it can't be stored in a record or a field, returned, or passed
to a parameter that keeps it. A call of a local closure that keeps a
capture uses the closure up (Rust's `FnOnce`): a second call is an error.
A capture that is itself a borrow is lent on (or, kept, an error).

**Friction.**

- **FO-28. A capturing closure is a partial application.** A lambda with
  captures lowers to a `closure` object whose first slot is the function,
  so W6 found no function for it, and hover and the queries saw nothing.
  *Fixed* (general): the attribute follows the slot.
- **FO-29. Captures and parameters, told apart by counting.** The closure's
  function has its captures first, then its parameters; the checker counts
  the identifiers in the lambda's parameter list to know where captures
  end. *Fixed (after M4):* `analysis_function_capture_count(f)`, for a
  lambda or a name bound to a closure.
- **FO-30. A closure never called has no analysis.** Its function has no
  contour (no modes), and a closure whose value is dead has no attributes
  at all, so the checker can't see its captures: storing such a closure
  that borrows is not reported. Harmless at run time (it never runs);
  the twin calls its closures. *After M5:* still so, by design: like IFA
  (and Calc's W13), Own analyzes what the program reaches, and a function
  nothing calls has no argument types to analyze it with. It is no
  longer silent: the check warns at each function or closure the analysis
  never reached ("Own can't fully check this: nothing calls it"), as Rust
  warns of dead code; not at `main`, a `drop` (Own calls it, after the
  check), a closure inside a function it already warned of, or a function
  reached through the workbench's contour copies (`__c_insert_0`: the
  original is left uncalled). *Later:* such a closure's value has
  attributes again: IFA took a closure nothing applies out of the value's
  type (`remove_unused_closures`, so code generation has no function to
  point at), which made `analysis_type_name` empty and
  `analysis_function_id(add(0))` 0, unless something happened to call
  it; it now keeps them on the AVar (`unused_closures`) for the bridge,
  so the queries see a closure, its function and its type. Its function
  still has no modes. New: `syntax_warning`, and
  `analysis_function_reached` (a parameter count of -1 meant either "no
  analysis" or "no parameters"). On the way, the oracle's birth hook,
  which wraps a constructor call before the call around it reads the
  call's drop marks, hid them: an owned argument to a parameter the
  callee never uses (`mk(File("x"))`) was dropped without the oracle and
  not with it; the call's drops now read the argument through the wrapper.
- **FO-31. Only records were owned to the mode pass.** A function storing a
  closure into a record didn't keep it. *Fixed:* a capturing closure counts
  as owned (it holds its captures).
- **FO-32. "Returns it" for a new object holding it.** `keep_it(x) {
  Box(x) }` said it returns `x`, and a caller then treated the call's
  result as `x` itself. *Fixed:* "returns a new object that holds it", and
  a caller's result holds the argument rather than being it.
- **FO-33. Which reason wins.** A mode keeps the first reason found at its
  level, so the order contours are analyzed in picks it: `apply(keep_it,
  &v)` is noted "apply returns a new object that holds it", not "passes it
  to 'keep_it', which keeps it". Both are true. *Fix (later):* prefer the
  reason nearest the parameter. *Fixed (after M5):* at one mode, a nearer
  reason replaces one found first: "returns a new object that holds it"
  ranks below a reason about the parameter itself, so the note is "apply
  passes it to 'keep_it', which keeps it".
- **The checker's cost.** At 960 lines, `own.lang`'s checker takes about
  0.3 s more CPU to analyze and compile than M2's (it is compiled on each
  run). *Fix (later):* cache compiled checks across runs, as grammar tables
  are. *Fixed (after M5):* profiled at 1,691 lines (callgrind, `tree.own`,
  1.86 s): an empty Own program took 1.23 s of it, 64% of the
  instructions. Compiling `own.lang`'s check and macros (IFA, then the
  LLVM optimizer and JIT) was 59% of an empty run, the grammar's tables
  22%, GC marking ~38% of everything. Three fixes: (1) the evaluation heap
  starts at 256 MB, not 128 (fewer collections while a language loads:
  `tree.own` 1.83 s to 1.47 s, ~110 MB more resident); (2) compiled meta
  modules are cached on disk as object files (`LANGWB_META_CACHE`,
  `~/.cache/langwb/meta`), keyed by the expanded syntax (scopes numbered by
  first appearance, with the module views and language scopes they fall
  in), the primitives and types it can name, the lowering phase and the
  langwb build; a recorded run (`--record`) compiles everything; (3) a
  grammar's cache key is computed once per change, not on each of ~500
  lookups. The grammar tables were already cached (FC-38): a profile right
  after a rebuild misses both caches. Warm: an empty program 0.20 s,
  `stack.own` 0.26 s, `tree.own` 0.52 s; the LSP, which checks each edit
  in a fresh process, gains the same. What is left is the program's own
  expansion and analysis. Two snags: the key first missed a language's
  `allow declarations` (whether a module may call `grammar_add_rule`
  decides resolution), found by a test that ran after another had cached
  the same body; and every run attaches an analysis observer, so "is this
  recorded" is the observer's capture flag. Both caches are bounded the
  same way (`src/parse/disk_cache.h`): an entry is named by its content
  without the build (the full key is inside it, checked on reading), so a
  rebuild overwrites rather than adds; a hit touches it; and the first
  write in a run removes entries unused for 30 days, and temporaries a
  crashed writer left, over a day old.

**Not yet:** a closure passed through a parameter that IFA gives several
function values (no single function: no modes, so no use-once check
there), closures capturing closures that borrow, and drops (M4).

### M4: drops and the oracle (2026-12-04)

[`files.own`](../examples/own/files.own): a `File` with a `drop`, opened
and closed through moves into and out of functions, a `Log` that owns one,
an assignment that closes the old value, an argument dropped after the
call, `drop(f)`, a list of files, and `match` by value and by borrow. Its
twin [`files_bad.own`](../examples/own/files_bad.own) has 4 mistakes. All
six programs give the same output under the JIT, AOT (`langwb build`) and
the oracle, with and without it; the LSP reports the twins' errors and
hover shows `discard(f: keep)`. `--print-interface examples/langs/own`
lists only Own's names (now with `drop`).

**Drops (W4).** A `drop T(fields) { body }` declaration is a function
`__drop_T`. Where drops go is the checker's to say, since only it knows
what moved; it marks the node (`syntax_annotate`) and the analysis stage
writes the drop: at the end of a `let`'s scope for an owner not moved
(`analysis_form_macro let_items`), before an assignment for the old value
(`assign_e`), after a call for an owned argument to a read or write
parameter (`hook analysis_app`, rule 5). `drop(x)` is glue written per
value set, as `copy` is: the type's `drop`, then its fields'. A match's
scrutinee is not dropped when an arm binds its owned fields (they are).

**The oracle (W7)**, with `OWN_ORACLE=1` at compile time: a state per value
of a type with a `drop`, in a general runtime side table (live when made,
dropped once); a second drop, a field read after the drop, or a value live
when `main` returns traps with a message. It found three gaps in programs
the checker accepts (FO-40, FO-41), and finds a sabotaged drop pass at
once (a double drop when moved values are dropped; values never dropped
when scopes drop nothing).

**Friction.**

- **FO-34. A check can't leave a note.** Checks run on the analysis stage's
  first tree and can't rewrite it; `syntax_set_property` returns a copy.
  *Fixed* (general): `syntax_annotate(n, k, v)` sets the property on the
  node, and analysis macros and hooks read it (clones keep properties).
- **FO-35. Compile-time code can't see the program's declarations.**
  `syntax_identifier_kind` needs a lexical environment, which checks,
  analysis macros and hooks don't have, so the checker couldn't ask whether
  `File` has a `drop`. *Fixed* (general): a per-compilation compile-time
  store (`compile_time_set`/`compile_time_get`) the declaration's macro
  writes.
- **FO-36. Naming the program from a language's analysis macro.** An
  unhygienic identifier takes the macro call's scopes; `own_drop`'s call
  was written by Own's `drop` macro, so the glue's `__drop_File` was
  unbound. *Fixed* (general): `syntax_identifier_like(n, name)` (Racket's
  `datum->syntax`), with a node the program wrote.
- **FO-37. A primitive that keeps.** `fn discard(f) { drop(f) }` read `f`
  to the mode pass, so its caller would drop `f` again. *Fixed*
  (general): `transfer_keeps(k)`. The expanded glue only reads, so it keeps
  its argument through `own_kept` until the last hook erases it; and the
  LSP's hover read the analysis after the hooks, so the inspection now
  keeps the modes of the analysis before them.
- **FO-38. A function's value was not a move.** The checker walked a body's
  last value as a use, so `fn open(n) { let f = File(n); f }` would drop `f`
  before returning it. *Fixed:* a body's value (and a block's last
  expression in a moving position) is moved. This also makes returning a
  parameter's field a move out of it, which rule 2 then reports.
- **FO-39. No drop flags.** A value with a drop moved on one path of an
  `if` and not the other is an error ("drop it on the other"), not a flag
  checked at run time, as Rust's is. *Fixed (after M5):* the checker marks
  such a move, and the variable's `let` (or, for a `fn`'s parameter, its
  body) declares a flag that each of its moves sets (`hook
  analysis_ident`) and drops it at its end only if the flag is clear
  ([`drop_flags.own`](../examples/own/drop_flags.own): `if`s, nested
  `if`s, `match` arms, a closure used up on one path, a parameter). Each
  path drops the value once under the oracle, freed and scribbled, JIT and
  AOT. Since: an assignment after the `if` uses the flag too: the
  checker marks it (`own_dassign`), the `let` marks the moves before it
  (which the assignment took off the move list, so it finds them by their
  mark) and every other assignment of the variable, and `assign_e` writes
  `{ let __n__ = e; if __D__ == 0 { own_drop(x) } else { 0 }; x = __n__;
  __D__ = 0; 0 }` (a plain assignment just clears the flag after).
  *Then:* a parameter assigned a value with a drop always has a flag,
  which fixed two older bugs: one assigned after a move leaked the new
  value (the oracle found it never dropped), and one only assigned
  dropped the caller's value (its mode is read: the caller still owned
  it). The flag starts clear when the mode is keep, set when the argument
  is lent; every assignment drops by it; the moves an assignment cleared
  are marked (`own_dmove`) so they still set it. A closure whose body is
  a block has flags for its parameters as a `fn` does. A move into a
  closure on one path sets the flag where the closure is made, when that
  is a `let`'s value (`let_items`) or a call's argument (`hook
  analysis_app`); the closure's marks are per variable (`own_dset:f`),
  since one closure can move several. Still an error: a closure stored
  straight into a field on one path.
- **FO-40. Closures are not dropped.** A closure that keeps a `File` owns
  it; when the closure was not called, the file was never closed.
  *Fixed (after M4):* a closure's drop is its kept captures' drops, named
  by the variables it moved them out of (`syntax_identifier_like`): at the
  end of its `let` unless it was used up or moved, and at `drop(c)`. A
  closure that keeps a value with a drop moves when passed, as an owner
  does, and one used up on one path only is an error, as a value moved on
  one path is (FO-39). The oracle found a double drop on the way (a closure
  passed to a function that calls it was dropped again by its `let`).
  *Fixed (after M5):* a record that holds such a closure drops what it
  keeps ([`files_gap.own`](../examples/own/files_gap.own), which the oracle
  trapped on). The analysis names a capturing closure's type by its
  function (`closure:<function>`, in a record field's types too) and
  reports its captures (`analysis_closure_capture_count/type_count/
  type_name/mode`); the glue drops each capture the closure keeps, read by
  `closure_capture(c, k)`. Calling a closure whose function keeps a
  capture uses it up (Rust's `FnOnce`), so `run(h)`, which calls the
  closure out of `h`, keeps `h`. On the way, IFA's LLVM backend indexed a
  closure as a list (a crash only the oracle reached: without it, the
  captures folded to constants); it now loads the closure's slot.
  *After M5:* one field may hold closures of different functions
  (`examples/own/callbacks.own`) when they keep the same captures: the
  glue drops them alike, reading each kept capture's slot, which may hold
  what that capture holds in any of them. Closures that keep different
  captures are an error ("Own can't drop this value: it may hold closures
  of different functions that keep different captures"); telling them
  apart needs a test of a closure's function, which IFA has no primitive
  for (scoped after M5: a `closure_is` test that IFA narrows on, keyed by
  the lambda's syntax node, since `closure:__wb_fn_N` names shift when the
  program is lowered again with the glue; then dispatch in the glue). Its
  first step is done: a value that may be a capturing closure or a plain
  function (a lambda that captures nothing) could not be called (the
  backend refused it: "a candidate's formals do not match"); the call now
  compares the value with each plain function's address first, then reads
  a closure's function from its slot 0 (a closure is a heap struct, never
  a function's address). Own still doesn't drop such a field: its glue
  takes only all-closure sets. Step 2 is done: `closure_is(v, id)`, a
  guest primitive, is true when `v` is a function, or a closure of one,
  written at node `id` (`analysis_function_id(f)`, the id its contours
  share). IFA narrows on it through a new, general hook: a frontend names
  its own tests (`IFACallbacks::narrowing_test` / `narrowing_test_holds`),
  and FA keeps a predicate on each branch (`RP_FrontendTest`), so values
  that arrive later are sorted too. Its value is a constant when every
  value `v` may be agrees (the other branch is then never analyzed); its
  code compares a plain function's address, then a closure's slot 0. On
  the way: `analysis_function_id(add(0))` saw nothing unless something
  called the closure (IFA removed closures nothing applies; since fixed,
  FO-30), and at the syntax stage
  every analysis query reads 0, so a macro writing `closure_is` must write
  something neutral when the id is 0. Step 3 is done: Own's glue for a
  set of closure types that keep different captures is a chain of
  `closure_is(__v__, id)` tests, each dropping that closure's kept
  captures (`examples/own/callbacks_differ.own`, in every mode and AOT);
  the error is left for a closure type whose function is unknown.
  `analysis_closure_function_id(t)` gives a closure type's id; a plain
  function in a field is a closure type with no captures (its name, as
  the field's types give it), so the glue drops nothing for it and never
  frees it (its value is the function's address). Getting there fixed three general gaps. Parameter modes never saw a
  closure hold its captures, so `fn make(f) { Holder(|y| discard(f)) }`
  had `f: read` and the caller dropped the file the closure still kept: a
  closure built in a function now holds the captures its function keeps,
  as a new object holds its fields. IFA's LLVM backend called a value that
  may be one of several closures by comparing the closure's address with
  each function's (it trapped): it now compares slot 0, and unpacks the
  matching closure type's captures; and it reads a slot of such a value
  when the slot is alike in each. A closure that is never called is not analyzed (FO-30),
  so its captures are lent, and their owners drop them: once, but late (and
  Own warns of it, FO-30).
- **FO-41. Discarded values and fields set.** `open("t");` as a statement,
  and `b.f = open("new")` (the old field value), were not dropped; the
  oracle reported both. *Fixed (after M4):* the checker marks a statement's
  call whose value has a drop (`hook analysis_app` drops it), and a field
  store whose old value was not moved out (`analysis_form_macro setf_e`).
- **FO-42. Order of declarations.** Helpers may call each other in any
  order, but a hook or macro sees only the helpers declared before it, so
  the call-drop hook had to move below the checker it uses. *Fixed (after M5, general):* a macro,
  check or hook gathers its helpers at its first use, as its compilation
  already waited for: the helpers declared before it, and any declared
  after under a name none of those has (a redefinition below a macro is
  not that macro's). A `prim`'s transfer body is still compiled where it is
  declared. Hit again after M5: the `let` drop macro, moved, couldn't see
  `own_unwrap`.
- **FO-43. The oracle covers drops, not moves or borrows.** Moves and
  borrows are a property of variables, not objects, and there is no hook
  on a variable's use, so checking them at run time needs a per-variable
  state written into every use. The drop oracle checks rule 1 through
  values with drops (a use after a move into a drop is a use after the
  drop). *Fixed (after M5, general and Own):* a general `hook analysis_ident`
  runs on each identifier that refers (binders, assignment targets and
  field names skipped), after the other analysis hooks. Own's check marks,
  in each `fn`, the uses of its `let`s and parameters, and the checker's
  moves; the oracle declares a flag and two counts (writes, uses) next to
  each such variable, named as the variable is
  (`syntax_identifier_like`), so it resolves as the variable does, also
  when shadowed. A move sets the flag, a use checks it, an assignment
  clears it. A borrow `let r = &x` gets a closure as its flag, which reads
  `x`'s flag and count (closures capture by reference): a use of `r` traps
  when `x` was moved, written (for `&mut`, used) since. With the checker's
  errors silenced, a use after a move, a move in a loop, a parameter used
  after its move, a borrow used after its owner moved, and both rule 4
  conflicts trap (`fo43_*` tests); every accepted program runs clean.
  Not checked: uses in closures (they'd read their maker's flags), lends
  straight to a call, moves of a field.
- **FO-44. Small things.** A reason names the primitive
  (`passes it to 'own_kept'`); a trap under the JIT is "evaluation failed"
  (exit 1) where AOT exits 70. *The reason, fixed (general):*
  `transfer_keeps_as(k, says)` gives a keeping primitive's reason in the
  language's words: Own's `drop` reads "discard drops it". *The trap, fixed (after M5, general):* a
  JIT run that ends on its own says how ("the program exited with status
  70", "killed by signal 11 (Segmentation fault)") and `langwb` exits with
  that status (a signal as 128 + its number). A crash in the JIT's child
  had printed only "evaluation failed".

### M5: borrows in results, implicit borrows (2026-12-04)

[`tree.own`](../examples/own/tree.own) gains `entry_ref(t, k, missing)`,
which returns `&e` from inside the tree or `&missing`: a borrow of either
parameter, used by `main` as `let e = entry_ref(&m.root, 8, &none)`.
[`tree_bad.own`](../examples/own/tree_bad.own) now has 8 mistakes: three
returns of a borrow of a local (directly, through a call, through a
`let`), an assignment to `m.root` while a borrowed result `r` is in use,
and an owned argument to a function whose result borrows it.
[`examples/own/implicit/`](../examples/own/implicit/) has all six programs
and six twins with no `&` or `&mut` at call sites. The programs give the
same output under the JIT, the oracle and AOT, and each twin still has
one error per function (34 in all).

**Borrows in results (W8 a).** `&` and `&mut` lower to primitives that
lend (`transfer_result_lends(k, mutable)`, new and general). The
parameter-mode pass carries a "lent" flag on what a variable may hold;
returning a lent value is not keeping it but returning a borrow of each
parameter it came from, recorded per contour and joined over a call's
targets (`analysis_result_borrow(call, k)`: 1 shared, 2 mutable). A call
of such a function lends its result onward, so a function that forwards
one (`via(l) = first(l)`) returns a borrow too, and a part of a borrow is
borrowed. The checker allows returning a borrow whose root is a parameter
and reports one of a local. At the caller, `let r = f(&x)` makes `r` a
borrow of `x`'s place, so rule 4 applies to it as to `let r = &x`.

**Implicit borrows (W8 b).** An owner (a variable or its field) passed
bare to a parameter whose mode is read or write is a lend of it, shared
or mutable by the mode, and so is one passed to a parameter the result
borrows; passed to a keep parameter, it moves. All of rule 4's checks
(conflicting lends in one call, uses while a borrow is in use) apply to
implicit lends as to written ones.

- **FO-45. The mode decides, not liveness.** The plan was Swift's and
  Mojo's: move at an owner's last use and borrow before it. With whole-
  program modes, a liveness pass is not needed: a read or write parameter
  never needs an owner, so lending is always right; a keep parameter
  always does, so the value moves, and a later use is a use after a move
  ("'b1' was moved into 'apply2'"), as Mojo reports it.
- **FO-46. Some mistakes can't be made.** Without `&`, 7 of the twins' 34
  mistakes disappear: a borrow passed to a keeper, or a shared borrow to a
  writer, was a mistake in what the caller wrote, and the mode now
  chooses. The implicit twins make the same mistakes with a borrow bound
  by `let r = &x` and then passed, which is still possible.
- **FO-47. Returning a borrow raised keep.** Before M5 the pass treated
  `own_ref(x)` as `x`, so a function returning `&e` kept its parameter
  (and M2's twin reported the caller's owned argument instead). The pass
  had no way to tell a value from a borrow of it; the lent flag is the
  general fix, and `transfer_result_copy` (M2) was its first half.
- **FO-48. Hover needs the lends.** `&` was erased by an analysis macro,
  so the run that hover's modes come from (before the hooks, M4) saw
  `return e` and showed keep. `hook analysis_app` erases `&` now, after
  that run. Hover shows "entry_ref returns a borrow of it".
- **FO-49. No temporaries.** `root_ref(Map(Leaf, 0))`, whose result
  borrows a new value, is an error ("needs a borrow"), where Rust would
  extend the temporary's life to the statement. A bare owner passed to a
  parameter with no mode (a function the analysis never reached) moves.
- **FO-50. No `GC_FREE` at drops.** Freeing at a drop would be safe only
  if nothing else can still point at the value; the drop oracle checks
  drops, not moves or borrows (FO-43), and a closure that captures by
  borrow (FO-30) can still reach it. The collector stays. *Fixed (after M5):* a drop
  frees the value (`own_rt_free`, the glue's last step after the type's
  `drop` and its fields' drops), when it is the start of a collector block
  (`GC_base(p) == p`: not a constant or a stack object). Not under the
  oracle (its states are by address), nor with `OWN_FREE=0`. Every program,
  and every program with every type given a drop, prints the same with
  freed memory scribbled over (`LANGWB_FREE_SCRIBBLE=1`, `fo50_*` tests);
  an AOT build frees as the JIT does. Values without a drop are still the
  collector's.

### After M5: the oracle on every value (2026-12-04)

- **FO-51. The oracle had little to check.** It tracks values of a type
  with a `drop`; four of the six programs have none, and in
  `files_gap.own` the analysis folded every value to a constant, so the
  drop glue never read a closure at run time (IFA's LLVM backend indexed a
  closure as a list there, a crash only the oracle reached once a branch
  kept the values live). `tests/own_drop_everything.py` gives every
  constructor a silent drop; the checker must then reject the program or
  the oracle find nothing. It found:
  a match on a parameter the function reads or writes bound owners, which
  were dropped while the caller still owned them (`each(&mut l, bump)`
  dropped `l`'s boxes); *fixed:* such a match is on a borrow (the check
  marks the `let __m__ = p`, by `analysis_function_param_mode`, which a
  `fn`'s lambda node now has: it had it only at the function's name).
  A match that moved parts out of a value whose constructor has a drop
  either dropped them twice or never dropped the value; *fixed:* Rust's
  E0509, "can't move 'h' out of a Cons, which has a drop" (a `drop`'s own
  body takes its value apart as `__self__`, not a match's `__m__`).
  And the oracle's own message for a nested field read (`a.b.c`) quoted
  the inner read's expansion unescaped and failed to parse; *fixed:*
  `quote` escapes, and such a read is named by its field.
  `apply`, `higher_order` and `match_borrow` now run clean with every type
  dropped; `stack`, `buffer` and `files` are rejected (they take lists
  apart); `tree` leaked a temporary (FO-49, now fixed: it runs clean).
- **FO-52. Setting a variant's field doesn't drop the old value.** `l.tail
  = Nil` on a `Cons` (or `n.val = v` on a tree `Node`) left the old value
  live; on a plain record (`b.f = e`) it was dropped. The checker decided
  by the new value's types (a `Nil` needs no drop), right for a record
  only because old and new were alike. *Fixed:* also by what the field
  may hold, from the object's types' declarations
  (`analysis_record_field_name`, `own_old_field_droppable`).
- **FO-53. An assignment's value is what it stored.** `fn set(b, e) { b.f
  = e }` returned `e` ("keep+returns"), so `set(&mut b, x);` as a
  statement dropped the result, which `b.f` holds: a double drop. In Rust
  an assignment's value is `()`. *Fixed:* in Own it is 0 (`form_macro
  assign_e` / `setf_e` write `{ x = e; 0 }`, at the syntax stage, so the
  modes see it: `e` is now "keep", not "keep+returns").
- **FO-49, again.** A temporary lent to a call (`name_of(&lookup(&m, 2))`)
  was accepted, and never dropped. *Fixed:* `&e` of a value no variable
  owns is dropped after the call, as an owned argument to a parameter that
  doesn't keep it is (rule 5); if the call's result borrows it, it is an
  error ("a borrow of a temporary: … bind it to a local first"). Rust
  keeps a temporary to the end of its statement instead; Own drops it
  sooner, which is sound because nothing borrows it past the call. Two
  general snags: the hook erases `&` before it writes the call's drops, so
  the temporary itself carries the mark; and the drop glue names the
  program's `drop` through an identifier the program wrote, which a
  temporary's first one may not be (`__c_lookup_1`, a check's copy).
  *Since:* one whose borrow the call returns lives to the end of its
  statement, as in Rust ([`temporaries.own`](../examples/own/temporaries.own)).
  The check marks it, and the statement (a `let`'s right side, or a
  block's statement) it ends with; the block's analysis macro writes
  `{ let __own_tK__ = T; let __v__ = S[T := __own_tK__]; own_drop(__own_tK__); __v__ }`.
  Binding `T` first would move it ahead of what the statement computes
  before it; at first only pure calls (`analysis_is_pure`; Own's `&`,
  `&mut`, `copy` and kept markers are now `pure` prims) could come first.
  *Then:* every argument and operand to its left, on the way down to it,
  is bound before it too (`own_tmp_pre`: bound, not dropped), in order of
  evaluation, so nothing runs in another order and purity no longer
  matters; temporaries drop in reverse order, as Rust's do (the first
  version bound a statement's temporaries last-found first). The hooks
  keep the marks on what they return (`own_keep_marks`). Still the old
  error: a temporary under a branch. The
  hooks run over the tree before the analysis macros, post-order, so the
  rewrite finds `T` again by its mark: a new compile-time function,
  `syntax_replace_marked(t, key, v, n)`, replaces the nodes whose property
  `key` is `v`. A borrow that outlives the statement is still an error.

---

## 11. Revised Plan (after M0, 2026-12-03; M1–M5, 2026-12-04)

After M5: Step 17 is complete. A record holding a closure now drops what
the closure keeps (FO-40); matches on borrows bind borrows (FO-24); and the
oracle, with every type dropped, checks every program (FO-51), which found
FO-52, FO-53 and FO-49's temporaries, now fixed: every program runs clean
with every type dropped, or is rejected. Since: the oracle checks
moves and borrows too (FO-43), a drop frees what it drops (FO-50), a
value moved on one path has a drop flag (FO-39), and a macro that writes
a call to itself keeps the user's unhygienic names (FO-15), and a
temporary whose borrow a call returns lives to its statement's end
(FO-49).

After M4: FO-40 and FO-41 are fixed (closures, statements and fields
drop), except closures held by records (since fixed, after M5: alike, or
by `closure_is`). M5 (W8) is the stretch; extending
the oracle to moves (FO-43) would test rule 1 directly first. Caching
compiled checks across runs would cut the checker's cost (§10, M3).

After M3: M4 as planned (drops, the oracle, AOT and the LSP, the
interface, a guide). The oracle (W7) is the next check on rules 3 and 4,
which are now the checker's largest part; caching compiled checks is worth
doing first if M4's programs make the checker slower.

After M2: M3 starts from W1's closure naming and the checker's actions:
a closure's creation is an action on each capture (a lend or a move, by
the closure's own modes for them), and a closure holding a borrow is a
borrow itself (rule 3 for storing it). `match &e` should bind borrows of
`e`'s parts (FO-24's other half, and "Not yet" above).

After M1: M2 starts from the checker's place entries (a variable, or a
variable's field): a borrow becomes an entry with its kind and the local
it is bound to, ending at that local's last use; rule 4 is a conflict
between a new entry and a live one. W6 (modes on hover and in the
explorer) and reasons with locations are M2's too.

After M0:

- **W1 stays a langwb pass**, not IFA escape; it is built (prototype).
  M2 finishes it: reasons as nodes, explorer and hover (W6).
- **W2 and W3 are dropped**: per-contour modes come from IFA's existing
  contours; a join over merged contours is conservative.
- **W9 is added** for M1: core slots by name, so the checker doesn't
  depend on the grammar's positions.
- **M1 starts from `own_check.ml`**: move it into `examples/langs/own.lang`
  with Own's grammar, then add loops (walk a `while` body twice), field
  moves with rule 2's order, `replace` and `copy`.
- The milestones' order is otherwise unchanged; M3 shrinks to closures.
