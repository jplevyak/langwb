# Step 13 — Inspecting a Language Under Construction

> **Goal (from [ROADMAP.md](ROADMAP.md)):** `langwb explore <file>` shows
> each stage of a program in one place:
> - parsing, including `Amb` alternatives;
> - syntax-stage expansion with its hygiene scopes;
> - IFA's types, constants and contours;
> - analysis-stage rewrites and contour clones.
>
> It is the workbench's counterpart to Racket's macro stepper, and the tool
> for questions like issue 214's "why does this edge oscillate".
>
> **Status: done (M0–M5, §7); decisions in §6.** Using it:
> [EXPLORER.md](EXPLORER.md) (a guide, then the reference).

---

## 0. Approach and the Two Decisions

**Record, then render.** A compilation writes what it did and why into a
*compilation record*, a SQLite file. `langwb explore` serves pages that read
the record on demand. The alternative is the explorer's current design: one
HTML file with all its data embedded as JSON. That doesn't fit langwb, for
three reasons:

- **Many IFA runs per evaluation.** One evaluation runs IFA many times,
  measured with a breakpoint on `ifa_analyze`:

  | Program | IFA runs |
  |---|---|
  | `wordcount.mlite` | 11 |
  | `expr_eval.mlite` | 13 |
  | `comptime.ml` | 3 |

  The runs come from each macro's first JIT, the syntax-stage analysis, each
  contour-clone probe, the final analysis, and code generation. Each run
  calls `ifa_reset()`, and the explorer's recorder (`ifa/common/html.cc`)
  is a single global that holds one run.
- **langwb's stages have no record at all.** Today only the final expanded
  tree and its attributes survive an evaluation, in `InspectResult`. The CST,
  the `Amb` alternatives, each macro step and the scopes it added, the
  analysis-stage rewrites and the clone decisions are all thrown away.
- **Size.** The page embeds every recorded pass, under a 100 MB cap. When
  this plan was written `wordcount.mlite` reached IFA's pass cap (101
  passes, issue 214) in a single run; with issue 214 fixed it now takes 10
  (M0, §7), but the cap is what a regression of that kind looks like, and
  the explorer must still show it.

A record can hold many runs and every stage. Pages load only what is being
looked at. Tests, agents and later the LSP can query it with SQL.

**Decision 1 — a compilation record in SQLite, rendered dynamically:**

- **One file per run:** `<file>.explore.db`, which `langwb explore` writes.
- **Why SQLite:** `libsqlite3` 3.45 is installed, it is one file, and the
  `sqlite3` CLI can read it.
- **New dependency:** SQLite becomes a required link dependency of
  `langwb` (§6.1).
- **Serving:** a small built-in HTTP server on localhost serves the page
  assets and a JSON API over the record (`langwb explore <file> [--port N]`).
  `--export <dir>` writes a static snapshot of the pages plus JSON files, for
  CI artifacts and for sharing.

**Decision 2 — no scyth-style, database-driven compilation, for now.**
Scyth's database is the *source of truth* for code: content-addressed
definitions, incremental derivation in Salsa and Datalog, and facts served to
agents. Here the record is an *output* of an ordinary compilation. Four
reasons:

1. **The unit of meaning is different.** A scyth definition's hash fixes its
   meaning. A langwb module's meaning depends on its text plus its `#lang`
   (grammar and macros), its imports, and hygiene scopes that are allocated
   per run. Content-addressing expanded syntax would need a canonical
   numbering of scopes. `contour_clone.cc` already numbers ScopeIds by first
   appearance for one purpose, so this is possible, but it is research.
2. **The cost is in the wrong place for it to help.** M0 (§7) found that
   85–90% of an MLite evaluation was the garbage collector, not expansion
   or IFA. Fixing that (§7, "GC fix") took MLite evaluations from 1.7–4.7 s
   to 0.7–1.4 s; the collector is still about 40% of what remains, IFA
   2–9%. Incremental derivation would skip re-expanding unchanged modules;
   M0 did not time expansion on its own, and the entry criterion below asks
   for that measurement before anything is built.
3. **Correctness risk with no current need.** Step 12.5 just made module
   meaning depend only on a module's own text and explicit imports. A cache
   keyed on that is now possible, but nothing measured needs it yet.
4. **The record keeps the door open.** Each module row stores the key a
   module cache would use: a hash of the module's text, its language
   snapshot and its imports' keys. It is recorded, not used. The
   relational shape is the same as scyth's fact layer (rows per subject,
   read-only SQL), so moving to database-driven compilation later would
   change who writes the rows, not how they are read.

   Entry criterion (ROADMAP *Deferred*): a measurement showing LSP or
   evaluation latency on a multi-module program is dominated by re-expanding
   modules that did not change.

---

## 1. What Exists

| Piece | Where | What it gives |
|---|---|---|
| IFA explorer | `ifa/common/html.cc` (2.6k lines) and `ifa/common/explorer/` (`explorer.js`, 3.7k lines) | Six panels: source, CFG, IFA passes (entry-set and creation-set splits, constant demands, violations), cloning, optimizations, codegen. It records each FA pass through `html_record_*` hooks in `fa.cc`, using global state. `dump_html()` reads the source and codegen files from disk and writes `<fn>.html`, and `<fn>.json` when `IFA_DUMP_JSON` is set. |
| langwb's IFA entry points | `ifa_bridge/bridge.cc` | `analyze_syntax` (syntax-stage attributes), the JIT, persistent macro modules and AOT. Each one runs `ifa_analyze` and then `ifa_reset`. |
| Contour cloning | `workbench/contour_clone.cc` | Probes candidate clones with `analyze_syntax` and records demands (`begin_demand_recording`). The decisions are not kept. |
| Syntax provenance | `syntax/syntax.h` | `node_id` is a per-process counter, but it names a *syntax object*, not a tree position: `clone`, `add_scope`, `flip_scope` and `with_origin` all keep it, so a macro that splices an argument twice puts two nodes with the same `node_id` (and possibly different scopes) in one tree. `contour_clone.cc` relies on this, since `AnalysisAttrs` are keyed by `node_id` and must match cloned probe trees. `origin_macro` and `with_origin` record which macro a node came from (innermost only), but not which node it was expanded from. |
| LSP index | `workbench/lsp.cc` | Builds hovers and definitions from `InspectResult` in a worker process, then serializes them. That is a small record of its own (§5). |

---

## 2. Refactoring Needed

Each item is a separate commit. Items R1 and R2 change no output.

- **R1. Make the pipeline's products explicit.**
  - **Problem:** `eval_impl` (in a 3.5k-line `workbench.cc`) threads its
    stages through locals. Per-module CSTs, expansion results, analysis runs
    and clone decisions are temporaries.
  - **Change:** a `Compilation` object owns them for the length of one
    evaluation: modules with their CSTs and expanded trees, analysis runs
    with their purpose and attributes, the analysis-stage output, and the clone
    decisions. `InspectResult` becomes a view of it.
  - **Acceptance:** all tests pass byte for byte, as with Step 12's M0.
- **R2. Add a recorder interface.**
  - **Change:** a `CompileRecorder` pointer on the `Compilation`, null by
    default, and called at stage boundaries:
    - modules and sources;
    - parses, with their `Amb` nodes;
    - each macro step (macro, call node, result, scopes added);
    - diagnostics;
    - analysis runs (purpose, module, IFA data);
    - Analysis-stage rewrites;
    - clone decisions.
  - **When recording is off:** the only cost is a pointer check.
  - **When recording is on:** results must not change. A differential test
    compares the output with and without recording on every example.
- **R3. Expansion provenance.**
  - **Problem:** a macro stepper needs, for each node, the node it was
    expanded from, and for each scope, the step that added it.
  - **Change:** the recorder records each step's call subtree when the step
    fires (`before_occ`) and its result (`after_occ`), and the result's
    nodes carry `derived_from_occ = before_occ`. This is an occurrence, not
    a `syntax_id`: in `m(x) + m(x)` with `x` spliced twice, two calls can
    share a `node_id`. A step run by `stx_local_expand` inside another
    macro records the enclosing step as its `parent_step`.
    `ScopeAllocator::fresh` takes a `ScopeKind` (module, macro intro,
    use-site, def-site, `let`, `letrec`, `fn`, block) and reports each scope
    it allocates, with its kind, to the recorder.
  - **`node_id` stays as it is** (§1): it is the join key for attributes, and
    `contour_clone.cc` needs clones to keep it. The record numbers tree
    *occurrences* itself (§3).
  - **Carrying it to later stages:** `SyntaxObj` gains `derived_step`, the
    step that produced it, which `copy_shallow` copies like `origin_macro`.
    When the recorder writes a later stage's tree, a node's
    `derived_from_occ` is its step's `before_occ`.
  - **Cost:** one field on every node, only written while recording.
- **R4. An IFA run as a value (an `ifa/` change, upstreamable).**
  - **Change:** split `dump_html()` into two parts:
    - `ifa_explorer_json(sources, codegen) -> IfaExplorerData` returns the
      explorer data for the recorded run: a run summary plus one entry per
      recorded pass, so the record can store and serve passes separately
      (§3 `analysis_pass`). The caller passes in what `dump_html()` used
      to read from disk;
    - writing the file stays as it is for pyc and scyth, and
      `dump_html(fa, source_fn, cg_base)` keeps its signature so pyc's
      `test_explorer.py` passes unchanged.
  - **Several source files.** `sources` is a list of `{path, lines}`, not the
    one entry file `phase1_source` holds today. `explorer.js`'s source pane
    gets a file selector keyed by each function's `filename`, so jumping to
    `fold_l` opens `std/list.mlite`, not that line of the entry file. pyc
    has the same bug (its `__pyc__/` and `pyc_lib/` modules), so this is
    worth doing in `ifa/` for both.
  - **Failed runs.** When `fa->analyze()` or `clone()` fails (any type
    error), `ifa_analyze` returns before `mark_live_code`, every `live` flag
    is 0, and `html.cc` drops every function and AVar. The data must then
    treat everything as live, and langwb's error paths must capture the run
    before their `ifa_reset()`. Otherwise `explore` shows nothing for exactly
    the programs it is most needed for.
  - **Keyframes.** *Not done (M3):* a keyframe is formatted from the
    run's final state, so periodic ones need snapshots while recording;
    the server serves passes 1..*N* as a range instead.
  - **Recording mode and reset.** (Built as `ifa_explorer_enable(bool)`:
    every run keeps all its passes, see M3.) `ifa_explorer_set_mode(off | final_state |
    all_passes)` enables `fa_events` and `inline_events` itself (today
    callers must remember `fa_events_enable()`), and `ifa_reset()` clears the
    recorder and both sidecars, so a run that is not captured cannot leak
    passes into the next.
  - **Codegen text.** langwb's JIT paths print LLVM IR to `/dev/null`. While
    recording they print to an `open_memstream` buffer instead, so the
    codegen panel and its function-to-IR spans work for JIT runs, not only
    AOT.
  - **Constraints:** no explorer policy changes. It gets its own commits, a
    test in `ifa-test`, and is pushed with `git subtree push`.
- **R5. Label each analysis run.**
  - **Change:** each `ifa_analyze` call site in `bridge.cc` and
    `contour_clone.cc` passes a purpose through the `Compilation`:
    - `macro-jit <name>`, `hook-jit <kind>`, `check-jit <target>`,
      `prim-transfer <name>` (Phase-1 code compiled for the expander;
      `register_guest_macro_stx` must keep the macro's name for this, as it
      currently passes `<langwb-persistent>`);
    - `syntax_stage`, `clone-probe <candidate>`, `amb-probe <amb>:<alt>` (Tier-3
      `resolve_ambs_tier3`), `comptime`;
    - `final`, `aot`.
  - **Size limit:** every run records its passes while it runs; the record
    keeps them for `syntax_stage`, `final`, and any run that fails or reaches the
    pass cap (issue 214 reaches it in `syntax_stage`, and a failing program never
    gets to `final`). Other runs keep only their final state.
    `--ifa-passes all` keeps every pass of every run. M0 measures what
    recording every run costs; if it is too slow, only `syntax_stage` and `final`
    record passes.
  - **Run counts are per process.** `.lang` snapshots and compiled guest
    macros are cached per process, so the counts in §0 are for a fresh
    process. `explore` records one evaluation in a fresh process and records
    the runs that actually happen.

---

## 3. The Record (schema v0)

Tables are keyed by run-local ids. A `node` row is one occurrence of a
syntax object in one recorded tree (`occ_id`); `syntax_id` is its
`SyntaxObj::node_id`, which several occurrences can share (§1) and which
`attr` joins on.

| Table | Columns (main ones) |
|---|---|
| `meta` | key/value: `schema_version`, `argv`, `started`, `result` |
| `module` | `id`, `path`, `lang`, `scope_id`, `cached`, `cache_key` (§0, recorded only). A `.lang` the evaluation reads is a module too (`lang` is its parent language). `cached`: a language this process loaded in an earlier evaluation, so the record has no source or forms for it. |
| `module_import` | `importer_id`, `imported_id`, `seq` (a DAG: diamond imports have several importers) |
| `source` | `module_id`, `text` |
| `form` | `module_id`, `form_index`, `kind` (lang / import / decl / stmt / expr), `line`, `col`, `text`, `parsed_occ` (the form's `parsed` tree), `amb_count`, `imported_id` (for `lang` and `import`: that module). The parsed tree is built node for node from the CST, so the CST itself is not stored. |
| `grammar_rule` | `module_id`, `form_index`, `op` (add / clear / reserve), `production`, `rhs` (the rule, or the reserved word): what each declaration did to the grammar |
| `amb_resolution` | `amb_syntax_id` (the `Amb` node's `syntax_id`: the node is in the `parsed`, `step` and `syntax_stage` trees), `tier` (2 syntax-stage pruning and alpha-dedup, 3 IFA probe), `alt_index`, `outcome`, `reason`, `probe_run_id`. Tier 1 (precedence and associativity) is decided inside DParser before a `CstNode` exists, so no `Amb` node records it: see `parse_choice`. |
| `parse_choice` | `module_id`, `form_index`, `kind` (rule-priority, operator-priority, deep-priority, greediness, height, stack-priority), `dropped` / `dropped_rule` (the derivation not made, or that lost), `kept` / `kept_rule` (what won; for rule-priority, the child that could not appear there), `child` (left / right), `kept_priority`, `dropped_priority`, `line`, `col`, `end_line`, `end_col`, `text`: Tier-1 decisions, from DParser's `disambiguation_fn` |
| `node` | `occ_id`, `syntax_id`, `stage` (`parsed` / `step` / `syntax_stage` / `final`), `step_id` (for `step`: the expansion step whose before or after tree it is in; those intermediate trees appear in no other stage), `module_id`, `kind`, `symbol`, `text`, `file`, `line`, `col`, `end_line`, `end_col`, `parent_occ`, `child_index`, `derived_from_occ`, `origin_macro`. `kind` is the core form (or `terminal`); `text` is kept for terminals only. |
| `node_scope` | `occ_id`, `scope_id` |
| `scope` | `id`, `kind` (R3's `ScopeKind`), `step_id` |
| `expansion_step` | `id` (in order), `phase` (0 or 1), `kind` (macro / form / hook / region: a `using syntax ... in { }` body), `macro` (for a region: the extension), `outcome` (rewrote / declined / failed), `before_occ` (the call subtree), `after_occ` (its replacement), `intro_scope`, `def_scope`, `parent_step` (nullable: the step whose macro ran `stx_local_expand`), `module_id` |
| `analysis_run` | `id` (in order), `purpose` (R5), `outcome` (ok / failed / pass-cap), `passes`, `ms`, `module_id` (the module that defined what it compiled: a `.lang`'s macros, hooks, checks and transfer functions belong to the `.lang` even when first used elsewhere; NULL for whole-program runs), `liveness_computed` (0: the run failed before liveness, and its data counts everything as live), `summary_json` (IFA's explorer document without its passes), `codegen` (the LLVM IR generated from it) |
| `analysis_pass` | `run_id`, `pass`, `summary_only`, `keyframe`, `summary_json`, `delta_json` (one row per pass, so a run is not one blob). IFA's `delta-v1` passes are incremental unless `keyframe`, and the server returns passes 1..*N* as one range to show pass *N* (M3 decision, below). |
| `attr` | `run_id`, `syntax_id`, `types` (JSON), `constant`, `monomorphic`, `fields` (JSON), `contours`, `binder` (the reference's binder's `syntax_id`), for the runs the analysis stage uses (`syntax_stage`, `clone-round`) and `inspect` |
| `clone_decision` | `id`, `strategy` (value-split-{let,record,def}, contour-{let,record,def}), `function`, `call_sites`, `groups`, `redirected`, `outcome` (cloned / declined), `reason`, `keys` (the value-split tuples, JSON), `clone_names` (JSON), `probe_run_id` (the run whose attributes it used) |
| `diagnostic` | `severity`, `code`, `file`, `line`, `col`, `end_line`, `end_col`, `message`, `notes` (JSON) |
| `interface`, `interface_name`, `module_interface` | A program module's language interface (Step 15 §11): `language`, `explicit_names` (`provide`), `explicit_decls` and `allowed_decls` (`allow declarations`); one `interface_name` row per name the language and the workbench define: `name` (the language's), `visible` (what programs write; NULL when hidden), `canonical`, `kind`, `phase`, `origin` (the `.lang`'s path, `minilang`, or NULL for the workbench). Modules in one language share an interface. |

**IFA data stays in IFA's own JSON (`analysis_run.summary_json` and
`analysis_pass`), not normalized into tables.** IFA's explorer already renders it. Normalizing it
would duplicate IFA's model in langwb and would need changing whenever IFA
records more. It can be done later if queries need it.

**Querying the record:**
- **Tests** use `langwb explore --query '<SQL>' <db>`, read-only, so tests
  don't depend on the `sqlite3` CLI.
- **Agents** use the same read-only SQL, as scyth's `query_facts` does.

---

## 4. Milestones

Each milestone is in the style of Step 12:
- baselines first;
- every visible change is recorded in §7 as a before/after pair;
- MLite is the acceptance corpus;
- each general change gets a minilang-only test.

| M | Content | Acceptance |
|---|---|---|
| **M0** ✅ | Baselines and measurements: IFA runs per evaluation for every example (the numbers in §0), the size of IFA's explorer JSON per run, and recording overhead. Write the goldens for R1. | A §7 table of the measurements. |
| **M1** ✅ | R1 + R2 (`Compilation`, `CompileRecorder`, null by default). | All tests byte for byte; no measurable slowdown on the suite. |
| **M2** ✅ | SQLite recorder for langwb's own stages: modules, sources, parses with `Amb`, syntax-stage nodes, scopes and expansion steps (R3), diagnostics. `langwb explore --record <db>` and `--query`. | The differential test (output with and without recording) passes on every example. Query tests pin a minilang macro's steps and scopes, and MLite `case` expansion. |
| **M3** ✅ | IFA and the analysis stage: R4 (`ifa/` commits), R5, per-run `analysis_run` and `analysis_pass`, `attr`, analysis-stage nodes and rewrites, `clone_decision`, `amb_resolution`. | `wordcount.mlite` records 11 labelled runs in a fresh process. A query lists the clone decisions for `fold_l` and shows the edge from issue 214. A program with a type error records a non-empty failed run. |
| **M4** ✅ | The viewer: `langwb explore <file>` (record and serve) and `--export <dir>`. Pages: |  |
|  | • **Source.** Modules as tabs; a node at the cursor shows its stage history. |  |
|  | • **Macro stepper.** Step forward and back through `expansion_step`. Before and after trees, scopes as coloured sets, `derived_from_occ` links. |  |
|  | • **Parse.** CST and `Amb` alternatives. |  |
|  | • **Analysis runs.** A list of runs; each opens IFA's `explorer.js` on that run, which fetches passes on demand. |  |
|  | • **The analysis stage and clones.** Rewrites and decisions, each linked to its probe run. |  |
|  |  | Export snapshots of a minilang program and an MLite one are checked for structure (pages and JSON files present, a few pinned queries). The pages are checked by hand and in a browser. |
| **M5** ✅ | Close: update ROADMAP and record what is deferred. | Final suite. |

---

## 5. Out of Scope, and What It Enables Later

- **The other two Step 13 bullets in ROADMAP.** These are the remaining
  analysis attributes for the Meta-ABI (liveness, purity, call targets,
  frequency) and Step 11's friction-log items (list builders, non-`int64`
  constants, contour-insensitive checks). They are language features, not
  inspection, and don't depend on the explorer, although the explorer will
  make them easier to debug. They are now Step 14 in ROADMAP (§6.2).
- **Database-driven or incremental compilation.** Moves to ROADMAP
  *Deferred* with the entry criterion in §0.
- **The LSP reading the record.** The LSP's worker could write a record and
  the server could query it, replacing the hand-written index serialization
  in `lsp.cc`. That is worth doing only once the record covers what the
  index needs. It goes in *Deferred*.
- **Normalizing IFA's data into tables, and diffs between two records**
  (compare two versions of a `.lang`). Both are deferred until there is a
  concrete need.
- **Working offline.** `explorer.js` loads cytoscape, elkjs and
  cytoscape-elk from a CDN, so the served and exported pages need the
  network to draw graphs. Tests check the record and the exported files,
  not a browser, so they do not. Vendoring the three scripts is deferred.
- **`pyc explore`.** See §5.1.

### 5.1 Sharing with pyc

pyc compiles several files into one program on every run (its `__pyc__/`
runtime, `pyc_lib/` modules, user imports) and has the explorer's
single-file and size problems too, though it runs IFA once. The plan shares
in two layers:

- **Now, in `ifa/` (R4):** the multi-file, failure-safe explorer data,
  per-pass data, recording mode and reset, and an `explorer.js` that reads
  either embedded data (pyc's `--html`, langwb's `--export`) or fetches it,
  with a file selector, and lets a front end add tabs instead of forking it.
  pyc gets multi-file source navigation and pages for failed runs from this
  without adopting the record.
- **Later, when pyc adopts it:** the language-neutral part of the record
  (`meta`, `module`, `module_import`, `source`, `analysis_run`,
  `analysis_pass`, `diagnostic`), `--query`, the server and `--export` move
  to `ifa/common/` as an optional target, so `ifa` itself does not require
  SQLite. Until then langwb keeps that part in its own files, with no
  dependence on langwb's syntax types, so the move is a file move. Building
  it once in langwb and moving it when a second user exists avoids
  designing a shared API against one user.
- **Always in langwb:** parses and `Amb` resolution, nodes, scopes,
  expansion steps, attributes, clone decisions, and their pages.

---

## 6. Decisions (2026-11-27; revised 2026-11-28 after review)

1. **SQLite is a required dependency** of `langwb`, linked through
   `pkg-config sqlite3`, falling back to `-lsqlite3` where `pkg-config` is
   absent (macOS's SDK has SQLite but not `pkg-config`). It is small,
   installed here (3.45), and common everywhere.
2. **The Meta-ABI and friction-log items move to Step 14** (ROADMAP).
3. **`explore` serves by default:** it records, starts the server and prints
   the URL. `--export <dir>` is for CI and sharing.

---

## 7. Change Log (filled in per milestone)

### Plan revisions

- **2026-11-28, plan revised** after `reviews/2026-11-28-review-409a101..ecb427d.md`
  §2–§3: `node` occurrences vs `syntax_id`; `module_import`;
  `amb_resolution`; scope kinds; `expansion_step` before/after and scopes;
  per-pass storage; R4's multi-file sources, failed runs, recording mode and
  reset, and JIT IR; R5's full list of run purposes, pass retention and
  per-process counts; the `pkg-config` fallback; offline pages; sharing
  with pyc (§5.1).
- **2026-11-28, follow-up nits:** `step` trees in `node` with `step_id`;
  `derived_from_occ`; `parent_step`; keyframes every *K* passes, and a kept
  final state is a keyframe; `amb_resolution` covers only Tiers 2 and 3.

### M0 — baselines and measurements (2026-11-28)

**Tools added** (no output changes; `tests/golden.sh` passes against the
pre-M0 build):

- `LANGWB_IFA_RUNS=1` prints one line per IFA run (`ifa-run <n> <label>
  ok|failed passes=<p> ms=<t>`) and, at exit, the collector's totals (`gc
  collections=<n> ms=<t> heap_mb=<m>`). All five `ifa_analyze` calls in
  `bridge.cc` now go through one function, `run_ifa_analyze`, which is
  where R5's labels will go.
- `LANGWB_IFA_RUNS_JSON=<dir>` also turns on IFA's explorer recording and
  writes each run's data to `<dir>/run-<n>.json` (via `dump_html`).
- `tests/measure_ifa_runs.sh` prints the table below.
- `tests/golden.sh` (run by `make test`) pins, for every example, the
  output of `--dump-cst --dump-expanded --dump-attrs` and the result, plus
  `build --emit-llvm` for `hello.ml` and `aot_cli.mlite`: 18 files in
  `tests/golden/`. R1–R3 must leave them unchanged; `--update` rewrites
  them when a change is intended.

**Measurements** (this machine; wall time is the best of 3; IFA and GC
times are from one run):

| Example | Wall s | IFA runs (labels) | IFA ms | Max passes | GC collections / ms / heap MB | Wall s, 1 GB initial heap | Wall s, recording | JSON total / largest KB | JSON write ms |
|---|---|---|---|---|---|---|---|---|---|
| `comptime.ml` | 0.07 | 3 (syntax_stage 1, jit 2) | 1 | 2 | 26 / 28 / 12 | 0.07 | 0.07 | 27 / 10 | 1 |
| `contour_spec.ml` | 0.07 | 3 (syntax_stage 2, jit 1) | 2 | 3 | 27 / 30 / 16 | 0.07 | 0.08 | 125 / 56 | 1 |
| `dsl.ml` | 0.12 | 5 (persistent 3, syntax_stage 1, jit 1) | 1 | 2 | 36 / 51 / 22 | 0.12 | 0.12 | 91 / 21 | 1 |
| `hello.ml` | 0.07 | 2 (syntax_stage 1, jit 1) | 0 | 2 | 26 / 28 / 12 | 0.06 | 0.07 | 25 / 13 | 0 |
| `prim_ffi.ml` | 0.11 | 3 (persistent 1, syntax_stage 1, jit 1) | 1 | 2 | 34 / 45 / 22 | 0.11 | 0.11 | 61 / 25 | 1 |
| `reflect.ml` | 0.07 | 2 (syntax_stage 1, jit 1) | 1 | 2 | 25 / 28 / 16 | 0.07 | 0.07 | 42 / 21 | 1 |
| `scoped_glr.ml` | 0.31 | 2 (syntax_stage 1, jit 1) | 1 | 2 | 70 / 162 / 29 | 0.33 | 0.35 | 43 / 22 | 0 |
| `step6_demo.ml` | 0.13 | 3 (persistent 1, syntax_stage 1, jit 1) | 2 | 2 | 36 / 53 / 22 | 0.13 | 0.13 | 170 / 61 | 2 |
| `step7_checks.ml` | 0.12 | 4 (persistent 2, syntax_stage 1, jit 1) | 2 | 3 | 35 / 48 / 22 | 0.12 | 0.12 | 177 / 79 | 2 |
| `use_mydsl.ml` | 0.14 | 7 (persistent 5, syntax_stage 1, jit 1) | 2 | 2 | 40 / 61 / 19 | 0.13 | 0.15 | 138 / 25 | 2 |
| `use_racket_demo.ml` | 0.13 | 5 (persistent 3, syntax_stage 1, jit 1) | 1 | 2 | 34 / 51 / 26 | 0.12 | 0.13 | 97 / 29 | 1 |
| `use_scaled.ml` | 0.11 | 3 (persistent 1, syntax_stage 1, jit 1) | 1 | 2 | 34 / 45 / 21 | 0.10 | 0.10 | 32 / 12 | 1 |
| `aot_cli.mlite` | 2.66 | 11 (persistent 9, syntax_stage 1, jit 1) | 114 | 3 | 112 / 2407 / 166 | 0.72 | 2.96 | 1020 / 262 | 10 |
| `expr_eval.mlite` | 4.72 | 13 (persistent 11, syntax_stage 1, jit 1) | 259 | 5 | 136 / 4303 / 182 | 1.08 | 4.86 | 3775 / 1583 | 148 |
| `graph_cycle.mlite` | 1.70 | 8 (persistent 6, syntax_stage 1, jit 1) | 84 | 6 | 106 / 1496 / 128 | 0.62 | 1.72 | 1094 / 377 | 10 |
| `wordcount.mlite` | 3.64 | 11 (persistent 9, syntax_stage 1, jit 1) | 436 | 10 | 122 / 3144 / 158 | 0.80 | 4.16 | 2507 / 1032 | 28 |

`persistent` is a macro's first JIT (`compile_persistent_i64`), `syntax_stage`
is `analyze_syntax` (including clone probes), `jit` is the final
evaluation's run (including `comptime`). IFA times vary by 2–3× from run
to run, because a collection can land inside one.

**Findings:**

1. **The garbage collector is 85–90% of an MLite evaluation; IFA is
   3–10%.** Stack samples (gdb, 35 samples of `wordcount.mlite`) put about 30
   in Boehm GC, mostly `GC_mark_from` and `GC_finalize`, spread over every
   phase: loading `mlite.lang`, building its grammar, expansion, clone
   probes and codegen. Each collection traces the heap and about 195k
   finalization entries (`gc_cleanup` syntax and CST nodes), and the heap
   grows slowly from a small start, so there are over 100 collections. A
   1 GB initial heap (`GC_INITIAL_HEAP_SIZE=1G`) makes the MLite examples
   2.7–4.6× faster (`wordcount` 3.64 → 0.80 s) at about 450 MB peak RSS
   instead of 250 MB. This corrects §0's reason 2. Fixed before M1; see
   "GC fix" below.
2. **Run counts match §0**: 11, 13 and 3 for `wordcount`, `expr_eval` and
   `comptime`. Most are macros' first JITs. Today's labels cannot tell a
   clone probe from the syntax-stage analysis (`contour_spec.ml`: `syntax_stage 2`) or
   a `comptime` from the final run (`comptime.ml`: `jit 2`); R5 fixes that.
3. **Issue 214 no longer reaches the pass cap**: at most 10 passes
   (`wordcount`).
4. **Explorer data is small per run**: at most 1.6 MB per run and 3.8 MB per
   evaluation (`expr_eval`), with every pass of every run recorded. The
   100 MB single-page problem does not arise at today's sizes; the record
   is still needed for the many runs and for langwb's own stages.
5. **Recording every pass of every run costs at most about 15%**
   (`wordcount` 3.64 → 4.16 s; within noise elsewhere), so R5's default of
   recording every run and keeping passes for some is affordable. Writing
   the JSON takes at most 150 ms per evaluation.
6. **A failed run's explorer data is empty, as the review said**: for
   `f(2) + f({ a: 1 })` the run has 0 AVars and 1 function, against 14 and
   2 when it succeeds (R4's failed-run item).

### GC fix, before M1 (2026-11-28)

Most of what an evaluation allocates stays live (a `#lang`'s grammar and
macros, every stage's trees): `wordcount.mlite` allocates 579 MB in all, and
a collection freed about 0.2 MB of a heap 85–99% in use. Two changes:

1. **Unordered finalization.** `CstNode` and `SyntaxObj` derived from
   `gc_cleanup`, whose ordered finalization marks from every finalizable
   object on every collection ("Finalize and initiate sweep" took longer
   than marking). They now derive from `parse::GcFinalized`, which
   registers the destructor with `GC_register_finalizer_no_order`. Their
   destructors only free their own strings and maps, so no ordering is
   needed. This alone took `wordcount` from 3.40 to 1.28 s and its peak RSS
   from 235 to 185 MB, and fixed FL-16 (the finalization-cycle warnings):
   none in 80 runs, so `tests/run_tests.sh` no longer filters them.
2. **A 128 MB initial heap** (`GC_expand_hp` in `main`, unless
   `GC_INITIAL_HEAP_SIZE` is set): 1.28 → 0.94 s. Peak RSS: `wordcount`
   223 MB (was 235 before both changes), `hello.ml` 167 MB (was 84).
   256 MB would save another 0.06 s for 135 MB more, so 128 MB it is.

`make test`: 85.8 → 37.4 s. Goldens unchanged, 581/581.

| Example | Wall s | IFA runs (labels) | IFA ms | Max passes | GC collections / ms / heap MB / allocated MB | Wall s, 1 GB initial heap | Wall s, recording | JSON total / largest KB | JSON write ms |
|---|---|---|---|---|---|---|---|---|---|
| `comptime.ml` | 0.08 | 3 (syntax_stage 1, jit 2) | 1 | 2 | 1 / 0 / 128 / 57 | 0.08 | 0.08 | 27 / 10 | 1 |
| `contour_spec.ml` | 0.07 | 3 (syntax_stage 2, jit 1) | 2 | 3 | 3 / 6 / 128 / 60 | 0.08 | 0.08 | 125 / 56 | 1 |
| `dsl.ml` | 0.11 | 5 (persistent 3, syntax_stage 1, jit 1) | 1 | 2 | 2 / 4 / 128 / 107 | 0.13 | 0.12 | 91 / 21 | 1 |
| `hello.ml` | 0.07 | 2 (syntax_stage 1, jit 1) | 1 | 2 | 1 / 0 / 128 / 54 | 0.07 | 0.07 | 25 / 13 | 0 |
| `prim_ffi.ml` | 0.10 | 3 (persistent 1, syntax_stage 1, jit 1) | 1 | 2 | 2 / 4 / 128 / 97 | 0.10 | 0.10 | 61 / 25 | 1 |
| `reflect.ml` | 0.07 | 2 (syntax_stage 1, jit 1) | 1 | 2 | 1 / 0 / 128 / 55 | 0.07 | 0.06 | 42 / 21 | 1 |
| `scoped_glr.ml` | 0.23 | 2 (syntax_stage 1, jit 1) | 0 | 2 | 6 / 26 / 128 / 315 | 0.33 | 0.23 | 43 / 22 | 0 |
| `step6_demo.ml` | 0.12 | 3 (persistent 1, syntax_stage 1, jit 1) | 2 | 2 | 5 / 13 / 128 / 104 | 0.13 | 0.12 | 170 / 61 | 2 |
| `step7_checks.ml` | 0.11 | 4 (persistent 2, syntax_stage 1, jit 1) | 2 | 3 | 4 / 14 / 128 / 104 | 0.12 | 0.11 | 177 / 79 | 2 |
| `use_mydsl.ml` | 0.12 | 7 (persistent 5, syntax_stage 1, jit 1) | 2 | 2 | 3 / 8 / 128 / 114 | 0.14 | 0.13 | 138 / 25 | 2 |
| `use_racket_demo.ml` | 0.11 | 5 (persistent 3, syntax_stage 1, jit 1) | 2 | 2 | 3 / 9 / 128 / 108 | 0.13 | 0.12 | 97 / 29 | 2 |
| `use_scaled.ml` | 0.10 | 3 (persistent 1, syntax_stage 1, jit 1) | 1 | 2 | 2 / 4 / 128 / 95 | 0.10 | 0.10 | 32 / 12 | 1 |
| `aot_cli.mlite` | 0.98 | 11 (persistent 9, syntax_stage 1, jit 1) | 15 | 3 | 18 / 378 / 128 / 603 | 0.92 | 0.98 | 1020 / 262 | 10 |
| `expr_eval.mlite` | 1.37 | 13 (persistent 11, syntax_stage 1, jit 1) | 125 | 5 | 21 / 625 / 136 / 694 | 1.22 | 1.38 | 3775 / 1583 | 216 |
| `graph_cycle.mlite` | 0.66 | 8 (persistent 6, syntax_stage 1, jit 1) | 15 | 6 | 15 / 249 / 128 / 458 | 0.64 | 0.66 | 1094 / 377 | 9 |
| `wordcount.mlite` | 0.94 | 11 (persistent 9, syntax_stage 1, jit 1) | 37 | 10 | 17 / 338 / 128 / 579 | 0.92 | 0.99 | 2507 / 1032 | 23 |

What is left of the collector's time (about 40% of an MLite evaluation) is
marking a live heap of about 100 MB 15–20 times. Reducing it means a
smaller live set, or keeping a loaded `#lang`'s data out of the traced heap;
that is not needed for Step 13.

### M1 — `Compilation` and `CompileRecorder` (2026-11-28)

- **`Compilation`** (`src/workbench/compilation.h`) lives for one
  `eval_impl` call, which now wraps `eval_program` with it. It holds the
  modules (the entry, then imports in the order they are first read, each
  with its path, `#lang` and scope), each module's top-level forms in order
  (import with the imported module's id, declaration, statement or
  expression; each statement's tree after the syntax stage), the program after
  The syntax stage and the program after the analysis stage. The session's and each imported
  module's `Workbench` reach it through `compilation_`. `InspectResult`'s
  `expanded` and `entry_scope` now come from it. Forms' text and CSTs, and
  modules' source, are kept only while recording, so the heap does not
  grow.
- **`CompileRecorder`**: `EvalOptions::recorder`, null by default. Hooks:
  `compilation_begin`, `module_begin`, `form`, `module_end`, `diagnostic`
  (through a `RecordingSink` in front of the current sink, so a module's
  diagnostics already carry its file), `syntax_stage_program`, `final_program`,
  `compilation_end`. A module's end is recorded on every return path,
  failed or not.
- **`TraceRecorder`** writes one line per hook; `LANGWB_RECORD_TRACE=<file>`
  attaches it in the CLI. The trace file is line-buffered because the
  evaluation forks, and a child would otherwise flush a copy of it.
- **Tests.** `tests/golden.sh` runs every example a second time with the
  recorder on: the output must equal the unrecorded golden, and the trace
  is pinned (`tests/golden/<example>.trace`, 16 more goldens, 34 in all).
  `s13_trace_failed_evaluation` pins a failing evaluation's trace (its
  diagnostic, then `end module 0 failed`).
- **Acceptance.** All goldens unchanged, 582/582. No slowdown: with the
  previous build and this one, `wordcount.mlite` 0.95 / 0.91 s,
  `expr_eval.mlite` 1.36 / 1.39 s (best of 7), `run_tests.sh` 27.0–27.2 s
  for both.
- **Left for later.** Analysis runs, analysis-stage rewrites and clone decisions
  join `Compilation` in M3, with R5's labels. A `.lang` the evaluation loads
  is not a module of it yet: snapshots are cached per process, so only a
  fresh process reads one, and M2 decides how to record it. Macro steps are
  M2 (R3).

### M2 — the SQLite record of langwb's stages (2026-11-28)

- **R3, expansion provenance.**
  - `ScopeAllocator::fresh` takes a `ScopeKind` (module, macro-intro, let,
    letrec, fn, block, clone, meta), and an allocator can carry an
    `ExpansionObserver`.
  - The expander reports each step to the observer of the allocator it
    expands with: datum, record, field, app and `module_begin` hooks, form
    macros and call macros, in `expand_node` and `expand_head`. A step's
    end is rewrote, declined or failed, and a step ended neither way
    (an early return) is reported as failed. `with_def_scope` reports the
    step's definition scope, and Tier-2 `Amb` resolution reports each
    alternative.
  - The observer is attached only to the evaluation's own allocator, so
    compiling a macro's body (its own allocator) is not reported, while
    `stx_local_expand` inside a macro is, as a nested step.
  - `MacroExpander::phase` is 1 on `analysis_stage_`, so analysis-stage steps are
    recorded too, as phase 1 (pow_opt, sum_fields, fast_pow, ...). M3 will
    tell which analysis run (a clone probe or the final one) each belongs
    to.
  - `SyntaxObj::derived_step`, copied like `origin_macro`: at a step's end
    the recorder marks the result's nodes whose syntax is not in the call
    (the ones it introduced). Nothing reads it but the recorder.
- **The record.**
  - `src/explore/record_db.{h,cc}`: the neutral part (§5.1), with no
    langwb types. It creates the file and the tables `meta`, `module`,
    `module_import`, `source` and `diagnostic`, writes in one transaction
    with no journal, and runs read-only queries.
  - `src/workbench/sqlite_recorder.{h,cc}`: langwb's tables `form`,
    `node`, `node_scope`, `scope`, `expansion_step` and `amb_resolution`
    (§3 as built). It writes the `parsed` tree of each statement or
    expression, each step's before and after trees (`step`), the syntax-stage
    program (`syntax_stage`) and the program as analyzed (`final`).
  - SQLite links through `pkg-config sqlite3`, falling back to `-lsqlite3`.
- **CLI.** `langwb explore --record <db> [eval options] <file | -e expr>`
  evaluates as usual and writes the record. `langwb explore --query '<SQL>'
  <db>` prints rows as `a|b|c`, opening the record read-only.
- **Tests.**
  - `tests/golden.sh` also runs every example through `explore --record`,
    and the output must equal the unrecorded golden.
  - Eight `s13_*` tests query records:
    - a `syntax_rule` step, with its intro scope only on the template's
      `*`, and the argument spliced twice as two occurrences of one
      `syntax_id`;
    - `derived_from_occ` on template nodes only;
    - a nested step (`stx_local_expand`);
    - MLite's `module_begin` and `case` steps and forms;
    - a diamond import's four edges;
    - Tier-2 `Amb` alternatives (`scoped_glr.ml`);
    - a failed evaluation's diagnostic and result;
    - read-only queries.
  - Suite: 590 passed.
- **Cost and size** (best of 5, seconds, plain / recording; record size and
  rows):

  | Example | Plain s | Recording s | Record KB | nodes / node scopes / steps / scopes |
  |---|---|---|---|---|
  | `step6_demo.ml` | 0.13 | 0.13 | 200 | 809 / 1696 / 3 / 11 |
  | `scoped_glr.ml` | 0.24 | 0.24 | 132 | 368 / 932 / 6 / 11 |
  | `aot_cli.mlite` | 0.98 | 0.95 | 968 | 5253 / 12701 / 17 / 58 |
  | `expr_eval.mlite` | 1.33 | 1.44 | 2716 | 13229 / 44633 / 29 / 122 |
  | `graph_cycle.mlite` | 0.67 | 0.67 | 780 | 4077 / 12030 / 3 / 30 |
  | `wordcount.mlite` | 0.95 | 0.96 | 2112 | 9626 / 37864 / 25 / 101 |

- **Follow-up: `.lang` modules and `using syntax` regions.**
  - Each `.lang` the evaluation reads is a module: its source, a `decl`
    form per declaration, and a `lang` form linking a module to its
    language (and a `.lang` to its parent). Within one evaluation a
    language used by several modules is one module. A language this
    process loaded in an earlier evaluation (the LSP, the REPL) gets a row
    marked `cached`, without source or forms. The `.lang`'s own expansions
    (compiling its macros' bodies) use their own allocator and are not
    steps.
  - `grammar_rule`: what each declaration, in any module, did to the
    grammar (`mlite.lang`: 77 rules added, 2 productions cleared, 22
    words reserved), for the parse page to say which rule made a node.
  - `using syntax <ext> in { ... }` is a `region` step whose result is the
    expanded body, so the macro steps inside are its children.
  - The entry module now begins before its language is loaded, so it
    stays module 0. Nothing else changes: loading a language does not use
    the evaluation's allocator.
  - Traces gain the `lang` modules and forms and `grammar=<n>` on
    declarations (9 trace goldens rewritten; no other output changed).
    New tests `s13_record_lang_module` and
    `s13_record_using_syntax_region`. Suite: 592 passed. `wordcount.mlite`
    records in 0.98–1.02 s (plain 0.94–0.97 s), 2.2 MB.
- **Not recorded yet.** Analysis runs, attributes, clone decisions and
  Tier-3 `Amb` resolution are M3.

### M3 — IFA runs and Analysis stage (2026-11-28)

- **R4, in `ifa/`** (two commits, for `git subtree push`):
  `ifa_explorer_data(fa, sources, cg_lang, cg_lines)` returns the
  explorer's document without its passes, plus the passes in order.
  `ifa_explorer_enable` turns recording on with the FA and inlining
  sidecars, and `ifa_reset` clears what was recorded. A run that failed
  before `mark_live_code` (new `ifa_live_marked`) counts everything
  recorded as live instead of showing nothing. `dump_html` shares the
  builder (`build_explorer_json`) and its output is byte-identical
  (checked on ifa's own tests). New `ifa-test` phase `explorer`.
  `COMMON.md` §12 documents it.
- **R5.** Every `ifa_analyze` goes through `run_ifa_analyze` and every
  `ifa_reset` in `bridge.cc` through `end_ifa_run`, which hands the run to
  the observer `eval_impl` installs (`Compilation::runs`). While
  recording it also takes IFA's explorer data and the generated IR: JIT
  runs print to a memory stream instead of `/dev/null`, and AOT reads its
  `.ll` back. Purposes come from `ScopedAnalysisPurpose`:
  `form-macro-jit` / `macro-jit` / `hook-jit` / `check-jit <name>`,
  `prim-transfer <name>`, `comptime`, `syntax_stage`, `clone-round <n>`,
  `amb-probe <amb>:<alt>`, `inspect`, and `final` / `aot` by default.
- **The analysis stage.** All six cloning sites in `contour_clone.cc` record their
  decision, cloned or declined with a reason (no constant tuple, one
  tuple for every call site, contours that expand alike, a contour that
  failed to expand, no call site reaching a single group). Analysis-stage
  rewrites were already phase-1 steps (M2), and the `final` tree is the
  program after the analysis stage.
- **Tier 3.** Each probe of an `Amb` alternative is a run, with an
  `amb_resolution` row: valid, or invalid with the type error that
  rejected it (probes collect their diagnostics instead of discarding
  them; they are still not reported).
- **Decisions made while building it.**
  - *All passes of all runs are kept.* §2 R5 planned to keep passes only
    for some runs; at today's sizes the record holds every pass of every
    run in at most 7 MB (`expr_eval.mlite`), so there is no flag.
  - *No periodic keyframes.* A keyframe is formatted from IFA's state at
    the end of the run, so one every *K* passes would need snapshots taken
    while recording. The server returns passes 1..*N* as one range
    instead, as the review suggested; with at most 10 passes per run today
    that is small. Snapshots can come if a run gets long again.
  - *Source files come from the record.* `ifa_explorer_data` can embed
    every source file, but the record already has them (`source`), so
    langwb passes none; each function's `filename` names its file
    (`list.mlite` for `fold_l`). The explorer's file selector is M4.
- **Acceptance.**
  - `wordcount.mlite` records 11 labelled runs in a fresh process, 9 of
    them `mlite.lang`'s macros and transfer functions. The final run
    holds 13 IFA clones of `fold_l` (from `list.mlite`), and the analysis stage's
    decision for it is `contour-def`, declined: its contours expand
    alike. Issue 214 is fixed (10 passes, not 101), so the oscillating
    edge it was about no longer exists; its passes are rows of
    `analysis_pass`.
  - A type error's run records 2 functions, its AVars and 3 passes (it
    recorded 0 AVars before R4).
  - New tests: `s13_record_runs_labelled`, `s13_record_passes_and_ir`,
    `s13_record_failed_run_not_empty`, `s13_record_clone_decisions`
    (`contour_spec.ml`: `sum_rec` and `pow2` cloned with their tuples and
    clone names), `s13_record_amb_tier3`. Traces gain `run`, `clone` and
    `amb-probe` lines (16 trace goldens rewritten; no other output
    changed). Suite: 597 passed.
- **Cost and size** (best of 5, seconds; record size; runs / passes /
  attrs / clone decisions / Tier-3 probes):

  | Example | Plain s | Recording s | Record KB | runs / passes / attrs / clones / probes |
  |---|---|---|---|---|
  | `contour_spec.ml` | 0.07 | 0.08 | 332 | 3 / 7 / 89 / 3 / 0 |
  | `scoped_glr.ml` | 0.24 | 0.24 | 324 | 6 / 12 / 36 / 0 / 4 |
  | `aot_cli.mlite` | 0.93 | 0.99 | 2292 | 11 / 24 / 295 / 2 / 0 |
  | `expr_eval.mlite` | 1.37 | 1.50 | 7164 | 13 / 32 / 561 / 5 / 0 |
  | `graph_cycle.mlite` | 0.66 | 0.69 | 2200 | 8 / 24 / 184 / 1 / 0 |
  | `wordcount.mlite` | 0.94 | 1.06 | 5084 | 11 / 38 / 419 / 3 / 0 |

### M4 — the viewer (2026-11-28)

- **Commands.**
  - `langwb explore [--port N] <file | -e expr>` records into
    `<file>.explore.db` (`explore.db` for `-e`) and serves the pages on
    `127.0.0.1:N` (default 8417; 0 picks a free port), printing the URL.
  - `--serve <record.db>` serves an existing record.
  - `--export <dir>` writes the pages as files: from a record, or from a
    program, which it records into `<dir>/record.db` first.
  - `--record <db>` alone still only records, and `--query` is unchanged.
  - A failed evaluation is recorded and shown too.
- **One site, two ways to get it.** `ExploreSite::file(path)` makes every
  file from the record. The server answers each GET with it, and the
  exporter writes `ExploreSite::paths()`, so the two cannot diverge (a
  test fetches from the server and compares with the export). The server
  (`src/explore/explore_server`, neutral) listens on the loopback
  interface only, serves GET only, and refuses `..`.
- **Data as scripts.** Each data file is `data/<name>.js` calling
  `lwData(name, json)`, loaded with a script tag, because `fetch` does not
  work from `file://`. An export opens in a browser as files.
- **Pages** (`src/explore/site/`, embedded like `ifa/`'s explorer assets):
  - **Overview:** the command, result, modules with their languages and
    imports, diagnostics.
  - **Source:** a module's text. Clicking a node shows its scopes, where
    its syntax went (each step's before or after tree, the syntax-stage and
    final programs) and what IFA found for it in each run (types,
    constant, contours). Also the module's forms and the grammar rules its
    declarations added.
  - **Macro steps:** every step in order, nested under the step that ran
    it, with previous/next. The call and its rewrite as trees, scopes as
    coloured chips, the intro scope's nodes (the template's) highlighted,
    and ↖ on nodes the step introduced.
  - **Parse:** each form's parsed tree, and each `Amb` node with its
    alternatives' Tier-2 and Tier-3 outcomes, the type error that ruled
    one out, and the probe run.
  - **Analysis runs:** every run with its purpose and outcome. Each opens
    IFA's own explorer (`ifa/run-<n>.html`) with the run's passes put back
    and every module's source as its source files.
  - **The analysis stage:** the clone decisions, the phase-1 steps, and the program
    as analyzed.
- **In `ifa/`** (one commit, for `git subtree push`):
  - The explorer's source pane handles several files: with
    `phase1_source.files` it has a file selector, maps lines to the shown
    file's functions only, and opens a function's own file when jumping
    to it (`fold_l` opens `list.mlite` at line 7, not line 7 of the entry).
    Data with only `lines` (pyc, `ifa -t`) behaves as before.
  - `ifa_explorer_html(title, json)` returns the page `dump_html` writes
    (byte for byte, checked).
- **Checked in a browser** (headless Chromium driven over the DevTools
  protocol, from `file://`): every view of `wordcount.mlite`'s and
  `scoped_glr.ml`'s exports renders without console errors; clicking `xs`
  in `list.mlite` shows its two step occurrences, its syntax-stage and final
  occurrences and IFA's `MList::MCons | MList::MNil` over 13 contours;
  IFA's pages load for a macro JIT, `syntax_stage` and `final`.
- **Tests:** `s13_export_minilang` (`contour_spec.ml`) and
  `s13_export_mlite` (`wordcount.mlite`) check an export's files, that
  every data script is valid, and that each IFA page has all its passes
  and every module as a source file. `s13_serve_record` fetches from the
  server and compares with the export, including a 404. Suite: 600
  passed.
- **Sizes:** `wordcount.mlite`'s export is 45 files and 12 MB, mostly IFA's
  pages (one per run, each with the explorer's own code).
- **Left for later.** IFA's page embeds its data and loads its passes
  with the page, rather than fetching passes on demand: at today's sizes
  (≤ 1.4 MB per page) it does not matter, and it keeps `explorer.js`
  unchanged for pyc. Front-end tabs inside IFA's explorer (§5.1) were not
  needed: langwb's views are its own pages, and they link to IFA's.

### M5 — close (2026-11-28)

- **Module cache keys** are now recorded, as §0 promised: a 64-bit FNV-1a
  hash of the module's text, its language's key and its imports' keys in
  order (`module.cache_key`). A cached language (no text in the record)
  and its dependents have none. `s13_record_cache_keys`: in a diamond,
  changing one import's text changes its key and its importer's, and
  nothing else's. Recorded, not used (Decision 2).
- **ROADMAP:** Step 13 is marked done with a summary, and its leftovers
  are under *Deferred*:
  - the LSP reading the record, and the pages linked from the editor;
  - diffs between records, and IFA's data normalized into tables;
  - pyc recording, with the neutral part (`src/explore/`) moving to
    `ifa/common/` (§5.1);
  - passes fetched on demand and periodic keyframes;
  - offline graphs (vendoring the CDN scripts);
  - Tier-1 disambiguation, which needs a DParser conflict hook;
  - the collector's remaining share of an MLite evaluation.
- **Final suite:** 34 goldens unchanged, 601 tests passed; `ifa-test`
  passes with its new `explorer` phase.

### After M5: Tier 1 in the record (2026-11-28)

- **The hook, in `dparser/`** (its own commit, for `git subtree push`):
  `D_Parser.disambiguation_fn`, optional, told of each decision DParser
  makes by itself with a `D_Disambiguation` (kind, kept and dropped symbol
  and production, the priorities that decided, the span, and for rule
  priority which child). Four places report:
  - `make_PNode`: a derivation whose first or last child's rule priority
    or associativity (`$left N`, `$right N`) may not appear there is not
    made (`rule-priority`). This is how langwb's grammars decide
    `1 - 2 - 3` and `1 - 2 * 3`, and most decisions are here.
  - `reduce_one`: a reduction violating operator priority
    (`$binary_left` ... on terminals) is not made (`operator-priority`).
  - `add_PNode` / `cmp_pnodes`: of two derivations of one span, the one
    with lower deep priority, less greediness or more height loses.
  - `cmp_stacks`: a stack with a lower-priority binary operator on top is
    dropped.
  Null by default (one pointer test per decision); `dparser/`'s tests pass,
  with a new `test_disambiguation`.
- **langwb:** `parse::ScopedParseChoices` collects decisions only around
  the parse of a recorded form (not the parses macros make while it
  expands, nor a failed `stmt` attempt before the `expr` retry), each
  distinct one once, with the rule text from the compiled grammar
  (`DynamicGrammar::rule_text`). They land in `parse_choice` in the
  module's coordinates. The Parse page explains each: "Did not build
  `expr '-' expr $left 3` over `1 - 2 - 3`: its right operand would be
  `expr '-' expr $left 3`, which has the same priority on the wrong side
  for its associativity."
- **Volume and cost:** 44 decisions for `wordcount.mlite`, 15 for
  `scoped_glr.ml`; recording time unchanged (wordcount 1.09–1.12 s against
  0.94–1.02 s plain).
- **Tests:** `s13_record_parser_choices` pins `1 - 2 - 3 * 4`'s four
  decisions; traces count each form's decisions (`parser-choices=N`, 13
  trace goldens rewritten). Suite: 607 passed.

### After M5: a language's interface (2026-12-02)

Step 15's planned view (STEP15_LANGUAGE_INTERFACE.md §11): the record keeps
each program module's interface (`interface*` tables, §3), served as
`data/interface-<n>.js`; an Interface tab lists what programs see and what
is hidden, by kind, phase and origin; the Source view shows a provided
name's entry and underlines workbench names in a `.lang`. Recording adds no
trace lines, so the goldens are unchanged. Tests: `s15_record_interface_*`,
`s15_export_interface`.

### Review fixes (2026-11-28, `reviews/2026-11-28-review-0f6204e..1e8503d9.md`)

| § | Finding | Fix |
|---|---|---|
| 2.1 | `make test` failed on a fresh checkout and on macOS: the `.ll` goldens were never committed (`*.ll` ignored), the IR carries the host's target triple, and import aliases (node ids) followed `unordered_set` order | Exports are `std::set`s; `.gitignore` excepts `tests/golden/*.ll`; `golden.sh` drops target lines and fails on an ignored golden |
| 2.2 | In IFA's pages, entry-module functions (`filename` `""` / `<input>`) matched no source file | `explorer.js` (`ifa/`): they belong to the entry file; an empty path reads `<input>` |
| 2.3 | `analysis_run.module_id` named the module being read, so `mlite.lang`'s lazily compiled macros were attributed to their first user | The defining module (`Workbench::defining_module_`, captured at registration); NULL for whole-program runs |
| 2.4 | Tier 1 missed `using syntax` bodies and forms that fail to parse, and merged left and right rejections of one span | Bodies collect into `Compilation::pending_choices`; failed forms are recorded with their decisions; the key includes the child |
| 2.5 | `explore rec.db` without `--serve` read the record as a program; a record not named `*.db` was never recognized | A record is any file with SQLite's header |
| 3.1–3.4 | Binders lost in unanalyzed code; the Source view omitted fields / binder; diagnostics matched by file name; the large heap reserved for every mode; a duplicate `json_escape` | Each fixed (see the commit) |

Tests: six new `s13_*` tests; trace goldens count the newly recorded
decisions. Suite: 612 passed.

