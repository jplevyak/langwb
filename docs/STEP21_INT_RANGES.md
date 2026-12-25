# Step 21 — Integer Ranges: **Division Checked Before It Runs**

> **Goal:** a language can ask what range an integer is in, narrowed by the
> branches around it, and reject a division whose divisor is always zero,
> or, if it chooses, one it can't show is not zero.
>
> **Status: done, M0 to M3 (2026-12-25).** A `.lang` can ask for ranges
> (`analysis_int_zero` and others), Own and MLite reject a divisor that is
> always zero, and hover shows ranges. Overflow was measured and is not
> reported (FR-20). §7 has the findings.

The idea comes from Rattle (<https://github.com/anthropics/rattle>), where
`a / b` is an obligation to prove, not a run-time check. langwb has no
prover and doesn't want one: what whole-program analysis can show is shown,
and the rest keeps its run-time check.

---

## 0. Why

As of 2026-12-25, in every language here:

| Program | Now |
|---|---|
| `fn div(a, b) { a / b }`, called `div(7, 0)` | stops at run time: `integer division by zero` |
| `if n == 0 { 0 } else { s / n }` | safe, and nothing can say so |
| `9223372036854775807 + 1` | wraps, silently |

A check can see a divisor only when it is one constant in a contour
(`analysis_is_constant_int64`; `safe_div` in the tutorial). A probe:

```text
def f = fn(n) => if n == 0 then g(n) else g(n);
f(0) + f(5)
```

In the contour joined over both calls `n` is "not constant" in both
branches, though it is 0 in the first and never 0 in the second. Splitting
the function finds 0 and 5, at the cost of an analysis per split, and only
for constants.

---

## 1. What Exists

- **Branches already rename variables.** IFA's SSU form has a `phy` at each
  split, giving each branch its own `Var`
  ([CFG_SSU.md](../ifa/CFG_SSU.md) §4), and a `phi` at each merge. A range
  narrowed by a condition belongs to the branch's `Var`, so the pass needs
  no flow-sensitive state.
- **Contours.** An `AVar` is a variable in one contour, and record fields
  are kept per object group.
- **Passes after IFA** in `bridge.cc` (`compute_unwritten`, the effects)
  walk every contour to a fixed point without touching IFA. This would be
  another.
- **The run-time check** on division, in the LLVM backend, stays.

---

## 2. The Design

**A pass after IFA**, not a part of its lattice: IFA decides types and
splits as before, and other users of `ifa/` see no change.

**A value** is an interval `[lo, hi]` of `int64` and a flag, "not zero".
The flag is needed because `n != 0` alone excludes a point in the middle,
which no interval says. Empty means the code isn't reached.

**Transfer:**

- constants, `+ - *`, negation, `/`, `%`, computed without overflow; a
  result that may leave `int64` is the full range, since it wraps;
- `phi` joins; `phy` narrows by the branch's condition when it compares a
  variable with a constant, or with another variable's range (`==`, `!=`,
  `<`, `<=`, `>`, `>=`);
- a parameter joins its arguments over the contour's call edges, a call's
  value is its targets' results, a field joins its group's stores;
- anything else (C calls, unknown primitives) is the full range.

**Convergence.** Ranges can grow forever (`i = i + 1`), so after a few
visits a variable's growing bound is widened: to the nearest constant the
program compares with, then to the end of `int64`. A single narrowing
sweep follows. The bound on visits makes the pass finish whatever the
program.

**The query:** three answers, not two.

| Name | Meaning |
|---|---|
| `analysis_int_minimum(e)`, `analysis_int_maximum(e)` | `e`'s range, joined over contours |
| `analysis_int_zero(e)` | 0: never zero (proved); 1: always zero (refuted); 2: may be |

**Policy is the language's.** The workbench reports; a `check core binop`
decides:

- *always zero:* an error;
- *may be zero:* nothing (the run-time check is there), or a warning, or an
  error in a strict language.

For Own the proposal is an error for the first and silence for the second.
Asking for a guard at every unproved division would be a declaration in
disguise, and Own has none.

---

## 3. Not Covered

- **Indexing.** Rattle's other main obligation has nothing to attach to:
  no language here has arrays, and lists have no index. It also needs a
  relation between two values (`i < length(a)`), which intervals don't
  hold. It waits for arrays.
- **Overflow.** Ranges could prove `a + b` stays in `int64`, but most sums
  of inputs can't be shown to, so reports would be mostly noise. M3
  measures it before anyone decides.
- **Relations between variables**, `x * x >= 0` with wrapping, and
  anything needing a prover.
- **Floats:** division by zero is `inf`, and defined.

---

## 4. Open Questions (before M0; answers in §7)

1. **Do the conditions survive?** To narrow at a `phy` the pass must find
   the comparison the branch tests, through `and`/`or`/`not` (which lower
   to nested `if`s) and Own's `match`.
2. **Assigned variables that closures capture.** They are boxed by code
   generation; if they aren't renamed like others in SSU, they get the full
   range.
3. **Joined contours.** An error must hold for a real call. "Always zero"
   in some contours only is an error with a note at the call (as `via`
   does for effects); when a contour joins 0 and 5 it is "may be".
4. **Unreached code.** A division in a branch whose range is empty must
   not be reported.
5. **Cost.** The target is under 5 ms on the largest example, as the mode
   pass; widening's visit count is the knob.

---

## 5. Target Programs

In `examples/own/`, with `_bad` twins, and one each for MLite:

| Program | Shows | Expected |
|---|---|---|
| `average.own` | `if n == 0 { 0 } else { s / n }` | runs; `n` is proved non-zero |
| `average_bad.own` | the branches swapped | error: always zero, noting the test |
| `div_call_bad.own` | `div(7, 0)`, with `div(7, 2)` elsewhere | error at the division, note at the call |
| `div_loop.own` | `10 / (i + 1)` with `i` counting up from 0 | runs; proved if widening keeps `i >= 0` |
| `div_input.own` | a divisor from a cell | runs; "may be", no report |

`div_loop` is the hard one: `i + 1` may wrap unless the loop's own test
bounds `i`, which is what widening to the program's constants is for.

---

## 6. Milestones

| | Work | Done when |
|---|---|---|
| **M0** | A spike: the pass for constants, arithmetic, `phi` and `phy`, one function at a time; questions 1, 2 and 5 | ranges printed for the target programs, and the cost known |
| **M1** | Calls, results and fields; widening | every example converges within the bound; ranges checked against values seen at run time |
| **M2** | The queries, the check in Own and MLite, hover | the `_bad` twins are rejected, and no existing example is |
| **M3** | Measure overflow: how many `+ - *` in the examples are proved | a decision, written here |

M1's check matters most: a range that is too small is a wrong proof. Under
an environment variable each integer the pass gave a range is tested as
the program runs, as Own's oracle tests its drops.

If M0 finds that conditions can't be recovered at a `phy`, stop: without
narrowing the pass proves little that constants don't.

---

## 7. Friction Log

### M0: the spike (2026-12-25)

`debug_ranges` in `bridge.cc`, about 400 lines, after IFA and with no
change to it. Parameters, fields and results are the full range unless IFA
knows them as constants.

| Program | The divisor | |
|---|---|---|
| `average` | any but 0 (M1: `[1, 4]`) | proved |
| `average_bad` | `[0, 0]` | always zero |
| `div_loop` | `[1, 5]` | proved |
| `div_input` | full | may be zero |
| `div_call_bad` | full | may be zero, until M1 (FR-3) |

- **FR-1. Conditions survive** (question 1). Comparisons, `not`, `and`,
  `or`, a `match` on integers and nested `if`s all narrow. `and` and `or`
  merge their result before the branch tests it, so the pass goes back
  through the merge, taking the ways in that can give the outcome with the
  branches passed on each. `if a > 1 or n != 0` rightly proves nothing.
- **FR-2. Captured variables** (question 2). One that is never assigned
  narrows inside the closure. One that is assigned is boxed and gets the
  full range: safe, and imprecise.
- **FR-3. §5 and question 3 disagreed.** `div_call_bad` is meant to be an
  error, but `div(7, 2)` and `div(7, 0)` share a contour, where the divisor
  is 2 or 0: "may be zero". M1 runs the pass on a callee once per call with
  that call's arguments, so an error can name the call.
- **FR-4. Widening to the program's constants** (each, and one either
  side) is enough for `div_loop`: the test `i < 5` bounds `i`, so `i + 1`
  can't wrap.
- **FR-5. Unreached code** (question 4) is told apart: an edge whose
  condition can't hold isn't taken.
- **FR-6. Cost** (question 5): at most 3.4 ms on the 64 example programs,
  and 18 rounds.
- **FR-7. The ranges held.** 120 random programs (nested branches, loops,
  assignments, `and`/`or`/`not`) printed 5194 values next to a division by
  each: none was outside its range, and 2324 had a bounded one. The values
  are small, so wrapping is not tested, nor calls. M1's run-time check
  replaces this.
- **FR-8. Overflow, a first count** (for M3): 256 of the 394 `+ - *` in the
  examples can't wrap, constants included.

### M1: calls, results and fields (2026-12-25)

Ranges flow through call edges, results and record fields to a fixed
point; only contours whose inputs changed are computed again. A parameter
of a function C may call, and a field of an object not made by a
constructor or a record literal, have the full range.

- **FR-9. The test found what reading didn't.** `LANGWB_CHECK_RANGES=1`
  writes a probe at each operand, result and argument, which stops the
  program at a value outside its range. The examples hit two bugs at once,
  both in functions IFA had copied: their call edges, and the ways into
  their merges, are still named by the original's nodes. Either made live
  code look unreached, and would have been a wrong "proved". The second was
  in M0 too, whose random programs had no copied functions.
- **FR-10. The test can fail.** Five bugs planted in a copy of the pass (a
  lost widening, field store or call, `<=` off by one, wrapping ignored)
  were caught by 7 to 192 of 200 random programs each. Unplanted, 1000
  random programs (calls, recursion, records, assigned captures, large
  numbers) and the 91 examples print the same with probes, and none stops.
- **FR-11. An error for one call** (FR-3): where a divisor may be zero, the
  function is computed again as each call gives its arguments, one call
  deep. `div_call_bad` is "always zero in the call at 6:10".
- **FR-12. Fields don't follow the order of the code:** `p.x = p.x + 1`
  gives `p.x` no upper bound, as every store counts at every read. An
  assigned variable that a closure captures is such a field.
- **FR-13. Cost:** about 5 ms on the largest examples (`tree`, `persist`),
  of a 0.5 to 1 s compile. M2 should run it only when a check asks.
- **FR-14. `x = x` crashed the compiler** (an assertion, older than this
  step), found by the random programs. Fixed.

### M2: the queries and the checks (2026-12-25)

`analysis_int_minimum`, `_maximum` and `_zero`, and `analysis_int_zero_call`
(the call FR-3's error names). A `check core binop '/'` of a few lines in Own
and in MLite reports; the ranges are computed only for a language whose
compile-time code names one of these.

- **FR-15. A range belongs to a use, not a name.** `n` has another range in
  each branch, and a name's node leads only to its symbol. Ranges are given
  to the nodes of operands, arguments and results: where the run-time check
  tests them.
- **FR-16. A joined result rejected correct programs.** In
  `if pos(b) { a / b }`, `pos` returned what it returns to all its callers,
  so `div(7, 0)` seemed to reach the division. An error now needs a call
  that reaches it, with the calls inside taken in that call too (three deep,
  with a bound on the work), and `bool` arguments and results have ranges.
- **FR-17. Errors compared with what programs do.** Random programs with
  unknown inputs, flags and predicate functions were checked, and a copy of
  each logged every division it ran. Of 1259 errors in 650 programs,
  none named a divisor that was ever not zero. A few divisions never ran:
  reaching them needs a relation between two variables (`u * 2 > 2` and
  `u - 1 == 0`), which intervals don't hold.
- **FR-18. `int64` did not always wrap.** The code generator told LLVM that
  signed arithmetic can't overflow, as in C, so `r.x + 1` could print
  anything after an overflow. Older than this step; the random programs
  found it. langwb now sets `fint_wraps`; other users of `ifa/` don't.
- **FR-19. Cost:** nothing measurable on the Own examples (1.7 to 2.2 s
  each on a busy machine), about 13 ms of 0.29 s on `expr_eval.mlite`. At
  first it was 45, and every MLite program with any operator was analyzed
  once more, only to be checked for divisions. A check now names its
  operators (`check core binop '/' '%'`), and a program without them skips
  that analysis as before.
- The error doesn't note the test that made the divisor zero, as §5
  planned: the range pass doesn't keep which test narrowed a value.

### M3: overflow, measured (2026-12-25)

`LANGWB_DEBUG_RANGES=3` lists every `+ - *` and whether it may wrap.

- **FR-20. Decision: overflow is not reported.** The examples have 225
  `+ - *`, counted once each where they are written (FR-8 counted one per
  contour, with constants, which flattered the pass):

  | | |
  |---|---|
  | both operands constant, and fits | 80 |
  | shown to fit | 18 |
  | shown to fit in some contours only | 2 |
  | may wrap | 125 |
  | always wraps | 0 |

  Of the 145 that aren't constant, 12% are shown to fit. Nearly all the
  others have an operand of any size: an input, a cell, a sum built up by a
  loop or by recursion. A warning would be on most sums and would name no
  mistake, and an error for "always wraps" would have found nothing. Better
  ranges wouldn't change this, as the bound isn't in the program: it needs a
  contract (`requires n < 1000`; the roadmap's *Lightweight contracts*).
- **FR-21. Wrapping costs nothing measurable** (FR-18). Four compiled
  programs (calls, two loops, allocation) ran as fast as with LLVM told that
  sums can't overflow, within noise, so there's no reason to give the hint
  back to the sums that are shown to fit.
