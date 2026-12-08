# Step 16 — A Notation Language: **Calc**

> **Goal:** implement a second language, a small calculator for math and
> physics written the way people write it on paper, with **zero C++**
> under `examples/langs/`, and record every workaround and missing
> capability, as Step 11 did with MLite. MLite showed that the workbench can
> host a conventional language. Calc is chosen so that its central problem
> needs several features at once: GLR ambiguity, IFA-directed
> disambiguation, analysis-stage specialization, static checks, hygiene and the
> language interface.
>
> **Status: done (2026-12-03).** M0–M5 are complete: Calc
> ([`calc.lang`](../examples/langs/calc.lang), guide [CALC.md](CALC.md))
> runs its target programs under the JIT, AOT and the LSP, with units
> checked at compile time and erased before code generation, and
> juxtaposition decided per call site where its uses differ. W7 was
> dropped (FC-41). §10 is the friction log, §12 the plan as revised after
> M1, §7 the milestones.

---

## 0. Why Calc

Math notation is ambiguous in a way that only the program's meaning can
settle:

```text
a(b + c)      # a call if `a` is a function, a product if `a` is a number
sin x         # a call
k x           # a product
2x            # a product
```

Conventional parsers settle this with lexer rules (Julia allows only a
numeric literal as an implicit coefficient) or by banning it. The workbench
can do better, and Calc exists to show it:

| Feature | Its job in Calc |
|---|---|
| GLR, `Amb` nodes (Step 5) | `f x` stays ambiguous after parsing: an `Amb` of a call and a product. |
| Tier-3 disambiguation (IFA) | Whole-program types pick the reading, across functions and modules. |
| Analysis macros | `x^n` unrolls for a constant `n`; `sum(i, 1, n, e)` unrolls for constant bounds. |
| Contour cloning | Shared helpers are specialized per call (per exponent, per dimension). |
| IFA's demand-driven splitting | Units of measure: `t + v` with `t` in seconds and `v` in m/s is a compile-time error, found by IFA splitting contours per dimension (§4). |
| Hygiene | `sum(i, …)` binds the program's `i`; its own loop variable can't capture it. |
| `using syntax` | `matrix { 1 2; 3 4 }` without putting matrix syntax in `expr`. |
| Interface (Step 15) | Programs see `sin`, `sqrt`, `sum`, units; the compile-time API is hidden. |
| Explorer (Step 13) | The demo: **Parse** shows why `a(b + c)` became a product, with the IFA run that rejected the call. |

MLite used Tier 3 not at all, and only `examples/minilang/scoped_glr.ml`
(two `Amb` nodes) exercises it today. A language where most lines contain
an `Amb` turns Tier 3 from a demo into something that has to work, and
§1 shows that it does not yet scale or compose.

---

## 1. What a Prototype Established (2026-12-02)

Experiments in minilang against `main` at `3e3686ed`.

**Both readings must have the same shape, or DParser picks one.** A
juxtaposition rule `juxt : expr '(' expr ')'` beside minilang's call
`expr '(' args ')'` never produces an `Amb`: DParser's greediness rule
(Tier 1) chooses between the two different trees during parsing, and
`f(4)` became a product (`invalid operand in '(': function`). The explorer's
`parse_choice` table shows the `greediness` decisions. With two rules of
identical shape, both reach Tier 3:

```text
grammar {
  expr += jmul core(passthrough) | jcall core(passthrough);
  jmul  : expr '[' expr ']';
  jcall : expr '[' expr ']';
};
syntax_rule form jmul($a:expr, _, $b:expr, _) => "($a * $b)";
syntax_rule form jcall($a:expr, _, $b:expr, _) => "$a($b)";

let f = fn(x) => x + 1 in
let a = 3 in
f[4] + a[2 + 5]          # 26: one call, one product
```

The record shows four `amb-probe` runs (two alternatives × two `Amb`s), then
`syntax_stage` and `final`. **Consequence for Calc's grammar:** calls and
products are one rule with two same-shaped alternatives (§2.2), and Calc
has no separate call rule.

**A name that is a function in one call and a number in another fails.**

```text
let g = fn(h, y) => h[y] in
g(f, 1) + g(3, 2)
# error: unresolved syntax ambiguity for 'h[y]' (0 of 2 alternatives valid)
```

An `Amb` is resolved once per syntax site. Here the right answer differs
per contour, which is the question contour cloning answers (§6, W5).
(M5: Tier 3 now clones such a function per call site, W5.)

**Probing is quadratic.** Each probe is a whole-program analysis, and each
`Amb` needs one probe per alternative:

| `Amb` nodes | 4 | 8 | 16 | 32 |
|---|---|---|---|---|
| `langwb` wall time | 0.13 s | 0.17 s | 0.38 s | 1.34 s |

(A program of `n` independent `f[i]` / `a[i]` terms; `hello.ml` takes
0.07 s.) A 200-line Calc program could have 100 `Amb`s.

**No floating point in the workbench.** IFA has it (`sym_float64`,
`ifa/if1/builtin_symbols.h`; `v_float64`, `ifa/if1/num.h`), but the
bridge lowers a datum only as an `int64` literal (`bridge.cc`, "a datum is
an int64 literal"), result printing has no float case, a `c_call` primitive
always returns `i64` (`Workbench::register_guest_prim_stx`), and every
`analysis_*` / `transfer_*` query is `int64`-only.

**Constants do not survive a record built in a shared function.**
(Corrected by the units spike, §4.1; the first version of this section
said the opposite.) With MLite's `fast_pow`:

```text
fun qmul(a, b) = { v: a.v * b.v, m: a.m + b.m };
val x = qmul({ v: 2, m: 1 }, { v: 3, m: 1 });
val y = qmul({ v: 2, m: 3 }, { v: 3, m: 1 });
fast_pow(2, x.m) + fast_pow(2, y.m)    # 20, but both stay loops
```

The answer is right, but `--dump-expanded` shows both `fast_pow` calls as
loops: IFA has no constant for `x.m` or `y.m`. The record made in
`qmul`'s body is one creation set for both calls, so its `m` field holds 2
and 4 at once. The analysis stage declined to clone `qmul`: its value-split key is
the argument's record type (`t:record { v, m }`), the same at both calls.

**Nested analysis-stage calls do not compose.** `fast_pow(2, fast_pow(1, 3))`
unrolls the inner call but leaves the outer one a loop: the syntax-stage
analysis has no constant for the inner call's result, and the analysis stage's output
is not analyzed again (a staging limit already listed in the
[ROADMAP](ROADMAP.md)). Any design where every operator is an analysis macro
hits this on `a * b * c`.

### 1.1 Second prototype: floats and the grammar (2026-12-02)

**Floats need only the bridge.** A temporary patch (reverted) lowered a
datum containing `.` as `if1_const(if1, sym_float64, text)` and nothing
else. With `"[0-9]+\.[0-9]+" core(datum)` added to minilang's grammar:

| Program | Result |
|---|---|
| `1.5 < 2.0` | `true` |
| `if 1.5 * 2 > 2.9 then 1 else 0` | `1` (int coerced to float) |
| `let f = fn(x) => x * 2.0 in f(3) > 5.9` | `true` |
| `let p = { v: 9.81, m: 1 } in p.v > 9.8` | `true` |
| `1.5 + 2` | `<val>`: the printer has no float case |
| `let f = fn(x) => x * 2 in f(1.5) + f(2)` | `<val>`: one function, an int and a float contour |
| `0.1 + 0.2 == 0.3` | `invalid operand to '==': float64`: `wb_eq`'s check knows ints, strings and bools |

IFA's analysis, coercion (`coerce_num`) and LLVM code generation
(`ConstantFP`, `SIToFP`, `cg_emit_llvm.cc`) handle the rest.

**Tier 2 prunes without probing, but reports the loser's error.** A
`jcall` form macro that calls `syntax_error` when the callee is a datum
(`syntax_core_form_is(…, "datum")`) removed `2[a]`'s call reading in Tier
2: two `Amb`s were probed instead of three. The program printed 17,
but also printed `error: a number is not a function` and `error: form
macro 'jcall' failed`. An error in an alternative that loses should be
silent unless every alternative fails (W8).

**A stratified grammar with adjacency works.** A small `.lang`
(`expr := …` with `sum`, `prod`, `jux`, `pow`, `atom` levels, and
`jmul` / `jcall` both `jux pow`):

| Program | Result |
|---|---|
| `k = 3; k 2` | `6` |
| `k = 3; k (2 + 1)` | `9` |
| `f(x) = x + 1; f (2 + 1)` | `4` |
| `f(x) = x + 1; k = 3; f(4) + k(2) + 2k` | `17` |
| `a = 2; b = 5; c = 7; a b c` | `70` |
| `g = 10; t = 3; g t^2 / 2` | `5`: `^` is IFA's exclusive or |
| `f(x) = x + 1; a = 2; f a f a` | `0 of 2 alternatives valid`, as the grammar says (§2.2) |

Three things it took:

- **The call template must not be a juxtaposition.** With Calc's grammar
  active, `jcall`'s template `__a__(__b__)` parses as another `jux`, an
  `Amb` whose `jcall` expands the same way: the expansion never ends
  (`langwb` ran for two minutes without stopping or reporting it; Tier 2 expands both alternatives at each level, so the work may also grow exponentially). The prototype added an
  internal atom `'call!' atom '(' expr ')' core(app, fn=1, args=3)`. A
  user can type `call!`, and it appears in diagnostics (`app
  call!((f)*(a)|...)…`). Phase-1 code needs a way to build a core `app`
  node without surface syntax (W9).
- **Arguments must be under an `expr` node.** `collect_call_args`
  (`bridge.cc`) collects the `expr` nodes under the `args` role. An atom
  that is a bare identifier has none, so `call! f x` would call `f` with
  no arguments. The template wraps the argument in parentheses. A
  tuple atom `'(' expr (',' expr)* ')'` as the `args` role gives each
  element (from reading the code; untested).
- **Form macros declared before the grammar block** parse their templates
  with minilang's grammar; `syntax_parse` inside a body parses with the
  grammar active at expansion, which is Calc's.

### 1.2 M1's measurements (2026-12-02)

W3's baseline, and M2's budget. `explore --record`, then
`select count(distinct amb_syntax_id) from amb_resolution where tier = …`
and `select count(*), sum(ms) from analysis_run where purpose like
'amb-probe%'`; wall time is `/usr/bin/time` of `langwb <file>` (3 runs,
release build):

| Program | `Amb`s (Tier 2) | reach Tier 3 | probes | IFA time in probes | wall time |
|---|---|---|---|---|---|
| `#lang calc` + `1` (baseline) | 0 | 0 | 0 | 0 | 0.18 s |
| `x = 3; 2x` | 1 | 0 | 0 | 0 | 0.21 s |
| `newton.calc` | 7 | 4 | 7 | 5 ms | 0.37 s → 0.26 s |
| `kinematics.calc` | 10 | 8 | 16 | 8 ms | 0.74 s → 0.28 s |

(→: after the copy fix below, in the M2–M5 revision.)

- **The time was copying the tree, not analyzing it.** The first version
  of this section guessed that each probe's ~35 ms went to setting up IFA.
  Timers and `callgrind` showed otherwise: lowering, IFA and the attribute
  snapshot take about 1 ms per probe. 64% of all instructions were
  `replace_ambs_map`, which built each probe's program by deep-cloning a
  node and then rewriting each child, so a node was copied once per level
  above it, each copy registering a GC finalizer. Copying each node once
  (`copy_node` in `contour_clone.cc`, also used by
  `rewrite_redirected_calls` and the analysis stage's rewrites) cut `kinematics.calc`
  from 5.8 to 2.3 billion instructions. Most of what remains is compiling
  `calc.lang`'s grammar (1.4 billion), which every run pays.
- **What grows is the number of analyses** (§12.1): two whole-program
  probes per `Amb` is quadratic, and 80 `Amb`s take 4–19 s.
- **Tier 2 removes the easy readings.** `2x` and `2h` are products
  without a probe; 3 of `kinematics.calc`'s 10 ambiguities and 3 of
  `newton.calc`'s 7 never reach IFA.
- **A probe round can be premature.** `g t` in `kinematics.calc` was
  probed while `speed t`, its only caller, was still an ambiguity (and so
  the neutral `0`, W7): `speed`'s body looked unused, and both readings of
  `g t` type-checked. Tier 3 now probes such an ambiguity again after
  another one resolves, and reports it only when a round makes no progress
  (FC-10).

---

## 2. The Language

### 2.1 A sample (`examples/calc/kinematics.calc`)

```text
#lang calc
import "std/units.calc";

g = 9.81 m / s^2;
fall_time(h) = sqrt(2h / g);
speed(t) = g t;

t = fall_time(20 m);
println(t);         # 2.019275109384609 s
println(speed t);   # 19.809088823063014 m/s
sum(i, 1, 4, i^2)   # 30
```

`9.81 m` is a product of a number and a unit: units are ordinary constants
exported by `std/units.calc`, and need no syntax of their own. `g t` is a
product and `speed t` a call; Tier 3 tells them apart. The twin
`kinematics_bad.calc` ends with `t + speed t` and fails at compile time
with `cannot add s and m/s` (M3).

### 2.2 Grammar

Calc replaces the minilang grammar (`expr := …`), as MLite does, so the
`.lang`'s own macros after the grammar block are written in Calc.

- **Stratified, not prioritized.** One nonterminal per level (`sum`,
  `prod`, `jux`, `pow`, `atom`) instead of operator priorities, so the
  juxtaposition's operands are fixed by the grammar's shape (prototyped,
  §1.1).
- **Juxtaposition** is `jux : jmul | jcall | pow`, where `jmul` and `jcall`
  are both `jux pow`: two alternatives of the same shape, lowered to a
  product and to a call. An atom is an identifier, a number, a
  parenthesized expression or a tuple `(a, b)`. A tuple is valid only as
  arguments, so `f(x, y)` is a call by Tier 2.
- **Unary minus is not an atom.** `a -b` is a subtraction; `a (-b)` a product.
- **Precedence**, loosest to tightest: comparisons (not associative),
  `+ -`, `* /`, unary `-`, juxtaposition, `^` (right-associative). Unary
  minus is outside juxtaposition, so `-f x` is `-(f x)` and `-x^2` is
  `-(x^2)`. As in Julia, juxtaposition binds tighter
  than `/`: `1/2x` is `1/(2x)`, and `g t^2 / 2` is the way to write it.
  `sin x^2` is `sin(x^2)`, and so is `f(x)^2`: write `(f x)^2` for the
  square of a call.
- **`^` is a power**, lowered by a macro: as a `binop` it would reach IFA as
  `^`, bitwise exclusive or (§1.1). With an `int64` constant exponent from
  0 to 16 (per contour, so `p(x, n) = x^n` called with 2 and 3 unrolls
  both), the analysis stage multiplies it out and an `int64` base stays `int64`
  (`2^10` is `1024`); otherwise it is libm's `pow` and a `float64`.
- **`sum(i, lo, hi, body)`** is syntax (`sum` is reserved): `i` is bound
  in `body` only. With both bounds `int64` constants and at most 16 terms
  it is written out term by term; otherwise it is a loop. An empty range
  is `0` (or `0.0`, by the body's type).
- **Juxtaposition is left-associative**: `a b c` is `(a b) c`, so
  `k fact(k - 1)` and `2 sin x` are `(k fact)(k - 1)` and `(2 sin) x`,
  which no reading accepts; write `k * fact(k - 1)` (FC-20).
- **`/` is always division of reals**: `1/2` is `0.5`. Integer literals stay
  `int64` (loop bounds, exponents, units' exponents fold as integers, §1);
  `/` lowers to a product with `1.0` first, and IFA's coercion does the rest.
- **Statements end with `;`**, as in MLite. DParser skips newlines like any
  white space, so without a separator `g = 9.81 m / s^2` followed by
  `fall_time(h) = …` would continue the juxtaposition.
- **Definitions**: `name = expr;` and `name(params) = expr;`. The `=`
  makes them unambiguous. `if … then … else …`, `let … in …`.
- `a b c` is `(a b) c`. `sin cos x` therefore needs parentheses (§8), and
  `f a f a` is an error (`(f a) f` is neither a product nor a call).
- **The lowering** (M1) is five macros declared before the grammar block.
  Their templates are parsed when they run, with Calc's grammar, so a
  template must not re-create the form it lowers: `jcall` builds its call
  with `syntax_call` (W9) instead of `f(x)`, `^` becomes
  `syntax_call(pow, (a, b))`, and `/` is parsed from `fdiv`, a core `/`
  production that no surface rule reaches. `jmul` and `jcall` reject a
  tuple operand, and `jcall` a number as callee, so `2x` and `f(x, y)` are
  settled in Tier 2, without a probe.
- Unicode spellings (`Σ`, `√`, `π`, `·`) only if DParser's UTF-8 terminals
  work from a `.lang` grammar (`dparser/gram.h` has `new_utf8_char`;
  unverified). The ASCII spellings are the language; Unicode is an alias.

---

## 3. Target Programs (Written Before `calc.lang`)

As in Step 11 §0, a construct enters `calc.lang` only when one of these
needs it. Each has a `.expected` output and, where it says so, a `_bad`
twin that must fail with a stated diagnostic.

| Program | Exercises | `_bad` twin |
|---|---|---|
| `kinematics.calc` | units, juxtaposition, `sqrt` (libm `c_call`) | adding seconds to m/s |
| `poly.calc` | polynomials, Horner's rule, `x^n` unrolling, `sum` with constant bounds, a derivative by a higher-order function | — |
| `newton.calc` | Newton's method on floats, functions as arguments (`newton(f, df, x0)`), so `f x` inside `newton` is a call of a parameter | a parameter used as both a function and a number (W5) |
| `vectors.calc` | 2-D and 3-D vectors as records, `dot`, `norm`, `2 v` scaling by record shape, `matrix { … }` (as `using syntax matrix in { [a, b; c, d] }`) | a 2-D vector added to a 3-D one |
| `std/units.calc`, `std/vec.calc` | multi-file stdlib, `export`, the interface | — |

All of them run under the JIT, as AOT binaries and through the LSP, as
MLite's do.

---

## 4. Units of Measure

The design question of Step 16. Three options:

| | **A. Exponents as constant fields** | B. Dimension in the record shape | C. A phase-1 unit checker |
|---|---|---|---|
| Representation | `{ v: 9.81, m: 1, s: -2, kg: 0 }` | `{ m1s_2: 9.81 }` (field name = dimension) | floats; units erased in the syntax stage |
| `*`, `/`, `+` | ordinary library functions `qmul`, `qdiv`, `qadd` in `std/units.calc` | analysis macros that build the result's shape | ordinary float arithmetic |
| Checking | IFA proves the exponents equal in every contour | shapes must match | phase-1 code infers dimensions itself |
| Works today? | no: needs W10 and W11 (§4.1) | no: every operator is an analysis macro, and nested analysis-stage calls don't compose (§1) | yes, but phase-1 code can't see across function calls |
| Uses IFA | yes, per contour | yes | no, which defeats the purpose |
| Run-time cost | records for every number with a unit | same | none |

### 4.1 The units spike (2026-12-02)

Prototypes in MLite (integer values; the exponents are integers either
way), with `qmul`, `qdiv` and `qadd` as library functions. The test
programs:

- the correct `qadd(qmul(g, t), v0)`, with `g` in m/s², `t` in s and `v0`
  in m/s
- the mismatch `qadd(t, qmul(g, t))`
- `qadd(m, s)`
- a helper `sum2(a, b) = qadd(a, b)` used correctly with `(m, m)` and
  `(s, s)`, and wrongly with `(m, s)`

| Checking with | Correct programs | Mismatches |
|---|---|---|
| `check call` on `dim_ok(a.m, b.m)` inside `qadd` (per-contour constants, as `safe_div` does) | pass | `qadd(m, s)` and the helper's `(m, s)` caught; the mismatch after two `qmul`s **missed** |
| the same as an `analysis_macro` | pass | the same misses: the analysis stage's value-split keys are record types (§1), so it never clones `qmul` |
| a primitive `same_constant(a, b)` that raises an IFA type violation unless both are one constant, exponents passed as **scalars** | pass, through helpers, arithmetic and three contours of one function | all caught |
| `same_constant` with exponents in **records** | **false errors** | all caught |

What the table shows:

- **IFA can already do dimensional analysis on scalars.** A violation from
  `same_constant` starts IFA's demand-driven constant splitting (ifa/151,
  `split_for_constant_demand`). It walks back from the violation to a
  parameter whose callers pass different constants, splits that function's
  contours, and analyzes again. Only a real mismatch is left, reported as a
  type error. With `fun f(x, y) = dim_ok(add(x, 1), y)` called as `f(1, 2)`
  and `f(2, 3)`, it split `add` and `f` and passed; `f(1, 0)` failed.
- **Records defeat it.** A record built in a function (`qmul`'s result, or
  a constructor `q(v, m, s)`) is one creation set for every contour, and
  the walk doesn't continue from a field read into the field's setters. Two
  records written as literals at different places, read through a shared
  accessor, do work: they are different creation sets. Marking the
  constructor's parameters `clone_for_constants` (pyc's annotation for
  constructors, which the workbench never sets) did not help on its own.
  pyc pairs it with a per-class flag, `clone_methods_per_cs`.
- **A `check` can't drive splitting.** It runs after the analysis has
  finished. A primitive's check raises a violation during the analysis, and
  only a violation creates a demand.
- **Not reached:** how `*` chooses between the float primitive and `qmul`.
  That matters only once checking works.

### 4.2 Decision

**A, checked by IFA.** Quantities are records with exponent fields; `qadd`
calls `same_constant` on each exponent (W10). Dimensional analysis is then
IFA's own demand-driven splitting, with no Calc-specific analysis at all:
the strongest demonstration Step 16 can make of the workbench's features
working together.

### 4.3 W10 and W11, done (2026-12-02)

Both landed without changing IFA. The `ifa/` change §4.2 first proposed
(follow a demand from a field read into the creation set's setters) wasn't
needed. Two langwb changes were:

- **W10, `same_constant`** (`workbench.cc`). Its transfer passes `a`
  through, constant included. The spike's version returned a plain
  `int64`, which dropped `qadd`'s exponent constants and caused the helper
  case's false error.
- **W11, records per contour** (`bridge.cc`, one line). Every record type
  gets `clone_methods_per_cs`, IFA's flag for pyc's constant-constructor
  classes (ifa/045). A contour split for constants then makes its own
  creation set for each record it builds, rather than joining its parent's
  (ifa/074's rule). IFA's per-receiver splitting then separates functions
  that receive those records.

Checked with the §4.1 programs and more:

| Program | Result |
|---|---|
| a constructor `q(v, m, s)` shared by every quantity; `g t + v0` | passes |
| a helper `sum2(a, b) = qadd(a, b)` with `(m, m)` and `(s, s)` | passes |
| a record passed as the second argument | passes |
| a record nested in another record (`pick({ q: m })`) | passes |
| `qadd` passed as a function value | passes |
| a shared `speed(d, t) = qdiv(d, t)` giving m/s and m/s²; each added to itself | passes |
| each of those with a mismatch (seconds plus m/s, m/s plus m/s², …) | compile-time error |

An IFA change that walked from a field read to the record and split
callers by which record they pass was written and measured. With it
disabled, every program above gives the same result, so it was dropped.
`make test` takes the same time with and without the record flag (50.2 s
and 50.1 s), and every golden is unchanged. Tests: `s16_same_constant_*`
and `s16_units_*` (minilang).

**Done in M3:** the message comes from the language. Calc's `+` is an
analysis macro that, in the analysis stage's final round (W4), reads both operands'
exponents as field constants and reports `cannot add s and m/s` with
`syntax_error`; it falls back to `same_constant` only when an exponent is
not a constant.

`sqrt` of a quantity halves its exponents: Calc's `sqrt` wraps libm's
(`c_sqrt`), and an odd exponent is an error (`cannot take the square
root of a quantity with an odd power of a unit`, from `even_exp`, an
analysis macro that waits for the final round like `+`).

**Erasure** is the stretch goal. Once checking has passed, an analysis-stage
rewrite replaces each quantity record by its `v` field, so units cost
nothing at run time. This needs W4 as well.

**Done in M5:** analysis hooks (`hook analysis_record`, `hook analysis_field`,
also `analysis_datum` and `analysis_app`) run once, in a round of their own
after the analysis stage's final round, over the program as analyzed then (run
`analysis-hooks`). Every check has decided and every node has its
attributes, so a hook can change the representation the checks read.
Calc's hooks replace a record with a `kg` field by its `v` field's
expression, `q.v` by `q`, and an exponent read (`(s^2).s`) by its
constant. A field read that is not constant is left alone; it is inside
a record the record hook drops. `kinematics.calc`'s IR has no record
left (172 lines → 90), and `vectors.calc` keeps only its vectors and
matrices, of `double`s (`calc_units_erased`).

---

## 5. Feature Matrix

**O** = organic (a target program needs it), **C** = coverage (exercised
on purpose).

| Workbench feature | Where in Calc | O/C |
|---|---|---|
| Grammar replacement, `reserve`, priorities | §2.2 | O |
| `Amb` + Tier 3 | juxtaposition, every program | O |
| Tier 2 (expansion-tier) pruning | tuples only as arguments | O |
| `syntax_rule`, `form_macro` | definitions, `sum(i, a, b, e)` | O |
| Hygiene | `sum`'s loop variable vs the program's `i` | O |
| `analysis_macro` + contour cloning | `x^n`, `sum` with constant bounds | O |
| a primitive's IFA check, constant-demand splitting | units (§4.2) | O |
| `prim … c_call` with a transfer | `sqrt`, `sin`, `exp` from libm (W1) | O |
| `using syntax` | `matrix { … }` | C |
| `hook module_begin` | print each top-level expression's value (dropped in M4: `println`, which prints units, was enough) | — |
| `provide`, `allow declarations` | the interface | O |
| `import` / `export`, stdlib | `std/units.calc`, `std/vec.calc` | O |
| Explorer | the walkthrough (M4) | O |
| LSP, AOT | target programs (M4: `calc_aot_*`, `calc_lsp_*`) | C |

---

## 6. Workbench Work Calc Needs

Each item gets a minilang-only test, as Step 11's general fixes did.

**W1. `float64` through the workbench** (prerequisite, M0). Float
literals as datums; arithmetic and comparisons (IFA's numeric
coercions); printing; `c_call` return types (the `i64` in
`register_guest_prim_stx`'s `emit_llvm`) chosen from the transfer's result
type; `transfer_result_float64`, `analysis_is_constant_float64` and
`analysis_constant_float64`. This covers part of Step 14's F6 (non-`int64`
constants). Task list: §11.1.

**W2. Ambiguity between different shapes.** Tier 1 prunes it (§1). Calc
avoids it by design (§2.2). If that design fails anywhere, the fix is a
grammar annotation that keeps two productions' parses for Tier 2/3 instead
of choosing by greediness.

**W3. Probe cost.** Quadratic: two whole-program analyses per `Amb`
(§12.1). Budget: `poly.calc` and `vectors.calc` (expected 50–100 `Amb`s)
under 2 s. Candidates, with their status:
1. Prune at Tier 2 the alternatives whose expansion is obviously ill-typed
   (a numeric literal applied as a function: `2x` needs no probe).
   **Done in M1** (in `calc.lang`).
2. Copy each node of a probe's program once. **Done** (§1.2); sharing the
   subtrees a probe doesn't change is the rest of it (M2.2).
3. Probe all undecided `Amb`s at once with their first alternative, keep
   those the analysis accepts, and probe only the rest. **M2.1**: the
   change that makes the cost linear.
4. Attribute a failed probe's type error to the `Amb` it lies in, so one
   analysis decides many sites. Part of M2.1.

**W4. Analysis-stage output analyzed again** (the ROADMAP's first staging limit).
Needed for nested operator macros (§1) and for unit erasure (§4).
**Done for nesting (M3):** the analysis stage runs in rounds, analyzing the program
between them. An `analysis_macro` call whose arguments the round's analysis
has not seen (another macro just wrote them) waits for the next round; a
macro that needs every operand settled returns its call while
`analysis_is_final_round()` is `0`, and decides in the last round, which
runs when a round rewrites nothing more. Constant-demand splits come
first in each round. At most 16 rounds. Erasure is M5's (§4).

**W5. Per-contour disambiguation** (stretch). `g(h, y) = h y` called with
a function and with a number fails today (§1). Clone `g` per contour (as
The analysis stage already does for constants and record shapes), then resolve each
clone's `Amb`. Until then, Calc reports it in its own terms: `h is a
function in one call of g and a number in another`, not `0 of 2
alternatives valid`.

**Done in M5,** per call site rather than per contour: Tier 3 runs
before any contour exists, and a call site is what tells two uses apart
there. When an `exclusive` ambiguity has no valid reading, and it is in a
top-level `def` of a function whose every reference is a direct call (2
to 16 call sites), Tier 3 clones the function per call site
(`__w5_g_0`, `__w5_g_1`; a recursive call goes to its own clone), and the
rounds go on with each clone's copy of the ambiguity. A function called
from one place is split at its caller instead, whose clones then call it
from as many places (`k(h, y) = g(h, y)`). At most 4 splits per program.
A clone with no valid reading is reported as before, at the original
source. The clone decision is recorded (`amb-call-site`). The Calc-own
message is not needed: the program now works.

**W6. A record field's constant** (dropped). `analysis_field_constant_int64`
would let a `check` read exponents, but a `check` can't make IFA split
(§4.1). W10 replaces it.

**W10. `same_constant(a, b)`.** A workbench primitive that returns `a`.
Its IFA check raises a violation in any contour where `a` and `b` are not
one and the same constant, blaming whichever argument isn't constant. The
violation is what starts IFA's constant-demand splitting. Its message can
come from the language (`cannot add s and m/s`), by a third argument or a
Step 12 description. It is general: array lengths, matrix shapes, protocol
states. **Done** (§4.3); Calc's message comes from an analysis check (M3).

**W11. Constants in record fields.** **Done** (§4.3): records are
`clone_methods_per_cs`, so each contour makes its own creation set. No IFA
change was needed.

**W8. Quiet losers in Tier 2.** Diagnostics raised while expanding an
`Amb` alternative are kept with that alternative and reported only when
no alternative survives, as Tier 3 already does for probes (§1.1).

**W9. Building a call from phase 1.** A Meta-ABI function that makes a
core `app` node from a callee and arguments, so a language whose call
syntax is ambiguous needs no internal surface syntax (`call!`, §1.1).
Overlaps Step 14's list builders (FL-8). And an expansion that re-creates the
`Amb` it came from should be reported as a loop, not run until killed.

**W12. `*` on quantities** (M3, a spike first, §12.4). §4.1 left open
how `*` chooses between a number product and `qmul`. In Calc it is
unavoidable: `9.81 m` is a juxtaposition that lowers to a core `*` on a
number and a record, which IFA rejects. **Done (M3):** analysis-stage dispatch
(§12.4). A `prim` with a `transfer` and no `c_call` types a
`analysis_macro`'s pending calls; `transfer_result_argument`,
`transfer_argument_is_known` and `transfer_argument_has_field` write
such a transfer; a call the analysis stage leaves in place fails in code generation.
Calc's operators added `transfer_argument_is_number`,
`transfer_argument_is_int64`, `transfer_result_operator` and
`transfer_argument_error`, and its checks
`analysis_field_is_constant_int64` / `analysis_field_constant_int64`.
Tests `s16_w12_*` and `calc_units_*`.

**W13. Unreached code in Tier 3** (M4). A library function the program
does not call is never analyzed, so both readings of its juxtapositions
type-check, and every importer of `std/vec.calc` failed with
`unresolved syntax ambiguity`. **Done:** an `exclusive` ambiguity whose
valid readings the analysis never reached takes its first reading
(recorded as `unreached`), once nothing else is left to decide: from the
batch when it decides nothing more, or as a last resort after the probes.
The code is neither analyzed nor compiled. An unresolved caller makes its
callee look unreached, hence the wait. Tests `s16_batch_probe_unreached`,
`calc_vectors_unreached`.

**W14. What a name is bound to, in Tier 2** (M4).
`syntax_identifier_kind(e)` is `"bound"`, `"macro"`, `"primitive"` or `""`
for an identifier where it occurs, after the program's interface renames.
Calc's `jmul` drops the product reading of `println x` and `cos t`, which
only IFA rejected before. Also `transfer_result_field(k, f)` (a
placeholder that is field `f` of argument `k`, for `dot`).

**W7. Tier 3's neutral `0`.** A probe replaces the other `Amb`s by the
datum `0`, an `int64`. In a float program, `0 * x` with `x` a float may
type differently from the real alternatives (it depends on IFA's
coercions), and results depend on round order. Replace it with a typeless
hole, or fold into W3's second candidate, which needs no neutral value.

**Dropped in M5** (FC-41). Batch probing (W3) decides every `exclusive`
ambiguity without a stand-in. The neutral `0` is left only where an
ambiguity is probed alone (nested ones, a lone one), and no program in
the suite, nor any built to fail (`k = g f; u(t) = k t 1`, with `k`'s
ambiguity defined after its use), decides wrongly with it. A typeless
hole fails outright: IFA reports `expression has no type`.

---

## 7. Milestones

| | Scope | Done when |
|---|---|---|
| **M0** | W1, in minilang | float literals, arithmetic, printing, a libm `c_call` (`sqrt`) and the float `analysis_*` / `transfer_*` queries have tests; the goldens are unchanged |
| **M1** | W8, W9; `calc.lang` grammar, juxtaposition, definitions; `kinematics.calc` without units, `newton.calc` (§11.2) | both run; Tier 2 prunes silently; the explorer's **Parse** page shows each juxtaposition's probes; an `Amb` with no valid reading says why each one failed |
| **M2** | W3 (batch probing, shared subtrees); `^` unrolled by the analysis stage; `sum` as syntax; `poly.calc` (§12.3) | `poly.calc` unrolls (checked with `--dump-expanded`); a generated 100-`Amb` program runs in under 2 s |
| **M3** | a spike on W12 (`*` on quantities, §12.4), then units (§4.2; W10 and W11 are done), the language's message for a dimension mismatch, `kinematics.calc` with units, `_bad` twins | `kinematics_bad.calc` fails at compile time with `cannot add s and m/s`. **Done** (FC-22–FC-29) |
| **M4** | `vectors.calc` (its `2 v` uses M3's W12 decision), `matrix { … }`, the interface, stdlib, AOT, LSP; a Calc walkthrough in [EXPLORER.md](EXPLORER.md) and a tutorial page | all target programs pass under the JIT, AOT and the LSP; `--print-interface examples/langs/calc` lists only Calc's names. **Done** (W13, W14; FC-30–FC-36; [CALC.md](CALC.md)) |
| **M5** | stretch: W4 and unit erasure, W5, W7 | the twins above pass with records erased (checked in the IR). **Done**: compile time, erasure, W5; W7 dropped (FC-37–FC-41) |

Each milestone ends with its friction-log entries written (§10).

**C++ policy** (as Step 11 §6.2): no Calc-specific C++. W1–W11 are
general workbench changes, each justified by a friction-log entry and
tested in minilang. W8 and W9 are M1 work: Calc's grammar can't be
written cleanly without them.

---

## 8. Alternatives Considered

- **Integers or rationals instead of floats.** Avoids W1, but a physics
  calculator on integers is not convincing, and W1 is work every language
  needs.
- **Julia's rule: only a numeric literal may be an implicit
  coefficient.** No ambiguity, no Tier 3, and so none of the point.
- **Right-associative juxtaposition** (`sin cos x` as `sin(cos x)`).
  Conflicts with `a b c` as a product of three. Could itself be left
  ambiguous for Tier 3, at a cost; revisit after W3.
- **An embedded query language in MLite** (the other candidate). Shows
  cross-language modules and interfaces better, but meets the Step 12.5
  leftovers first and exercises neither GLR nor Tier 3. A good Step 17.

---

## 9. Open Questions

1. Is a Tier-3 probe sound for unreachable code? An uncalled function's
   parameters have no type, so both readings may "pass". Calc should
   report that as ambiguous rather than pick one; check what IFA does.
   **Answered in M1:** both readings pass, and Tier 3 now reports it as
   ambiguous unless resolving another `Amb` makes the code reachable
   (FC-10). A function that no program calls stays ambiguous: Calc should
   say so in its terms (M3's messages).
2. Should `print` show units (`19.81 m/s`) through a guest formatter in
   `std/units.calc`, or should the workbench's printer call a
   language-supplied function for records?
3. How should a type error inside a probe be shown? Today it is hidden
   (`QuietStderr`) and kept only in the record; when every alternative
   fails, the user needs the reason each one failed. **Answered in M1:**
   each reading's note gives its reason (M1.5); FC-11 asks for them in the
   language's terms.

---

## 10. Friction Log

Same format as [STEP11_DOGFOOD_LANG.md §7](STEP11_DOGFOOD_LANG.md),
numbered **FC-1…**, written at the end of each milestone.

### M0: `float64` through the workbench (2026-12-02)

M0 is done as planned, with 25 tests. The deviations and what they
uncovered:

- **FC-1. IFA's builtin type `Sym`s are made per analysis.** The first
  version of M0.4 captured `sym_float64` when the `prim` was declared; it was
  null then, and the first call crashed in `make_abstract_type`. The
  default transfer now looks the type up when it runs. Any C++ handler that
  closes over a builtin `Sym` has the same trap.
- **FC-2. A folded constant passed to a function is rejected** (fixed
  since: `g(sqrt(4.0))` folds and runs; predates M0). `g(isq(3))`, where `isq`'s transfer returns
  `transfer_result_constant_int64(…)` and `g = fn(x) => x`, fails with
  `illegal call argument type 'function'`; `isq(3) + 1` works. Floats
  behave the same. Calc will hit it once `sqrt(4.0)` folds inside a
  function call, so it is a W-item candidate for M2.
- **FC-3. Macros had no way to build a float literal.** `syntax_int64`
  exists; an analysis macro that folds a float constant needs the float
  form, so M0 adds `syntax_float64(v)` (negative values become
  `(0.0 - v)`, since minilang has no unary minus).
- **FC-4. The record lost float digits twice.** `attr.constant` was
  declared `INTEGER`, whose affinity turns `2.0` into `2`; the column is now
  untyped. The explorer's JSON writer printed every REAL with `%.3f`
  (written for timings, which the page formats itself); it now writes the
  shortest round-trip text.
- **FC-5. Signatures cover `int64`, `float64` and `string`, not `bool`.**
  No C function Calc calls takes or returns one. A wrong argument count is
  reported when the call is lowered, with the message user functions
  already use (`wrong number of arguments to 'sqrt': expected 1, got 2`);
  a wrong type is an IFA type error at the argument.
- **FC-6. A transfer function's constant is the call's value.**
  `fsq(2.25)` prints `4.5` when the transfer folds to `2 × 2.25`, even though
  C's `sqrt` would return `1.5`: IFA emits the constant instead of the
  call. Integers already behave this way; a folding transfer must compute
  what the C function computes.
- **FC-7. Out of scope, as planned:** a list cannot hold a `float64` (list
  cells are `int64`), and minilang has no unary minus (`-1.5`, like `-1`,
  is a syntax error).

### M1: the grammar and juxtaposition (2026-12-02)

M1 is done: [`calc.lang`](../examples/langs/calc.lang) (≈130 lines, no
C++), `kinematics.calc` (without units) and `newton.calc` run, with 17
tests. What it took:

- **FC-8. Templates are parsed when the macro runs, with the grammar
  active then.** The plan assumed that macros declared before the grammar
  block parse their templates as minilang (§1.1 said so); `syntax_rule`
  templates, too, are parsed at expansion, with Calc's grammar. So
  `pow($a, $b)` came back as a juxtaposition and `(1.0 * $a) / $b` as
  another `divide`, which expanded until the depth limit (64). The fixes
  are in the language, not the workbench: `syntax_call` for calls, and a
  core production reached only as a start symbol (`fdiv`) for `/`. A
  language that lowers an operator to itself needs this trick; it should
  be documented with the macro API (or templates should name their
  grammar, as `syntax_parse` names its start symbol).
- **FC-9. `syntax_call`'s tuple test looked one level too shallow.** A
  tuple's commas are in its `(',' expr)+` group, not under the tuple
  itself; the first version passed `(5, 2)` as one argument.
- **FC-10. Tier 3 gave up on two valid readings in the first round**
  (§1.2): fixed in `resolve_ambs_tier3_impl`, which now defers those to the
  next round. No existing test changed.
- **FC-11. A failing reading's message comes from the probe's program,
  with the other ambiguities set to `0`.** `f a f a` explains itself
  through its innermost ambiguity, `in 'f a': as binop: invalid operand in
  'jmul': function 'f'; as app: illegal call argument type 'f'`, which is
  right but reads like the compiler's internals. M3's units checks and W5
  will want messages in the language's terms (§9, question 3).
- **FC-12. W9's loop guard compares leaves, per alternative.** An `Amb`
  that contains every leaf of the alternative being expanded, with the
  same alternatives, is a loop. Comparing with the whole `Amb`'s leaves
  missed it: each alternative has its own copies of the leaves. The error
  is always reported, even when another reading survives: a loop is the
  language's bug, not a losing reading.
- **FC-13. A loser's errors were noise; now they are notes.** With W8,
  `2 (3, 4)` reports `no reading of '2 (3, 4)' is valid` with `as jmul: a
  tuple is not a number` and `as jcall: a number is not a function`.
  `macro 'm' failed` follow-ups are dropped from the notes.
- **FC-14. `k(1, 2)` with `k` a number** is a call by Tier 2 (the tuple
  rules out the product), so the error is IFA's `illegal call argument
  type 'k' illegal: int64`, not one from Calc. M3's message work covers it.
- **FC-15. Rewriting a tree copied it once per level** (found while
  revising M2–M5, fixed with that revision): `replace_ambs_map`,
  `rewrite_redirected_calls` and two analysis-stage rewrites cloned a node deeply
  and then rewrote its children, copying them again. §1.2 has the numbers.

### M2: probes in linear time, `^` and `sum`

- **FC-16. Batching needs the language's promise** (M2.1). Proving that
  an ambiguity's other readings fail cannot be batched soundly under IFA's
  merging, so the plan's version (flip what the errors blame, accept the
  first program that passes) would pick silently when two readings both
  type-check. `core(…, exclusive)` makes that the language's claim; an
  unmarked `Amb` is probed as before.
- **FC-17. A wrong reading upstream blames a right one downstream.** In
  the first batch, `a a` read as a call gives `y_{i-1}` no type, and IFA
  reports `f(y_{i-1})` on the next line. Dropping an `Amb` that runs out
  of readings, instead of ending the batch, and deciding the rest in the
  next round settles a 100-line chain in 4 analyses.
- **FC-18. Unreached code passes either way.** A batch must not decide an
  ambiguity in a function its program never calls (`u(t) = g t` with no
  call of `u`): both readings type-check. Only readings IFA gave a type
  are decided; the rest are probed singly and reported (§9, question 1).
- **FC-19. An analysis macro hides its arguments' bodies from Tier 3.**
  Tier 3 runs before the analysis stage, when `fast_sum(lo, hi, fn(i) => f i)` does
  not call its lambda, so `f i` type-checked either way. The form now
  passes `__f(lo)` too, a witness `fast_sum` drops. A workbench fix would
  let an analysis macro declare that it calls an argument.
- **FC-20. Juxtaposition is left-associative, and paper is not.**
  `k fact(k - 1)` is `(k fact)(k - 1)`, and `2 sin x` is `(2 sin) x`.
  Making it right-associative breaks `a b c` = `(a b) c` only for calls of
  calls; open for M5's notation review.
- **FC-21. `syntax_call`'s arguments were found by node name.** The
  collectors look for `expr` nodes, and expansion unwraps a one-argument
  list, so `fast_pow((b, e))` lost both arguments ("expected 2, got 0").
  The list is now a `__call_args` node whose non-terminal children are
  the arguments, read by the bridge and by `syntax_argument`.

### M5: compile time (2026-12-03)

- **FC-37. Finalizers, not copying, made the analysis stage slow.** FC-34 blamed
  the copies each macro step makes. A profile showed garbage collection
  instead: every `SyntaxObj` had a finalizer (to free its `std::string`s,
  scope vector and property map), so each dead node and everything it
  pointed to survived one more collection, and the finalizers themselves
  ran: 455 ms of marking and 172 ms of finalizing out of 1.4 s for
  Calc's imports. A node now owns no `malloc` memory: its strings are
  interned (`syntax::Str`), its scope set is an interned, hash-consed
  `ScopeSet` (adding or flipping a scope is memoized, equality is a
  pointer comparison), and its origins and properties are in GC memory.
  It needs no finalizer. Imports 1.4 s → 0.68 s, `vectors.calc` 4.0 s →
  1.4 s, `kinematics.calc` 1.34 s → 0.70 s; goldens unchanged.
  (Pre-growing bdwgc's finalizer table, the first guess, changed nothing.)
- **FC-38. Every process rebuilt the same grammar tables.** Building
  DParser's tables was 70% of an empty Calc program. They are now cached
  on disk (`~/.cache/langwb/grammars`, `LANGWB_GRAMMAR_CACHE`), one file
  per grammar, keyed by the grammar's text and this binary's size and
  modification time, written atomically. An empty Calc program 0.34 s →
  0.16 s; `make test` 47 s → 14.5 s (the tests use a private cache
  directory).
- **FC-39. Erasure needed a pass after the last decision, not a
  macro.** The plan (§4) had an analysis-stage rewrite erase records. An analysis-stage
  macro cannot: in the final round the checks are still deciding, and
  the code they write (`{ v: …, m: __qa.m + __qb.m, … }`) has no
  attributes yet, so erasing then would drop `even_exp`'s check with
  its record, or misread a new node. The hooks run after the final
  round, over an analyzed program. Two smaller surprises: a `.lang`'s
  declaration bodies after its `grammar` block are parsed with the
  language's grammar (Calc has no `f()`), so the hooks sit before it;
  and `for_syntax` helpers cannot call each other in a cycle, so the
  record search is one recursive helper. The extra analysis costs about
  0.15 s on `vectors.calc`.
- **FC-40. W5 is per call site, not per contour.** The plan said "clone
  `g` per contour". Tier 3 runs on the syntax stage's output, before the analysis
  that makes contours, and its probes fail as a whole (the reading that
  suits one call is a type error in the other), so there is no contour to
  read. A call site is a syntactic stand-in that is good enough: each
  clone is probed (or batched) on its own. Contour cloning in the analysis stage
  merges nothing back, so two calls that want the same reading keep two
  copies of the function.
- **FC-41. W7 had no case left.** See W7: batch probing removed the
  stand-in where it mattered, and a typeless hole is not something IFA
  accepts.

### M4: vectors, the stdlib, the tools (2026-12-03)

- **FC-30. A library's unused functions failed its importers.** Both
  readings of `norm v` in an uncalled `unit(v)` type-check, so importing
  `std/vec.calc` reported `unresolved syntax ambiguity` (FC-18 had chosen
  to report). For an `exclusive` ambiguity in unreached code either reading
  is safe: it is neither analyzed nor compiled. W13.
- **FC-31. `println(norm v)` cost nested probes.** `println(…)` is a
  juxtaposition, and its product reading (`qtimes(println, …)`) was
  rejected only by IFA, with the inner `norm v` probed again inside each
  reading: 78 single probes, 18.8 s for `vectors.calc`. Tier 2 now drops
  the product reading of a macro or primitive name (W14): 2 batch runs,
  2.8 s.
- **FC-32. A placeholder must be exact in kind.** The analysis macros
  choose number, quantity or vector arithmetic by the operand's kind, so
  `dot`'s placeholder is a component (`transfer_result_field`), not a
  guess. Within a kind it need not be exact: units are read in the final
  round only.
- **FC-33. Vectors of quantities came free.** The vector lowering writes
  `qtimes` and `qplus` calls on the components rather than core
  operators, and the analysis stage's rounds (W4) lower those: `(6.0 m, 4.5 m)`
  needed no code of its own.
- **FC-34. Compile time is the analysis stage's copying.** Every macro step flips
  its intro scope over its whole input, and each round copies the
  program: `add_scope` and `clone` dominate a profile of the imports
  alone (1.4 s, against 0.4 s for an empty program). Lazy scope
  propagation, as Racket does it, would fix it; open for M5. (M5's
  profile said otherwise: FC-37.)
- **FC-35. A syntax extension is a name.** `matrix` was "unknown syntax
  extension" in programs until `provide` listed it, as MLite does with
  `power`: the interface seals extensions too.
- **FC-36. Analysis-stage rounds were labelled `clone-round`.** A round run for
  W4 now records `analysis-round <n>`.

### M3: units (2026-12-02)

- **FC-22. Constants made during analysis had no type hierarchy.** A
  transfer's folded constant (`make_const_i64_type`) was not in IFA's
  type hierarchy, so a recursive Calc function passed one and failed with
  `illegal call argument type 'f'`. The bridge now calls
  `build_type_hierarchy()` after making one, as IFA's `make_constant` does.
- **FC-23. An analysis macro read another's placeholder.** `qplus` read the
  exponents of `3.0 m / s` while `qdiv` was still pending, and its
  placeholder (the quantity argument) said `m`: "cannot add s and m".
  This is W4, done for nesting: calls whose arguments the round's
  analysis has not seen wait, and checks wait for the final round
  (`analysis_is_final_round`).
- **FC-24. Splits must precede W4's rounds.** A round's expansion made
  without the constants a macro demanded (`x^n` in `p(x, n)`) is dropped
  when the demand splits the function; keeping it, and moving on, lost
  the split.
- **FC-25. A placeholder transfer must not depend on what is not yet
  known.** `fast_pow`'s transfer chose `int64` while the exponent was the
  constant 3 and `float64` once it was {2, 3}, and IFA kept both:
  "expression has mixed basic types". Its result now depends on the
  base's type only.
- **FC-26. Waiting serializes Tier 3's batches.** A transfer that waited
  for both operands reported `function 'f'` only once the other operand
  had a type, which came from the previous line's reading: 35 batch runs
  for 102 ambiguities. An operand that is known and is neither a number
  nor a quantity is now an error at once: 4 runs.
- **FC-27. Every macro carried every helper.** Each macro and transfer
  was wrapped in all of the language's `for_syntax` helpers, and
  expanded with them: Calc's startup went from 0.18 s to 1.14 s. Only the
  helpers a body names (directly or through another helper) are wrapped
  now: 0.32 s, and the 102-ambiguity program 1.2 s. The goldens change in
  node ids and JIT order only.
- **FC-28. Tier 3 labelled readings by core form.** Both `jmul` and
  `jcall` now lower to calls, so both readings said `as app`. A reading
  written by a form macro is labelled by that form.
- **FC-29. "macro 'qplus' failed" after the macro's own message.** A
  macro that reports its error (`syntax_error`) no longer gets the
  generic second line.

---

## 11. Detailed Plan: M0 and M1

Tasks are in order; each ends with its tests passing and `make test`
green. Test names follow `tests/run_tests.sh` (`s16_…` for workbench
changes tested in minilang, `calc_…` for Calc). Sizes: **S** is under a
day, **M** a few days.

### 11.1 M0: `float64` through the workbench

Everything is tested in minilang. MLite, whose grammar is replaced, is
unaffected unless it opts in.

| # | Task | Where | Size |
|---|---|---|---|
| M0.1 | **Float literals.** Minilang's grammar gains `"[0-9]+\.[0-9]+([eE][-+]?[0-9]+)?" core(datum)`. The `Datum` cases accept that form: `resolve_node` validates it, and `lower_expr` emits `if1_const(if1, sym_float64, text)` (the §1.1 spike). The error becomes `'…' is not a number literal`. | `bridge.cc` (two `CoreFormKind::Datum` cases); `Workbench::init_default_minilang` | S |
| M0.2 | **Printing.** `EvalValue::Kind::Float64` with a `double`. `classify_wb_type` maps `sym_float64` (and `IF1_NUM_KIND_FLOAT`) to it, and `emit_llvm_wb_value` calls a new `_CG_wb_emit_f64(double)`. The runtime prints the shortest text that reads back as the same double (`%.Ng` for N = 1…17, checked with `strtod`), always with a `.` or an exponent (`2.0`, not `2`), plus `inf`, `-inf` and `nan`. Floats inside lists stay out of scope: list cells are `int64` (`WB_TAG_*`). | `bridge.{h,cc}`, `src/runtime/langwb_rt.c` | S |
| M0.3 | **Equality.** `wb_eq` / `wb_ne`: `classify` gains a float class; int with float compares after coercion (`1 == 1.0` is `true`); emit `fcmp oeq` / `une`. | `workbench.cc` (`reg_eq`) | S |
| M0.4 | **C calls with a signature.** `prim sqrt c_call "sqrt" (float64) -> float64;` The parameter and result types are `int64`, `float64`, `string` or `bool`. Arguments are coerced at the call (`SIToFP` for an int passed as a float); the default transfer returns the declared type, and a type that can't be coerced is a type error at the call. Without a signature, behaviour is unchanged: arguments as they are, `i64` result. AOT links `-lm`, which its `clang` command lacks today. | `workbench.cc` (`decl_prim_*` rules, `register_guest_prim_stx`, `build_aot`) | M |
| M0.5 | **Analysis queries.** `NodeAttr` and `ContourAttr` gain `has_const_f64` / `const_f64`, filled by `extract_sym_attr` from `imm.v_float64`. New Meta-ABI primitives `attr_is_const_f64`, `attr_const_f64`, `attr_contour_is_const_f64` and `attr_contour_const_f64`, registered by a `reg_f64` helper whose transfer returns `float64`. They are exposed as `analysis_is_constant_float64`, `analysis_constant_float64`, `analysis_contour_is_constant_float64` and `analysis_contour_constant_float64`. Their phases come from the existing `attr_` prefix rule. **Check first** that IFA's generic C-call emission takes the return type from the result variable. If it doesn't, give these primitives an `emit_llvm`. | `attrs.h`, `bridge.cc`, `meta_abi.cc`, `workbench.cc` (rename table) | M |
| M0.6 | **Transfer queries.** `fa_arg_is_const_f64`, `fa_arg_const_f64`, `fa_emit_const_f64` and `fa_emit_f64`, exposed as `transfer_argument_is_constant_float64`, `transfer_argument_constant_float64`, `transfer_result_constant_float64` and `transfer_result_float64`. With M0.4, a libm primitive can fold constants (`sqrt(4.0)` is the constant `2.0`). | `meta_abi.cc`, `workbench.cc` | S |
| M0.7 | **The record and the tools.** The explorer's `attr.constant` holds a float (SQLite columns are dynamically typed). Each consumer shows floats: the explorer's Source view, `--dump-attrs` and LSP hover. | `sqlite_recorder.cc`, `src/explore/site/app.js`, `lsp.cc` | S |
| M0.8 | **W10, `same_constant`.** Done ahead of M0 (§4.3). | — | — |
| M0.9 | **Docs.** README *Known limits* and the tutorial's primitive table; `EXPLORER.md` reference §8 (`constant`); Step 15's name list (the new `analysis_*` / `transfer_*` names). | docs | S |

**Tests**:

| Test | Checks |
|---|---|
| `s16_float_literal` | `1.5`, `1e3`, `2.5e-1` print as `1.5`, `1000.0`, `0.25`; `1.` is a syntax error |
| `s16_float_arith` | `1.5 + 2`, `7 / 2.0`, `-1.5 * 2`, the comparisons; `0.1 + 0.2` prints `0.30000000000000004` |
| `s16_float_contours` | `let f = fn(x) => x * 2 in f(1.5) + f(2)` prints `7.0`, and `--dump-attrs` shows `f`'s two contours |
| `s16_float_eq` | `0.1 + 0.2 == 0.3` is `false`; `1 == 1.0` is `true`; `1.0 == "a"` is the usual operand error |
| `s16_float_record` | `{ v: 9.81, m: 1 }` prints as written |
| `s16_c_call_signature` | `prim sqrt c_call "sqrt" (float64) -> float64;` then `sqrt(2)` (an int, coerced) prints `1.4142135623730951`; `sqrt("a")` is a type error naming the parameter |
| `s16_c_call_unchanged` | MLite's `abs_i` / `clock_ticks` behave as before (`abs_i` with no signature) |
| `s16_analysis_f64` | an `analysis_macro` reads `analysis_constant_float64` of `2.5 * 2` as `5.0`, and per contour |
| `s16_transfer_f64` | a `sqrt` with a transfer folding constants: `--dump-attrs` shows `sqrt(4.0)` as the constant `2.0` |
| `s16_aot_float` | the `s16_c_call_signature` program built with `--aot` prints the same |
| `s16_record_float` | `explore --query "select constant from attr …"` returns `2.5` |

**Done when** the tests pass, the 34 goldens are unchanged, and the friction
log has M0's entries.

### 11.2 M1: the grammar and juxtaposition

| # | Task | Where | Size |
|---|---|---|---|
| M1.1 | **W8, quiet losers.** In the expander's Tier-2 block, collect the diagnostics of each alternative's `expand_node` (as Tier 3 does with `QuietStderr`). Discard them when some alternative survives. When none does, report each alternative's diagnostics as notes under one `no reading of '…' is valid` error. Record them on the `amb` rows. | `src/macro/expander.cc` (§2.6), the recorder's `amb_alternative` | S |
| M1.2 | **W9, building a call.** `syntax_call(callee, args)` returns a core `app` node whose arguments are the `expr` children of `args` (as `collect_call_args` reads them), or `args` itself when it is one expression. Scopes and location come from the callee. Also a guard: when expanding an alternative re-creates an `Amb` with the same span and the same alternatives, report `expanding 'jcall' re-creates the ambiguity it came from` instead of recursing. | `meta_abi.cc`, `expander.cc` | M |
| M1.3 | **`calc.lang`: grammar.** Starts from the §1.1 prototype: `expr`, `cmp` (`==`, `!=`, `<`, `<=`, `>`, `>=`, not associative), `sum`, `prod`, `jux` (`jmul`, `jcall`), `neg`, `pow`, `atom`; integer and float literals; tuples `'(' expr (',' expr)+ ')'`; `if … then … else`, `let x = e in e`, `fn(params) => e`; statements `name = e;` and `name(params) = e;`. Keywords are `reserve`d. | `examples/langs/calc.lang` | M |
| M1.4 | **`calc.lang`: lowering macros**, declared before the grammar block where their templates are minilang. `jmul` rejects a tuple operand. `jcall` rejects a numeric-literal callee (Tier 2, quiet by M1.1) and builds the call with `syntax_call`. `^` becomes `pow(a, b)`, a libm `c_call` with a signature (M0.4); analysis-stage unrolling is M2. `/` becomes `(1.0 * a) / b`. `neg` becomes `0 - a`. | `calc.lang` | S |
| M1.5 | **Why no reading is valid.** When Tier 3 finds no valid alternative, each alternative's note gives its probe's first type error (`as a call: 3 is not a function`; `as a product: f is a function`). The reasons are already in `amb_probe` rows; this shows them (§9, question 3). | `contour_clone.cc` (`resolve_ambs_tier3_impl`) | S |
| M1.6 | **Interface.** `provide print, println, sqrt, pow, true, false` (plus `sin`, `cos`, `exp`, `ln` as signatures), `allow declarations import, export`. | `calc.lang` | S |
| M1.7 | **Target programs.** `examples/calc/kinematics.calc` without units (M3 adds them) and `newton.calc` (below), with `.expected` files. | `examples/calc/` | S |
| M1.8 | **Measure.** For each target program: the `Amb` count, the probe count (`explore --query "select count(*) from analysis_run where purpose like 'amb-probe%'"`) and wall time. The numbers go into §1 as W3's baseline and set M2's budget. | this document | S |
| M1.9 | **Docs and log.** README's language list, Calc's grammar summary in §2.2, the friction log's M1 entries. | docs | S |

`newton.calc` (the M1 target that exercises calls of parameters):

```text
#lang calc
newton(f, df, x, n) = if n == 0 then x else newton(f, df, x - f x / df x, n - 1);
sq2(x) = x^2 - 2;
dsq2(x) = 2x;
print(newton(sq2, dsq2, 1.0, 6));   # 1.414213562373095
```

`f x / df x` is `(f x) / (df x)`. Juxtaposition binds tighter than `/`, and
IFA picks the call reading because `f` and `df` are only ever functions.
`2x` is a product without a probe (M1.4).

**Tests**:

| Test | Checks |
|---|---|
| `s16_tier2_quiet` | the §1.1 `jcall` / `jmul` program prints 17 and nothing on stderr |
| `s16_tier2_all_fail` | when every alternative fails to expand, one error with a note per alternative |
| `s16_syntax_call` | a minilang `form_macro` builds `f(1, 2)` with `syntax_call`; a template that re-creates its `Amb` is reported, not run forever (with a timeout) |
| `calc_juxt` | `k 2`, `k (2 + 1)`, `f (2 + 1)`, `f(4) + k(2) + 2k`, `a b c` give 6, 9, 4, 17, 70 |
| `calc_precedence` | `g t^2 / 2` is 45.0; `1/2x` with `x = 4` is 0.125; `-x^2` with `x = 3` is -9.0; `sin x^2` calls `sin` on `x^2` |
| `calc_tuple_call` | `h(x, y) = x - y; h(5, 2)` is 3; `k(1, 2)` with `k` a number is an error |
| `calc_no_reading` | `f a f a` reports why each reading failed (`g(h, y) = h y` used both ways works since M5: `calc_w5_*`) |
| `calc_probe_count` | `2x` produces no `amb-probe` run |
| `calc_kinematics`, `calc_newton` | the target programs' `.expected` |
| `calc_explore` | `explore --export` of `newton.calc` has a Parse page listing each juxtaposition with its probes |

**Done when** the tests pass, M1.8's measurements are in this document,
and the friction log has M1's entries.

### 11.3 Risks and Cuts

| Risk | Sign | Fallback |
|---|---|---|
| IFA's generic C-call emission ignores a `float64` result (M0.5) | a float query returns garbage | give the `reg_f64` primitives their own `emit_llvm` (S) |
| A signature grammar for `prim` conflicts with an existing declaration form (M0.4) | a parse error in `.lang` files that declare `prim`s | `transfer_result_float64` decides the result type, and Calc's stdlib coerces arguments (`sqrt(x) = c_sqrt(1.0 * x)`); log it |
| W9 needs more than one primitive | `syntax_call` can't produce a node the bridge lowers | keep the prototype's `call!` atom, `reserve`d, and log the leak in diagnostics |
| Tier-2 expansion of both readings at every level is exponential | `a b c d e f` takes seconds before any probe | measure in M1.8; memoize alternatives' expansions by node id (part of W3, pulled into M1) |
| Probes are too slow for `kinematics.calc` / `newton.calc` | over 2 s | pull W3's first candidate (Tier-2 pruning of obvious readings) further, then the second |

Cut from M1 if needed, in this order: `calc_explore`, the trig signatures
(M1.6 keeps `sqrt` and `pow`), tuples (single-argument calls only).

---

## 12. Revised Plan: M2–M5 (2026-12-02)

M2–M5 were sketched before M1; this revises them with what M1 found. M2
is planned in detail (§12.3). M3 starts with a spike (§12.4), as units did
(§4.1), because its central question is open. M4 and M5 keep §7's scope.

### 12.1 What M1 changed

| Finding | Where | Consequence for M2–M5 |
|---|---|---|
| Probes are quadratic in the program: two whole-program analyses per `Amb` | §1.2, and below | W3 is M2's first task, before `poly.calc` |
| Templates are parsed when the macro runs, with Calc's grammar | FC-8 | analysis-stage `^` and `sum` build their output with `syntax_call`, `syntax_float64` and hidden start symbols, not with surface templates |
| `syntax_call` reaches an analysis macro, and the analysis stage splits the caller by the constant | checked: `f = fn(n) => mk(n)` with `mk` building `twice(n)`; `f(20) + f(1)` is 42 | `^` can lower to an analysis-stage `fast_pow` directly |
| `sum(i, 1, 4, i^2)` is a juxtaposition (`sum` applied to a tuple), so no macro sees it as a call | grammar, §2.2 | `sum` becomes syntax: a reserved word with its own production |
| `9.81 m` lowers to a core `*` on a number and a record | M1's lowering | W12: how `*` chooses, decided by a spike before units (§12.4) |
| An `Amb` in code that only another `Amb` calls is probed too early | FC-10, fixed | none; M5's W5 builds on the deferral |

**How probes scale** (after the copy fix). Generated programs, `n` lines
of `y_i = …` after `a = 2; f(x) = x + 1;`:

| Program | `Amb`s | probes | IFA time in probes | wall time |
|---|---|---|---|---|
| `y_i = f a + a a`, 10 lines | 20 | 40 | – | 0.29 s |
| the same, 20 lines | 40 | 80 | 64 ms | 0.43 s |
| the same, 40 lines | 80 | 160 | 1,040 ms | 4.1 s |
| `y_i = f(a) + a * a`, 40 lines | 80 | 80 | – | 19.4 s |
| minilang, `def y_i = f(a) + a * a`, 80 lines | 0 | 0 | 0 | 0.13 s |

**After batch probing (M2.1).** The same programs, with Calc's
juxtaposition marked `exclusive`:

| Program | `Amb`s | batch analyses | single probes | wall time |
|---|---|---|---|---|
| `y_i = f a + a a`, 20 lines | 40 | 2 | 0 | 0.28 s (was 0.43) |
| the same, 40 lines | 80 | 2 | 0 | 0.39 s (was 4.1) |
| `y_i = f(a) + a * a`, 80 lines | 80 | 1 | 0 | 0.54 s (was 19.4) |
| `y_i = f a + a a + f(y_{i-1})`, 34 lines (a chain: each line uses the last) | 102 | 4 | 0 | 0.57 s |
| the same, 100 lines | 300 | 4 | 0 | 2.9 s |
| `kinematics.calc` | 10 | 2 | 12 | 0.26 s |
| `newton.calc` | 7 | 0 | 7 | 0.25 s |

The 100-`Amb` budget is met with room to spare. What still uses single
probes: ambiguities nested in another's readings (`a b c`, `f x / df x`'s
operands), which batches skip, and readings in functions that the batch's
program never calls (`kinematics.calc`'s `speed`), which a batch must not
decide (below).

At 80 `Amb`s, Tier 3 is 72% of the instructions (`callgrind`). Half of
that is IFA: every probe analyzes the whole program, so the work is
probes × program size. The rest is building each probe's program (a full
copy) and the garbage collections those copies cause. `f(a)` is an `Amb`
too (a call, or `f` times `(a)`), so every call in a Calc program costs
two probes today.

### 12.2 Milestones (revised)

§7's table holds the revised scope. In short:

- **M2: probes in linear time, then `^` and `sum`.** Batch probing (W3's
  third candidate) is the change that matters; shared subtrees remove the
  copies.
- **M3: a W12 spike, then units.** The spike picks how `*` reaches `qmul`
  (§12.4). Units then follow §4.2 with that choice, and `same_constant`
  gets the language's message.
- **M4** is unchanged, except that `vectors.calc`'s `2 v` uses M3's W12
  decision, so it cannot start before M3.
- **M5** adds W7 (the neutral `0`), which batch probing may remove: a batch
  probe has no other `Amb` to stand in for.

### 12.3 M2: probes in linear time, `^` and `sum`

| # | Task | Where | Size |
|---|---|---|---|
| M2.1 | **Batch probing (W3). Done.** Tier 3 must also show that an `Amb`'s other readings fail, and batching that proof is unsound: flipping one `Amb` changes the types that reach another through shared functions. So a language declares the promise instead: `core(…, exclusive)` on every reading's rule says at most one reading type-checks (Calc's `jmul` / `jcall`: no value is both a number and a function). For exclusive `Amb`s with no `Amb` nested in them, each round analyzes the program once with each at its first reading; an error whose node lies in a reading rules that reading out, and the next analysis tries the next. A reading that runs out drops out of the batch (a wrong reading upstream can make a right one fail), and is decided in a later round. Only readings IFA reached (gave a type) are decided; the others go to the single probes, which report them as ambiguous. Recorded as `amb-batch <round>:<n>` runs. | `parse.{h,cc}` (`exclusive`), `expander.cc` (marks the `Amb`), `contour_clone.cc` | L |
| M2.2 | **Shared subtrees. Deferred:** batching made the probe count linear (§12.1), so this is no longer needed for the budget. A probe's program shares every subtree that contains no replaced `Amb` with `cur`: `replace_ambs_map` copies only the path from the root to each replacement. Check first that nothing writes into a probe's tree (`analyze_syntax` takes it `const`; the analysis stage clones before rewriting). | `contour_clone.cc` | S |
| M2.3 | **Measure.** The §12.1 table again, plus a generated 100-`Amb` program; the numbers go into §12.1. | this document | S |
| M2.4 | **`^` unrolled. Done.** As planned, except that no `pmul` start symbol is needed (parenthesized operands parse as products), and `syntax_call` needed a fix (FC-21). `power` lowers to `syntax_call(fast_pow, (a, b))`. `fast_pow` is an analysis macro: with an `int64` constant exponent `n` (0 ≤ n ≤ 16) it binds the base once and builds `n − 1` products with core forms (`syntax_parse` from a hidden `pmul` start symbol, as `fdiv`, so no product is read back as a juxtaposition); otherwise it calls libm `pow`. `x^2` of an `int64` is then an `int64`; `x^0.5` and `x^n` with `n` unknown are `float64` (§2.2 gains this rule). | `calc.lang` | M |
| M2.5 | **`sum` as syntax. Done.** The form becomes `fast_sum(lo, hi, fn(i) => body, __f(lo))`, the last argument a witness for Tier 3 (FC-19); unrolled, it is `__f(lo) + … + __f(hi)`, and per-constant cloning unrolls each term's `^`. The loop's start symbol is `sloop`. `sum(i, lo, hi, body)` becomes a production `'sum' '(' ident ',' expr ',' expr ',' expr ')'` (`sum` reserved). Its form macro lowers to a `while` loop over a local accumulator, built from hidden start symbols; with both bounds `int64` constants and at most 16 iterations, an analysis macro unrolls it instead (`sum(i, 1, 4, i^2)` becomes `1 + 4 + 9 + 16` and folds to 30). `i` is bound hygienically: a body may use an outer `i` only through another name. | `calc.lang` | M |
| M2.6 | **`poly.calc`. Done** (0.94 s; every `^` unrolled). Polynomials as functions; Horner's rule for `p(x) = 3x^3 - 2x + 1`; `x^n` unrolling; `sum` with constant bounds; a derivative by a higher-order function (`deriv(f, x) = (f(x + h) - f(x - h)) / 2h`). With `.expected`. | `examples/calc/` | S |
| M2.7 | **Docs and log.** §2.2's `^` rule and `sum`; the friction log's M2 entries. | docs | S |

**Tests:**

| Test | Checks |
|---|---|
| `s16_batch_probe` | a minilang program with 20 exclusive `Amb`s of two kinds is decided by 2 `amb-batch` runs and no probes (done) |
| `s16_batch_probe_flip` | 20 `Amb`s whose first readings are all wrong: 2 batches, no probes (done) |
| `s16_batch_probe_unreached` | an exclusive `Amb` in a function nobody calls is still reported with both readings (done) |
| `calc_probe_scale` | a generated, chained 102-`Amb` Calc program runs in under 2 s, with a timeout (done) |
| `calc_pow_unroll` | `x^3` has no `pow` call in `--dump-expanded`; `x^n` with `n` a parameter called with 2 and 3 unrolls per contour; `x^0.5` calls `pow` |
| `calc_pow_types` | `2^10` is `1024` (`int64`); `2^0.5` is `1.4142135623730951` |
| `calc_sum` | `sum(i, 1, 4, i^2)` is 30 and unrolled; `sum(i, 1, n, i)` with `n` a parameter is a loop; a body using an outer `i` by another name |
| `calc_poly` | `poly.calc`'s `.expected` |

**Done when** the tests pass, `poly.calc` unrolls, the 100-`Amb` program
takes under 2 s, the goldens are unchanged, and the friction log has M2's
entries.

### 12.4 M3's spike: how `*` reaches `qmul` (W12)

Quantities are records (§4.2); a number times a quantity, a quantity times
a quantity and a number times a number must all be `*`. Candidates, each
tried on `kinematics.calc` with units and on a helper `area(w, h) = w h`
called with numbers and with lengths:

| | How | Per contour? | Cost |
|---|---|---|---|
| **A. Overloading by IFA dispatch** | `*` lowers to a call of `mul`, defined three times for `(number, number)`, `(number, Q)`, `(Q, Q)`; IFA's dispatch picks per contour (pyc's multimethods; `DISPATCH_AMBIGUITY` exists). The bridge needs a way to declare the overloads, a general workbench feature | yes | a bridge feature (M–L) |
| B. Analysis-stage dispatch | `*` lowers to an analysis macro that reads `analysis_has_type` per contour and emits `*` or `qmul` | yes, through analysis-stage cloning | nested operators need W4 (analysis-stage output analyzed again, §1) |
| C. Ambiguity as dispatch | `*` lowers to an `Amb` of `(a) * (b)` and `qmul(a, b)`, and Tier 3 picks | no: per site, so `area` fails until W5 | many more probes; needs M2.1 |
| D. Everything is a quantity | numbers are dimensionless records once units are imported | – | records everywhere; erasure (M5) becomes mandatory |

A is the one that shows the workbench's features working together
(dispatch, contours, constant splitting) without Calc-specific analysis,
and it is general: any language with overloaded operators needs it. B is
the fallback if the bridge cannot express overloads cheaply. **The spike
decides**, and records its numbers here, as §4.1 did.

**The spike (2026-12-02).** Both A and B were prototyped in minilang,
with the §4.3 quantities (`{ v, m, s }`, `same_constant` in `qadd`), on
these programs: `mul(6, 7)`, `mul(3, m)`, `mul(m, s)`, a shared
`area(w, h) = mul(w, h)` called with numbers and with lengths, a shared
`sq(x) = mul(x, x)` applied twice, `g t + v0` with `g` in m/s², and the
mismatches `9.81 m + 2.0 s` and `g t + t`. The code is not kept.

| | A. IFA dispatch | B. Analysis-stage dispatch |
|---|---|---|
| Prototype | functions named `mul__ov_nq` became overloads: first formal `must_implement_and_specialize(#mul)` as in V's prelude, parameters constrained to `anynum` or `object`; a call of `mul` sends `#mul` | `qtimes(a, b)` is an `analysis_macro` emitting `a * b`, `qscale(k, q)` or `qmul(a, b)` by `analysis_has_field(x, "m")`; its syntax-stage type comes from a `prim … transfer` of the same name |
| Numbers only, one quantity | pass | pass |
| One overload or macro reached from two sites | **fails in codegen** ("the attribute read is not a field of the receiver's type") or with "mixed basic types": a function reached by dispatch gets one contour, because langwb's cloning (the analysis stage) rewrites calls by name and never sees a dispatched call | pass |
| `area`, `sq` shared across numbers and quantities | fails, the same way | pass (12, 15): the analysis stage clones per contour |
| `g t + v0` | – | pass (22.62), in 0.16 s: the syntax stage, two transfer runs, the final analysis |
| Mismatches | caught | caught (`same_constant`), at compile time |
| Also needed | an overload that calls another top-level function loses its captures (a call through the dispatch symbol passes none); attributes for dispatched functions (`--dump-attrs` shows none); a declaration syntax | two transfer functions: `transfer_result_argument(k)` (the result is argument `k`'s value) and a query whether argument `k` is known yet and is a record |

**Decision: B.** A needs the analysis stage to clone what dispatch reaches, which is
the cloning B already gets for free; its other gaps (captures, attributes)
come on top. B's one trap was the syntax-stage placeholder: a pending
`analysis_macro` call is typed `int64`, so `.v` on `qtimes(3, m)` failed
before the analysis stage ran, and a transfer that answered before both arguments
had types committed to the number (IFA's result only grows), giving
"holds both a number and an object". The transfer must wait for both
arguments. **W12 is then:** `transfer_result_argument(k)`, a
`transfer_argument_is_known(k)` / `transfer_argument_has_field(k, name)`
pair, and an `analysis_macro` that a `prim … transfer` of the same name can
type (today the prim needs a `c_call`; it should not). M3 continues with
units on top of it.

### 12.5 Risks and cuts (M2)

| Risk | Sign | Fallback |
|---|---|---|
| A type error can't be attributed to an `Amb` (M2.1) | batches that fail but locate nothing | split the batch in halves (bisection: O(k log n) analyses) instead of falling back to one `Amb` at a time; not seen yet |
| Something writes into a shared subtree (M2.2) | a probe changes the program | keep M1's one copy per node; the batch alone made the count linear, so M2.2 is now optional |
| `sum`'s hygiene (`i` bound by a macro over a user body) | a body's `i` captured or unbound | bind `i` with the user's own identifier (it is the user's name), as `let` does; log it |

Cut from M2 if needed, in this order: analysis-stage unrolling of `sum` (keep
the loop), M2.2, `x^n` per-contour unrolling (keep constant exponents).
