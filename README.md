# `langwb` — Programming Language Workbench

`langwb` is a **C++23 programming language workbench** for experiments and investigations in programming languages, built on top of:

- **[DParser](dparser/)** — scannerless GLR parsing with in-memory grammar compilation and binary table linking (`mkdparse_from_string` → `write_binary_tables_to_string` → `read_binary_tables_from_string`).
- **[IFA](ifa/)** — whole-program iterative flow analysis, type-directed cloning/monomorphisation, optimization, and C / LLVM / ORCv2 LLJIT code generation.

To learn by building a language, start with the tutorial, [docs/TUTORIAL.md](docs/TUTORIAL.md), which builds MLite in nine steps. Every command, declaration, core form, compile-time function, primitive and environment variable is listed in the reference manual, [docs/REFERENCE_MANUAL.md](docs/REFERENCE_MANUAL.md). For the full architectural overview and design decisions, see [docs/SKETCH.md](docs/SKETCH.md), for completed milestones and next steps (Steps 12–24), see [docs/ROADMAP.md](docs/ROADMAP.md), and for the Step 11 dogfood language (MLite) and its friction log, see [docs/STEP11_DOGFOOD_LANG.md](docs/STEP11_DOGFOOD_LANG.md).

---

## Features

- **Extensible In-Memory Grammars (`src/parse/`)**
  - Structured `GrammarDef` IR for composing grammar fragments (`add_rule`, `prepend_rule`, `extend`) and compiling them in memory with zero disk I/O or `dlopen`.
  - Content-addressed `GrammarCache` for compiled `DynamicGrammar` tables.
  - Parsing from any non-terminal (`start_state`) for embedded sublanguages and grammar-aware macro templates.
- **Hygienic Procedural Macros (`src/syntax/`, `src/macro/`)**
  - Racket-style **sets-of-scopes** hygiene (`SyntaxObj`, `ScopeSet`, `BindingEnv<T>`) with Flatt's flip-on-intro-scope algorithm.
  - Both **form macros** (keyed by dynamically added grammar non-terminals) and **call macros** (`ident(args...)`).
  - Grammar-aware quasiquoting (`MacroContext::parse_template`) and explicit opt-out escapes (`MacroContext::unhygienic_ident`) for anaphoric/unhygienic macros.
  - Free names in a `#lang`'s templates resolve at the language (to the workbench's primitives), not to the program's definitions, while constructors the program can see stay visible to them; a lexical binding shadows a call macro of the same name.
- **Frontend-Injected Primitives & Transfer Functions (`src/ifa_bridge/prim_registry.*`)**
  - `PrimRegistry` wraps IFA's `prim_reg` with C++23 `std::function` handlers (`transfer`, `check`, `emit_c`, `emit_llvm`) that persist across `ifa_reset()`.
  - Debug-mode monotonicity checker for custom abstract-interpretation transfer functions.
  - Inline LLVM IR emission via `RegisteredPrim::llvm_cgfn` + `llvm_emit_get_var` / `llvm_emit_put_result`.
- **Analysis-Driven Metaprogramming (`src/ifa_bridge/attrs.h`, `src/workbench/`)**
  - Staged pipeline: `Parse → Syntax Macros → IFA Analyze → AnalysisAttrs → Analysis (Attribute-Driven) Macros → Final IFA + LLVM LLJIT`.
  - Analysis macros can query IFA's inferred types, compile-time constants, and record field layouts (even through unannotated polymorphic functions) to specialize, unroll, or reflect over code.
- **In-Language Compile-Time Execution (`comptime(...)`) & Zero-C++ `#lang` Modules**
  - Evaluates guest-language expressions at compile time in-process via IFA + LLVM LLJIT.
  - Complete languages can be defined purely inside `.lang` modules (`#lang <name>`) with zero C++ using `grammar`, `for_syntax`, `syntax_rule` (declarative pattern macros with DParser syntax classes `$x:expr`/`$id:ident`/`$n:int`), `macro`/`form_macro`/`analysis_macro`, syntax properties (`syntax_set_property`/`syntax_property`/`syntax_has_property`), `syntax_expand`, `prim ... c_call ... transfer => ...`, and Racket-style core interposition hooks (`hook module_begin`, `hook datum`, `hook app`, `hook field`, `hook record`, and analysis hooks `hook analysis_record`, … that run after analysis).
- **A Language's Interface** ([docs/STEP15_LANGUAGE_INTERFACE.md](docs/STEP15_LANGUAGE_INTERFACE.md))
  - A `.lang` decides what its programs can name (`provide println, string_concat as concat, inherited;`) and declare (`allow declarations import, export, type;`), while its own macros, checks and templates keep the whole workbench. A hidden name is an ordinary unbound identifier; a disallowed declaration's words go back to the language's grammar.
  - Primitives have full-word names (`syntax_form`, `analysis_constant_int64`, `transfer_result_int64`, `string_concat`), predicates return `bool`, and the compile-time API is an error outside the bodies it can run in. The older `stx_*` / `attr_*` / `fa_*` / `str_*` names and DParser's `$left N` modifiers in `grammar` rules are no longer accepted (an old name's error says what it became); `tools/rename_primitives.sh` rewrites them.
- **The Compilation Explorer** ([docs/EXPLORER.md](docs/EXPLORER.md): a guide and its reference)
  - `langwb explore <file>` records one evaluation in a SQLite file and serves pages over it: a macro stepper with hygiene scopes, parse trees with the parser's precedence decisions and `Amb` resolution, every IFA run (each opening IFA's own explorer), analysis-stage rewrites and clone decisions, and the language's interface. `--export` writes static pages; `--query` runs read-only SQL.

---

## Building & Testing

### Prerequisites
- `clang++` with C++23 support
- Boehm GC (`bdw-gc`: `-lgc -lgccpp`)
- LLVM (with `llvm-config` in `PATH` or `/opt/homebrew/opt/llvm/bin/llvm-config`)
- GNU `make`

### Build & Test Commands
```bash
make -j8            # builds dparser/, ifa/, and ./langwb
make test           # runs ./langwb --smoke, examples/minilang/*.ml, and tests/run_tests.sh
make clean          # removes langwb objects and binary
make distclean      # also cleans dparser/ and ifa/
```

### Subtree Sync Targets
`ifa/` and `dparser/` are managed as git subtrees (`ifa-remote`, `dparser-remote`):
```bash
make pull-ifa       # git subtree pull --prefix=ifa ifa-remote main --squash
make push-ifa       # git subtree push --prefix=ifa ifa-remote main
make pull-dparser   # git subtree pull --prefix=dparser dparser-remote main --squash
make push-dparser   # git subtree push --prefix=dparser dparser-remote main
```

---

## Usage

```bash
# Run the full F0–F4 + Zero-C++ smoke test suite (31 cases)
./langwb --smoke

# Evaluate an expression directly
./langwb -e "let x = 7 in clamp(x * 2, 1, 10) + clamp(3, 1, 10)"

# Run a minilang file
./langwb examples/minilang/reflect.ml

# Compile a file AOT to a standalone native executable (or emit LLVM IR)
./langwb build examples/minilang/step6_demo.ml -o step6_demo && ./step6_demo
./langwb build examples/minilang/hello.ml -o hello.ll --emit-llvm

# Start the Language Server (JSON-RPC 2.0 over stdio: diagnostics, hover, go-to-definition)
./langwb --lsp

# Record a compilation and browse it: parses, macro steps, IFA runs, the analysis stage, interface
# (guide and reference: docs/EXPLORER.md)
./langwb explore examples/minilang/contour_spec.ml

# List the names programs in a language see (its `provide` interface)
./langwb --print-interface examples/langs/mlite

# Inspect CST, expanded hygienic SyntaxObj, or IFA AnalysisAttrs
./langwb --dump-cst -e "1 + 2 * 3"
./langwb --dump-expanded examples/minilang/reflect.ml
./langwb --dump-attrs examples/minilang/reflect.ml

# Start the interactive REPL
./langwb --repl
```

### REPL Commands
- `<expr>` — evaluate expression through the staged pipeline and print `=> <value>`
- `:cst <expr>` — dump the DParser CST before evaluation
- `:expand <expr>` — dump the analysis-stage expanded `SyntaxObj` with scope sets
- `:attrs <expr>` — dump IFA's inferred `AnalysisAttrs` (types, constants, record fields)
- `:quit` / `:q` — exit

### Grammar Table & Meta-Module Disk Caches
Compiled grammar tables are cached in `$XDG_CACHE_HOME/langwb/grammars` (or
`~/.cache/langwb/grammars`), and compiled Phase-1 macro/check/hook object files
are cached in `$XDG_CACHE_HOME/langwb/meta` (or `~/.cache/langwb/meta`): each
is rebuilt automatically when the `langwb` binary changes.
`LANGWB_GRAMMAR_CACHE=<dir>` and `LANGWB_META_CACHE=<dir>` move them, and
setting either to `off` disables it.

### Debug Environment Variables
- `LANGWB_TRACE=1` — print each smoke test case as it runs
- `LANGWB_DUMP_IF1=1` — dump generated IF1 and verbose IFA diagnostics
- The rest (`LANGWB_IFA_RUNS`, `LANGWB_DEBUG_PURITY`, …) are listed in [docs/REFERENCE_MANUAL.md §9](docs/REFERENCE_MANUAL.md#9-environment-variables).

---

## Examples (`minilang`)

`langwb` ships with an expression-oriented experimental core language (`minilang`) featuring `let` bindings, `if/then/else`, lambdas/closures (`fn(a, b) => ...`), records (`{ x: 1, y: 2 }`) and field access (`p.x`), dynamic syntax extensions (`unless`, anaphoric `aif`), custom primitives (`clamp`, `runtime_val`), `comptime(...)`, and analysis-stage attribute-driven macros (`pow_opt`, `if_const`, `sum_fields`).

### 1. Custom Primitive with Transfer Function & Inline LLVM Emitter ([`examples/minilang/hello.ml`](examples/minilang/hello.ml))
```text
let x = 7 in
clamp(x * 2, 1, 10) + clamp(3, 1, 10)
```
```bash
$ ./langwb examples/minilang/hello.ml
13
```
`clamp` folds constant arguments inside IFA's `AType` lattice and emits inline LLVM `icmp`/`select` instructions with no runtime call.

### 2. IFA-Driven Compile-Time Record Reflection ([`examples/minilang/reflect.ml`](examples/minilang/reflect.ml))
```text
let id = fn(v) => v in
let p = id({ x: 10, y: 20, z: 12 }) in
sum_fields(p)
```
```bash
$ ./langwb examples/minilang/reflect.ml
42
```
IFA infers `p`'s concrete `Type_RECORD` fields `{x, y, z}` through the unannotated polymorphic function `id`. Analysis-stage `sum_fields(p)` queries `AnalysisAttrs` and hygienically synthesizes `let r = p in r.x + r.y + r.z`.

### 3. In-Language `comptime(...)` Feeding Analysis-Stage Specialization ([`examples/minilang/comptime.ml`](examples/minilang/comptime.ml))
```text
let n = comptime(let sq = fn(x) => x * x in sq(3) - 6) in
pow_opt(2, n)
```
```bash
$ ./langwb examples/minilang/comptime.ml
8
```
`comptime(...)` compiles and runs `sq(3) - 6` at compile time via IFA + LLVM LLJIT (`3`), IFA propagates `n == 3`, and analysis-stage `pow_opt` unrolls `pow_opt(2, n)` into `let b = 2 in b * b * b`.

### 4. Hygienic & Anaphoric Macros
```bash
# Hygienic macro: macro-introduced `let tmp = 7` does NOT capture caller's `tmp = 100`
$ ./langwb -e "let tmp = 100 in with_tmp(7, tmp + 1)"
108

# Dynamically extended syntax form: `unless`
$ ./langwb -e "unless 1 > 2 then 42 else 99"
42

# Explicit hygiene opt-out (anaphoric `aif` binds `it` in caller scope)
$ ./langwb -e "aif 10 + 5 then it * 2 else 0"
30
```

### 5. Zero-C++ `#lang` Modules & Interposition Hooks ([`examples/langs/mydsl.lang`](examples/langs/mydsl.lang), [`examples/minilang/use_mydsl.ml`](examples/minilang/use_mydsl.ml), [`examples/minilang/use_scaled.ml`](examples/minilang/use_scaled.ml))
```text
#lang mydsl
when my_abs(0 - 5) > 2 do
  pick_const(magic + 1, triple(magic + 4), 0)
otherwise
  999
```
```bash
$ ./langwb examples/minilang/use_mydsl.ml
42

$ ./langwb examples/minilang/use_scaled.ml   # `#lang scaled` interposes on `#%datum` (x10)
50

$ ./langwb examples/minilang/use_racket_demo.ml  # `for_syntax`, `syntax_rule`, `syntax_expand`, syntax properties
42
```
`mydsl.lang` defines its own grammar rule (`when..do..otherwise`), hygienic form/call macros (`when_expr`, `triple`), IFA-driven analysis macro (`pick_const`), foreign C primitive + custom IFA transfer function (`my_abs` → libc `labs`), and `#%module-begin` prelude hook (`magic = 10`) — all in `langwb` with zero C++. `racket_demo.lang` demonstrates `for_syntax` shared Phase-1 helpers, declarative `syntax_rule` pattern macros with DParser syntax classes (`$x:expr`), and Turnstile-style cooperative macros using `syntax_expand` + `syntax_set_property`/`syntax_property`/`syntax_has_property`.

`#lang <name>` is looked up as `<name>.lang` in the source file's directory (and its `langs/`), the working directory (`.`, `langs/`, `examples/langs/`), each `LANGWB_LANG_PATH` entry (`:`-separated), and `langs/` / `examples/langs/` next to the `langwb` executable. A `.lang` file's own `#lang` line is looked up next to that file first, so a language can build on another in the same directory. `import "path";` resolves relative to the importing file first.

### 6. MLite: a small ML written entirely in `.lang` ([`examples/langs/mlite.lang`](examples/langs/mlite.lang), [`examples/mlite/`](examples/mlite/))
```text
#lang mlite
import "std/result.mlite";

type Expr = Lit(n) | Add(lhs, rhs) | Div(lhs, rhs);

fun eval_expr(e) =
  case e of
    Lit(n)    => Ok(n)
  | Add(l, r) => eval_expr(l) |> and_then(fn (lv) => eval_expr(r) |> map_ok(fn (rv) => lv + rv))
  | Div(l, r) => eval_expr(r) |> and_then(fn (rv) => eval_expr(l) |> and_then(fn (lv) => safe_div(lv, rv)))
  end;

Add(Lit(40), Div(Lit(6), Lit(3))) |> eval_expr |> unwrap_ok_or(0)
```
```bash
$ ./langwb examples/mlite/expr_eval.mlite                         # JIT
$ ./langwb build examples/mlite/aot_cli.mlite -o aot_cli && ./aot_cli   # standalone binary
```
MLite (the Step 11 dogfood language, [docs/STEP11_DOGFOOD_LANG.md](docs/STEP11_DOGFOOD_LANG.md)) replaces minilang's grammar and adds `val`/`var`/`fun`/`fn`, `let ... in ... end`, `case ... of ... end`, `while`/`for`/`do`/`unless`, `|>`, `and`/`or`/`not`, an analysis-stage `fast_pow`, `check call safe_div`/`assert`, C prims, a `module_begin` hook, and `using syntax power in { a ** b }`, with a multi-file stdlib under `examples/mlite/std/`. Its programs see only what it provides and declare only `import`, `export`, `type` and `syntax_rule`. [docs/TUTORIAL.md](docs/TUTORIAL.md) builds the same language step by step (`examples/tutorial/`).

### 7. Calc: math notation, where juxtaposition is a product or a call ([`examples/langs/calc.lang`](examples/langs/calc.lang), [`examples/calc/`](examples/calc/))
```text
#lang calc
newton(f, df, x, n) = if n == 0 then x else newton(f, df, x - f x / df x, n - 1);
sq2(x) = x^2 - 2;
dsq2(x) = 2x;
println(newton(sq2, dsq2, 1.0, 6));   # 1.414213562373095
```
Calc (Step 16, [docs/STEP16_CALC.md](docs/STEP16_CALC.md)) is written the way math is written on paper: `2x` and `g t` are products, `f x` and `sin x^2` are calls. The grammar cannot tell `g t` from `f x`, so it gives both readings (a GLR `Amb`); the language's macros drop readings that cannot be right (`2 x` is never a call) and IFA decides the rest: a reading is valid when the program type-checks. `/` is real division (`1/2` is `0.5`); `^` with a small constant exponent is multiplied out by the analysis stage, and is libm's `pow` otherwise; `sum(i, 1, n, body)` is written out when its bounds are known ([`poly.calc`](examples/calc/poly.calc)). Units are ordinary values from [`std/units.calc`](examples/calc/std/units.calc): `9.81 m / s^2` is a quantity, `println(t)` prints `2.019275109384609 s`, and adding seconds to metres per second fails at compile time with `cannot add s and m/s` ([`kinematics.calc`](examples/calc/kinematics.calc)). Vectors and matrices are records from [`std/vec.calc`](examples/calc/std/vec.calc): `2 v` scales, `R v` rotates, and adding a 2-D vector to a 3-D one fails at compile time ([`vectors.calc`](examples/calc/vectors.calc)). `./langwb explore examples/calc/kinematics.calc` shows each juxtaposition and the probe that settled it. **[docs/CALC.md](docs/CALC.md)** is the guide: writing Calc, and how its `.lang` works.

Own (Steps 17–24, [docs/STEP17_OWNERSHIP.md](docs/STEP17_OWNERSHIP.md)–[docs/STEP24_FAILURE.md](docs/STEP24_FAILURE.md)) has Rust's ownership and borrowing with no type or ownership declarations: programs move, `copy` or lend (`&x`, `&mut x`, or implicitly) a value at each use, and the workbench infers from the whole program, per contour, whether each function reads, writes or keeps each parameter (hover shows it, with the reason). A use after a move, a borrow stored or returned (other than a borrow of a parameter), a value used while lent mutably, or a closure that outlives what it borrows is a compile-time error with a note at its cause ([`stack_bad.own`](examples/own/stack_bad.own)). A type's `drop` runs once when its owner's scope ends ([`files.own`](examples/own/files.own)), and `OWN_ORACLE=1` checks that at run time. Own also infers unwritten-value sharing without `Rc`, race-free `scope`/`spawn` tasks over `shared` cells and `mutex`es (with inferred lock-order deadlock checking and optional `OWN_THREADS=1` pthreads), `no collector;` deterministic deallocation/reference counting, branch-narrowed integer ranges (rejecting always-zero divisors), opt-in `must ... by ...` linear values, nested patterns, and Verse-style `try`/`fail`/`?` undoable transactions. **[docs/OWN.md](docs/OWN.md)** is the guide.

---

## Status & Limitations

`langwb` is an active research prototype. Current limitations being addressed on the roadmap (see [docs/ROADMAP.md](docs/ROADMAP.md) and [reviews/2026-11-22-review.md](reviews/2026-11-22-review.md)):
- **Guest language:** Top-level evaluation (`eval_value`) and AOT binaries (sharing the unified `src/runtime/langwb_rt.c` runtime) print `int64`, `float64` (the shortest text that reads back as the same value, always with a `.` or an exponent: `0.30000000000000004`, `2.0`, `1e+20`), `bool` (`true`/`false`), `string` (with `\n`/`\r`/`\t`/`\"`/`\\` escaping), runtime-tagged heterogeneous/nested `list` (`[1, "two", true, [3, 4]]`), `record`, ADT variant, and `<fn>` values. Supported features include `true`/`false` literals, `rec` recursion, `{ def ...; ... }` blocks with mutual recursion, lexical closure capture (including nested/curried closures, record-stored closures, and per-`def` call-graph capture fixpoints), local assignment (`x = e`), mutable record fields (`p.x = e`), `while cond do body` loops, `print`/`println` I/O, GC-allocated strings (`string_concat`, `string_length`, `string_equal`, `string_slice`, `int64_to_string`, `string_to_int64`), runtime-tagged lists (`head`, `head_str`, `head_bool`, `head_list`, `head_tag`), algebraic data types (`type Option = None | Some(val);` with per-variant IFA `CreationSet`s and branch-narrowing `match`), multi-file `import`/`export` modules (per-module hygiene scopes, explicit exports, single instantiation), grammar-checked quasiquote (`` `[expr| ... ,(x) ... ] ``), `analysis_field_name`, `syntax_core_form_is`, `syntax_free_identifiers_equal`, and per-contour `analysis_contour_*` queries. Float literals need a digit on both sides of the `.` (`1.5`, `2.5e-1`, `1e3`; `1.` is a syntax error); `int64` and `float64` mix in arithmetic and `==`, and a list cannot hold a `float64` yet. Known limits: `match` does not test a record's shape at run time (record patterns must match statically), or take apart an ADT value inside a list.
- **Declaration parsing & scoped syntax:** `grammar` declarations use native DParser `.g` syntax (`+=` extend, `:` define new, `:=` replace, `|` alternatives, and `grammar { ... }` blocks — legacy outer-quoted `"..."` RHS strings are rejected). Declaration bodies (`macro`, `hook`, `for_syntax`, `check [core|call]`, `prim ... transfer`, and unquoted `syntax_rule` templates) are parsed eagerly at declaration time with the active guest grammar (locking syntax/precedence and reporting syntax errors at source `L:C`), while expansion and LLJIT compilation remain lazy. Mid-file declarations, hygienic helper non-terminals (`grammar_add_rule`), eagerly compiled lexically scoped syntax regions (`syntax_ext` / `using syntax <ext> in { ... }`), and GLR `Amb` nodes (including nested ambiguities) with linear 3-tier disambiguation are implemented.
- **Higher-order contour cloning & static checks:** Decision-keyed syntactic cloning specializes `let`, `def`-block, and record-stored functions across mixed-arity record contours, ADT variants, and bounded re-analyzing constant splits; `.lang` modules can declare custom analysis-stage static checks (`check [core|call] <target> => ...;` + `syntax_error`), which run on the syntax-stage expanded tree under `opts.staged`.
- **Rules to know:**
  - **Constructor patterns list every field.** A `match` arm on a variant must have one sub-pattern per field. `Some => 1` is rejected with `pattern 'Some' has 0 field(s); variant 'Some' has 1`. Write `Some(_) => 1` to ignore the payload. Nullary variants are written bare (`None => 0`).
  - **Constructors are module-private unless exported.** An importer sees a module's constructors only if the module exports the type name (`export Option;`, which exports all its variants) or the constructor names (`export Some, None;`). Otherwise the importer cannot call them or match on them (`constructor 'Some' of type 'Option' is not exported by module 'lib.ml'`). The module's own code and its exported functions still use them, and their values still print. When two modules define types with the same name, the later one is renamed `<module>::<Type>` inside IFA, so the variants of both stay distinct; values still print by constructor name (`Algo(2)`).
  - **`export grammar` exports the module's syntax.** It merges the module's `grammar` rules into the importer, together with the form macros (`syntax_rule form`, `macro form`) that expand those productions. Diagnostics from an imported module are prefixed with its path (`lib.ml:3:2: unbound identifier 'nope'`); the LSP shows them at the top of the importing document. Macros declared in guest code (`syntax_rule`, `macro`, `analysis_macro`, and those inside a `syntax_ext`) are hygienic: identifiers in their templates refer to the top-level `def`s of the file that declares them, whether the macro is used in that file or exported, even when the use site shadows the same names.
  - **Patterns.** In a pattern, a name starting with an uppercase letter is always a constructor (an unknown one is an error, never a new binding); lowercase names bind. Patterns nest (`Add(Num(0), e)`), and may be integers, strings, `true` and `false`; a name is given once per pattern, and a float is no pattern. The same in MLite and Own; minilang also has lists (`[a, b | t]`, `[a, b]`) and records (`{x: Num(n)}`).
  - **`==` on constructors.** Two values of the same ADT can be compared when at least one side can only be a nullary constructor: `x == None`, `c == Red`, `None == None`. That compares variants. Comparing two values that may both carry fields (`Some(1) == Some(1)`) is rejected; use `match`. `==` on other types requires both sides to be numbers (`int64` or `float64`; `1 == 1.0` is `true`), both `bool`, or both `string`.
  - **ADT values are mutable records.** Variant fields can be assigned (`o.val = 5` turns `Some(1)` into `Some(5)`). The synthesized `_tag` field cannot (`cannot assign to '_tag'`).
  - **`import` is a top-level declaration.** It is written `import "path";` at the top level of a file; elsewhere (for example inside `{ ... }`) it is a syntax error with that explanation. A module's top-level expressions run once, when it is first imported. A program whose last form is an `import` evaluates to that module's last expression.
  - **String conversions do not report errors.** `string_to_int64` parses a leading integer and ignores the rest (`string_to_int64("12abc")` is `12`, `string_to_int64("x")` is `0`), and `string_slice` clamps its bounds to the string.
  - **Printing recursive values.** Records and ADT values print to any depth. A value that contains itself prints `<cycle>` where it recurs (`Cons(1, <cycle>)`), a shared but acyclic value prints in full at each use, and nesting deeper than 1000 levels ends in `...`. A field that holds both an `int64` and a record (`r.n = r` after `{n: 0}`) has no runtime tag and prints `<union>`.
  - **Field assignment goes through `field_lhs`.** `obj.f = e` is parsed by the core non-terminal `field_lhs`, which covers identifiers, `( expr )`, field chains (`a.b.c`) and calls (`f(x).y`). A grammar that adds a new postfix form to `expr`, such as indexing `a[i]`, must also add it to `field_lhs` (`grammar field_lhs += ...`) before `a[i].f = e` parses.

---

## Repository Layout

```text
langwb/
├── Makefile
├── README.md
├── docs/
│   ├── TUTORIAL.md            # Build a language: MLite in nine steps
│   ├── REFERENCE_MANUAL.md    # Reference: commands, declarations, core forms, compile-time API, primitives
│   ├── CALC.md                # Calc language guide (juxtaposition GLR disambiguation, units, vectors)
│   ├── OWN.md                 # Own language guide (inferred ownership, borrows, tasks, no-collector, undo)
│   ├── EXPLORER.md            # `langwb explore`, the compilation explorer: guide and reference
│   ├── SKETCH.md              # Architecture & resolved design decisions
│   ├── ROADMAP.md             # Completed milestones & next steps (Steps 12–24)
│   └── STEP11..STEP24_*.md    # Per-step design notes & friction logs (MLite, Diagnostics, Modules, Explorer,
│                              # Attributes, Interface, Calc, Own, Concurrency, No-Collector, Lock Order,
│                              # Ranges, Must-Use, Patterns, Failure/Undo)
├── dparser/                   # git subtree (scannerless GLR parser)
├── ifa/                       # git subtree (iterative flow analysis + C/LLVM/LLJIT)
├── src/
│   ├── diag/                  # Structured diagnostics, source ranges, note provenance
│   ├── parse/                 # DynamicGrammar, CstNode, GrammarDef IR, GrammarCache, disk cache, Str
│   ├── syntax/                # SyntaxObj, ScopeSet, ScopeAllocator, BindingEnv, syntax properties
│   ├── macro/                 # MacroContext, hygienic MacroExpander, local_expand, interposition hooks
│   ├── ifa_bridge/            # PrimRegistry, Meta-ABI, resolve, IF1 lowering, post-analyses, attrs, emit, LLJIT
│   ├── runtime/               # Unified C runtime (langwb_rt.c -> liblangwb_rt.a / liblangwb_rt_nc.a)
│   ├── explore/               # SQLite compilation record DB, HTTP explorer server, embedded UI assets
│   ├── workbench/             # Workbench runtime, EvalContext, contour cloning, explorer site, LSP
│   └── cli/                   # CLI driver, AOT build, file runner, REPL, LSP, smoke test suite
├── examples/
│   ├── langs/                 # Zero-C++ #lang modules (prelude, mydsl, scaled, racket_demo, mlite, calc, own)
│   ├── minilang/              # Runnable minilang & #lang example programs
│   ├── mlite/                 # MLite target programs (+ .expected) and stdlib (std/)
│   ├── calc/                  # Calc examples (newton, kinematics, poly, vectors) and stdlib (std/)
│   ├── own/                   # Own examples (ownership, borrows, drops, tasks, locks, must-use, try/fail)
│   └── tutorial/              # docs/TUTORIAL.md's steps: step<N>.lang, programs, .expected
└── tests/
```
