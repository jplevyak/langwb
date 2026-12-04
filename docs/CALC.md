# Calc: Math Notation on the Workbench

Calc is a language for writing formulas the way they are written on paper:
`2x` and `g t` are products, `f x` and `sin x` are calls, `9.81 m / s^2`
is a quantity with a unit, and `2 v` scales a vector. The grammar can't
tell a product from a call, so the compiler decides from the types. Adding
seconds to metres, or a 2-D vector to a 3-D one, is a compile-time error.

This page has two parts. The first shows how to write Calc. The second shows
how [`calc.lang`](../examples/langs/calc.lang) implements it, with no C++,
for readers writing their own language after the [tutorial](TUTORIAL.md).
The design and its history are in [STEP16_CALC.md](STEP16_CALC.md).

---

## Part 1: Writing Calc

### Running a program

```bash
make
./langwb examples/calc/kinematics.calc          # run it (JIT)
./langwb build examples/calc/kinematics.calc -o kin && ./kin   # a binary
./langwb explore examples/calc/kinematics.calc  # see what the compiler decided
```

Editors get diagnostics, hover and go-to-definition from `langwb --lsp`. The
examples are in [`examples/calc/`](../examples/calc/), each with its
`.expected` output.

### Notation

A program is a list of definitions separated by `;`, and its last line is
its value.

```text
#lang calc
a = 3;
f(x) = x^2 + 1;
println(2a);                  # 6
println(f a);                 # 10
println(1/2);                 # 0.5
println(-a^2);                # -9
println(sum(k, 1, 10, k));    # 55
g = fn(x) => 2x;
if f a > 9 then g 5 else 0    # 10
```

- **Juxtaposition** is a product or a call, whichever type-checks: `2a` and
  `a b` multiply numbers, and `f a` calls a function. Juxtaposition binds
  tighter than `*` and `/` (`f x / df x` is `(f x) / (df x)`), and looser
  than `^` (`2x^2` is `2(x^2)`).
- **Precedence**, lowest first: `fn`, `if`, `let`; comparisons; `+` `-`;
  `*` `/`; unary `-`; juxtaposition; `^` (right associative); atoms.
- **`/`** always divides as floating point: `1/2` is `0.5`.
- **`x^n`** is multiplied out when `n` is a small integer constant (here
  `x^2` is `x * x`). Otherwise it calls `pow`.
- **`sum(i, lo, hi, body)`** is written out term by term when the bounds
  are constant and close, and is a loop otherwise.
- **Definitions**: `name = expr` and `name(params) = expr`. `fn(x) => e`,
  `if … then … else …` and `let x = e in e` are expressions.
- **Built-ins**: `print`, `println`, `sqrt`, `pow`, `sin`, `cos`, `exp`,
  `ln`, `dot`, and the `matrix` syntax. `langwb --print-interface
  examples/langs/calc` lists them.

Juxtaposition is left-associative: `f g x` is `(f g) x`, as `a b c` is
`(a b) c`. Write `f(g x)` for a call of a call.

### Units

[`std/units.calc`](../examples/calc/std/units.calc) defines the units `m`,
`s` and `kg`, and units built from them (`km`, `minute`, `hour`, `N`, `J`,
`W`, …). They are ordinary values, so `1.5 km` is a product:

```text
#lang calc
import "std/units.calc";
d = 1.5 km;
t = 12 minute;
println(d / t);          # 2.0833333333333335 m/s
println(2 N (3 m));      # 6.0 kg m^2/s^2
d + t                    # error: cannot add m and s
```

The error is found at compile time: the program prints nothing. `sqrt` of a
quantity halves its units (`sqrt(4 m^2)` is `2.0 m`), and an odd power is
an error.

### Vectors and matrices

[`std/vec.calc`](../examples/calc/std/vec.calc) has `vec2`, `vec3`,
`norm`, `unit`, `cross` and `rotation`. A vector's components may be
numbers or quantities.

```text
#lang calc
import "std/vec.calc";
p = vec2(1.0, 2.0);
q = vec2(4.0, 6.0);
println(q - p);          # (3.0, 4.0)
println(norm(q - p));    # 5.0
println(unit(q - p));    # (0.6, 0.8)
R = rotation(3.141592653589793);
println(R p);            # (-1.0000000000000002, -1.9999999999999998)
0
```

`2 v` scales, `v + w` adds, `v / 2` divides, `dot(v, w)` is the dot
product and `R v` multiplies by a matrix. A matrix is written with the
`matrix` syntax, rows separated by `;`:

```text
S = using syntax matrix in { [2, 0, 0; 0, 3, 0; 0, 0, 4] };
```

Mixing dimensions is a compile-time error: `cannot add a 2-D vector and
a 3-D vector`, `cannot multiply a 3-by-3 matrix and a 2-D vector`.

---

## Part 2: How `calc.lang` works

`calc.lang` is about 630 lines of declarations. These are the techniques
it uses, in the order a program meets them.

### 1. A grammar that leaves the choice to the types

Each precedence level is its own non-terminal, and juxtaposition has two
productions with the same right-hand side:

```text
jux   : jmul   core(passthrough, exclusive)
      | jcall  core(passthrough, exclusive)
      | pow    core(passthrough);
jmul  : jux pow;
jcall : jux pow;
```

DParser keeps both readings as an `Amb` node, and the workbench resolves
it in three tiers.

**Tier 2** expands each reading and drops one whose form macro fails. The
form macros `jmul` and `jcall` reject what can never be right: a number is
never a function (`2 x`), and a tuple is never a number (`2 (3, 4)`). A
name bound to a macro or a primitive (`println`, `cos`) is never a number
either; `syntax_identifier_kind(e)` says what a name is bound to.

**Tier 3** asks IFA which remaining reading type-checks. `exclusive` is
the language's promise that at most one reading can. With it, Tier 3
analyzes the whole program with every ambiguity at a reading, flips the
readings the type errors blame, and repeats. A program with 100
juxtapositions takes a handful of analyses instead of 200. A library
function the program never calls is never analyzed, so its ambiguities
keep their first reading.

**Per call site.** In `g(h, y) = h y`, `h y` is a call when `g` is
called with a function and a product when it is called with a number.
When no one reading suits every call, Tier 3 makes a copy of `g` for each
call site and decides each copy's `h y` on its own.

### 2. Operators chosen by type, after analysis

`a * b` multiplies numbers, scales a quantity or a vector, or multiplies a
matrix by a vector. Calc lowers it to a call `qtimes(a, b)` of an **Analysis-stage
macro**, which runs after IFA and reads each operand's type in its
context (per contour, cloning functions called with different types):

```text
analysis_macro qtimes =>
  let a = syntax_argument(syntax_form(), 0) in
  ...
  if is_vec(b) then ... { x: qtimes(a, b.x), y: qtimes(a, b.y) } ...
  else if has_unit(a) then ... the quantity's record arithmetic ...
  else cmul(a, b);     # a core `*`
```

Until the analysis stage rewrites it, the call needs a type, so a **type-only
primitive** of the same name gives one: a `prim` with a `transfer` and no
`c_call`. Its transfer function says what the call returns, and reports a
type error for operands that are neither numbers, quantities nor vectors,
which is how Tier 3 rejects `f * x` when `f` is a function:

```text
prim qtimes transfer =>
  let a = tkind(0) in let b = tkind(1) in
  if a == 5 then transfer_argument_error(0)
  ...
  else if a == 1 then (if b == 1 then transfer_result_operator("*") ...
```

The placeholder must give the right *kind* of value (number, quantity,
vector, matrix), since the macros choose their lowering by kind. A
transfer's results only grow across IFA's passes, so it waits
(`transfer_argument_is_known`) rather than guess.

**A repeated pure call is computed once.** `norm(v) * norm(v)` becomes
`let __qs = norm(v) in __qs * __qs` when `analysis_is_pure` says the call
has no effect and reads nothing that changes. The two operands are
compared by structure and by binding (each `v` must be the same `v`),
through the wrappers the grammar adds. A primitive counts as pure only
when its declaration says so (`prim sin pure c_call "sin" …`), and the
type-only primitives that stand for arithmetic are declared `pure`;
`println`'s is not.

### 3. Rounds, and checks that wait

A vector sum writes `qplus` calls on the components, and those need
another look. The analysis stage runs in **rounds**, with an analysis between them.
An analysis-stage call whose arguments were just written by another macro waits
for the next round. A macro that needs every operand final, such as the
unit check in `+`, asks `analysis_is_final_round()`. It returns its call
unchanged until the final round, the one after which nothing else
rewrites:

```text
analysis_macro qplus =>
  ...
  if has_unit(a) then
    (if analysis_is_final_round() == 1 then q_addsub(c, a, b, cadd, "cannot add") else c)
```

`q_addsub` reads each unit's exponents (`analysis_field_constant_int64`),
renders them (`m/s`), and reports a mismatch with `syntax_error` in Calc's
own words. `println` waits the same way, to print `2.019 s`.

### 4. A sealed interface

`provide` lists what programs see. `println` is the macro `qprintln`, and
the lowering's names (`qtimes`, `c_sqrt`) and the workbench's are hidden.
`allow declarations import, export` keeps programs from declaring
primitives or macros. The stdlib modules are Calc programs themselves.

### 5. Erasing the units

Once every check has passed, units have done their job. Two **Analysis-stage
hooks** run after the analysis stage's final round, over the analyzed program: a
quantity record becomes its magnitude, and `q.v` becomes `q`.

```text
hook analysis_record =>
  let r = syntax_form() in
  if has_unit(r) then field_value(syntax_children_named(r, "field_init"), "v", r) else r;
```

So `9.81 m / s^2` compiles to a `double`, and a quantity costs nothing at
run time.

### What it cost

Each workbench change Calc needed is in [STEP16_CALC.md](STEP16_CALC.md)
§6, and each surprise along the way is in its friction log (§10).
`kinematics.calc` compiles and runs in about 0.5 s and `vectors.calc` in
about 1.3 s, most of it the analysis stage and the analyses between its rounds.
