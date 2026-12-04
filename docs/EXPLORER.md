# The Explorer: Seeing What the Compiler Did

`langwb explore` runs a program once and records everything the workbench
did with it: how each form parsed and why, every macro step with the scopes
it added, every IFA run and what it inferred, what the analysis stage rewrote and
cloned, and what the program's language let it name. It then serves pages
over that record, the workbench's counterpart to Racket's macro stepper.

Part 1 is a guide: a quick start, two walkthroughs and recipes. Part 2 is
the reference: every mode, option, page, table and column, and the
explorer's limits. The design and its history are in
[STEP13_EXPLORER.md](STEP13_EXPLORER.md); the rest of langwb is in the
[reference manual](REFERENCE_MANUAL.md).

Contents:
- **Part 1: Guide.** [Quick start](#quick-start) ·
  [`contour_spec.ml`](#a-walkthrough-contour_specml) ·
  [`kinematics.calc`](#a-walkthrough-calcs-kinematicscalc) ·
  [Recipes](#recipes) · [How it fits together](#how-it-fits-together)
- **Part 2: Reference.** [1. Synopsis](#1-synopsis) · [2. Modes](#2-modes) ·
  [3. Options](#3-options) · [4. Files written](#4-files-written) ·
  [5. Exit status and output](#5-exit-status-and-output) ·
  [6. The pages](#6-the-pages) · [7. Vocabulary](#7-vocabulary) ·
  [8. The record](#8-the-record) · [9. Querying](#9-querying) ·
  [10. Related environment variables](#10-related-environment-variables) ·
  [11. Cost](#11-cost) · [12. Limits](#12-limits) ·
  [13. Troubleshooting](#13-troubleshooting)

---

# Part 1: Guide

## Quick start

```bash
make
./langwb explore examples/minilang/contour_spec.ml
# 42
# langwb explore: http://127.0.0.1:8417/ (Ctrl-C to stop)
```

Open the URL. The program ran as usual (it printed `42`); the record is
`examples/minilang/contour_spec.ml.explore.db`, and the server reads it.

Three other ways to use it:

```bash
# Write the pages as files: open /tmp/cs/index.html, or keep it as a CI artifact.
./langwb explore --export /tmp/cs examples/minilang/contour_spec.ml

# Record only, then ask the record questions in SQL.
./langwb explore --record cs.db examples/minilang/contour_spec.ml
./langwb explore --query "select id, purpose, outcome from analysis_run" cs.db

# Serve a record made earlier.
./langwb explore --serve cs.db
```

A program that fails (a type error, a failing macro, a syntax error) is
recorded and served too: the record shows how far it got.

---

## A walkthrough: `contour_spec.ml`

```text
let sum_rec = fn(p) => sum_fields(p) in
let pow2 = fn(n) => pow_opt(2, n) in
sum_rec({ x: 10, y: 2 }) + sum_rec({ a: 3, b: 1 }) + pow2(3) + pow2(4) + pow2(1)
```

`sum_fields` and `pow_opt` are analysis macros: they rewrite code using what
IFA found out about it. `sum_fields(p)` needs to know `p`'s record shape, and
`pow_opt(2, n)` unrolls the power when `n` is a known constant. Neither is
known inside one shared function body, so the analysis stage clones `sum_rec` and
`pow2`. The explorer shows each part of that.

**Overview.** One module, 8 macro steps, 3 analysis runs, 3 clone
decisions, no diagnostics.

**Analysis runs.** Why IFA ran each time:

| # | purpose | passes |
|---|---|---|
| 0 | `syntax_stage` | 3 |
| 1 | `clone-round 1` | 2 |
| 2 | `final` | 2 |

Run 0 analyzed the program after the syntax stage, for the analysis stage to read. Run 1
re-analyzed it after one round of cloning. Run 2 is the evaluation. Each row
opens IFA's own explorer for that run: its functions, contours, types, each
FA pass and the generated LLVM IR.

**The analysis stage.** The clone decisions:

| function | strategy | outcome | tuples / clones |
|---|---|---|---|
| `sum_rec` | `contour-let` | cloned | `__c_sum_rec_0`, `__c_sum_rec_1` |
| `sum_rec` | `value-split-let` | cloned | `T:record { x, y };` `T:record { a, b };` |
| `pow2` | `value-split-let` | cloned | `C:3;` `C:4;` `C:1;` → `__c_pow2_0` … `__c_pow2_2` |

`pow2` was split by the constant each call passes (3, 4, 1); `sum_rec` by
the record type each call passes. Below the table are the analysis-stage rewrites,
then the final program tree.

**Macro steps.** Step 3 is `pow_opt` with outcome `declined`: in `pow2`'s
one body, `n` has no constant, so the macro left the call alone. Steps 6–8
are `pow_opt` again, `rewrote`, once in each clone, where IFA knows `n`.
Select one: the middle pane is the call, the right pane its rewrite, and the
highlighted nodes carry the step's intro scope, so you can see which code
the macro's template introduced and which it spliced in from the call.

**Source.** Click `p` in `fn(p)`. "Where it went" lists every tree the same
syntax object appears in: macro steps, the syntax-stage program, the final
program. "What IFA found" shows run 0's types for it, `record { a, b }` and
`record { x, y }` over 2 contours: the reason the analysis stage cloned `sum_rec`.

**Interface.** The program is minilang (no `#lang`), with no explicit
interface: it sees every name of minilang and the workbench. Try an MLite
program (below) to see an explicit one.

---

## A walkthrough: Calc's `kinematics.calc`

[Calc](CALC.md) is written the way math is on paper, so the compiler has
more to decide, and the explorer shows each decision.

```bash
./langwb explore examples/calc/kinematics.calc
```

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

**Overview.** Three modules: the program, `calc.lang` and
`std/units.calc`.

**Parse.** `g t` and `speed t` look the same to the grammar: each is an
`Amb` with two readings, `jcall` (a call) and `jmul` (a product). Some are
settled in Tier 2, during expansion: `2h` and `20 m` start with a number,
and a number is never a function, so their `jcall` reading shows `failed`
("a number is not a function"); `sqrt(…)` and `println(…)` start with a
macro, never a number, so their `jmul` reading does ("a function is not a
number").
Five are left for IFA: `g t`, `fall_time(20 m)` and `speed t` here, and
`kg m` and `N m` in `units.calc`. Calc marks juxtaposition `exclusive` (at
most one reading type-checks), so Tier 3 decides them together:

| run | readings tried | outcome |
|---|---|---|
| `amb-batch 0:0` | every first reading (a call) | fails: `g`, `kg` and `N` are records, not functions (`illegal call argument type 'g'`) |
| `amb-batch 0:1` | those three flipped to products | passes, and decides all five |

Each alternative's row links to the run that judged it.

**Analysis runs.** After the batches come `syntax_stage`, `analysis-round 1`,
`analysis-round 2` and `final`. Calc's operators are analysis macros
(`qtimes`, `qdiv`, `qplus`, …) that see each operand's type and write
number or quantity arithmetic. The analysis stage runs in rounds with an analysis
between them: a call whose operands another macro has just rewritten
waits for the next round, so it reads their real types.

**Macro steps.** Filter by phase 1. `qtimes` rewrote 15 times. `println`
declined 8 times before it rewrote: printing a quantity needs its exact
unit (`s`, `m/s`), so `println` waits for the final round
(`analysis_is_final_round()`), and each decline is a round in which other
operators were still rewriting. `even_exp`, which checks that `sqrt` halves
an even exponent, waits the same way.

**Why "cannot add s and m/s"?** Record the bad twin:

```bash
./langwb explore examples/calc/kinematics_bad.calc
```

The Overview lists the error at line 19. Under Macro steps, `qplus` is
`declined` four times (waiting) and then `failed`: in the final round
both units were exact and differed, so the macro reported the error in
Calc's words (`syntax_error`). The rewrites before it show how `t` and
`speed t` got their units.

---

## Recipes

### Why didn't my macro rewrite?

Open **Macro steps** and find the macro in the list (outcomes other than
`rewrote` are badged). `declined` means the macro returned its input: an
analysis macro usually declines because IFA had no constant or single type
for an argument. Check that argument in **Source** under "What IFA found",
for the `syntax_stage` and `clone-round` runs. `failed` means the macro raised an
error; the **Overview** lists the diagnostic.

In SQL:

```sql
select id, phase, macro, outcome from expansion_step where outcome != 'rewrote';
```

### Where did this piece of code end up?

In **Source**, click it. "Where it went" lists every step tree, the syntax-stage
program and the final program that contain the same syntax object, with
links to the steps. "Only in the parse" means the syntax stage rewrote it away. A
macro that splices an argument twice shows two occurrences in one tree.

### Is this identifier the one I think it is? (hygiene)

Every node shows its scopes as colored chips; hover a chip for its kind
(`module`, `macro-intro`, `let`, `fn`, `lang`, …). In a macro step,
highlighted nodes carry the step's intro scope: the template introduced
them, so they can't capture the program's names. In **Source**, "What IFA
found" names the binder a reference resolved to.

### How did this expression parse?

Open **Parse** and pick the form. "The parser's own decisions" explains
each precedence and associativity choice DParser made:

```bash
./langwb explore --record pc.db -e '1 - 2 - 3 * 4'
./langwb explore --query "select kind, child, text from parse_choice" pc.db
# rule-priority|right|1 - 2 - 3
# rule-priority|left|1 - 2 - 3 * 4
# rule-priority|left|2 - 3 * 4
# rule-priority|right|1 - 2 - 3 * 4
```

A grammar that is genuinely ambiguous produces `Amb` nodes instead; the
page lists each alternative with the tier that settled it: pruned or merged
during expansion (Tier 2), or probed with IFA (Tier 3, with the type error
that rejected it and a link to the probe's run).
`examples/minilang/scoped_glr.ml` has Tier-3 probes.

### What did IFA infer, and why did it take so many passes?

**Analysis runs** lists each run with its purpose and pass count; the
`open` link is IFA's explorer, which steps through the passes and shows the
contours, splits and generated IR. A run that stops at IFA's pass limit is
marked `pass-cap`. A failed run (a type error) still shows everything it
recorded.

### What can programs in my language use?

Record any program written in the language and open **Interface**:

```bash
./langwb explore examples/mlite/wordcount.mlite
```

MLite has an explicit interface: 15 names (`str_concat` is the workbench's
`string_concat`, `fast_pow` is MLite's own macro, …), and 71 hidden ones:
the compile-time API (`syntax_*`, `analysis_*`, `transfer_*`), minilang's
library, and the workbench's own run-time names that MLite renames or
doesn't use. The page also lists the declarations MLite programs may
use (`export`, `import`, `syntax_rule`, `type`) and every module written in
MLite. `langwb --print-interface examples/langs/mlite` prints the visible
part.

In **Source**, clicking `str_concat` in `wordcount.mlite` shows its entry,
and opening `mlite.lang` underlines every workbench name the language's code
uses, with what it is and when it can run.

### Did my change to the language change the compilation?

Record before and after, and compare with SQL (`attach` works on the
read-only connection):

```bash
./langwb explore --record before.db prog.mlite
# ... edit the .lang ...
./langwb explore --record after.db prog.mlite
./langwb explore --query "attach 'before.db' as b;
  select macro, outcome, count(*) from expansion_step group by 1, 2
  except select macro, outcome, count(*) from b.expansion_step group by 1, 2" after.db
```

### Sharing a compilation

`--export <dir>` writes static pages that work from `file://`, with the
record beside them as `record.db`. Zip the directory or publish it as a CI
artifact; anyone can open `index.html`, or query `record.db`.

---

## How it fits together

- **The record** is one SQLite file per evaluation. Its tables are listed in
  [§8 The record](#8-the-record); tests and
  agents query it with `--query`.
- **The pages** are a small app (`src/explore/site/`) that loads data
  files the server generates from the record on demand
  (`src/workbench/explore_site.cc`), plus IFA's own explorer page per run.
- **Recording** is a `CompileRecorder` (`src/workbench/compilation.h`)
  attached to one evaluation; it observes the stages and changes no
  result. Without it, an evaluation pays one pointer test per hook.
- **Design and history**: [STEP13_EXPLORER.md](STEP13_EXPLORER.md); the
  interface view: [STEP15_LANGUAGE_INTERFACE.md §11](STEP15_LANGUAGE_INTERFACE.md).

---

# Part 2: Reference

The explorer records everything one evaluation did, from parsing to code
generation, in a SQLite file (a *compilation record*), and shows it as web
pages.

## 1. Synopsis

```text
langwb explore [--port N] [--bare] (-e <expr> | <program>)
langwb explore --record <db> [--bare] (-e <expr> | <program>)
langwb explore --export <dir> (-e <expr> | <program> | <record>)
langwb explore --serve [--port N] <record>
langwb explore --query '<SQL>' <record>
```

`explore` must be the first argument. `<program>` is any file `langwb` can
evaluate (`.ml`, `.mlite`, or anything with a `#lang` header). `<record>` is
a compilation record written by an earlier `explore`.

## 2. Modes

| Command | Evaluates | Writes a record | Then |
|---|---|---|---|
| `explore <program>` | yes | `<program>.explore.db` | serves its pages |
| `explore -e <expr>` | yes | `explore.db` in the current directory | serves its pages |
| `explore --record <db> <program>` | yes | `<db>` | nothing: records only |
| `explore --export <dir> <program>` | yes | `<dir>/record.db` | writes the pages under `<dir>` |
| `explore --export <dir> <record>` | no | no | writes the pages under `<dir>` |
| `explore --serve <record>` | no | no | serves its pages |
| `explore <record>` | no | no | serves its pages |
| `explore --query '<SQL>' <record>` | no | no | prints the rows |

- **A record is recognized by its contents**, not its name: any file that
  starts with SQLite's header is served or exported rather than evaluated.
  `--serve <file>` always means an existing record; a file that isn't one
  is an error, not a program to evaluate.
- **A record is written afresh.** Recording into a path that already
  exists replaces the file.
- **A failed evaluation is recorded and served anyway**: a type error, a
  macro that failed, a form that didn't parse. The record says how far the
  evaluation got.
- **`--record` and `--serve` together** record into the given file, then
  serve it.

## 3. Options

| Option | Meaning |
|---|---|
| `-e <expr>` | Evaluate `<expr>` instead of a file. Its module's path is empty and pages show it as `<input>`. |
| `--record <db>` | Record into `<db>`. Without `--serve` or `--export`, stop after recording. |
| `--export <dir>` | Write the pages as static files under `<dir>` (created if needed). |
| `--serve` | Serve the pages of an existing record (or, with `--record`, of the new one). |
| `--port N` | Serve on `127.0.0.1:N`. Default `8417`; `0` picks a free port. |
| `--query '<SQL>'` | Run read-only SQL on a record and print the rows. |
| `--bare` | Evaluate on the bare workbench (no minilang library), as `langwb --bare` does. |

Other evaluation options (`--dump-cst`, `--dump-attrs`, …) are not part of
`explore`; use them on a plain `langwb` command.

## 4. Files written

**The record** is one SQLite file, written in a single transaction with no
journal. It is complete when the command finishes, however the evaluation
ended.

**An export** has the record (when the command evaluated a program) and the
pages:

```text
<dir>/
  index.html  app.js  app.css   the app
  record.db                     the record (only when explore evaluated the program)
  data/meta.js                  the whole compilation: modules, runs, steps, scopes, …
  data/module-<id>.js           one per module: source, forms, parse trees, choices, attributes
  data/step-<id>.js             one per macro step: its before and after trees
  data/interface-<id>.js        one per language interface: every name and what programs see
  data/stage-syntax_stage.js    the program after the syntax stage
  data/stage-final.js           the program after the analysis stage, as analyzed and run
  ifa/run-<id>.html             one per analysis run: IFA's own explorer page
```

Data files are scripts (`lwData("<name>", <json>)`) rather than JSON, so an
export works from `file://` without a server. Pages load each data file the
first time they need it. Open `<dir>/index.html` in a browser, or publish the
directory as a CI artifact.

## 5. Exit status and output

- **Evaluating** modes print the program's result (or its diagnostics) as
  `langwb` would, then serve or export. Recording doesn't change the result
  or the diagnostics (`tests/golden.sh` checks this).
- **`--record` alone** exits 1 when the evaluation failed, 0 otherwise.
- **Serving** prints `langwb explore: http://127.0.0.1:<port>/ (Ctrl-C to
  stop)` and runs until interrupted. Serving and exporting exit 1 when the
  record can't be opened or the port can't be bound.
- **Exporting** prints `langwb explore: wrote <n> files to <dir> (open
  <dir>/index.html)`.
- **`--query`** prints one line per row, columns separated by `|`, NULL as
  an empty string (as the `sqlite3` shell does), and exits 1 on an SQL
  error. The record is opened read-only, so a write fails with `attempt to
  write a readonly database`.

The server listens on `127.0.0.1` only, answers `GET` requests only, and
sends `Cache-Control: no-store`.

## 6. The pages

The header names the program; the tabs are the pages below. Every page has a
URL fragment, so a link can point at a module, a step, a form or a run.

| Page | Fragment |
|---|---|
| Overview | `#overview` |
| Source | `#source/<module>` |
| Macro steps | `#steps/<step>` |
| Parse | `#parse/<module>/<form>` |
| Analysis runs | `#runs/<run>` |
| Analysis stage | `#analysis_stage` |
| Interface | `#interface/<interface>` |

### Overview

The command, the result (`ok` / `failed`), when it was recorded, and the
counts of modules, macro steps, analysis runs, clone decisions and ambiguity
rows. Then every module (its file and full path, its `#lang`, form count, and
the modules it imports; `cached` when an earlier evaluation in the same
process loaded it) and every diagnostic.

### Source

One module's source, with a module selector. Lines with a diagnostic have a
red bar.

- **Click in the source** to select the smallest parsed node at that
  position. The panel shows:
  - the node's symbol, kind, text, span, scopes (colored chips; hover for
    the scope's kind) and ids;
  - **Where it went**: each later occurrence of the same syntax object: in
    which macro step's trees, in the syntax-stage program, in the final
    program. "Only in the parse" means the syntax stage rewrote it away;
  - **What IFA found**: for each analysis run that produced attributes for
    it, its types (and whether they are monomorphic), its constant, its
    record fields, its contour count, and the binder a reference resolves
    to;
  - **In the language's interface**: for an identifier the program does
    not bind itself, the entry of the name in its language's interface:
    what it is, the language's name and the primitive it stands for, and
    where it is defined. A hidden name says so.
- **With nothing selected**, the panel lists the module's forms (index,
  kind, position, first line), and the grammar rules its declarations added,
  cleared or reserved.
- **A `.lang` module** underlines the workbench's own names
  (`syntax_child`, `string_concat`, …); hover one to see what it is and when
  it can run ("workbench primitive, compile time: syntax").
- **A cached module** has no source in the record (see Overview).

### Macro steps

The macro stepper. A list of every step on the left (indented when a macro
ran it through `syntax_expand`; `[1]` marks the analysis stage; badges show
outcomes other than `rewrote`), the call before the step in the middle, and
its rewrite on the right. Previous / next buttons walk the steps in order.

- The toolbar names the macro, its kind and phase, its outcome, where the
  call is, its intro scope (outlined chip) and its definition scope.
- In the rewrite, **highlighted nodes carry the step's intro scope**: the
  macro's template introduced them. `↖` marks a node the step introduced.
- A `declined` step returned its input, and expansion went on into the
  children; a `failed` step has no rewrite.
- Steps run while this one expanded are linked at the bottom.

### Parse

One form's parse tree (statements and expressions; declarations have none),
chosen by module and form. A form with an ambiguity is chosen first, and the
selector counts each form's `Amb` nodes.

- **The parser's own decisions** (Tier 1): each precedence, associativity,
  greediness or height decision DParser made while parsing the form,
  explained ("Did not build `expr '-' expr` over `1 - 2 - 3`: its right
  operand would be `expr '-' expr`, which has the same priority on the wrong
  side for its associativity").
- **Ambiguities**: each `Amb` node of the form with, per alternative, the
  tier that settled it (2: expansion, 3: an IFA probe), the outcome, the
  reason, and the probe's run.

### Analysis runs

Every IFA run of the evaluation, in order: its purpose (§7), outcome, number
of FA passes, time, the module that defined what it compiled, a link to
IFA's own explorer for the run (functions, AVars, contours, types, splits,
each pass, the generated IR), and the IR's size. `(all shown)` marks a run
that failed before liveness was computed, so its page counts everything as
live.

### Analysis stage

- **Contour-cloning decisions**: each function the analysis stage considered cloning,
  the strategy, the outcome (`cloned`, or `declined` with the reason), its
  call sites, groups and redirected calls, the value tuples or contours and
  the clones' names, and the run whose attributes it used.
- **Analysis-stage rewrites**: every phase-1 macro step.
- **The program as analyzed**: the final tree, after the analysis stage.

### Interface

What programs in a language see (Step 15, `provide` and `allow
declarations`). With several languages in one evaluation, a selector picks
one; modules in the same language share an interface.

- **Names**: an explicit interface (with the counts of visible and hidden
  names), or none (every name of the language and the workbench, except any
  withheld).
- **Declarations**: those the language allows, or every declaration.
- **Modules**: the program modules written in the language.
- **Visible names**: what a program writes; what it is (kind, the
  language's name when renamed, `→` the registered primitive when it is an
  alias); its phase; and where it is defined.
- **Hidden from programs** (collapsed): names the language or the workbench
  defines that programs can't use. The language's own code still uses them.
- The filter box matches any of the name columns and the kind.

## 7. Vocabulary

### Stages and phases

- **Syntax stage**: macro expansion before analysis (phase 0 steps).
- **Analysis stage**: macros that read IFA's results, and contour cloning (phase 1
  steps). The analysis stage alternates with analysis for up to four rounds.
- **Final**: the program after the analysis stage, which is analyzed and run.
- [SKETCH.md §4.4](SKETCH.md) defines phase, stage and round.

### Node stages (`node.stage`)

| Stage | Tree |
|---|---|
| `parsed` | a form as parsed, before any expansion (one tree per statement or expression) |
| `step` | a macro step's before or after tree (`step_id` says which step) |
| `syntax_stage` | the whole program after the syntax stage |
| `final` | the whole program after the analysis stage |

### Form kinds (`form.kind`)

`lang` (the module's `#lang` line), `import`, `decl` (a declaration), `stmt`,
`expr`.

### Macro steps

| Column | Values |
|---|---|
| `kind` | `macro` (a call macro), `form` (a form macro), `hook` (`datum`, `app`, `field`, `record`, `module_begin`; the analysis stage's run after its final round), `region` (a `using syntax … in { }` body; `macro` is the extension) |
| `outcome` | `rewrote`, `declined` (returned its input; expansion continues in the children), `failed` |
| `phase` | 0 (the syntax stage) or 1 (the analysis stage) |

### Scope kinds (`scope.kind`)

`module`, `lang` (a language's own names), `macro-intro` (a macro step's
introduction scope), `let`, `letrec`, `fn`, `block`, `clone` (an analysis-stage
clone), `meta`, `other`.

### Analysis run purposes (`analysis_run.purpose`)

| Purpose | Why IFA ran |
|---|---|
| `macro-jit <name>`, `form-macro-jit <name>` | compiling a guest macro the first time it is called |
| `analysis-macro-jit <name>`, `analysis-form-macro-jit <name>` | the same, for an analysis macro |
| `hook-jit <kind>` | compiling a `.lang` hook |
| `check-jit <name>` | compiling a `check call` |
| `prim-transfer <name>` | compiling a `prim`'s `transfer` function |
| `comptime` | evaluating a `comptime(…)` |
| `syntax_stage` | analyzing the syntax-stage program for the analysis stage |
| `clone-round <n>` | re-analyzing after round *n* of contour cloning |
| `check-split-round <n>` | re-analyzing after a check asked for a constant it could not see and the functions that can make it one were split (Step 14 C3); the checks run again |
| `analysis-round <n>` | re-analyzing after analysis-stage round *n* rewrote calls that other analysis-stage calls read (W4: they waited for it) |
| `analysis-hooks` | analyzing the program after the analysis stage's final round, for its `hook analysis_*` hooks (Calc's unit erasure) |
| `amb-probe <amb>:<alt>` | a Tier-3 probe of one alternative of an `Amb` node |
| `amb-batch <round>:<n>` | a Tier-3 analysis deciding many `exclusive` `Amb` nodes at once; its `amb_resolution` rows name the readings it ruled out and those it chose |
| `inspect` | the attributes `--dump-attrs` and the LSP ask for |
| `final` | the evaluation itself (JIT) |
| `aot` | `langwb build` |

Run `outcome` is `ok`, `failed`, or `pass-cap` (IFA stopped at its pass limit).

### Ambiguity resolution (`amb_resolution`)

| Tier | Where | Outcomes |
|---|---|---|
| 1 | inside DParser, before an `Amb` node exists | recorded in `parse_choice`, not here |
| 2 | syntax-stage expansion: alternatives that fail to expand are pruned, identical ones merged | `survived`, `failed` (with its first error), `duplicate` |
| 3 | an IFA probe per remaining alternative, or a batch of `exclusive` ones | `valid`, `invalid` (with the type error), `unreached` (an `exclusive` ambiguity in code the program never reaches, such as a library function it does not call: never analyzed or compiled, so its first reading stands) |

### Tier-1 decisions (`parse_choice.kind`)

| Kind | Meaning |
|---|---|
| `rule-priority` | a derivation not made: its first or last child's rule priority or associativity may not appear there (`child` is `left` / `right`) |
| `operator-priority` | a reduction not made: it violates an operator's priority |
| `deep-priority` | of two derivations of a span, the one with lower priorities lost |
| `greediness` | of two, the less greedy lost |
| `height` | of two, the deeper tree lost |
| `stack-priority` | a parse with a lower-priority operator on top was dropped |

### Clone decisions (`clone_decision`)

`strategy` is `value-split-{let,record,def}` (one clone per tuple of
constant or type arguments, `keys`) or `contour-{let,record,def}` (one clone
per IFA contour), or `amb-call-site` (Tier 3 cloned a function per call
site because an ambiguity in it had no reading valid for every call; Step
16 W5). `outcome` is `cloned` or `declined`; `reason` says why
not (no constant tuple, one tuple for every call site, contours that expand
alike, a contour that failed to expand, no call site reaching a single
group).

### Interface names (`interface_name`)

| Column | Values |
|---|---|
| `kind` | `primitive`, `macro`, `syntax extension`, `literal` (`true` / `false`), `constructor of <T>` |
| `phase` | for a primitive: `run time`, `syntax` (macro, check, hook and `for_syntax` bodies), `analysis` (analysis macro and check bodies), `transfer` (`prim … transfer` bodies) |
| `origin` | the defining `.lang`'s path (the last `.lang` to declare the name), `minilang` (minilang's library), or NULL (the workbench) |

## 8. The record

Schema version 0 (`meta.schema_version`). Ids are local to the record. A
column described as JSON holds a JSON array as text. "NULL" in a description
means the column is NULL in that case.

### Joining

- `module.id` is referenced as `module_id` everywhere, and as
  `imported_id` / `importer_id`.
- A **node row is one occurrence** of a syntax object in one recorded tree
  (`occ_id`). The same syntax object (`syntax_id`, its `SyntaxObj::node_id`)
  can occur in several trees: in the parse, in a step, after the syntax stage. Join
  on `syntax_id` to follow it; `attr` and `amb_resolution` use it.
- Scopes: `node_scope` joins `node.occ_id` to `scope.id`.
- Runs: `attr.run_id`, `analysis_pass.run_id`, `amb_resolution.probe_run_id`
  and `clone_decision.probe_run_id` are `analysis_run.id`.
- Interfaces: `module_interface` joins `module.id` to `interface.id`, and
  `interface_name.interface_id` to `interface.id`.

### Tables

**`meta`** (`key`, `value`): `schema_version`, `argv` (the command line),
`started` (UTC, ISO 8601), `result` (`ok` / `failed`).

**`module`**: one row per module the evaluation read: the entry (id 0), its
imports, and each `.lang` it loaded.

| Column | |
|---|---|
| `id` | 0 is the entry module, then modules in the order they were first read |
| `path` | the file (canonical for imports and `.lang`s); empty for `-e` |
| `lang` | the module's `#lang`; for a `.lang`, its parent language |
| `scope_id` | the module's scope; NULL for a `.lang` |
| `cached` | 1 for a `.lang` an earlier evaluation in the same process loaded: no source or forms |
| `cache_key` | a hash of its text, `#lang` snapshot and imports' keys (recorded, not yet used) |

**`module_import`** (`importer_id`, `imported_id`, `seq`): import edges in
order; a module imported twice has two importers.

**`source`** (`module_id`, `text`): each module's text.

**`form`**: each top-level form of each module, in order.

| Column | |
|---|---|
| `form_index` | 0-based within the module |
| `kind` | §7 |
| `line`, `col` | where it starts (1-based line, 0-based column) |
| `text` | its text |
| `parsed_occ` | the root of its `parsed` tree (statements and expressions) |
| `amb_count` | `Amb` nodes in its parse |
| `imported_id` | for `import` and `lang`: the module it names |

**`grammar_rule`** (`module_id`, `form_index`, `op`, `production`, `rhs`):
what each declaration did to the grammar: `op` is `add` (`rhs` is the rule),
`clear`, or `reserve` (`rhs` is the word).

**`parse_choice`**: Tier-1 decisions, one per distinct decision while
parsing a recorded form (including `using syntax` bodies).

| Column | |
|---|---|
| `module_id`, `form_index` | the form |
| `kind` | §7 |
| `kept`, `kept_rule`, `kept_index` | the production that won (for `rule-priority`: the child that could not appear there), its rule text and index |
| `dropped`, `dropped_rule`, `dropped_index` | the derivation not made, or that lost |
| `kept_priority`, `dropped_priority` | the priorities that decided |
| `child` | `left` / `right`, for `rule-priority` |
| `line`, `col`, `end_line`, `end_col`, `text` | the span, in the module's coordinates |

**`node`**: every recorded tree, node by node.

| Column | |
|---|---|
| `occ_id` | this occurrence |
| `syntax_id` | the syntax object |
| `stage`, `step_id` | §7; `step_id` only for `step` trees |
| `module_id` | for `parsed` and `step` trees |
| `kind` | the core form (`binop`, `call`, `lambda`, `let`, `amb`, …), or `terminal` |
| `symbol` | the grammar symbol |
| `text` | terminals only |
| `file`, `line`, `col`, `end_line`, `end_col` | source location |
| `parent_occ`, `child_index` | the tree; NULL parent at a root |
| `derived_from_occ` | for a node a macro step introduced: the step's call |
| `origin_macro` | the macro whose template produced it |

**`node_scope`** (`occ_id`, `scope_id`): each node occurrence's scope set.

**`scope`** (`id`, `kind`, `step_id`): every scope the evaluation allocated;
`step_id` is the macro step that allocated an intro scope.

**`expansion_step`**: every macro and hook step, in order.

| Column | |
|---|---|
| `id`, `phase`, `kind`, `macro`, `outcome` | §7 |
| `before_occ`, `after_occ` | the call's tree and its rewrite (NULL unless `rewrote`) |
| `intro_scope`, `def_scope` | the step's introduction scope and the macro's definition scope |
| `parent_step` | the step whose macro ran this one (`syntax_expand`), else NULL |
| `module_id` | the module being expanded |

**`amb_resolution`** (`amb_syntax_id`, `tier`, `alt_index`, `outcome`,
`reason`, `probe_run_id`): Tiers 2 and 3 (§7). `amb_syntax_id` is the `Amb`
node's `syntax_id`; `alt_index` is 0-based; `reason` and `probe_run_id` are
for Tier 3.

**`analysis_run`**: every IFA run, in order.

| Column | |
|---|---|
| `id`, `purpose`, `outcome` | §7 |
| `passes`, `ms` | FA passes and wall time |
| `module_id` | the module that defined what it compiled (a `.lang`'s macros and hooks stay the `.lang`'s); NULL for whole-program runs |
| `liveness_computed` | 0: the run failed before liveness, so everything recorded counts as live |
| `summary_json` | IFA's explorer document without its passes |
| `codegen` | the LLVM IR generated from the run |

**`analysis_pass`** (`run_id`, `pass`, `summary_only`, `keyframe`,
`summary_json`, `delta_json`): one row per FA pass of every run. Passes are
IFA's `delta-v1` encoding: only what changed, unless `keyframe`;
`summary_only` passes keep counts and events only. Every pass of every run is
kept.

**`attr`** (`run_id`, `syntax_id`, `types`, `constant`, `monomorphic`,
`fields`, `contours`, `binder`, `live`, `targets`): IFA's attributes for
each analyzed node, for the runs the analysis stage and the checks read (`syntax_stage`,
`clone-round <n>`, `analysis-round <n>`, `check-split-round <n>`) and
`inspect`. `types` and `fields` are JSON; `constant` is an `int64`
constant, a `float64` constant (a REAL, `typeof(constant) = 'real'`) or
NULL; `binder` is the `syntax_id` of the binding a reference resolves to.
`live` (Step 14) is 1 when some value of the node is used, 0 when none is
(`analysis_is_live`), NULL for a node IFA tracks no value for (a literal,
a plain reference); `targets` (Step 14) is, for a call, the JSON list of
the functions it may reach, by IFA's function names (the names a function
value has in `types`; `analysis_call_target_count`,
`analysis_call_target_is`), else NULL. The page shows them as **used**
and **calls**.

**`param_mode`** (`run_id`, `syntax_id`, `function`, `contour`, `param`,
`name`, `mode`, `returns`, `reason`, `site_syntax_id`, `site_line`,
`site_col`) (Step 17 M2): for a node where a function is written, what each
of its contours does with each parameter (`analysis_param_mode`): `mode`
is `read`, `write` or `keep`, NULL for a parameter that can't hold a record
(only functions with one that can are recorded); `returns` when its value
may be the result; `reason` and the site that made the mode. The source
page shows them under **Parameter modes**, for the module and for the node
clicked.

**`clone_decision`** (`id`, `strategy`, `function`, `call_sites`, `groups`,
`redirected`, `outcome`, `reason`, `keys`, `clone_names`, `probe_run_id`):
§7. `keys` and `clone_names` are JSON.

**`diagnostic`** (`id`, `severity`, `code`, `file`, `line`, `col`,
`end_line`, `end_col`, `message`, `notes`): every diagnostic, as reported.
`notes` is JSON.

**`interface`** (`id`, `language`, `explicit_names`, `explicit_decls`,
`allowed_decls`): one per distinct language interface. `language` is the
`.lang`'s name, `minilang` for the default workbench, or empty for the bare
one; `explicit_names` is 1 with a `provide`; `explicit_decls` is 1 with
`allow declarations`, and `allowed_decls` (JSON) lists them.

**`interface_name`** (`interface_id`, `name`, `visible`, `canonical`,
`kind`, `phase`, `origin`): every name the language and the workbench define
when a program module starts. `name` is the language's name for it;
`visible` is what programs write, or NULL when it is hidden from them;
`canonical` is the registered primitive an alias stands for, else NULL.
`kind`, `phase`, `origin`: §7.

**`module_interface`** (`module_id`, `interface_id`): the interface each
program module sees. A single expression (no `#lang`, no declarations) is
module 0 and sees its workbench's.

Indexes: `node (syntax_id)`, `node (parent_occ)`, `node (stage, step_id)`,
`node_scope (occ_id)`, `node_scope (scope_id)`, `attr (syntax_id, run_id)`,
`analysis_pass (run_id, pass)`.

## 9. Querying

`langwb explore --query` runs one or more statements, read-only; the
`sqlite3` shell works on a record too. The examples use
`examples/minilang/contour_spec.ml` recorded into `cs.db`:

```bash
./langwb explore --record cs.db examples/minilang/contour_spec.ml
```

**The analysis runs:**

```bash
$ ./langwb explore --query "select id, purpose, outcome, passes from analysis_run" cs.db
0|syntax_stage|ok|3
1|clone-round 1|ok|2
2|final|ok|2
```

**What the analysis stage cloned:**

```bash
$ ./langwb explore --query "select function, strategy, outcome, keys from clone_decision" cs.db
sum_rec|contour-let|cloned|[]
sum_rec|value-split-let|cloned|["T:record { x, y };","T:record { a, b };"]
pow2|value-split-let|cloned|["C:3;","C:4;","C:1;"]
```

**Macro steps by macro and outcome:**

```sql
select phase, kind, macro, outcome, count(*) from expansion_step
group by phase, kind, macro, outcome;
```

**What a macro step introduced** (nodes carrying its intro scope):

```sql
select n.symbol, n.text from expansion_step s
join node n on n.occ_id in (select occ_id from node where stage = 'step' and step_id = s.id)
join node_scope ns on ns.occ_id = n.occ_id and ns.scope_id = s.intro_scope
where s.id = 1;
```

**Where one parsed node went** (every occurrence of its syntax object):

```sql
select n.stage, n.step_id, n.occ_id from node p
join node n on n.syntax_id = p.syntax_id
where p.stage = 'parsed' and p.text = 'pow2' and p.line = 9 order by n.occ_id;
```

**IFA's types for an identifier, per run:**

```sql
select a.run_id, a.types, a.constant, a.contours from attr a
join node n on n.syntax_id = a.syntax_id and n.stage = 'parsed'
where n.text = 'p' order by a.run_id;
```

**How the parser grouped an expression** (Tier 1):

```bash
$ ./langwb explore --record pc.db -e '1 - 2 - 3 * 4'
$ ./langwb explore --query "select kind, child, text from parse_choice" pc.db
rule-priority|right|1 - 2 - 3
rule-priority|left|1 - 2 - 3 * 4
rule-priority|left|2 - 3 * 4
rule-priority|right|1 - 2 - 3 * 4
```

**A failed evaluation:**

```sql
select severity, line, col, message from diagnostic;
select id, purpose, outcome, liveness_computed from analysis_run;
```

**What a language hides, by phase:**

```sql
select coalesce(phase, kind), count(*) from interface_name
where visible is null group by 1;
```

**The names a language renames:**

```sql
select visible, name from interface_name where visible != name;
```

**Comparing two records** (`attach` works on the read-only connection):

```sql
attach 'other.db' as b;
select purpose, passes from analysis_run except select purpose, passes from b.analysis_run;
```

## 10. Related environment variables

These work on any `langwb` evaluation, without a record:

| Variable | Effect |
|---|---|
| `LANGWB_IFA_RUNS=1` | Prints a line per IFA run to stderr (`ifa-run <n> <label> ok\|failed passes=<p> ms=<t>`) and, at exit, the collector's totals. |
| `LANGWB_IFA_RUNS_JSON=<dir>` | Also writes each run's IFA explorer data to `<dir>/run-<n>.json`. |
| `LANGWB_RECORD_TRACE=<file>` | Writes a text trace of the stages (modules, forms, trees, runs, clone decisions) to `<file>`; the goldens use it. Ignored while recording into a database. |

## 11. Cost

Recording costs up to about 12% of an evaluation, and every pass of every
run is kept: `wordcount.mlite`'s record is about 5 MB, `expr_eval.mlite`'s
about 7 MB (measurements in [STEP13_EXPLORER.md](STEP13_EXPLORER.md) §7). A
recorded evaluation always runs the syntax-stage analysis, so its record can show
one more `syntax_stage` run than `LANGWB_IFA_RUNS=1` reports for the same program.

## 12. Limits

- **One evaluation per record.** Two versions of a program or a `.lang` are
  two records; there is no diff page yet (`attach` in §9 compares them).
- **IFA's data stays in IFA's JSON** (`summary_json`, `analysis_pass`), not
  in tables; IFA's page renders it.
- **IFA's call-graph view loads cytoscape and elkjs from a CDN.** Offline it
  shows a fallback; its other views and every langwb page work.
- **The editor doesn't read the record.** The LSP keeps its own index, and
  editor and explorer don't link to each other yet.
- **Rule text in Tier-1 decisions** is DParser's (`expr '-' expr $left 3`),
  not the `.lang`'s `left(3)` spelling.
- **The `.lang` name marking is lexical** (Source page): a local binding
  that shadows a workbench name is still underlined.
- **Steps outside the evaluation's expansion** aren't recorded: the
  expansions that compile a macro's own body or a `comptime` use their own
  scope allocator. Their IFA runs are recorded.
- **Cached `.lang`s** have no source in the record: in one process (an
  embedder, the LSP) only the first evaluation that loads a language records
  it. The CLI starts a fresh process, so its records always have them.

## 13. Troubleshooting

| Symptom | Cause |
|---|---|
| `cannot listen on port 8417` | Another server has the port: pass `--port 0` or another port. |
| `not a database` with `--serve` | The file isn't a record; drop `--serve` to evaluate it. |
| `attempt to write a readonly database` | `--query` is read-only; copy the record and use `sqlite3` to change it. |
| A page says `cannot load data/<name>.js` | An export is incomplete, or a module, step or interface id in the URL doesn't exist. |
| The Source page shows no tree for a form | Declarations have no parse tree; only statements and expressions do. |
| A node has "No attributes recorded" | Attributes are kept for the runs the analysis stage reads (`syntax_stage`, `clone-round <n>`, `analysis-round <n>`) and `inspect`, and only for what IFA analyzed there: not every node of the parse (a callee naming a primitive, code the syntax stage rewrote away) has a counterpart. |
