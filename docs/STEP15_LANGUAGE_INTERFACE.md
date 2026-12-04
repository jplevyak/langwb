# Step 15 — A Language's Interface: What Its Programs Can Name and Declare

> **Goal:** let a language designer decide which names and which
> declarations the programs written in their language can use, without
> taking anything away from the language's own implementation. Along the
> way, give the workbench's primitives names that read as what they are.
>
> **Status: implemented (M0–M5): §4 phase separation, §5 naming, §2
> `provide`, §3 `allow declarations`, §6 minilang's library, the
> tutorial's step 8 and the README. The old names are retired (§5.5).
> §10 records the fixes from the 2026-11-30 review; §11 the explorer's
> interface view. Still planned: LSP hover on workbench names in `.lang`
> files (§2.4, §5.2).**

---

## 0. The Problem

A `.lang` file defines a language: grammar, macros, checks, primitives.
Programs written in it (`#lang mlite`) should see that language. Today they
see the whole workbench, in three layers, all checked on MLite (step 7 of
the [tutorial](TUTORIAL.md)):

| Layer | What every program can use | Evidence |
|---|---|---|
| **Declarations** | All 14 declaration forms: `grammar`, `prim … c_call`, `hook`, `for_syntax`, `macro` / `form_macro` / `analysis_macro` / `analysis_form_macro`, `syntax_rule`, `syntax_ext`, `check`, `import`, `export`, `type` | `prim getpid_ c_call "getpid" transfer => fa_emit_i64(); getpid_() > 0` is `true`: any program can call any C function |
| **The compile-time API** | 41 functions (`stx_*` ×25, `attr_*` ×11, `fa_*` ×5) registered alongside the run-time primitives | `stx_call()` and `attr_const_i64(3)` evaluated to `0` at run time, without an error (an error since M0, §4) |
| **Run-time names** | About 20 workbench primitives, and every name minilang defines: its demo primitives (`head`, `tail`, `nil`, `cons`, `list_len`, `clamp`, `if_const`, `sum_fields`, …) and its C++ macros (`with_tmp`, `pow_opt`, `comptime`, …), plus internals (`__wb_is_variant`, `__wb_variant_field`, `wb_match_fail`) | `head(cons(1, nil()))` is `1` in MLite; `with_tmp(7, tmp + 1)` tries to expand and fails on a minilang template |

Two things already work as they should:

- **A language's compile-time helpers stay private.** `for_syntax cat3`
  is not visible to MLite programs (`unbound identifier 'cat3'`).
- **A language's templates resolve names at the language** (since
  `06181333`). Each module wraps its language's macros with a fresh
  *language scope* (`Workbench::lang_scope_`, `ScopeKind::Lang`), which the
  program's own identifiers do not carry. A program's `fun println` no
  longer captures `println` in a template.

The language scope is what makes this step cheap. An identifier that carries
it was written by the language; one that doesn't was written by the program.
The resolver can give the two different views of the namespace.

### Why not delete the primitives once the language is defined?

The language keeps running after its `.lang` file ends. Its macros, checks
and transfer functions run while each *program* compiles, and they call
`stx_*`, `__wb_is_variant` and `println`. Deleting them would break the
language. What a designer needs is control over **visibility**: the program
sees a chosen subset, and the language sees everything.

The point where the language is "fully defined" already exists: a program
starts from the snapshot taken when its `.lang` finishes loading
(`Workbench::lang_snapshot`). The proposals below are declared in the
`.lang` and applied at that boundary, to programs only.

---

## 1. Principles

1. **The language and its programs see different namespaces.** The
   language (its templates, macro and check bodies, transfer functions)
   sees the whole workbench. A program sees what its language provides,
   plus its own definitions and imports.
2. **Visibility, not deletion.** Nothing is unregistered.
3. **Opt-in, compatible by default.** A language that declares nothing
   behaves exactly as today. Existing `.lang` files and tests keep working.
4. **Declared in the `.lang`, applied to programs.** A `.lang` that builds
   on another (`#lang step6` at the top of `step7.lang`) is a language, not
   a program. It sees everything its parent sees and inherits the parent's
   interface as a starting point.
5. **One mechanism for names.** Primitives, macros, constructors, `true` /
   `false` and syntax extensions are all names, and are all provided the
   same way.
6. **Scopes, not spellings.** Who wrote an identifier (the language or the
   program) decides what it can see. Workbench names carry no sigil or
   prefix to mark them; the language scope already does (§5.2).

---

## 2. Proposal B: `provide` — The Names a Program Sees

### 2.1 Syntax

```text
provide println, print;
provide string_concat as concat, int64_to_string as show;   # renaming
provide true, false;
provide fast_pow, Option, power;      # a macro, a type (its constructors), a syntax_ext
provide inherited;                    # the parent language's interface
provide none;                         # an empty interface
```

- `provide` is a `.lang` declaration. A language may have several; they
  accumulate. `provide none;` declares an empty interface (for a pure
  calculus language that exposes no workbench names at all).
- A language **without** `provide` passes on its parent's interface. The
  root (minilang) provides the workbench's run-time primitives and
  minilang's demo library (§6), which is today's behaviour.
- A language **with** `provide` has an explicit interface: exactly the
  listed names, plus its parent's if it says `provide inherited;`.
- Listing a name provides whatever the `.lang` sees under it: a primitive,
  a macro, a type, a syntax extension, or a `prim` the `.lang` declares.
  When the `.lang` defines its own `println`, `provide println;` provides
  that one, not the workbench's.
- `as` renames. With `provide string_concat as concat;` the program writes
  `concat("a", "b")`, and the language's own templates keep writing
  `string_concat`.
- Providing a type (`provide Option;`) provides all of its constructors, as
  `export T;` does for modules. Constructors can also be listed (and renamed
  with `as`) one by one.

MLite keeps the names its programs use today. The workbench's names change
in §5; MLite's do not, because `as` maps them:

```text
provide print, println, true, false,
        string_concat as str_concat, string_length as str_len,
        string_slice as str_slice, string_equal as str_eq,
        int64_to_string as int_to_str, string_to_int64 as str_to_int,
        abs_i, clock_ticks, exit_with,
        fast_pow, power;
```

Its programs (`examples/mlite/`, the tutorial's `.mlite` files) don't
change. Whether MLite drops the abbreviations is MLite's choice, not the
workbench's (§9.3).

(`abs_i`, `clock_ticks` and `exit_with` are the C `prim`s `mlite.lang`
declares for its programs and `std/assert.mlite`. `mlite_version` is bound
by `mlite.lang`'s `module_begin` hook as a lexical `let` binding, so it
needs no `provide`.)

### 2.2 What is affected, and what is not

| Kind of name | Under an explicit interface |
|---|---|
| Workbench primitives (`println`, `string_concat`, …) and `.lang` `prim`s (`abs_i`, …) | only if provided (a `.lang`'s helper `prim`s stay private unless listed) |
| Call macros (`fast_pow`, minilang's `with_tmp`, `pow_opt`) | only if provided |
| Constructors of types the `.lang` declares | only if provided |
| `true`, `false` | only if provided (so a language can spell them `yes` / `no`) |
| Syntax extensions (`using syntax power`) | only if provided (this also stops `using syntax` loading arbitrary `.lang` files from disk) |
| The compile-time API (`syntax_*`, `analysis_*`, `transfer_*`, `grammar_add_rule`) | never at run time (§4); in a program's own declaration bodies only where §3 allows them |
| Lowering primitives (`variant_matches`, `variant_field`, `match_failure`, `equal`, `not_equal`) | like the other workbench primitives: language code always; a program only if provided (in a language without `provide`, such as minilang, every program sees them). The lowering's internal spellings (`wb_eq`, `__wb_is_variant`) resolve only in the workbench's own templates (§5.5) |
| Generated compiler symbols (`__wb_fn_N`, `__wb_deffn_*`, `__wb_recfn_*`) | never written; mapped back to source names in diagnostics |
| The program's own definitions, its imports, the constructors it imports | always (they are the program's) |
| Grammar productions and the form macros keyed on them | unaffected: syntax is controlled by the grammar |
| `check`, hooks | hooks and core `check`s are not names; `check call f` skips calls through a parameter named `f` and follows `provide f as g` |

### 2.3 The resolution rule

Lexical bindings come first, as today: a program's parameter, `let`, `def`
or `fun` shadows a provided name of the same spelling, including a
provided call macro (§9.6). When a name has no lexical binding and would
fall back to the workbench, the resolver decides by the identifier's
scopes:

1. If it carries a **language scope** (`ScopeKind::Lang`), it was written by
   the language (a `.lang` macro template, hook, or a body run on the
   language's behalf). It sees the language's own declarations, then the
   whole workbench, plus the language's primitive aliases (§5.2). Use-site
   syntax spliced into a template loses the language scope in the hygiene
   flip, so a program can't reach a hidden primitive by passing
   `syntax_form()` as a macro argument. `syntax_unhygienic_identifier(name)`
   also omits the language scope, so the identifier it makes resolves in
   the user's module as intended.
2. Otherwise, if it carries a **module scope**, it belongs to that module and
   sees that module's language's `provide` interface, with renames mapped to
   the canonical name before lookup.
3. Otherwise (for example, a single-expression evaluation without `#lang` on a
   workbench with a loaded language, or `--repl`), it sees the active
   workbench's language interface, never an unrestricted fallback.
4. A name that is not visible is reported as an ordinary unbound identifier.
   The message never names hidden workbench or minilang names. It may
   suggest a close match among the names the program *can* see (§9.2):

```text
<input>:3:0: error: unbound identifier 'str_lenn'
<input>:3:0: note: did you mean 'str_len'?
```

### 2.4 Where it is enforced

All of these already run with the identifier's scopes in hand:

- `src/ifa_bridge/bridge.cc` `resolve_node` and `lower_expr`: the fallback
  to `true` / `false` (Ident, now routed through the interface rather than
  hardcoded before primitive lookup), constructors (`visible_to`), primitives
  (`prims->has`), and the `variant_matches` / `variant_field` special
  cases. Compiler-generated references (the `==` lowering to `equal`, today
  `PrimRegistry::active()->has("wb_eq")`) go to the registry directly, not
  through name resolution, so a program's own `fun equal` can't capture
  them.
  - **`.lang` ADTs and `variant_matches`:** `decl_type` stamps
    `AdtDef::origin_module` with `defining_module_`, so importing modules
    do not mistake a `.lang`'s ADT for their own (done since `4428121f`).
    Unprovided `.lang` ADTs
    are visible only to the language scope. Because a `.lang`'s `case`
    macro emits `variant_matches` with the language scope,
    `variant_matches` checks pattern constructor visibility against the
    module's interface (or the pattern node's scopes), unless the call came
    from a `.lang` macro matching its own internal type.
- `src/macro/expander.cc` `MacroExpander::find_call_macro`: after checking
  lexical shadowing (`env` / `attrs`), maps non-language-scoped callees
  through the module's interface; a call to an unprovided macro is an
  ordinary (unbound) call. At module top level, a `fun f` binds `f` before
  its body is expanded, so its own recursive calls aren't taken as a
  same-named macro (done since `37171fca`; the 2026-11-29 review, §2.1).
- **`.lang` hooks and `using syntax`:** `rescope_lang_macros` wraps `.lang`
  hooks (`datum`, `app`, `field`, `record`, `module_begin`) with the
  language scope alongside `.lang` macros, so hook templates carry it, and
  a `.lang` loaded by `using syntax` gets the language scope too (both done
  since `6625be37`). In
  `init_using_syntax_hook`, under an explicit interface,
  `using syntax <name>` resolves `<name>` only against provided (or
  module-declared/imported) `syntax_ext`s and does not fall back to loading
  `<name>.lang` from disk. When `<name>.lang` *is* loaded (in a language
  with no explicit interface), its macros get a fresh language scope.
- `Workbench::run_static_checks`: `check call <name>` skips calls through a
  function parameter (resolved with `attrs.binder_of`; done since `64ae058a`)
  and will match `<name>` through the canonical target when renamed via
  `provide ... as`. A `let`-, `def`- or `fun`-bound `<name>` is a definition
  of it and stays checked.
- The LSP's hover and definition index (`src/workbench/lsp.cc`): a provided
  name shows its canonical one ("`str_len`: workbench primitive
  `string_length`, provided by mlite"). *Planned:* in `.lang` code, hover
  labels every workbench name ("workbench primitive, compile time"); this
  is how a reader will tell primitives apart, instead of a sigil.

The evaluation keeps one table, from module scope to interface, plus the set
of language scopes (and the active entry interface for scope-0 single
expressions). Both are known when each module starts:
`rescope_lang_macros` allocates the language scope, and `begin_entry` /
`import_module_file` allocate the module scope. The interface itself, a name
map plus the allowed declarations of §3 and the primitive aliases of §5.2,
lives in the language's snapshot `Workbench`, with the rest of the language.

### 2.4.1 Implemented (M2)

- **The interface** (`Workbench::LangInterface`): `provide` lines build it
  while a `.lang` loads; the first in a file starts the file's own
  interface, and a file without one passes on its parent's. So a `.lang`
  built on MLite that adds macros must provide them
  (`provide inherited, fact5, twice;`), or its programs don't see them.
  Providing a type provides its constructors; constructors and types
  can't be renamed yet (an error says so). Unknown names are an error.
- **The module view** (`ifa_bridge::ModuleView`): when a module starts
  (`rescope_lang_macros`), its language's interface plus a snapshot of every
  name the language and the workbench define at that point
  (`language_names`) is installed in the registry by module scope. A
  snapshot name is hidden from the module's program code unless provided;
  names the program adds later (definitions, imports, `prim`s, `type`s)
  aren't in it. An imported module's views, language scopes and `use
  primitive` aliases join its importer's registry (`merge_language_info`),
  because the entry's registry lowers every module's code; this also fixes
  M1's `use primitive` for imported modules.
- **Resolution** (`fallback_name` in `bridge.cc`) covers primitives,
  constructors, `true` / `false` (renamable: `provide true as yes`) and the
  ADT helpers, in both `resolve_node` and `lower_expr`. The expander's call
  macro lookup has the same filter (`MacroExpander::Interface`).
  `using syntax` resolves only provided extensions (under their provided
  names) and the program's own, and loads no `.lang` from disk.
  `check call` follows renames.
- **Diagnostics:** an unbound name gets "did you mean" from names the
  identifier can see only. A type error names a primitive as the program
  does (`invalid argument to 'str_concat'`).
- **Tooling:** `langwb --print-interface <lang>`, and LSP hover on a
  provided name ("`str_concat`: primitive `string_concat`, provided by
  mlite").
- **MLite** provides its names (tutorial `step8.lang`, and the end of
  `mlite.lang`); `tutorial_step8_is_mlite` replaces `step7_is_mlite`.
- **Open:** constructor names in `case` patterns are not checked against
  the interface: a `.lang` macro passes them to `variant_matches` as
  strings, without the user's scopes, so a program can match (not build)
  an unprovided constructor.

### 2.5 Phase 1 inside a program

A program that is allowed to declare macros (§3) writes compile-time code.
Its bodies need the compile-time API: a `macro` body calls `syntax_form()`.
The rule is that **a declaration's body sees the API its declaration kind
needs**:
- `macro` / `form_macro` / `hook` / `for_syntax`: `syntax_*` (and
  `grammar_add_rule` only when `grammar` is in `allow declarations`);
- `analysis_macro` / `analysis_form_macro` / `check` (and `for_syntax` helpers):
  `syntax_*` and `analysis_*`;
- `prim … transfer`: `transfer_*` (and pure run-time primitives).

A `syntax_rule` template (and `comptime(...)`, which evaluates a run-time
expression early at phase 0) sees the program's interface, as ordinary code
does. Allowing a declaration kind is what grants its API.

---

## 3. Proposal C: `allow declarations` — What a Program May Declare

### 3.1 Syntax

```text
allow declarations import, export, type, syntax_rule;
allow declarations inherited;      # the parent language's set
allow declarations none;           # a sealed expression/script language: no declarations
```

The same inheritance applies as for `provide`. Without the declaration, a
language passes its parent's set on, and the root allows everything (today).
Multiple `allow declarations` lines in one `.lang` accumulate.

| Kind | What it lets a program do |
|---|---|
| `import`, `export` | modules |
| `type` | algebraic data types |
| `syntax_rule` | hygienic template macros (both call and `syntax_rule form`) |
| `macro`, `form_macro`, `analysis_macro`, `analysis_form_macro` | procedural macros, selectable individually (grants the compile-time API, §2.5) |
| `for_syntax` | compile-time helpers |
| `check` | static checks |
| `grammar`, `syntax_ext` | changing the language's syntax (allowing `grammar` also permits `grammar_add_rule` in program macros) |
| `hook` | interposing on core forms |
| `prim` | binding C functions (an escape hatch to all of libc) |

`.lang` files are language definitions and are never restricted.
`provide`, `allow declarations` and `use primitive` (§5.2) are `.lang`-only
declarations.

### 3.2 Effect

For a program module whose language restricts declarations, the declaration
grammar (`decl_grammar_`, `Workbench::init_decl_grammar`) is built with only
the allowed heads. `decl_macro_head`'s `macro_kw` is limited to the allowed
subset of the four procedural macro keywords. When the allowed set is empty
(`allow declarations none;`), the declaration-prefix probe is skipped
altogether, rather than compiling an empty DParser grammar. A disallowed head
is **not detected at all**, so the language's own grammar decides what the
text means:

- **The words go back to the language.** `check`, `hook`, `macro`,
  `prim`, `grammar` and `type` become ordinary identifiers, or keywords of
  the language's own syntax. A language can then give `type` its own
  syntax: `datatype` lowered to the workbench's type declaration is a
  follow-up (§9.5).
- **The FFI escape hatch closes.** A program can't bind `system` unless its
  language allows `prim`.

If parsing then fails where a disallowed head would have matched, the error
gets a note:

```text
<input>:2:0: error: syntax error
<input>:2:0: note: 'prim' declarations are not available in mlite programs
```

### 3.3 MLite

MLite's stdlib uses `import`, `export`, `type` and one `syntax_rule`
(`ok_or`, `std/result.mlite`), and nothing else:

```text
allow declarations import, export, type, syntax_rule;
```

`assert`'s `exit_with` and `safe_div`'s check stay in `mlite.lang`, which
is unrestricted.

### 3.4 Implemented (M3)

- `allow declarations` builds the set like `provide` (the first in a `.lang`
  starts its own; `inherited`, `none`). When a program module of the
  language starts, `build_decl_grammar` makes its declaration grammar with
  only the allowed heads (`macro_kw` filtered keyword by keyword; with none
  allowed, `decl` matches nothing), and `compiled_decl_grammar` uses it
  outside `.lang` loading only, so `.lang` files are never restricted.
- When a program's top-level form fails to parse and the full declaration
  grammar would have matched a disallowed head, a note says so:
  `note: 'prim' declarations are not available in mlite programs`.
- MLite (tutorial `step8.lang`, `mlite.lang`) allows `import, export, type,
  syntax_rule`. `std/assert.mlite` is an ordinary MLite module, so
`exit_with` has to be provided to every MLite program for `assert` to call
it. That is a known leak until trusted modules exist (§9.5).

---

## 4. Prerequisite (Option A): Phase-Separate the Compile-Time API

Independent of B and C, and worth doing first. Mark each registered
primitive with the context it may be called in:

- **compile-time macro / check / hook / `for_syntax` only:** `syntax_*` (24
  names after dropping `stx_binding_eq`), `analysis_*` (11 names; calling
  `analysis_*` in a syntax macro, where no `AnalysisAttrs` exist, is also
  diagnosed rather than silently returning `0`), and `grammar_add_rule`
  (`src/ifa_bridge/meta_abi.cc`, which needs `g_meta_session`);
- **transfer body only (`prim … transfer`):** `transfer_*` (5 names);
- **both:** the run-time primitives (a `for_syntax` helper may call
  `string_concat`, and a `comptime(...)` expression may call any pure
  provided run-time primitive).

The lowering context records what it is lowering: `Phase0` for program code
and `comptime(...)` expressions, `MetaSyntaxStage` / `MetaAnalysisStage` for macro, check,
hook and `for_syntax` bodies, and `Transfer` for `prim … transfer` bodies. A
phase-0 use of a compile-time function (or a `transfer_*` call outside a
transfer body) is then an error, not a silent `0`:

```text
<input>:2:0: error: 'syntax_form' is a compile-time function: call it in a macro, check, hook or for_syntax body
```

This needs no design decision from a language designer, and §2.5 relies on
it.

**Implemented (M0)**, written with the names of the time (M5 renamed
them: `stx_*` is `syntax_*`, `attr_*` is `analysis_*`, `fa_*` is
`transfer_*`):

- `PrimitiveHandler::phase` (`PrimPhase`: `Any`, `Syntax` for `stx_*` and
  `grammar_add_rule`, `Analysis` for `attr_*`, `Transfer` for `fa_*`), set
  in `register_meta_abi_prims`.
- `ScopedLowerPhase` (`LowerPhase`: `Program`, `SyntaxStage`, `AnalysisStage`,
  `Transfer`) around each body's compilation: syntax macros and hooks,
  analysis macros and checks, and transfer bodies. Everything else, including
  `comptime(...)`, is `Program`. `resolve_node` rejects a primitive called
  outside its phase.
- A `for_syntax` helper is inlined into every body (`wrap_for_syntax_stx`),
  so its right-hand side may use the syntax and analysis API whichever body
  it lands in. A syntax macro or hook that reaches `attr_*` through such a
  helper is caught when it runs instead (`MetaSession::syntax_stage`):
  `'attr_const_i64' reads analysis results, which a syntax macro or hook
  doesn't have`.
- A helper may not call `fa_*` (§2.5).
- `stx_binding_eq` was dropped in M5 (it duplicated `stx_free_id_eq`).

---

## 5. Naming: Full-Word Stems, Told Apart by Scope

### 5.1 Problems with the names today

- **Six competing prefix / sigil schemes:** `stx_`, `attr_`, `fa_`, `str_`,
  `wb_` (`wb_eq`, `wb_ne`, `wb_result`, `wb_match_fail`), `__wb_`
  (`__wb_is_variant`, `__wb_variant_field`), plus DParser's `$left` /
  `$binary_op_left` priority modifiers inside `grammar` declarations next to
  `core(binop)`.
- **Abbreviated prefixes and words:** `fa_` (flow analysis) means nothing to a
  language designer, and stems compress `num`, `arg`, `const`, `loc`, `prop`,
  `id`, `eq`, `i64`.
- **Names that misdescribe:** `stx_call()` is the form being expanded, which
  for a form macro, check or hook is not a call; `stx_splice` replaces a
  placeholder; `stx_symbol_eq` tests which grammar production a node came
  from.
- **Predicates return `int64`**, so every test reads `== 1`
  ([FL-8](STEP11_DOGFOOD_LANG.md)).
- **Duplicates:** `stx_binding_eq` is `stx_free_id_eq`.
- **Collisions with the target language:** `.lang` macro bodies and templates
  are parsed with the *target language's own grammar*. A primitive whose
  name the target language reserves as a keyword (`print`, `result`) can't
  be written there.

### 5.2 Full-word stems, aliases for collisions, and `$`-free `grammar`

1. **Every workbench primitive has one full-word name, with no prefix.**
   `syntax_form`, `analysis_constant_int64`, `transfer_result_int64`,
   `grammar_add_rule`, `println`, `string_concat`, `variant_matches`,
   `variant_field`, `match_failure`, `equal`, `not_equal`, `result`, … (the
   tables in §5.4).
   - **Language code writes them as they are** (`syntax_form()`,
     `println(x)`, `variant_matches(…)`). They resolve to the workbench
     because the identifier carries the language scope (§2.3, rule 1).
   - **Programs don't see them** unless the language provides them (§2), so
     a program can name its own `result` or `syntax_form` freely, and a
     program's identifiers never capture the language's (§0, `06181333`).
   - **Precedence in language code:** lexical bindings (`let`, `fn`
     parameters, `syntax_rule` slots), then the language's own declarations
     (`for_syntax` helpers, `prim`s, macros), then the workbench. A `.lang`
     that defines its own `println` uses it in its own code and provides it
     with `provide println;`.
   - **Telling primitives apart** is the editor's and explorer's job, not
     the spelling's: LSP hover will label a workbench name ("workbench
     primitive, compile time"; planned), and the explorer marks it (§11).

2. **Aliases where a name collides.**
   ```text
   use primitive print as emit;          # this language also writes `emit` for the primitive
   use primitive prefix wb_;             # ... and `wb_<name>` for every primitive
   ```
   - `use primitive <name> as <alias>;` makes `<alias>` resolve to the
     workbench primitive `<name>` in language code. This is for a target
     language that reserves `<name>` as a keyword: its templates write
     `emit(x)` where `print(x)` wouldn't parse.
   - `use primitive prefix <p>;` does the same for every primitive at once
     (`wb_print`, `wb_syntax_form`, …), for a language that collides with
     many names. `<p>` is any identifier; it is not checked against the
     language's grammar, so a prefix the grammar can't lex as part of an
     identifier simply never matches.
   - **An alias wins** over any primitive of the same spelling in language
     code (`use primitive print as head` calls `print`, not minilang's
     `head`).
   - **Both are additive.** The full-word name still resolves wherever it can
     be written. A `.lang` built on this one inherits the aliases, and its
     parent's templates keep working unchanged. (All the macros of a
     language chain share one language scope per module, so the aliases are
     the language's, not one file's.)
   - When a template fails to parse at a primitive's name, the error says so
     and points at `use primitive`:
     ```text
     mylang.lang:12:4: error: syntax error
     mylang.lang:12:4: note: 'print' is a keyword in this language; to call the workbench primitive, add 'use primitive print as <alias>;'
     ```

   No sigil is added. `$name` is already `syntax_rule`'s slot syntax (the
   template checker rewrites every `$ident` to `_ident` before parsing,
   `workbench.cc:778`, and slots are substituted by finding `$var` in the
   template text, `workbench.cc:2551`). A sigil also has to be legal in
   every target language's identifiers, or the grammar has to be augmented
   to accept it (§7).

3. **Drop `$` from `grammar` priority modifiers.**
   - Today `grammar` rules mix DParser's `$left 10` / `$right 10` /
     `$binary_op_left 20` / `$unary_op_right 30` with `core(binop)` on the
     same rule. Replace those `$` modifiers with annotations in the style of
     `core(...)`, keeping DParser's distinction between rule-level and
     operator-level (`_op_`) modifiers:
     - rule level: `left(10)`, `right(10)`, `binary_left(10)`,
       `binary_right(10)`, `unary_left(10)`, `unary_right(10)`, and
       `nonassoc(10)`. `nonassoc` is DParser's non-associative rule priority
       (`ASSOC_NO`, what DParser gives a priority written with no
       associativity). langwb's `grammar` rejects a bare priority today, so
       it is currently unreachable;
     - operator level: `op_left(20)`, `op_right(20)`, `unary_op_left(30)`,
       `unary_op_right(30)`.
   - A `grammar` block then reads as one notation: productions, then
     annotations, with no DParser syntax mixed in.

### 5.3 Rules for the names

1. **One area word per compile-time / lowering family:** `syntax_` (syntax
   objects), `analysis_` (what IFA concluded, for analysis macros and checks),
   `transfer_` (inside a `prim … transfer` body), `grammar_`, `string_`,
   `variant_` (ADT matching/projection).
2. **Whole words.** `count`, not `num`; `argument`, not `arg`; `constant`,
   not `const`; `location`, `property`, `identifier`. Type names are spelled
   as diagnostics spell them: `int64`.
3. **Predicates are `is_` / `has_` / `…_is` and return `bool`.** The old
   names keep returning `int64` while they last, so existing `== 1` code
   keeps type-checking.
4. **Say what it does:** `syntax_form` (the form being expanded or checked),
   `syntax_replace` (a placeholder), `syntax_production_is`.

### 5.4 The renames

**Syntax objects** (compile time):

| Today | Proposed | Notes |
|---|---|---|
| `stx_call()` | `syntax_form()` | the form being expanded, checked or hooked |
| `stx_arg(n, i)` | `syntax_argument(n, i)` | |
| `stx_num_args(n)` | `syntax_argument_count(n)` | |
| `stx_child(n, i)` | `syntax_child(n, i)` | |
| `stx_num_children(n)` | `syntax_child_count(n)` | |
| `stx_children(n)` | `syntax_children(n)` | Step 14 (B2): the children, as a `cons` list |
| `stx_children_named(n, p)` | `syntax_children_named(n, p)` | Step 14 (B2): the nodes of production `p` under `n`, as a `cons` list; not into a match |
| `stx_text(n)` | `syntax_text(n)` | |
| `stx_text_eq(n, s)` | `syntax_text_is(n, s)` | bool |
| `stx_symbol_eq(n, p)` | `syntax_production_is(n, p)` | bool |
| `stx_is_core(n, k)` | `syntax_core_form_is(n, k)` | bool |
| `stx_is_ident(n)` | `syntax_is_identifier(n)` | bool |
| `stx_identifier_kind(n)` | `syntax_identifier_kind(n)` | `"bound"`, `"macro"`, `"primitive"` or `""` (Step 16, M4) |
| `stx_parse(nt, text)` | `syntax_parse(nt, text)` | |
| `stx_splice(t, ph, n)` | `syntax_replace(t, ph, n)` | replaces placeholder `ph` in `t` |
| — | `syntax_template(nt, text, a, …)` | Step 14 (B1): a workbench macro; `text` (a string literal) with holes `$1` … `$9` |
| `stx_int(v)` | `syntax_int64(v)` | |
| `stx_float(v)` | `syntax_float64(v)` | Step 16 |
| `stx_make_call(f, args)` | `syntax_call(f, args)` | Step 16 (W9): a core `app` without surface syntax; `args` is a tuple or one argument |
| `stx_unhygienic_id(name)` | `syntax_unhygienic_identifier(name)` | |
| `stx_copy_loc(dst, src)` | `syntax_copy_location(dst, src)` | |
| `stx_describe(n, what)` | `syntax_describe(n, what)` | |
| `stx_error(n, msg)` | `syntax_error(n, msg)` | |
| `stx_set_prop(n, k, v)` | `syntax_set_property(n, k, v)` | |
| `stx_get_prop(n, k)` | `syntax_property(n, k)` | |
| `stx_has_prop(n, k)` | `syntax_has_property(n, k)` | bool |
| `stx_local_expand(n)` | `syntax_expand(n)` | |
| `stx_has_same_scopes(a, b)` | `syntax_same_scopes(a, b)` | bool |
| `stx_bound_id_eq(a, b)` | `syntax_bound_identifiers_equal(a, b)` | bool; Racket's `bound-identifier=?` |
| `stx_free_id_eq(a, b)` | `syntax_free_identifiers_equal(a, b)` | bool; Racket's `free-identifier=?` |
| `stx_binding_eq(a, b)` | (removed) | duplicate of the above |

**Analysis results** (analysis macros and checks):

| Today | Proposed |
|---|---|
| `attr_is_const_i64(e)` | `analysis_is_constant_int64(e)` (bool) |
| `attr_const_i64(e)` | `analysis_constant_int64(e)` |
| `attr_is_type(e, t)` | `analysis_has_type(e, t)` (bool) |
| `attr_has_field(e, f)` | `analysis_has_field(e, f)` (bool) |
| `attr_is_monomorphic(e)` | `analysis_is_monomorphic(e)` (bool) |
| `attr_num_fields(e)` | `analysis_field_count(e)` |
| `attr_field_name(e, i)` | `analysis_field_name(e, i)` |
| `attr_contour_count(e)` | `analysis_contour_count(e)` |
| `attr_contour_is_const_i64(e, i)` | `analysis_contour_is_constant_int64(e, i)` (bool) |
| `attr_contour_const_i64(e, i)` | `analysis_contour_constant_int64(e, i)` |
| `attr_contour_num_fields(e, i)` | `analysis_contour_field_count(e, i)` |
| `attr_call_target_count(c)` | `analysis_call_target_count(c)` (Step 14, A1): the functions call `c` may reach, in this contour; primitives are not counted |
| `attr_call_target_is(c, f)` | `analysis_call_target_is(c, f)` (bool; Step 14, A1): `f`'s value is one function, and `c` may reach it |
| `attr_is_live(e)` | `analysis_is_live(e)` (bool; Step 14, A2): false only when no value of `e` is used; a constant or function value, a literal or a plain reference counts as live |
| `attr_is_pure(c)` | `analysis_is_pure(c)` (bool; Step 14, A4): every function call `c` may reach in this contour is pure (no effect, no store into an object it did not create, no assignment of another scope's variable, no read of changing state), or `c` calls a pure primitive (a guest `prim` declared `pure`) |
| `attr_is_const_bool(e)` | `analysis_is_constant_bool(e)` (bool; Step 14, C1) |
| `attr_const_bool(e)` | `analysis_constant_bool(e)` (bool; Step 14, C1) |
| `attr_is_const_f64(e)` | `analysis_is_constant_float64(e)` (bool; Step 16) |
| `attr_const_f64(e)` | `analysis_constant_float64(e)` (Step 16) |
| `attr_contour_is_const_f64(e, i)` | `analysis_contour_is_constant_float64(e, i)` (bool; Step 16) |
| `attr_contour_const_f64(e, i)` | `analysis_contour_constant_float64(e, i)` (Step 16) |
| `attr_field_is_const_i64(e, f)` | `analysis_field_is_constant_int64(e, f)` (Step 16, M3) |
| `attr_field_const_i64(e, f)` | `analysis_field_constant_int64(e, f)` (Step 16, M3) |
| `attr_is_final_round()` | `analysis_is_final_round()` (Step 16, M3: W4) |

**Transfer functions** (`prim … transfer` bodies):

| Today | Proposed |
|---|---|
| `fa_num_args()` | `transfer_argument_count()` |
| `fa_arg_is_const_i64(i)` | `transfer_argument_is_constant_int64(i)` (bool) |
| `fa_arg_const_i64(i)` | `transfer_argument_constant_int64(i)` |
| `fa_emit_const_i64(v)` | `transfer_result_constant_int64(v)` |
| `fa_emit_i64()` | `transfer_result_int64()` |
| `fa_arg_is_const_bool(i)` | `transfer_argument_is_constant_bool(i)` (bool; Step 14, C1) |
| `fa_arg_const_bool(i)` | `transfer_argument_constant_bool(i)` (bool; Step 14, C1) |
| `fa_emit_const_bool(b)` | `transfer_result_constant_bool(b)` (Step 14, C1) |
| `fa_emit_bool()` | `transfer_result_bool()` (Step 14, C1) |
| `fa_arg_is_const_f64(i)` | `transfer_argument_is_constant_float64(i)` (bool; Step 16) |
| `fa_arg_const_f64(i)` | `transfer_argument_constant_float64(i)` (Step 16) |
| `fa_emit_const_f64(v)` | `transfer_result_constant_float64(v)` (Step 16) |
| `fa_emit_f64()` | `transfer_result_float64()` (Step 16) |
| `fa_emit_arg(k)` | `transfer_result_argument(k)` (Step 16, W12) |
| `fa_arg_is_known(k)` | `transfer_argument_is_known(k)` (Step 16, W12) |
| `fa_arg_has_field(k, name)` | `transfer_argument_has_field(k, name)` (Step 16, W12) |
| `fa_arg_is_number(k)` | `transfer_argument_is_number(k)` (Step 16, M3) |
| `fa_arg_is_int64(k)` | `transfer_argument_is_int64(k)` (Step 16, M3) |
| `fa_emit_operator(op)` | `transfer_result_operator(op)` (Step 16, M3) |
| `fa_arg_error(k)` | `transfer_argument_error(k)` (Step 16, M3) |
| `fa_emit_field(k, name)` | `transfer_result_field(k, name)` (Step 16, M4) |

**Grammar** (compile time; in a program macro, requires `grammar` in `allow declarations`):

| Today | Proposed |
|---|---|
| `grammar_add_rule(prod, rhs, mod)` | `grammar_add_rule(prod, rhs, mod)` (unchanged) |
| `$left N`, `$right N` | `left(N)`, `right(N)` |
| `$binary_left N`, `$binary_right N`, `$unary_left N`, `$unary_right N` | `binary_left(N)`, `binary_right(N)`, `unary_left(N)`, `unary_right(N)` |
| (no spelling today: langwb rejects a bare priority) | `nonassoc(N)` (DParser's `ASSOC_NO`) |
| `$binary_op_left N`, `$binary_op_right N` | `op_left(N)`, `op_right(N)` |
| `$unary_op_left N`, `$unary_op_right N` | `unary_op_left(N)`, `unary_op_right(N)` |

**Run-time primitives** (programs see them only if their language provides
them, possibly renamed with `as`):

| Today | Proposed |
|---|---|
| `print`, `println` | unchanged |
| `str_concat`, `str_len`, `str_eq`, `str_slice` | `string_concat`, `string_length`, `string_equal`, `string_slice` |
| `int_to_str`, `str_to_int` | `int64_to_string`, `string_to_int64` |
| `same_constant(a, b, v)` (Step 16, W10) | unchanged: `v`, and a type error unless IFA finds `a` and `b` the same `int64` constant |

**Lowering and IF1 primitives** (visible only to language code and compiler
lowering, never to programs; the C / IF1 backend symbols stay whatever
internal names they need):

| Today | Proposed | Notes |
|---|---|---|
| `__wb_is_variant(v, "C", arity, shown)` | `variant_matches(v, "C", arity, shown)` | used by `.lang` `case` templates |
| `__wb_variant_field(v, "C", i)` | `variant_field(v, "C", i)` | used by `.lang` `case` templates |
| `wb_match_fail()` | `match_failure()` | used by `.lang` `case` templates |
| `wb_eq(a, b)`, `wb_ne(a, b)` | `equal(a, b)`, `not_equal(a, b)` | core `==` / `!=` lowering (by registry, not by name) and `.lang` templates |
| `wb_result`, `wb_emit_val`, `wb_check_adt`, `wb_emit_raw` | `result`, `emit_value`, `check_adt`, `emit_raw` | IF1 lowering primitives |
| `__wb_fn_N`, `__wb_deffn_*`, `__wb_recfn_*` | (internal gensyms, never callable in source) | mapped back to source function names in diagnostics |

### 5.5 Migration

- **Aliases for one step.** Every old name (and `$left` / `$binary_op_left`
  and the other modifiers in `grammar`) stayed accepted as an alias during
  M1–M4, with its old `int64` result for predicates, and warned once per
  `.lang` file. M5 removed them: an old name is now an unbound identifier
  whose error names its replacement, and a `$` modifier in a `grammar` rule
  is an error:
  ```text
  mylang.lang:3:12: error: unbound identifier 'stx_child'
  mylang.lang:3:12: note: 'stx_child' was renamed 'syntax_child'
  mylang.lang:5:31: error: '$left 4' is not a grammar annotation; write 'left(4)'
  ```
- **A rewrite script,** `tools/rename_primitives.sh` (run with `bash`), applies the tables to
  `.lang` files, to minilang programs, and to the `grammar` blocks. For
  predicates it rewrites `stx_text_eq(…) == 1` to `syntax_text_is(…)` (and
  `== 0` to `syntax_text_is(…) == false`: minilang has no `not`). A
  predicate used any other way is left on its old name, and the error
  points at it. MLite programs are not rewritten: MLite's `provide … as`
  keeps their names (§2.1).
- **Size:** 371 uses under `examples/` (`mlite.lang`, the tutorial's steps,
  `mydsl.lang`, `racket_demo.lang`, `scaled.lang` and five minilang
  programs), 245 in `tests/run_tests.sh`, 156 in `docs/`, and 83 in `src/`
  (C++ entry points `_CG_stx_*` keep their symbols; only registrations and
  messages change).
- **Goldens:** the `.dump` / `.trace` goldens contain `.lang` source text
  and change where it does.

**Implemented (M1):**

- `kRenames` (`src/workbench/workbench.cc`) is the table, and the rewrite
  script reads it. The compile-time API keeps its registered (C ABI) names
  with the new ones as aliases; the run-time string primitives are
  registered under the new names with the old ones as aliases; the
  lowering's internals (`wb_eq`, `__wb_is_variant`, …) keep theirs, with
  `equal`, `not_equal`, `match_failure`, `variant_matches` and
  `variant_field` as aliases. `result`, `emit_value`, `check_adt` and
  `emit_raw` get no source names: nothing writes them in source.
- A predicate's new name is a separate primitive returning `bool` that calls
  the same C function.
- An old name warns only in a `.lang` file (once per file and name, at its
  place in the file), so MLite's programs, which keep `str_concat` until
  M2's `provide … as`, don't warn. A predicate's warning has a note on the
  `== 1` rewrite.
- Migrated: `examples/` (except MLite programs), `tests/run_tests.sh`,
  `docs/TUTORIAL.md` and `README.md`. The smoke tests in `src/cli/main.cc`
  kept the old names to exercise the aliases, until M5.
- Also fixed: a declaration body's nodes now carry their file and position
  in it (they were relative to the body and named the program's file).
- `grammar` annotations (§5.2.3): a rule's right-hand side is translated to
  DParser's modifiers before it is compiled (`grammar_annotations_to_dparser`);
  `nonassoc(N)` is a bare priority. The `$` modifiers warned in a `.lang`
  until M5 (now an error). The priority warnings spell rules as annotations. The parser
  decisions the explorer records still quote the DParser rule text
  (`$left 3`).
- `use primitive <name> as <alias>;` and `use primitive prefix <p>;`
  (§5.2.2) are `.lang` declarations that add names to the language's
  `PrimRegistry` (inherited by a `.lang` built on it). They resolve only in
  language code: an identifier carrying one of the module's language scopes
  (now recorded in the registry; a template a macro or hook built), or
  written in a `.lang` (a macro, check, hook or transfer body). Lexical
  bindings and the language's own `prim`s come first. M2's interface uses
  the same language-scope test.
- A syntax error blamed on a reserved word that names a primitive gets a
  note pointing at `use primitive`, only in a language's own code (§10).

**Implemented (M5, alias removal):**

- The compile-time API is registered under its new names
  (`PrimRegistry::rename_prim`), still calling its C entry points
  (`_CG_stx_child`); the predicates' int64 forms and the run-time string
  primitives' old names are gone, as is the duplicate `stx_binding_eq`.
  Phases are carried over by the rename, so `PrimPhase` is unchanged.
- `kRenames` stays: the rewrite script reads it, and each old name is
  recorded as retired (`PrimRegistry::retire`), so its unbound-identifier
  error has a "was renamed" note instead of a "did you mean" guess.
- The lowering's internal spellings (`wb_eq`, `wb_ne`, `wb_match_fail`,
  `__wb_is_variant`, `__wb_variant_field`) stay registered, because the
  workbench's own templates (minilang's `match`) write them. They resolve
  only for an identifier carrying `kWorkbenchInternalScope`, a reserved
  scope `parse_template(…, internal)` puts on a template's `wb_` / `__wb_`
  identifiers (the dump prints it as `internal`). Written anywhere else, in a
  program or a `.lang`, one is unbound:
  `note: '__wb_is_variant' is the workbench's internal name; write 'variant_matches'`.
  A template's other identifiers (`__m__`) are untouched, so hygiene is as
  before, and a program may still bind the spelling itself (`def wb_eq = …`).
- A `$` modifier in a `grammar` rule is an error naming its annotation, in
  any file. `grammar_add_rule`'s third argument is DParser's modifier text,
  unchanged (§5.4).
- The smoke tests (`src/cli/main.cc`), `examples/minilang/dsl.ml` and the
  tutorial's steps 1–7 use the new names.

---

## 6. The Base Registry: Minilang's Names Belong to Minilang

`init_builtin_prims` and `init_default_minilang` put minilang's library
into every workbench, even under `--bare`:
- demo primitives (`clamp`, `runtime_val`, `cons`, `nil`, `head`,
  `head_str`, `head_bool`, `head_tag`, `head_list`, `tail`, `is_nil`,
  `list_len`, `pow_opt`, `if_const`, `sum_fields`);
- the primitive `c_call`;
- C++ macros (`with_tmp`, `comptime`, `pow_opt`, `if_const`, and the form
  macros `unless_expr`, `aif_expr`, `list_lit`, `match_expr`,
  `quasiquote_expr`).

With §2, minilang becomes a language like any other: the default workbench
is minilang with `provide` of all of these, and the base below it provides
only the workbench's own primitives. A language built on minilang that
declares `provide` no longer sees `head` or `with_tmp` unless it says so.
Moving their C++ registrations out of the base is a later cleanup that
`provide` makes safe.

**Implemented (M4):** a language with an explicit interface already hides
minilang's library (M2's snapshot rule), `c_call` and `comptime` included.
The base below minilang (`--bare`) now withholds it from programs
(`LangInterface::withheld`, `kMinilangNames`): a `#lang prelude` program
on `--bare` doesn't see `head` or `runtime_val`, unless a `.lang`
provides them. The default workbench is minilang and shows everything, so
minilang programs are unchanged. Withholding is by name and covers only
the names registered when the bare workbench starts, so a `.lang` that
defines its own `with_tmp` (as `prelude.lang` does) keeps it.

---

## 7. Alternatives Considered

- **Rename only (D).** Putting every workbench name under a reserved
  prefix and leaving visibility alone makes collisions rarer but controls
  nothing, and still lets programs call the compile-time API and `prim`. §5
  renames for readability. §2 does the controlling.
- **A sigil on every primitive (`$syntax_form`, `$println`).** It marks
  primitives visibly, but:
  - `$name` already means a slot in `syntax_rule` templates, so `$println`
    would be a slot when the pattern declares `$println` and a primitive
    when it doesn't, with nothing to tell them apart;
  - templates are parsed with the target language's grammar, so every
    grammar would have to accept the sigil in identifiers. That means
    augmenting `core(ident)` for language code but not for programs: two
    compiled grammars per language, and `syntax_parse` (called at program
    compile time) picking between them;
  - a target language that uses `$` itself needs a remapping anyway.

  The language scope already says who wrote an identifier, so the sigil adds
  no information the resolver needs. Readers get it from hover instead
  (§5.2.1), and `use primitive` handles the rare real collision.
- **Qualified names (`syntax.child`).** These read well but need `.` field
  syntax in every language, and the template parser to resolve `syntax` as
  a namespace. They can come later with qualified module imports (`m.f`, a
  Step 12.5 leftover), as sugar over the full-word names.
- **Write compile-time code in a fixed meta-language (E).** It would avoid
  keyword collisions but loses dogfooding: MLite's macros read as MLite.
  `use primitive` solves the collisions directly.
- **Deleting primitives when the language is defined.** It breaks the
  language's own macros, which run later, while programs compile (§0).
- **An `interface { … }` block** instead of two declarations. It's
  equivalent, but separate `provide` and `allow declarations` lines read like
  `import` / `export` and accumulate naturally across a `.lang` file.

---

## 8. Milestones

| | Work | Tests |
|---|---|---|
| **M0** (done) | Phase-tag primitives; error on compile-time functions at run time (§4) | `stx_call()` and `attr_const_i64(3)` in a program are errors; `transfer_*` outside a transfer body is an error; `str_concat` in a `for_syntax` helper still works |
| **M1** (done) | The renames (§5.4) and `$`-free `grammar` annotations, with deprecated aliases and warnings; bool predicates under the new names; `use primitive … as` and `use primitive prefix`, with the keyword-collision note; rewrite script; migrate `examples/`, the tutorial's `.lang` files, README and `tests/` | every existing test under the new names; one test per alias (old name works and warns); a language that reserves `print` calls it through `use primitive print as emit`; an inherited alias works in a child `.lang`; bool predicates in `if` with no `== 1`; `nonassoc(N)` rejects `a < b < c` |
| **M2** (done) | `provide` (§2): name maps, renames, `inherited`, `none`, types, `true` / `false`, syntax extensions; resolution rule, including the top-level `fun` binding before its body and `check call` following renames; the "did you mean" note over visible names; `--print-interface`; LSP hover; MLite declares its interface with `provide … as`, in a new tutorial `step8.lang` | a hidden primitive is a plain `unbound identifier` with no hidden name in the output; a near miss suggests only a visible name; `as` renames; a template still reaches a hidden name; use-site syntax spliced into a template cannot; a program's `fun f` shadows a provided macro `f`, including in its own body; `inherited` and `none`; constructors; `provide true as yes`; the MLite programs unchanged; `tutorial_step8_is_mlite` (replacing `step7_is_mlite`) |
| **M3** (done) | `allow declarations` (§3); freed words; `none`; the note on a disallowed head; MLite allows `import, export, type, syntax_rule` | `prim …` in an MLite program is a syntax error with the note; `check` usable as an identifier in a sealed language; `.lang` files unaffected; `std/result.mlite`'s `ok_or` still works |
| **M4** (done) | Minilang as a language with its own interface, including `c_call` (§6) | under a language with `provide`, `head(cons(1, nil()))`, `c_call(…)` and `with_tmp(…)` are unbound; minilang programs unchanged |
| **M5** (done) | Docs: the tutorial's step 8, "Seal the language", showing `provide`, `as` and `allow declarations`; README; remove the M1 aliases | each old name is an unbound identifier with a "was renamed" note, in a program and in a `.lang`; a `$` modifier in `grammar` is an error; the smoke tests and the tutorial's steps 1–7 under the new names |

M0 and M1 are independent of each other. M2 needs M0 (§2.5) and should
follow M1, so that interfaces are written with the final names.

---

## 9. Design Decisions

1. **Default for a language without `provide` or `allow declarations`:**
   inherit the parent's interface (minilang at the root). There is no
   warning, including when the language replaces `expr`, so incremental
   `.lang` steps like `tutorial/step1..7` stay clean. Designers audit what
   they expose with `langwb --print-interface <lang>` and the explorer's
   Interface page (§11), which list every visible name, where it comes
   from, and its canonical name.
2. **Diagnostics on unprovided names:** an unbound identifier never mentions
   a hidden workbench or minilang name, so nothing leaks to the language's
   users. It may suggest a close match drawn only from the names the program
   can see (its own definitions, its imports, and its language's interface).
   `langwb explore` and `--explain` may say that the workbench has an
   unprovided name of that spelling. §3.2's note on a disallowed declaration
   head stays.
3. **MLite's vocabulary:** MLite keeps the names its programs use today
   (`str_concat`, `str_len`, `int_to_str`, …) by renaming in `provide … as`
   (§2.1), so its programs (`examples/mlite/`) don't change. The tutorial's
   steps 1–7 come before `provide`, so their `.mlite` files use the
   workbench's names (`int64_to_string`); step 8 introduces the renames.
   The workbench renames for its own readability; a language's surface is
   its designer's choice. The tutorial's "Seal the language" step shows the
   rename as a feature of `provide`.
4. **Naming:** full-word names with no prefix or sigil, resolved by scope
   (§5.2). Language code writes `syntax_form()` and `println(x)`. Programs
   see only what is provided. `use primitive … as …` and
   `use primitive prefix …` are additive aliases for the rare collision
   with a target language's keywords. `grammar` modifiers become
   `left(N)` / `nonassoc(N)` / `op_left(N)` / … annotations (§5.2.3). The
   sigil alternative is in §7.
5. **Trusted stdlib modules and custom declaration syntax:** deferred. Keep
   stdlib `prim`s in `mlite.lang` until a concrete case needs privileged
   modules. Until then, a stdlib module that calls a `.lang` `prim`
   (`std/assert.mlite`'s `exit_with`) forces that `prim` into the
   language's interface, where every program can call it; this is recorded
   as a known leak. Custom declaration syntax (`datatype` lowered to
   `type`) and qualified module/namespace syntax (`m.f`) are follow-up
   steps.
6. **Program bindings shadow provided macros.** A program's lexical binding
   (a parameter, `let`, `def` or `fun`) shadows a provided call macro of the
   same name, as `06181333` made it do for every call macro. A top-level
   `fun f` binds `f` before its body is expanded, so a recursive call isn't
   taken as the macro (§2.4). `check call f` skips a call through a
   parameter named `f`, whose value comes from the caller; a `let`-, `def`-
   or `fun`-bound `f` is a definition of `f` and stays checked. A program that
   wants the language's macro doesn't reuse its name. Form macros, keyed on
   grammar productions, are unaffected.

---

## 10. Fixes from the 2026-11-30 Review

[reviews/2026-11-30-review-4b82f4c4..3cc0c2a9.md](../reviews/2026-11-30-review-4b82f4c4..3cc0c2a9.md):

- **§2.5 is enforced as written (review §2.1).** A program's own
  compile-time bodies (the `macro`, `check`, `hook`, `for_syntax` and
  `prim … transfer` declarations its language allows) see the compile-time
  API whatever its `provide` says; which body may call which function is
  §4's phase check. Run-time names in those bodies still follow the
  module's view, and `grammar_add_rule` needs `grammar` among the allowed
  declarations (`ModuleView::allows_grammar`), else it is unbound with a
  note saying so.
- **§2.3 rule 3 (review §2.2).** A workbench with a loaded language that has
  an interface evaluates even a single expression as a module, so `--repl`
  and embedders see the language's interface. `apply_decl` (and the REPL)
  applies only declarations the language allows; the REPL evaluates any
  other one as program text, which reports it. Names the REPL or an
  embedder declares are the program's (`program_names_`), not hidden as the
  language's.
- **Per-module macro interfaces (review §2.3).** the analysis stage expands every
  module's code in the entry's session, so `MacroExpander` keeps an
  interface per module scope, merged from imports in `apply_exports`, as
  `PrimRegistry` keeps views. A module whose language hides nothing records
  an open view and interface, so it isn't judged by its importer's.
- **Diagnostics (review §2.4.1–2).** The reserved-word note fires only while
  a `.lang` loads or a macro's `syntax_parse` template is parsed
  (`parse::ScopedLanguageParse`), and never names minilang's library or an
  internal spelling. The "was renamed" and "internal name" notes name the
  replacement only as the code can write it: the provided name (`did you
  mean 'len'?`) or nothing when it is hidden.
- **Name precedence (review §2.4.3–4).** A primitive registered under a name
  is that primitive, whatever alias the workbench has for the spelling
  (`prim equal …`), and a `use primitive … as` alias wins over a primitive
  of the same spelling in language code.
- **Transfer bodies and helpers (review §2.5.1).** A `for_syntax` helper
  that calls the syntax or analysis API (directly or through another
  helper) is recorded when wrapped around a `prim … transfer` body, and the
  body calling it is an error: `'h' calls 'syntax_child_count', which a
  'prim ... transfer' body can't use`. Helpers it doesn't call are fine.
- **A definition a macro produces (review §1, on §2.1).** A top-level
  statement whose head is a macro use (a language's `deffn` form macro that
  becomes a `def`) is head-expanded before the defined name is bound, as a
  block's statements are, so the definition is in scope in its own body:
  `deffn count(n) = … count(n - 1)` calls itself, not a macro named
  `count`. The statement keeps its pass-through wrappers.

The follow-up review ([2026-12-01](../reviews/2026-12-01-review-5326efc7..1547abf3.md))
found three more, fixed as follows:

- **A program's own names win (review §2.1).** Principle 1 for names the
  language also has: a program's `syntax_rule`, `macro`, `analysis_macro`,
  `prim`, `syntax_ext` or `type` constructor, and a call macro, syntax
  extension or constructor it imports, is claimed as the program's
  (`Workbench::claim_program_name`): the name leaves the module's view and
  macro interface (hidden, withheld and provided), so `syntax_rule
  head(…)` under `#lang mlite` is the program's `head` and `syntax_rule
  str_concat(…)` isn't redirected to MLite's `string_concat`. The same
  holds for a declaration applied in `--repl`.
- **A language template's analysis macros in an imported module (review
  §2.2).** A template introduces identifiers with its language's scope but
  no module scope, so the macro expander knows every module's language
  scope (merged from imports) and treats such an identifier as language
  code: `cube_m(x)` → `fast_pow(x, 3)` expands in an imported module's code
  though the language doesn't provide `fast_pow`.
- **`--repl` compile-time bodies (review §2.3).** A root workbench (the
  REPL, an embedder) installs its language's view when `load_lang` finishes,
  so a `macro`, `check`, `hook` or `prim … transfer` it applies compiles
  under that view, as in a file.

## 11. The Explorer's Interface View (2026-12-02)

§9.1's audit, in `langwb explore` (docs/STEP13_EXPLORER.md):

- **Where a name comes from.** `Workbench::name_origin_` maps each name a
  `.lang` declares (a `prim`, `macro`, `syntax_rule`, `syntax_ext`, or a
  `type`'s constructors: what `claim_program_name` sees while a `.lang`
  loads) to that `.lang`'s path; the last declaration wins, so prelude's
  own `with_tmp` is prelude's. Anything else is minilang's library
  (`kMinilangNames`) or the workbench's. `--print-interface` shows it too
  (`str_concat  primitive string_concat  from workbench`).
- **The record.** When a program module starts (and for a single
  expression, which sees its workbench's names), `interface_report` lists
  every name the language and the workbench define, as
  `install_module_view` builds the module's view: what programs write (or
  hidden), the language's name, the registered primitive it stands for,
  kind, phase and origin. Tables `interface`, `interface_name` and
  `module_interface`; modules in one language share one interface.
- **The pages.** An Interface tab: the names programs see, the hidden ones
  (with their phase: `syntax_child` is "compile time: syntax"), the allowed
  declarations, and the modules in the language, with a filter. In the
  Source view, an identifier the program doesn't bind itself shows its
  interface entry ("`str_concat`: workbench primitive, run time,
  `string_concat`, from workbench"), and a `.lang`'s source underlines the
  workbench's names, titled with what they are (§5.2's marking).
- **Limits.** The `.lang` marking is lexical: a local binding that shadows
  a workbench name is still underlined (the page says so), and comments
  and quoted text are skipped by their `#` / quote characters, not parsed.
  minilang's `c_call` is not marked, as it is also declaration syntax.
