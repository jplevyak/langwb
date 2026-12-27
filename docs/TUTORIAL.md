# Tutorial: Build a Language with `langwb`

This tutorial builds **MLite**, a small ML-family language, in eight steps.
Each step is a `.lang` file of declarations: grammar rules, macros, checks,
primitives. None of it is C++. By the end, the steps add up to the language in
[`examples/langs/mlite.lang`](../examples/langs/mlite.lang), and the
MLite example programs run unchanged on it.

You will see how `langwb` lets a language author:

- replace or extend a grammar, and lower each rule to a small set of core
  forms (step 1);
- write macros in the language being defined (steps 2–4);
- share code between modules (step 5);
- write macros and static checks that read the results of whole-program
  flow analysis (IFA), and add C primitives (step 6);
- scope a syntax extension to one block (step 7);
- seal the language: choose what its programs can name and declare
  (step 8);
- get an ahead-of-time compiler, a language server and a compilation explorer
  without writing any more code (step 9).

Everything is in [`examples/tutorial/`](../examples/tutorial/):

| Step | Language | Program | Adds |
|---|---|---|---|
| 1 | `step1.lang` | `step1.mlite` | the grammar: `val`, `fun`, `fn`, `if`, `let`, calls, operators |
| 2 | `step2.lang` | `step2.mlite` | `case … of … end` over ADTs, as a `form_macro` |
| 3 | `step3.lang` | `step3.mlite` | `var`, `:=`, `while`, `do`, records; `for`, `unless`, unary `-` as `syntax_rule`s |
| 4 | `step4.lang` | `step4.mlite` | `\|>`, `and`, `or`, `not`, as `form_macro`s |
| 5 | (none) | `step5.mlite`, `list.mlite` | modules: `import`, `export` |
| 6 | `step6.lang` | `step6.mlite`, `checked.mlite` | `fast_pow`, `check call` (errors and warnings), C primitives, a `module_begin` hook |
| 7 | `step7.lang` | `step7.mlite` | `using syntax power in { a ** b }` |
| 8 | `step8.lang` | `step8.mlite` | `provide` and `allow declarations`: what programs can use |

Each step's language starts with `#lang` naming the step before it, so it
holds only what that step adds. A step's program prints what the step's
section below shows, and `tests/run_tests.sh` checks each against its
`.expected` file (`tutorial_step*` tests). The `tutorial_step8_is_mlite` test
runs the MLite programs on step 8's language. If a code excerpt here and a
file disagree, the file is right.

Build `langwb` first (`make`; see the [README](../README.md)), then run any
step from the repository root:

```bash
./langwb examples/tutorial/step1.mlite
```

A program's `#lang` is looked up next to the program first, and a `.lang`
file's own `#lang` next to that `.lang` file, so the steps find each other
from any working directory.

---

## Step 1: Replace the grammar

[`step1.lang`](../examples/tutorial/step1.lang) has no `#lang` line, so it
starts from `langwb`'s default language, minilang. Its one declaration is a
`grammar { … }` block:

```text
grammar {
  reserve 'else', 'end', 'fn', 'fun', 'if', 'in', 'let', 'then', 'val';
  expr := 'fn' '(' params? ')' '=>' expr                  right(0) core(lambda, bind=2, body=5)
        | 'if' expr 'then' expr 'else' expr               right(0) core(if, test=1, then=3, else=5)
        | 'let' 'val' "[a-zA-Z_][a-zA-Z0-9_]*" '=' expr 'in' expr 'end'
                                                                   core(let, bind=2, rhs=4, body=6, const)
        | expr add_op expr                                         core(binop, lhs=0, op=1, rhs=2)
        | expr '(' args ')'                               left(10) core(app, fn=0, args=2)
        | expr '(' ')'                                    left(10) core(app, fn=0)
        | "[0-9]+"                                                 core(datum)
        | "[a-zA-Z_][a-zA-Z0-9_]*"                                 core(ident)
        | …;
  stmt := 'val' "[a-zA-Z_][a-zA-Z0-9_]*" '=' expr        right(0) core(define, bind=1, rhs=3, const)
        | 'fun' "[a-zA-Z_][a-zA-Z0-9_]*" fun_rhs                  core(define, bind=1, rhs=2)
        | expr                                                     core(passthrough, inner=0);
  add_op  : '+' op_left(6) | '-' op_left(6);
  fun_rhs : '(' params? ')' '=' expr                      right(0) core(lambda, bind=1, body=4);
  …
};
```

The rules are [DParser](../dparser/) rules: `'fn'` is a keyword, a
double-quoted string is a regular expression, `?` makes an element optional,
`left(N)` / `right(N)` set rule priorities and `op_left(N)` an operator's. A program is a sequence of `stmt`s
separated by `;`, and its value is the value of the last one.

- **`:=` replaces a production; `+=` extends it.** Replacing `expr` and
  `stmt` means minilang's syntax is gone: `let x = 1 in x` is now a syntax
  error. Every declaration that comes after this block, in this file or in a
  language that builds on it, is parsed with the new grammar. Later steps
  write their macros in MLite.
- **`core(kind, role=index, …)` says what a rule means.** The workbench
  lowers every parse to a few core forms, and the indexes (counting from 0)
  say which of the rule's elements plays which role. `'if' expr 'then' expr
  'else' expr` is `core(if, test=1, then=3, else=5)`. The core forms are
  `let`, `letrec`, `lambda`, `if`, `app`, `binop`, `paren`, `record`,
  `field`, `datum`, `string`, `ident`, `seq`, `define`, `assign`,
  `set_field` and `while`; `passthrough` stands for its one child. `const`
  makes a binding immutable, so `val x = 1; x := 2` is rejected once step 3
  adds `:=`.
- **Reuse is allowed.** `params` and `args` are non-terminals minilang
  already defined, and the new rules use them.
- **Put operator priorities on one-token operator rules.** Write
  `expr add_op expr` with `add_op : '+' op_left(6)`, not a `left(6)`
  on the `expr` rule. The two kinds of priority do not mix (friction log
  [FL-2](STEP11_DOGFOOD_LANG.md)), and step 4's macro-lowered operators need
  the one-token form, so every operator uses it.
- **Reserve keywords.** DParser has no separate scanner, so without
  `reserve`, `if` also matches the identifier regex and `val if = 1` parses
  ([FL-4](STEP11_DOGFOOD_LANG.md)). Each step reserves the keywords it adds.
  Reserving the name of a workbench primitive (say `println`, to make it a
  statement) has a cost: the language's own later templates are parsed with
  its grammar, so they can no longer write `println(...)`. Give the keyword a
  rule that still names the primitive, `'println' expr core(app, fn=0,
  args=1)`, and write templates in that form.
- **Zero-argument functions need care.** A grammar alternative cannot be
  empty ([FL-5](STEP11_DOGFOOD_LANG.md)), so `fun f() = …` uses an optional
  `params?` as its binder, and a call with no arguments has its own rule,
  `expr '(' ')' core(app, fn=0)`.

[`step1.mlite`](../examples/tutorial/step1.mlite):

```text
#lang step1
fun fact(n) = if n == 0 then 1 else n * fact(n - 1);
val square = fn (x) => x * x;
fun is_even(n) = if n == 0 then true else is_odd(n - 1);
fun is_odd(n) = if n == 0 then false else is_even(n - 1);
println(int64_to_string(fact(5)));
println(if is_even(10) then "10 is even" else "10 is odd");
let val y = square(7) in y + 1 end
```

```bash
$ ./langwb examples/tutorial/step1.mlite
120
10 is even
50
```

`println`, `int64_to_string`, `string_concat`, `true` and `false` are
workbench primitives, available in every language (step 8 shows how a
language gives them names of its own). They are names, not keywords: a
name bound in the program (`fun println(s) = …`) shadows the primitive.
Top-level `fun`s can call each other in either order. A keyword is not a name:

```bash
$ ./langwb -e '#lang examples/tutorial/step1
val if = 1; if'
<input>:2:4: error: syntax error: 'if' is a reserved keyword
```

---

## Step 2: Pattern matching, as a macro

[`step2.lang`](../examples/tutorial/step2.lang) starts with `#lang step1`.
From here on, the language's own code is written in MLite.

Algebraic data types need no language code: `type Shape = Circle(r) |
Rect(w, h) | Unit;` is a workbench declaration in every language, and
`Circle(2)` builds a value. What MLite adds is the `case` syntax:

```text
grammar {
  reserve 'case', 'of';
  expr += case_expr core(passthrough);
  case_expr    : 'case' expr 'of' case_arms 'end';
  case_arms    : case_arm ('|' case_arm)*;
  case_arm     : case_pat '=>' expr;
  case_pat     : pat_int | pat_str | pat_ctor | pat_ctor_app | pat_var;
  pat_int      : "\-?[0-9]+";
  pat_str      : "\"([^\"\\]|\\[^])*\"";
  pat_ctor     : "[A-Z][a-zA-Z0-9_]*";
  pat_ctor_app : "[A-Z][a-zA-Z0-9_]*" '(' case_pats ')';
  case_pats    : case_pat (',' case_pat)*;
  pat_var      : "[a-z_][a-zA-Z0-9_]*";
};
```

`case_expr` has no `core(...)`, so it has no meaning of its own: a **form
macro** named after the non-terminal rewrites every `case_expr` into core
forms. Constructors and variables are told apart by their first letter,
which is unambiguous because these regexes apply only in pattern position.
A constructor's fields are patterns themselves, so `Rect(0, h)` and
`Some(Circle(r))` need no more grammar.

A `case` lowers to a chain of `if`s over two workbench primitives,
`variant_matches(m, "C", arity, "shown")` and `variant_field(m, "C", i)`:

```text
case s of Circle(r) => 3 * r * r | Unit => 1 end
  ==>
let val __m__ = s in
  if variant_matches(__m__, "Circle", 1, "Circle(r)") then
    let val r = variant_field(__m__, "Circle", 0) in 3 * r * r end
  else if variant_matches(__m__, "Unit", 0) then 1
  else match_failure()
end
```

A pattern inside a pattern adds to the arm's one test, and the names are
bound after it: `Some(Circle(r)) => r` becomes `if (if <it is a Some> then
<its field is a Circle> else false) then let val r = … in r end else …`. The
arms after it appear once, however deep the pattern.

The macro runs at compile time and works on syntax objects. Its helpers are
`for_syntax` declarations: compile-time functions, which may be recursive
and may call each other in any order. They use the syntax API (`syntax_…`
functions). Here is the macro, the fold over its arms, and the helper for
one arm. `case_test` builds a pattern's test (`0` if it has none, like `_`)
and `case_bind` wraps the body in its names; both walk the pattern:

```text
form_macro case_expr =>
  let val c = syntax_form() in
    syntax_template("expr", "let val __m__ = $1 in $2 end", syntax_child(c, 1),
                    case_arms_lower(syntax_children_named(syntax_child(c, 3), "case_arm")))
  end;

for_syntax case_arms_lower => fn (arms) =>
  if is_nil(arms) == 1 then syntax_parse("expr", "match_failure()")
  else case_arm_lower(head(arms), case_arms_lower(tail(arms)));

for_syntax case_arm_lower => fn (arm, acc) =>
  let val cp = syntax_child(arm, 0) in
  let val m = syntax_parse("expr", "__m__") in
  let val checked = case_check_names(syntax_children_named(cp, "pat_var"), nil()) in
  let val test = case_test(cp, m, 0) in
  let val body = case_bind(cp, m, syntax_child(arm, 2)) in
    if test == 0 then body
    else syntax_template("expr", "if $1 then $2 else $3", test, body, acc)
  end end end end end;
```

- `syntax_form()` is the form being expanded; `syntax_child(n, i)` is its `i`th
  element, in grammar order (`syntax_child(c, 1)` is the scrutinee, `3` the
  arms).
- `syntax_children_named(n, "case_arm")` is the list of the `case_arm` nodes
  under `n`, through the grammar's `('|' case_arm)*` repeater but not into
  an arm (a `case` inside an arm's body has its own). It is a `cons` list,
  walked with `head`, `tail` and `is_nil`.
- `syntax_template("expr", text, a, b, …)` parses `text` **with the current
  grammar**, MLite's, and puts `a` where `$1` is, `b` where `$2` is, and so
  on (up to `$9`; each value must be used). `syntax_parse("expr", text)`
  parses a template with no holes, and `syntax_replace(t, "__x__", node)`
  replaces one placeholder identifier.
- `syntax_production_is(n, "pat_int")` tests which rule a node came from;
  `syntax_text(n)` is its source text. Predicates such as
  `syntax_production_is` return `bool`, so they are conditions on their own.
- **Hygiene is automatic.** The `__m__` that the template introduces cannot
  capture a user's variable of the same name, and the user's `r` in an arm
  body is the `r` the arm binds. In the other direction, a free name in a
  language's template (`match_failure`, `true`, `println`) means the
  workbench's, even in a program that defines its own `match_failure`: the
  program's definitions are not in scope at the language. That also means a
  template cannot call a function the program defines. The constructors a
  program can see are visible to the language's templates, which is why
  `case` works on constructors the program imports.
- **Errors point at the user's code.** The macro copies each pattern's
  location onto the test it generates (`syntax_copy_location`, in the `case_at`
  helper), so an error about a pattern names the pattern:

```bash
$ ./langwb -e '#lang examples/tutorial/step2
type T = A(x) | B;
case B of A(x, y) => 1 | B => 2 end'
<input>:3:10: error: pattern 'A(x, y)' has 2 field(s); constructor 'A' has 1
```

[`step2.mlite`](../examples/tutorial/step2.mlite) defines `Shape` and an
`area` function over it, and matches integers with a `_` fallback:

```bash
$ ./langwb examples/tutorial/step2.mlite
12
12
one
11
```

`true` and `false` are literals in a pattern, not names (`case_is_bool`), and
a name is given once: `Rect(w, w)` is an error at the second `w`. A value that
no arm matches stops the program at run time (`no pattern matched the
value`).

---

## Step 3: Imperative forms, and declarative macros

[`step3.lang`](../examples/tutorial/step3.lang) adds mutable variables,
loops, blocks and records. These are grammar rules lowered straight to core
forms (`assign`, `set_field`, `while`, `seq`, `record`, `field`):

```text
stmt += 'var' "[a-zA-Z_][a-zA-Z0-9_]*" '=' expr          right(0) core(define, bind=1, rhs=3);
expr += "[a-zA-Z_][a-zA-Z0-9_]*" ':=' expr                right(0) core(assign, lhs=0, rhs=2)
      | field_lhs '.' "[a-zA-Z_][a-zA-Z0-9_]*" ':=' expr  right(0) core(set_field, obj=0, field=2, rhs=4)
      | 'while' expr 'do' block 'end'                              core(while, test=1, body=3)
      | 'do' stmts 'end'                                           core(seq, inner=1)
      | '{' fields '}'                                             core(record, fields=1)
      | …
```

`var` is `define` without `const`, so it can be assigned. A `var` that a
closure captures and that may be assigned afterwards (or by the closure) is
boxed, so the closure and the function that declared it share one variable,
as `make_counter` in the program shows.

A `let` with several bindings, `let val a = 2; val b = a * 10; fun f(x) =
x + b in f(a) end`, needs no macro. The right-recursive non-terminal
`let_tail` nests one `core(let)` or `core(letrec)` per binding.

`for`, `unless` and unary `-` are sugar over what exists, so they are
`syntax_rule`s: a pattern and a template.

```text
syntax_rule form for_e(_, $i:ident, _, $lo:expr, _, $hi:expr, _, $body:block, _) =>
  let val lo = $lo in let val hi = $hi in
    do var $i = lo; while $i <= hi do $body; $i := $i + 1 end end
  end end;

syntax_rule form unless_e(_, $c:expr, _, $body:block, _) =>
  if $c then 0 else do $body; 0 end;

syntax_rule form neg_e(_, $a:expr) => (0 - $a);
```

- `syntax_rule form for_e(...)` matches the elements of a `for_e` parse in
  order. `_` skips an element (here, the keywords), and `$name:class` binds
  one, checked against a syntax class: any non-terminal, such as `expr`,
  `ident` or `block`.
- The template is MLite, and hygienic: the loop's `lo` and `hi` cannot
  capture the user's, and `hi` is evaluated once.
- Use a `syntax_rule` when the rewrite is a fixed template, and a
  `form_macro` (step 2) when it depends on what the syntax looks like.
- A call macro (`syntax_rule name(...)`, `macro`, `analysis_macro`) is not a
  reserved word: where the program binds the name (a parameter, a `let`, or a
  definition earlier in the module or block), a call to it is an ordinary
  call. `fun g(fast_pow) = fast_pow(2, 3)` calls the parameter.

```bash
$ ./langwb examples/tutorial/step3.mlite
55
3
6
6
{ owner: "ada", balance: 6 }
21
```

---

## Step 4: Operators that need a macro

[`step4.lang`](../examples/tutorial/step4.lang) adds `x |> f`, `and`, `or`
and `not`. None of them is a core `binop`: `|>` builds a call, and `and` /
`or` must not evaluate their right operand when the left decides the
result. Each lives in its own non-terminal, with its priority on a one-token
operator rule, so a form macro can rewrite it:

```text
grammar {
  reserve 'and', 'not', 'or';
  expr += pipe_e core(passthrough) | or_e core(passthrough)
        | and_e core(passthrough)  | not_e core(passthrough);
  pipe_e : expr pipe_op expr;   pipe_op : '|>'  op_left(1);
  or_e   : expr or_op expr;     or_op   : 'or'  op_left(2);
  and_e  : expr and_op expr;    and_op  : 'and' op_left(3);
  not_e  : not_op expr;         not_op  : 'not' unary_op_right(8);
};
```

From lowest to highest, MLite's priorities are `|>` 1, `or` 2, `and` 3,
`==` / `!=` 4, comparisons 5, `+` / `-` 6, `*` / `/` / `%` 7, and prefix
`not` / `-` 8.

`x |> f(a)` means `f(x, a)`, so the macro has to look at the right-hand side:

```text
form_macro pipe_e =>
  let val c = syntax_form() in
  let val x = syntax_child(c, 0) in
  let val f = syntax_child(c, 2) in
    if syntax_core_form_is(f, "app") then
      if syntax_child_count(f) == 4 then           # f(a, …): insert x first
        syntax_replace(syntax_replace(syntax_replace(syntax_parse("expr", "__f__(__x__, __a__)"),
                                         "__f__", syntax_child(f, 0)),
                              "__x__", x),
                   "__a__", syntax_child(f, 2))
      else …                                     # f(): f(x)
    else …                                       # a plain f: f(x)
  end end end;
```

`a or b` becomes `if a then true else (if b then true else false)`. The
inner `if` makes sure `b` is a boolean too. A type error inside the
generated `if` would be confusing, because the user never wrote an `if`.
`syntax_describe(node, what)` tells the workbench what that condition is, so
the error is about the operator instead:

```bash
$ ./langwb -e '#lang examples/tutorial/step4
not 5'
<input>:2:0: error: operand of 'not' must be bool, got int64
<input>:2:0: note: in expansion of 'not'
```

```bash
$ ./langwb examples/tutorial/step4.mlite
10
ok
short-circuit
0
22
```

The `0` shows that `true or noisy()` never called `noisy`.

---

## Step 5: Modules

Step 5 adds no language code: `import`, `export` and `type` are workbench
declarations in every language. [`list.mlite`](../examples/tutorial/list.mlite)
is a module written in step 4's language:

```text
#lang step4
type List = Nil | Cons(head, tail);

fun fold_l(xs, acc, f) =
  case xs of
    Nil        => acc
  | Cons(h, t) => fold_l(t, f(acc, h), f)
  end;
…
fun range_acc(lo, i, acc) = if i < lo then acc else range_acc(lo, i - 1, Cons(i, acc));
fun range_l(lo, hi) = range_acc(lo, hi - 1, Nil);

export List, fold_l, rev_l, map_l, sum_l, range_l;
```

[`step5.mlite`](../examples/tutorial/step5.mlite) imports it:

```text
#lang step4
import "list.mlite";

val xs = range_l(1, 6);
println(xs);
println(xs |> map_l(fn (x) => x * x));
xs |> map_l(fn (x) => x * x) |> sum_l
```

```bash
$ ./langwb examples/tutorial/step5.mlite
Cons(1, Cons(2, Cons(3, Cons(4, Cons(5, Nil)))))
Cons(1, Cons(4, Cons(9, Cons(16, Cons(25, Nil)))))
55
```

- **Each module names its own language.** A step 6 program can import
  `list.mlite`, a step 4 module. Importing a module whose `#lang` matches the importer's does
  not load the language twice.
- **Names are private unless exported.** `range_acc` is not exported, so an
  importer gets `error: unbound identifier 'range_acc'`. Exporting a type
  exports its constructors. A `syntax_rule` can be exported too:
  [`examples/mlite/std/result.mlite`](../examples/mlite/std/result.mlite)
  exports `ok_or` while its helper `pick_ok` stays private.
- **`import "path"` is relative to the importing file.** Import graphs may
  share modules, like `expr_eval.mlite`'s imports of `result` and `option`;
  each module is loaded once.

---

## Step 6: Using the analysis

`langwb` compiles a program in stages:

```text
parse → syntax macros → IFA → analysis macros and checks → IFA again → LLVM
```

IFA is a whole-program flow analysis: it computes types and constant values
for every expression in every *contour* (an analysis context, roughly a
specialization of a function). Analysis macros and checks can read its
results. [`step6.lang`](../examples/tutorial/step6.lang) starts from step 4
and uses that.

Stages are not phases. Every macro, check and `for_syntax` body is
compile-time (*phase 1*) code; the stage says only whether it runs before IFA
(the syntax stage, syntax only) or after (the analysis stage, with the analysis). "IFA again" can
repeat in a few *rounds* when an analysis macro waits on a constant, and a
program that uses no analysis macro or check skips the first analysis
entirely. [SKETCH.md §4.4](SKETCH.md#phases-stages-rounds-and-re-expansion)
defines all four terms.

**An analysis macro: `fast_pow(b, e)`.** When IFA knows that `e` is a constant
from 0 to 8, the macro unrolls the power; otherwise it emits a loop:

```text
analysis_macro fast_pow =>
  let val c = syntax_form() in
  let val b = syntax_argument(c, 0) in
  let val e = syntax_argument(c, 1) in
    if analysis_is_constant_int64(e) and analysis_constant_int64(e) >= 0 and analysis_constant_int64(e) <= 8 then
      … let val t = b in t * t * … end …
    else
      … let val b = …; val e = … in do var r = 1; … while i < e do … end; r end …
  end end end;
```

`syntax_argument(c, i)` is a call's `i`th argument, and `analysis_is_constant_int64` /
`analysis_constant_int64` ask IFA about it. In
[`step6.mlite`](../examples/tutorial/step6.mlite), `fun cube(x) =
fast_pow(x, 3)` becomes `let val t = x in t * t * t end`. Use
`--dump-expanded` to see it. `fun pow_n(x, n) = fast_pow(x, n)`, called
with `n = 10`, stays a loop. The answer is per contour: a function called
only as `p(2, 3)` and `p(3, 3)` unrolls inside `p`.

**Static checks: `check call`.** `check call safe_div => …` runs on every
call of `safe_div` after the analysis and may reject it with
`syntax_error(node, message)`:

```text
check call safe_div =>
  let val d = syntax_argument(syntax_form(), 1) in
    if (analysis_is_constant_int64(d) and analysis_constant_int64(d) == 0)
       or zero_in_some_contour(d, 0, analysis_contour_count(d)) then
      syntax_error(d, "safe_div: divisor is always zero")
    else 0
  end;
```

`zero_in_some_contour` walks the contours (`analysis_contour_count`,
`analysis_contour_is_constant_int64`), so a zero passed through a helper is caught
too:

```bash
$ ./langwb -e '#lang examples/tutorial/step6
import "examples/tutorial/checked.mlite";
fun half(x) = safe_div(x, 0);
half(4)'
<input>:3:26: error: safe_div: divisor is always zero
```

A check sees what the analysis proves. When two calls of a helper share
a contour, one with `0` and one with `5`, the divisor is not a constant
there; the check's question (`analysis_is_constant_int64`) then asks for a
copy of the helper per constant argument, and the checks run again on the
copies. So `h(0) + h(5)` is an error too, with a note at `h(0)`. A divisor
that is simply not known until run time is left to the run-time half of
`safe_div`, which returns `Err`, so the program stays safe. `check call assert` rejects a condition that is `false` after
analysis, `assert(2 < 1, …)` as well as `assert(false, …)`, with
`analysis_is_constant_bool` and `analysis_constant_bool`.

A check may warn instead: `syntax_warning(node, message)` reports at
`node` and compilation goes on. `check call assert` warns of a condition
that is always `true`, which tests nothing:

```text
    else if (syntax_is_identifier(c) and syntax_text_is(c, "true")) or
            (analysis_is_constant_bool(c) and analysis_constant_bool(c)) then
      syntax_warning(c, "assert: condition is always true")
```

```bash
$ ./langwb -e '#lang examples/tutorial/step6
import "examples/tutorial/checked.mlite";
val n = 3;
assert(n > 2, "n is big");
0'
<input>:4:7: warning: assert: condition is always true
0
```

Checks also see the code analysis macros write. They run first on the
syntax stage's output; once every analysis macro has decided, they run
again, with a new analysis, on the nodes those macros made. So a call an
analysis macro writes is checked like one in the source:

```bash
$ ./langwb -e '#lang examples/tutorial/step6
import "examples/tutorial/checked.mlite";
analysis_macro per_item =>
  syntax_template("expr", "safe_div($1, $2)", syntax_argument(syntax_form(), 0), syntax_argument(syntax_form(), 1));
per_item(10, 0);
0'
<input>:5:13: error: safe_div: divisor is always zero
```

A language's checks skip what only its own macros wrote (`fast_pow`'s
loop, here): that code is the language's implementation, not the
program's.

`safe_div` and `assert` themselves are ordinary functions, so they live in a
module, [`checked.mlite`](../examples/tutorial/checked.mlite), not in the
`.lang` file: a `.lang` file holds declarations, not run-time code. The
checks find them by name.

**C primitives: `prim`.** A primitive calls a C function and tells IFA what
it returns with a *transfer function*:

```text
prim abs_i pure c_call "llabs" transfer =>
  if transfer_argument_is_constant_int64(0) then
    let val v = transfer_argument_constant_int64(0) in transfer_result_constant_int64(if v < 0 then 0 - v else v) end
  else transfer_result_int64();
prim clock_ticks c_call "clock" transfer => transfer_result_int64();
prim exit_with c_call "exit" (int64) -> void;
```

`abs_i(- 7)` is folded to `7` during analysis; other calls return an
`int64`. A primitive with a C signature needs no transfer function: its
result has the declared type, and arguments are checked and converted at the
call (an `int64` passed as a `float64` is converted):

```text
prim sqrt c_call "sqrt" (float64) -> float64;
prim slen c_call "strlen" (string) -> int64;
```

The types are `int64`, `float64`, `string` and `bool` (C's `bool`), and a
result may be `void`: such a call has no value, so it is a statement
(`exit_with(1); false`), and using its value is a type error. The `bool`
queries (`transfer_argument_is_constant_bool`, `transfer_argument_constant_bool`,
`transfer_result_constant_bool`, `transfer_result_bool`) and the `float64` queries
(`transfer_argument_is_constant_float64`, `transfer_argument_constant_float64`,
`transfer_result_constant_float64`, `transfer_result_float64`) fold such a
call the same way. A transfer function must be monotonic: if an argument can take more
values, the result may only take more values too. Debug builds check this.

`pure` after the name (`abs_i` above) says a call's value depends only on
its arguments and it has no effect, so `analysis_is_pure` may count the
call as pure (Calc uses this to compute a repeated call once). A primitive
without it may have effects, as `clock` and `exit` do.

A `prim` with a `transfer` and no `c_call` is a type only: it types the calls
of an `analysis_macro` of the same name before the analysis stage replaces them (a pending
`analysis_macro` call is otherwise an `int64`). `transfer_result_argument(k)`
passes argument `k`'s value through, `transfer_argument_is_known(k)` says
whether the analysis has reached it yet, and
`transfer_argument_has_field(k, "f")` whether it may hold a record with the
field `f`. Wait until the arguments are known: a result only grows, so an
early answer cannot be taken back. A call the analysis stage leaves in place is an
error.

```text
prim qtimes transfer =>
  if transfer_argument_is_known(0) == 0 then 0
  else if transfer_argument_is_known(1) == 0 then 0
  else if transfer_argument_has_field(0, "m") == 1 then transfer_result_argument(0)
  else transfer_result_argument(1);
analysis_macro qtimes => ...   # emits a * b, a scaling or a product of quantities
```

Three more help write such a transfer: `transfer_argument_is_number(k)`
(known, and every value a number), `transfer_result_operator("*")` (the
core operator's result for numeric arguments, constants folded) and
`transfer_argument_error(k)` (a type error on argument `k`, described by
the call's `syntax_describe`), and `transfer_result_field(k, "f")` (field
`f` of the records argument `k` may hold). `examples/langs/calc.lang`
types its operators this way ([CALC.md](CALC.md), part 2).

The analysis stage runs in rounds. An `analysis_macro` call whose arguments another
analysis macro has just written waits for the next round, after the
program is analyzed again, so it reads their real types, not the
placeholder's. A macro that must see every operand settled (a check of
units, say) asks `analysis_is_final_round()`: it is `0` while other
macros are still rewriting (return the call unchanged to wait) and `1` in
the last round, when the macro must decide. `analysis_field_is_constant_int64(e, f)`
and `analysis_field_constant_int64(e, f)` read a constant record field.

**A hook: `module_begin`.** Hooks let a language intercept core forms.
`module_begin` receives the entry module's own top-level forms and returns
what to compile instead. MLite wraps them in a binding of `mlite_version`.
`syntax_unhygienic_identifier` makes the binding visible to the program, which hygiene
would otherwise prevent:

```text
hook module_begin =>
  syntax_replace(
    syntax_replace(syntax_parse("expr", "let val __id__ = 4 in __body__ end"),
               "__id__", syntax_unhygienic_identifier("mlite_version")),
    "__body__", syntax_form());
```

Only the entry module sees it; imported modules do not.

```bash
$ ./langwb examples/tutorial/step6.mlite
cube(4): 64
pow_n(2, 10): 1024
abs_i(-7): 7
mlite_version: 4
5
0
```

---

## Step 7: A scoped syntax extension

[`step7.lang`](../examples/tutorial/step7.lang) adds `**`, but only inside
`using syntax power in { … }`. Outside it, `2 ** 3` is a syntax error.

```text
grammar expr += 'using' 'syntax' "[a-zA-Z_][a-zA-Z0-9_]*" 'in' raw_block right(0)
                core(using_syntax, bind=2, body=4);

syntax_ext power {
  grammar expr += pow_e core(passthrough);
  grammar pow_e : expr pow_op expr;
  grammar pow_op : '**' op_right(9);
  syntax_rule form pow_e($a:expr, _, $b:expr) => fast_pow($a, $b);
};
```

A `syntax_ext` is a named bundle of grammar rules and macros. The
`using_syntax` core form parses its block (`raw_block`) with the bundle
added to the current grammar. `**` is right-associative and binds tighter
than unary `-`, and it lowers to step 6's `fast_pow`, so a constant exponent
unrolls.

```bash
$ ./langwb examples/tutorial/step7.mlite
9
512
-4
```

That is all of MLite's syntax. One thing is left: deciding what its
programs may use.

---

## Step 8: Seal the language

Until now an MLite program could use anything the workbench has: minilang's
demo library (`head(cons(1, nil()))`), the workbench's primitives under any
name, and declarations such as `prim … c_call`, which binds any C function.
[`step8.lang`](../examples/tutorial/step8.lang) says what MLite's programs
see and what they may declare:

```text
provide print, println, true, false,
        string_concat as str_concat, string_length as str_len,
        string_slice as str_slice, string_equal as str_eq,
        int64_to_string as int_to_str, string_to_int64 as str_to_int,
        abs_i, clock_ticks, exit_with,
        fast_pow, power;
allow declarations import, export, type, syntax_rule;
```

`provide` lists the names a program sees, besides its own definitions and
imports: primitives, macros (`fast_pow`), syntax extensions (`power`),
`true` and `false`, and types (all of their constructors). `as` renames:
the workbench calls its string primitives `string_concat` and
`int64_to_string`, and MLite gives its programs the shorter `str_concat`
and `int_to_str` instead (a program of step 8 that writes `string_concat`
gets "unbound identifier"). The language itself is not restricted: `case`'s template still calls
`variant_matches`, and `cat3` calls `string_concat`, because code the
language writes sees the whole workbench, whatever its programs see.

`allow declarations` lists what a program may declare. `prim`, `macro`,
`check`, `hook` and `grammar` stay the language's, and their words are no
longer declarations in MLite programs:

```bash
$ ./langwb examples/tutorial/step8.mlite
sealed!
11
32
$ ./langwb -e $'#lang examples/tutorial/step8\nhead(cons(1, nil()))'
<input>:2:0: error: unbound identifier 'head'
$ ./langwb -e $'#lang examples/tutorial/step8\nprintn("x")'
<input>:2:0: error: unbound identifier 'printn'
<input>:2:0: note: did you mean 'print'?
$ ./langwb -e $'#lang examples/tutorial/step8\nprim getpid_ c_call "getpid";\n1'
<input>:2:5: error: syntax error
<input>:2:0: note: 'prim' declarations are not available in step8 programs
```

A suggestion only ever names something the program can use, and an error
names a primitive the way the program does (`str_concat`, not
`string_concat`). `--print-interface` lists a language's interface:

```bash
$ ./langwb --print-interface examples/tutorial/step8
step8: explicit interface: its programs see these names (and their own)
  abs_i                    primitive                        from step6
  …
  str_concat               primitive string_concat          from workbench
  …
```

Each name says where it is defined: the `.lang` step that declared it, or
the workbench. `langwb explore` on a step-8 program has the same list on its
Interface page, with the names the language hides and when each can run.

A language built on step 8 inherits its interface. If it adds names of its
own, it provides them, with `provide inherited, my_macro;`, or its programs
won't see them. [STEP15_LANGUAGE_INTERFACE.md](STEP15_LANGUAGE_INTERFACE.md)
has the rules, `use primitive` (for a language that reserves a primitive's
name as a keyword), and what is still open.

That is all of MLite. Step 8's language is
[`examples/langs/mlite.lang`](../examples/langs/mlite.lang), split into
steps, and the `tutorial_step8_is_mlite` test runs `expr_eval`, `wordcount`,
`graph_cycle` and `aot_cli` (with their stdlib modules) under
`#lang …/step8` and compares their output with their `.expected` files.

---

## Step 9: Tools you get for free

Nothing in this step needs language code.

**Ahead-of-time compilation.** `langwb build` produces a standalone native
executable (or LLVM IR with `--emit-llvm`):

```bash
$ ./langwb build examples/tutorial/step6.mlite -o step6 && ./step6
cube(4): 64
…
```

**A language server.** `./langwb --lsp` speaks LSP over stdio: diagnostics
(the errors above, at the same positions), hover with IFA's types, and
go-to-definition, including across imports.
Point an editor's generic LSP client at it for `*.mlite` files.

**Seeing what the compiler did.** `--dump-cst`, `--dump-expanded` and
`--dump-attrs` print the parse, the program after macro expansion, and IFA's
results. `langwb explore` records a whole compilation (every parse, macro
expansion, analysis run and generated code) in a SQLite file, and serves
pages over it:

```bash
$ ./langwb explore examples/tutorial/step6.mlite                  # record, then serve on localhost
$ ./langwb explore --export /tmp/step6 examples/tutorial/step6.mlite   # or write the pages as files
$ ./langwb explore --query "select kind, macro, outcome, count(*) from expansion_step
    group by kind, macro, outcome" /tmp/step6/record.db
macro|fast_pow|rewrote|2
form|case_expr|rewrote|1
form|neg_e|rewrote|1
hook|module_begin|rewrote|1
```

[EXPLORER.md](EXPLORER.md) is a guide to the pages, followed by its
reference (every option, page, table and column).

---

## Where to go next

Three languages are built on the workbench, each the example of different
techniques. Each guide's part 2 shows how its `.lang` works, for readers
who have finished this tutorial.

| Language | Guide | The example of |
|---|---|---|
| MLite | this tutorial | replacing the grammar, form macros, modules, `check`, C primitives, sealing |
| Calc | [CALC.md](CALC.md) | a grammar that leaves the choice to the types (`2x` a product, `f x` a call), operators chosen after analysis, analysis rounds, analysis hooks that erase units |
| Own | [OWN.md](OWN.md) | querying the analysis (types, closures, and each parameter's mode: read, write or keep), annotating syntax for later stages, a checker written in the language's own code, and a run-time check of its rules (the oracle) |

- [CALC.md](CALC.md): a second language, Calc, where the compiler tells a
  product from a call by the types, and units and vector shapes are
  checked at compile time; part 2 shows the techniques its `.lang` uses.
- [OWN.md](OWN.md): a third language, Own, where every record has one
  owner, as in Rust, but nothing is declared: what each function does with
  each parameter is inferred from the whole program, a program that breaks
  the rules is rejected before it runs, and part 2 shows how the checker,
  the drops and the oracle are written in `own.lang`.
- [`examples/langs/mlite.lang`](../examples/langs/mlite.lang): the whole
  language in one file, with comments.
- [`examples/mlite/`](../examples/mlite/): larger MLite programs and the
  stdlib (`option`, `result`, `list`, `assert`).
- [STEP11_DOGFOOD_LANG.md](STEP11_DOGFOOD_LANG.md): why MLite looks the way
  it does, and the friction log (§9) of every workaround and fix found while
  writing it. Read it before writing a language of your own.
- [`examples/langs/`](../examples/langs/): smaller languages that extend
  minilang instead of replacing it (`mydsl.lang`, `racket_demo.lang`,
  `scaled.lang`), with more hooks, `macro` (a call macro) and syntax
  properties.
