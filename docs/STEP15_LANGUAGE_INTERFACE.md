# Step 15 — A Language's Interface: What Its Programs Can Name and Declare

> **Goal:** let a language designer decide which names and which
> declarations the programs written in their language can use, without
> taking anything away from the language's own implementation. Along the
> way, give the workbench's primitives names that read as what they are.
>
> **Status: proposal.** Nothing here is implemented. §2 (`provide`), §3
> (`allow declarations`) and §5 (naming) are the proposals; §4 (phase
> separation) is the small prerequisite they build on. §8 orders the work.

---

## 0. The Problem

A `.lang` file defines a language: grammar, macros, checks, primitives.
Programs written in it (`#lang mlite`) should see that language. Today they
see the whole workbench, in three layers, all checked on MLite (step 7 of
the [tutorial](TUTORIAL.md)):

| Layer | What every program can use | Evidence |
|---|---|---|
| **Declarations** | All 14 declaration forms: `grammar`, `prim … c_call`, `hook`, `for_syntax`, `macro` / `form_macro` / `stage1_macro` / `stage1_form_macro`, `syntax_rule`, `syntax_ext`, `check`, `import`, `export`, `type` | `prim getpid_ c_call "getpid" transfer => fa_emit_i64(); getpid_() > 0` is `true`: any program can call any C function |
| **The compile-time API** | 41 functions (`stx_*` ×25, `attr_*` ×11, `fa_*` ×5) registered alongside the run-time primitives | `stx_call()` and `attr_const_i64(3)` evaluate to `0` at run time, without an error |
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

---

## 2. Proposal B: `provide` — The Names a Program Sees

### 2.1 Syntax

```text
provide println, print;
provide string_concat as concat, int64_to_string as show;   # renaming
provide true, false;
provide fast_pow, Option, power;      # a macro, a type (its constructors), a syntax_ext
provide inherited;                    # the parent language's interface
```

- `provide` is a `.lang` declaration. A language may have several; they
  accumulate. `provide none;` declares an empty interface (for a pure
  calculus language that exposes no workbench names at all).
- A language **without** `provide` passes on its parent's interface. The
  root (minilang) provides unprefixed run-time names (`println`,
  `string_concat`, …) and minilang's demo library (§6), which is today's
  behaviour.
- A language **with** `provide` has an explicit interface: exactly the
  listed names, plus its parent's if it says `provide inherited;`.
- Listing an unprefixed workbench primitive name (`provide println,
  string_concat;`) provides `<prefix>println` (`$println` by default, §5) to
  programs under the clean name `println`, unless the `.lang` defined its own
  `println`. `as` renames explicitly (`provide string_concat as concat;` or
  `provide $string_concat as concat;`): the program writes `concat("a", "b")`,
  while the `.lang`'s own templates keep writing `$string_concat`.
- Providing a type (`provide Option;`) provides all of its constructors, as
  `export T;` does for modules. Constructors can also be listed (and renamed
  with `as`) one by one.

MLite adopts the full-word names directly (no `str_*` / `int_to_str`
abbreviations):

```text
provide print, println, true, false,
        string_concat, string_length, string_slice,
        string_equal, int64_to_string, string_to_int64,
        abs_i, clock_ticks, exit_with,
        fast_pow, power;
```

(`abs_i`, `clock_ticks` and `exit_with` are the C `prim`s `mlite.lang`
declares for its programs and `std/assert.mlite`; `mlite_version` is bound by
`mlite.lang`'s `module_begin` hook as a lexical `let` binding, so it needs no
`provide`.)

### 2.2 What is affected, and what is not

| Kind of name | Under an explicit interface |
|---|---|
| Workbench primitives (`$println`, `$string_concat`, …) and `.lang` `prim`s (`abs_i`, …) | only if provided (unprefixed by default when provided; `.lang` helper `prim`s stay private unless listed) |
| Call macros (`fast_pow`, minilang's `with_tmp`, `pow_opt`) | only if provided |
| Constructors of types the `.lang` declares | only if provided |
| `true`, `false` | only if provided (so a language can spell them `yes` / `no`) |
| Syntax extensions (`using syntax power`) | only if provided (blocks loading arbitrary `.lang` files from disk via `using syntax`) |
| The compile-time API (`$syntax_*`, `$analysis_*`, `$transfer_*`, `$grammar_add_rule`) | never at run time (§4); in a program's own declaration bodies only where §3 allows them |
| Lowering primitives (`$variant_matches`, `$variant_field`, `$match_failure`, `$equal`, `$not_equal`, `$result`) | only in `.lang` templates/hooks (`lang_scope_`) and compiler lowering; never visible to programs unless explicitly provided |
| Generated compiler symbols (`__wb_fn_N`, `__wb_deffn_*`, `__wb_recfn_*`) | never written; mapped back to source names in diagnostics |
| The program's own definitions, its imports, the constructors it imports | always (they are the program's) |
| Grammar productions and the form macros keyed on them | unaffected: syntax is controlled by the grammar |
| `check`, hooks | hooks and core `check`s are not names; `check call f` skips lexical bindings that shadow `f` and follows `provide f as g` |

### 2.3 The resolution rule

When a name has no lexical binding and would fall back to the workbench, the
resolver decides by the identifier's scopes:

1. If it carries a **language scope** (`ScopeKind::Lang`), it was written by
   the language (a `.lang` macro template or `.lang` hook) and sees the
   `.lang`'s workbench namespace (under the `.lang`'s active primitive prefix
   and `use primitive` remappings, §5.2). Use-site syntax spliced into a
   template loses the language scope in the hygiene flip, so a program can't
   reach a hidden primitive by passing `$syntax_form()` as a macro argument
   (and in a sealed language whose grammar doesn't allow `$` in user
   identifiers, `$syntax_form()` in a user program doesn't even parse).
   Likewise, `$syntax_unhygienic_identifier(name)` strips the language scope
   so the synthesized identifier resolves in the user's module as intended.
2. Otherwise, if it carries a **module scope**, it belongs to that module and
   sees that module's language's `provide` interface, with renames mapped to
   the canonical name before lookup.
3. Otherwise (for example, a single-expression evaluation without `#lang` on a
   workbench with a loaded language, or `--repl`), it sees the active
   workbench's language interface — never an unrestricted fallback.
4. A name that is not visible is reported as an ordinary unbound identifier
   (with **no** note leaking hidden workbench or minilang names in normal
   runs; `langwb explore` and `--explain` may surface that the workbench had
   an unprovided primitive of that name):

```text
<input>:3:0: error: unbound identifier 'head'
```

### 2.4 Where it is enforced

All of these already run with the identifier's scopes in hand:

- `src/ifa_bridge/bridge.cc` `resolve_node` and `lower_expr`: the fallback
  to `true` / `false` (Ident, now routed through the interface rather than
  hardcoded before primitive lookup), constructors (`visible_to`), primitives
  (`prims->has`), and the `$variant_matches` / `$variant_field` special
  cases.
  - **`.lang` ADTs and `$variant_matches`:** `decl_type` stamps
    `AdtDef::origin_module` with `defining_module_` so imported modules do
    not mistake a `.lang`'s ADT for their own. Unprovided `.lang` ADTs are
    visible only to `lang_scope_`; because a `.lang`'s `case` macro emits
    `$variant_matches` with `lang_scope_`, `$variant_matches` checks
    pattern constructor visibility against the module's interface (or pattern
    node scopes) unless the call came from a `.lang` macro matching its own
    internal type.
- `src/macro/expander.cc` `MacroExpander::find_call_macro`: after checking
  lexical shadowing (`env` / `attrs`), maps non-language-scoped callees
  through the module's interface; a call to an unprovided macro is an
  ordinary (unbound) call.
- **`.lang` hooks and `using syntax`:** `rescope_lang_macros` wraps `.lang`
  hooks (`datum`, `app`, `field`, `record`, `module_begin`) with
  `lang_scope_` alongside `.lang` macros, so hook templates carry
  `lang_scope_`. In `init_using_syntax_hook`, under an explicit interface,
  `using syntax <name>` resolves `<name>` only against provided (or
  module-declared/imported) `syntax_ext`s and does not fall back to loading
  arbitrary `<name>.lang` files from disk (when `<name>.lang` *is* loaded in
  an unrestricted language, its macros receive a fresh `lang_scope_`).
- `Workbench::run_static_checks`: `check call <name>` skips calls resolved to
  a local lexical binder (`attrs.binder_of`) and matches `<name>` through the
  canonical target when renamed via `provide ... as`.
- The LSP's hover and definition index (`src/workbench/lsp.cc`), so the
  editor shows a provided name with its canonical one ("`concat`: workbench
  primitive `$string_concat`, provided by mlite").

The evaluation keeps one table, from module scope to interface, plus the set
of language scopes (and the active entry interface for scope-0 single
expressions). Both are known when each module starts:
`rescope_lang_macros` allocates the language scope, and `begin_entry` /
`import_module_file` allocate the module scope. The interface itself, a name
map plus the allowed declarations of §3, lives in the language's snapshot
`Workbench`, with the rest of the language.

### 2.5 Phase 1 inside a program

A program that is allowed to declare macros (§3) writes compile-time code.
Its bodies need the compile-time API: a `macro` body calls `$syntax_form()`.
The rule is that **a declaration's body sees the API its declaration kind
needs** (under the active primitive prefix, §5.2):
- `macro` / `form_macro` / `hook` / `for_syntax`: `$syntax_*` (and
  `$grammar_add_rule` only when `.lang` code runs or `grammar` is in
  `allow declarations`);
- `stage1_macro` / `stage1_form_macro` / `check` (and `for_syntax` helpers):
  `$syntax_*` and `$analysis_*`;
- `prim … transfer`: `$transfer_*` (and pure run-time primitives).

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
| `macro`, `form_macro`, `stage1_macro`, `stage1_form_macro` | procedural macros, selectable individually (grants the compile-time API, §2.5) |
| `for_syntax` | compile-time helpers |
| `check` | static checks |
| `grammar`, `syntax_ext` | changing the language's syntax (allowing `grammar` also permits `$grammar_add_rule` in program macros) |
| `hook` | interposing on core forms |
| `prim` | binding C functions (an escape hatch to all of libc) |

`.lang` files are language definitions (`provide`, `allow declarations`,
`primitive prefix` and `use primitive` themselves are `.lang`-only heads) and
are never restricted.

### 3.2 Effect

For a program module whose language restricts declarations, the declaration
grammar (`decl_grammar_`, `Workbench::init_decl_grammar`) is built with only
the allowed heads (with `decl_macro_head`'s `macro_kw` restricted to the
allowed subset of the four procedural macro keywords; when the allowed set is
empty via `allow declarations none;`, the declaration-prefix probe is skipped
altogether rather than compiling an empty DParser grammar). A disallowed head
is **not detected at all**, so the language's own grammar decides what the
text means:

- **The words go back to the language.** `check`, `hook`, `macro`,
  `prim`, `grammar` and `type` become ordinary identifiers, or keywords of
  the language's own syntax. A language can then give `type` its own
  syntax: `datatype` lowered to the workbench's type declaration is a
  follow-up (§9).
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

---

## 4. Prerequisite (Option A): Phase-Separate the Compile-Time API

Independent of B and C, and worth doing first. Mark each registered
primitive with the context/phase it may be called in:

- **compile-time macro / check / hook / `for_syntax` only:** `$syntax_*` (24
  names after dropping `stx_binding_eq`), `$analysis_*` (11 names; calling
  `$analysis_*` in a Stage-0 macro where no `AnalysisAttrs` exist is also
  diagnosed rather than silently returning `0`), and `$grammar_add_rule`
  (`src/ifa_bridge/meta_abi.cc`);
- **transfer body only (`prim … transfer`):** `$transfer_*` (5 names);
- **both:** the run-time primitives (a `for_syntax` helper may call
  `$string_concat`, and a `comptime(...)` expression may call any pure
  provided run-time primitive such as `string_concat`).

The lowering context records what it is lowering (`Phase0` for program code
and `comptime(...)` expressions, `MetaStage0` / `MetaStage1` for macro, check,
hook and `for_syntax` bodies, and `Transfer` for `prim … transfer` bodies). A
phase-0 use of a compile-time function (or a `$transfer_*` call outside a
transfer body) is then an error, not a silent `0`:

```text
<input>:2:0: error: '$syntax_form' is a compile-time function: call it in a macro, check, hook or for_syntax body
```

This needs no design decision from a language designer, and §2.5 relies on
it.

---

## 5. Naming: `$` Primitives by Default, Remappable Per Language

### 5.1 Problems with the names and prefixes today

- **Six competing prefix / sigil schemes:** `stx_`, `attr_`, `fa_`, `str_`,
  `wb_` (`wb_eq`, `wb_ne`, `wb_result`, `wb_match_fail`), `__wb_`
  (`__wb_is_variant`, `__wb_variant_field`), plus DParser's `$left` /
  `$binary_op_left` priority sigils inside `grammar` declarations alongside
  unprefixed `core(binop)`.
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
- **Unavoidable collisions with the target language:** `.lang` macro bodies and
  templates are parsed with the *target language's own grammar*. Unprefixed
  primitives collide as soon as a target language reserves `print`, `equal`,
  `result` or `syntax_form` as a keyword, while a fixed identifier prefix
  collides if a target language uses that prefix itself.

### 5.2 `$<stem>` by default, configurable prefix & per-name overrides, and `$`-free `grammar`

1. **`$<stem>` by default for every workbench primitive in `.lang` code and
   lowering.**
   - Every workbench primitive has a descriptive full-word stem
     (`syntax_form`, `analysis_constant_int64`, `transfer_result_int64`,
     `grammar_add_rule`, `println`, `string_concat`, `variant_matches`,
     `variant_field`, `match_failure`, `equal`, `not_equal`, `result`, …).
   - In `.lang` files (compile-time bodies, `transfer` bodies, `.lang`
     templates and `.lang` hooks), **all** workbench primitives use one uniform
     prefix — `$` by default (`$syntax_form()`, `$println(x)`,
     `$string_concat(a, b)`, `$variant_matches(…)`, `$equal(a, b)`). `$` is
     visually unmistakable, concise, and disjoint from keywords and ordinary
     identifiers in nearly every target language.
   - **Grammar integration (`core(ident)`):** when compiling the grammar used
     for `.lang` declarations, templates (`$syntax_parse` / `syntax_rule`), or
     program modules that allow procedural macros, `GrammarDef` automatically
     augments each `core(ident)` production with
     `"<escaped_prefix>[a-zA-Z_][a-zA-Z0-9_]*" core(ident)` whenever the active
     prefix doesn't already match `[a-zA-Z_]` (e.g. `\$[a-zA-Z_][a-zA-Z0-9_]*`
     for `$`; `_CG_stx_is_ident` also accepts the active prefix). Sealed
     program modules (`#lang mlite`) compile the **unaugmented** grammar
     (unless a `$`-prefixed name was explicitly `provide`d), so `$head(x)` in
     an MLite program is rejected as a syntax error right at parse time.
   - **Programs write clean unprefixed names.** `provide println,
     string_concat;` (§2.1) exposes `$println` and `$string_concat` to user
     programs under the clean names `println` and `string_concat` (`provide
     $string_concat as concat;` also works explicitly). Languages without
     `provide` keep today's unprefixed run-time view (`println`,
     `string_concat`, …).

2. **Configurable prefix and per-identifier renaming / shadowing.**
   ```text
   primitive prefix _wb_;                      # switches $<stem> -> _wb_<stem> in this .lang
   use primitive println as emit_line;         # aliases a single primitive in this .lang
   ```
   - **Prefix remapping:** `primitive prefix <prefix>;` sets the workbench
     prefix recorded on the current `.lang`'s `lang_scope_`. If the target
     language uses `$` in its own syntax (e.g. shell/PHP/JS-style variables or
     operators), setting `primitive prefix _wb_;` moves every workbench
     primitive cleanly to `_wb_<stem>` without affecting parent or child `.lang`
     files.
   - **Individual renaming & shadowing:** `use primitive <stem_or_prefixed> as
     <local_name>;` binds a single workbench primitive to `<local_name>` inside
     the current `.lang`'s `lang_scope_`. Local lexical bindings (`let`, `fn`
     parameters, `for_syntax` helpers) and declared `syntax_rule` pattern slots
     (`syntax_rule dbg($x:expr) => { $println($x); $x }`) naturally shadow
     same-named primitives within their scope.

3. **Drop `$` from `grammar` priority modifiers.**
   - Today `grammar` rules mix DParser's `$left 10` / `$right 10` /
     `$binary_op_left 20` / `$unary_op_right 30` with `core(binop)` on the
     same rule. Replace those `$` modifiers with uniform annotations alongside
     `core(...)`: `left(10)`, `right(10)`, `nonassoc(10)` (exposing DParser's
     existing `D_ASSOC_NONE`, currently unreachable), `op_left(20)`,
     `op_right(20)`, `unary_left(30)`, `unary_right(30)`.
   - That removes `$left` / `$binary_op_left` from `grammar` blocks so `$` is
     never overloaded as a grammar rule modifier.

### 5.3 Rules for the stems

1. **One area word per compile-time / lowering family:** `syntax_` (syntax
   objects), `analysis_` (what IFA concluded, for Stage-1 macros and checks),
   `transfer_` (inside a `prim … transfer` body), `grammar_`, `string_`,
   `variant_` (ADT matching/projection).
2. **Whole words.** `count`, not `num`; `argument`, not `arg`; `constant`,
   not `const`; `location`, `property`, `identifier`. Type names are spelled
   as diagnostics spell them: `int64`.
3. **Predicates are `is_` / `has_` / `…_is` and return `bool`.** The old
   names keep returning `int64` while they last, so existing `== 1` code
   keeps type-checking.
4. **Say what it does:** `$syntax_form` (the form being expanded or checked),
   `$syntax_replace` (a placeholder), `$syntax_production_is`.

### 5.4 The renames

*(Shown with the default `$` prefix; `primitive prefix _wb_;` replaces `$` with
`_wb_` throughout a `.lang`.)*

**Syntax objects** (compile time):

| Today | Proposed (`.lang`) | Notes |
|---|---|---|
| `stx_call()` | `$syntax_form()` | the form being expanded, checked or hooked |
| `stx_arg(n, i)` | `$syntax_argument(n, i)` | |
| `stx_num_args(n)` | `$syntax_argument_count(n)` | |
| `stx_child(n, i)` | `$syntax_child(n, i)` | |
| `stx_num_children(n)` | `$syntax_child_count(n)` | |
| `stx_text(n)` | `$syntax_text(n)` | |
| `stx_text_eq(n, s)` | `$syntax_text_is(n, s)` | bool |
| `stx_symbol_eq(n, p)` | `$syntax_production_is(n, p)` | bool |
| `stx_is_core(n, k)` | `$syntax_core_form_is(n, k)` | bool |
| `stx_is_ident(n)` | `$syntax_is_identifier(n)` | bool |
| `stx_parse(nt, text)` | `$syntax_parse(nt, text)` | |
| `stx_splice(t, ph, n)` | `$syntax_replace(t, ph, n)` | replaces placeholder `ph` in `t` |
| `stx_int(v)` | `$syntax_int64(v)` | |
| `stx_unhygienic_id(name)` | `$syntax_unhygienic_identifier(name)` | |
| `stx_copy_loc(dst, src)` | `$syntax_copy_location(dst, src)` | |
| `stx_describe(n, what)` | `$syntax_describe(n, what)` | |
| `stx_error(n, msg)` | `$syntax_error(n, msg)` | |
| `stx_set_prop(n, k, v)` | `$syntax_set_property(n, k, v)` | |
| `stx_get_prop(n, k)` | `$syntax_property(n, k)` | |
| `stx_has_prop(n, k)` | `$syntax_has_property(n, k)` | bool |
| `stx_local_expand(n)` | `$syntax_expand(n)` | |
| `stx_has_same_scopes(a, b)` | `$syntax_same_scopes(a, b)` | bool |
| `stx_bound_id_eq(a, b)` | `$syntax_bound_identifiers_equal(a, b)` | bool; Racket's `bound-identifier=?` |
| `stx_free_id_eq(a, b)` | `$syntax_free_identifiers_equal(a, b)` | bool; Racket's `free-identifier=?` |
| `stx_binding_eq(a, b)` | (removed) | duplicate of the above |

**Analysis results** (Stage-1 macros and checks):

| Today | Proposed (`.lang`) |
|---|---|
| `attr_is_const_i64(e)` | `$analysis_is_constant_int64(e)` (bool) |
| `attr_const_i64(e)` | `$analysis_constant_int64(e)` |
| `attr_is_type(e, t)` | `$analysis_has_type(e, t)` (bool) |
| `attr_has_field(e, f)` | `$analysis_has_field(e, f)` (bool) |
| `attr_is_monomorphic(e)` | `$analysis_is_monomorphic(e)` (bool) |
| `attr_num_fields(e)` | `$analysis_field_count(e)` |
| `attr_field_name(e, i)` | `$analysis_field_name(e, i)` |
| `attr_contour_count(e)` | `$analysis_contour_count(e)` |
| `attr_contour_is_const_i64(e, i)` | `$analysis_contour_is_constant_int64(e, i)` (bool) |
| `attr_contour_const_i64(e, i)` | `$analysis_contour_constant_int64(e, i)` |
| `attr_contour_num_fields(e, i)` | `$analysis_contour_field_count(e, i)` |

**Transfer functions** (`prim … transfer` bodies):

| Today | Proposed (`.lang`) |
|---|---|
| `fa_num_args()` | `$transfer_argument_count()` |
| `fa_arg_is_const_i64(i)` | `$transfer_argument_is_constant_int64(i)` (bool) |
| `fa_arg_const_i64(i)` | `$transfer_argument_constant_int64(i)` |
| `fa_emit_const_i64(v)` | `$transfer_result_constant_int64(v)` |
| `fa_emit_i64()` | `$transfer_result_int64()` |

**Grammar** (compile time; in a program macro, requires `grammar` in `allow declarations`):

| Today | Proposed (`.lang`) |
|---|---|
| `grammar_add_rule(prod, rhs, mod)` | `$grammar_add_rule(prod, rhs, mod)` |
| `$left N`, `$right N` | `left(N)`, `right(N)`, `nonassoc(N)` |
| `$binary_op_left N`, `$binary_op_right N` | `op_left(N)`, `op_right(N)` |
| `$unary_op_left N`, `$unary_op_right N` | `unary_left(N)`, `unary_right(N)` |

**Run-time primitives** (`.lang` code writes `$<stem>`; `provide <stem>;`
exposes the unprefixed `<stem>` to programs):

| Today | Proposed (`.lang`) | Program name via `provide` |
|---|---|---|
| `print`, `println` | `$print`, `$println` | `print`, `println` |
| `str_concat`, `str_len`, `str_eq`, `str_slice` | `$string_concat`, `$string_length`, `$string_equal`, `$string_slice` | `string_concat`, `string_length`, `string_equal`, `string_slice` |
| `int_to_str`, `str_to_int` | `$int64_to_string`, `$string_to_int64` | `int64_to_string`, `string_to_int64` |

**Lowering & IF1 primitives** (unified under `$<stem>`, dropping `wb_` / `__wb_`
and abbreviations; visible in source only to `lang_scope_`, never to programs
unless explicitly provided, with C/IF1 backend symbols staying valid C
identifiers internally):

| Today | Proposed (`.lang`) | Notes |
|---|---|---|
| `__wb_is_variant(v, "C", arity, shown)` | `$variant_matches(v, "C", arity, shown)` | used by `.lang` `case` templates |
| `__wb_variant_field(v, "C", i)` | `$variant_field(v, "C", i)` | used by `.lang` `case` templates |
| `wb_match_fail()` | `$match_failure()` | used by `.lang` `case` templates |
| `wb_eq(a, b)`, `wb_ne(a, b)` | `$equal(a, b)`, `$not_equal(a, b)` | core `==` / `!=` lowering + `.lang` templates; restricted to `lang_scope_` |
| `wb_result`, `wb_emit_val`, `wb_check_adt`, `wb_emit_raw` | `$result`, `$emit_value`, `$check_adt`, `$emit_raw` | IF1 lowering primitives |
| `__wb_fn_N`, `__wb_deffn_*`, `__wb_recfn_*` | (internal gensyms, never callable in source) | mapped back to source function names in diagnostics |

### 5.5 Migration

- **Aliases for one step.** Every old name (and `$left` / `$binary_op_left` in
  `grammar`) stays accepted as an alias during M1–M4, with its old `int64`
  result for predicates, and warns once per `.lang` file:
  `warning: 'stx_child' is deprecated; use '$syntax_child'`. The alias is
  removed in M5.
- **A rewrite script,** `tools/rename_primitives.sh`, applies the tables to
  `.lang` and program files (using `$<stem>` in `.lang` files, unprefixed
  `<stem>` in `.ml` / `.mlite` programs, and `left(N)` / `op_left(N)` in
  `grammar` blocks). For predicates it rewrites `stx_text_eq(…) == 1` to
  `$syntax_text_is(…)` (and `== 0` to `not …`). A predicate used any other
  way is left on its old name, and the warning points at it.
- **Size:** 371 uses under `examples/` (`mlite.lang`, the tutorial's steps,
  `mydsl.lang`, `racket_demo.lang`, `scaled.lang` and five minilang
  programs), 245 in `tests/run_tests.sh`, 156 in `docs/`, and 83 in `src/`
  (C++ entry points `_CG_stx_*` keep their symbols; only registrations and
  messages change).
- **Goldens:** the `.dump` / `.trace` goldens contain `.lang` source text
  and change where it does.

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

---

## 7. Alternatives Considered

- **Rename only (D).** Putting every workbench name under a reserved
  prefix and leaving visibility alone makes collisions rarer but controls
  nothing, and still lets programs call the compile-time API and `prim`. §5
  renames for readability. §2 does the controlling.
- **Write compile-time code in a fixed meta-language (E).** It would avoid
  the reserved-word pitfall (a language that reserves `println` couldn't write
  `println(...)` in its own templates) but loses dogfooding: MLite's macros
  read as MLite. §5.2 solves the reserved-word pitfall directly without losing
  dogfooding: `.lang` templates write `$println(...)`, and if the target
  language itself uses `$`, `primitive prefix _wb_;` remaps it.
- **Deleting primitives when the language is defined.** It breaks the
  language's own macros, which run later, while programs compile (§0).
- **An `interface { … }` block** instead of two declarations. It's
  equivalent, but separate `provide` and `allow declarations` lines read like
  `import` / `export` and accumulate naturally across a `.lang` file.

---

## 8. Milestones

| | Work | Tests |
|---|---|---|
| **M0** | Phase-tag primitives; error on compile-time functions at run time (§4) | `stx_call()` and `attr_const_i64(3)` in a program are errors; `str_concat` in a `for_syntax` helper still works |
| **M1** | Uniform `$<stem>` primitive naming + `core(ident)` `.lang`/template augmentation + `primitive prefix` / `use primitive` remapping + `$`-free grammar priority annotations (§5), with deprecated aliases and warnings; bool predicates under the new names; rewrite script; migrate `examples/`, the tutorial, README and `tests/` | every existing test under `$<stem>`; one test per alias (old name works and warns); `primitive prefix _wb_;`, `use primitive`, and local/slot shadowing resolve conflicts with target-language `$` syntax or keywords; bool predicates in `if` with no `== 1` |
| **M2** | `provide` (§2): name maps, renames, `inherited`, `none`, types, `true` / `false`, syntax extensions; resolution rule; LSP hover; MLite declares its interface (using full-word names directly) | a hidden primitive is plain `unbound identifier` (no workbench leak in normal diagnostics), and `$head(x)` in sealed MLite is a syntax error; `as` renames; a template still reaches a hidden `$*` name; use-site syntax spliced into a template cannot; `inherited` and `none`; constructors; `provide true as yes`; the four MLite programs and the tutorial's `step7_is_mlite` |
| **M3** | `allow declarations` (§3); freed words; `none`; the note on a disallowed head; MLite allows `import, export, type, syntax_rule` | `prim …` in an MLite program is a syntax error with the note; `check` usable as an identifier in a sealed language; `.lang` files unaffected; `std/result.mlite`'s `ok_or` still works |
| **M4** | Minilang as a language with its own interface, including `c_call` (§6) | under a language with `provide`, `head(cons(1, nil()))`, `c_call(…)` and `with_tmp(…)` are unbound; minilang programs unchanged |
| **M5** | Docs: a tutorial step "Seal the language"; README; remove the M1 aliases | |

M0 and M1 are independent of each other. M2 needs M0 (§2.5) and should
follow M1, so that interfaces are written with the final names.

---

## 9. Resolved Design Decisions

1. **Default for a language without `provide` or `allow declarations`:**
   inherit the parent's interface (minilang at the root), with no warning when
   `expr` is replaced (so incremental `.lang` steps like `tutorial/step1..7`
   stay clean).
2. **Diagnostics on unprovided names:** never emit a `"the workbench has a
   primitive '...', but <lang> does not provide it"` note in normal runs (no
   workbench/minilang leakage to end users; surface only in `langwb explore`
   or under `--explain`). Keep §3.2's note when a disallowed declaration
   keyword fails to parse at top level.
3. **MLite's vocabulary:** switch `mlite.lang`, `examples/mlite/` and
   `examples/tutorial/` directly to the full-word names (`string_concat`,
   `int64_to_string`, `string_length`, `string_slice`, `string_equal`,
   `string_to_int64`) rather than aliasing them back to `str_*` /
   `int_to_str`.
4. **`$<stem>` default + `.lang` prefix & identifier remapping + `$`-free
   `grammar` (§5.2):** rename *all* workbench primitives (compile-time,
   run-time, and lowering internals `$variant_matches`, `$variant_field`,
   `$match_failure`, `$equal`, `$not_equal`, `$result`) under `$<stem>` by
   default, allow a `.lang` to set a different prefix (`primitive prefix _wb_;`)
   or rename/shadow individual identifiers (`use primitive … as …;` and local
   lexical/`syntax_rule`-slot shadowing), and replace `$left N` /
   `$binary_op_left N` in `grammar` declarations with `left(N)` / `right(N)` /
   `nonassoc(N)` / `op_left(N)` / `op_right(N)` / `unary_left(N)` /
   `unary_right(N)`.
5. **Trusted stdlib modules & custom declaration syntax:** keep stdlib `prim`s
   in `mlite.lang` until a concrete case needs privileged modules; defer
   custom declaration syntax (`datatype` lowered to `type`) and qualified
   module/namespace syntax (`m.f`) to follow-up steps.
