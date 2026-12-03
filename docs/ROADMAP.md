# `langwb` Roadmap

This document tracks what `langwb` has completed and the next milestones toward a full zero-C++ programming language workbench built on DParser (scannerless GLR) and IFA (whole-program iterative flow analysis + LLVM ORCv2 LLJIT).

See [SKETCH.md](SKETCH.md) for architectural design decisions, [STEP11_DOGFOOD_LANG.md](STEP11_DOGFOOD_LANG.md) for the Step 11 dogfood language design, and [../reviews/](../reviews/) for the technical reviews that shaped Steps 1–10.5.

---

## Completed Milestones

### Foundation (F0–F4)
- **F0:** In-memory DParser (`mkdparse_from_string` → binary tables) → CST → IF1 → IFA → LLVM LLJIT vertical slice.
- **F1:** `PrimRegistry` with persistent C++23 transfer functions, debug monotonicity checking, and inline LLVM IR emission (`llvm_emit_get_var` / `llvm_emit_put_result`).
- **F2:** Composable `GrammarDef` IR, content-addressed `GrammarCache`, and Racket-style sets-of-scopes hygiene (`SyntaxObj`, `ScopeSet`, `BindingEnv`, form & call macros, explicit `unhygienic_ident` opt-out).
- **F3:** `AnalysisAttrs` snapshot surviving `ifa_reset()`, staged `Stage-0 → IFA Analyze → Stage-1` attribute-driven macros (`pow_opt`, `if_const`, `sum_fields`).
- **F4:** `Workbench` runtime, `comptime(...)` via LLJIT, CLI file runner, and interactive REPL.

### Racket-Inspired Zero-C++ Language Construction
- In-process LLJIT execution (`llvm_jit_execute_in_process`), persistent pre-compiled LLJIT modules (`compile_persistent_i64` / `run_persistent_i64`), and Phase-1 Meta-ABI (`stx_*`, `attr_*`, `grammar_add_rule`).
- `#lang <module>` protocol with nested `#lang` inheritance and Racket-style core interposition hooks (`hook module_begin`, `hook datum`, `hook app`, `hook field`, `hook record`) with phase separation (`run_hooks = false`); Stage-1 hooks (`hook stage1_record`, …) run after Stage 1's final round (Step 16 M5).
- `for_syntax` shared Phase-1 bindings, `stx_local_expand` (re-entrant Turnstile-style cooperative expansion), syntax properties (`stx_set_prop` / `stx_get_prop` / `stx_has_prop`), declarative `syntax_rule` pattern macros with DParser syntax classes (`$x:expr`, `$id:ident`, `$n:int`), and foreign C primitives with guest-written IFA transfer functions (`prim ... c_call ... transfer => ...`).

### Post-Review Hardening & Core Architecture (Steps 1–4)
- **Step 1 (`7bb971c`):** Stage-1 macro fallbacks (returning `stx_call()` declines rewrite cleanly; `pow_opt` falls back to `_CG_wb_pow_i64`), quiet `parse_check`, `tests/run_tests.sh` suite, and README status/limitations.
- **Step 2 (`cce7c06`):** Per-rule `CoreRuleMeta` (`core(...)` role annotations via DParser rule indices with zero `dparser/` edits), expander/hooks/lowering dispatched on core tags rather than literal text, dedicated name-resolution pass with `line:col` + macro expansion provenance traces, `rec` (`letrec`), general call expressions (`(fn(x)=>x)(3)`, `p.f(1)`), and tree-walking Meta-ABI (`stx_is_core`, `stx_num_args`, `stx_text_eq`, `stx_symbol_eq`).
- **Step 3 (`b82590f`):** `seq`/`define` blocks (`{ def ...; ... }`) with Racket-style two-pass partial expansion and mutual recursion, self-hosted DParser `decl_grammar_` with `parse_prefix`, form-by-form top-level parsing (mid-file declarations & macro-generated `grammar_add_rule` taking effect for subsequent forms), variadic ellipsis (`$xs:expr...`) in `syntax_rule`, `stx_binding_eq`, and zero-C++ `examples/langs/prelude.lang` booted under `langwb --bare`.
- **Step 4 (`694e807`):** Per-contour IFA attributes (`ContourAttr`, `FnContourInfo`, `attr_contour_*`), decision-keyed syntactic function cloning (zero clones when contours agree; polymorphic `sum_fields` specialized per record shape), and bounded demand-driven constant splitting (`pow_opt(2, n)` unrolled per constant call site while runtime call sites use the generic fallback).
- **Hardening Step 4.5 (`ca5b727`..`8bdf821`):** Real closure capture of outer locals (via IF1 `Partial_OK` closures + LLVM partial-application closure emission in `ifa/codegen/cg_emit_llvm.cc`, including curried and recursive capturing closures); extracted contour cloning into `src/workbench/contour_clone.cc`, unified the staged pipeline into `Workbench::run_staged_and_jit_i64`, and added a bounded `analyze → Stage-1 → analyze` re-analysis loop so demand-driven constant splitting propagates through expressions (`pow_opt(2, n + 1)`) and nested calls (`f(n) => g(n)`); threaded `SyntaxObj` `line:col` and macro expansion provenance onto `WbSymbol`/`WbAST` so IFA errors report `<input>:L:C` or `<macro:name@L:C>`.
- **Step 5 (Scoped Syntax, GLR Ambiguity as Data & Grammar Hygiene):**
  - Lexically scoped syntax regions (`syntax_ext <name> { ... };` and `using syntax <ext> in { ... }`, plus loading `.lang` modules as scoped extensions) with balanced raw-block isolation, `GrammarCache` reuse, enclosing lexical scope preservation, and zero leakage outside the region.
  - GLR ambiguity as data (`CoreFormKind::Amb` via DParser's `ambiguity_fn` with zero `dparser/` edits) with 3-tier disambiguation: Tier 1 (parse precedence / `using syntax` isolation), Tier 2 (expansion-tier elimination of invalid/unexpanded alternatives), Tier 3 (IFA analysis-tier type-directed disambiguation, e.g. resolving `@p` on records vs `@n` on integers in the same program), and clear diagnostics listing conflicting alternatives when unresolved.
  - Grammar hygiene for macro-generated non-terminals: `grammar_add_rule` automatically scopes newly introduced helper non-terminals per macro invocation and rewrites references in subsequent rules from the same macro call.
- **Step 6 (Richer Guest Language & Metaprogramming Ergonomics):**
  - Immutable GC-allocated lists (`[]`, `[e1, e2, ...]`, `nil`, `cons`, `head`, `tail`, `is_nil`, `list_len`), structural `match` (`match scrut { pat => body, ... }` for integers, wildcards, bindings, `[]` / `[h | t]`, and `{ x: a, y }` record destructuring), and `attr_field_name(stx, idx)` so Stage-1 macros like `sum_fields` can be written 100% in guest code.
  - Grammar-checked quasiquote syntax (`` `[nt| ... ,(expr) ... ] ``) parsed and validated at compile time against the active `GrammarDef` with guaranteed-fresh splice placeholders.
  - Generalized top-level `EvalValue` / `eval_value` supporting `int64`, `bool` (`true`/`false`), `string`, `int64` `list`, `record`, and `<fn>` values in the CLI and REPL.
- **Step 7 (Deeper IFA Integration & Diagnostics):**
  - Declarative Stage-1 static semantics (`check <core_or_call_name> => <guest-expr>;`) with `stx_error(node, msg)`, `attr_is_type`, `attr_has_field`, and `attr_is_monomorphic` in the Phase-1 Meta-ABI so `.lang` modules can enforce domain-specific contracts and compile-time lints with exact `line:col` diagnostics.
  - Higher-order contour cloning extended to `def` blocks (`CoreFormKind::Seq`) and record-stored functions (`let ops = { total: fn(p) => ... } in ops.total(...)`), plus unified `Fun`-clone contour collection in `analyze_syntax` so polymorphic functions called with mixed-arity records (`{a, b}` + `{x}`) specialize cleanly.
- **Step 8 (Compiler Tooling — AOT Driver & Language Server):**
  - **AOT compiler driver (`langwb build <file> [-o <out>] [--emit-llvm]`):** Compiles guest programs through the full staged pipeline (`Parse → Stage-0 → IFA Analyze → Stage-1 / Contour Cloning → Final IFA → LLVM IR`) and either emits LLVM IR (`--emit-llvm`) or links a standalone native executable with Boehm GC and the precompiled `liblangwb_rt.a` runtime (`src/runtime/langwb_rt.c`) via `fork`/`execvp` + `mkstemps` in `$TMPDIR` (supporting `int64`, `bool`, `string`, `int64` `list`, and `record` results).
  - **Language Server (`langwb --lsp`):** JSON-RPC 2.0 stdio LSP server backed by `Workbench::inspect_document`, a recursive-descent `JsonParser`, `tmpfile()` stderr capture (no pipe-buffer deadlock), `positionEncoding: "utf-8"`, live diagnostics (`textDocument/publishDiagnostics` with `<macro:name@L:C>` call-site mapping), hover-to-see-inferred-type/const/fields (`textDocument/hover`), and go-to-definition (`textDocument/definition`).
- **Post-Step-8 Ergonomics & Review Hardening (`4595a57`, `455c599`):**
  - Native DParser `.g`-style `grammar` declarations (`+=` extend, `:` define new, `:=` replace, `|` alternatives, `grammar { ... }` blocks) rejecting legacy quoted RHS rules, plus unquoted eagerly grammar-checked `syntax_rule` templates with same-length placeholder column preservation.
  - Eagerly parsed `SyntaxExtDelta` replaying `GrammarOp`s (`clear`/`add`) and `stage0` macros cleanly without re-parsing on each `using syntax`.
  - Nested GLR `Amb` resolution (`@(@p)`) preserving `PNode::ambiguities` on non-primary DParser branches and recursing into nested `Amb` alternatives while staying $O(k \cdot a)$ for independent sites; accurate file `L:C` offsets on declaration-body syntax errors; `true`/`false` literals and `\n`/`\r`/`\t` string escaping (list printing upgraded to runtime-tagged heterogeneous lists in Step 10).

- **Step 9 (Runtime Hygiene & Known Issues):**
  - **Unified JIT & AOT runtime:** Built `src/runtime/langwb_rt.c` directly into `langwb` (and `liblangwb_rt.a` for AOT) with a pluggable `_CG_wb_set_emit_sink`, removing all duplicate `_CG_wb_*` definitions from `workbench.cc` and `bridge.cc`.
  - **Diagnostics & capture hardening:** Human-readable record class names (`record { a, b }` instead of `__wb_rec_1`), upfront arity-mismatch errors (`wrong number of arguments to 'f': expected N, got M`), `check [core|call]` validation + unmatched-target warning, hard errors on missing recursive captures in `collect_free_captures`, and a per-`def` call-graph fixpoint for `Seq` closures so capture-free siblings remain plain functions.
- **Step 10 (Core Guest-Language Gaps):**
  - **Mutation & iteration:** Assignable locals (`x = expr`, `CoreFormKind::Assign`), mutable record fields (`p.x = expr`, `CoreFormKind::SetField`), and `while cond do body` loops (`CoreFormKind::While` via `if1_loop`).
  - **I/O & strings:** `print` / `println` (writing to `stdout` in both JIT and AOT across `int64`, `bool`, `string`, and lists), plus GC-allocated `str_concat`, `str_len`, `str_eq`, `str_slice`, `int_to_str`, and `str_to_int` in `src/runtime/langwb_rt.c`.
  - **Minimal tagged values & heterogeneous lists:** Runtime-tagged `WbCons` (`WB_TAG_INT`/`BOOL`/`STR`/`LIST`/`OBJ`) with `cons`, `head_tag`, `head_str`, `head_bool`, and `head_list`, supporting heterogeneous and nested lists (`[1, "two", true, [3, 4]]`) end-to-end in JIT `eval_value` and AOT binaries.
  - **Multi-file `import` / `export`:** Hygiene-preserving module imports (`import "path";` / `import name;`) with per-module `ScopeId`, explicit `export` lists (values, macros, `syntax_ext`, and opt-in `export grammar;`), private hiding, and single instantiation per program on diamond imports.
- **Step 10.5 (Sum Types / ADTs in IFA):**
  - Declarable variant types (`type Option = None | Some(val);`, `type Result = Ok(val) | Err(msg);`, recursive `type Expr = Lit(n) | Add(lhs, rhs);`) with constructor calls/nullary literals and `match` patterns (`None`, `Some(v)`, `Add(l, r)`).
  - Each variant lowers to a distinct `Type_RECORD` class (`T::V`) with its own `CreationSet`; `match` lowers to IFA's `P_prim_isinstance` with branch-sensitive SSU narrowing (preserving per-variant field types such as `Ok(int64)` vs `Err(string)` in the same `Result`), dead-arm elision, and contour specialization on variant (plus a `cg_isinstance_tag_targets` `Sym::id` matching fix in `ifa/codegen/codegen_common.cc`).

- **Step 11 (Dogfood: MLite, a small ML in `.lang`):** see [STEP11_DOGFOOD_LANG.md](STEP11_DOGFOOD_LANG.md).
  - `examples/langs/mlite.lang` replaces the minilang grammar and implements `val` / `var` / `fun` / `fn`, multi-binding `let`, `if`, `case ... of` over ADTs (a guest `form_macro`), `while` / `for` / `do` / `unless`, records, `|>`, `and` / `or` / `not`, Stage-1 `fast_pow`, `check call safe_div` / `assert`, C prims (`llabs`, `clock`, `exit`), a `module_begin` hook, and `syntax_ext power` (`**`), with no MLite-specific C++.
  - Multi-file stdlib `examples/mlite/std/{option,result,list,assert}.mlite` and four target programs (`expr_eval`, `wordcount`, `graph_cycle`, `aot_cli`) tested under the JIT, as AOT binaries, and through the LSP.
  - Friction log FL-1..FL-23. General workbench fixes made along the way (each with a minilang-only test): `for_syntax` under replaced grammars (FL-1), top-level syntax-error locations (FL-3), Meta-ABI `stx_text` / `stx_copy_loc` (FL-6/7), `syntax_rule` template termination (FL-9), imports of `#lang` modules / nested ADTs / aliases used by value defs (FL-12..14), `#lang` checks on library functions (FL-17), prim monotonicity with constant widening (FL-19), working-directory-independent `#lang` lookup (FL-20), and LSP hover / `using syntax` positions / cross-file definition (FL-21..23).

---

## Next Steps

Step 11's dogfood language (MLite) produced the friction log that drives Steps 12–13 (with module semantics split out as Step 12.5), and Step 16's (Calc) adds to Step 14's. Steps 12, 12.5, 13, 15 and 16 are done; **Step 14 is next**. Items under *Deferred* wait for a concrete need or profiling data.

### Step 12 — Diagnostics in the Language Author's Terms
Plan, baseline, and milestones: [STEP12_DIAGNOSTICS.md](STEP12_DIAGNOSTICS.md). **Done** (M0–M4): structured diagnostics with one rendering path, guest-term type errors and macro provenance notes, `stx_describe`, `const` bindings, `reserve`d keywords, grammar-priority warnings, and an LSP that evaluates each document in a forked worker with a timeout.
- **Structured diagnostics:** replace stderr text parsing with `std::vector<Diagnostic>` (severity, range, message, `relatedInformation` for macro provenance) produced throughout the pipeline.
- **Custom language diagnostics:** beyond the `__wb_*` name leaks and arity message fixed under *Known Issues*, map the remaining IFA failures (`expression illegal: int64`, `expression has no type`, etc.) back to guest constructs, and let `.lang` modules customize error messages for their own forms.
- **Richer LSP:** multi-line hover spans and debounced / isolated document evaluation, built on the structured diagnostics.
- **From the Step 11 friction log** (baselines recorded verbatim in `tests/run_tests.sh`):
  - Template-relative positions in `syntax_rule` expansions (FL-11) and macro-relocated template nodes surfacing in hover (`__wb_is_variant(...)` on a `case` pattern); `match` / `__wb_fn_N` / `__wb_deffn_*` / `<input>` wording leaks and duplicated `expression has no type` errors (H2).
  - A diagnostic for operator-priority productions mixed with rule-level `$left N` (FL-2), and opt-in reserved keywords (FL-4).
  - Immutable bindings (`val` is assignable, FL-10): a `const` flag on binding forms or a Meta-ABI path from an identifier to its binder.

### Step 12.5 — Module Semantics
Plan, baseline, and milestones: [STEP12_5_MODULE_SEMANTICS.md](STEP12_5_MODULE_SEMANTICS.md). **Done** (M0–M4): a module's meaning comes from its own text and its explicit imports.
- Constructor visibility follows import edges, with re-export by `export T;` (FL-15); `module_begin` wraps only the entry module's own forms, and imports run before them (FL-18); a header-less module is in the base language rather than a copy of its first importer.
- Fixed along the way: positions in imported `#lang` modules (one line early), a type reached by a second import edge after a name collision qualified it, and the entry's `#lang` macros now carry the entry's scope (as imported modules' did).


### Step 13 — Inspecting a Language Under Construction
Plan, measurements, and milestones: [STEP13_EXPLORER.md](STEP13_EXPLORER.md); guide [EXPLORER.md](EXPLORER.md) and reference [EXPLORER_REFERENCE.md](EXPLORER_REFERENCE.md). **Done** (M0–M5): `langwb explore <file>` records a compilation in SQLite and serves pages over it; `--export <dir>` writes them as files, `--serve` serves a record, `--query` gives read-only SQL.
- **The record:** modules (including the `.lang`s read, with each module's cache key), forms, grammar rules, syntax nodes of every stage and every macro step, scopes with their kinds, expansion steps (hooks, macros, `using syntax` regions, nesting through `stx_local_expand`), every IFA run labelled by what asked for it with IFA's explorer data and generated IR, attributes, Stage-1 clone decisions, the parser's own precedence and associativity decisions (Tier 1, through a new DParser `disambiguation_fn`), Tier-2 and Tier-3 `Amb` resolution, and diagnostics. Recording changes no output (`tests/golden.sh`) and costs up to ~12%.
- **The pages:** a macro stepper (the workbench analogue of Racket's), source with each node's history and IFA's types, parse trees with `Amb` outcomes, the runs (each opening IFA's explorer, now multi-file), and Stage 1.
- **Found and fixed along the way:** the garbage collector was 85–90% of an MLite evaluation (ordered finalization of syntax nodes and a small initial heap); MLite programs now run 2.5–3.9× faster and `make test` takes 37 s instead of 86 s (FL-16's cycle warnings are gone with it). IFA's explorer showed nothing for a failed run, and jumped to the entry file's line for functions in other modules.

### Step 14 — Analysis Attributes and Meta-ABI Gaps
Plan: [STEP14_ANALYSIS_ATTRIBUTES.md](STEP14_ANALYSIS_ATTRIBUTES.md). **M0 (spikes) and M1 (building syntax: `syntax_template`, `syntax_children_named`, mutually recursive helpers) done**; M2 next.
- **Remaining analysis attributes (SKETCH.md goal 5):** call targets and liveness (IFA computes them; nothing exposes them yet), and purity (a new post-pass, prototyped in M0), for Stage-1 macros and checks. Execution frequency is dropped: IFA's estimate is not interprocedural.
- **Building syntax (MLite FL-8, F5; Calc FC-39):** one call for a template with several holes, the children of a repeated production as a list, and `for_syntax` helpers that call each other.
- **Constants beyond `int64` / `float64` (F6, FC-5):** `bool` constants for `check call assert`, `void` C functions.
- **Checks per contour:** `safe_div` misses `h(0) + h(5)`, where the zero is merged with `5` in a shared contour.

### Step 15 — A Language's Interface
Proposal: [STEP15_LANGUAGE_INTERFACE.md](STEP15_LANGUAGE_INTERFACE.md). Programs written in a language see what it provides and declare only what it allows; the language itself keeps the whole workbench. Independent of Step 14.
- **Phase separation (M0, done):** the compile-time API (`syntax_*`, `analysis_*`, `transfer_*`) is an error outside the bodies it can run in, instead of evaluating to `0`.
- **`provide` (M2, done):** a `.lang` lists the names its programs see (primitives, macros, constructors, `true` / `false`, syntax extensions), with renaming (`as`) and `inherited`. A language without one behaves as today.
- **`allow declarations` (M3, done):** a `.lang` lists the declarations its programs may use (`import`, `export`, `type`, `syntax_rule`, …), which closes `prim … c_call` to programs and frees words like `check` and `hook`.
- **Naming (M1, done):** full-word names with no prefix (`syntax_child`, `analysis_constant_int64`, `transfer_result_int64`, `string_concat`), told apart from program names by the language scope, with `use primitive … as …` aliases where a target language reserves a name; `$`-free `grammar` priority annotations (`left(N)`, `nonassoc(N)`, `op_left(N)`); `bool` predicates; the old names, kept as warning aliases through M4, retired in M5 (an old name's error says what it became); and minilang's demo primitives and macros moved behind minilang's own interface.
- **Auditing an interface (done):** `langwb explore` has an Interface page (each name programs see or don't, its kind, phase and the `.lang` or workbench it comes from), Source-view entries for provided names, and workbench names marked in a `.lang`'s source; `--print-interface` shows where each name comes from.

### Step 16 — A Notation Language: Calc
Plan, friction log and milestones: [STEP16_CALC.md](STEP16_CALC.md); guide [CALC.md](CALC.md). **Done** (M0–M5). A second dogfood language, written the way math is written on paper: `f x` is a call or a product depending on what `f` is, so juxtaposition is a GLR `Amb` that IFA resolves (Tier 3), with Stage-1 unrolling, units of measure as `check call`s, and the explorer as the demo.
- **Prerequisite (M0, done):** `float64` through the workbench (literals, printing, `==`, `c_call` signatures with `-lm` for AOT, float `analysis_*` / `transfer_*` queries, `syntax_float64`).
- **M1 (done):** [`calc.lang`](../examples/langs/calc.lang), with no C++: a stratified grammar where juxtaposition is a product or a call, `kinematics.calc` and `newton.calc`; the workbench gained W8 (a losing reading is silent; when none expands, one error with a note per reading), W9 (`syntax_call`, and a loop guard), why each Tier-3 reading failed, and Tier 3 re-probing an ambiguity after another resolves.
- **M2 (done):** batch probing for ambiguities a language marks `exclusive` (80 juxtapositions: 19.4 s to 0.5 s), `^` multiplied out by Stage 1, `sum` as syntax, [`poly.calc`](../examples/calc/poly.calc).
- **M3 (done):** units of measure as ordinary values ([`std/units.calc`](../examples/calc/std/units.calc)): Calc's operators are type-only prims whose Stage-1 macros write number or quantity arithmetic (W12, chosen by a spike over IFA dispatch), Stage 1 runs in rounds with analysis between them (W4, for nesting), and [`kinematics_bad.calc`](../examples/calc/kinematics_bad.calc) fails at compile time with `cannot add s and m/s`.
- **M4 (done):** vectors and matrices as records ([`vectors.calc`](../examples/calc/vectors.calc), [`std/vec.calc`](../examples/calc/std/vec.calc)), every target program under the JIT, AOT and the LSP, a sealed interface, a [tutorial page](CALC.md) and an [explorer walkthrough](EXPLORER.md); the workbench gained W13 (unreached code in Tier 3) and W14 (`syntax_identifier_kind`).
- **M5, compile time (done):** syntax nodes own no `malloc` memory (interned strings and scope sets), so they need no finalizers, and DParser's tables are cached on disk: Calc programs compile 2–3× faster, and `make test` takes 14.5 s instead of 47 s (FC-37, FC-38).
- **M5, unit erasure (done):** `hook stage1_record` / `stage1_field` run after Stage 1's final round, on an analyzed program; Calc's replace each quantity record by its magnitude, so no unit record reaches the IR (FC-39).
- **M5, W5 (done):** an ambiguity whose right reading differs between its function's calls (`g(h, y) = h y`, called with a function and with a number) is decided per call site: Tier 3 clones the function and probes each clone. W7 (the neutral `0`) is dropped: batch probing left it no case (FC-40, FC-41). Step 16 is complete.
- **Driven by Calc, all done:** Tier-3 probes in linear time (M2), per-call-site disambiguation (M5, W5), a `same_constant` primitive whose violations drive IFA's constant splitting, with records made per contour, for units of measure (§4.3), and re-analysis of Stage-1 output between rounds (M3, W4; formerly under *Deferred*).

### Deferred (needs a concrete use case or data)
- **Step 12.5 leftovers** (see [STEP12_5_MODULE_SEMANTICS.md](STEP12_5_MODULE_SEMANTICS.md) §5): per-module `module_begin` (needs definitions that escape the hook's wrapper); `prim`, `stage1_macro`, and `check` declarations of imported modules and of an imported module's different `#lang` (not forwarded to the entry session); same-named private constructors in two modules (constructors are looked up by name); selective and qualified imports (`import "m" (f, g);`, `m.f`).
- **Step 11 leftovers:** empty grammar alternatives in `.lang` (FL-5; `params?` suffices so far) and primitives as first-class values (`show_result(r, int_to_str)`; Calc's `g(sin, 1.0)` hits it too). Mutual recursion among `for_syntax` helpers (FL-8) moved to Step 14.
- **Database-driven (incremental) compilation, in the style of `../scyth`** (see [STEP13_EXPLORER.md](STEP13_EXPLORER.md) §0): Step 13's compilation record stores each module's cache key (a hash of its text, `#lang` snapshot and imports' keys) without using it. Entry criterion: a measurement showing that LSP or evaluation latency on a multi-module program is dominated by re-expanding unchanged modules.
- **Step 13 leftovers** (see [STEP13_EXPLORER.md](STEP13_EXPLORER.md) §7, M5):
  - the LSP reading the compilation record instead of its own index serialization, and the explorer's pages linked from the editor;
  - diffs between two records (e.g. two versions of a `.lang`), and IFA's data normalized into tables;
  - pyc recording too: moving the record's neutral part (`src/explore/`) into `ifa/common/` when it does (§5.1);
  - IFA's page fetching a run's passes on demand, and periodic keyframes (snapshots while recording), once runs are long again;
  - offline graphs (vendoring cytoscape / elkjs, which IFA's explorer loads from a CDN);
  - the collector's remaining ~40% of an MLite evaluation (a smaller live set, or a loaded `#lang` kept out of the traced heap).
- **Benchmark / profiling harness:** measure grammar recompilation, `GrammarCache` hit rates, and per-macro / `comptime` JIT cost. Prerequisite for the next item.
- **Speculative unioned tables (part 2 of Step 5.1):** if profiling shows many small `using syntax` regions needing a single unioned table, compile unioned library extensions with speculative guards (`${reject}`) via DParser's `D_Scope`. Balanced-span re-parsing stays the default isolation mode.
- **Runtime grammar library:** expose `GrammarDef` / `DynamicGrammar` as a guest-accessible library so programs compiled by `langwb` can construct and run GLR parsers at their own runtime.
- **Staging limit** (`Workbench::prepare_staged_syntax`, `src/workbench/contour_clone.cc`): Stage 1's rounds stop at `kMaxFixpointRounds` (16) without a diagnostic, even when a Stage-1 macro is still waiting or still demands an unknown constant. At least a warning (naming the macro and what it waited for) is wanted. (Re-analysis of Stage-1 output, the former first limit, is Step 16's W4; the neutral `0` in Tier-3 probes, the former third, was dropped as W7.)
- **No phase tower (Racket's phases ≥ 2).** Compile-time code is phase 1 only: `macro`, `for_syntax`, `check`, `hook` and `transfer` bodies. Stage 0 / Stage 1 are both phase 1; they differ in when they run relative to IFA, not in binding phase. A level of the tower costs a whole-program IFA analysis plus LLJIT (with `ifa_reset()` between, since `IFAContext` isn't re-entrant), not a module instantiation as in Racket, and MLite has needed none. Entry criterion: a `.lang` authored in a meta-language defined by another `.lang` (SKETCH.md §8's zero-C++ goal), or macros needed inside compile-time helpers. First consider collapsing all levels above 1 into the one phase-1 environment (as Common Lisp / Rust proc-macros do) before a full per-phase tower.
- **Step 15 leftovers** (see [STEP15_LANGUAGE_INTERFACE.md](STEP15_LANGUAGE_INTERFACE.md) §9.5): LSP hover on workbench names in `.lang` files; trusted stdlib modules (until then a `.lang` `prim` that a stdlib module calls, such as `std/assert.mlite`'s `exit_with`, must be in the language's interface, where every program can call it: a known leak); custom declaration syntax (`datatype` lowered to `type`).
- **Step 12 leftover** (see [STEP12_DIAGNOSTICS.md](STEP12_DIAGNOSTICS.md) §2.3): a `diagnostic <form> => ...` declaration that receives a structured error and returns a custom message, if descriptions stop covering a language's needs.
- **`match` patterns** (README *Known limits*): nested patterns (`Some(Some(v))`), negative and string literal patterns, dynamic record-shape testing; and `head([])` returns `0` instead of failing.

### Non-Goals
- **Re-entrant `IFAContext`:** IFA's process-global state stays as is; persistent LLJIT modules already handle nested Stage-0/Stage-1 macro execution, and no use case requires running IFA inside an active IFA pass.
