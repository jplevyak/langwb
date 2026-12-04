# Step 14 — Analysis Attributes and Meta-ABI Gaps

> **Goal:** give a language's compile-time code (analysis macros, checks,
> transfers, `for_syntax` helpers) what IFA knows but does not yet expose,
> and remove the costs MLite and Calc paid to write that code. Step 14 has
> no dogfood language of its own: MLite (Step 11) and Calc (Step 16) are
> its test programs, and each change must make one of them shorter, more
> precise, or able to do something it could not.
>
> **Status: M5 done (2026-12-03).** The spikes are answered (§4.1):
> call targets, liveness and purity are built; execution frequency is
> dropped; checks per contour work with a cost to narrow. M1 (building
> syntax), M2 (bool constants, `bool` and `void` in signatures), M3
> (checks per contour), M4 (call targets, liveness) and M5 (purity) are
> done (§5.1–§5.5). §1 lists the
> evidence, §2 what IFA already computes, §3 the work items, §5 the
> milestones.

---

## 0. Why now

SKETCH.md's goal 5 is *analysis-driven metaprogramming*: "attributes
produced by IFA (types, constants, call targets, contours, liveness,
purity, execution frequency) can control compile-time metaprogramming".
Steps 4–16 delivered types, constants, fields and contours. The other four
attributes are still missing, and three of them are already computed.

Two languages have now been written against the Meta-ABI, and both
recorded the same costs: templates assembled with one `syntax_replace` per
hole, variable-length syntax walked by hand-written recursion, and
`for_syntax` helpers that cannot call each other. These are small each,
and they are most of the boilerplate in `mlite.lang` and `calc.lang`.

## 1. Evidence

| # | What | Seen in | Today's workaround | Tag |
|---|---|---|---|---|
| E1 | A template with several holes takes one `syntax_replace` per hole | MLite FL-8.4 (`case` arms); Calc `splice2`, `qrec` (4 nested), `bind2` (3 nested) | nested calls, a helper per arity | organic |
| E2 | No list of syntax handles: the arms of a `('\|' arm)*` repeater are walked by a hand-written fold | MLite F5, FL-8.3 (`case_fold`, right-recursive `pat_vars` added to the grammar only for this) | a recursive helper per shape | organic |
| E3 | `for_syntax` helpers see only earlier helpers, so two cannot call each other | MLite FL-8.5 (avoided by ordering); Calc FC-39 (`field_value` fused into one function) | fuse the helpers | organic |
| E4 | No `bool` constant query: `check call assert` cannot see that `assert(2 < 1, …)` fails | MLite F6, §4.4 notes | the check is syntactic (`false` literal only); the program fails at run time | organic |
| E5 | No `void` C function: `exit` is declared with an `int64` result | MLite F6 (`prim exit_with`); Calc FC-5 (no `bool` in signatures) | declare a false result type | organic |
| E6 | A check sees contours merged: `safe_div` misses `h(0) + h(5)` | MLite §4.4, test `mlite_m4_safe_div_shared_contour_missed` | none (a miss, recorded as such) | organic |
| E7 | Call targets: a macro cannot ask which function a call reaches | SKETCH goal 5; Calc W5 worked around it at Tier 3 (FC-40); `syntax_identifier_kind` (W14) answers only "bound or not" | Tier-3 call-site cloning; name lookups | coverage |
| E8 | Liveness: a macro or check cannot ask whether a value is used | SKETCH goal 5 | none | coverage |
| E9 | Execution frequency: a macro cannot ask whether code is hot | SKETCH goal 5; Calc unrolls `sum` and `^` by size alone | size thresholds | coverage |
| E10 | Purity: a macro cannot ask whether a call has effects | SKETCH goal 5 | none | coverage |

*Organic*: a dogfood language hit it. *Coverage*: the design promises it,
and no language has needed it yet; each such item must come with a use in
MLite or Calc that is better for it (§5), or it waits.

Checked while writing this plan: Calc's FC-2 (a folded constant passed to
a function was rejected, `g(isq(3))`) no longer reproduces; `bool`
predicates (FL-8.1) were done in Step 15 M1.

## 2. What IFA already has

| Attribute | In IFA | Reaches the workbench |
|---|---|---|
| Call targets | the call graph; per call site, the `Fun`s it reaches | only a count (`AnalysisAttrs::call_target_count`), used by contour cloning; not in the Meta-ABI |
| Liveness | `mark_live_code` (`ifa/optimize/dead.cc`), run by `ifa_analyze`: `AVar::live`, `PNode::live` | no |
| Execution frequency | `frequency_estimation` (`ifa/optimize/inline.cc`), run by `ifa_analyze`: `PNode::execution_frequency`, `Fun::execution_frequency`, from loop nesting | no |
| Purity | not computed. Ingredients: `PrimitiveHandler::is_functional`, IFA's escape analysis (`ifa/analysis/escape.cc`), and writes (`set` / field stores) on objects that escape | no |
| Constants | per abstract value | `int64` and `float64` only; a `bool` constant (`2 < 1` folded) cannot be queried |
| Contours | per function | yes (`analysis_contour_*`), and the analysis stage splits on demand |

So E7–E9 are plumbing plus a design for what to expose; E10 is a new
analysis.

## 3. Work items

### A. Analysis attributes

**A1. Call targets** (E7). `analysis_call_target_count(call)` and
`analysis_call_target_is(call, f)` (does the call reach the function the
identifier `f` names?), per contour like the other `analysis_*` queries.
Use: an analysis macro that turns a call of a known single function into a
direct call or inlines it. Candidate use in Calc: `newton(f, df, x0)` with
`f x` a call of a parameter, specialized per caller once the target is
known (today contour cloning does this implicitly; the query makes it a
decision the language can see and explain).

**A2. Liveness** (E8). `analysis_is_live(e)`: whether the value of `e` can
reach an output (a primitive with effects, the program's result). Use: a
check that warns when a value that must be consumed is dropped. Candidate
in MLite: a `Result` computed and ignored (`expr_eval.mlite`'s `Err`
plumbing), reported in MLite's terms.

**A3. Execution frequency** (E9). **Dropped by S2.** `analysis_frequency(e)`: IFA's estimate
(a `float64`, 1.0 for straight-line code, growing with loop nesting).
Use: unrolling or specializing only where it pays. Candidate in Calc:
`sum(i, lo, hi, body)` unrolls when the bounds are constant and close; with
frequency it could also unroll a larger sum inside a hot loop, and loop a
small one in cold code. Whether IFA's estimate is meaningful before
inlining is spike question S2.

**A4. Purity** (E10; no longer a stretch after S3). `analysis_is_pure(call)`: the call reaches
only functions that perform no effectful primitive and write no object
that escapes them. Use: hoisting or sharing a repeated call (Calc's
`norm(v)` written twice, `sin x` in a `sum` body that does not use the
index). Needs a new pass (§4, S3); it is the stretch item.

### B. Building syntax

**B1. One template, several holes** (E1). `syntax_template(production,
text, a, b, …)` with positional holes `$1`, `$2`, … in the text, parsed
once (cached per declaration site) and filled in one pass. Replaces
`splice2`, `qrec`, `bind2` and MLite's `case` splices. The meta language
has no variadic functions, so this is a family (`syntax_template1` …
`syntax_template6`) or a workbench macro over the call; spike S4 picks.

**B2. Children as a list** (E2). `syntax_children_named(n, symbol)`: the
nodes under `n` (through repeaters and pass-through wrappers) whose
production is `symbol`, as a list of handles, with `list_length` /
`list_item`. MLite's `case_fold` and right-recursive `pat_vars`, and
Calc's `field_value`, become a loop or a fold over the list. Whether the
meta language's lists (minilang's `cons` cells, `int64`) can hold handles
as they are is spike question S4.

**B3. Mutually recursive `for_syntax` helpers** (E3). Helpers declared in
one `.lang` are wrapped together, so each sees all the others, not only
the earlier ones. FL-8 deferred this; two languages have now hit it.

### C. Constants and signatures

**C1. `bool` constants** (E4). `analysis_is_constant_bool(e)` /
`analysis_constant_bool(e)`, and `transfer_result_constant_bool`. Then
MLite's `check call assert` rejects `assert(2 < 1, "…")` at compile time,
through `val`s and folded `if`s as `safe_div` already does for zeros.

**C2. `void` and `bool` in `prim` signatures** (E5). `prim exit_with c_call
"exit" (int64) -> void`, and `bool` arguments and results. What a `void`
call's value is (no value, or a unit the language picks) is decided with
C2, by what MLite's statements need.

**C3. Checks per contour** (E6). A `check` that asks for a constant it
cannot see (the divisor of `safe_div`, merged to `{0, 5}`) records a
demand, as an analysis macro's query does; the analysis stage splits the function by
that argument, and the check runs again on the split program. Then
`h(0) + h(5)` fails at `h(0)`'s call, and `mlite_m4_safe_div_shared_contour_missed`
becomes a test that it is caught. Today checks run once, on round 0's
analysis (`run_static_checks` in `prepare_staged_syntax`).

## 4. Spike questions

Each is answered with a measurement or a prototype before its item is
built, and recorded here.

- **S1. Do call targets and liveness map back to syntax?** Attributes are
  keyed by syntax `node_id` through the lowering. A call's targets are on
  its `PNode`'s send; liveness is on `AVar`s. Check that a call node and
  an expression node each find theirs in Calc and MLite programs, per
  contour.
- **S2. Is execution frequency meaningful at the analysis stage?** It is estimated
  from loop nesting after cloning. Compare it, on `poly.calc` and
  `expr_eval.mlite`, with the loops the source has; if it only reflects
  structure the macro could see syntactically, A3 is dropped.
- **S3. What would purity cost?** Prototype: a function is pure when no
  reachable send calls a primitive with effects (`is_functional` false,
  `c_call` without a purity mark) and no store targets an object that
  escapes it (escape analysis). Measure the pass's time on the test suite
  and how many Calc / MLite functions it calls pure. If it needs IFA
  changes beyond a post-pass, A4 waits.
- **S4. Lists and templates in the meta language.** Can a `for_syntax`
  helper build and walk a `cons` list of syntax handles today? Which form
  of B1 reads best in `calc.lang` (a numbered family, or `syntax_template`
  as a workbench macro taking any number of arguments)?
- **S5. Where do checks' demands go?** C3 needs checks to run inside the
  round loop with demand recording, after a split. Check that re-running
  every check per round is cheap enough (measure on MLite's suite), or run
  only the checks that demanded.

### 4.1 Answers (M0, 2026-12-03)

Each spike was a temporary prototype (debug output behind an environment
variable), measured and then removed.

- **S1: yes, both map back.** *Call targets:* the bridge already pairs
  each call node with the IFA functions its edges reach (`call_syms`) and
  each lambda node with its function (`fn_syms`), per contour (each edge
  belongs to an `EntrySet`). It keeps only a count today
  (`set_call_target_count`); keeping the target lambda nodes instead is
  plumbing. *Liveness:* a node's symbol leads to the variables it
  defines in every IFA clone of its function (as `extract_sym_attr`
  already walks them), and each has an `AVar` per contour with
  `AVar::live`. On a test program, `def unused = 3 * runtime_val(4)` is
  dead (no live value), and everything feeding the result is live. The
  call `runtime_val(4)` is still a live *node* (it may have effects); only
  its value is unused, so the query is about values (`AVar::live`), not
  nodes. Literals and plain references have no defining node and get no
  answer; the query is for expressions. **Decision: build A1 and A2.**
- **S2: no; A3 is dropped.** IFA's estimate is 10× per enclosing loop
  inside a function (a loop body is 10.0, straight-line code 1.0). Its
  call-graph step does not carry a caller's loop to its callee: `sq(i)`
  called ten times in `f`'s loop has a body of frequency 1.0. So it
  reflects only the loops in the macro's own function, which the macro
  can see syntactically. Making it interprocedural is IFA work
  (`global_frequency_estimation` in `ifa/optimize/inline.cc` adds a
  caller's frequency only when the caller is a loop-tree ancestor), out
  of Step 14's scope. **Decision: drop A3**; revisit if IFA's estimate
  becomes interprocedural.
- **S3: cheap and precise enough; A4 is built.** Prototype, a post-pass
  over `fa->funs`: a function is impure when it sends an effectful
  primitive (`RegisteredPrim::is_functional` false: `print`, `c_call`s,
  MLite's match failure) or stores (`P_prim_setter`) into an object that
  it or something it calls did not create (every creator of the
  object's `CreationSet` is reached from the function), or calls an
  impure function (fixed point). Counting every store as an effect made
  almost every Calc function impure (a record literal is built with
  stores); the "own objects" rule fixes that. Results: on a test
  program, `sq` and a function that only writes its own new record are
  pure; one that writes its argument, or prints, or calls one that
  prints, is not. `vectors.calc`: every function pure but the program's
  top level; `kinematics.calc` likewise; `expr_eval.mlite`: 4 of 37
  pure, the rest impure through match failure, `println` or stores.
  Time: 0.3 ms at most. IFA's escape analysis was not needed (it is
  mid-rollout: intraprocedural, every call escapes its arguments).
  **Decision: build A4, with the "own objects" rule; no longer a
  stretch.**
- **S4: lists work today; `syntax_template` is a workbench macro.** A
  `for_syntax` helper builds and walks a `cons` list of syntax handles
  in minilang and in a `.lang` (handles are `int64`, as list cells are),
  so B2 needs one workbench function that returns such a list, not a new
  list type. B1: compile-time bodies are expanded by the syntax-stage
  expander, which already has workbench C++ call macros (`comptime`), so
  `syntax_template(production, text, a, b, …)` can be one more: it takes
  any number of arguments and expands to the nested `syntax_replace`s,
  with holes `$1` … `$9` in the text. **Decision: B1 as a workbench call
  macro, B2 as a function returning a `cons` list.**
- **S5: it works; its cost must be narrowed.** Prototype: record demands
  while checks run (as analysis-stage expansion does), and when there are any,
  run the existing demand-driven split and re-run the checks on the
  split program. `fun h(d) = safe_div(10, d); h(0) + h(5)` then fails at
  compile time ("safe_div: divisor is always zero"), and every other
  test's output is unchanged. The cost: a check that asks about a value
  that is simply not constant splits every time, up to the split limit.
  The suite took 16.9 s instead of 16.6 s, but `expr_eval.mlite`, which
  divides by run-time values, took 0.52 s instead of 0.25 s (four
  splits, an analysis each). **Decision: build C3, narrowed:** split only
  the functions that contain a demanding check's call, re-run only the
  checks that demanded, and stop when a split changes no demanded value
  from non-constant to constant (or after one split per function).

## 5. Milestones

| M | Scope | Done when |
|---|---|---|
| **M0** | Spikes S1–S5, recorded in §4 | each question has an answer and a decision (build, change, or drop the item). **Done** (§4.1) |
| **M1** | Building syntax: B1, B2, B3 | `calc.lang` and `mlite.lang` use them: `splice2`, `qrec`, `bind2`, `case_fold`, `field_value` and MLite's right-recursive `pat_vars` are gone; both languages' tests and goldens unchanged; line counts recorded. **Done** (§5.1) |
| **M2** | Constants and signatures: C1, C2 | `assert(2 < 1, "…")` is a compile-time error in MLite (new test); `exit_with` is declared `-> void`; AOT unchanged. **Done** (§5.2) |
| **M3** | Checks per contour: C3, narrowed (§4.1, S5) | `h(0) + h(5)` with `check call safe_div` fails at compile time, at `h(0)`; the old "missed" test is inverted; `expr_eval.mlite` compiles within 10% of today's time. **Done** (§5.3) |
| **M4** | Call targets and liveness: A1, A2 (A3 dropped, §4.1) | each has a Meta-ABI query, a test per contour, an entry in the attribute table of EXPLORER.md's reference, and a use in Calc or MLite. **Done**, except a use of A1 (§5.4) |
| **M5** | Purity: A4, with S3's "own objects" rule | `analysis_is_pure`, tests for each rule (effectful primitive, store to an argument, store to an own object, a call of an impure function), and Calc shares a repeated pure call (e.g. `norm(v)` twice). **Done** (§5.5) |

Each milestone keeps `make test` and `tests/golden.sh` passing, adds its
tests to `tests/run_tests.sh`, and records its surprises in §6.

### 5.1 M1 (2026-12-03)

- **B3.** The helpers a body uses are wrapped around it as one block of
  definitions (`{ def f = …; def g = …; body }`) in declaration order,
  not a chain of `let`s, so functions see each other and a value sees
  what comes before it. A helper that redefines a name starts a new
  block (a value that redefines one is a `let`, whose right-hand side
  sees the old one), as before.
- **B1.** `syntax_template(production, "text", a, …)` is a syntax-stage
  workbench call macro: it renames `$1` … `$9` in the text and expands
  to `syntax_replace(… syntax_parse(production, text') …)`, built as
  core `app` nodes so it works under any grammar. A hole with no value,
  a value with no hole, or text that is not a string literal is a
  compile-time error. Not a family of functions (S4).
- **B2.** `syntax_children_named(n, production)` (and `syntax_children(n)`)
  return a `cons` list of handles. The search looks through every node
  that does not match, and not into one that does.
- **Results.** Calc: `splice2`, `qrec`'s and `bind2`'s nested splices
  are templates, and `field_value` walks `syntax_children_named(r,
  "field_init")`, no longer the record's tree (611 → 601 lines). MLite:
  `case_fold` is a fold over `syntax_children_named(arms, "case_arm")`,
  `pat_vars` is `pat_var (',' pat_var)*`, the pattern-variable helpers
  walk a list, and every splice chain is one template (369 → 337
  lines). All tests and both languages' outputs unchanged; the MLite
  goldens differ only in the template text the dump prints for a
  spliced node (`__wb_t1__` where it was `__b__`). `cat3` and `case_q`
  remain: a constructor's name in a template is still built as text
  (FS-4).
- **FS-4. A string in a template is text, not a hole** (M1). A template
  that names a constructor (`variant_matches(__m__, "C", …)`) still
  builds the quoted name with `string_concat`; it now goes through a
  hole as `syntax_parse("expr", case_q(ctor))`. A `syntax_string(s)`
  constructor, like `syntax_int64`, would remove `case_q`.

### 5.2 M2 (2026-12-03)

- **C1.** IFA's `true` and `false` are int-kind constants of type `bool`,
  so the attributes already held them as `int64` constants
  (`analysis_is_constant_int64(2 < 1)` was true, with value 0).
  `analysis_is_constant_bool(e)` / `analysis_constant_bool(e)` answer only
  for a constant whose one type is `bool`; in a transfer,
  `transfer_argument_is_constant_bool(i)`,
  `transfer_argument_constant_bool(i)`,
  `transfer_result_constant_bool(b)` (IFA's `true`/`false`, so an `if` on
  it folds) and `transfer_result_bool()`. The `int64` queries still answer
  for a `bool` constant, as before.
- MLite's `check call assert` rejects `assert(2 < 1, …)`, through a `val`
  and a folded `if`; the literal `false` is still matched by its text, as
  a literal has no attribute (S1). The tests that relied on a constant
  `false` failing at run time now use `clock_ticks() < 0`.
- **C2.** A `prim` signature may use `bool` (C's `bool`, passed and
  returned `zeroext i1`) and a `void` result. A `void` call has no value
  (IFA's `void`): it is a statement, and using its value is a type error
  (`invalid operand to '+': void_type`); `void` as a parameter is a
  declaration error. An argument must now be a `bool` for a `bool`
  parameter, and a `bool` is no longer accepted for an `int64` or
  `float64` one. MLite's (and the tutorial's) `exit_with` is
  `(int64) -> void`, so it has no transfer function to compile: one JIT
  run fewer per MLite program. AOT: `call void @exit(i64 1)`, the only
  change in the `.ll` golden.
- No standard C function has a `bool` in its signature, so the runtime
  has a test helper, `_CG_wb_test_bool_not`.

### 5.3 M3 (2026-12-03)

- **C3.** The checks record demands as analysis macros do. When a check
  passes but asked for a constant it could not see, the demand-driven
  split runs, narrowed three ways (FS-3):
  1. only the functions whose body holds a demanded node and,
     transitively, their callers (`functions_to_split`; through a caller,
     so `fun g(x) = h(x); g(0) + g(5)` is caught: `g` is split first, then
     `h`);
  2. calls grouped by constant arguments only, never by record type (a
     type split cannot make a constant; on `expr_eval.mlite` the type
     splits were the whole cost);
  3. at most two such split rounds per compilation.

  The checks then run again on the split program (the "did not match"
  warning only on the first pass).
- **Errors name the call.** An error inside a copy the split made gets a
  note at each call that reached the copy, through a wrapper's copies to
  the user's calls: `in the copy for this call` at `h(x)` and at both
  `g(0)`s.
- **Results.** `h(0) + h(5)` and the wrapper case fail at compile time;
  `h(2) + h(5)` runs. `mlite_m4_safe_div_shared_contour_missed` is now
  `…_shared_contour` (an error), with tests for the note, the wrapper and
  the non-zero case. Time (best of 5): `expr_eval.mlite` 0.257 s →
  0.265 s (+3%; the spike's unnarrowed version took 0.52 s); the other
  MLite and Calc examples unchanged within noise. `expr_eval.mlite`'s
  trace records the three functions the check considered and declined.

### 5.4 M4 (2026-12-03)

- **A1.** `analysis_call_target_count(c)` and `analysis_call_target_is(c,
  f)`. The attribute extraction collects, for a value a (non-primitive)
  send defines, the functions each contour's outgoing edges reach, by
  IFA function name, which is also the type name of a value that is that
  function, so `call_target_is` compares names. Per contour, as the other
  attributes: in `ap(f, 1) … ap(g, 2)`, each of `ap`'s contours reaches
  one function. Edges are matched by `Sym`, not `Var`: an IFA clone's
  edges keep the original function's `PNode`s.
- **A2.** `analysis_is_live(e)`, from IFA's `AVar::live`. IFA's liveness
  means "needed at run time", so a used value that folds to a constant,
  or a function value, reads as dead; those count as live (conservative,
  FS-6). Literals and plain references have no value of their own and
  count as live.
- **Uses.** A2: MLite's `check call safe_div` rejects a `safe_div` whose
  `Result` is never used ("an Err would be lost"), dropped as a statement
  or bound and unread. **A1 has no use in Calc or MLite**: their
  higher-order code (`newton`, `deriv`, `fold_l`, `and_then`) is already
  specialized by IFA's contours, so an analysis macro that inlines a known
  target would change nothing observable. Kept as a tested query; the
  candidate remains a language whose macros explain or restrict
  higher-order calls.
- **Explorer.** The `attr` table has `live` and `targets` columns, shown
  on a node's page as **used** and **calls**; `check-split-round <n>`
  (M3) is in the run-purpose table.
- **Cost.** The edge scan runs only for call results: the examples'
  times are unchanged within noise.
- **FS-6. IFA's liveness is about run time** (M4). `AVar::live` is false
  for a constant-folded value even when it is used, so "is this value
  used" needs the folded cases excluded; an unused constant is then
  reported as used.

### 5.5 M5 (2026-12-03)

- **The pass** (`compute_purity`, bridge.cc) runs after each analysis
  The analysis stage reads. A function is impure when it (1) sends an effectful
  primitive, (2) stores into a field or an index of an object that
  neither it nor a function it calls created (S3: building a record is
  not an effect), (3) assigns a variable of another scope, (4) reads
  changing state (a variable assigned more than once, or a field of an
  object rule 2 stores into), or (5) calls an impure function, to a fixed
  point. Objects are IFA's creation sets, and "created by" is the
  creation set's defining contours. `LANGWB_DEBUG_PURITY` prints each
  function's verdict and its reason.
- **`analysis_is_pure(c)`**, per contour: every function `c`'s edges reach
  in this contour is pure, or `c` calls a pure primitive. In `ap(h, v) =
  h(v)` called with a pure and a printing function, each copy answers for
  its own.
- **Primitives.** IFA marks `reply` (a return) non-functional for its own
  passes; the pass ignores it. A guest `prim` was registered as
  functional whatever it calls, so it is now pure only when declared so:
  `prim sin pure c_call "sin" …`, `prim qtimes pure transfer => …`. Calc
  declares its math functions and arithmetic placeholders `pure`, MLite
  its `abs_i`; `println`'s placeholder, `clock` and `exit` are not. The
  flag affects only purity: IFA's own `is_functional` is unchanged.
- **Use.** Calc's `qtimes` rewrites `e * e`, `e` a pure call, to `let
  __qs = e in __qs * __qs`. The operands are compared by structure and
  by binding, through single-child wrappers (`f(x)` written by the user
  and by a macro differ in an argument-list node). `norm(v) * norm(v)`
  and `sqrt(d * d) * sqrt(d * d)` are shared; a function that prints is
  not; the examples have no such product, so their output and times are
  unchanged (within noise).
- **FS-7. A call with a constant result lost its effects** (found here,
  pre-existing; fixed after M5). Calc's `f(x) = let u = println(x) in x +
  1; f 2` printed only `3`, and so did the core language's `{ println(x);
  x + 1 }` called as `f(2)`, in the JIT and in a binary. Not Calc's: IFA
  leaves a function's reply dead when its value is a constant, so the
  inliner saw `f` as one send (`println(x)`) and put it where the call's
  constant result was; code generation then skipped that primitive send
  because its result was constant, checking IFA's built-in effect flag
  but not a registered primitive's. `virtual_cg_is_const_folded_send`
  (ifa/codegen/codegen_common.cc) now keeps a registered primitive that
  is not functional.

## 6. Out of scope

- A phase tower (ROADMAP *Deferred*): Step 14 stays within phase 1.
- Primitives as first-class values (`g(sin, 1.0)`; ROADMAP *Deferred*,
  Step 11 leftovers).
- Custom declaration syntax and trusted stdlib modules (Step 15
  leftovers).

## 7. Friction log

- **FS-1. Frequency is not interprocedural** (S2). IFA's call-graph
  step adds a caller's frequency to its callee only when the caller is a
  loop-tree ancestor, so a function called in a loop keeps frequency 1.
  A3 is dropped rather than fixed here.
- **FS-2. A record literal is a store** (S3). Lowering builds a record
  with `P_prim_setter`s, so "any store is an effect" calls almost every
  Calc function impure. Purity has to tell a store to an object the call
  made from a store to one it was given.
- **FS-3. A demanding check splits even when splitting cannot help**
  (S5). Demands record any non-constant query, and the split clones
  every function whose calls pass distinct constants, so a check on a
  run-time divisor costs an analysis per split.
- **FS-5. One unexplained failure** (M2). Once in four full suite runs,
  `mlite_m4_safe_div_zero_through_helper` reported IFA's `illegal call
  argument type expression illegal: int64` (and `closure`) instead of
  the check's error. It did not recur in three more suite runs or in
  72 runs of the case alone, 24 at a time. Not yet explained; watch
  for it in M3, which changes the same check. (M3: not seen in its
  suite runs.)
