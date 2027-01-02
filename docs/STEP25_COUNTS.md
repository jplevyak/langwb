# Step 25 (plan): One Rule for Counting Closures in Own

Status: a plan and a prototype (`tests/own_count_proto.py`), 2027-01-01. Nothing in `own.lang` has changed.

## Why

Own frees closures by deciding, place by place, who may free one (Step 24 §15, C0 to C10, and FV-46 to FV-106). Where
no rule fits, it leaves the closure alone: a leak. Each fix has added a shape, and the random testers keep finding
others: about 1 program in 10 still leaks with `--plain`. The helpers that do this are about 1,300 of the 8,600 lines
of helpers in `own.lang` (by their names, so roughly).

Two questions are mixed there:

- **How** a closure is freed: which one is it, and what does it hold? (`closure_is` chains, `own_clo_let_go`.)
- **When**: who has a count, and who lets go? (`own_only_lent`, `own_up_mix`, `own_turns_free`, ...)

A drop function in each closure answers only the first. FV-105 and FV-106, and most of the leaks before them, were the
second. So a drop function alone would not have prevented them.

## The rule

For a closure that owns nothing (one that keeps a value with a `drop` moves, as today, FO-40):

1. An expression gives its value with one count. A new closure has it already; a variable or a field read takes one.
2. A variable, a field, a cell and a capture each own one count, and let go of it at their end, or when given another.
3. A parameter is lent: the caller keeps its count until the call returns. A function's result has one.
4. Each closure has a drop function, which lets go of what it captured.

No place asks whether the closure is safe to free. To be faster, a count may be left out, and only for a reason that is
local: if the analysis gives up there, the count is taken, and the program is slower, not wrong and not leaking.
Today it is the other way round.

Left out in the prototype (`--lend`), each by reading the program's text only:

- a variable that nothing assigns is lent as it is, to a call or a `match`;
- so is a field, of such a variable, that no assignment in the program names, and a part a `match` names.

Own's checker knows more (rule 4: nothing changes what is borrowed), so it can leave out more.

## What the prototype shows

It translates Own to the core language by that rule, with no analysis. It doesn't handle tasks, locks, `try`, `replace`,
`drop` declarations, or a local function that calls itself. Records are counted too there; Own moves them, and would still.

**Leaks and answers.** Each program's output was compared with `tests/own_model.py`, with freed memory overwritten:

| Programs | Translated | Right, and nothing leaked | Otherwise |
|---|---|---|---|
| random (`own_stored_random.py`, all modes) | 637 of 680 | 635 | 2 not built (below) |
| the suite's leak table, `s24_leak_*` | 199 of 266 | 198 | `cyc` leaks: a true cycle |

Own leaks in 8 of the 171 random programs that were also built with it. None was wrong, crashed, or freed twice.

**Speed,** built with no collector, against Own today (best of 3):

| Program | By the rule alone | With `--lend` |
|---|---|---|
| call one closure in a loop | 1.00 | 1.01 |
| pass one down through calls | 0.99 | 1.00 |
| make two and a third that holds them, call, free | 1.15 | 1.15 |
| swap two variables | 1.08 | 1.08 |
| call one kept in a record | 4.32 | 0.94 |
| walk a list of 20 | 9.94 | 1.01 |
| build a list of 20, walk it twice, free it | 1.91 | 1.37 |

So the elisions are needed, and two simple ones are nearly enough. (In the last, records are counted too.)

## What stands in the way

- **`object_set_drop_fn` is unsafe with the collector (a bug on main).** The function is kept in a table by the closure's
  address, which the collector doesn't know of. A closure it takes back leaves its entry, and the next object there
  has its drop function: 44 of 1,000 closures that had none ran another's in a test that loses 3,000,000. Own runs with the
  collector by default, and a cycle is never let go of, so this happens there. Nothing uses the primitive yet.
  Better than a table by address: **by the closure's first word**, which says which function, with which captures, it is of
  (FV-78's tokens). Then it is set once for each kind, costs no memory for each closure, and can't be stale.
- **Three programs in 500 aren't built** (two without `--lend`): "illegal call argument" where a drop function calls one that
  is for every type, and "does not decide which of its two versions" (FV-95's kind). In Own each drop function would be
  written for its lambda's own captures, which may avoid the first. To be seen in M0.
- **Boxes.** The prototype makes them itself. In Own, code generation does, and `variable_box` reaches one.
- **Cycles** leak, as today. With the collector they are taken back.
- **A closure nothing calls** has no types for its captures. Its drop function makes the analysis see them; not tried
  apart.

## Milestones

Each ends with the full suite, the random testers, the leak table, the table above and the compile time of
`drop_flags.own` (no more than 5% slower). `OWN_COUNT=1` turns the rule on until M4, so main stays as it is.

- **M0: the drop function, by kind.** Replace the table by address; the test above becomes a test that must print no 777. Find
  why the three programs aren't built. If that needs much in `ifa`, stop and decide again.
- **M1: the rule** for variables, branches, calls, results and captures (boxes too), with the first elision. Closures in
  fields are left to the code of today, which already takes a count for a field.
- **M2: fields, lists, cells and `match`,** with the second elision, from what the checker knows.
- **M3: tasks, locks, `try`, `replace`, local functions.** What the prototype doesn't cover: the riskiest part.
- **M4: on by default,** if it leaks no more than today in any test, and is at most 10% slower on `examples/own/bench` and
  1.2 on the table above. Then the old code goes, which is the gain. If it can't go, the step has failed, and the switch goes.

## To decide

1. Whether to do it. The other way is to go on with leaks one shape at a time: each is small, but there is no end in sight.
   **Recommended:** M0 and M1, then look at the numbers.
2. Whether counts may cost up to 20% in programs that mostly build and free closures. **Recommended:** yes; code that only
   calls them costs nothing more.
