# Step 22 — Must-Use Values in Own: **Finished, Never Forgotten**

> **Goal:** a type can say that its values must be finished by certain
> functions (a transaction: committed or rolled back). Own rejects a
> program that may let one go any other way.
>
> **Status: done, M0 to M3 (2026-12-25).** The bugs of §3, and more like
> them, are fixed; the spike answered §4; rule 13 is in Own.

The idea comes from Rattle (<https://github.com/anthropics/rattle>), where
types can be linear. Own's types stay as they are, dropped where their
owner lets go; only a type that asks is must-use.

---

## 0. Why

A `drop` covers a value with one sensible ending: a file closes. Some have
several, and which one is the program's decision. Today the wrong ending
is silent:

```text
type Tx = Tx(id);
fn commit(t) { println(t.id); drop(t); }

fn main() {
  let t = Tx(1);
  if ready() { commit(t); } else { println("later"); };
}                             # not ready: t is freed here, and nobody is told
```

## 1. The Rule

```text
must Tx by commit, rollback;
```

**Rule 13.** A value made by a must-use constructor is let go only by
`drop(x)`, written in one of the functions named. Wherever else Own would
drop it, the program is an error:

```text
tx.own:5:7: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)
tx.own:6:16: note: it is finished on this path only
```

- **Why `drop(x)`, and not "used up by a call":** a function that takes a
  value apart by `match` and keeps no part only *reads* it. Today `commit`
  written as `match t { Tx(id) => println(id) }` can be called twice with
  one `t`, and `t` is still dropped at the end of `main`. An explicit
  `drop` makes the parameter's mode *keep*, so a call moves the value and
  the checker's existing rules do the rest.
- **Why name the functions:** otherwise `drop(t)` anywhere silences the
  error, and the message can't say what to do instead.
- **By constructor, as `drop` is,** so a type's states can differ: with
  `type Conn = Open(fd) | Closed(why)`, `must Open by close;` asks nothing
  of a `Closed`.
- **With a `drop` too:** `drop Tx(id) { … }` still runs, at that `drop(x)`.

It's the first thing Own asks a program to declare besides `drop`. It is
opt-in, and only where the type is declared: functions that pass, hold or
return a `Tx` say nothing.

## 2. Where Own Drops a Value Today

From small programs run on 2026-12-25 with a `drop Tx` that prints. Each
row is an ending rule 13 must see:

| The value | Today |
|---|---|
| a local at its scope's end, also in a loop | dropped |
| moved on one path of an `if` or `match` | dropped by a flag |
| moved on every path | not dropped: fine |
| overwritten: `t = Tx(2)`, `b.v = Tx(2)` | the old one is dropped |
| overwritten after it moved | not dropped: fine |
| lent as a temporary: `peek(Tx(1))` | dropped after the call |
| a result thrown away: `id(Tx(1));` | dropped at once |
| passed to a function that ignores it | dropped after the call |
| inside a record, list or `Some` that is dropped, also by `drop(b)` | dropped with it |
| a part a `match` doesn't use, or names `_` | dropped |
| captured by a closure that is never called, or on one path only | dropped with the closure |
| `copy(t)` | two values, each dropped |
| in a cell | dropped with the last handle |
| in a mutex | dropped with the last handle (didn't compile: §3) |
| returned from `main` | never dropped |
| in a field that holds a number elsewhere | dropped (was never: §3) |
| in a temporary a record field is read from: `mk().w` | an error (was never dropped: MU-7) |

Taking one out of its holder (`match b { Box(v, w) => commit(v) }`,
`commit(replace(b.v, Tx(2)))`, a recursive function over a list) already
works, and moves the duty with the value.

**Errors in the first version, though a program could mean them:** a
must-use value in a cell or a mutex (its end is the last handle's, which
no one path decides), `copy` of one, and one returned from `main`.

**Not covered:** a program that stops (a division by zero, `exit`) or
never ends. Rule 13 says that no value is *forgotten*, not that `commit`
is reached.

## 3. Bugs Found While Planning (fixed in M0)

Both are older than this step, and both break `drop` itself:

- **MU-1. A value is silently never dropped** when its field holds a number
  in another value of the type: with `Box(1, 2)` and `Box(Tx(3), 2)` in one
  program, `Tx(3)` isn't dropped, so a file there is never closed. The
  glue is written only for a set of types that are all records
  (`own_drop_set_ok`). Rule 13 would inherit the hole.
- **MU-2. A mutex can't hold a type with a `drop`**, nor can `set` replace
  one in a cell: `unbound identifier '__drop_Tx'`. The glue names the
  program's `drop` as the code around it would, and there that code is
  Own's own.

## 4. Questions, and M0's Answers

1. **The syntax.** `must Tx by commit, rollback;` it is (agreed). Without
   `by`, any `drop(x)` would do: less to write, and weaker (§1).
2. **One check or many?** Own marks drops in about 15 places in the
   checker. (a) Test at each mark: the best message, but a place that is
   missed is a hole. (b) Look at the final program (`check output`, as
   Step 20's M4) for glue that drops a must-use value: nothing is missed,
   but the place is where Own wrote it. *Proposed:* (a) for messages, and
   (b) behind it, reporting whatever (a) let through.
   **Answer: (b) alone, with (a)'s places.** All the glue is written by one
   function (`own_drop_text`), which knows the node it drops. So the glue
   leaves a marker where it lets go of a must-use value, with that node's
   number, and `check output` reports the markers a must-use value reaches.
   On 32 programs that let one go wrongly and 20 that don't, it missed two
   (below) and wrongly rejected two (question 3). Reporting from
   `own_drop_text` itself caught one more, but rejected three more correct
   programs: a field's types are kept per type, so it blames a `Box(1, 2)`
   for another `Box`'s `Tx`. The marker is analyzed per call, so it
   doesn't. The time to compile didn't change measurably.
   - *Missed:* `main`'s result (no drop is written: check it by itself), and
     MU-7.
3. **Flags that are always set.** (b) may see a drop behind a flag that
   can never run. If so it needs the checker's answer for that value.
   **Answer: one case.** When an `if`'s condition is a constant the analysis
   can work out, it never reaches the other branch, so a `commit(t)` there
   isn't seen as a move and `t` gets a flag. The branch must count as one
   that ends in any state. (M1)
4. **Generic functions.** `fn discard(x) { drop(x) }` is wrong only for a
   `Tx`. The error should name the call that passes one, as rules 10 and 12
   do for calls. **Answer:** it is caught, at the `drop(x)`; naming the call
   is M2's.
5. **Which function is it in?** A `drop(x)` in a closure written inside
   `commit` counts as `commit`'s; one in a helper that `commit` calls
   doesn't. **Answer:** `check core define` marks the `drop`s in each
   function with its name, which is all the glue needs.

## 5. Target Programs

In `examples/own/`, each with a `_bad` twin:

| Program | Shows | The twin |
|---|---|---|
| `tx.own` | commit or roll back on every path | one path forgets |
| `tx_list.own` | a list of them, finished by a recursive function | the list is dropped with one inside |
| `tx_state.own` | `Open` must be closed, `Closed` needn't | an `Open` is overwritten |
| `tx_closure.own` | a closure that commits, called once | called on one path only |

## 6. Milestones

| | Work | Done when |
|---|---|---|
| **M0** (done) | Fix MU-1 and MU-2; a spike of (a) and (b) for locals, to answer §4 | both bugs have tests, and question 2 is decided |
| **M1** (done) | `must … by …`, and every row of §2 | each row is an error or accepted as listed, and the target programs behave |
| **M2** (done) | Messages: the path that forgets, the call that passes it, the holder; the LSP; OWN.md | the twins' errors read well with nothing else open |
| **M3** (done) | The test: random programs compared with what they do at run time | no accepted program forgets a value; planted bugs are caught |

M3 is what makes the rule worth trusting. The oracle (`OWN_ORACLE=1`)
already follows each value to its drop: under it, a must-use value that is
dropped outside its functions, or never, stops the program. As in Step 21,
the errors are tested the other way too: a rejected program should have an
input for which a value is really forgotten, and those that don't are
counted.

Stop after M0 if neither (a) nor (b) sees every row of §2 without
rejecting the "fine" ones.

---

## 7. Friction Log

MU-1 and MU-2 (§3) were wider than the plan said. MU-1 also covered a
string, a closure or a record of another type in the other value, and
`copy` of such a field (one value, two owners). MU-2 also covered
`get(s).f`, and a cell or mutex passed to a function or thrown away as
soon as it was made.

- **MU-3 (fixed). A field moved out through a local borrow was dropped
  twice,** with or without a `drop`: `let t = &mut b; let o = replace(t.v,
  Tx(2));` used `o` after it was freed, and so did a `lock`'s variable. The
  checker recorded the move for a parameter but not for a local. It is now
  the same for both: through `&mut` or a `lock` the field must be put back,
  through `&` it can't move, and a function that only reads or writes it is
  lent it. `let o = t.v`, `t` a shared borrow, borrows. **This rejects
  programs that were accepted,** all of them wrong; none was in the
  examples or tests.
- **MU-4 (fixed). The same for a path of two fields or more,** from an
  owner too: `keep(b.v.v)` dropped the `Tx` twice, and a borrow `&b.v.v`
  was not in conflict with a store there. Such a value now can't move out;
  `replace(b.v.v, e)` works, and lends count for `b.v`.
- **MU-5 (fixed). The oracle rejected `fn id(t) { t }`** (`unbound
  identifier '__own_st_t__'`), and never dropped a temporary whose field
  was read (`copy(&t).id`).
- **MU-6 (open, loud). The oracle says `get(s).f` never drops its copy,**
  for a type with a `drop`. The program itself drops it.
- **MU-7 (fixed in M1: an error). `mk().w`, with `w` a record, never drops the rest
  of the temporary,** silently: the read would need to move `w` out. It is
  now an error when something else in the value has a `drop` or is
  must-use, as `let b = mk(); b.w` is.
- **MU-8 (open, loud).** `Box(|x| { x + n }, 2)` never called, with a
  `Box(Tx(3), 2)` in the program: `cannot resolve the call to '?'` at code
  generation.
- **MU-9 (M1). Asking whether a value is a constant changed the program's
  analysis:** `analysis_is_constant_bool` in a check has the analysis copy a
  function for each caller, and the copies' marks disagreed (a flag set and
  never declared). A branch the analysis never reached is now told by its
  calls, none of which has a value. A dead branch with no call in it still
  counts as reached, so `if 1 > 2 { 0 } else { commit(t) }` is wrongly
  rejected.
- **MU-10 (fixed in M2). Some errors repeated:** a closure's `t` was
  reported at its function's start and at the closure, and a mutex at its
  `lock` and its variable. Each is now one error, at the closure and at the
  variable.

- **MU-11 (fixed in M3). A part a match doesn't name was never dropped** when
  its arm took another (`Box(v, _) => commit(v)`), nor what `_ => ...` left.
- **MU-12 (fixed). A value dropped by a function and again by its caller:** the
  analysis splits a function by its arguments' types, and a caller was told
  the mode of its own split. Where the body takes the parameter apart, or the
  call that keeps it is dead in a split, the splits now share the mode.
- **MU-13 (fixed). Marks left on a copy of a function:** the analysis copies one
  for a caller's constant, with the drop flags an earlier check marked. The
  copy dropped a parameter twice, or didn't compile. They are made again.
- **MU-14 (fixed). Two that didn't compile:** a task that takes a value on one
  path only, and a match on a value with a counted field.
- **MU-15 (fixed). A type lost:** in a copy analyzed a second time a value may have
  no type, so its drop was written as nothing. Drops no longer wait for that,
  and one with no type leaves `own_must_check` for the final check.
  **The cause (fixed after M3):** the copies the compiler makes of a function
  by its arguments' types kept the original's node ids, and an analysis
  records types by node id, the last node winning. So one copy lost its types,
  or got the other's: in any language, an analysis macro that waited a round
  could take a string for a number. Every node now has an id of its own
  before each analysis (`make_node_ids_unique`, `contour_clone.cc`). Before,
  the fallback caught 3 of 220 random programs; now none needs it, and it
  stays as a safety net.
- **MU-16 (fixed). `v = None` didn't drop what `v` held:** whether an assignment
  drops was asked of the new value.
- **MU-17 (fixed). `drop(a)` of a parameter's part** was "not a borrow"'s error:
  a primitive that keeps a part now counts as a call that does.
- **MU-18 (fixed). A debug check of the analysis stopped the compiler:** it took an
  empty slot of a large type set for a lost type.
- **MU-19 (fixed after M3). A recursive function copied by type** sometimes
  wasn't found (`unbound identifier 'all'`), in about 1 random program in
  130. When the compiler replaces a function by its clones it leaves the
  original out if no other statement names it, but a clone itself could: its
  recursive call may reach several clones, or be a new node its expansion
  made. The original is now put back if the finished code names it
  (`contour_clone.cc`). The 10 random programs that failed now run, and 340 new programs had
  none.
- **MU-20 (fixed after M3, in `ifa/`). The same types in different fields.**
  `Box(Tx(1), 5)` beside `Box(4, Tx(2))` was "holds both a number and an
  object". The analysis splits a type's objects by which types their creation
  points store, but not into which field, so the two looked alike. When that
  names no partition it now asks per field (`by_channel` in `fa.cc`). It was
  nearly every random program that didn't compile.
- **MU-21 (fixed after M3). A must-use value beside something else.**
  `Some(Box(3, 4))` beside a finished `Some(Tx(2))` was an error of rule 13:
  the analysis keeps objects that hold different things together unless
  something can't proceed. `must Tx` now asks for them apart
  (`analysis_separate_contents`, IFA's `ifa_demand_content_separation`), for
  the objects that may hold a `Tx` only. A program with no `must` pays
  nothing. (Objects apart by place worked too, but one program took seven
  times as long to compile.)
- **MU-22 (fixed after M3). The analysis stopped on an assertion**
  (`unique_AVar(...): es`, `fa.cc`) in 1 random program of 850 (seed 72,
  program 32). Not Own's: four local functions `a`→`b`→`c`→`d` in one that
  also calls `d` were enough, in any language. It is FO-21 one level down. IFA
  gives a function's name the depth of the first closure that uses it, and
  langwb's closures have no depth yet when IFA sorts owners first, so each
  link of the chain went one deeper and the owner looked `d` up past the end
  of its display. *Fixed* (general, `assign_nesting_depths` in `bridge.cc`): a
  local function's name is global, which nearly all were already by accident;
  langwb closure-converts, so the owner's contour is never needed to find one.
  (Real depths also worked, but made 1 or 2 needless copies of a function in 4
  of 50 example programs.)

- **MU-23 (fixed after M3). A captured variable forgot when it was empty.**
  `let v = None; if c { v = Some(Tx(1)); }` was rejected ("overwritten while it
  may hold a Tx") when a closure used `v` later, and so was a `match` of it on
  one path. A variable both assigned and captured was kept in a box, and the
  analysis knows of a box only all it ever holds. *Fixed* (general,
  `ResolutionInfo` in `bridge.cc`): a closure copies what it captures, so a box
  is needed only if a closure assigns the variable, or it may be assigned after
  one captured it (a loop's next turn, and a block's definitions being made
  before its statements, count). `tests/closure_random.py` checks it, with
  random programs against an interpreter in which every variable is shared.
  Still rejected: a variable the closure itself assigns.
- **MU-24 (fixed after M3). An operand was read too late.** `x + { x = 3; x }`
  with `x` 1 gave 6, not 4, in any language: an operand that is a variable was
  read with the last one. A box hid it, so MU-23 would have shown it more
  often. *Fixed:* an operand a later one assigns is copied when it is read.
- **MU-25 (fixed after M3, `ifa/`). An inlined function ran backwards.** IFA's
  inliner for a function of several primitive calls read its nodes from the
  exit back, so `{ println(1); println(2); 6 }`, called once with its result
  unused, printed 2 first; calls that need each other's results failed its
  checks and were never inlined. *Fixed* (`match_prim_chain`,
  `ifa/optimize/inline.cc`): the order is the control flow's. pyc's copy of
  `ifa/` has the same bug.
- **MU-26 (fixed 2026-12-26). A closure freed twice.** A call that uses its
  closure up frees it (`own_once_free`); one that keeps nothing is freed
  where its variable ends. A function is checked whole, then again in a copy
  per contour, and a copy where the closure keeps nothing had both: its call
  still had the mark of the whole. The mark is now cleared. The same when the
  closure is passed to a function that uses up some of what it is given: that
  function frees it, and the caller now doesn't. With the collector, a second
  free sometimes crashed a later allocation (1-2% of runs of one test).
  `LANGWB_ALLOC_STATS=1` now reports `alloc error   freed_twice=N`.
- **MU-27 (fixed 2026-12-26, `ifa/codegen/jit.cc`). Wrong answers after a
  collection, in every language, when langwb runs a program itself.** The
  collector scans a built program's globals, but not the JIT's, so a value
  only a global held (a constructor with no fields, `Red`) was collected and
  its memory reused. The JIT now registers its writable data as roots.
- **MU-28 (fixed 2026-12-26). A closure dropped far from where it is made.**
  The drop of a closure that wasn't called dropped its captures by name, as
  if it were in the scope that made them. In a function it is passed to, or
  returned to, `v` was unbound (an error for a valid program), or another
  variable: that one was dropped, silently, and read after. It now has the
  glue closures in fields have, which reads the captures from the closure.
  Rule 13 missed values forgotten so. `tests/own_must_random.py` now passes
  closures on, too, and finds all three with the old code.
- **MU-29 (fixed 2026-12-26). A closure that only reads a `None` was a
  borrow.** It was rejected ("needs an owned value, not a borrow") by a
  function that calls it on one path and has `drop(k)` on the other, and
  couldn't be returned or stored. One that also kept a value, called on one
  path only, lost that value's drop on the other, with no error. A variant
  with no fields is one object nobody owns or frees, so reading one is no
  longer a borrow (`own_fieldless`). Such a closure is still freed at its
  variable's end when it is only called, or lent (`own_only_lent`).
  A closure that reads a string, or a value with fields, is still a borrow,
  and can't be dropped by a function it is passed to.
- **MU-30 (fixed 2026-12-26). A closure that keeps one value and borrows
  another** was only a borrow. Bound to a variable and called on one path
  only, it didn't drop what it kept on the other, with no error, and rule 13
  missed it: `let g = || { println(z.id); commit(v); 0 }; if c { g() }`. And
  `let h = g; h(); g()` was accepted, and crashed: `let h = g` didn't move
  `g`. Such a variable is now both (`own_kc`, `own_borrows_and_owns`): it
  has its borrows (rules 3 and 4), moves into `h` (which borrows the same
  places), and drops what it keeps at its end. `drop(g)` is allowed. Calling
  one through a borrow of it (`let r = &g; let q = r; q()`) is an error.
  Only a plain `let` can move one: `h = g`, or `let h = if c { g } else ..`,
  is an error, as Own wouldn't know what `h` borrows. (Some of these were
  accepted, when what the closure keeps has no `drop`.) It still can't be
  passed to a function that uses it up. The random tester makes such
  closures now, and gives closures a second name.
- **MU-31 (fixed 2026-12-26). A borrow nothing uses didn't compile under the
  oracle** ("codegen: cannot resolve the call to '?'"): `let r = &v`, `v` any
  value, with `r` unused, used only in a closure, or only in code nothing
  reaches. The oracle gives a borrow a flag, a closure its uses call, and
  frees the flag where the borrow ends; with no call it had no target. It is
  now called once there too (`own_mv_borrow_vars`).
- **MU-32 (fixed 2026-12-26). A branch taken for one nothing reaches.** The
  move of `o` on one path only was missed, by rule 13 and by the drops
  (`o`'s `drop` didn't run, with no error), when the other branch's only
  calls were in an inner `if`, or a loop, that isn't entered:
  `if c > 0 { ..finish o.. } else { if c > 0 { println(1); 0 } else { 0 }; 0 }`.
  A branch in which no call is reached is one the analysis never reached
  (`own_unreached`), and that counted those. Now a call an inner branch or a
  loop makes says nothing when it isn't reached, unless both branches' aren't.
  It shows where the analysis splits the function by its condition.
- **MU-33 (fixed 2026-12-26). A closure given a second name and called on one
  path was rejected** ("used up on this path but not on the other") when what
  it keeps has no `drop`: `let h = g; if c { h() }`. `h` got a drop flag only
  if its drop would do something; it now gets one as `g` does. (One that is
  also assigned again still needs `drop(h)` on the other path.)
- **MU-34 (mostly fixed 2026-12-27). A program could take a minute to compile
  under the oracle** (one of `tests/own_must_random.py`'s, `--only closure
  --seed 413`, program 1; minutes on a busy machine). The analysis was 7 s
  of it; the collector was most of the rest, for two reasons. Every parse
  node had a finalizer, and the collector runs a full collection when its
  table of them fills: the nodes' strings are now interned, as syntax nodes'
  are, and they need none (`parse/str.h`). And it grows a full heap by at
  most 8 MB, so it ran again at once: `grow_tight_heap` grows it by half.
  60 s is now 21 s (39 to 18 with the caches warm), for 1.5 GB of memory
  rather than 0.85; `dag.own` takes 21% less and no more memory.
  What is left (14 s) isn't the collector's: expanding nested macros copies
  the tree under each one (6.5 GB in all).
- **MU-35 (fixed 2026-12-27). A closure that keeps only plain values wasn't
  freed when it was dropped**, by any name: `let g = || { drop(v); 0 }; if c
  { g() }` with `v` a `Box(1, 2)` left the closure and `v` to the collector
  on the other path. Only a closure with a `drop` somewhere in it counted as
  owned (`own_owned`) and as needing glue (`own_set_needs_free`); now one that
  keeps anything Own frees does. So a field that holds one can't be moved out
  and left (`let f = c.f; f()`), as a field that holds a record can't: take
  `c` apart with `match`. (One that keeps only numbers is still the
  collector's: it isn't owned, so it may have other holders.)
- **MU-36 (fixed 2026-12-27). A closure that outlived a shared value read
  freed memory**, and gave wrong results. `fn mk(i) { let v = Bx(i); let g =
  || { println(v.id); drop(v); 0 }; println(v.id); g }`: `v` is used again
  after the closure keeps it, so rule 8 shares it, but its count for the
  closure was taken in the closure's body, when it ran, after `mk` had
  dropped `v`. The count is now taken where the closure is made (a new `hook
  analysis_lambda`), and let go of by the call that uses it up or by its
  drop. `own_must_random.py` couldn't find it (a value with a `drop` is never
  shared); `tests/own_share_random.py` does: of its first 60 programs, 34
  gave a wrong result or crashed before with freed memory overwritten, none
  after. It also found glue for several closures that called a function it
  hadn't declared (`own_dclosure_each`).
- **MU-37 (fixed 2026-12-27, general). A program that passed a closure nothing
  calls could fail to compile**: "cannot resolve the call to '?'". IFA drops
  such a closure from its variable, which may still be passed around, and code
  generation took the untyped result for a call with no target. It is now
  given an empty value (`codegen_makes_unused_closure`, in `ifa/`). And a
  closure tested by `closure_is`, or handed to a C primitive (`own_rt_free`),
  now counts as used, as one whose capture is read did: MU-35's glue does
  both to a closure nothing calls.
- **MU-38 (fixed 2026-12-27). A value moved by both branches of an `if` was
  said to be forgotten by one**: `let w = if d > 0 { v } else { commit(v);
  Tx(9) }`. The analysis may copy a function for one caller; in the copy for
  `f(0)` nothing reaches the first branch, so its `v` has no type, and wasn't
  taken for a move. A branch isn't a path when no call in it is reached
  (MU-9, MU-32), and this one has no call; now one whose value is the variable
  itself, with no type, isn't either (`own_unreached_value`).
- **The tester's false errors, sorted.** `own_must_random.py` counts apart one
  that is accepted once the branches that can't run are cut (`if c1 > 0 { if
  c1 > 0 { .. } else { this } }`): the rule doesn't try to see them.
- **Loops, sorted too (after Step 24).** About one program in a hundred was
  still counted `false`: a loop finished a value and left `None`, and the
  variable was dropped after it. The error is right, as the rule never
  assumes that a loop runs. The tester now writes such a loop out as its two
  turns, and counts it apart if that is accepted.

**M3's result** (before MU-19 to MU-21 were fixed; after them, below).
`tests/own_must_random.py` writes random functions that make,
move, hold and finish values, and doesn't judge them itself: each value
prints when made and when finished, and the program is run without its `must`
line for every combination of its conditions. That is compared with the
rule's errors. It found MU-11 to MU-19; all but MU-19 (in the cloning) were in Own's drops or
the analysis, and most would lose or free twice an ordinary value with a
`drop`. After the last fix, 510 programs: none accepted that forgets a value
or that the oracle stops; 203 rightly rejected; 266 rightly accepted; 19
rejected with no run that forgets (7% of the good ones: mostly one `Box` type
nested several ways, whose contents the analysis merges); 22 not compiled for
other reasons, mostly a number and a record in one place. Each kind of loss
silenced in the rule on purpose is caught. The suite runs 16 programs.

With MU-19 to MU-21 fixed, 510 programs (seeds 52, 61, 62): all compiled,
none accepted that forgets a value, 279 rightly accepted, 230 rightly
rejected, and 1 rejected with no run that forgets: its `drop` is in a branch
no run reaches (the `else` of an `if c > 0` inside another `if c > 0`).
pyc, which shares `ifa/`, passes the same 685 end-to-end tests with MU-20's
change; it moved the C emitted for 2 of its programs, both still right.

With MU-23 fixed too, 2 of the 7 false errors kept from seeds 71 to 83 are
gone. The other 5 are right by the rule's lights: four have code that would
forget a value on a path that can't happen (`if c { .. } else { if c { drop(v) } }`,
which the rule doesn't try to see), and one copies a `Tx`, which the runs
don't count as making one.

**M2's result.** An error says how the value would be lost: at its scope's
end, overwritten, thrown away, dropped after a call that only read it, in a
value that holds it, in a part a `match` doesn't take, in a closure that may
not be called, in a cell or a mutex, by a `drop` elsewhere. Notes give each
move of a value that only some paths move, and a call that passes a function
the value it doesn't finish. The path that forgets is not itself pointed at,
only the moves on the others. The editor shows the same errors and notes.

**M1's result.** 82 small programs, 47 of them wrong: each is accepted or
rejected as §2 lists, and the 35 accepted run alike under the oracle, which
now follows a must-use value even when its type has no `drop`.
