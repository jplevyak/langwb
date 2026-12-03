# Step 16 — A Notation Language: **Calc**

> **Goal:** implement a second language, a small calculator for math and
> physics written the way people write it on paper, with **zero C++**
> under `examples/langs/`, and record every workaround and missing
> capability, as Step 11 did with MLite. MLite showed that the workbench can
> host a conventional language. Calc is chosen so that its central problem
> needs several features at once: GLR ambiguity, IFA-directed
> disambiguation, Stage-1 specialization, static checks, hygiene and the
> language interface.
>
> **Status: proposal (2026-12-02).** Nothing is implemented. §1 records
> what a prototype established on the current workbench; §6 lists the
> workbench work Calc needs.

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
| Stage-1 macros | `x^n` unrolls for a constant `n`; `sum(i, 1, n, e)` unrolls for constant bounds. |
| Contour cloning | Shared helpers are specialized per call (per exponent, per dimension). |
| `check call` | Units of measure: `t + v` with `t` in seconds and `v` in m/s is a compile-time error. |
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
`stage0` and `final`. **Consequence for Calc's grammar:** calls and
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

**Constants flow through records and arithmetic.** With MLite's `fast_pow`:

```text
fun qmul(a, b) = { v: a.v * b.v, m: a.m + b.m };
val x = qmul({ v: 2, m: 1 }, { v: 3, m: 1 });
val y = qmul({ v: 2, m: 3 }, { v: 3, m: 1 });
fast_pow(2, x.m) + fast_pow(2, y.m)    # 20, both unrolled
```

IFA knows `x.m` is 2 and `y.m` is 4, through two calls of one function.
That is what the units design (§4) rests on.

**Nested Stage-1 calls do not compose.** `fast_pow(2, fast_pow(1, 3))`
unrolls the inner call but leaves the outer one a loop: the Stage-0
analysis has no constant for the inner call's result, and Stage 1's output
is not analyzed again (a staging limit already listed in the
[ROADMAP](ROADMAP.md)). Any design where every operator is a Stage-1 macro
hits this on `a * b * c`.

---

## 2. The Language

### 2.1 A sample (`examples/calc/kinematics.calc`)

```text
#lang calc
import "std/units.calc";

g = 9.81 m / s^2
fall_time(h) = sqrt(2h / g)
speed(t) = g t

t = fall_time(20 m)
print(t)                 # 2.019 s
print(speed t)           # 19.81 m/s
print(sum(i, 1, 4, i^2)) # 30
```

`9.81 m` is a product of a number and a unit: units are ordinary constants
exported by `std/units.calc`, and need no syntax of their own. `g t` is a
product and `speed t` a call; Tier 3 tells them apart. The twin
`kinematics_bad.calc` adds `print(t + speed t)` and must fail at compile
time with `cannot add s and m/s`.

### 2.2 Grammar

Calc replaces the minilang grammar (`expr := …`), as MLite does, so the
`.lang`'s own macros after the grammar block are written in Calc.

- **Juxtaposition** is one production with two alternatives of the same
  shape, `expr atom`, lowered to `app` and to a product. An atom is an
  identifier, a number, a parenthesized expression or a tuple `(a, b)`. A
  tuple is valid only as arguments, so `f(x, y)` is a call by Tier 2.
- **Unary minus is not an atom.** `a -b` is a subtraction; `a (-b)` a product.
- **Precedence**, loosest to tightest: `+ -`, `* /`, juxtaposition, unary
  `-`, `^` (right-associative). As in Julia, juxtaposition binds tighter
  than `/`: `1/2x` is `1/(2x)`, and `g t^2 / 2` is the way to write it.
- **Definitions**: `name = expr` and `name(params) = expr` (statements;
  the `=` makes them unambiguous). `if … then … else …`, `let … in …`.
- `a b c` is `(a b) c`. `sin cos x` therefore needs parentheses (§8).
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
| `vectors.calc` | 2-D and 3-D vectors as records, `dot`, `norm`, `2 v` scaling by record shape, `matrix { … }` | a 2-D vector added to a 3-D one |
| `std/units.calc`, `std/vec.calc` | multi-file stdlib, `export`, the interface | — |

All of them run under the JIT, as AOT binaries and through the LSP, as
MLite's do.

---

## 4. Units of Measure

The design question of Step 16. Three options, given §1's facts:

| | **A. Exponents as constant fields** | B. Dimension in the record shape | C. A phase-1 unit checker |
|---|---|---|---|
| Representation | `{ v: 9.81, m: 1, s: -2, kg: 0 }` | `{ m1s_2: 9.81 }` (field name = dimension) | floats; units erased in Stage 0 |
| `*`, `/`, `+` | ordinary library functions `qmul`, `qdiv`, `qadd` in `std/units.calc` | Stage-1 macros that build the result's shape | ordinary float arithmetic |
| Checking | `check call qadd`: the exponents' constants must agree in every contour | shapes must match | phase-1 code infers dimensions itself |
| Works today? | yes, IFA folds the exponents (§1); needs one query (W6) | no: every operator is a Stage-1 macro, and nested Stage-1 calls don't compose (§1) | yes, but phase-1 code can't see across function calls |
| Uses IFA | yes, per contour | yes | no, which defeats the purpose |
| Run-time cost | records for every number with a unit | same | none |

**Recommendation: A first, then erase.** Every value with a unit is a
record, `qmul` adds exponents, and IFA proves them constant per contour;
`check call qadd` and `check call qsub` reject a mismatch with
`cannot add s and m/s`, naming dimensions in Calc's terms (Step 12).
Plain numbers stay floats; `*` on two floats must stay the primitive.
Because a product doesn't know its operands' types until analysis, each
`*` lowers to `qmul`, and float × float is a `qmul` overload chosen by
record shape. How to pick that overload is the M3 spike: a `stage1_macro`
(blocked on composition, W4), a Tier-3 `Amb` of the two lowerings (cost,
W3), or every number a quantity with all-zero exponents (cost at run time).

`sqrt` of a quantity halves its exponents, so `std/units.calc` wraps the
libm `sqrt` and `check call sqrt` rejects an odd exponent.

**Erasure** is the stretch goal and the synergy point. Once checking has
passed, a Stage-1 rewrite replaces each quantity record by its `v` field,
so units cost nothing at run time. This needs W4 as well.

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
| `stage1_macro` + contour cloning | `x^n`, `sum` with constant bounds | O |
| `check call` + contour queries | units | O |
| `prim … c_call` with a transfer | `sqrt`, `sin`, `exp` from libm (W1) | O |
| `using syntax` | `matrix { … }` | C |
| `hook module_begin` | print each top-level expression's value | O |
| `provide`, `allow declarations` | the interface | O |
| `import` / `export`, stdlib | `std/units.calc`, `std/vec.calc` | O |
| Explorer | the walkthrough (M4) | O |
| LSP, AOT | target programs | C |

---

## 6. Workbench Work Calc Needs

Each item gets a minilang-only test, as Step 11's general fixes did.

**W1. `float64` through the workbench** (prerequisite, M0). Float
literals as datums; arithmetic and comparisons (IFA's numeric
coercions); printing; `c_call` return types (the `i64` in
`register_guest_prim_stx`'s `emit_llvm`) chosen from the transfer's result
type; `transfer_result_float64`, `analysis_is_constant_float64` and
`analysis_constant_float64`. This covers part of Step 14's F6 (non-`int64`
constants).

**W2. Ambiguity between different shapes.** Tier 1 prunes it (§1). Calc
avoids it by design (§2.2). If that design fails anywhere, the fix is a
grammar annotation that keeps two productions' parses for Tier 2/3 instead
of choosing by greediness.

**W3. Probe cost.** Quadratic today (§1). Budget: `poly.calc` and
`vectors.calc` (expected 50–100 `Amb`s) under 2 s. Candidates, cheapest
first:
1. Prune at Tier 2 the alternatives whose expansion is obviously ill-typed
   (a numeric literal applied as a function: `2x` needs no probe).
2. Probe all undecided `Amb`s at once with their first alternative, keep
   those the analysis accepts, and probe only the rest.
3. Attribute a failed probe's type error to the `Amb` it lies in, so one
   analysis decides many sites.

**W4. Stage-1 output analyzed again** (the ROADMAP's first staging limit).
Needed for nested operator macros (§1) and for unit erasure (§4).
Entry criterion met by Calc, if §4's spike chooses a Stage-1 dispatch.

**W5. Per-contour disambiguation** (stretch). `g(h, y) = h y` called with
a function and with a number fails today (§1). Clone `g` per contour (as
Stage 1 already does for constants and record shapes), then resolve each
clone's `Amb`. Until then, Calc reports it in its own terms: `h is a
function in one call of g and a number in another`, not `0 of 2
alternatives valid`.

**W6. A record field's constant.** `analysis_field_constant_int64(e,
"m")` and its per-contour form, so `check call qadd` can read the
exponents of its arguments (§4 A). Small; part of Step 14.

**W7. Tier 3's neutral `0`.** A probe replaces the other `Amb`s by the
datum `0`, an `int64`. In a float program, `0 * x` with `x` a float may
type differently from the real alternatives (it depends on IFA's
coercions), and results depend on round order. Replace it with a typeless
hole, or fold into W3's second candidate, which needs no neutral value.

---

## 7. Milestones

| | Scope | Done when |
|---|---|---|
| **M0** | W1, in minilang | float literals, arithmetic, printing, a libm `c_call` (`sqrt`) and the float `analysis_*` / `transfer_*` queries have tests; the goldens are unchanged |
| **M1** | `calc.lang` grammar, juxtaposition, definitions, `print` hook; `kinematics.calc` without units, `newton.calc` | both run; the explorer's **Parse** page shows each juxtaposition's probes; W5's error reads in Calc's terms |
| **M2** | `^` and `sum` (Stage 1, hygiene), `poly.calc`; W3 | `poly.calc` unrolls (checked with `--dump-expanded`) and meets the time budget |
| **M3** | units (§4 spike, W6), `kinematics.calc` with units, `_bad` twins | the spike's decision written into §4; `kinematics_bad.calc` fails with `cannot add s and m/s` |
| **M4** | `vectors.calc`, `matrix { … }`, the interface, stdlib, AOT, LSP; a Calc walkthrough in [EXPLORER.md](EXPLORER.md) and a tutorial page | all target programs pass under the JIT, AOT and the LSP; `--print-interface examples/langs/calc` lists only Calc's names |
| **M5** | stretch: W4 and unit erasure, W5 | the twins above pass with records erased (checked in the IR) |

Each milestone ends with its friction-log entries written (§10).

**C++ policy** (as Step 11 §6.2): no Calc-specific C++. W1–W7 are
general workbench changes, each justified by a friction-log entry and
tested in minilang.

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
2. Should `print` show units (`19.81 m/s`) through a guest formatter in
   `std/units.calc`, or should the workbench's printer call a
   language-supplied function for records?
3. How should a type error inside a probe be shown? Today it is hidden
   (`QuietStderr`) and kept only in the record; when every alternative
   fails, the user needs the reason each one failed.

---

## 10. Friction Log

Same format as [STEP11_DOGFOOD_LANG.md §7](STEP11_DOGFOOD_LANG.md),
numbered **FC-1…**, written at the end of each milestone.
