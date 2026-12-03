# The Explorer: Seeing What the Compiler Did

`langwb explore` runs a program once and records everything the workbench
did with it: how each form parsed and why, every macro step with the scopes
it added, every IFA run and what it inferred, what Stage 1 rewrote and
cloned, and what the program's language let it name. It then serves pages
over that record, the workbench's counterpart to Racket's macro stepper.

This guide shows how to use it. The
[reference manual](EXPLORER_REFERENCE.md) lists every option, page, table
and column.

---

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

`sum_fields` and `pow_opt` are Stage-1 macros: they rewrite code using what
IFA found out about it. `sum_fields(p)` needs to know `p`'s record shape, and
`pow_opt(2, n)` unrolls the power when `n` is a known constant. Neither is
known inside one shared function body, so Stage 1 clones `sum_rec` and
`pow2`. The explorer shows each part of that.

**Overview.** One module, 8 macro steps, 3 analysis runs, 3 clone
decisions, no diagnostics.

**Analysis runs.** Why IFA ran each time:

| # | purpose | passes |
|---|---|---|
| 0 | `stage0` | 3 |
| 1 | `clone-round 1` | 2 |
| 2 | `final` | 2 |

Run 0 analyzed the program after Stage 0, for Stage 1 to read. Run 1
re-analyzed it after one round of cloning. Run 2 is the evaluation. Each row
opens IFA's own explorer for that run: its functions, contours, types, each
FA pass and the generated LLVM IR.

**Stage 1.** The clone decisions:

| function | strategy | outcome | tuples / clones |
|---|---|---|---|
| `sum_rec` | `contour-let` | cloned | `__c_sum_rec_0`, `__c_sum_rec_1` |
| `sum_rec` | `value-split-let` | cloned | `T:record { x, y };` `T:record { a, b };` |
| `pow2` | `value-split-let` | cloned | `C:3;` `C:4;` `C:1;` → `__c_pow2_0` … `__c_pow2_2` |

`pow2` was split by the constant each call passes (3, 4, 1); `sum_rec` by
the record type each call passes. Below the table are the Stage-1 rewrites,
then the final program tree.

**Macro steps.** Step 3 is `pow_opt` with outcome `declined`: in `pow2`'s
one body, `n` has no constant, so the macro left the call alone. Steps 6–8
are `pow_opt` again, `rewrote`, once in each clone, where IFA knows `n`.
Select one: the middle pane is the call, the right pane its rewrite, and the
highlighted nodes carry the step's intro scope, so you can see which code
the macro's template introduced and which it spliced in from the call.

**Source.** Click `p` in `fn(p)`. "Where it went" lists every tree the same
syntax object appears in: macro steps, the Stage-0 program, the final
program. "What IFA found" shows run 0's types for it, `record { a, b }` and
`record { x, y }` over 2 contours: the reason Stage 1 cloned `sum_rec`.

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

**Analysis runs.** After the batches come `stage0`, `stage1-round 1`,
`stage1-round 2` and `final`. Calc's operators are Stage-1 macros
(`qtimes`, `qdiv`, `qplus`, …) that see each operand's type and write
number or quantity arithmetic. Stage 1 runs in rounds with an analysis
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
`rewrote` are badged). `declined` means the macro returned its input: a
Stage-1 macro usually declines because IFA had no constant or single type
for an argument. Check that argument in **Source** under "What IFA found",
for the `stage0` and `clone-round` runs. `failed` means the macro raised an
error; the **Overview** lists the diagnostic.

In SQL:

```sql
select id, phase, macro, outcome from expansion_step where outcome != 'rewrote';
```

### Where did this piece of code end up?

In **Source**, click it. "Where it went" lists every step tree, the Stage-0
program and the final program that contain the same syntax object, with
links to the steps. "Only in the parse" means Stage 0 rewrote it away. A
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
  the [reference manual §8](EXPLORER_REFERENCE.md#8-the-record); tests and
  agents query it with `--query`.
- **The pages** are a small app (`src/explore/site/`) that loads data
  files the server generates from the record on demand
  (`src/workbench/explore_site.cc`), plus IFA's own explorer page per run.
- **Recording** is a `CompileRecorder` (`src/workbench/compilation.h`)
  attached to one evaluation; it observes the stages and changes no
  result. Without it, an evaluation pays one pointer test per hook.
- **Design and history**: [STEP13_EXPLORER.md](STEP13_EXPLORER.md); the
  interface view: [STEP15_LANGUAGE_INTERFACE.md §11](STEP15_LANGUAGE_INTERFACE.md).
