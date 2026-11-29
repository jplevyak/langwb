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
  accumulate.
- A language **without** `provide` passes on its parent's interface. The
  root (the workbench itself) provides everything, which is today's
  behaviour.
- A language **with** `provide` has an explicit interface: exactly the
  listed names, plus its parent's if it says `provide inherited;`.
- `as` renames. The program writes `concat("a", "b")`, and the language's
  own templates keep writing `string_concat`.
- Providing a type provides its constructors, as `export T;` does for
  modules. Constructors can also be listed one by one.

MLite's interface would be:

```text
provide print, println, true, false,
        string_concat as str_concat, string_length as str_len, string_slice as str_slice,
        string_equal as str_eq, int64_to_string as int_to_str,
        fast_pow, power;
```

If MLite kept these names exactly, its programs would not change. A designer
could equally drop the abbreviations here; that's the language's choice, not
the workbench's.

### 2.2 What is affected, and what is not

| Kind of name | Under an explicit interface |
|---|---|
| Workbench primitives (`println`, `string_concat`, …) | only if provided |
| Call macros (`fast_pow`, minilang's `with_tmp`, `pow_opt`) | only if provided |
| Constructors of types the `.lang` declares | only if provided |
| `true`, `false` | only if provided (so a language can spell them `yes` / `no`) |
| Syntax extensions (`using syntax power`) | only if provided |
| The compile-time API (`syntax_*`, `analysis_*`, `transfer_*`) | never at run time (§4); in a program's own macro bodies only where §3 allows them |
| Internals (`variant_matches`, `variant_field`, `match_failure`, `__wb_fn_N`) | never |
| The program's own definitions, its imports, the constructors it imports | always (they are the program's) |
| Grammar productions and the form macros keyed on them | unaffected: syntax is controlled by the grammar |
| `check call`, hooks | unaffected: they are not names |

### 2.3 The resolution rule

When a name has no lexical binding and would fall back to the workbench, the
resolver decides by the identifier's scopes:

1. If it carries a **language scope**, it was written by the language and
   sees everything (today's behaviour). Use-site syntax spliced into a
   template loses the language scope in the hygiene flip. So a program can't
   reach a hidden primitive by passing `syntax_form()` as a macro argument.
2. Otherwise, it belongs to the module whose **module scope** it carries.
   It sees that module's language's interface, with renames mapped to the
   canonical name before lookup.
3. A name that is not visible is unbound:

```text
<input>:3:0: error: unbound identifier 'head'
<input>:3:0: note: the workbench has a primitive 'head', but mlite does not provide it
```

The note helps whoever is designing the language. For the people using the
language it may be noise; see the open questions (§9).

### 2.4 Where it is enforced

All of these already run with the identifier's scopes in hand:

- `src/ifa_bridge/bridge.cc` `resolve_node` and `lower_expr`: the fallback
  to `true` / `false` (Ident), constructors (`visible_to`), primitives
  (`prims->has`), and the `__wb_is_variant` / `__wb_variant_field` special
  cases.
- `src/macro/expander.cc` `MacroExpander::find_call_macro`: a program's
  call to an unprovided macro is an ordinary (unbound) call.
- The `using syntax` handler (`init_using_syntax_hook`) for syntax-extension
  names.
- The LSP's hover and definition index (`src/workbench/lsp.cc`), so the
  editor shows a provided name with its canonical one ("`concat`: workbench
  primitive `string_concat`, provided by mlite").

The evaluation keeps one table, from module scope to interface, plus the set
of language scopes. Both are known when each module starts:
`rescope_lang_macros` allocates the language scope, and `begin_entry` /
`import_module_file` allocate the module scope. The interface itself, a name
map plus the allowed declarations of §3, lives in the language's snapshot
`Workbench`, with the rest of the language.

### 2.5 Phase 1 inside a program

A program that is allowed to declare macros (§3) writes compile-time code.
Its bodies need the compile-time API: a `macro` body calls `syntax_form()`.
The rule is that **a declaration's body sees the API its declaration kind
needs**. A procedural `macro` / `form_macro` / `stage1_macro` / `stage1_form_macro`, a `check`, a
`for_syntax` and a `prim … transfer` body see the compile-time API. A
`syntax_rule` template sees the program's interface, as ordinary code does.
Allowing a declaration kind is what grants its API.

---

## 3. Proposal C: `allow declarations` — What a Program May Declare

### 3.1 Syntax

```text
allow declarations import, export, type, syntax_rule;
allow declarations inherited;      # the parent language's set
```

The same inheritance applies as for `provide`. Without the declaration, a
language passes its parent's set on, and the root allows everything (today).

| Kind | What it lets a program do |
|---|---|
| `import`, `export` | modules |
| `type` | algebraic data types |
| `syntax_rule` | hygienic template macros |
| `macro`, `form_macro`, `stage1_macro`, `stage1_form_macro` | procedural macros (grants the compile-time API, §2.5) |
| `for_syntax` | compile-time helpers |
| `check` | static checks |
| `grammar`, `syntax_ext` | changing the language's syntax |
| `hook` | interposing on core forms |
| `prim` | binding C functions (an escape hatch to all of libc) |

`.lang` files are language definitions and are never restricted.

### 3.2 Effect

For a program module whose language restricts declarations, the declaration
grammar (`decl_grammar_`, `Workbench::init_decl_grammar`) is built with only
the allowed heads. A disallowed head is **not detected at all**, so the
language's own grammar decides what the text means:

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
primitive with the phases it may be called in:

- **compile time only:** the syntax, analysis and transfer API (41 names,
  `register_meta_abi_prims`, `src/ifa_bridge/meta_abi.cc`) and
  `grammar_add_rule`;
- **both:** the run-time primitives (a `for_syntax` helper may call
  `string_concat`).

The lowering context records which phase it is lowering. Macro, check,
`for_syntax` and transfer bodies lower at phase 1, and everything else at
phase 0. A phase-0 use of a compile-time function is then an error, not a
silent `0`:

```text
<input>:2:0: error: 'syntax_form' is a compile-time function: call it in a macro, check or for_syntax body
```

This needs no design decision from a language designer, and §2.5 relies on
it.

---

## 5. Naming: Primitives That Read as What They Are

### 5.1 Problems with the names today

- **Abbreviated prefixes** (`stx_`, `attr_`, `fa_`, `str_`) that a reader
  has to decode, and `fa_` (flow analysis) means nothing to a language
  designer.
- **Abbreviated words** inside names: `num`, `arg`, `const`, `loc`, `prop`,
  `id`, `eq`, `i64`.
- **Names that misdescribe.** `stx_call()` is the form being expanded,
  which for a form macro, a check or a hook is not a call. `stx_splice`
  replaces a placeholder. `stx_symbol_eq` tests which grammar production a
  node came from.
- **Predicates return `int64`**, so every test reads `== 1`
  ([FL-8](STEP11_DOGFOOD_LANG.md)).
- **Duplicates:** `stx_binding_eq` is `stx_free_id_eq`.
- **Internals in three spellings:** `__wb_is_variant`, `wb_match_fail`,
  `wb_eq`.

### 5.2 Options for making a primitive recognizable

| Option | Example | For | Against |
|---|---|---|---|
| **N1. Full-word area prefix** | `syntax_child(n, 1)`, `analysis_constant_int64(e)` | a valid identifier in every grammar with C-like identifiers; reads as English; the area words form a small documented set | the area words are ordinary words a program could also use; harmless once programs see only what their language provides (§2) |
| N2. One root prefix | `langwb_syntax_child` | unmistakable | long, and repeats in every call |
| N3. Qualified names | `syntax.child(n, 1)` | reads best; matches qualified module imports (`m.f`, a Step 12.5 leftover) | needs `.` field syntax in the language, and the template parser to resolve `syntax` as a namespace before field access; a language without `.` can't spell it |
| N4. A sigil | `%syntax_child`, Racket's `#%app` | visibly special | each language's identifier regex decides whether `%` is legal, and templates are parsed with the language's grammar, so it doesn't work everywhere |

**Recommendation: N1 as the canonical spelling**, with N3 as sugar when
qualified imports are implemented: the workbench becomes a module whose
areas are namespaces, so `syntax.child` resolves to `syntax_child`. Being
recognizable then comes from three things:

- the area word at the front of every compile-time name;
- §2, which keeps all of them out of programs;
- tooling: LSP hover labels a primitive "workbench primitive (compile
  time)", and the explorer marks it.

### 5.3 Rules for the new names

1. **One area word per family:** `syntax_` (syntax objects), `analysis_`
   (what IFA concluded, for Stage-1 macros and checks), `transfer_` (inside a
   `prim … transfer` body), `grammar_`, `string_`, `variant_` (ADT
   internals).
2. **Whole words.** `count`, not `num`; `argument`, not `arg`; `constant`,
   not `const`; `location`, `property`, `identifier`. Type names are spelled
   as diagnostics spell them: `int64`.
3. **Predicates are `is_` / `has_` / `…_is` and return `bool`.** The old
   names keep returning `int64` while they last, so existing `== 1` code
   keeps type-checking.
4. **Say what it does:** `syntax_form` (the form being expanded or
   checked), `syntax_replace` (a placeholder), `syntax_production_is`.

### 5.4 The renames

**Syntax objects** (compile time):

| Today | Proposed | Notes |
|---|---|---|
| `stx_call()` | `syntax_form()` | the form being expanded, checked or hooked |
| `stx_arg(n, i)` | `syntax_argument(n, i)` | |
| `stx_num_args(n)` | `syntax_argument_count(n)` | |
| `stx_child(n, i)` | `syntax_child(n, i)` | |
| `stx_num_children(n)` | `syntax_child_count(n)` | |
| `stx_text(n)` | `syntax_text(n)` | |
| `stx_text_eq(n, s)` | `syntax_text_is(n, s)` | bool |
| `stx_symbol_eq(n, p)` | `syntax_production_is(n, p)` | bool |
| `stx_is_core(n, k)` | `syntax_core_form_is(n, k)` | bool |
| `stx_is_ident(n)` | `syntax_is_identifier(n)` | bool |
| `stx_parse(nt, text)` | `syntax_parse(nt, text)` | |
| `stx_splice(t, ph, n)` | `syntax_replace(t, ph, n)` | replaces placeholder `ph` in `t` |
| `stx_int(v)` | `syntax_int64(v)` | |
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

**Analysis results** (Stage-1 macros and checks):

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

**Transfer functions** (`prim … transfer` bodies):

| Today | Proposed |
|---|---|
| `fa_num_args()` | `transfer_argument_count()` |
| `fa_arg_is_const_i64(i)` | `transfer_argument_is_constant_int64(i)` (bool) |
| `fa_arg_const_i64(i)` | `transfer_argument_constant_int64(i)` |
| `fa_emit_const_i64(v)` | `transfer_result_constant_int64(v)` |
| `fa_emit_i64()` | `transfer_result_int64()` |

**Run-time primitives** (programs see them only if their language provides
them, possibly renamed):

| Today | Proposed |
|---|---|
| `print`, `println` | unchanged |
| `str_concat`, `str_len`, `str_eq`, `str_slice` | `string_concat`, `string_length`, `string_equal`, `string_slice` |
| `int_to_str`, `str_to_int` | `int64_to_string`, `string_to_int64` |
| `grammar_add_rule` | unchanged |

**Internals** (what languages lower to; never visible to programs):

| Today | Proposed |
|---|---|
| `__wb_is_variant(v, "C", arity, shown)` | `variant_matches(v, "C", arity, shown)` |
| `__wb_variant_field(v, "C", i)` | `variant_field(v, "C", i)` |
| `wb_match_fail()` | `match_failure()` |
| `wb_eq`, `wb_ne`, `wb_result` | `equal`, `not_equal`, `result` (internal) |
| `__wb_fn_N`, `__wb_deffn_*`, `__wb_recfn_*` | unchanged: generated, never written, and already mapped back in diagnostics |

### 5.5 Migration

- **Aliases for one step.** Every old name stays registered as an alias of
  its new one, with its old `int64` result for predicates, and warns once per
  `.lang` file: `warning: 'stx_child' is deprecated; use 'syntax_child'`.
  The alias is removed in the following step.
- **A rewrite script,** `tools/rename_primitives.sh`, applies the table to
  `.lang` and program files. For predicates it rewrites `stx_text_eq(…) ==
  1` to `syntax_text_is(…)` (and `== 0` to `not …`). A predicate used any
  other way is left on its old name, and the warning points at it.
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
  the reserved-word pitfall (a language that reserves `println` can't write
  `println(...)` in its own templates) but loses dogfooding: MLite's macros
  read as MLite. A narrower fix for that pitfall is a template escape,
  `syntax_primitive("println")`, returning an identifier that carries the
  language scope.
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
| **M1** | The renames (§5) with deprecated aliases and warnings; bool predicates under the new names; rewrite script; migrate `examples/`, the tutorial, README and `tests/` | every existing test under the new names; one test per alias (old name works and warns); bool predicates in `if` with no `== 1` |
| **M2** | `provide` (§2): name maps, renames, `inherited`, types, `true` / `false`, syntax extensions; resolution rule; LSP hover; MLite declares its interface | a hidden primitive is unbound with the note; `as` renames; a template still reaches a hidden name; use-site syntax spliced into a template cannot; `inherited`; constructors; `provide true as yes`; the four MLite programs and the tutorial's `step7_is_mlite` |
| **M3** | `allow declarations` (§3); freed words; the note on a disallowed head; MLite allows `import, export, type, syntax_rule` | `prim …` in an MLite program is a syntax error with the note; `check` usable as an identifier in a sealed language; `.lang` files unaffected; `std/result.mlite`'s `ok_or` still works |
| **M4** | Minilang as a language with its own interface (§6) | under a language with `provide`, `head(cons(1, nil()))` and `with_tmp(…)` are unbound; minilang programs unchanged |
| **M5** | Docs: a tutorial step "Seal the language"; README; remove the M1 aliases | |

M0 and M1 are independent of each other. M2 needs M0 (§2.5) and should
follow M1, so that interfaces are written with the final names.

---

## 9. Open Questions

1. **Default for a language without `provide`.** "Everything" keeps every
   existing language working (recommended). A warning when a language
   replaces `expr` but declares no interface would nudge designers toward
   declaring one.
2. **The "not provided" note.** It is the right message for a language's
   designer and possibly noise for its users. One option is to show it only
   when the program's directory is the language's, or under a flag.
3. **Trusted modules.** A stdlib module that needs a disallowed declaration
   (a `prim`) has to live in the `.lang` today. A `.lang` could name modules
   that get the language's privileges. Wait for a case MLite doesn't solve.
4. **Giving the workbench's declarations the language's syntax**
   (`datatype` for `type`): a core form for each declaration, so a grammar
   rule can lower to it. This builds on §3's freed words; not in this step.
5. **Qualified names (N3).** They arrive with qualified module imports
   (`m.f`, a Step 12.5 leftover), with the workbench as a module and its areas
   as namespaces.
