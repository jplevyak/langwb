# Step 19 — Programs Without a Collector

> **Goal:** a language can choose to have its programs run without Boehm's
> collector, and Own does: every value is freed when its owner drops it,
> shared values and cell handles are reference counted, and a built
> program neither links `libgc` nor leaks. The ownership checker (Steps 17
> and 18) is what makes the frees safe; this step makes them happen.
>
> Two halves, as in earlier steps: **workbench work** (an allocator a
> language chooses, a runtime that works without the collector, kinds and
> counts for measuring), done generally and tested with minilang, MLite
> and Calc unchanged; and **Own's work** (free glue for every owned value,
> strings, reference counts), in `own.lang` with no Own-specific C++.
> Workarounds go in a friction log (§9, FN-*).
>
> **Status: M0 done (2026-12-07).** The spike broke Own's allocations down
> by kind and by what happens to them (§1, §9): with collection off, the 20
> programs as written leak 64% of what they allocate (5,066 of 7,972
> bytes); records are 72% of the leak, strings 16%, closures 12%. With a
> drop on every constructor, half the programs are rejected and the rest
> still leak a third (§1.2). The plan (§2–§5) follows from the four causes.
>
> **M1 done (2026-12-07).** A `.lang` that declares `no collector;` has
> its programs allocate with `calloc` and free with `free`: under the JIT
> by a runtime flag, and built against `liblangwb_rt_nc.a`, which needs no
> `libgc`. IFA's code generation calls the allocator the front end names
> (`ifa_cg_set_allocator`; langwb's is `_CG_wb_alloc(size, kind)`, pyc
> keeps `GC_malloc`), and `LANGWB_ALLOC_STATS=1` reports by kind. Every
> nullary variant is one object, made once: Own's records fall from
> 5,112 to 4,552 bytes. Own with `no collector;` runs every program the
> same under the JIT and AOT, with threads, the oracle and scribbled
> frees, and valgrind finds no misuse; it still leaks what M2–M4 free
> (§9, M1).
>
> **M2 done (2026-12-07).** Own frees every owned value where its owner
> lets it go, with or without a `drop`: records (a match's shell when an
> arm moves the fields out), and closures (after a call uses one up, a
> local one that only lends, one made for a call that doesn't keep it).
> Records fall from 3,232 bytes not freed to 1,112, all held by a handle
> or shared under rule 8 (M3, M4); closures from 624 to 56, a task's
> closure. Every program runs the same under the JIT, AOT, the oracle and
> scribbled frees, and valgrind finds no misuse (§9, M2).
>
> **M3 done (2026-12-07).** Strings and cell and mutex handles are
> counted: copied into a new holder, one more; a holder lets go, one
> less; the last frees (a cell's value with it). The counts are in the
> runtime's table of blocks, not a header (§2.4). Every program but the
> four that share under rule 8 now frees all it makes but its globals,
> threads included; those four leak only what they share (M4). Valgrind
> finds no misuse (§9, M3).
>
> **M4 done (2026-12-07).** A value rule 8 shares is counted as a string
> is: once a use after a move has marked its types shared, every move of
> it from a place is a copy, and every holder (a variable, a parameter, a
> field) drops it. All 21 programs free everything but their globals, with
> and without threads, and valgrind finds no misuse and no leak. Rule 8
> keeps its "no `drop`" condition: lifting it would share resources
> silently (§9, FN-26).
>
> **M5 done (2026-12-07); Step 19 done.** The oracle frees as the program
> does, with the collector or without it: a freed block it keeps a state
> for stays in quarantine. An allocation-heavy workload
> (`examples/own/bench/alloc_bench.own`, 4.5 million blocks) found two
> bugs the 21 programs didn't (a match freeing a nullary constant as its
> shell; a variable bound to a constant, later a record, never dropped)
> and the block table's costs; without the collector it now runs within
> 7% of the collector's time, in 4.6 MB against 3.3 MB (§9, M5).

---

## 0. Why

Every program langwb builds allocates from Boehm's collector: code
generation calls `GC_malloc` for records, closures, clones, globals and
coroutine frames (`ifa/codegen/cg_emit_llvm.cc`, relying on its zeroing),
and the runtime allocates strings and cons cells with `GC_MALLOC`
(`src/runtime/langwb_rt.c`). A language can't choose otherwise.

Own is a language whose checker proves when each value's last owner lets
go: Step 17's moves, borrows and drops, Step 18's sharing (rule 8) and
tasks. Its drops already free (FO-50), but only values whose type has a
`drop`, and into the collector's heap. A language like Own should be able
to say what Rust says: memory is freed where ownership ends, with no
collector, no pauses and no `libgc`. That is the use case the ROADMAP's
*Programs without a collector* (a deferred item until now) waited for (a systems or embedded target,
and Own's programs measured), and Step 18's rule 8 already named its
other half: values nothing writes can be reference counted with no cycle
collector, since they can't contain themselves.

## 1. What a Program Allocates Today (M0)

The spike (§9, FN-1) tagged each allocation with its kind in code
generation (closure, clone, record, partial application, global,
coroutine frame) and in the runtime (cons cell, string), disabled the
collector until exit, then counted what the program's drops freed, what
was still reachable from globals at exit (a disappearing link per block,
one collection), and what was neither: the leak.

### 1.1 The programs as written

| kind | bytes | freed by drops | live at exit | leaked |
|---|---:|---:|---:|---:|
| record | 5,112 | 1,320 | 144 | 3,648 |
| closure (partial application) | 680 | 56 | 0 | 624 |
| string | 804 | 0 | 10 | 794 |
| global | 1,376 | 0 | 1,376 | 0 |
| **total (20 programs)** | **7,972** | **1,376** | **1,530** | **5,066** |

No clones, coroutine frames or cons cells: Own's lists are records, its
closures are partial applications, and it has no `async`. Globals are
allocated once, at the start, and live to the end; they are not leaks.

### 1.2 With a drop on every constructor

`tests/own_drop_everything.py` gives every constructor with fields a
silent `drop`. Ten of the 20 programs are then rejected: the five that
share values (`dag`, `dag_split`, `persist`, `par_read`, `nested`: rule 8
shares only values with no `drop`), and the five that take lists apart
(`buffer`, `callbacks`, `callbacks_differ`, `files`, `stack`: moving a
part out of a value with a `drop` is Rust's E0509). The ten accepted
leak 1,154 of 3,714 bytes:

| cause | where | leaked |
|---|---|---:|
| nullary variants, allocated at each use | `Leaf`, `None`, `Nil` (16 bytes each; the script skips them, having no fields) | most of 472 (records) |
| cell and mutex handles | `OwnCell`, `OwnMutex` (copied, never dropped: FT-20) | the rest of 472 |
| closures | every partial application but one | 352 |
| strings | `str_concat`, `int_to_str` results | 330 |

### 1.3 What follows

1. **Free glue is not `drop`.** Freeing a value's memory is the compiler's
   job, for every owned value; `drop` is user code that runs first.
   Rust's E0509 is about user `Drop` impls only: a type without one can be
   destructured, and its shell freed. So Own frees every owned value at
   its drop point, with or without a `drop`, and only a type with a user
   `drop` forbids moving parts out. That accepts the five list programs
   and frees their records.
2. **Nullary variants are constants.** `Leaf` needs no memory: one
   instance per variant, made once, never freed. This helps every
   language (allocation and time), not only Own.
3. **Closures are owned values.** Own's closure rules (Step 17 M3)
   already move, lend or keep them; dropping one frees it, after dropping
   the captures it keeps.
4. **What has many holders is counted.** Shared values (rule 8), cell and
   mutex handles, and strings (values that are copied) are reference
   counted; none can form a cycle except through a cell (§7.1).

## 2. Design

### 2.1 The allocator is the language's

A `.lang` declares

```text
no collector;
```

and its programs allocate with `calloc` and free with `free`, through one
interface that code generation and the runtime share:

- **IFA:** code generation calls an allocator the front end names
  (`ifa_cg_set_allocator(name, tagged)`), by default `GC_malloc`, so pyc
  is unchanged. With `tagged`, each call passes its kind (§1), which the
  front end's allocator may count. The allocator must zero, as
  `GC_malloc` does (code generation relies on it).
- **langwb:** `_CG_wb_alloc(size, kind)` and `_CG_wb_free(p)` in the
  runtime, `GC_malloc` / `GC_free` or `calloc` / `free` by the program's
  mode, set at start (`_CG_gc_init`, from a flag code generation passes).
  Runtime helpers (strings, cons cells) use the same pair. LTO inlines
  both, so a program pays one predictable branch or nothing.
- **Built programs** of a `no collector` language don't link `libgc`;
  under the JIT the program shares langwb's process (whose own heap is
  Boehm's) but allocates from `calloc`.
- **Measurement:** `LANGWB_ALLOC_STATS=1` reports by kind (the spike's
  table, permanent): allocated, freed, live at exit (with the collector)
  or still allocated at exit (without), per kind.

### 2.2 The runtime without the collector

Everything the runtime takes from the collector has a plain replacement
when there is none: side tables (`GC_MALLOC_UNCOLLECTABLE`) become
`malloc`; threads (`GC_pthread_create`) become `pthread_create`;
`_CG_wb_free`'s `GC_base` test (is this a heap block?) becomes the type's
knowledge (free glue never frees a constant), with a table of live
blocks only under the oracle and the stats.

### 2.3 Own frees every owned value

Own's drop points (Step 17 M4: the end of the owner's scope, an
overwritten value, a call that doesn't keep its argument) run the drop
glue for every owned value, not only those with a `drop`: the type's
`drop` if it has one, the fields' glue, then the free. A match that moves
parts out of a value frees the shell (unless the type has a `drop`:
E0509 stays). Closures: the captures the closure keeps, then the
closure. Nullary variants and globals: nothing. Under the collector (the
default) the glue frees too, as FO-50 does now, so the oracle and the
scribbled-memory tests check it everywhere.

### 2.4 Counts

A value with many holders carries a count (M3: in the runtime's table of
heap blocks, beside its size and kind, not in a header word, so a string
literal or a global needs no header and is never counted; a heap block
with no entry has one holder):

- **Shared values (rule 8):** a copy from a place into a holder is an
  increment, a holder's drop a decrement; the last frees (M4: a type is
  counted once a use after a move shares a value of it). Rule 8 keeps its
  "no `drop`" condition (FN-26).
- **Cell and mutex handles:** a copy of the handle is an increment.
- **Strings:** a copy is an increment; literals are static, with a count
  that never reaches zero.
- **With threads** (`OWN_THREADS=1`), counts are atomic: every count
  changes under the block table's lock (M4; rule 10's effects could pick
  out the ones two tasks reach, if the lock costs too much).

Shared values can't form cycles (nothing writes them after
construction). A cell can hold a value that holds the cell (§7.1).

## 3. Target

The 20 programs of `examples/own/`, built with `no collector`:

- print the same as with the collector, under the JIT and AOT, and with
  freed memory scribbled over (`LANGWB_FREE_SCRIBBLE=1`);
- leak nothing: `LANGWB_ALLOC_STATS=1` shows every kind's bytes freed
  but globals, and LeakSanitizer (or valgrind) finds no leak, no double
  free and no use after free;
- link no `libgc` (`ldd`);
- and every twin is still rejected with the same messages.

MLite, Calc and minilang programs are unchanged (they keep the
collector); pyc's suites are unchanged (`GC_malloc` stays its default).

## 4. Workbench Work This Needs

- **W1. The allocator interface** (§2.1): IFA's allocator name and kind
  tags; the runtime's `_CG_wb_alloc` / `_CG_wb_free` by mode;
  `no collector;`; `langwb build` without `-lgc`.
- **W2. The runtime without the collector** (§2.2).
- **W3. Nullary variants as constants**, for every language (bridge and
  code generation): one global instance per variant; matches compare as
  before.
- **W4. Stats by kind** (§2.1), from the spike.
- **W5. Counts** in the runtime: a header word, increment, decrement,
  static strings; atomic when threaded.
- **W6. The oracle without `GC_base`**: a live-block table for the oracle
  and the stats.

Own's own work (no C++): free glue for every owned value and closure,
partial moves, string and handle counts, rule 8 with counts.

## 5. Milestones

| | Work | Done when |
|---|---|---|
| **M0** | spike: allocations by kind and fate | the breakdown (§1). **Done** |
| **M1** | W1, W2, W3, W4 | Own's programs run with `no collector` (still leaking), JIT and AOT, same output, no `libgc` in a built binary; nullary variants allocate nothing; other languages and pyc unchanged. **Done** |
| **M2** | Own: free glue for every owned value, closures, partial moves | the five list programs are accepted with every type dropped; the 15 programs without sharing leak only strings and handles; scribbled runs and ASan clean. **Done** (as FN-12 reads the first condition; valgrind for ASan) |
| **M3** | W5; strings and handles counted | those 15 leak nothing. **Done** (17 programs, with threads) |
| **M4** | rule 8 with counts; atomic counts with threads | all 20 leak nothing (LSan clean), `dag` and `persist` included; a shared value may have a `drop`. **Done** (21 programs, valgrind's leak check; the `drop` condition kept: FN-26) |
| **M5** | W6; docs; measurements | the oracle works without the collector; OWN.md, the reference manual and the ROADMAP; time and memory against the collector. **Done** |

## 6. Alternatives Considered

- **Keep the collector, free eagerly** (FO-50's design, extended): drops
  free into Boehm's heap. It works today, but the program still links
  and initializes the collector, still scans conservatively, and a leak
  is invisible (the collector picks it up). The point is a program that
  needs none.
- **Regions or arenas per scope.** Simple and fast for scoped data, but
  Own's values move out of their scopes (returned, stored), which is what
  its checker tracks; ownership already says when each value dies.
- **Reference count everything** (Swift, Lobster). Simpler (no free
  glue distinct from counts), but it puts a count on every move and
  throws away what the checker proves. Counts only where there are many
  holders.
- **A per-language allocator in IFA only** (codegen calls `malloc`).
  The runtime's strings and the oracle's tables would still be the
  collector's; the mode has to be the program's, shared by both.

## 7. Open Questions

1. **Cycles through cells** (rejected, after M5). `set(c, Holder(c))`
   makes a cell that holds itself: counts never reach zero. Options were
   to accept the leak (Rust's `Rc<RefCell>` does) or reject it; Own
   rejects a cell or mutex whose group (its site) can reach itself
   through fields, with two new queries (FN-38).
2. **Strings: counted or copied.** Own copies strings today by sharing
   the pointer. Counting keeps that cheap; copying on each copy is
   simpler and needs no header. M3 measures.
3. **Values made at compile time.** Constants folded into globals are
   allocated by the program at start and never freed (they are live to
   the end); a string literal is static. Anything else crossing from
   compile time must be one of these.
4. **Moves out of a value with a `drop`** stay E0509. A program that
   wants both writes a function that takes the parts.
5. **Coroutine frames** (pyc's `async`, not Own's) are left to the
   collector: a `no collector` language with coroutines is an error
   until a language needs it.

---

## 8. Measurements

`GC_DONT_GC=1 LANGWB_ALLOC_STATS=1` (ROADMAP, 2026-12-06) gave totals
only; M0's breakdown is §1. M5 compares run time and peak memory with and
without the collector.

---

## 9. Friction Log

### M0: the spike (2026-12-07)

The spike (a patch, not committed; M1 makes it permanent as W1 and W4)
replaced code generation's `GC_malloc` calls with
`_CG_spike_alloc(size, kind)` under `LANGWB_SPIKE_ALLOC=1`, and the
runtime counted each kind's allocations, what `_CG_wb_free` freed, and,
with the collector disabled until exit, what one collection at exit still
reached (a disappearing link per block not freed). Leaked blocks were
traced to their allocating function (`LANGWB_SPIKE_SITES=1`, symbolized),
and from there to the variant in the `.ll`.

- **FN-1. Kinds and fates are enough to plan from.** Four causes account
  for every leaked byte (§1.2), and each is one piece of work (§1.3).
- **FN-2. Nullary variants allocate.** `Leaf`, `None` and `Nil` are
  16-byte records (a class tag and `_tag`), made at each use. Most of the
  records the drop-everything programs leak are these.
- **FN-3. Half the programs can't have a drop on every type**, for two
  reasons: rule 8 (sharing needs no `drop`) and E0509 (moving parts out
  needs no `drop`). Both are about user `drop`s; neither applies to
  freeing memory (§1.3).
- **FN-4. Closures are never freed.** All but one of the partial
  applications leak, though Own's closure rules know when each dies.
- **FN-5. Globals are live at exit, not leaked**: the program's
  prototypes, allocated once by `main`'s prelude.

### M1: the allocator, the runtime, nullary variants (2026-12-07)

Own with `no collector;` prepended (`ownnc`, in the tests) runs all 20
programs as Own does, under the JIT and AOT, with `OWN_THREADS=1`, the
oracle and `LANGWB_FREE_SCRIBBLE=1`; its built programs link no `libgc`,
and valgrind finds no invalid read, write or free in them.
`run_tests.sh`: 1295 passed. By kind (no collector, the 20 programs):

| kind | bytes | freed | not freed |
|---|---:|---:|---:|
| record | 4,552 | 1,320 | 3,232 |
| closure (partial) | 680 | 56 | 624 |
| string | 804 | 0 | 804 |
| global | 1,664 | 0 | 1,664 (live to the end) |

- **FN-6. The allocator is named, and tagged.** IFA's code generation had
  six `GC_malloc` calls (records, closures, partial applications, clones,
  globals, coroutine frames and their state); they go through one
  `cg_alloc`, which calls the allocator the front end names
  (`ifa_cg_set_allocator(name, tagged)`, `ifa.h`), with the kind when
  tagged. pyc names none and is unchanged.
- **FN-7. One runtime source, two archives.** `langwb_rt.c` compiled
  with `WB_NO_COLLECTOR` (`liblangwb_rt_nc.a`) has no `GC_*` reference:
  calloc and free, `pthread_create`, malloc'd tables. The collector build
  keeps a run-time flag, `_CG_wb_no_collector`, for programs the JIT runs
  in a child of langwb's process (whose heap stays Boehm's); compile-time
  code keeps the collector. `_CG_wb_free` and the oracle's reach ask a
  table of live blocks instead of `GC_base`, so a constant, a global or a
  stack object is never freed.
- **FN-8. The build didn't know the program's language.** A `#lang`
  program is compiled in a session of its own, so `langwb build`'s
  registry never saw `no collector;`: the bridge records it for the
  program it last wrote (`last_program_no_collector`).
- **FN-9. A nullary variant is a global** (`__nullary_Leaf`), made at the
  start of `main`, before the program's code; `Leaf` and `Leaf()` read it.
  This exposed an IFA bug: flattening a group of one added `sub[1]` (past
  the end, a null) instead of `sub[0]`; fixed. Own's drop glue never
  frees a value with no fields, so the one object stays; the oracle's
  state by address can't tell one value's drop from another's, so it
  doesn't keep states for them (a `drop Tok { ... }` runs per value).
- **FN-10. Stats by kind are permanent.** `LANGWB_ALLOC_STATS=1` prints
  the old summary line, then a line per kind (blocks, bytes, freed, not
  freed), with or without the collector; the counts come from the
  runtime's own allocator, not Boehm's totals.
- **FN-11. A global's prototype is allocated too.** IFA's `main` prelude
  allocates an object for every global of a record type, which the
  nullary globals' own `new` then replaces (16 bytes each, once). Not
  worth a special case.

### M2: Own frees every owned value (2026-12-07)

All 21 programs print the same under the JIT and AOT, with and without
the collector, under the oracle and with `LANGWB_FREE_SCRIBBLE=1`;
valgrind finds no invalid read, write or free in any of them built with
`no collector`. `run_tests.sh`: 1316 passed. By kind (no collector, the
programs of `examples/own/`):

| kind | bytes | freed | not freed | what is left |
|---|---:|---:|---:|---|
| record | 4,312 | 3,200 | 1,112 | held by a cell or mutex (`cells`, `counter`, `nested`, `par_map`: 184); shared, rule 8 (`dag`, `dag_split`, `par_read`, `persist`: 928) |
| closure (partial) | 832 | 776 | 56 | `nested`'s tasks |
| string | 815 | 0 | 815 | M3 |
| global | 1,984 | 0 | 1,984 | live to the end |

Every other program frees every record and closure it makes
(`s19_m2_frees_*` checks eight of them). Records total 4,312 where M1
had 4,552 because an object made straight into a global (a nullary
variant's) is now counted as a global.

- **FN-12. Free glue is not `drop`, so "every type dropped" is
  "every value freed".** M0 put a `drop` on every type to stand in for
  freeing; E0509 rejected the list programs for moving parts out of a
  type with one. Rust's E0509 is about user `Drop` only, and so is Own's,
  unchanged: a type without a `drop` is taken apart and its shell freed.
  So the list programs (`buffer`, `files`, `stack`, `callbacks`,
  `persist`) are accepted as written and free their records, except what
  `persist` shares; adding a `drop` to `Cons` still rejects them, as it
  should.
- **FN-13. "Needs glue" is "needs a drop, or needs freeing".** Own's
  `own_set_needs_drop` (a user `drop` somewhere in the value) still
  decides rule 8, E0509 and the oracle's states; `own_set_needs_free`
  (records with memory, not handles, no type shared) joins it for drop
  points and the glue. Not under the oracle, which keeps the collector,
  nor with `OWN_FREE=0`. A record type with no `drop` whose fields need
  nothing is freed in place (`own_rt_free(x)`), without a glue function.
- **FN-14. A value rule 8 may share now moves, and is shared only if it
  is used again.** It used to be a use only, so no drop point ever freed
  it. A use after the move (`own_report`) marks its types shared
  (`compile_time_set("own_shared:T")`); glue written after the checks
  never frees a shared type. The oracle doesn't flag such a move (its
  second use is allowed). Field reads that may share now move as other
  owned fields do.
- **FN-15. A closure is freed where Own knows it dies.** A call that uses
  a closure up (it keeps a capture: FO-40) frees it after the call; a
  local closure that lends a capture is a borrow (it can't be kept or
  returned) and is freed at its scope's end; a closure made for a call
  whose parameter reads or writes it is freed after the call. A closure
  that keeps a value with glue is owned (FO-40 now reads "glue", not
  "a `drop`"), and its drop frees it after its captures. What's left: a
  closure passed to a parameter that keeps it (a task's), until M4.
- **FN-16. Asking a node's types split its function, for nothing.** The
  glue asks which types each dropped value may have; on a `Leaf | Node`
  value, never monomorphic, that recorded a demand, and the workbench
  cloned the function by caller, then the clones (`__c___c_entry_ref_1_0`),
  every round: `tree.own` went from 0.9 s to 6 s, and hover lost the
  functions. `analysis_type_count`/`_name`/`_type_field_count` now ask
  without recording a demand (`AnalysisAttrs::get_without_demand`):
  splitting can't make a union one type. `own_drop` asks whether a value
  is a closure only when its types aren't all records.
- **FN-17. A field assigned is the old value dropped.** `n.left = Node(..)`
  frees the old subtree (with its glue), as a `drop` did before.

### M3: strings and handles counted (2026-12-07)

All 21 programs print the same under the JIT and AOT, with and without
the collector, with threads, under the oracle and with scribbled frees;
valgrind finds no misuse. `run_tests.sh`: 1344 passed. By kind (no
collector):

| kind | bytes | freed | not freed | what is left |
|---|---:|---:|---:|---|
| record | 4,312 | 3,384 | 928 | shared under rule 8 (`dag`, `dag_split`, `par_read`, `persist`): M4 |
| closure (partial) | 872 | 872 | 0 | |
| string | 815 | 815 | 0 | |
| global | 1,984 | 0 | 1,984 | live to the end |

The other 17 programs free everything but their globals
(`s19_m3_frees_*`), and `nested`, `par_map` and `counter` with threads.
Compile time with frees is within 7% of `OWN_FREE=0` over the programs.

- **FN-18. Counts live in the block table, not a header.** The table
  W2 added (every heap block, without the collector) gets a count of
  holders beyond the first: `_CG_wb_retain` adds one, `_CG_wb_release`
  takes one away and says whether it was the last. A string literal, a
  global or a stack value has no entry: never counted, never freed. With
  the collector, a block gets an entry when first retained, and a free
  removes it. A header word would need the literals to have one too
  (code generation), and a count beside the size is enough until M5
  measures it. The table's lock makes counts safe with threads.
- **FN-19. A counted value is copied, never moved, and a call lends it.**
  A copy from a place (a variable, a field, a borrow of one, a field a
  match binds) into a holder (a binding, a field, a result) retains; a
  holder's drop releases. An argument is lent whatever its parameter's
  mode: the analysis calls a stored string parameter "read" and a stored
  handle "keep", so the callee retains what it stores, from its
  parameter, and the caller releases a value it made for the call. A
  string literal is never marked.
- **FN-20. A call rewritten for its arguments' drops kept its value
  from an enclosing call's drop.** `own_app_drops` built a new call node,
  with no analysis, so `println(both(log("x"), "y"))` couldn't drop
  `both`'s string. The call is now a copy of the node (a copy keeps its
  id, and so its analysis) with variables for its arguments, found again
  by a number its wrapper shares (`own_born`, also the oracle's).
- **FN-21. A `drop`'s body is checked before the analysis reaches it.**
  It is called only from glue, written after the checks, so the checks
  see no types there. The call hook, after the analysis that reaches it,
  releases a counted value made for a call that the checks didn't decide.
- **FN-22. A field read of a value made for it dropped nothing**
  (`copy(&b).v`, `get(c).v`): now the value is dropped once the field is
  read (a counted field retained first). `get(c)` is `copy(&c.val)`
  without the oracle (no `let`, so the copy is seen as made there).
- **FN-23. A task's closure is freed where its scope ends** (`spawn`'s
  `__task_19_4` is only run, or joined), as a local closure that lends.
  Still leaked: a closure of copies only (it lends nothing, keeps
  nothing owned) held in a variable and passed on (`let f = |x| N(s);
  call(f)`): Own can't tell where a copy of it goes. None of the 21
  programs has one.

### M4: rule 8 with counts (2026-12-07)

All 21 programs free everything they make but their globals, without the
collector, with and without threads; valgrind finds no misuse and, with
`--leak-check=full`, no definite or indirect leak. They print the same
under the JIT (with threads, the oracle, `OWN_FREE=0` and scribbled
frees) and AOT. `run_tests.sh`: 1360 passed. Compile time with frees is
within 13% of `OWN_FREE=0`.

| kind | bytes | freed | not freed |
|---|---:|---:|---:|
| record | 4,312 | 4,312 | 0 |
| closure (partial) | 872 | 872 | 0 |
| string | 815 | 815 | 0 |
| global | 1,984 | 0 | 1,984 (live to the end) |

- **FN-24. Whether a type is shared is known only after every check.**
  Rule 8 shares a value at a use after its move, which the checker may
  meet in a later function than the move. So the checker marks every
  move that rule 8 may share (`own_retain`) and every owner of such a
  value (`own_cdrop`, a parameter's block `own_cparams`), and the
  rewrites, which run after the checks, make a marked move a copy and a
  marked owner a holder that drops at its end only if the value's types
  ended up shared. A type that is never shared keeps plain moves.
- **FN-25. A shared value is owned, not lent, by a call.** M3's strings
  are lent to every call (the callee copies what it keeps), but a shared
  record keeps Own's ownership rules: a parameter that keeps it takes a
  holder (a copy from the caller's place, or a value made for the call)
  and drops it at the end. A `match` that moves parts out of a shared
  value copies them and drops the whole (a release) instead of freeing
  its shell. A nullary constant (`Leaf`) is never counted, so `Leaf | Node`
  counts as `Node` does.
- **FN-26. Rule 8 keeps its "no `drop`" condition.** The plan lifted it:
  a shared value with a `drop` would run it at its last release, and that
  works (a `Node` with a printing `drop` in `dag.own` is dropped once,
  last of all for `leaf`, under every mode). But every unwritten resource
  would then be shared silently: `files_bad.own`'s `use_after_keep` (a
  `File` used after a `Log` keeps it) and `match_borrow_bad.own`'s
  `steal` are accepted, and §3 asks that every twin still be rejected
  with the same messages. Sharing a resource is a choice the program
  should make (an opt-in, a later step), not one rule 8 makes for it.
- **FN-27. A threaded task's closure leaked.** The checker marks the
  task's call at the scope's end to free the closure after it (the task
  uses it up), and the threaded join rewrote the call without the mark.
  The join now frees the closure after joining (the thread is done with
  it).
- **FN-28. Counts are atomic under the block table's lock**, and a block's
  first count with the collector is now added under it too (two tasks
  retaining one block at once each added it, losing a count).

### M5: the oracle without the collector, and measurements (2026-12-07)

`run_tests.sh`: 1386 passed. All 21 programs run the same under the
oracle built without the collector, and free everything but their
globals (`higher_order` but the oracle's own bookkeeping, below).

**Measurements.** `examples/own/bench/alloc_bench.own`: 20,000 insertions
into a map (each frees the old path), a 200-element list built and
dropped per insertion, a string per insertion; 4.5 million blocks, 114 MB
allocated in all. Built with `langwb build`, the mean of five runs:

| build | time | peak RSS | freed |
|---|---:|---:|---|
| collector, no frees (`OWN_FREE=0`, as before Step 19) | 0.134 s | 4.4 MB | by collections |
| collector, Own's frees (the default) | 0.142 s | 3.3 MB | by Own: `GC_free` |
| no collector (`no collector;`) | 0.152 s | 4.6 MB | by Own: `free`; all but 160 bytes of globals |

Without the collector a program pays for the block table (an entry per
live block: its size, kind and count), a lookup at every allocation and
free. Boehm's allocator is faster than glibc's for small blocks, and
collecting what Own would free costs little here; what the program gains
is no `libgc`, no conservative scan, and frees where they happen. Each
of the 21 programs runs in under 10 ms either way.

- **W6 was M1's.** The oracle's block sizes (`_CG_wb_mark_reach`) come
  from the block table without the collector since M1; what it lacked
  was frees: under the oracle Own freed nothing (its states are by
  address, and a freed block's address may be reused).
- **FN-29. The oracle frees.** `_CG_wb_free` keeps a block that has an
  oracle state allocated (quarantine, as ASan's), so its address is never
  reused while its state says "dropped" or "shared". The oracle now
  checks the program Own builds, frees included. A store that drops the
  field's old value is checked by the program's names (it named Own's
  temporary, `__own_obj__.label`, once strings were counted). What the
  oracle's instrumentation itself allocates (the flags its closures
  capture: 9 records and 9 closures in `higher_order`) isn't freed
  (it is since: FN-36).
- **FN-30. A match freed `Leaf` as its shell.** `match t` on a value
  that may be `Leaf | Node` frees the shell after an arm moves the parts
  out, and on `Leaf` that freed the one constant: with the collector,
  `GC_free` let the next allocation reuse it, without it `free` did. None
  of the 21 programs matched a constant by value twice. A global's object
  is now in the block table in both modes, and `_CG_wb_free` never frees
  one.
- **FN-31. A variable bound to a constant was never dropped.** `let m =
  Leaf; ... m = insert(m, k, v)`: whether a variable needs a drop at its
  end was its first value's type (a constant: no), not what is assigned
  to it. Now either.
- **FN-32. The block table grew without bound.** A freed block's entry is
  a tombstone; reusing one counted as a new entry, and nothing counted
  down, so the table doubled until it held every block ever allocated
  (141 MB on the workload). A rehash now drops tombstones and sizes the
  table to the live entries.
- **FN-33. The table's lock cost more than the table.** Every allocation
  and free took a mutex. It is taken only once a program has started a
  thread (`_CG_wb_spawn` says so first), and a free looks its block up
  once, not twice: 0.20 s to 0.15 s.

### After M5: friction (2026-12-07)

`run_tests.sh`: 1390 passed. Every program, with the oracle and without,
built without the collector, frees all but its globals; valgrind clean.

- **FN-34. A closure in a variable, passed on, leaked its capture.**
  `let f = |x| N(s); call(f)` with `s` a string: the closure borrows `s`
  (a counted capture), but the closure counted it as if it owned it, and
  nothing released that count: the closure is lent to the call, not
  freed with its captures. A capture of a counted value the closure
  doesn't own is now lent, not counted (`own_lends_capture`); one it
  owns is released with it.
- **FN-35. A counted field read from a fresh value leaked.**
  `println(mk().s)`: the field hook binds the fresh value to drop it
  after the read, and the call the read is an argument of no longer
  found the argument's analysis to release its copy (a rewritten node
  loses it). The read is now a copy of the node (`syntax_replace_marked`)
  marked `own_born`, as M3's call slots are.
- **FN-36. The oracle's bookkeeping is freed.** A tracked variable's
  move flag and counts were variables that a borrow's flag (a closure)
  reads while they change, so code generation boxed them, and nothing
  freed the boxes (`higher_order`: 9 records, 9 closures). They are now
  three cells on the heap (`_CG_wb_cells`, read and written by index,
  never assigned), freed at the variable's scope's end, and the borrow's
  closure is freed at its own.
- **FN-37. A once-called closure was freed through the oracle's
  wrapper.** `own_once_free` freed the call's `fn` child, which the
  oracle had already rewritten to `{ checks; f }`: the checks ran, and
  counted a use, twice. It frees the variable, unmarked for the oracle.
- **FN-38. A cell that can hold itself is an error** (§7, question 1).
  Two new queries: `analysis_value_group_*(n)`, the record groups a
  node's value may be, and `analysis_group_reaches(g, h)`, whether a
  group's objects can reach another's through fields. The analysis is a
  fixed point over the program, so a cell made at a site whose group can
  reach itself may come to hold itself: an error there. A first version
  by type rejected a cell holding another cell (one type, two sites).

### After Step 19: shared and lent values dropped too often (2026-12-25)

Found while planning Step 20. Each gave wrong output from a program the
checker accepts; the 21 programs share records that hold strings or lists,
and none hits them.

- **FN-39. A shared record with only plain fields was freed by its first
  drop.** A record with no `drop` whose fields need nothing is freed with
  no glue function (`own_dplain`), and that shortcut didn't ask whether
  rule 8 shares the type. It now does: such a type goes through the glue,
  which releases first.
- **FN-40. `let x = b` owned a value the function was only lent.** A
  parameter that is only read or written stays the caller's, but `x`
  dropped it at its end and so did the caller: a user's `drop` ran twice.
  `x` is now a borrow, as a `match` on such a parameter already was. The
  same move by an assignment, or out of a branch or a block, and of a
  borrow (`let r = &a; let x = if c { r } else { … }`) or a lent capture,
  is counted if rule 8 may share the value and an error if not
  (`own_consume_lent`).
- **FN-41. A value copied out of a branch wasn't counted.** In `if c { b }`
  the mark for the count was on a node around the name, and the hook that
  adds the count sees the name. Both are marked.

Known gaps: an owned value assigned to a variable that is a borrow (`let r
= &a; r = B(5)`) is never dropped (a leak, not a misuse); a `drop(x)` in a
branch the analysis proves is never taken doesn't make the function keep
what `x` borrows, so it is an error; and `OWN_ORACLE=1` fails to compile a
borrow or parameter used as a block's value (`unbound identifier
'__own_st_b__'`).
