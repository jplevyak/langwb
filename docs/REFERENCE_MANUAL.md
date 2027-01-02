# langwb Reference Manual

This manual lists what langwb provides: its commands, the core language,
the declarations a `.lang` file (or a program) can make, the compile-time
API, the run-time primitives, and the environment variables. It says what
each thing is and where it applies; the [tutorial](TUTORIAL.md) shows how
to use them together, by building MLite.

The other guides:
- [TUTORIAL.md](TUTORIAL.md): build a language in nine steps.
- [EXPLORER.md](EXPLORER.md): `langwb explore`, the compilation explorer
  (a guide, then its reference: modes, pages, and the record's tables).
- [CALC.md](CALC.md): Calc, and how its `.lang` works.
- [SKETCH.md](SKETCH.md): the architecture and its design decisions.

Contents:
1. [The pipeline](#1-the-pipeline)
2. [Command line](#2-command-line)
3. [Files, languages and modules](#3-files-languages-and-modules)
4. [The core language](#4-the-core-language)
5. [Declarations](#5-declarations)
6. [Grammar rules](#6-grammar-rules)
7. [The compile-time API](#7-the-compile-time-api)
8. [Run-time primitives](#8-run-time-primitives)
9. [Environment variables](#9-environment-variables)
10. [Limits](#10-limits)

---

## 1. The pipeline

One evaluation runs these stages, in order:

| Stage | What happens | Language code that runs |
|---|---|---|
| **Parse** | DParser (scannerless GLR) parses with the current grammar. An ambiguity is an `Amb` node, resolved in three tiers: the parser's priorities, then dropping readings whose macros fail (Tier 2), then asking IFA which reading type-checks (Tier 3). | `grammar` rules |
| **Syntax stage** | Hygienic expansion (sets of scopes) of macros and hooks. Sees syntax only. | `macro`, `form_macro`, `syntax_rule`, `hook`, `for_syntax` helpers |
| **Analysis** | IFA analyzes the expanded program: types, constants, record layouts, call targets, liveness, purity, per contour (each specialized copy of a function). | `prim … transfer` bodies |
| **Checks** | Each `check` runs on the matching nodes and may reject the program. A check's demand can split functions per call site and run again. | `check` |
| **Analysis stage** | Rewrites by analysis results, in rounds, with an analysis between rounds; then the analysis hooks. | `analysis_macro`, `analysis_form_macro`, `hook analysis_*` |
| **Code generation** | A final analysis, then LLVM: run in-process (LLJIT) or written as a native binary (`langwb build`). | none |

**Phases.** Phase 0 is the program (and `comptime(...)`); phase 1 is
compile-time code, the bodies of the declarations in the right-hand column.
Each part of the compile-time API can run only in some bodies (§7); outside
them it is an error. There is no phase 2.

---

## 2. Command line

```text
langwb [--bare] (-e <expr> | <file>) [--dump-cst] [--dump-expanded] [--dump-attrs]
langwb build <file> [-o <out>] [--emit-llvm] [--bare]
langwb explore …                     (see EXPLORER.md)
langwb --print-interface <lang>
langwb --repl
langwb --lsp
langwb --smoke
```

| Command or flag | Effect |
|---|---|
| `langwb <file>` | Compile and run a program in the JIT, and print its value. |
| `-e <expr>` | The program is `<expr>`. It may start with a `#lang` line (`-e $'#lang calc\n2x'`). |
| `--bare` | Start from a bare workbench: no grammar and no minilang library, only the run-time primitives and the compile-time API. The program's `#lang` (such as `examples/langs/prelude.lang`) defines the whole language. |
| `--dump-cst` | Print the parse tree (DParser's concrete syntax tree). |
| `--dump-expanded` | Print the syntax-stage-expanded syntax, with each node's scope set. |
| `--dump-attrs` | Print the analysis results per node: types, constants, record fields, contour counts. Forces the analysis of the syntax-stage output even when nothing reads it. |
| `build <file> -o <out>` | Compile to a standalone native executable, linked with the runtime (`liblangwb_rt.a`). It prints what the JIT would. |
| `build … --emit-llvm` | Write LLVM IR to `<out>` instead. |
| `explore` | Record one evaluation and serve or export pages over it ([EXPLORER.md](EXPLORER.md)). |
| `--print-interface <lang>` | List the names programs in `<lang>` see: each name, its kind, and where it comes from (§5.10). |
| `--repl` | Read-eval-print loop (below). |
| `--lsp` | Language server on stdio (JSON-RPC 2.0): diagnostics, hover (inferred types and constants), go-to-definition, for any language. |
| `--smoke` | Run the built-in smoke tests. |

**REPL commands.** `<expr>` evaluates and prints `=> <value>`; `:cst
<expr>`, `:expand <expr>` and `:attrs <expr>` print what the three `--dump-*`
flags print; `:quit` (or `:q`) exits.

**Diagnostics** are `file:line:col: error: message`, with `note:` lines for
the macro expansion (`in expansion of '*'`) or the call site (`called from
here`, `in the copy for this call`) that led to them. An error in an
imported module is prefixed with its path.

---

## 3. Files, languages and modules

**`#lang <name>`** as a program's first line selects its language: the
file `<name>.lang`, looked up in this order:
1. the program's directory, and its `langs/`;
2. the working directory: `.`, `langs/`, `examples/langs/`;
3. each directory in `LANGWB_LANG_PATH` (`:`-separated);
4. `langs/` and `examples/langs/` next to the `langwb` executable.

`<name>` may be a path (`#lang examples/tutorial/step8`). A `.lang` file may
itself start with `#lang`, building on another language; that one is looked
up next to it first. Without `#lang`, a program is in minilang (§4).

**A `.lang` file** holds declarations only (§5): its grammar, macros,
checks, hooks, primitives, and interface. It is loaded once per evaluation
and is never restricted by `allow declarations`.

**Top-level forms** of a module (one with `#lang`, a declaration, or a
`;`) are declarations and statements separated by `;`; a form that ends
with `}` needs none after it (Own's `fn f(x) { … }`).

**Modules.** `import "path";` loads another file, relative to the
importing file first. A module's top-level expressions run once, when it is
first imported. It exports what it lists (`export f, g;`, `export Option;`
for a type and its constructors, `export grammar;` for its syntax). Each
module has its own hygiene scope.

A module is in its own `#lang` (or minilang without one), expanded by that
language's grammar and syntax macros, and its code joins the program's:
one analysis, one compilation, the same values. A language's analysis
macros, checks, primitives and analysis hooks, though, run only in the
program's own language (the entry module's). So a module in another
language can be imported only when the program's language has all of
those: a minilang module anywhere, an MLite module from an MLite program;
an Own module from an MLite program is an error at the module ("a module
in 'own' can't be imported into a program in 'mlite': own's check
'lambda', …"), since Own's checks and drops would not run on it.

**Grammar cache.** Compiled grammar tables are cached in
`$XDG_CACHE_HOME/langwb/grammars` (or `~/.cache/langwb/grammars`), one file
per grammar, and rebuilt when `langwb` is.

---

## 4. The core language

Minilang is the language a program without `#lang` is written in, and the
base every `.lang` builds on: its core forms are what every grammar lowers
to (§6.2).

### 4.1 Syntax

| Form | Meaning |
|---|---|
| `let x = e in body` | Binding. `body` is one expression: it ends at the first `;`, so `let x = 1 in a; b` binds `x` in `a` only (write `let x = 1 in { a; b }`). |
| `rec f = fn(…) => … in body` | Recursive binding. |
| `fn(a, b) => e`, `fn() => e` | Function (a closure). |
| `f(a, b)`, `f()` | Call. |
| `if c then a else b` | Conditional. |
| `while c do e` | Loop. |
| `x = e` | Assignment to a local variable. |
| `p.x = e` | Assignment to a record field. The left side is a `field_lhs`: a name, `( e )`, a field chain or a call. |
| `{ x: 1, y: 2 }`, `p.x` | Record, field access. |
| `{ def f = e; …; e }` | Block: definitions (mutually recursive) and expressions, separated by `;`; its value is the last one's. |
| `\|\|`, `&&`, `==`, `!=`, `<`, `<=`, `>`, `>=`, `+`, `-`, `*`, `/` | Operators, lowest first in six levels (`\|\|`, priority 1; `&&`, 2; `==` `!=`, 3; comparisons, 4; `+` `-`, 5; `*` `/`, 6; then field access and calls, 7), all left-associative. `a && b` and `a \|\| b` evaluate `b` only when `a` doesn't decide the result; both operands are `bool`. |
| `42`, `1.5`, `2.5e-1`, `1e3`, `"text"`, `true`, `false` | Literals. A float needs a digit on both sides of `.`. |
| `using syntax E in { … }` | The block is parsed with the syntax extension `E` (§5.8). |
| `comptime(e)` | `e` is compiled and run at compile time; its value is a constant. |

Minilang's own syntax extensions add `unless c then a else b`, the
anaphoric `aif c then a else b` (binds `it`), lists `[1, 2]`, `match e {
pat => e, … }` (patterns, one inside another: integers, strings, `true`,
`false`, `[]`, `[p, q]`, `[p, q | t]`, records `{ x, y: p }`, constructors
`C(p, q)`, names), and grammar-checked quasiquote ``
`[expr| … ,(x) … ] ``.

### 4.2 Values and types

`int64`, `float64` (mixing with `int64` in arithmetic and `==`), `bool`,
`string`, lists (run-time tagged), records, ADT variants (`type`, §5.9),
and functions. `int64` arithmetic wraps; an integer division or
remainder by zero stops the program with `file:line: error: integer
division by zero` (exit status 1), and `INT64_MIN / -1` wraps. Float
division follows IEEE (`1.0 / 0.0` is `inf`). There are no type annotations: IFA infers every type, and
a program that cannot type-check is rejected at compile time. The value
of a program prints as the README's *Status & Limitations* describes
(`0.30000000000000004`, `[1, "two"]`, `{x: 1}`, `Some(3)`, `<fn>`).

### 4.3 Minilang's library

`clamp`, `runtime_val` (a value the analysis cannot see through: for
tests), `cons`, `nil`, `head`, `head_str`, `head_bool`, `head_tag`,
`head_list`, `tail`, `is_nil` (`1` for `[]`, else `0`), `list_len`,
`c_call`, and the macros `is_empty` (`is_nil` as a `bool`), `pow_opt`,
`if_const`, `sum_fields`, `with_tmp`, `comptime`. These belong to
minilang: a language with an explicit interface (§5.10) shows them only if
it provides them, and `--bare` starts without them.

---

## 5. Declarations

A declaration ends with `;`. Most can appear in a `.lang` file or in a
program; `provide`, `allow declarations` and `use primitive` are `.lang`
only, and a language's `allow declarations` decides which a program may use
(§5.11). A body (`=> e`) is parsed when the declaration is read, and
compiled when it is first needed.

| Declaration | Section |
|---|---|
| `grammar` | §6 |
| `prim` | §5.1 |
| `macro`, `form_macro`, `analysis_macro`, `analysis_form_macro` | §5.2 |
| `syntax_rule` | §5.3 |
| `for_syntax` | §5.4 |
| `hook` | §5.5 |
| `check` | §5.6 |
| `syntax_ext` | §5.8 |
| `type` | §5.9 |
| `import`, `export` | §3 |
| `provide`, `use primitive` | §5.10 |
| `allow declarations` | §5.11 |

### 5.1 `prim`: primitives

```text
prim name [pure] c_call "c_symbol" [signature];
prim name [pure] c_call "c_symbol" [signature] transfer => e;
prim name [pure] transfer => e;
```

- `c_call "sym"` calls the C function `sym`.
- `name` may not be one of IFA's own primitives' names (`copy`, `len`,
  `is`, …): IFA matches those by name, so the declaration is an error. A
  macro can give a primitive such a name in programs.
- A **signature** `(float64, int64) -> float64` gives the C types; the
  types are `int64`, `float64`, `string`, `bool` (C's `bool`), and `void`
  as a result only (the call is then a statement and has no value). The
  call's arguments are checked and converted, and its result has the
  declared type. Without a signature, arguments pass as they are and the
  result is an `int64`.
- A **transfer** body tells IFA what a call returns, using the transfer API
  (§7.3); it must be monotonic (debug builds check this). It may fold a call
  with constant arguments to a constant.
- **Without `c_call`**, a `prim` is a type only: it types the calls of a
  `analysis_macro` of the same name until the analysis stage replaces them. A call left
  in place is an error.
- **`pure`**: a call's value depends only on its arguments and it has no
  effect, so `analysis_is_pure` may count it as pure (§7.2). Without it, a
  `prim` is assumed to have effects.

### 5.2 Procedural macros

```text
macro name => e;               # the syntax stage, a call `name(…)`
form_macro name => e;          # the syntax stage, a node of the grammar production `name`
analysis_macro name => e;      # the analysis stage, a call `name(…)`
analysis_form_macro name => e; # the analysis stage, a node of production `name`
```

The body runs at compile time and returns syntax: `syntax_form()` is the
call or node being expanded, and the syntax API (§7.1) builds the result.
Macros are hygienic: a name the template introduces cannot capture the
program's, and a free name in the template refers to the declaring
module's definitions (or to the language's primitives), whatever the use
site binds. `syntax_unhygienic_identifier` opts out: its name refers to
what the call site's code binds. When the call was itself written by an
earlier expansion of a macro from the same declarations (a macro that
writes a call to itself, or to its siblings), the call site is that
expansion's, back to the user's code. A lexical binding shadows a call
macro of the same name.

An analysis macro can also read the analysis (§7.2). The analysis stage runs in rounds:
a call whose arguments another macro just wrote waits for the next round,
and `analysis_is_final_round()` says whether this is the last one. After
16 rounds the stage warns, naming a macro still waiting, and makes every
analysis macro decide in a final round.

`syntax_template(nt, "text", a, …)` is a call macro of the workbench: it
parses `"text"` (a string literal) from non-terminal `nt` and fills its
holes `$1` … `$9` with the arguments.

### 5.3 `syntax_rule`: template macros

```text
syntax_rule name($a:expr, $b:expr) => template;
syntax_rule form production(_, $c:expr, _, $body:block, _) => template;
```

A pattern and a template. Without `form`, it is a call macro `name(…)`;
with `form`, it rewrites nodes of the production `production`, one slot per
element of the production's right-hand side (`_` for an element that is
not used). A slot's class (`expr`, `ident`, `int`, or a non-terminal of the
grammar) must match. The last slot may be variadic (`$xs...`, or `$xs <sep>
...` with a separator). The template is written in the language's own
syntax, or as a string.

### 5.4 `for_syntax` and `import_syntax`: compile-time helpers & syntax modules

```text
for_syntax name => e;
import_syntax "path.lang";
import_syntax name;
```

`for_syntax` binds `name` for compile-time code: every macro, check, hook
and transfer body (and other helpers) can use it. Helpers can call each
other in any order (they may be mutually recursive), and a macro, check or
hook may use a helper declared below it: its helpers are gathered at its
first use. A `prim`'s transfer body is compiled where it is declared, so
it sees only the helpers above it. Declaring a helper again under the same
name redefines it for what is declared after; a macro declared before
keeps the helper it saw. A helper whose value is a function is usually
written `for_syntax f => fn(a, b) => …;`.

`import_syntax` loads another file's declarations (`for_syntax`, macros,
rules, `prim`, `check`, `hook`, `type`, nested `import_syntax`) directly
into the current language or workbench without resetting its `provide`
interface or `#lang` identity. Paths resolve relative to the importing
file first and then along `LANGWB_LANG_PATH`; importing the same canonical
file more than once is a no-op (diamond-safe).

### 5.5 `hook`: interposing on core forms

```text
hook kind => e;
```

| Kind | Runs on |
|---|---|
| `module_begin` | each module's whole body (to add a prelude or wrap it) |
| `datum` | each literal |
| `app` | each call |
| `field` | each field access |
| `record` | each record literal |
| `analysis_datum`, `analysis_app`, `analysis_field`, `analysis_record` | the same, after the analysis stage's final round, with the analysis available |
| `analysis_ident` | each identifier that refers to a binding (not a binder, an assignment's target, a field's name or a record field's name), after the other analysis hooks, on what they left (Step 17, FO-43: Own's oracle checks a variable's uses with it). There is no syntax-stage `ident` hook: binders are known only once the program is expanded |
| `analysis_lambda` | each function expression, in the same pass as `analysis_ident`, after its body; analysis stage only (Step 22, MU-36: an Own closure counts what it shares) |

`syntax_form()` is the node; the body returns its replacement (or the
node itself).

### 5.6 `check`: static checks

```text
check call name => e;     # each call of `name`
check core kind => e;     # each core form of a kind (§6.2), e.g. `check core binop`
check core binop '/' '%' => e;  # only these operators
check name => e;          # either
check program => e;       # the whole program, once
```

A program that reaches no check of its language's isn't analyzed for them,
so a check on some operators should name them.

`check program` runs after the others, if they all passed, with
`syntax_form()` the root of the expanded program: for a rule about how
functions fit together (Own's rule 12, the order of locks). A function
named `program` is checked by `check call program`.

`check output => e;` is the same on the program as compiled, with what
analysis macros and hooks wrote in it, and an analysis of its own. It runs
only if a check called `analysis_check_output()`, since that analysis costs
time: for what a language writes after its checks (Own's drops).

A check runs after the analysis, on the expanded program, and rejects it
with `syntax_error(node, "message")`; its value is otherwise ignored. Every
check runs, so each mistake in a program is reported. It can
read the analysis (§7.2). When a check needs a value that is constant in
some calls of a function but merged with others, the function is copied
per call site and the checks run again (at most two rounds), so a check
sees each call's own constants.

Checks run first on the syntax stage's output, before analysis macros
expand; once those have all decided, the checks run again, with a new
analysis, on the code analysis macros wrote (a node a macro made that the
checks have not seen: a spliced argument they saw is not checked twice).
A language's checks (from its `#lang` module) skip what only the
language's own macros (and the workbench's) wrote, which is its
implementation; a node any other macro had a hand in, the program's
included, is checked. So a language's check doesn't see code its own
macro writes around a program's argument either (see the ROADMAP's
Deferred list).

### 5.7 Interface of a check, macro or hook body

In every phase-1 body: `syntax_form()` is the node; the syntax API (§7.1)
is available; `syntax_error(n, msg)` reports at `n`'s location. Analysis-stage
macros, checks and analysis hooks also have the analysis API (§7.2).
Transfer bodies have only the transfer API (§7.3).

### 5.8 `syntax_ext`: scoped syntax

```text
syntax_ext power {
  grammar expr += expr '**' expr right(8) …;
  syntax_rule form pow_e($a:expr, _, $b:expr) => fast_pow($a, $b);
};
```

Declares a named syntax extension: grammar rules and the syntax macros
that expand them (not `analysis_*` macros or `prim`s). It is compiled once
and applies only inside `using syntax power in { … }`.

### 5.9 `type`: algebraic data types

```text
type Option = None | Some(val);
```

Each variant is a constructor; one with fields is called like a function
(`Some(3)`), a nullary one is written bare (`None`). Variant values are
records with a hidden tag: their fields can be read and assigned. Matching
is done by the language (minilang's `match`, MLite's `case`), with the
lowering primitives `variant_matches`, `variant_field` and
`match_failure`. A constructor pattern lists every field, and names each
part once. Patterns nest. Comparing with `==` works when one side can only be a nullary
constructor.

### 5.10 `provide`: what programs see (`.lang` only)

```text
provide println, string_concat as concat;
provide Option;          # a type: all its constructors
provide inherited;       # the parent language's interface
provide none;            # nothing
```

A language without `provide` passes on its parent's interface (minilang's:
every run-time primitive and minilang's library). A language with
`provide` has an explicit interface: the listed names and, with
`inherited`, its parent's. A name may be a primitive, a macro, a type, a
syntax extension, or a `prim` the language declares; `as` renames it for
programs only. A name a program cannot see is an ordinary unbound
identifier. The language's own macros, checks and templates always see
everything.

`use primitive print as emit;` lets language code write `emit` for the
primitive `print` (for a grammar that reserves `print`); `use primitive
prefix wb_;` does so for every primitive (`wb_print`, `wb_syntax_form`).
Both are additive.

`langwb --print-interface <lang>` lists the interface; the explorer's
*Interface* page shows it with each name's phase.

### 5.11 `allow declarations`: what programs may declare (`.lang` only)

```text
allow declarations import, export, type, syntax_rule;
allow declarations inherited;
allow declarations none;
```

The kinds are `import`, `export`, `type`, `syntax_rule`, `macro`,
`form_macro`, `analysis_macro`, `analysis_form_macro`, `for_syntax`, `check`,
`grammar`, `syntax_ext`, `hook` and `prim`. Without the declaration a
language passes on its parent's set, and minilang allows every kind. A
declaration a program may not use is not recognized at all: its words go
back to the language's grammar (so `check` can be an ordinary identifier).

---

### 5.12 `separate`: object groups a language needs apart (`.lang` only)

IFA keeps the objects of a type in one group until something splits it.
A language that decides by group can ask for finer ones before the
analysis (Step 18; [STEP18_CONCURRENCY.md](STEP18_CONCURRENCY.md)):

```text
separate written objects;            # every type's written objects apart from its unwritten ones
separate objects of OwnCell by site; # a type's objects made at different places apart, and per root
```

`separate written objects;` is what `analysis_is_unwritten` needs to be
precise: one written `Node` doesn't make every `Node` written (Own's rule 8).
`separate objects of T, … by site;` keeps the objects of each named type
(or variant) made at different creation points apart, and those reached
from different roots: a lambda whose node has the property `analysis_root`
(`syntax_set_property`) is a root, so two tasks that call one helper get
objects of their own (Own's cells). Languages built on one inherit its
declarations. IFA splits only where the program makes the distinction;
it is IFA's `ifa_demand_store_separation`, `ifa_demand_site_separation`
and `ifa_demand_root_separation` ([ifa/IFA.md](../ifa/IFA.md) §6).
A macro can also ask by the program's own types:
`analysis_separate_contents` (§7.1).

### 5.13 `assume loops terminate` (`.lang` only)

By default a loop or a recursion that never ends is kept, even when
nothing it computes is used: the program hangs, as written. A language
with C's and C++'s rule (a loop with no I/O, `volatile` or atomic access
may be assumed to end) declares

```text
assume loops terminate;
```

and then the analysis may remove such a loop or recursion when its result
isn't used, and every generated LLVM function is `mustprogress`, so LLVM
may too. Languages built on one inherit it. It is IFA's
`fassume_loops_terminate` ([STEP18_CONCURRENCY.md](STEP18_CONCURRENCY.md),
FT-38).

### 5.14 `no collector` (`.lang` only)

```text
no collector;
```

The language's programs allocate with `calloc` and free with `free`
instead of Boehm's collector: under the JIT through a run-time flag, and
`langwb build` links `liblangwb_rt_nc.a`, the runtime built without the
collector, and no `libgc`. Memory is freed only where the program frees
it (Own's drops, `_CG_wb_free`, and counts: §8's runtime functions);
what isn't freed leaks, which `LANGWB_ALLOC_STATS=1` shows by kind.
Compile-time code keeps the collector. Own's programs free everything
but their globals this way, with threads too, and on an allocation-heavy
workload run within 7% of the collector's time
(`examples/own/bench/alloc_bench.own`). Languages built on one inherit it (Step 19,
[STEP19_NO_COLLECTOR.md](STEP19_NO_COLLECTOR.md)).

## 6. Grammar rules

### 6.1 Syntax

```text
grammar expr += expr '+' expr left(5) core(binop, lhs=0, op=1, rhs=2);
grammar int_lit : "[0-9]+" core(datum);
grammar {
  reserve 'if', 'then', 'else';
  stmt : 'val' "[a-zA-Z_][a-zA-Z0-9_]*" '=' expr core(define, bind=1, rhs=3, const);
  expr += stmt_list;
};
```

The rules are DParser's `.g` syntax:

- `nt : …` defines a new non-terminal, `nt += …` adds alternatives to an
  existing one, `nt := …` replaces it.
- `'word'` is a literal token, `"regex"` a regular expression, `( … )` a
  group, and `*`, `+`, `?` repeat.
- **Associativity and priority** follow an alternative: `left(N)`,
  `right(N)`, `nonassoc(N)`, `binary_left(N)`, `binary_right(N)`,
  `unary_left(N)`, `unary_right(N)`, `op_left(N)`, `op_right(N)`,
  `unary_op_left(N)`, `unary_op_right(N)`. A higher `N` binds tighter.
- `reserve 'w', …;` makes words keywords, so an identifier regex does not
  match them.
- `core(…)` (§6.2) says what the alternative lowers to. An alternative
  without one is a node a macro (`form_macro`, `syntax_rule form`) must
  rewrite.

`grammar_add_rule(production, rhs, modifier)` adds a rule from compile-time
code; in a program it needs `grammar` in `allow declarations`.

### 6.2 Core forms

`core(kind, slot=index, …)` maps the alternative's elements (counted from
0) to the core form's slots:

| Kind | Slots | Form |
|---|---|---|
| `let` | `bind`, `rhs`, `body` | `let x = rhs in body` |
| `letrec` | `bind`, `rhs`, `body` | the binder is visible in `rhs` too |
| `lambda` | `bind` (the parameters), `body` | a function |
| `if` | `test`, `then`, `else` | conditional |
| `app` | `fn`, `args` | call |
| `binop` | `lhs`, `op`, `rhs` | binary operator (`op` is the operator token) |
| `paren` | `inner` | parenthesized expression |
| `record` | `fields` | record literal |
| `field` | `obj`, `field` | field access |
| `datum` | none | number literal |
| `string` | none | string literal |
| `ident` | none | identifier |
| `passthrough` | `inner` (default 0) | a transparent wrapper |
| `seq` | `inner` | a block of statements |
| `define` | `bind`, `rhs` | a definition inside a `seq` |
| `assign` | `lhs`, `rhs` | assignment to a local |
| `set_field` | `obj`, `field`, `rhs` | assignment to a field |
| `while` | `test`, `body` | loop |
| `using_syntax` | `bind`, `body` | a `using syntax` region |

Flags:
- `const` (on `define`, `let`, `letrec`): the binder cannot be assigned.
- `exclusive` (on `passthrough`, on every alternative of an ambiguity): the
  language promises at most one reading type-checks, so Tier 3 can decide
  many ambiguities with one analysis ([CALC.md](CALC.md) §1).

`syntax_core_form_is(n, "kind")` tests a node's core kind, and `check core
kind` checks every node of a kind.

---

## 7. The compile-time API

Names are full words; a predicate returns `bool`. A syntax handle `n` is a
node; an index `i` counts from 0. Calling a function outside the bodies its
phase allows is an error (*reads analysis results*, *outside a transfer
function*).

### 7.1 Syntax (every phase-1 body)

| Function | Returns |
|---|---|
| `syntax_form()` | the node being expanded, checked or hooked |
| `syntax_argument(n, i)`, `syntax_argument_count(n)` | a call's `i`-th argument; how many |
| `syntax_child(n, i)`, `syntax_child_count(n)` | a node's `i`-th child; how many |
| `syntax_children(n)` | the children, as a `cons` list |
| `syntax_children_named(n, p)` | the nodes of production `p` under `n`, as a `cons` list |
| `syntax_text(n)` | the node's source text |
| `syntax_text_is(n, s)` | the node's own token is `s`; a node without one (a wrapper) is compared by its source text, as `syntax_text(n)` gives it |
| `syntax_production_is(n, p)` | the node is of production `p` |
| `syntax_core_form_is(n, k)` | the node is the core form `k` (§6.2) |
| `syntax_core_child(n, slot)` | the child in a core form's slot (§6.2: `"rhs"`, `"body"`, `"test"`, `"then"`, `"else"`, `"fn"`, `"obj"`, `"field"`, …), wherever the grammar puts it; `0` if none |
| `syntax_is_identifier(n)` | the node is an identifier |
| `syntax_constructor_field_name(ctor, k)` | the name of field `k` of the constructor called `ctor` (a string), as its type declares it, or `""`. It needs no analysis, so it also answers in code the analysis never reached (Step 24) |
| `syntax_identifier_kind(n)` | what a name is bound to: `"bound"`, `"macro"`, `"constructor"` (one the name's code can see), `"primitive"` or `""` |
| `syntax_parse(nt, text)` | `text` parsed from non-terminal `nt` |
| `syntax_template(nt, "text", a, …)` | `text` parsed, holes `$1`…`$9` filled (a macro, §5.2) |
| `syntax_replace(t, ph, n)` | `t` with the placeholder identifier `ph` replaced by `n` |
| `syntax_replace_marked(t, k, v, n)` | `t` with each node whose property `k` is `v` replaced by `n` (a node a check marked, found again after hooks rewrote around it) |
| `syntax_int64(v)`, `syntax_float64(v)` | a number literal |
| `syntax_call(f, args)` | a call (core `app`); `args` is a tuple or one argument |
| `syntax_unhygienic_identifier(name)` | an identifier that binds and refers at the use site |
| `syntax_identifier_like(n, name)` | an identifier `name` with node `n`'s scopes: it refers as a name written where `n` was would (Racket's `datum->syntax`). An analysis macro whose call a language's macro wrote can still name a definition of the program (Step 17 M4) |
| `syntax_copy_location(dst, src)` | `dst`, located at `src` (for diagnostics) |
| `syntax_describe(n, what)` | a description of `n` for messages |
| `syntax_error(n, msg)` | reports `msg` at `n` |
| `syntax_error_note(n, msg, m, note)` | reports `msg` at `n`, with `note` at `m` |
| `syntax_note(n, msg)` | queues a note at `n` for the next error reported, after that error's own note: an error with several notes (Step 18) |
| `syntax_warning(n, msg)` | reports `msg` at `n` as a warning; expansion and checking go on (Step 17, FO-30) |
| `syntax_location(n)` | `"line:column"`, as diagnostics print it |
| `syntax_set_property(n, k, v)`, `syntax_property(n, k)`, `syntax_has_property(n, k)` | properties on a node, for cooperating macros (`syntax_set_property` returns a copy with the property) |
| `syntax_annotate(n, k, v)` | sets property `k` on `n` itself, so a later stage sees it: a check (which runs on the analysis stage's first tree, before its macros rewrite it) can leave what it found for an analysis macro or hook, which reads it with `syntax_property` (Step 17 M4). A key `hover:<text>` adds `<text>` to what hover says of the node (Step 24) |
| `compile_time_set(key, v)`, `compile_time_get(key)` | the compilation's compile-time store: integers by name that one compile-time function leaves for another (a declaration's macro for a check); `0` when unset. Each compilation has its own (Step 17 M4) |
| `compile_time_set_syntax(key, n)`, `compile_time_get_syntax(key)` | the same store for a node; `0` when unset. A handle is good for one call only, so an integer can't carry it (Step 22) |
| `compile_time_set_string(key, s)`, `compile_time_get_string(key)`, `compile_time_has_string(key)` | the compilation's string store (`""` when unset; `compile_time_has_string` returns `bool`) |
| `compile_time_map_new()`, `compile_time_map_set(m, k, v)`, `compile_time_map_get(m, k, def)`, `compile_time_map_set_string(m, k, s)`, `compile_time_map_get_string(m, k)`, `compile_time_map_has(m, k)`, `compile_time_map_remove(m, k)`, `compile_time_map_size(m)`, `compile_time_map_keys(m)` | per-compilation hash maps (string keys, `int64` and `string` values, deterministic sorted key list) passed by `int64` handle |
| `compile_time_set_new()`, `compile_time_set_add(s, e)`, `compile_time_set_has(s, e)`, `compile_time_set_remove(s, e)`, `compile_time_set_size(s)`, `compile_time_set_elements(s)` | per-compilation string sets (`add`/`has`/`remove` return `bool`; `elements` returns a sorted list of strings) |
| `analysis_separate_contents(type)` | asks the analysis to keep apart, by what they hold, the objects that may hold a `type` (a constructor's name) at any depth, so `Some(Tx(1))` isn't merged with `Some(3)`. For a declaration's macro, which runs before the analysis; for the whole compilation. A language that asks nothing is unaffected (Step 22, Own's `must`) |
| `compile_time_environment(name)` | the environment variable `name`, or `""`, as the program is compiled: a language's switch (Own's `OWN_ORACLE`) |
| `syntax_expand(n)` | `n`, expanded now (local expansion) |
| `syntax_same_scopes(a, b)` | the two have the same scope set |
| `syntax_bound_identifiers_equal(a, b)` | Racket's `bound-identifier=?`: one would bind the other |
| `syntax_free_identifiers_equal(a, b)` | Racket's `free-identifier=?`: both refer to the same binding. In a check or an analysis macro it compares what the analyzed program's names resolved to; a name made since then has no binding yet and compares by text |
| `grammar_add_rule(prod, rhs, mod)` | adds a grammar rule (§6.1) |

### 7.2 Analysis (analysis macros, checks, analysis hooks, and helpers they call)

Each answers for the node in the current contour (the copy of a function
being expanded), unless it says otherwise.

| Function | Returns |
|---|---|
| `analysis_is_constant_int64(e)`, `analysis_constant_int64(e)` | `e` is one `int64` constant; its value |
| `analysis_emit_definition(key, def_stx)`, `analysis_has_definition(key)` | emits a shared module-level helper definition once per unique `key` (hoisted into an enclosing mutually-recursive `Seq` block with the defining language's scope, avoiding per-site inline glue duplication) |
| `analysis_is_constant_float64(e)`, `analysis_constant_float64(e)` | the same for `float64` |
| `analysis_is_constant_bool(e)`, `analysis_constant_bool(e)` | the same for `bool` |
| `analysis_has_type(e, t)` | `e` has exactly one type, `t` (`"int64"`, `"float64"`, `"string"`, …) |
| `analysis_is_monomorphic(e)` | `e` has one type |
| `analysis_has_field(e, f)` | `e` may be a record with field `f` |
| `analysis_field_count(e)`, `analysis_field_name(e, i)` | the record's fields |
| `analysis_type_count(e)`, `analysis_type_name(e, i)` | the types `e`'s values may have; an ADT variant's is `Type::Constructor` (`"List::Cons"`). A closure nothing calls counts too (`"closure"`, with its function and closure type), though its function has no parameter modes |
| `analysis_type_field_count(e, i)` | type `i`'s field count when it is a record or variant, else `-1` |
| `analysis_record_field_count(t)` | record type `t`'s field count (by name, across the program), `-1` if `t` is not a record |
| `analysis_record_field_type_count(t, k)`, `analysis_record_field_type_name(t, k, j)` | the types field `k` of record type `t` may hold, across the program |
| `analysis_record_field_is_unwritten(t, k)` | whether nothing in the program writes, after construction, any record that field `k` of type `t` may hold, nor what one reaches (Step 24). Of a closure type, what its capture `k` may hold |
| `analysis_field_is_constant_int64(e, f)`, `analysis_field_constant_int64(e, f)` | field `f` is one `int64` constant in every record `e` may be |
| `analysis_contour_count(e)` | how many contours the node has (merged over all copies) |
| `analysis_contour_is_constant_int64(e, i)`, `analysis_contour_constant_int64(e, i)` | the same as above, in contour `i` |
| `analysis_contour_is_constant_float64(e, i)`, `analysis_contour_constant_float64(e, i)` | |
| `analysis_contour_field_count(e, i)` | |
| `analysis_call_target_count(c)` | how many functions call `c` may reach (primitives not counted) |
| `analysis_call_target_is(c, f)` | `f`'s value is one function, and `c` may reach it |
| `analysis_is_live(e)` | some value of `e` is used. Constants, functions, literals and plain references count as used |
| `analysis_is_pure(c)` | every function `c` may reach is pure (no effect; no store into an object it did not create; no assignment of another scope's variable; no read of changing state), or `c` calls a `pure` primitive |
| `analysis_param_mode(c, k)` | what the functions call `c` may reach do with argument `k`, as ownership sees it: `0` read, `1` write (stores into it, or moves a part out and puts one back), `2` keep (stores, returns or keeps it, or takes it apart); `-1` unknown. Only record and variant values count. LSP hover on a function shows its modes per contour, and the explorer's record has them (`param_mode`) ([STEP17_OWNERSHIP.md](STEP17_OWNERSHIP.md)) |
| `analysis_param_mode_reason(c, k)` | why, as text: `"push stores it into field 'head' of a new object"`; a closure is named where it is written (`"the function at 12:5 …"`) |
| `analysis_function_param_count(f)`, `analysis_function_param_name(f, i)`, `analysis_function_param_mode(f, i)`, `analysis_function_param_mode_reason(f, i)`, `analysis_function_param_mode_site(f, i)` | the same for a node `f` whose value is one function (a lambda, or a name bound to one): its parameters, their modes joined over its contours, why and where; `-1` / `""` / `0` when unknown (a function never called). A closure's captures come first, named like the captured variables (Step 17 M3) |
| `analysis_function_id(f)` | for a node `f` whose value is one function (or closures of one lambda): the id of the node it is written at, which its contours share and which stays the same when the program is lowered again; what `closure_is(v, id)` tests against. `0` when `f` is not one function |
| `analysis_closure_function_id(t)` | for a closure type name `t` (`closure:<function>`, as a record field's types name it, or a plain function's name there: a closure type with no captures): the id `closure_is` tests against; `0` when unknown |
| `analysis_function_reached(f)` | `1` when the analysis reached the function written at lambda `f` (gave it a contour; its contour copies count), `0` for one nothing calls (Step 17, FO-30) |
| `analysis_function_capture_count(f)` | how many of a function value's first parameters are a closure's captures (`0` for one that captures nothing, `-1` when `f` is not one function, or a closure never called) |
| `analysis_result_borrow(c, k)` | call `c`'s result is a borrow of argument `k`: `1` shared, `2` mutable (`3` either, by target), `0` not. A function returns a borrow of a parameter when its result comes from a primitive that lends it (`transfer_result_lends`), from a part of one, or from a call that returns one; such a parameter is read (or write, for a mutable borrow), not kept, and hover says "returns a borrow of it" (Step 17 M5) |
| `analysis_param_mode_site(c, k)` | where: the node in the callee (a store, a return, a call) that made the mode, for a note (`syntax_error_note`); `0` if none (Step 17 M2) |
| `analysis_is_unwritten(n)` | `1` when nothing in the program writes any record `n`'s value may be, nor what it reaches, after construction (joined over contours); `0` otherwise, or for a value that is no record. Precise with `separate written objects;` (§5.12). LSP hover shows it for such a language (Step 18 M1) |
| `analysis_unwritten_site(n)`, `analysis_unwritten_call(n)`, `analysis_unwritten_reason(n)` | when it is written: a write that stops it (a node); the call in `n`'s function that reaches that write (`0` when the write is there); why, as text (`"a Node it may be is written here"`, `"a Cons it reaches is written here"`) |
| `analysis_int_minimum(n)`, `analysis_int_maximum(n)` | the range of an `int64` where `n` is an operator's operand or result, or a call's argument or result, narrowed by the branches around it and joined over contours; all of `int64` when nothing is known. Compile-time code that names an `analysis_int_` function has the analysis stage compute ranges (Step 21) |
| `analysis_int_zero(n)` | `0`: never zero; `1`: always; `2`: perhaps, or not known. A divisor (of `/` or `%`) is "always" only when some call reaches the division |
| `analysis_int_zero_call(n)` | for a divisor that is perhaps zero: a call of its function in which it always is, for a note; else `0` |
| `analysis_effect_count(n)` | how many object groups evaluating `n` reads or writes, through every function it calls (each contour's effects joined with its callees', over contours and targets). A field store's effect is on its field name (Step 18 W1) |
| `analysis_effect_group(n, i)`, `analysis_effect_type(n, i)`, `analysis_effect_writes(n, i)` | effect `i`'s group (an id, the same for one group wherever it is asked), its type's name, and `1` when it is written |
| `analysis_effect_fields(n, i)` | the fields effect `i` writes, by name, space-separated (`[]`: an element); `""` when it only reads (Step 24) |
| `analysis_call_primitives(n, direct)` | the impure primitives call `n` may reach, by name, space-separated; with `direct` 1, those its targets call themselves (Step 24) |
| `analysis_effect_site(n, i)`, `analysis_effect_made(n, i)` | an access (a node: the write, when there is one) and where the group is made |
| `analysis_effect_via(n, i)` | when only some contours of `n`'s function have the effect: a call from outside the function (climbing its recursive calls) that reaches one of them; `0` otherwise (Step 18 M4) |
| `analysis_value_group_count(n)`, `analysis_value_group(n, i)`, `analysis_value_group_type(n, i)` | the record groups `n`'s value may be (ids, as an effect's: by where they are made), and their types' names (Step 19) |
| `analysis_group_reaches(g, h)` | `1` when an object of group `g` may hold one of group `h` through one or more fields (records only; `g == h`: a cycle through `g`) (Step 19) |
| `analysis_effects_meet(a, i, b, j)` | whether some contour of the function that nodes `a` and `b` are both in has `a`'s effect `i` and `b`'s effect `j`. Effects are joined over a function's calls, so without this `both(a, b); both(b, c)` looks as if one call had `b` twice (Step 20) |
| `analysis_effect_is_tagged(n, i)` | whether effect `i` is of reads marked by the language: a field read whose field name has the property `effect_tag` (`syntax_annotate`) is an effect apart from the group's other reads and writes. Own marks a lock's read of its mutex |
| `analysis_check_output()` | asks for `check output` to run on the final program |
| `analysis_share_functions(prefix)` | asks that local functions whose names start with `prefix` be written once, at the program's top, where they are the same and use no variable around them: for what a language's hooks write at many places (Own's drops), each copy of which is analyzed and compiled. Done before the analysis hooks and after them; a program that is one expression has no top to put them at (Step 24, C8) |
| `analysis_is_final_round()` | this is the analysis stage's last round |

### 7.3 Transfer (`prim … transfer` bodies)

Arguments are numbered from 0.

| Function | Effect |
|---|---|
| `transfer_argument_count()` | the call's argument count |
| `transfer_argument_is_known(k)` | the analysis has reached argument `k` (results only grow, so wait for it) |
| `transfer_argument_is_constant_int64(k)`, `transfer_argument_constant_int64(k)` | argument `k` is one `int64` constant; its value |
| `transfer_argument_is_constant_float64(k)`, `transfer_argument_constant_float64(k)` | |
| `transfer_argument_is_constant_bool(k)`, `transfer_argument_constant_bool(k)` | |
| `transfer_argument_is_number(k)`, `transfer_argument_is_int64(k)` | argument `k` is a number; an `int64` |
| `transfer_argument_has_field(k, f)` | argument `k` may be a record with field `f` |
| `transfer_argument_error(k)` | reports argument `k` as a type error |
| `transfer_result_int64()`, `transfer_result_float64()`, `transfer_result_bool()` | the result has that type |
| `transfer_result_constant_int64(v)`, `transfer_result_constant_float64(v)`, `transfer_result_constant_bool(b)` | the result is that constant |
| `transfer_result_argument(k)` | the result is argument `k`'s value |
| `transfer_keeps(k)` | the call keeps argument `k`: the parameter-mode pass counts a parameter passed to it as kept (Own's `drop`). It emits no result: pair it with one (Step 17 M4) |
| `transfer_keeps_as(k, says)` | the same, and the mode's reason is `says` (Own's `drop`: "drops it") instead of "passes it to '…', which keeps it" |
| `transfer_result_lends(k, mutable)` | the result is argument `k`'s value, lent (shared, or mutably when `mutable` is 1): the same to IFA, but to the parameter-mode pass a function that returns it returns a borrow of its parameter (`analysis_result_borrow`), not the parameter (Own's `&`, `&mut`; Step 17 M5) |
| `transfer_result_copy(k)` | the result is a copy of argument `k`'s value: the same types to IFA, but a new value to the parameter-mode pass (`analysis_param_mode`), so a function that returns it keeps nothing (Step 17 M2) |
| `transfer_result_field(k, f)` | the result is field `f` of argument `k` |
| `transfer_result_operator(op)` | the result is what the core operator `op` (`"+"`, `"*"`, …) gives on the arguments |

---

## 8. Run-time primitives

Programs see these if their language provides them (minilang provides
all of them).

| Primitive | |
|---|---|
| `print(x)`, `println(x)` | print a value (`println` adds a newline) |
| `string_concat(a, b)`, `string_length(s)`, `string_equal(a, b)`, `string_slice(s, i, j)`, `string_index(s, needle, start)`, `string_split(s, sep)` | strings (`string_slice` clamps its bounds; `string_index` returns `-1` if not found; `string_split` returns a list of strings) |
| `bool_not(b)` | pure boolean negation (`!b`, folds boolean constants in IFA) |
| `object_set_drop_fn(o, fn)`, `object_drop(o)`, `object_retain(o)` | uniform runtime destructor slot & reference counting on heap objects (closures, records, etc.; works in both GC and `no collector;` modes without static `closure_is` type switches). `object_set_drop_fn` attaches `fn` to `o`, drives IFA analysis of `fn(o)` without calling it, and returns `o`; `object_drop` releases one holder and, on the last holder, invokes `fn(o)` once and frees `o`. An object the collector takes back is not dropped: its `fn` isn't called. `closure_capture(c, k)` counts only what the closure stores, which leaves out a variable that is always one function with no captures |
| `int64_to_string(n)`, `string_to_int64(s)` | conversions (`string_to_int64` reads a leading integer, else `0`) |
| `same_constant(a, b, v)` | `v`, and a type error unless the analysis finds `a` and `b` the same `int64` constant |
| `equal(a, b)`, `not_equal(a, b)` | what `==` and `!=` lower to |
| `variant_matches(v, "C", arity, shown)`, `variant_field(v, "C", i)`, `match_failure()` | for a language's pattern matching (§5.9). `variant_matches(v, "C")`, with no arity, asks it of a value of any type: a number is no `C`, and not an error (Step 22) |
| `variable_box(x)` | the heap box that holds local variable `x`, when a closure assigns it or it is assigned after a closure captured it (code generation makes the box, a record of one field); `0` for any other variable. For a language that frees memory itself: Own frees it at the variable's end when no closure that has it outlives it (Step 24) |
| `closure_is(v, id)` | whether `v` is a function, or a closure of one, written at node `id` (`analysis_function_id`); the analysis narrows `v` on it, so a branch can read that closure's captures (`closure_capture(v, k)`). With `id` 0, whether `v` is a closure that captures anything, of whatever function: a copy of a function has closures with ids of its own, which code written before it was made can't name. Known at compile time when every value `v` may be agrees |
| `value_is_string(v)` | whether `v` is a string. Known at compile time in each copy of a function, since one copy never has a value that is a string or something else; code written once for all the copies (Own's drops) asks it |

The runtime library also has an **object side table** for a language's
run-time checks, which a language binds with `prim … c_call` (Own's oracle
does): `_CG_wb_object_state(o)` (an object's int64 state, `0` if none),
`_CG_wb_set_object_state(o, v)` (returns the old state) and
`_CG_wb_count_object_states(v)` (how many objects have state `v`). The table
holds its objects, so an address is not reused while it has a state (Step
17 M4); `_CG_wb_free` keeps a block with a state allocated, in quarantine
(Step 19 M5), so this holds without the collector too. `_CG_wb_mark_reach(o, v)` gives state `v` to `o` and to every heap
block it reaches that has none (conservatively, by the words that point at
one; Own's oracle marks a shared value, Step 18).

For freeing (with the collector or without, §5.14): `_CG_wb_free(p)`
frees a heap block (nothing for a static value or a global's object, a
nullary constant's among them: they live to the end); `_CG_wb_retain(p)`
adds a holder to a value with many (returns `p`), `_CG_wb_release(p)`
takes one away and returns `1` when it was the last, and
`_CG_wb_unref(p)` releases and frees a value that holds nothing (a
string). The counts are kept beside each block's size, not in a header,
so a static value is never counted; they change under a lock once a
program has started a thread (Step 19, Own's strings, handles and shared
values). `_CG_wb_order_lock(m)` and `_CG_wb_order_unlock(m)` record the order of nested locks (1: `m` is held already, 2: the order was once the other way). `_CG_wb_cells(n)` allocates `n` int64 cells, zeroed, which
`_CG_wb_cell(p, i)` reads and `_CG_wb_set_cell(p, i, v)` writes; freed
with `_CG_wb_free` (a run-time check's counters that a closure reads
while they change: a captured variable assigned later is boxed by code
generation, and only `variable_box` can free the box; Own's oracle, Step 19).

And a **race oracle** for fork-join tasks run one after another (Own's
`scope` and `spawn` under its oracle, Step 18 M5): `_CG_wb_scope_begin(0)`
and `_CG_wb_scope_end(0)` around a scope instance; `_CG_wb_spawned(0)`
at a spawn (it returns the task's number, from 1); `_CG_wb_task_begin(i)`
and `_CG_wb_task_end(i)` around task `i`'s run; and `_CG_wb_access(o,
write)` at each access to a checked object, which returns `1` when it
races with an earlier write, `2` when (a write) it races with an earlier
read, else `0`. Two accesses race when, at the first scope instance their
places differ in, they are in two tasks, or in task `i` and the parent's
code after spawn `k >= i`: what may run at once, decided exactly in any
order the tasks run.

And **threads** (Step 18 M6): `_CG_wb_spawn(f, a)` runs `f(a)` on a new
thread (made through the collector) and returns a handle; `_CG_wb_join(h)`
waits for it and returns `1` (`0` for no handle). `f` is a function of one
pointer returning an `int64`: a language passes a function of its own (Own
passes a runner that calls the task's closure). A function passed to a
guest `c_call` primitive is always compiled, and a function value inside a
function the analysis copied is the copy that function calls.
`_CG_wb_mutex_lock(o)` and `_CG_wb_mutex_unlock(o)` lock a pthread mutex
kept per object `o`. Printing holds a lock, so threads print whole values.

Minilang's library (§4.3) adds the list and demo primitives. Everything
else a language binds itself, with `prim … c_call`.

---

## 9. Environment variables

| Variable | Effect |
|---|---|
| `LANGWB_LANG_PATH` | `:`-separated directories searched for `#lang` files (§3). |
| `LANGWB_GRAMMAR_CACHE` | The grammar cache's directory; `off` disables it. Entries are named by the grammar (a rebuilt langwb overwrites them); one unused for 30 days is removed by the next run that writes one. |
| `LANGWB_META_CACHE` | The directory of compiled meta modules (a language's macros, checks and hooks, as object files keyed by their expanded syntax, the primitives they can name and the langwb build; named without the build, so a rebuild overwrites them; pruned as the grammar cache is); `off` disables it. Default `$XDG_CACHE_HOME/langwb/meta` or `~/.cache/langwb/meta`. |
| `LANGWB_LSP_TIMEOUT_MS` | How long the language server lets one evaluation run (default 10000). Compiling a language's own modules, which happens once after a rebuild or a change to the language, isn't counted, up to ten times that for each. |
| `LANGWB_IFA_RUNS=1` | One line per IFA run on stderr (number, purpose, outcome, passes, time), and totals at exit. |
| `LANGWB_IFA_RUNS_JSON=<dir>` | Also write each run's IFA explorer data to `<dir>/run-<n>.json`. |
| `LANGWB_RECORD_TRACE=<file>` | Write a text trace of the stages (modules, forms, trees, runs, clone decisions); the golden tests use it. |
| `LANGWB_DEBUG_PURITY=1` | Print each function's purity verdict and its reason (§7.2). |
| `OWN_ORACLE=1` | Own only ([OWN.md](OWN.md)): compile with run-time checks of the drops, moves and borrows (the oracle). It frees as without it, with or without the collector. |
| `OWN_FREE=0` | Own only: a drop doesn't free the value (the collector reclaims it, as before FO-50). |
| `OWN_COUNT=1` | Own only, when it compiles: a closure that owns nothing is counted by one rule, as a string is, and has a function that lets go of what it captured (Step 25 M1; off unless set). |
| `LANGWB_FREE_SCRIBBLE=1` | A freed block (Own's drops, FO-50) is filled with `0xdb` first, so a use after its free reads garbage. For tests. |
| `LANGWB_ALLOC_STATS=1` | A program built with `langwb build` prints, at exit, the bytes it allocated and the bytes its drops freed (`alloc bytes=… freed_by_drops=… (N blocks) not_freed=… collections=…`), then a line per kind of object (`alloc record  blocks=… bytes=… freed=… (N blocks) not_freed=…`: `record`, `closure`, `partial`, `clone`, `global`, `coro`, `cons`, `string`). With the collector off (`GC_DONT_GC=1`) or with none (`no collector;`), `not_freed` is what the program leaks, plus what is live at exit (globals are, always). Not under the JIT, which shares langwb's heap. |
| `GC_DONT_GC=1` | The collector never collects (Boehm's own variable): memory comes back only through explicit frees, such as Own's drops. |
| `LANGWB_DEBUG_MODES=1` | Print each contour's parameter modes and their reasons, and the pass's time (`analysis_param_mode`, §7.2). |
| `LANGWB_DUMP_IF1=1` | Dump the generated IF1 and IFA's verbose diagnostics. |
| `LANGWB_TRACE=1` | Print each smoke test as it runs. |
| `GC_INITIAL_HEAP_SIZE` | The garbage collector's initial heap. |

---

## 10. Limits

The README's *Status & Limitations* lists what the guest language does not
do yet (floats in lists, …) and the rules to know.
[ROADMAP.md](ROADMAP.md) lists what is planned and what is deferred.
