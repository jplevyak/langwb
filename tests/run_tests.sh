#!/usr/bin/env bash
set -euo pipefail

LANGWB="${1:-./langwb}"
PASS=0
FAIL=0

# Tests run in parallel: each `expect_*`-style check is a background job
# (at most LANGWB_TEST_JOBS at a time, default: the number of CPUs) that
# records its pass/fail counts and failure output in its own file; results
# are tallied, and failures printed in test order, at the end. Setup steps
# (writing test inputs) and inline checks run in order in the main shell, so
# a check started after its inputs are written sees them.
TEST_JOBS="${LANGWB_TEST_JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
TEST_RESULTS_DIR=$(mktemp -d "${TMPDIR:-/tmp}/langwb_results.XXXXXX")
trap 'rm -rf "$TEST_RESULTS_DIR"' EXIT
# Portable `timeout` shim for macOS when GNU coreutils `timeout` is absent.
if ! command -v timeout >/dev/null 2>&1; then
  mkdir -p "$TEST_RESULTS_DIR/bin"
  if command -v gtimeout >/dev/null 2>&1; then
    ln -s "$(command -v gtimeout)" "$TEST_RESULTS_DIR/bin/timeout"
  else
    cat > "$TEST_RESULTS_DIR/bin/timeout" <<'PYSH'
#!/usr/bin/env python3
import os, signal, subprocess, sys
secs = float(sys.argv[1])
p = subprocess.Popen(sys.argv[2:], start_new_session=True)
try:
    sys.exit(p.wait(timeout=secs))
except subprocess.TimeoutExpired:
    try:
        os.killpg(p.pid, signal.SIGTERM)
        p.wait(timeout=1)
    except Exception:
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except Exception:
            pass
    sys.exit(124)
PYSH
    chmod +x "$TEST_RESULTS_DIR/bin/timeout"
  fi
  export PATH="$TEST_RESULTS_DIR/bin:$PATH"
fi
# Compiled grammar tables (FC-38) go to this run's own directory, not ~/.cache.
export LANGWB_GRAMMAR_CACHE="$TEST_RESULTS_DIR/grammars"
# So do compiled meta modules (a language's macros and checks), unless
# LANGWB_TEST_META_CACHE names one to share between runs (a second run with
# it finds every module cached by another test's).
export LANGWB_META_CACHE="${LANGWB_TEST_META_CACHE:-$TEST_RESULTS_DIR/meta}"
TEST_SEQ=0
TEST_RUNNING=0
run_test_async() {
  TEST_SEQ=$((TEST_SEQ + 1))
  local id
  id=$(printf '%06d' "$TEST_SEQ")
  if ((TEST_RUNNING >= TEST_JOBS)); then
    wait -n || true
    TEST_RUNNING=$((TEST_RUNNING - 1))
  fi
  (
    PASS=0
    FAIL=0
    local t0=$EPOCHREALTIME
    "$@" 2>"$TEST_RESULTS_DIR/$id.err"
    echo "$PASS $FAIL" >"$TEST_RESULTS_DIR/$id.res"
    if [[ -n "${LANGWB_TEST_TIMING:-}" ]]; then
      echo "$t0 $EPOCHREALTIME $1 ${2:0:60}" >"$TEST_RESULTS_DIR/$id.time"
    fi
  ) &
  TEST_RUNNING=$((TEST_RUNNING + 1))
}
expect_eval() { run_test_async _expect_eval "$@"; }
# LSP evaluations run in a worker with a timeout; under the parallel test load
# an MLite document can take several times its ~2.5 s.
export LANGWB_LSP_TIMEOUT_MS="${LANGWB_LSP_TIMEOUT_MS:-60000}"
expect_error() { run_test_async _expect_error "$@"; }
expect_diag() { run_test_async _expect_diag "$@"; }
expect_stdout() { run_test_async _expect_stdout "$@"; }
expect_file() { run_test_async _expect_file "$@"; }
expect_file_error() { run_test_async _expect_file_error "$@"; }
expect_flag_contains() { run_test_async _expect_flag_contains "$@"; }
fl20_check() { run_test_async _fl20_check "$@"; }
lsp_expect() { run_test_async _lsp_expect "$@"; }
m4_expect_whiles() { run_test_async _m4_expect_whiles "$@"; }
wait_for_tests() {
  wait || true
  TEST_RUNNING=0
  local f p q
  for f in "$TEST_RESULTS_DIR"/*.res; do
    [[ -e "$f" ]] || continue
    read -r p q <"$f"
    PASS=$((PASS + p))
    FAIL=$((FAIL + q))
    [[ -s "${f%.res}.err" ]] && cat "${f%.res}.err" >&2
  done
  if [[ -n "${LANGWB_TEST_TIMING:-}" ]]; then
    echo "slowest tests (seconds):" >&2
    cat "$TEST_RESULTS_DIR"/*.time 2>/dev/null |
      awk '{ t = $2 - $1; $1 = ""; $2 = ""; printf "%7.2f %s\n", t, $0 }' | sort -rn | head -25 >&2
  fi
  rm -f "$TEST_RESULTS_DIR"/*.res "$TEST_RESULTS_DIR"/*.err "$TEST_RESULTS_DIR"/*.time
}

_expect_eval() {
  local name="$1"
  local expr="$2"
  local expected="$3"
  local got
  if ! got="$("$LANGWB" -e "$expr" 2>&1)"; then
    echo "FAIL [$name]: exited non-zero: $got" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  if [[ "$got" != "$expected" ]]; then
    echo "FAIL [$name]: got '$got', expected '$expected'" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  PASS=$((PASS + 1))
}

_expect_error() {
  local name="$1"
  local expr="$2"
  local pattern="$3"
  local out
  if out="$("$LANGWB" -e "$expr" 2>&1)"; then
    echo "FAIL [$name]: expected error matching '$pattern', but succeeded with '$out'" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  if ! grep -Fq -- "$pattern" <<<"$out"; then
    echo "FAIL [$name]: stderr did not contain '$pattern'; got:" >&2
    echo "$out" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  PASS=$((PASS + 1))
}

# Evaluates an expression that must fail and compares its diagnostics (stderr
# without the final `langwb: evaluation failed`) with the expected lines.
_expect_diag() {
  local name="$1"
  local expr="$2"
  local expected="$3"
  local out
  if out="$("$LANGWB" -e "$expr" 2>&1)"; then
    echo "FAIL [$name]: expected an error, but succeeded with '$out'" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  out="$(grep -v '^langwb: evaluation failed$' <<<"$out" || true)"
  if [[ "$out" != "$expected" ]]; then
    echo "FAIL [$name]: diagnostics differ; got:" >&2
    echo "$out" >&2
    echo "expected:" >&2
    echo "$expected" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  PASS=$((PASS + 1))
}

# Like `expect_eval`, comparing stdout only (for programs that also warn).
_expect_stdout() {
  local name="$1"
  local expr="$2"
  local expected="$3"
  local got
  if ! got="$("$LANGWB" -e "$expr" 2>/dev/null)"; then
    echo "FAIL [$name]: exited non-zero: $got" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  if [[ "$got" != "$expected" ]]; then
    echo "FAIL [$name]: got '$got', expected '$expected'" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  PASS=$((PASS + 1))
}

# Runs a program file and compares its stdout (plus the printed result) with
# the golden `<file-without-extension>.expected`.
_expect_file() {
  local name="$1"
  local file="$2"
  local golden="${file%.*}.expected"
  local got
  if ! got="$("$LANGWB" "$file" 2>&1)"; then
    echo "FAIL [$name]: exited non-zero: $got" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  if [[ "$got" != "$(cat "$golden")" ]]; then
    echo "FAIL [$name]: output differs from $golden; got:" >&2
    echo "$got" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  PASS=$((PASS + 1))
}

# Runs a file that must fail; its output must contain the pattern.
_expect_file_error() {
  local name="$1"
  local file="$2"
  local pattern="$3"
  local out
  if out="$("$LANGWB" "$file" 2>&1)"; then
    echo "FAIL [$name]: expected error matching '$pattern', but succeeded with '$out'" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  if ! grep -Fq -- "$pattern" <<<"$out"; then
    echo "FAIL [$name]: output did not contain '$pattern'; got:" >&2
    echo "$out" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  PASS=$((PASS + 1))
}

_expect_flag_contains() {
  local name="$1"
  local flag="$2"
  local target="$3"
  local pattern="$4"
  local out
  if [[ "$target" == *.ml ]]; then
    out="$("$LANGWB" "$flag" "$target" 2>&1)"
  else
    out="$("$LANGWB" "$flag" -e "$target" 2>&1)"
  fi
  if ! grep -Fq -- "$pattern" <<<"$out"; then
    echo "FAIL [$name]: output did not contain '$pattern'; got:" >&2
    echo "$out" >&2
    FAIL=$((FAIL + 1))
    return
  fi
  PASS=$((PASS + 1))
}

# 1. Analysis-stage fallbacks (§2.3)
expect_eval "pow_opt_runtime_fallback" \
  "pow_opt(2, runtime_val(5))" "32"

expect_eval "pow_opt_merged_contours_fallback" \
  "let f = fn(n) => pow_opt(2, n) in f(3) + f(4)" "24"

expect_eval "guest_analysis_stage_decline_fallback" '
  prim my_abs c_call "labs";
  analysis_macro my_abs =>
    let c = syntax_form() in
    if analysis_is_constant_int64(syntax_argument(c, 0))
    then syntax_parse("expr", "999")
    else c;
  my_abs(0 - 7) + my_abs(runtime_val(0 - 11))
' "1010"

# An analysis macro that never stops waiting: at the round limit the stage
# says which macro waited, and makes it decide (it doesn't stop silently).
out_round_limit=$("$LANGWB" -e '
  analysis_macro spin =>
    let c = syntax_form() in
    if analysis_is_final_round() == 1 then syntax_parse("expr", "7")
    else syntax_template("expr", "spin(0 + $1)", syntax_argument(c, 0));
  spin(1)
' 2>&1)
if [[ "$out_round_limit" == "<input>:6:2: warning: the analysis stage stopped after 16 rounds while 'spin' was still waiting for its arguments to be analyzed; it decides with what the analysis knows now
7" ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [analysis_stage_round_limit_warns]: got '$out_round_limit'" >&2
  FAIL=$((FAIL + 1))
fi

# 2. Deeper hygiene tests (§2.9)
expect_eval "hygiene_nested_with_tmp" \
  "let tmp = 100 in with_tmp(10, with_tmp(20, tmp))" "130"

expect_eval "hygiene_nested_syntax_rule" '
  syntax_rule triple($x:expr) => "let tmp = $x in tmp + tmp + tmp";
  let tmp = 5 in triple(triple(tmp))
' "45"

expect_eval "hygiene_aif_inside_with_tmp" \
  "let tmp = 100 in with_tmp(5, aif tmp + 2 then it * 3 else 0)" "311"

expect_eval "hygiene_macro_defining_binder_for_another" '
  syntax_rule add_ten($x:expr) => "let tmp = 10 in $x + tmp";
  syntax_rule mul_two($x:expr) => "let tmp = 2 in $x * tmp";
  let tmp = 7 in add_ten(mul_two(tmp))
' "24"

# 3. Golden --dump-expanded & --dump-attrs checks (§2.9)
expect_flag_contains "golden_dump_expanded_unroll" \
  "--dump-expanded" "let x = 2 in pow_opt(x, 3)" "=== Expanded SyntaxObj ==="

expect_flag_contains "golden_dump_attrs_reflect" \
  "--dump-attrs" "examples/minilang/reflect.ml" "fields={x,y,z}"

# 4. Negative diagnostic tests (§2.9)
expect_error "neg_sum_fields_non_record" \
  "sum_fields(42)" "analysis macro 'sum_fields' declined"

expect_error "neg_unbound_ident" \
  "let x = 1 in y + 1" "unbound identifier 'y'"

expect_error "neg_syntax_error" \
  "1 + * 3" "syntax error"

# 5. Core role annotations, resolution pass, letrec, general calls, & traces (§2.4, §2.7, §2.8)
expect_eval "letrec_sum_to_10" \
  "rec r = fn(n) => if n < 1 then 0 else n + r(n - 1) in r(10)" "55"

expect_error "neg_nonrec_let_callee_unbound" \
  "let r = fn(n) => if n < 1 then 0 else n + r(n - 1) in r(10)" "unbound identifier 'r'"

expect_eval "general_call_iife" \
  "(fn(x) => x * 2)(21)" "42"

expect_eval "general_call_record_field" \
  "let p = { f: fn(x) => x + 1 } in p.f(41)" "42"

expect_eval "custom_core_let_surface" \
  'grammar expr += "[a-zA-Z_][a-zA-Z0-9_]*" '\'':='\'' expr '\'';'\'' expr right(0) core(let, bind=0, rhs=2, body=4); x := 10; y := x * 4; y + 2' \
  "42"

expect_error "neg_unexpanded_3child_form" \
  'grammar expr += '\''foo'\'' '\''bar'\'' expr; foo bar 1' \
  "unexpanded syntax form 'expr'"

expect_diag "neg_macro_origin_trace" \
  'syntax_rule bad_ref($x:expr) => "$x + missing_var"; bad_ref(1)' \
  "$(printf "<input>:1:52: error: unbound identifier 'missing_var'\n<input>:1:52: note: in expansion of 'bad_ref'")"
# Step 12 M2: type errors in the guest's terms. A value with a role names it
# (a description from `syntax_describe`, else the construct the user wrote);
# operands name their operator; internal function names are not shown; the
# same error at one place for several types (contours) is one diagnostic.
expect_diag "diag_stx_describe_names_role" \
  'macro nt => let c = syntax_form() in syntax_describe(syntax_replace(syntax_parse("expr", "if __a__ then 0 else 1"), "__a__", syntax_argument(c, 0)), "operand of '"'"'nt'"'"'"); nt(5)' \
  "$(printf "<input>:1:169: error: operand of 'nt' must be bool, got int64\n<input>:1:169: note: in expansion of 'nt'")"
expect_diag "diag_template_condition_names_macro" \
  'syntax_rule tst($x:expr) => "if $x then 1 else 2"; tst(3)' \
  "$(printf "<input>:1:51: error: condition in 'tst' must be bool, got int64\n<input>:1:51: note: in expansion of 'tst'")"
expect_diag "diag_same_place_types_merged" 'def f = fn(a) => a + 1; f("s") + f(true)' \
  "$(printf "<input>:1:19: error: invalid operand to '+': string or bool\n<input>:1:24: note: called from here\n<input>:1:33: note: called from here")"
expect_diag "diag_function_display_names" 'def g = fn(x) => x; 1 + g' \
  "<input>:1:22: error: invalid operand to '+': function 'g'"
expect_diag "diag_anonymous_function_display_name" '1 + fn(x) => x' \
  "<input>:1:2: error: invalid operand to '+': function at 1:4"
# Step 12 M2 (FL-11): a node a macro template introduces is located at the
# macro call (not at its offset in the template), and each expansion step is a
# note, innermost first.
expect_diag "macro_template_node_at_call_site_nested" \
  'syntax_rule inner($x:expr) => "$x + missing_v"; syntax_rule outer($x:expr) => "inner($x)"; 1 + outer(2)' \
  "$(printf "<input>:1:95: error: unbound identifier 'missing_v'\n<input>:1:95: note: in expansion of 'inner'\n<input>:1:95: note: in expansion of 'outer'")"

expect_eval "recursive_variadic_guest_macro" '
  macro sum_all =>
    let c = syntax_form() in
    let n = syntax_argument_count(c) in
    rec loop = fn(c, n, i) =>
      if i == n - 1 then syntax_argument(c, i)
      else syntax_replace(syntax_replace(syntax_parse("expr", "(__a__ + __b__)"), "__a__", syntax_argument(c, i)), "__b__", loop(c, n, i + 1))
    in loop(c, n, 0);
  sum_all(10, 20, 7, 5)
' "42"

expect_eval "stx_is_core_query" '
  macro check_datum =>
    let a = syntax_argument(syntax_form(), 0) in
    if syntax_core_form_is(a, "datum") then a else syntax_parse("expr", "0");
  check_datum(42) + check_datum(1 + 2)
' "42"

# 6. Seq/Define partial expansion, self-hosted decl grammar, mid-file decls,
#    macro-generated grammar, ellipsis syntax_rule, binding queries, & bare #lang prelude
expect_eval "seq_mutual_recursion" \
  "{ def is_even = fn(n) => if n == 0 then 1 else is_odd(n - 1); def is_odd = fn(n) => if n == 0 then 0 else is_even(n - 1); is_even(10) * 40 + is_odd(7) * 2 }" \
  "42"

expect_eval "seq_macro_generated_define" '
  macro def_double =>
    let c = syntax_form() in
    syntax_replace(syntax_replace(syntax_parse("stmt", "def __n__ = __v__ * 2"), "__n__", syntax_argument(c, 0)), "__v__", syntax_argument(c, 1));
  { def_double(x, 21); x }
' "42"

expect_eval "mid_file_declaration" \
  'def a = 10; syntax_rule add_ten($x:expr) => "$x + 10"; add_ten(a + 22)' "42"

expect_eval "macro_generated_grammar_mid_file" '
  macro install_bang =>
    let r1 = grammar_add_rule("expr", "bang_expr", "") in
    let r2 = grammar_add_rule("bang_expr", "'\''!'\'' expr", "$right 5") in
    syntax_parse("expr", "0");
  syntax_rule form bang_expr(_ $x:expr) => "($x * 2)";
  install_bang(0);
  !21
' "42"

expect_eval "syntax_rule_variadic_ellipsis" \
  'syntax_rule sum_v($xs:expr...) => "($xs + ...)"; sum_v(10, 20, 7, 5)' "42"

expect_eval "stx_binding_eq_query" '
  macro same_id =>
    let c = syntax_form() in
    if syntax_free_identifiers_equal(syntax_argument(c, 0), syntax_argument(c, 1))
    then syntax_parse("expr", "42")
    else syntax_parse("expr", "0");
  let x = 1 in same_id(x, x) + same_id(x, y)
' "42"

# Bare mode: zero C++ grammar rules, booted completely from examples/langs/prelude.lang
bare_out="$("$LANGWB" --bare -e $'#lang prelude\nlet tmp = 10 in unless 1 > 2 then with_tmp(5, tmp + 27) else 0' 2>&1)"
if [[ "$bare_out" != "42" ]]; then
  echo "FAIL [bare_prelude_lang]: got '$bare_out', expected '42'" >&2
  FAIL=$((FAIL + 1))
else
  PASS=$((PASS + 1))
fi

# 7. Contour-aware analysis-stage & demand-driven constant splitting (§2.2)
expect_eval "contour_polymorphic_sum_fields" \
  "let f = fn(p) => sum_fields(p) in f({ x: 10, y: 20 }) + f({ a: 5, b: 7 })" "42"

expect_flag_contains "contour_demand_split_pow_opt_unrolls" \
  "--dump-expanded" "let f = fn(n) => pow_opt(2, n) in f(3) + f(4)" "b * b * b * b"

expect_eval "contour_mixed_const_and_runtime_fallback" \
  "let f = fn(n) => pow_opt(2, n) in f(3) + f(runtime_val(4))" "24"

expect_eval "contour_guest_analysis_macro_demand_split" '
  analysis_macro bonus_if_const =>
    let c = syntax_form() in
    if analysis_is_constant_int64(syntax_argument(c, 0))
    then syntax_parse("expr", "20")
    else syntax_parse("expr", "2");
  let f = fn(x) => bonus_if_const(x) in f(1) + f(2) + f(runtime_val(3))
' "42"

expect_eval "contour_attr_meta_abi_queries" '
  analysis_macro count_ctrs =>
    syntax_int64(analysis_contour_count(syntax_argument(syntax_form(), 0)));
  let f = fn(x) => count_ctrs(x) in f(1) + f({ a: 2 })
' "4"

# 8. Copilot PR #3 regression tests
expect_error "copilot_invalid_binop_role" \
  'grammar expr += expr '\''@'\'' expr left(3) core(binop, lhs=0, rhs=2); 1 @ 2' \
  "invalid core(binop)"

expect_error "copilot_invalid_field_role" \
  'grammar expr += expr '\''->'\'' "[a-zA-Z_][a-zA-Z0-9_]*" left(5) core(field, obj=0); let p = { a: 1 } in p->a' \
  "invalid core(field)"

expect_eval "copilot_const_contour_attr" '
  analysis_macro check_const_ctr =>
    let a = syntax_argument(syntax_form(), 0) in
    if analysis_contour_count(a) == 1 then syntax_int64(analysis_contour_constant_int64(a, 0)) else syntax_parse("expr", "0");
  check_const_ctr(42)
' "42"

expect_eval "copilot_custom_core_app_args" '
  grammar expr += '\''invoke'\'' expr '\''with'\'' args right(0) core(app, fn=1, args=3);
  syntax_rule first($a:expr, $b:expr) => "$a";
  invoke first with 42, 99
' "42"

expect_eval "copilot_free_id_eq_literal" '
  macro is_else =>
    let c = syntax_form() in
    if syntax_free_identifiers_equal(syntax_argument(c, 0), syntax_parse("expr", "otherwise"))
    then syntax_parse("expr", "1")
    else syntax_parse("expr", "0");
  is_else(otherwise) * 10 + is_else(foo) + (let otherwise = 99 in is_else(otherwise))
' "10"

expect_error "copilot_local_expand_depth_limit" \
  'macro loop => syntax_expand(syntax_form()); loop(1)' \
  "exceeded max depth"

expect_eval "copilot_pow_fallback_no_overflow" \
  "pow_opt(3037000500, runtime_val(1))" "3037000500"

expect_eval "copilot_syntax_rule_no_placeholder_collision" '
  syntax_rule m($x:expr) => "let __pat_x__ = 10 in $x + __pat_x__";
  let y = 1 in m(y)
' "11"

expect_eval "copilot_forward_ref_guest_macro" '
  macro outer => identity(syntax_argument(syntax_form(), 0));
  macro identity => syntax_argument(syntax_form(), 0);
  outer(42)
' "42"

expect_eval "copilot_grammar_prefix_custom_semi_after_def" \
  'grammar expr += "[a-zA-Z_][a-zA-Z0-9_]*" '\'':='\'' expr '\'';'\'' expr right(0) core(let, bind=0, rhs=2, body=4); def a = 2; x := 10; x * a' \
  "20"

expect_eval "copilot_module_begin_once_on_seq" \
  $'#lang mydsl\ndef a = 32; a + magic' "42"

expect_error "copilot_multiline_top_level_loc" \
  $'def a = 1;\ndef b = 2;\ny' "3:0: error: unbound identifier 'y'"

expect_eval "copilot_scope_aware_syntax_sig" '
  syntax_rule choose($n:expr, $x:expr) => "let x = 2 in if_const($n, x, $x)";
  let f = fn(n, x) => choose(n, x) in f(1, 5) + f(runtime_val(2), 7)
' "9"

expect_eval "copilot_dynamic_dispatch_not_redirected" \
  "let f = fn(n) => pow_opt(2, n) in let h = if runtime_val(0) != 0 then f else fn(n) => 1000 in h(3) + h(4)" \
  "2000"

expect_eval "copilot_hygienic_clone_names" \
  "let f = fn(n) => pow_opt(2, n) in let __c_f_0 = fn(n) => 1000 in f(3) + f(4)" \
  "24"

expect_eval "copilot_head_first_analysis_stage_discarded_branch" \
  "if_const(1, 42, sum_fields(0))" "42"

# 9. Hardening Step 4.5 — Real closure capture (§2.1)
expect_eval "closure_capture_outer_let" \
  "let a = 5 in let f = fn(x) => x + a in f(1)" "6"

expect_eval "closure_capture_returning_closure" \
  "let mk = fn(a) => fn(x) => x + a in mk(5)(1)" "6"

expect_eval "closure_capture_nested_curried" \
  "let mk = fn(a) => fn(b) => fn(c) => a + b * c in mk(2)(4)(10)" "42"


expect_eval "closure_capture_recursive" \
  "let base = 10 in rec f = fn(n) => if n == 0 then base else n + f(n - 1) in f(4)" "20"

expect_eval "closure_capture_runtime_value" \
  "let a = runtime_val(40) in let f = fn(x) => x + a in f(runtime_val(2))" "42"

expect_eval "closure_capture_guest_macro_recursive" '
  macro sum_all_cap =>
    let c = syntax_form() in
    let n = syntax_argument_count(c) in
    rec loop = fn(i) =>
      if i == n - 1 then syntax_argument(c, i)
      else syntax_replace(syntax_replace(syntax_parse("expr", "(__a__ + __b__)"), "__a__", syntax_argument(c, i)), "__b__", loop(i + 1))
    in loop(0);
  sum_all_cap(10, 20, 7, 5)
' "42"

# 10. Hardening Step 4.5 — Bounded analyze->Analysis-stage->analyze re-analysis loop (§2.2c)
expect_eval "reanalyze_expr_const_prop" \
  "let f = fn(n) => pow_opt(2, n + 1) in f(3) + f(4)" "48"

out_expr_prop=$("$LANGWB" --dump-expanded -e "let f = fn(n) => pow_opt(2, n + 1) in f(3) + f(4)" 2>&1)
if echo "$out_expr_prop" | grep -q 'b \* b \* b \* b \* b'; then
  PASS=$((PASS + 1))
else
  echo "FAIL [reanalyze_expr_const_prop_unrolled]: expected unrolled 5th power in --dump-expanded" >&2
  FAIL=$((FAIL + 1))
fi

expect_eval "reanalyze_nested_call_const_prop" \
  "let g = fn(n) => pow_opt(2, n) in let f = fn(n) => g(n) in f(3) + f(4)" "24"

out_nested_prop=$("$LANGWB" --dump-expanded -e "let g = fn(n) => pow_opt(2, n) in let f = fn(n) => g(n) in f(3) + f(4)" 2>&1)
if echo "$out_nested_prop" | grep -q 'b \* b \* b \* b'; then
  PASS=$((PASS + 1))
else
  echo "FAIL [reanalyze_nested_call_const_prop_unrolled]: expected unrolled 4th power in --dump-expanded" >&2
  FAIL=$((FAIL + 1))
fi

out_no_clone=$("$LANGWB" --dump-expanded -e "let id = fn(n) => n in id(3) + id(4)" 2>&1)
if echo "$out_no_clone" | grep -q '^7$' && ! echo "$out_no_clone" | grep -q '__c_id'; then
  PASS=$((PASS + 1))
else
  echo "FAIL [reanalyze_zero_clones_when_undemanded]: unexpected clone or wrong output" >&2
  FAIL=$((FAIL + 1))
fi

# 11. Hardening Step 4.5 — Source-mapped IFA diagnostics (§2.5)
expect_error "ifa_diag_source_loc" \
  "let p = {a: 1} in p.b" \
  "<input>:1:20: error: unresolved member 'b'"

expect_error "ifa_diag_macro_provenance" \
  'syntax_rule getb($x:expr) => "$x.b"; let p = {a: 1} in getb(p)' \
  "<input>:1:55: note: in expansion of 'getb'"

# 12. Step 5 — Scoped Syntax (`using syntax`), GLR `Amb` Disambiguation & Grammar Hygiene
expect_eval "using_syntax_isolated_conflicting_exts" '
  syntax_ext ext_a {
    grammar expr += op_a_expr core(passthrough);
    grammar op_a_expr : '\''op'\'' expr;
    syntax_rule form op_a_expr(_, $x:expr) => "($x + 1)";
  };
  syntax_ext ext_b {
    grammar expr += op_b_expr core(passthrough);
    grammar op_b_expr : '\''op'\'' expr;
    syntax_rule form op_b_expr(_, $x:expr) => "($x * 10)";
  };
  let x = 4 in (using syntax ext_a in { op x }) + (using syntax ext_b in { op x })
' "45"

expect_error "using_syntax_no_leak_outside" '
  syntax_ext ext_a {
    grammar expr += op_a_expr core(passthrough);
    grammar op_a_expr : '\''op'\'' expr;
    syntax_rule form op_a_expr(_, $x:expr) => "($x + 1)";
  };
  op 5
' "syntax error"

expect_eval "using_syntax_nested_composition" '
  syntax_ext ext_a {
    grammar expr += inc_expr core(passthrough);
    grammar inc_expr : '\''inc'\'' expr;
    syntax_rule form inc_expr(_, $x:expr) => "($x + 1)";
  };
  syntax_ext ext_b {
    grammar expr += dbl_expr core(passthrough);
    grammar dbl_expr : '\''dbl'\'' expr;
    syntax_rule form dbl_expr(_, $x:expr) => "($x * 2)";
  };
  let v = 20 in using syntax ext_a in { inc (using syntax ext_b in { dbl v }) }
' "41"

expect_eval "using_syntax_lang_module" \
  "using syntax mydsl in { when 5 > 2 do 42 otherwise 0 }" "42"

# A transfer function that folds a constant argument and later sees the
# argument widen emits `{9}` then `{int64}`; IFA subsumes the constant, so the
# DEBUG monotonicity check must not abort (FL-19).
expect_eval "prim_transfer_const_then_widened_is_monotone" \
  "$(printf '#lang mydsl\nlet f = fn(x) => my_abs(x) in f(0 - 9) + f(4)')" "13"

expect_eval "glr_amb_tier2_expansion_resolution" '
  grammar {
    expr += bang_valid core(passthrough) | bang_unexpanded core(passthrough);
    bang_valid : '\''!'\'' expr;
    bang_unexpanded : '\''!'\'' expr;
  };
  syntax_rule form bang_valid(_, $e:expr) => "($e * 2)";
  !21
' "42"

expect_eval "glr_amb_tier3_ifa_type_disambiguation" '
  grammar {
    expr += at_rec core(passthrough) | at_int core(passthrough);
    at_rec : '\''@'\'' expr;
    at_int : '\''@'\'' expr;
  };
  syntax_rule form at_rec(_, $e:expr) => "$e.x";
  syntax_rule form at_int(_, $e:expr) => "($e + 100)";
  let p = { x: 2 } in let n = 40 in (@p) + (@n)
' "142"

expect_error "glr_amb_unresolved_error" '
  grammar {
    expr += amb_a core(passthrough) | amb_b core(passthrough);
    amb_a : '\''@'\'' expr;
    amb_b : '\''@'\'' expr;
  };
  syntax_rule form amb_a(_, $e:expr) => "($e + 1)";
  syntax_rule form amb_b(_, $e:expr) => "($e + 2)";
  @40
' "unresolved syntax ambiguity"

expect_eval "grammar_hygiene_macro_nterms_ok" '
  form_macro use_a_form => syntax_int64(10);
  form_macro use_b_form => syntax_int64(32);
  macro install_a => {
    def _1 = grammar_add_rule("item", "'"'"'alpha'"'"'", "");
    def _2 = grammar_add_rule("use_a_form", "'"'"'use_a'"'"' item", "");
    def _3 = grammar_add_rule("expr", "use_a_form", "");
    syntax_int64(0)
  };
  macro install_b => {
    def _1 = grammar_add_rule("item", "'"'"'beta'"'"'", "");
    def _2 = grammar_add_rule("use_b_form", "'"'"'use_b'"'"' item", "");
    def _3 = grammar_add_rule("expr", "use_b_form", "");
    syntax_int64(0)
  };
  install_a();
  install_b();
  (use_a alpha) + (use_b beta)
' "42"

expect_error "grammar_hygiene_macro_nterms_no_crosstalk" '
  form_macro use_a_form => syntax_int64(10);
  form_macro use_b_form => syntax_int64(32);
  macro install_a => {
    def _1 = grammar_add_rule("item", "'"'"'alpha'"'"'", "");
    def _2 = grammar_add_rule("use_a_form", "'"'"'use_a'"'"' item", "");
    def _3 = grammar_add_rule("expr", "use_a_form", "");
    syntax_int64(0)
  };
  macro install_b => {
    def _1 = grammar_add_rule("item", "'"'"'beta'"'"'", "");
    def _2 = grammar_add_rule("use_b_form", "'"'"'use_b'"'"' item", "");
    def _3 = grammar_add_rule("expr", "use_b_form", "");
    syntax_int64(0)
  };
  install_a();
  install_b();
  use_a beta
' "18:8: error: syntax error"

# 13. Step 6 — Lists, `match`, Grammar-Checked Quasiquote, & General EvalValue
expect_eval "list_and_match_sum" \
  "rec sum = fn(xs) => match xs { [] => 0, [h | t] => h + sum(t) } in sum([10, 20, 12])" \
  "42"

expect_eval "list_len_and_cons" \
  "list_len(cons(1, [2, 3, 4]))" "4"

expect_eval "match_int_and_wildcard" \
  "let f = fn(n) => match n { 0 => 100, 1 => 200, _ => n + 1 } in f(0) + f(1) + f(41)" \
  "342"

expect_eval "match_record_destructure" \
  "match { x: 15, y: 27 } { { x: a, y } => a + y }" "42"

expect_eval "quasiquote_hygienic_macro" '
  macro qq_twice =>
    let x = syntax_argument(syntax_form(), 0) in
    `[expr| let tmp = ,(x) in tmp + tmp];
  let tmp = 20 in qq_twice(tmp + 1)
' "42"

expect_eval "quasiquote_guest_sum_fields" '
  analysis_macro qq_sum_fields =>
    let arg = syntax_argument(syntax_form(), 0) in
    let n = analysis_field_count(arg) in
    if n == 0 then syntax_form()
    else
      rec build = fn(i) =>
        let term = `[expr| r.,(analysis_field_name(arg, i))] in
        if i == n - 1 then term
        else `[expr| (,(term) + ,(build(i + 1)))]
      in
      `[expr| let r = ,(arg) in ,(build(0))];
  let id = fn(v) => v in
  let p = id({ x: 10, y: 20, z: 12 }) in
  qq_sum_fields(p)
' "42"

expect_error "quasiquote_compile_time_grammar_error" '
  macro bad_qq => `[expr| 1 + * 3];
  bad_qq()
' "quasiquote template does not parse as"

expect_eval "eval_value_string" '"hello world"' '"hello world"'

expect_eval "eval_value_record" \
  'let mk = fn(a, b) => { x: a, name: b } in mk(42, "ok")' \
  '{ x: 42, name: "ok" }'

expect_eval "eval_value_function" "fn(x) => x + 1" "<fn>"

# 14. Step 7 — Declarative Static Semantics (`check`) & Higher-Order Contour Cloning
expect_eval "static_check_div_zero_ok" '
  check binop =>
    let n = syntax_form() in
    if syntax_text_is(syntax_child(n, 1), "/")
    then
      if analysis_is_constant_int64(syntax_child(n, 2))
      then
        if analysis_constant_int64(syntax_child(n, 2)) == 0
        then syntax_error(n, "division by zero detected at compile time")
        else 0
      else 0
    else 0;
  84 / 2
' "42"

expect_error "static_check_div_zero_caught" '
  check binop =>
    let n = syntax_form() in
    if syntax_text_is(syntax_child(n, 1), "/")
    then
      if analysis_is_constant_int64(syntax_child(n, 2))
      then
        if analysis_constant_int64(syntax_child(n, 2)) == 0
        then syntax_error(n, "division by zero detected at compile time")
        else 0
      else 0
    else 0;
  let k = 3 - 3 in 10 / k
' "division by zero detected at compile time"

expect_error "static_check_record_contract_caught" '
  check norm2 =>
    let arg = syntax_argument(syntax_form(), 0) in
    if analysis_has_field(arg, "y") == false
    then syntax_error(arg, "norm2 requires a record with field y")
    else 0;
  let norm2 = fn(v) => v.x in norm2({ x: 3 })
' "norm2 requires a record with field y"

expect_eval "contour_clone_mixed_record_arities" \
  "let sum_rec = fn(p) => sum_fields(p) in sum_rec({ a: 10, b: 12 }) + sum_rec({ x: 20 })" \
  "42"

expect_eval "contour_clone_def_block_records" \
  "{ def total = fn(p) => sum_fields(p); total({ a: 10, b: 12 }) + total({ x: 20 }) }" \
  "42"

expect_eval "contour_clone_def_block_const_split" \
  "{ def f = fn(n) => pow_opt(2, n + 1); f(3) + f(4) }" \
  "48"

expect_eval "contour_clone_record_stored_method" \
  "let ops = { total: fn(p) => sum_fields(p) } in ops.total({ a: 10, b: 12 }) + ops.total({ x: 20 })" \
  "42"

# 15. Operator precedence & eager declaration-body parsing
expect_eval "precedence_mul_add_left_assoc" "3 * 3 + 4 * 4" "25"
expect_eval "precedence_sub_left_assoc" "10 - 3 - 2" "5"
expect_eval "precedence_field_mul_add" "let v = { x: 3, y: 4 } in v.x * v.x + v.y * v.y" "25"

# The body's syntax error is reported where it is, and alone.
expect_error "eager_decl_parse_uncalled_macro_syntax_error" \
  "macro never_called => 1 + * 3; 42" \
  "<input>:1:26: error: syntax error"

expect_eval "eager_decl_parse_sees_earlier_grammar_ext" '
  grammar expr += twice_val core(passthrough);
  grammar twice_val : '\''twice'\'' expr;
  syntax_rule form twice_val(_, $x:expr) => "($x + $x)";
  macro emit_42 => syntax_int64(twice 21);
  emit_42()
' "42"

# 16. Review 2026-11-22 (1f88a19..ce2fa9b) regression suite
expect_eval "review_closure_captured_by_closure" \
  "let a = 1 in let f = fn(x) => x + a in let g = fn(y) => f(y) in g(3)" "4"

expect_eval "review_closure_stored_in_record" \
  "let k = 1 in let ops = { t: fn(p) => p + k } in ops.t(1)" "2"

expect_eval "review_closure_in_record_with_sum_fields" \
  "let k = 1 in let ops = { t: fn(p) => sum_fields(p) + k } in ops.t({ a: 10, b: 12 }) + ops.t({ x: 18 })" \
  "42"

expect_eval "review_mutual_rec_def_capture" \
  "let k = 5 in { def a = fn(x) => if x == 0 then k else b(x - 1); def b = fn(x) => a(x) + k; a(3) }" \
  "20"

expect_eval "review_rec_self_call_in_nested_lambda" \
  "let k = 7 in rec f = fn(n) => if n == 0 then k else (fn(y) => f(y))(n - 1) in f(2)" \
  "7"

expect_eval "review_eval_value_bool_true" "5 == 5" "true"
expect_eval "review_eval_value_bool_false" "5 == 6" "false"
expect_eval "review_eval_value_record_bool" "{ x: 5 == 5 }" "{ x: true }"
expect_eval "review_eval_value_list" "[1, 2, 3]" "[1, 2, 3]"
expect_eval "review_eval_value_empty_list" "[]" "[]"

expect_eval "review_tier3_linear_12_ambs" '
  grammar {
    expr += at_rec core(passthrough) | at_int core(passthrough);
    at_rec : '\''@'\'' expr;
    at_int : '\''@'\'' expr;
  };
  syntax_rule form at_rec(_, $e:expr) => "$e.x";
  syntax_rule form at_int(_, $e:expr) => "($e + 10)";
  let n = 1 in (@n)+(@n)+(@n)+(@n)+(@n)+(@n)+(@n)+(@n)+(@n)+(@n)+(@n)+(@n)
' "132"

expect_eval "review_tier2_duplicate_derivation_dedup" '
  form_macro use_a_form => syntax_int64(10);
  macro install_a => {
    def _1 = grammar_add_rule("item", "'\''alpha'\''", "");
    def _2 = grammar_add_rule("use_a_form", "'\''use_a'\'' item", "");
    def _3 = grammar_add_rule("expr", "use_a_form", "");
    syntax_int64(0)
  };
  install_a();
  install_a();
  use_a alpha
' "10"

expect_error "review_match_non_exhaustive_trap" \
  "match 5 { 1 => 10, 2 => 20 }" \
  "no pattern matched the value"

expect_eval "review_quasiquote_string_literal" '
  macro m => `[expr| "a" ];
  m()
' '"a"'

expect_eval "review_check_not_reserved_keyword" \
  "def check = 2; check * 21" "42"

expect_error "review_decl_body_error_pos" \
  "macro m => 1 + * 3; 5" \
  "1:15: error: syntax error"

# 15. Step 8 — AOT Compiler Driver (`langwb build`) & Language Server (`langwb --lsp`)
AOT_TMP_DIR=$(mktemp -d "${TMPDIR:-/tmp}/langwb_aot.XXXXXX")
trap 'rm -rf "$AOT_TMP_DIR" "$TEST_RESULTS_DIR"' EXIT

if "$LANGWB" build examples/minilang/contour_spec.ml -o "$AOT_TMP_DIR/contour_spec" >/dev/null 2>&1 \
   && [[ "$("$AOT_TMP_DIR/contour_spec")" == "42" ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [step8_aot_build_contour_spec]: expected standalone binary to print 42" >&2
  FAIL=$((FAIL + 1))
fi

if "$LANGWB" build examples/minilang/step6_demo.ml -o "$AOT_TMP_DIR/step6_demo" >/dev/null 2>&1 \
   && [[ "$("$AOT_TMP_DIR/step6_demo")" == "{ rec_total: 22, lst_total: 20, grand: 42 }" ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [step8_aot_build_step6_demo]: expected standalone binary to print record value" >&2
  FAIL=$((FAIL + 1))
fi

if "$LANGWB" build examples/minilang/hello.ml -o "$AOT_TMP_DIR/hello.ll" --emit-llvm >/dev/null 2>&1 \
   && grep -q 'define .*@main' "$AOT_TMP_DIR/hello.ll"; then
  PASS=$((PASS + 1))
else
  echo "FAIL [step8_aot_emit_llvm]: expected LLVM IR with @main" >&2
  FAIL=$((FAIL + 1))
fi

if python3 - "$LANGWB" <<'PYEOF'
import json, subprocess, sys

langwb = sys.argv[1]
def send(p, msg):
    body = json.dumps(msg).encode("utf-8")
    p.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
    p.stdin.flush()

def recv(p):
    headers = {}
    while True:
        line = p.stdout.readline()
        if not line:
            return None
        line = line.decode("ascii")
        if line in ("\r\n", "\n"):
            break
        k, v = line.split(":", 1)
        headers[k.strip().lower()] = v.strip()
    return json.loads(p.stdout.read(int(headers["content-length"])).decode("utf-8"))

p = subprocess.Popen([langwb, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
send(p, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
init = recv(p)
assert init["result"]["capabilities"]["hoverProvider"] is True
assert init["result"]["capabilities"]["definitionProvider"] is True

send(p, {"jsonrpc": "2.0", "method": "initialized", "params": {}})

with open("examples/minilang/step6_demo.ml") as f:
    doc = f.read()
send(p, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": "file:///step6_demo.ml", "languageId": "minilang", "version": 1, "text": doc}
}})
diag1 = recv(p)
assert diag1["params"]["diagnostics"] == [], f"unexpected diagnostics: {diag1}"

send(p, {"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover", "params": {
    "textDocument": {"uri": "file:///step6_demo.ml"},
    "position": {"line": 25, "character": 15}
}})
hover = recv(p)
assert "int64 = 22" in hover["result"]["contents"]["value"], f"unexpected hover: {hover}"

send(p, {"jsonrpc": "2.0", "id": 3, "method": "textDocument/definition", "params": {
    "textDocument": {"uri": "file:///step6_demo.ml"},
    "position": {"line": 25, "character": 15}
}})
defn = recv(p)
assert defn["result"]["range"]["start"] == {"line": 23, "character": 4}, f"unexpected def: {defn}"

send(p, {"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
    "textDocument": {"uri": "file:///step6_demo.ml", "version": 2},
    "contentChanges": [{"text": "let p = { a: 1 } in p.b"}]
}})
diag2 = recv(p)
msgs = [d["message"] for d in diag2["params"]["diagnostics"]]
assert any("unresolved member 'b'" in m for m in msgs), f"missing error diag: {diag2}"

send(p, {"jsonrpc": "2.0", "id": 4, "method": "shutdown", "params": None})
recv(p)
send(p, {"jsonrpc": "2.0", "method": "exit", "params": None})
p.wait(timeout=5)
assert p.returncode == 0
PYEOF
then
  PASS=$((PASS + 1))
else
  echo "FAIL [step8_lsp_hover_def_diagnostics]: LSP server check failed" >&2
  FAIL=$((FAIL + 1))
fi

expect_eval "native_grammar_replace_colon_vs_extend" '
  grammar myop : '\''foo'\'' expr;
  grammar myop := '\''bar'\'' expr;
  grammar expr += myop core(passthrough);
  syntax_rule form myop(_, $e:expr) => "($e + 1)";
  bar 41
' "42"

expect_error "native_grammar_replace_colon_drops_old" '
  grammar myop : '\''foo'\'' expr;
  grammar myop := '\''bar'\'' expr;
  grammar expr += myop core(passthrough);
  syntax_rule form myop(_, $e:expr) => "($e + 1)";
  foo 41
' "syntax error"

# 17. Shortcut cleanups (#5 strip_comments, #3 LSP JSON, #4 AOT rt/execvp, #1 syntax_rule, #2 syntax_ext)
expect_eval "cleanup_hash_token_in_grammar" '
  grammar tag_expr : '\''#'\'' expr | '\''tag'\'' expr;
  grammar expr += tag_expr core(passthrough);
  syntax_rule form tag_expr(_, $x:expr) => ($x * 2);
  tag 21
' "42"

expect_eval "cleanup_unquoted_syntax_rule" '
  syntax_rule dbl($x:expr) => let t = $x in t + t;
  dbl(21)
' "42"

expect_error "cleanup_unquoted_syntax_rule_eager_error" '
  syntax_rule never_called($x:expr) => $x + * 3;
  42
' "syntax error"

expect_error "cleanup_syntax_ext_eager_error" '
  syntax_ext broken_unused {
    macro bad => 1 + * 3;
  };
  42
' "invalid declaration in syntax_ext"

if "$LANGWB" build examples/minilang/hello.ml -o "$AOT_TMP_DIR/out with space" >/dev/null 2>&1 \
   && [[ "$("$AOT_TMP_DIR/out with space")" == "13" ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [cleanup_aot_execvp_space_in_path]: expected 13" >&2
  FAIL=$((FAIL + 1))
fi

if python3 - "$LANGWB" <<'PYEOF'
import json, subprocess, sys
langwb = sys.argv[1]
def send(p, msg):
    body = json.dumps(msg).encode("utf-8")
    p.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
    p.stdin.flush()
def recv(p):
    headers = {}
    while True:
        line = p.stdout.readline()
        if not line: return None
        line = line.decode("ascii")
        if line in ("\r\n", "\n"): break
        k, v = line.split(":", 1)
        headers[k.strip().lower()] = v.strip()
    return json.loads(p.stdout.read(int(headers["content-length"])).decode("utf-8"))

p = subprocess.Popen([langwb, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
send(p, {"jsonrpc": "2.0", "id": "init-1", "method": "initialize", "params": {}})
init = recv(p)
assert init["id"] == "init-1"
send(p, {"jsonrpc": "2.0", "method": "initialized", "params": {}})
# Document text deliberately contains JSON-like keys ("method", "line", "id")!
doc = 'let s = "{\\"method\\": \\"fake\\", \\"line\\": 999}" in let x = 42 in x'
send(p, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": "file:///json_keys.ml", "languageId": "minilang", "version": 1, "text": doc}
}})
diag = recv(p)
assert diag["params"]["diagnostics"] == [], f"unexpected diag: {diag}"
send(p, {"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover", "params": {
    "textDocument": {"uri": "file:///json_keys.ml"},
    "position": {"line": 0, "character": len(doc) - 1}
}})
hover = recv(p)
assert "int64 = 42" in hover["result"]["contents"]["value"], f"unexpected hover: {hover}"
send(p, {"jsonrpc": "2.0", "id": 3, "method": "shutdown", "params": None})
recv(p)
send(p, {"jsonrpc": "2.0", "method": "exit", "params": None})
p.wait(timeout=5)
assert p.returncode == 0
PYEOF
then
  PASS=$((PASS + 1))
else
  echo "FAIL [cleanup_lsp_json_parser_embedded_keys]: LSP JSON parser test failed" >&2
  FAIL=$((FAIL + 1))
fi

# 18. Review 2026-11-22 (ce2fa9b..HEAD) regression tests
expect_error "review2_syntax_rule_error_col" \
  'syntax_rule form foo(_ $x:expr) => ($x + ); 5' \
  "1:41: error: syntax error"

expect_error "review2_grammar_legacy_quoted_rejected" \
  'grammar expr += "when_x"; 5' \
  "legacy quoted syntax"

expect_error "review2_grammar_colon_existing_rejected" \
  'grammar expr : '\''zz'\''; 1' \
  "already exists"

expect_eval "review2_syntax_ext_replace_preserved" '
  syntax_ext e {
    grammar expr := zz_lit core(passthrough) | "[0-9]+" core(datum);
    grammar zz_lit : '\''zz'\'';
    syntax_rule form zz_lit(_) => 42;
  };
  using syntax e in { zz }
' "42"

expect_error "review2_syntax_ext_rejects_analysis_stage" '
  syntax_ext e { analysis_macro m => syntax_int64(1); };
  1
' "not supported inside syntax_ext"

expect_eval "review2_nested_amb_resolves" '
  grammar {
    expr += at_rec core(passthrough) | at_int core(passthrough);
    at_rec : '\''@'\'' expr;
    at_int : '\''@'\'' expr;
  };
  syntax_rule form at_rec(_, $e:expr) => $e.x;
  syntax_rule form at_int(_, $e:expr) => ($e + 10);
  let p = { x: { x: 1 } } in (@(@p))
' "1"

expect_eval "review2_string_newline_escaped" '"a\nb"' '"a\nb"'

expect_eval "review2_bool_literals" \
  "if true then (if false then 0 else 42) else 1" "42"

expect_eval "review2_heterogeneous_str_list" \
  '["a", "b"]' \
  '["a", "b"]'

if python3 - "$LANGWB" <<'PYEOF'
import json, subprocess, sys
langwb = sys.argv[1]
def send(p, msg):
    body = json.dumps(msg).encode("utf-8")
    p.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
    p.stdin.flush()
def recv(p):
    headers = {}
    while True:
        line = p.stdout.readline()
        if not line: return None
        line = line.decode("ascii")
        if line in ("\r\n", "\n"): break
        k, v = line.split(":", 1)
        headers[k.strip().lower()] = v.strip()
    return json.loads(p.stdout.read(int(headers["content-length"])).decode("utf-8"))

p = subprocess.Popen([langwb, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
send(p, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {
    "capabilities": {"general": {"positionEncodings": ["utf-8", "utf-16"]}}
}})
init = recv(p)
assert init["result"]["capabilities"]["positionEncoding"] == "utf-8"
send(p, {"jsonrpc": "2.0", "method": "initialized", "params": {}})
# >64 KB of diagnostics (previously deadlocked on the stderr pipe buffer).
# Separate top-level forms keep parsing linear (a single 500-term `+` chain
# spends tens of seconds in DParser's priority disambiguation).
big_doc = "def x = { a: 1 };\n" + "\n".join(f"x.b{i};" for i in range(1000)) + "\n0"
send(p, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": "file:///big.ml", "languageId": "minilang", "version": 1, "text": big_doc}
}})
diag = recv(p)
assert len(diag["params"]["diagnostics"]) >= 1000, f"expected >=1000 diags, got {len(diag['params']['diagnostics'])}"
assert len(json.dumps(diag)) > 65536
send(p, {"jsonrpc": "2.0", "id": 2, "method": "shutdown", "params": None})
recv(p)
send(p, {"jsonrpc": "2.0", "method": "exit", "params": None})
p.wait(timeout=15)
assert p.returncode == 0
PYEOF
then
  PASS=$((PASS + 1))
else
  echo "FAIL [review2_lsp_large_diag_no_deadlock]: LSP >64KB diagnostic test failed" >&2
  FAIL=$((FAIL + 1))
fi

# 19. Known Issues & Step 9 (Runtime Hygiene) regression tests
out_chk_warn=$("$LANGWB" -e "check nosuch => 0; 5" 2>&1)
if echo "$out_chk_warn" | grep -q "warning: check target 'nosuch'" && echo "$out_chk_warn" | grep -q '^5$'; then
  PASS=$((PASS + 1))
else
  echo "FAIL [known_issue_check_nosuch_warns]: got '$out_chk_warn'" >&2
  FAIL=$((FAIL + 1))
fi

# `#lang` lookup does not depend on the working directory: the source file's
# directory, `LANGWB_LANG_PATH`, and the languages shipped next to the
# executable are searched too (FL-20).
mkdir -p "$AOT_TMP_DIR/fl20/prog" "$AOT_TMP_DIR/fl20/langdir" "$AOT_TMP_DIR/fl20/elsewhere"
printf 'macro seven => syntax_int64(7);\n' > "$AOT_TMP_DIR/fl20/prog/near.lang"
printf 'macro eight => syntax_int64(8);\n' > "$AOT_TMP_DIR/fl20/langdir/far.lang"
printf '#lang near\nseven() * 6\n' > "$AOT_TMP_DIR/fl20/prog/uses_near.ml"
printf '#lang far\neight() * 5\n' > "$AOT_TMP_DIR/fl20/prog/uses_far.ml"
LANGWB_ABS="$(cd "$(dirname "$LANGWB")" && pwd)/$(basename "$LANGWB")"
_fl20_check() {
  local name="$1" expected="$2"
  shift 2
  local got
  got="$("$@" 2>&1)" || true
  if [[ "$got" == "$expected" ]]; then
    PASS=$((PASS + 1))
  else
    echo "FAIL [$name]: got '$got', expected '$expected'" >&2
    FAIL=$((FAIL + 1))
  fi
}
fl20_check "lang_lookup_source_file_dir" "42" \
  bash -c "cd '$AOT_TMP_DIR/fl20/elsewhere' && '$LANGWB_ABS' '$AOT_TMP_DIR/fl20/prog/uses_near.ml'"
fl20_check "lang_lookup_env_path" "40" \
  bash -c "cd '$AOT_TMP_DIR/fl20/elsewhere' && LANGWB_LANG_PATH='/nonexistent:$AOT_TMP_DIR/fl20/langdir' '$LANGWB_ABS' '$AOT_TMP_DIR/fl20/prog/uses_far.ml'"
fl20_check "lang_lookup_executable_dir" "42" \
  bash -c "cd '$AOT_TMP_DIR/fl20/elsewhere' && '$LANGWB_ABS' -e \"\$(printf '#lang mydsl\nwhen 5 > 2 do 42 otherwise 0')\""
fl20_check "lang_lookup_build_from_other_dir" "42" \
  bash -c "cd '$AOT_TMP_DIR/fl20/elsewhere' && '$LANGWB_ABS' build '$AOT_TMP_DIR/fl20/prog/uses_near.ml' -o near_bin >/dev/null && ./near_bin"

# LSP query helper: `lsp_query <doc> '<json [["h"|"d", line, col], ...]>'`
# prints `DIAG <messages>` and one line per query (`H <hover text>` /
# `D <line>:<col> <file name>`), 0-based positions.
cat > "$AOT_TMP_DIR/lsp_query.py" <<'PYEOF'
import json, os, subprocess, sys, urllib.parse
langwb, path = sys.argv[1], sys.argv[2]
queries = json.loads(sys.argv[3]) if len(sys.argv) > 3 else []
def send(p, msg):
    b = json.dumps(msg).encode()
    p.stdin.write(f"Content-Length: {len(b)}\r\n\r\n".encode() + b); p.stdin.flush()
def recv(p):
    h = {}
    while True:
        line = p.stdout.readline()
        if not line: return None
        line = line.decode()
        if line in ("\r\n", "\n"): break
        k, v = line.split(":", 1); h[k.strip().lower()] = v.strip()
    return json.loads(p.stdout.read(int(h["content-length"])))
p = subprocess.Popen([langwb, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.DEVNULL)
send(p, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}); recv(p)
uri = "file://" + urllib.parse.quote(os.path.abspath(path))
send(p, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {
    "uri": uri, "languageId": "x", "version": 1, "text": open(path).read()}}})
d = recv(p)
print("DIAG", " | ".join(f'{x["range"]["start"]["line"]}:{x["range"]["start"]["character"]} {x["message"]}'
                         for x in d["params"]["diagnostics"]))
for i, (kind, line, ch) in enumerate(queries):
    m = "textDocument/hover" if kind in ("h", "r") else "textDocument/definition"
    send(p, {"jsonrpc": "2.0", "id": 10 + i, "method": m, "params": {
        "textDocument": {"uri": uri}, "position": {"line": line, "character": ch}}})
    r = recv(p)["result"]
    if kind == "h":
        print("H", r and r["contents"]["value"].replace("```langwb\n", "").replace("\n```", ""))
    elif kind == "r":
        rr = r and r["range"]
        print("R", rr and f'{rr["start"]["line"]}:{rr["start"]["character"]}-{rr["end"]["line"]}:{rr["end"]["character"]}')
    elif kind == "u":
        print("U", r and r["uri"].rsplit("/", 2)[-2] + "/" + r["uri"].rsplit("/", 1)[-1])
    else:
        print("D", r and f'{r["range"]["start"]["line"]}:{r["range"]["start"]["character"]} {os.path.basename(r["uri"])}')
send(p, {"jsonrpc": "2.0", "id": 99, "method": "shutdown"}); recv(p)
send(p, {"jsonrpc": "2.0", "method": "exit"}); p.wait()
PYEOF
_lsp_expect() {
  local name="$1" doc="$2" queries="$3" expected="$4"
  local got
  got="$(cd "$(dirname "$doc")" && python3 "$AOT_TMP_DIR/lsp_query.py" "$LANGWB_ABS" "$doc" "$queries" 2>&1)" || true
  if [[ "$got" == "$expected" ]]; then
    PASS=$((PASS + 1))
  else
    echo "FAIL [$name]: got:" >&2
    echo "$got" >&2
    echo "expected:" >&2
    echo "$expected" >&2
    FAIL=$((FAIL + 1))
  fi
}
mkdir -p "$AOT_TMP_DIR/lspfix"

# FL-21: hover ignores nodes of imported modules (which share line/column
# numbers with the document) and picks the narrowest node at the cursor (a
# macro may relocate a wide template node onto a user node's position).
printf 'def unrelated_v = 5;\ndef secret = fn(x) => x + 1;\ndef o = unrelated_v + 100;\nexport secret;\n' \
  > "$AOT_TMP_DIR/lspfix/m.ml"
printf 'import "m.ml";\ndef val1 = 41;\nsecret(val1) + 0\n' > "$AOT_TMP_DIR/lspfix/hover_mod.ml"
lsp_expect "lsp_hover_ignores_imported_module_nodes" "$AOT_TMP_DIR/lspfix/hover_mod.ml" \
  '[["h",2,8]]' "$(printf 'DIAG \nH val1 : int64 = 41')"
printf 'macro wrap => let t = syntax_replace(syntax_parse("expr", "(0 * 5) + __a__"), "__a__", syntax_argument(syntax_form(), 0)) in\n  let moved = syntax_copy_location(syntax_child(t, 0), syntax_argument(syntax_form(), 0)) in t;\ndef val1 = 41;\nwrap(val1)\n' \
  > "$AOT_TMP_DIR/lspfix/hover_narrow.ml"
lsp_expect "lsp_hover_prefers_narrowest_node" "$AOT_TMP_DIR/lspfix/hover_narrow.ml" \
  '[["h",3,6]]' "$(printf 'DIAG \nH val1 : int64 = 41')"

# Definition picks the narrowest token too: here the macro moves the long
# template identifier onto the argument's position (review 2026-11-26 §2.5).
printf 'def longname_variable = 1;\nmacro wrap2 => let t = syntax_replace(syntax_parse("expr", "__a__ + longname_variable"), "__a__", syntax_argument(syntax_form(), 0)) in\n  let moved = syntax_copy_location(syntax_child(syntax_child(t, 2), 0), syntax_argument(syntax_form(), 0)) in t;\ndef val1 = 41;\nwrap2(val1)\n' \
  > "$AOT_TMP_DIR/lspfix/def_narrow.ml"
lsp_expect "lsp_definition_prefers_narrowest_node" "$AOT_TMP_DIR/lspfix/def_narrow.ml" \
  '[["d",4,7],["h",4,7]]' "$(printf 'DIAG \nD 3:4 def_narrow.ml\nH val1 : int64 = 41')"

# Step 12 M4: hover answers include the node's range (multi-line spans too,
# and positions on a span's later lines find it); hover on a binder shows its
# type (B8); function types use display names (B7); definition on a
# constructor goes to its `type` declaration, in expressions and patterns (B8).
printf 'def v = (1 +\n  2);\nv\n' > "$AOT_TMP_DIR/lspfix/multiline.ml"
lsp_expect "lsp_hover_multiline_range" "$AOT_TMP_DIR/lspfix/multiline.ml" \
  '[["r",0,8],["r",1,1],["r",2,0]]' "$(printf 'DIAG \nR 0:8-1:4\nR 0:9-1:3\nR 2:0-2:1')"
printf 'def val1 = 41;\ndef f = fn(x) => x;\ntype T = A | B(y);\nval1 + f(1) + match B(2) { A => 0, B(z) => z }\n' \
  > "$AOT_TMP_DIR/lspfix/binders.ml"
lsp_expect "lsp_hover_binder_and_ctor_definition" "$AOT_TMP_DIR/lspfix/binders.ml" \
  '[["h",0,4],["h",1,4],["h",3,8],["d",3,20],["d",3,35],["d",3,27]]' \
  "$(printf '%s\n' 'DIAG ' "H val1 : int64 = 41" "H f : function 'f'" "H f : function 'f'" \
    'D 2:13 binders.ml' 'D 2:13 binders.ml' 'D 2:9 binders.ml')"

# Step 12 M4: each document is evaluated in a forked worker with a timeout.
# A macro that loops forever, or one that aborts (an assertion), gives one
# diagnostic and the server keeps answering; a newer version of a document
# cancels the evaluation of the older one.
cat > "$AOT_TMP_DIR/lsp_robust.py" <<'PYEOF'
import json, os, subprocess, sys, time
langwb, timeout_ms = sys.argv[1], sys.argv[2]
def send(p, msg):
    b = json.dumps(msg).encode()
    p.stdin.write(f"Content-Length: {len(b)}\r\n\r\n".encode() + b); p.stdin.flush()
def recv(p):
    h = {}
    while True:
        line = p.stdout.readline()
        if not line: return None
        line = line.decode()
        if line in ("\r\n", "\n"): break
        k, v = line.split(":", 1); h[k.strip().lower()] = v.strip()
    return json.loads(p.stdout.read(int(h["content-length"])))
env = dict(os.environ, LANGWB_LSP_TIMEOUT_MS=timeout_ms)
p = subprocess.Popen([langwb, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.DEVNULL, env=env)
send(p, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}); recv(p)
def open_doc(uri, text, method="textDocument/didOpen"):
    if method == "textDocument/didOpen":
        send(p, {"jsonrpc": "2.0", "method": method, "params": {"textDocument": {
            "uri": uri, "languageId": "x", "version": 1, "text": text}}})
    else:
        send(p, {"jsonrpc": "2.0", "method": method, "params": {"textDocument": {"uri": uri, "version": 2},
                 "contentChanges": [{"text": text}]}})
def diags():
    d = recv(p)["params"]["diagnostics"]
    return [f'{x["range"]["start"]["line"]}:{x["range"]["start"]["character"]} {x["message"]}' for x in d]
def hover(uri, line, ch, rid):
    send(p, {"jsonrpc": "2.0", "id": rid, "method": "textDocument/hover", "params": {
        "textDocument": {"uri": uri}, "position": {"line": line, "character": ch}}})
    r = recv(p)["result"]
    return r and r["contents"]["value"].replace("```langwb\n", "").replace("\n```", "")
spin = 'macro spin => let i = 0 in { while 1 == 1 do { i = i + 1 }; syntax_int64(i) };\nspin() + 1\n'
boom = 'prim boom c_call "abort";\nmacro m => syntax_int64(boom());\nm()\n'
good = 'def val1 = 41;\nval1 + 1\n'
if sys.argv[3] == "isolation":
    open_doc("file:///spin.ml", spin); print("SPIN", diags()); print("H", hover("file:///spin.ml", 1, 0, 2))
    open_doc("file:///boom.ml", boom); print("BOOM", diags())
    open_doc("file:///good.ml", good); print("GOOD", diags()); print("H", hover("file:///good.ml", 1, 0, 3))
else:
    open_doc("file:///c.ml", spin); time.sleep(1.0)
    t0 = time.time(); open_doc("file:///c.ml", good, "textDocument/didChange")
    print("CHANGED", diags(), "fast" if time.time() - t0 < float(timeout_ms) / 2000 else "slow")
    print("H", hover("file:///c.ml", 1, 0, 4))
send(p, {"jsonrpc": "2.0", "id": 99, "method": "shutdown"}); recv(p)
send(p, {"jsonrpc": "2.0", "method": "exit"}); print("exit", p.wait())
PYEOF
fl20_check "lsp_worker_timeout_and_crash_isolated" \
  "$(printf '%s\n' "SPIN ['0:0 evaluation of this document timed out after 5000 ms']" 'H None' \
    "BOOM ['0:0 evaluation of this document crashed (signal 6)']" 'GOOD []' 'H val1 : int64 = 41' 'exit 0')" \
  python3 "$AOT_TMP_DIR/lsp_robust.py" "$LANGWB_ABS" 5000 isolation
fl20_check "lsp_newer_version_cancels_evaluation" \
  "$(printf '%s\n' "CHANGED [] fast" 'H val1 : int64 = 41' 'exit 0')" \
  python3 "$AOT_TMP_DIR/lsp_robust.py" "$LANGWB_ABS" 60000 cancel

# Review 2026-11-27 §2.2: warnings are published for a document that
# evaluates; §3.2: definition does not treat a constructor's name in a
# comment, a string, or as a record field as the constructor.
printf "grammar expr += pipe_e core(passthrough);\ngrammar pipe_e : expr '|>' expr left(1);\nsyntax_rule form pipe_e(\$a:expr, _, \$b:expr) => \$b(\$a);\ncheck nonexistent_fn => 0;\n42\n" \
  > "$AOT_TMP_DIR/lspfix/warn.ml"
lsp_expect "lsp_warnings_on_successful_document" "$AOT_TMP_DIR/lspfix/warn.ml" '[]' \
  "DIAG 1:17 rule-level 'left(1)' on 'pipe_e : expr '|>' expr' has no effect: neither end of the rule is 'pipe_e'; give the operator its own production with an operator priority (e.g. 'pipe_e : expr pipe_e_op expr; pipe_e_op : ... op_left(N)') | 0:0 check target 'nonexistent_fn' did not match any core form, primitive, or function"
printf 'type Opt = None | Some(v);\n# Some comment\ndef s = "Some string";\ndef r = { Some: 1 };\nmatch Some(1) { None => 0, Some(x) => x }\n' \
  > "$AOT_TMP_DIR/lspfix/ctor_words.ml"
lsp_expect "lsp_ctor_definition_not_in_comments_strings_fields" "$AOT_TMP_DIR/lspfix/ctor_words.ml" \
  '[["d",1,3],["d",2,10],["d",3,11],["d",4,30],["d",4,7]]' \
  "$(printf '%s\n' 'DIAG ' 'D None' 'D None' 'D None' 'D 0:18 ctor_words.ml' 'D 0:18 ctor_words.ml')"

# Step 12 M0: a grammar-compilation error is a diagnostic, not an exit (DParser's
# d_fail used to exit(1), killing `langwb --lsp` too). An undefined
# non-terminal is reported where the grammar declaration names it.
mkdir -p "$AOT_TMP_DIR/gramerr"
expect_error "grammar_undefined_nonterminal_located" \
  "$(printf 'def a = 1;\ngrammar expr += zz_e; grammar zz_e : '"'"'a'"'"' undefined_nt;\n1')" \
  "<input>:2:41: error: grammar rule for 'zz_e' refers to undefined non-terminal 'undefined_nt'"
expect_error "grammar_empty_literal_reported" \
  "grammar expr += zz_e; grammar zz_e : '' expr; 1" \
  "langwb: error: grammar error: empty string after unescape ''"
printf '# a broken language\nmacro seven => syntax_int64(7);\n\ngrammar {\n  expr += zz_e core(passthrough);\n  zz_e : '"'"'zz'"'"' missing_thing;\n};\n' \
  > "$AOT_TMP_DIR/gramerr/bad.lang"
printf '#lang bad\nseven() + 1\n' > "$AOT_TMP_DIR/gramerr/use_bad.ml"
fl20_check "grammar_undefined_nonterminal_in_lang_located" "yes" \
  bash -c "'$LANGWB_ABS' '$AOT_TMP_DIR/gramerr/use_bad.ml' 2>&1 | grep -q 'bad.lang:6:14: error: grammar rule for .zz_e. refers to undefined non-terminal .missing_thing.' && echo yes"
repl_gram=$(printf "def a = 1; grammar expr += zz_e; grammar zz_e : 'a' nope_nt; a\ndef b = 2; grammar expr += yy_e; grammar yy_e : 'b' nope2; b\n40 + 2\n:q\n" | "$LANGWB" --repl 2>&1 || true)
if grep -q "undefined non-terminal 'nope_nt'" <<<"$repl_gram" && grep -q "undefined non-terminal 'nope2'" <<<"$repl_gram" \
   && grep -q '^langwb> => 42$' <<<"$repl_gram"; then
  PASS=$((PASS + 1))
else
  echo "FAIL [repl_survives_grammar_errors]: got '$repl_gram'" >&2
  FAIL=$((FAIL + 1))
fi
printf 'def q = 41;\ngrammar expr += zz_e; grammar zz_e : '"'"'a'"'"' undefined_nt;\nq\n' > "$AOT_TMP_DIR/gramerr/lsp_bad.ml"
printf 'def q = 41;\nq\n' > "$AOT_TMP_DIR/gramerr/lsp_good.ml"
_lsp_grammar_error_then_hover() {
  local got
  got="$(cd "$AOT_TMP_DIR/gramerr" && python3 - "$LANGWB_ABS" "$AOT_TMP_DIR/gramerr" <<'PYEOF' 2>&1
import json, os, subprocess, sys, urllib.parse
langwb, d = sys.argv[1], sys.argv[2]
def send(p, msg):
    b = json.dumps(msg).encode()
    p.stdin.write(f"Content-Length: {len(b)}\r\n\r\n".encode() + b); p.stdin.flush()
def recv(p):
    h = {}
    while True:
        line = p.stdout.readline()
        if not line: return None
        line = line.decode()
        if line in ("\r\n", "\n"): break
        k, v = line.split(":", 1); h[k.strip().lower()] = v.strip()
    return json.loads(p.stdout.read(int(h["content-length"])))
p = subprocess.Popen([langwb, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
send(p, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}); recv(p)
for name in ("lsp_bad.ml", "lsp_good.ml"):
    uri = "file://" + urllib.parse.quote(os.path.join(d, name))
    send(p, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {
        "uri": uri, "languageId": "x", "version": 1, "text": open(os.path.join(d, name)).read()}}})
    diags = recv(p)["params"]["diagnostics"]
    print(name, [(x["range"]["start"]["line"], x["range"]["start"]["character"], x["message"]) for x in diags])
send(p, {"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover", "params": {
    "textDocument": {"uri": uri}, "position": {"line": 1, "character": 0}}})
r = recv(p)["result"]
print("hover", r and r["contents"]["value"].replace("\n", " "))
send(p, {"jsonrpc": "2.0", "id": 99, "method": "shutdown"}); recv(p)
send(p, {"jsonrpc": "2.0", "method": "exit"}); p.wait()
print("exit", p.returncode)
PYEOF
)" || true
  local expected
  expected="lsp_bad.ml [(1, 41, \"grammar rule for 'zz_e' refers to undefined non-terminal 'undefined_nt'\")]
lsp_good.ml []
hover \`\`\`langwb q : int64 = 41 \`\`\`
exit 0"
  if [[ "$got" == "$expected" ]]; then
    PASS=$((PASS + 1))
  else
    echo "FAIL [lsp_survives_grammar_error]: got:" >&2
    echo "$got" >&2
    FAIL=$((FAIL + 1))
  fi
}
run_test_async _lsp_grammar_error_then_hover

# Step 12 M1: IFA type errors are structured. A "has no type" error caused by
# another error (same IF1 node, computed from an untyped value, or a call
# whose callee failed to type) is not reported; the root cause is (B4).
fl20_check "type_error_cascade_reports_root_only" "1 0 1" \
  bash -c "out=\$('$LANGWB_ABS' -e 'def g = fn(a) => a + \"s\"; def h = fn(b) => g(b) * 2; h(1) + 1' 2>&1); echo \$(grep -c ': error:' <<<\"\$out\") \$(grep -c 'has no type' <<<\"\$out\") \$(grep -c \"invalid operand to '+'\" <<<\"\$out\")"
fl20_check "type_error_standalone_notype_kept" "1 1" \
  bash -c "out=\$('$LANGWB_ABS' -e 'def f = fn(x) => f(x); f(1) + 2' 2>&1); echo \$(grep -c ': error:' <<<\"\$out\") \$(grep -c 'expression has no type' <<<\"\$out\")"
# Call chains and macro provenance are LSP relatedInformation.
printf 'def g = fn(a) => a + "s";\ng(1)\n' > "$AOT_TMP_DIR/lspfix/notes_call.ml"
printf 'syntax_rule getb($x:expr) => $x.b;\ndef p = {a: 1};\ngetb(p)\n' > "$AOT_TMP_DIR/lspfix/notes_macro.ml"
cat > "$AOT_TMP_DIR/lsp_related.py" <<'PYEOF'
import json, os, subprocess, sys
langwb, path = sys.argv[1], sys.argv[2]
def send(p, msg):
    b = json.dumps(msg).encode(); p.stdin.write(f"Content-Length: {len(b)}\r\n\r\n".encode() + b); p.stdin.flush()
def recv(p):
    h = {}
    while True:
        line = p.stdout.readline().decode()
        if line in ("\r\n", "\n"): break
        k, v = line.split(":", 1); h[k.strip().lower()] = v.strip()
    return json.loads(p.stdout.read(int(h["content-length"])))
p = subprocess.Popen([langwb, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
send(p, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}); recv(p)
uri = "file://" + os.path.abspath(path)
send(p, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {
    "uri": uri, "languageId": "x", "version": 1, "text": open(path).read()}}})
for d in recv(p)["params"]["diagnostics"]:
    r = d["range"]["start"]
    print(f'{r["line"]}:{r["character"]} {d["message"]}')
    for ri in d.get("relatedInformation", []):
        rr = ri["location"]["range"]["start"]
        print(f'  {rr["line"]}:{rr["character"]} {ri["message"]} {os.path.basename(ri["location"]["uri"])}')
send(p, {"jsonrpc": "2.0", "id": 99, "method": "shutdown"}); recv(p)
send(p, {"jsonrpc": "2.0", "method": "exit"}); p.wait()
PYEOF
fl20_check "lsp_related_information_call_chain" \
  "$(printf "0:19 invalid operand to '+': string\n  1:0 called from here notes_call.ml")" \
  python3 "$AOT_TMP_DIR/lsp_related.py" "$LANGWB_ABS" "$AOT_TMP_DIR/lspfix/notes_call.ml"
fl20_check "lsp_related_information_macro_expansion" \
  "$(printf "2:0 unresolved member 'b' of class 'record { a }'\n  2:0 in expansion of 'getb' notes_macro.ml")" \
  python3 "$AOT_TMP_DIR/lsp_related.py" "$LANGWB_ABS" "$AOT_TMP_DIR/lspfix/notes_macro.ml"

# FL-22: a `using syntax` body keeps its source positions (diagnostics,
# hover, and definition inside the block).
printf 'syntax_ext e { grammar expr += zz_e core(passthrough); grammar zz_e : '"'"'zz'"'"' expr; syntax_rule form zz_e(_, $x:expr) => ($x + 1); };\ndef q = 41;\nq + using syntax e in {\n   zz\n     "a" }\n' \
  > "$AOT_TMP_DIR/lspfix/using_err.ml"
fl20_check "using_syntax_body_error_position" "yes" \
  bash -c "'$LANGWB_ABS' '$AOT_TMP_DIR/lspfix/using_err.ml' 2>&1 | grep -q 'using_err.ml:4:3: note: in expansion of .zz.' && echo yes"
# Syntax errors in the body are located the same way (the same position as
# the same text outside the block; review 2026-11-26 §2.4).
printf 'syntax_ext e { grammar expr += zz_e core(passthrough); grammar zz_e : '"'"'zz'"'"' expr; syntax_rule form zz_e(_, $x:expr) => ($x + 1); };\ndef q = 41;\nq + using syntax e in {\n   zz * * 2 }\n' \
  > "$AOT_TMP_DIR/lspfix/using_syntax_err.ml"
fl20_check "using_syntax_body_syntax_error_position" "using_syntax_err.ml:4:8: error: syntax error" \
  bash -c "'$LANGWB_ABS' '$AOT_TMP_DIR/lspfix/using_syntax_err.ml' 2>&1 | head -1 | sed 's|^.*/||'"
printf 'syntax_ext e { grammar expr += zz_e core(passthrough); grammar zz_e : '"'"'zz'"'"' expr; syntax_rule form zz_e(_, $x:expr) => ($x + 1); };\ndef q = 41;\nusing syntax e in { zz q }\n' \
  > "$AOT_TMP_DIR/lspfix/using_ok.ml"
lsp_expect "lsp_using_syntax_body_hover_and_definition" "$AOT_TMP_DIR/lspfix/using_ok.ml" \
  '[["h",2,23],["d",2,23]]' "$(printf 'DIAG \nH q : int64 = 41\nD 1:4 using_ok.ml')"

# FL-23: definition of an imported name goes to the module's binder.
lsp_expect "lsp_definition_into_imported_module" "$AOT_TMP_DIR/lspfix/hover_mod.ml" \
  '[["d",2,2],["d",2,8]]' "$(printf 'DIAG \nD 1:4 m.ml\nD 1:4 hover_mod.ml')"
# The module URI is percent-encoded (a directory with a space and `#`;
# review 2026-11-26 §2.3).
mkdir -p "$AOT_TMP_DIR/lsp sp#ace"
cp "$AOT_TMP_DIR/lspfix/m.ml" "$AOT_TMP_DIR/lsp sp#ace/m.ml"
printf 'import "m.ml";\ndef val1 = 41;\nsecret(val1) + 0\n' > "$AOT_TMP_DIR/lsp sp#ace/main.ml"
lsp_expect "lsp_definition_uri_percent_encoded" "$AOT_TMP_DIR/lsp sp#ace/main.ml" \
  '[["u",2,2],["d",2,2]]' "$(printf 'DIAG \nU lsp%%20sp%%23ace/m.ml\nD 1:4 m.ml')"

# A `check` declared by a `#lang` module may target a library function the
# program never calls: no unused-target warning (FL-17). A program's own
# checks still warn (above).
mkdir -p "$AOT_TMP_DIR/fl17"
printf 'check call lib_only_fn => 0;\n' > "$AOT_TMP_DIR/fl17/lang_check.lang"
out_lang_chk=$("$LANGWB" -e "$(printf '#lang %s/fl17/lang_check.lang\n5' "$AOT_TMP_DIR")" 2>&1)
if [[ "$out_lang_chk" == "5" ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [lang_check_unused_target_no_warning]: got '$out_lang_chk'" >&2
  FAIL=$((FAIL + 1))
fi
out_lang_chk2=$("$LANGWB" -e "$(printf '#lang %s/fl17/lang_check.lang\ncheck call prog_only_fn => 0; 5' "$AOT_TMP_DIR")" 2>&1)
if grep -q "warning: check target 'prog_only_fn'" <<<"$out_lang_chk2" && ! grep -q "lib_only_fn" <<<"$out_lang_chk2"; then
  PASS=$((PASS + 1))
else
  echo "FAIL [lang_check_program_check_still_warns]: got '$out_lang_chk2'" >&2
  FAIL=$((FAIL + 1))
fi

expect_error "known_issue_check_core_invalid_errors" \
  "check core nosuch => 0; 5" \
  "unknown core form 'nosuch'"

expect_error "known_issue_record_error_human_name" \
  "let p = { a: 1 } in p.b" \
  "unresolved member 'b' of class 'record { a }'"

expect_error "known_issue_wrong_arity_error" \
  "let f = fn(x) => x + 1 in f(1, 2)" \
  "wrong number of arguments to 'f': expected 1, got 2"

expect_eval "known_issue_def_sibling_capture_fixpoint" \
  "let k = 10 in { def pure = fn(x) => x * 2; def cap = fn(x) => x + k; pure(11) + cap(10) }" \
  "42"

# 20. Step 10 — Core Guest-Language Gaps (Mutation/While, I/O, Strings, Tagged Lists, Import/Export)
expect_eval "step10_while_and_local_assign" \
  "let i = 0 in let s = 0 in { while i < 10 do { s = s + i; i = i + 1 }; s }" \
  "45"

expect_eval "step10_mutable_record_field" \
  "let p = { x: 1, y: 2 } in { p.x = 40; p.x + p.y }" \
  "42"

expect_eval "step10_str_concat" 'string_concat("hel", "lo")' '"hello"'
expect_eval "step10_str_len" 'string_length("hello")' "5"
expect_eval "step10_str_eq_true" 'string_equal("ab", string_concat("a", "b"))' "true"
expect_eval "step10_str_eq_false" 'string_equal("ab", "cd")' "false"
expect_eval "step10_str_slice" 'string_slice("abcdef", 1, 4)' '"bcd"'
expect_eval "step10_int_to_str" 'int64_to_string(42)' '"42"'
expect_eval "step10_str_to_int" 'string_to_int64("42") + 8' "50"

expect_eval "step10_list_bools" '[true, false]' '[true, false]'
expect_eval "step10_list_nested" '[[1, 2], [3]]' '[[1, 2], [3]]'
expect_eval "step10_list_heterogeneous" '[1, "two", true, [3, 4]]' '[1, "two", true, [3, 4]]'
expect_eval "step10_head_str" 'head_str(["hi", "yo"])' '"hi"'
expect_eval "step10_head_bool" 'head_bool([true, false])' "true"
expect_eval "step10_head_list" 'head_list([[10, 20], [30]])' '[10, 20]'
expect_eval "step10_head_tag_str" 'head_tag(["hi"])' "2"

out_io=$("$LANGWB" -e '{ println("hi"); println(42); println([1, "a", true]); 0 }' 2>&1)
if [[ "$out_io" == $'hi\n42\n[1, "a", true]\n0' ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [step10_io_println]: got '$out_io'" >&2
  FAIL=$((FAIL + 1))
fi

# AOT heterogeneous list + println test
cat > "$AOT_TMP_DIR/step10_aot.ml" <<'EOF'
{ println(string_concat("val=", int64_to_string(42))); [1, "two", true, [3, 4]] }
EOF
if "$LANGWB" build "$AOT_TMP_DIR/step10_aot.ml" -o "$AOT_TMP_DIR/step10_aot" >/dev/null 2>&1 \
   && [[ "$("$AOT_TMP_DIR/step10_aot")" == $'val=42\n[1, "two", true, [3, 4]]' ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [step10_aot_io_str_list]: unexpected AOT output" >&2
  FAIL=$((FAIL + 1))
fi

# Multi-file import/export tests (hygiene, private hiding, macro export, diamond import)
cat > "$AOT_TMP_DIR/base_mod.ml" <<'EOF'
def secret = 1;
def bump = fn(x) => x + secret;
export bump;
EOF
cat > "$AOT_TMP_DIR/left_mod.ml" <<EOF
import "$AOT_TMP_DIR/base_mod.ml";
def helper = fn(x) => bump(x);
def inc2 = fn(x) => helper(helper(x));
syntax_rule add10(\$x:expr) => (\$x + 10);
export inc2, add10;
EOF
cat > "$AOT_TMP_DIR/right_mod.ml" <<EOF
import "$AOT_TMP_DIR/base_mod.ml";
def plus_one = fn(x) => bump(x);
export plus_one;
EOF

expect_eval "step10_import_export_hygiene_and_diamond" "
  import \"$AOT_TMP_DIR/left_mod.ml\";
  import \"$AOT_TMP_DIR/right_mod.ml\";
  def helper = fn(x) => x * 100;
  add10(inc2(plus_one(29))) + helper(0)
" "42"

expect_error "step10_import_private_not_visible" "
  import \"$AOT_TMP_DIR/left_mod.ml\";
  helper(1)
" "unbound identifier 'helper'"

# 21. Step 10.5 — Sum Types / ADTs in IFA (per-variant CreationSets & narrowing)
expect_eval "step10_5_adt_option_monomorphic" \
  "type Option = None | Some(val); match Some(42) { None => 0, Some(v) => v }" \
  "42"

expect_eval "step10_5_adt_option_runtime_some" \
  "type Option = None | Some(val); let x = if runtime_val(1) == 1 then Some(42) else None in match x { None => 0, Some(v) => v }" \
  "42"

expect_eval "step10_5_adt_option_runtime_none" \
  "type Option = None | Some(val); let x = if runtime_val(0) == 1 then Some(42) else None in match x { Some(v) => v, None => 99 }" \
  "99"

expect_eval "step10_5_adt_result_heterogeneous_narrowing" \
  'type Result = Ok(val) | Err(msg); let r = if runtime_val(0) == 1 then Ok(42) else Err("bad") in match r { Ok(n) => int64_to_string(n), Err(s) => string_concat("err: ", s) }' \
  '"err: bad"'

expect_eval "step10_5_adt_recursive_expr_eval" \
  "type Expr = Lit(n) | Add(lhs, rhs); rec ev = fn(e) => match e { Lit(n) => n, Add(l, r) => ev(l) + ev(r) } in ev(Add(Lit(20), Add(Lit(10), Lit(12))))" \
  "42"

expect_eval "step10_5_adt_polymorphic_contour_specialization" \
  "type Option = None | Some(val); let f = fn(o) => match o { None => 10, Some(v) => v } in f(Some(32)) + f(None)" \
  "42"

expect_error "step10_5_adt_ctor_wrong_arity" \
  "type Option = None | Some(val); Some(1, 2)" \
  "wrong number of arguments to constructor 'Some': expected 1, got 2"

expect_error "step10_5_adt_unknown_variant_in_match" \
  "type Option = None | Some(val); match Some(1) { Bogus(x) => x }" \
  "unknown constructor 'Bogus'"

# AOT binary for recursive Expr ADT
cat > "$AOT_TMP_DIR/step10_5_expr.ml" <<'EOF'
type Expr = Lit(n) | Add(lhs, rhs);
rec ev = fn(e) => match e {
  Lit(n) => n,
  Add(l, r) => ev(l) + ev(r)
} in
ev(Add(Lit(20), Add(Lit(10), Lit(12))))
EOF
if "$LANGWB" build "$AOT_TMP_DIR/step10_5_expr.ml" -o "$AOT_TMP_DIR/step10_5_expr" >/dev/null 2>&1 \
   && [[ "$("$AOT_TMP_DIR/step10_5_expr")" == "42" ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [step10_5_aot_recursive_expr]: expected 42" >&2
  FAIL=$((FAIL + 1))
fi

# 21. Review 2026-11-23 (bb6f4eb..9d9fc47) regression tests
expect_eval "review3_captured_mutable_closure_assign" \
  'let x = 1 in { def f = fn(u) => { x = x + 1 }; f(0); f(0); x }' \
  "3"

expect_eval "review3_captured_mutable_post_assign" \
  'let x = 1 in let g = fn(u) => x in { x = 5; g(0) }' \
  "5"

expect_eval "review3_captured_mutable_def_and_outer" \
  'let x = 1 in { def f = fn(u) => x; x = 5; f(0) + x }' \
  "10"

expect_eval "review3_setfield_lhs_precedence_binop" \
  'let p = {x:1} in { 1 + p.x = 5; p.x }' \
  "5"

expect_eval "review3_setfield_lhs_precedence_if" \
  'let p = {x:1} in { if true then p.x = 5 else p.x = 6; p.x }' \
  "5"

expect_eval "review3_setfield_lhs_precedence_fn" \
  'let c = {n:0} in { def inc = fn(u) => c.n = c.n + 1; inc(0); inc(0); c.n }' \
  "2"

# Step 12 M3 (FL-4): `reserve 'w', ...;` in a grammar block keeps the words
# from matching any identifier (binders, references, fields); a failed parse
# that succeeds with the word read as an identifier blames the word.
RESERVE_G="grammar { reserve 'when', 'orelse'; expr += 'when' expr 'do' expr 'orelse' expr core(if, test=1, then=3, else=5); };"
expect_eval "reserve_keyword_still_parses" "$RESERVE_G when 1 == 1 do 5 orelse 6" "5"
expect_eval "reserve_longer_identifier_ok" "$RESERVE_G let whenx = 1 in whenx" "1"
expect_diag "reserve_word_rejected_as_binder" "$RESERVE_G let when = 1 in when" \
  "<input>:1:121: error: syntax error: 'when' is a reserved keyword"
expect_diag "reserve_word_rejected_as_reference" "$RESERVE_G let x = orelse in x" \
  "<input>:1:125: error: syntax error: 'orelse' is a reserved keyword"
expect_diag "reserve_word_rejected_as_param" "$RESERVE_G fn(when) => 1" \
  "<input>:1:120: error: syntax error: 'when' is a reserved keyword"
expect_diag "reserve_incomplete_form_not_blamed" "$RESERVE_G when 1 == 1 do 5 orelse" \
  "<input>:1:140: error: syntax error"
expect_eval "minilang_reserves_nothing" 'let when = 1 in when' "1"
# Errors inside a `type` declaration are located in the file, not relative to
# the declaration (found while adding constructor definitions in Step 12 M4).
expect_error "type_decl_error_absolute_position" 'def a = 1;

  type T = A | A; a' "<input>:3:15: error: duplicate variant 'A' in type 'T'"
# Review 2026-11-27 §2.1: a reserved word inside an uninterpreted body (a
# quasiquote, a `using syntax` block) is the body's grammar's business.
expect_eval "reserve_not_applied_to_quasiquote_body" \
  "$(printf "grammar { reserve 'let', 'in', 'fn'; };\nmacro m => \`[expr | (fn(x) => x)(42)];\nm()")" "42"
expect_stdout "mlite_m3_reserved_words_in_using_syntax_body" \
  "$(printf '#lang mlite\nusing syntax power in { (fn(x) => x ** 2)(3) } + using syntax power in { if(true) then 2 ** 3 else 0 }')" "17"
# Review 2026-11-27 §2.3: `rec` / `let fun` functions use display names, and
# computed `if` / `while` conditions are worded like literal ones.
expect_diag "diag_rec_function_display_name" 'rec f = fn(x) => x in 1 + f' \
  "<input>:1:24: error: invalid operand to '+': function 'f'"
expect_diag "diag_computed_if_condition" 'def x = runtime_val(1); if x then 1 else 2' \
  "<input>:1:24: error: condition of 'if' must be bool, got int64"
expect_diag "diag_computed_while_condition" 'let x = runtime_val(1) in while x do 0' \
  "<input>:1:26: error: condition of 'while' must be bool, got int64"
expect_error "mlite_m3_diag_computed_while_condition" "$(printf '#lang mlite\nval x = 1;\nwhile x do 0 end')" \
  "<input>:3:0: error: condition of 'while' must be bool, got int64"
expect_error "reserve_in_syntax_ext" \
  "syntax_ext e { grammar { reserve 'qq'; expr += 'zz' expr core(passthrough); }; }; using syntax e in { let qq = 1 in qq }" \
  "<input>:1:106: error: syntax error: 'qq' is a reserved keyword"
# Step 12 M3 (FL-10): `const` on a binding core form makes its binder
# immutable; minilang's own `let` / `def` stay assignable.
expect_diag "core_const_binding_rejects_assignment" \
  "grammar expr += 'fix' \"[a-z]+\" '=' expr 'in' expr core(let, bind=1, rhs=3, body=5, const); fix k = 1 in { k = 3; k }" \
  "$(printf "<input>:1:106: error: cannot assign to 'k': it is immutable\n<input>:1:95: note: 'k' is bound here")"
expect_eval "core_const_binding_readable" \
  "grammar expr += 'fix' \"[a-z]+\" '=' expr 'in' expr core(let, bind=1, rhs=3, body=5, const); fix k = 1 in k + 1" "2"
expect_eval "minilang_let_stays_assignable" 'let k = 1 in { k = 3; k }' "3"
expect_error "core_const_only_on_bindings" "grammar expr += 'ift' expr core(if, test=1, const); 1" \
  "<input>:1:32: error: invalid core(if, test=1, const) on 'expr': 'const' applies only to define, let and letrec"
# FO-12: a grammar mistake says what and where, not only "invalid declaration".
expect_error "fo12_unknown_core_form" "grammar expr += 'q' expr core(nonsense); 1" \
  "<input>:1:30: error: invalid core(nonsense) on 'expr': 'nonsense' is not a core form"
expect_error "fo12_unknown_core_slot" "grammar expr += 'q' expr core(paren, middle=1); 1" \
  "'middle' is not a slot; the slots are"
expect_error "fo12_passthrough_with_tokens" "grammar expr += '<<' expr '>>' core(passthrough); << 5 >>" \
  "expected 1 child (tokens count), found 3; for one element among tokens write core(paren, inner=N)"
expect_error "review3_def_fn_reassign_rejected" \
  '{ def f = fn(x) => x; f = fn(x) => x + 1; f(1) }' \
  "cannot assign to function definition 'f'"

expect_eval "review3_let_fn_reassign_narrowed" \
  'let f = fn(u) => u in { f = 3; f }' \
  "3"

expect_eval "review3_adt_print_constructor_and_nullary" \
  'type Option = None | Some(val); Some(3)' \
  "Some(3)"

expect_eval "review3_adt_print_nullary" \
  'type Option = None | Some(val); None' \
  "None"

expect_eval "review3_println_record_adt_fn_safe" \
  'type O = N | S(v); { println({ x: 1 }); println(S(65)); println(N); println(fn(x) => x); 0 }' \
  "$(printf '{ x: 1 }\nS(65)\nN\n<fn>\n0')"

expect_eval "review3_string_eq_and_ne" \
  'if "ab" == string_concat("a", "b") then (if "ab" != "cd" then 42 else 0) else 0' \
  "42"

expect_error "review3_adt_duplicate_variant_across_types" \
  'type A = X(v); type B = X(w); 1' \
  "already defined by type 'A'"

expect_error "review3_adt_duplicate_variant_in_type" \
  'type T = A | B | A; 1' \
  "duplicate variant 'A'"

expect_error "review3_adt_duplicate_field" \
  'type T = A(x, x); A(1, 2)' \
  "duplicate field 'x'"

expect_error "review3_adt_pattern_arity_mismatch" \
  'type Option = None | Some(val); match Some(1) { Some(a, b) => a }' \
  "pattern 'Some(a, b)' has 2 field(s); constructor 'Some' has 1"

expect_error "review3_adt_match_non_adt_static_error" \
  'type T = A | B; match runtime_val(0) { A => 1, B => 2 }' \
  "value matched by 'match' must be T, got int64"

expect_eval "review3_wb_is_variant_not_shadowing_user_binding" \
  'let variant_matches = fn(a, b) => a + b in variant_matches(20, 22)' \
  "42"

expect_eval "review3_check_core_while" \
  'check core while => 0; 5' \
  "5"

expect_error "review3_head_tag_mismatch_traps" \
  'head(["a"]) + 1' \
  "head expected int64 element, got string"

expect_error "review3_head_str_tag_mismatch_traps" \
  'head_str([1, 2])' \
  "head_str expected string element, got int64"

expect_error "review3_head_bool_tag_mismatch_traps" \
  'head_bool([5])' \
  "head_bool expected bool element, got int64"

# Relative imports, module ADTs, hygienic exported macros, and cycle detection
mkdir -p "$AOT_TMP_DIR/rev3/sub"
printf 'def fb = fn(x) => x * 2;\nexport fb;\n' > "$AOT_TMP_DIR/rev3/sub/b.ml"
printf 'import "b.ml";\ndef fa = fn(x) => fb(x) + 1;\nexport fa;\n' > "$AOT_TMP_DIR/rev3/sub/a.ml"
printf 'import "a.ml";\nfa(20)\n' > "$AOT_TMP_DIR/rev3/sub/main.ml"
if [[ "$("$LANGWB" "$AOT_TMP_DIR/rev3/sub/main.ml")" == "41" ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [review3_relative_import_from_file_dir]: expected 41" >&2
  FAIL=$((FAIL + 1))
fi

printf 'type Option = None | Some(val);\ndef mk = fn(x) => Some(x);\nexport Option, mk;\n' > "$AOT_TMP_DIR/rev3/t.ml"
expect_eval "review3_import_module_adt" \
  "import \"$AOT_TMP_DIR/rev3/t.ml\"; match mk(42) { Some(v) => v, None => 0 }" \
  "42"

printf 'type SecretOpt = SN | SS(v);\ndef wrap_s = fn(x) => match SS(x) { SS(v) => v, SN => 0 };\nexport wrap_s;\n' > "$AOT_TMP_DIR/rev3/t_priv.ml"
expect_eval "review4_import_private_adt_used_internally" \
  "import \"$AOT_TMP_DIR/rev3/t_priv.ml\"; wrap_s(42)" \
  "42"
expect_error "review4_import_private_adt_ctor_hidden" \
  "import \"$AOT_TMP_DIR/rev3/t_priv.ml\"; SS(9)" \
  "constructor 'SS' of type 'SecretOpt' is not exported by module 't_priv.ml'"

printf 'def secret = 41;\nsyntax_rule addsec($x:expr) => ($x + secret);\nexport addsec;\n' > "$AOT_TMP_DIR/rev3/priv.ml"
expect_eval "review3_import_hygienic_macro_private_def" \
  "import \"$AOT_TMP_DIR/rev3/priv.ml\"; let secret = 999 in addsec(1)" \
  "42"

printf 'import "c2.ml";\ndef f1 = fn(x) => x;\nexport f1;\n' > "$AOT_TMP_DIR/rev3/c1.ml"
printf 'import "c1.ml";\ndef f2 = fn(x) => f1(x) + 1;\nexport f2;\n' > "$AOT_TMP_DIR/rev3/c2.ml"
expect_error "review3_import_cycle_error" \
  "import \"$AOT_TMP_DIR/rev3/c1.ml\"; f2(1)" \
  "import cycle: c1.ml -> c2.ml -> c1.ml"

# A module that imports an ADT without re-exporting it must not re-mark the
# constructors private to itself: the defining module's own code (and a
# diamond importer of that module) still uses them (FL-13).
mkdir -p "$AOT_TMP_DIR/rev3/nest"
printf 'type NOpt = NNone | NSome(v);\ndef nget = fn(o) => match o { NNone => 0, NSome(v) => v };\nexport NOpt, nget;\n' > "$AOT_TMP_DIR/rev3/nest/o.ml"
printf 'import "o.ml";\ndef nwrap = fn(x) => nget(NSome(x));\nexport nwrap;\n' > "$AOT_TMP_DIR/rev3/nest/r.ml"
expect_eval "import_nested_adt_stays_usable_by_its_module" \
  "import \"$AOT_TMP_DIR/rev3/nest/r.ml\"; nwrap(5)" \
  "5"
expect_eval "import_nested_adt_diamond" \
  "import \"$AOT_TMP_DIR/rev3/nest/r.ml\"; import \"$AOT_TMP_DIR/rev3/nest/o.ml\"; nwrap(5) + nget(NSome(2))" \
  "7"

# A top-level value `def` may call an imported function: `import_alias`
# bindings are initialized in statement order with the value defs, not after
# them (FL-14). An alias of a capturing function is lowered there too, once
# its captures are initialized.
printf 'def inc = fn(x) => x + 1;\nexport inc;\n' > "$AOT_TMP_DIR/rev3/nest/inc.ml"
printf 'def base = 40;\ndef addb = fn(x) => x + base;\nexport addb;\n' > "$AOT_TMP_DIR/rev3/nest/cap.ml"
expect_eval "import_alias_used_by_value_def" \
  "import \"$AOT_TMP_DIR/rev3/nest/inc.ml\"; def v = inc(1); v" \
  "2"
expect_eval "import_alias_used_by_value_def_via_local_fn" \
  "import \"$AOT_TMP_DIR/rev3/nest/inc.ml\"; def g = fn(y) => inc(y) * 10; def v = g(1); v" \
  "20"
expect_eval "import_alias_capturing_fn_used_by_value_def" \
  "import \"$AOT_TMP_DIR/rev3/nest/cap.ml\"; def v = addb(2); def h = fn(y) => addb(y); v + h(0)" \
  "82"
expect_error "import_alias_value_def_arity_checked" \
  "import \"$AOT_TMP_DIR/rev3/nest/inc.ml\"; def v = inc(1, 2); v" \
  "wrong number of arguments to 'inc': expected 1, got 2"

# 22. Review 2026-11-23 worktree (9d9fc47) regression tests
# REPL survives bad == and ADT non-ADT match without exiting
repl_survive=$(printf '{x:1} == {x:1}\n1 + 1\n' | "$LANGWB" --repl 2>&1)
if [[ "$repl_survive" == *"invalid operand to '=='"* ]] && [[ "$repl_survive" == *"=> 2"* ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [review4_repl_survives_type_violation]: got '$repl_survive'" >&2
  FAIL=$((FAIL + 1))
fi

# REPL prints newline before => when print() wrote without newline
repl_nl=$(printf 'print(1)\n' | "$LANGWB" --repl 2>&1)
if [[ "$repl_nl" == *$'1\n=> 0'* ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [review4_repl_print_newline]: got '$repl_nl'" >&2
  FAIL=$((FAIL + 1))
fi

expect_eval "review4_eval_print_newline" \
  '{ print("a"); 5 }' \
  "$(printf 'a\n5')"

expect_error "review4_eq_rejects_int_bool" \
  '1 == true' \
  "invalid operand to '==': bool"

expect_error "review4_eq_rejects_list" \
  '[1] == [1]' \
  "invalid operand to '==': list"

expect_eval "review4_adt_union_prints_some" \
  'type Option = None | Some(val); if runtime_val(1) == 1 then Some(1) else None' \
  "Some(1)"

expect_eval "review4_adt_union_prints_none" \
  'type Option = None | Some(val); if runtime_val(0) == 1 then Some(1) else None' \
  "None"

expect_eval "review4_record_closure_field_prints_fn" \
  'let q = {f: fn(x) => x} in q' \
  "{ f: <fn> }"

expect_error "review4_pattern_arity_multiline_location" \
  "$(printf 'type Option = None | Some(val); match Some(1) {\n  Some(a, b) => a }')" \
  "<input>:2:2: error: pattern 'Some(a, b)' has 2 field(s); constructor 'Some' has 1"

# Two modules defining ADTs with the same type name but distinct variants
printf 'type Option = Nada | Algo(v);\ndef mk2 = fn(x) => Algo(x);\nexport Option, mk2;\n' > "$AOT_TMP_DIR/rev3/t2.ml"
expect_eval "review4_import_same_adt_type_name_distinct_variants" \
  "import \"$AOT_TMP_DIR/rev3/t.ml\"; import \"$AOT_TMP_DIR/rev3/t2.ml\"; match mk2(42) { Algo(v) => v, Nada => 0 }" \
  "42"

# LSP survives bad == with diagnostic AND resolves percent-encoded URI imports
mkdir -p "$AOT_TMP_DIR/rev3/my dir"
printf 'def qval = 42;\nexport qval;\n' > "$AOT_TMP_DIR/rev3/my dir/q.ml"
if python3 - "$LANGWB" "$AOT_TMP_DIR/rev3/my dir" <<'PYEOF'
import json, subprocess, sys, urllib.parse
langwb, spaced_dir = sys.argv[1], sys.argv[2]
def send(p, msg):
    body = json.dumps(msg).encode("utf-8")
    p.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
    p.stdin.flush()
def recv(p):
    headers = {}
    while True:
        line = p.stdout.readline()
        if not line: return None
        line = line.decode("ascii")
        if line in ("\r\n", "\n"): break
        k, v = line.split(":", 1)
        headers[k.strip().lower()] = v.strip()
    return json.loads(p.stdout.read(int(headers["content-length"])).decode("utf-8"))

p = subprocess.Popen([langwb, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
send(p, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
assert recv(p)["id"] == 1
send(p, {"jsonrpc": "2.0", "method": "initialized", "params": {}})

# 1. Bad == must emit a diagnostic and keep the server alive
send(p, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": "file:///bad_eq.ml", "languageId": "minilang", "version": 1, "text": "{x:1} == {x:1}"}
}})
diag1 = recv(p)
assert len(diag1["params"]["diagnostics"]) >= 1, f"expected diagnostic, got {diag1}"

# 2. Percent-encoded file:// URI with space in directory resolves relative import
uri = "file://" + urllib.parse.quote(spaced_dir + "/main.ml")
send(p, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": uri, "languageId": "minilang", "version": 1, "text": 'import "q.ml"; qval'}
}})
diag2 = recv(p)
assert diag2["params"]["diagnostics"] == [], f"unexpected diag on spaced URI: {diag2}"

send(p, {"jsonrpc": "2.0", "id": 2, "method": "shutdown", "params": None})
assert recv(p)["id"] == 2
send(p, {"jsonrpc": "2.0", "method": "exit", "params": None})
p.wait(timeout=5)
assert p.returncode == 0
PYEOF
then
  PASS=$((PASS + 1))
else
  echo "FAIL [review4_lsp_survives_type_violation_and_decodes_uri]: LSP test failed" >&2
  FAIL=$((FAIL + 1))
fi

# 2026-11-23 follow-up: non-ADT `match` scrutinee is reported once, at the
# `match`, without leaking the template's `__m__` or a `<macro:…>` location.
nonadt_out=$("$LANGWB" -e 'type T = A | B; match runtime_val(0) { A => 1, B => 2 }' 2>&1 || true)
if [[ "$nonadt_out" == *"<input>:1:16: error: value matched by 'match' must be T, got int64"* ]] &&
   [[ "$nonadt_out" != *"__m__"* ]] && [[ "$nonadt_out" != *"<macro:"* ]] &&
   [[ $(grep -c "value matched by" <<<"$nonadt_out") -eq 1 ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [review5_match_non_adt_scrutinee_message]: got '$nonadt_out'" >&2
  FAIL=$((FAIL + 1))
fi

# Exported `syntax_ext` and `export grammar` macros resolve the module's private
# `def`s, not the importer's bindings of the same name.
cat > "$AOT_TMP_DIR/rev3/priv_ext.ml" <<'MLEOF'
def secret = 41;
syntax_ext sec_ext {
  grammar expr += addsec_expr core(passthrough);
  grammar addsec_expr : 'addsec' expr;
  syntax_rule form addsec_expr(_, $x:expr) => "($x + secret)";
};
export sec_ext;
MLEOF
expect_eval "review5_import_syntax_ext_hygienic_private_def" \
  "import \"$AOT_TMP_DIR/rev3/priv_ext.ml\"; let secret = 999 in using syntax sec_ext in { addsec 1 }" \
  "42"
cat > "$AOT_TMP_DIR/rev3/priv_gram.ml" <<'MLEOF'
def secret = 41;
grammar expr += addsec2_expr core(passthrough);
grammar addsec2_expr : 'addsec2' expr;
syntax_rule form addsec2_expr(_, $x:expr) => "($x + secret)";
export grammar, addsec2_expr;
MLEOF
expect_eval "review5_import_export_grammar_hygienic_private_def" \
  "import \"$AOT_TMP_DIR/rev3/priv_gram.ml\"; let secret = 999 in addsec2 1" \
  "42"

# Same-file macros resolve template identifiers to the file's own top-level
# `def`s (they are wrapped with the file's scope), and stay hygienic when the
# use site shadows the name.
expect_eval "review5_same_file_syntax_rule_refs_def" \
  'def secret = 41; syntax_rule addsec($x:expr) => ($x + secret); addsec(1)' \
  "42"
expect_eval "review5_same_file_syntax_rule_def_not_captured_by_let" \
  'def secret = 41; syntax_rule addsec($x:expr) => ($x + secret); let secret = 999 in addsec(1)' \
  "42"
expect_eval "review5_same_file_syntax_rule_def_not_captured_by_block_def" \
  'def secret = 41; syntax_rule addsec($x:expr) => ($x + secret); let y = 2 in { def secret = 5; addsec(y) }' \
  "43"
expect_eval "review5_same_file_guest_macro_refs_def" \
  'def secret = 41; macro addsec => syntax_replace(syntax_parse("expr", "(__a__ + secret)"), "__a__", syntax_argument(syntax_form(), 0)); let secret = 999 in addsec(1)' \
  "42"
expect_eval "review5_same_file_syntax_ext_refs_def" "
  def secret = 41;
  syntax_ext e {
    grammar expr += as_expr core(passthrough);
    grammar as_expr : 'addsec' expr;
    syntax_rule form as_expr(_, \$x:expr) => \"(\$x + secret)\";
  };
  let secret = 9 in using syntax e in { addsec 1 }
" "42"
printf 'def secret = 41;\nsyntax_rule addsec($x:expr) => ($x + secret);\ndef use_it = fn(y) => let secret = 0 in addsec(y);\nexport use_it, addsec;\n' > "$AOT_TMP_DIR/rev3/inner_macro.ml"
expect_eval "review5_module_uses_own_macro_internally" \
  "import \"$AOT_TMP_DIR/rev3/inner_macro.ml\"; let secret = 7 in use_it(1) + addsec(0)" \
  "83"

# Diagnostics inside an imported module name the module file.
printf 'def f = fn(x) => x + 1;\ndef g = fn(y) =>\n  nope(y);\nexport g;\n' > "$AOT_TMP_DIR/rev3/bad_mod.ml"
expect_error "review5_module_error_names_file" \
  "import \"$AOT_TMP_DIR/rev3/bad_mod.ml\"; g(1)" \
  "bad_mod.ml:3:2: error: unbound identifier 'nope'"
printf 'type T = A | B;\ndef h = fn(x) => match x { A => 1, B => 2 };\ndef k = fn(u) => h(3);\nexport k;\n' > "$AOT_TMP_DIR/rev3/bad_mod_ifa.ml"
expect_error "review5_module_ifa_error_names_file" \
  "import \"$AOT_TMP_DIR/rev3/bad_mod_ifa.ml\"; k(0)" \
  "bad_mod_ifa.ml:2:17: error: value matched by 'match' must be T, got int64"
printf 'type T = A | A;\n' > "$AOT_TMP_DIR/rev3/bad_mod_decl.ml"
expect_error "review5_module_decl_error_names_file" \
  "import \"$AOT_TMP_DIR/rev3/bad_mod_decl.ml\"; 1" \
  "bad_mod_decl.ml:1:13: error: duplicate variant 'A' in type 'T'"
expect_error "review5_main_file_error_unprefixed" 'nope' "<input>:1:0: error: unbound identifier 'nope'"

# The LSP reports a module's diagnostic at the top of the open document, not at
# the module's line number.
if python3 - "$LANGWB" "$AOT_TMP_DIR/rev3" <<'PYEOF'
import json, subprocess, sys, urllib.parse
langwb, d = sys.argv[1], sys.argv[2]
def send(p, msg):
    body = json.dumps(msg).encode("utf-8")
    p.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
    p.stdin.flush()
def recv(p):
    headers = {}
    while True:
        line = p.stdout.readline()
        if not line: return None
        line = line.decode("ascii")
        if line in ("\r\n", "\n"): break
        k, v = line.split(":", 1)
        headers[k.strip().lower()] = v.strip()
    return json.loads(p.stdout.read(int(headers["content-length"])).decode("utf-8"))
p = subprocess.Popen([langwb, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
send(p, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
assert recv(p)["id"] == 1
uri = "file://" + urllib.parse.quote(d + "/uses_bad.ml")
send(p, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": uri, "languageId": "minilang", "version": 1,
                     "text": 'import "bad_mod.ml";\n\n\ng(1)'}}})
diags = recv(p)["params"]["diagnostics"]
mod = [x for x in diags if "bad_mod.ml:3:2" in x["message"]]
assert mod, f"no module diagnostic: {diags}"
assert mod[0]["range"]["start"]["line"] == 0, f"module diagnostic misplaced: {mod[0]}"
send(p, {"jsonrpc": "2.0", "id": 2, "method": "shutdown", "params": None})
assert recv(p)["id"] == 2
send(p, {"jsonrpc": "2.0", "method": "exit", "params": None})
p.wait(timeout=5)
PYEOF
then
  PASS=$((PASS + 1))
else
  echo "FAIL [review5_lsp_module_diag_not_misplaced]: LSP test failed" >&2
  FAIL=$((FAIL + 1))
fi

# `export grammar;` alone also exports the form macros for its productions.
cat > "$AOT_TMP_DIR/rev3/gram_only.ml" <<'MLEOF'
def secret = 41;
grammar expr += addsec3_expr core(passthrough);
grammar addsec3_expr : 'addsec3' expr;
syntax_rule form addsec3_expr(_, $x:expr) => "($x + secret)";
export grammar;
MLEOF
expect_eval "review5_export_grammar_exports_form_macros" \
  "import \"$AOT_TMP_DIR/rev3/gram_only.ml\"; let secret = 999 in addsec3 1" \
  "42"

# Readable non-bool condition, bare-constructor hint, private-constructor
# explanation, constructor-only printing, and analysis macro def hygiene.
expect_error "review6_while_literal_condition_named" 'while 0 do 1' \
  "condition of 'while' must be bool, got int64"
expect_error "review6_if_literal_condition_named" 'let y = 1 in if "a" then 1 else 2' \
  "<input>:1:13: error: condition of 'if' must be bool, got string"
expect_eval "review6_bool_literal_condition_ok" 'let i = 0 in if true then 1 else 2' "1"
expect_error "review6_bare_ctor_pattern_hint" \
  'type Option = None | Some(val); match Some(1) { Some => 1, None => 0 }' \
  "pattern 'Some' has 0 field(s); constructor 'Some' has 1; write 'Some(_)' to ignore the field(s)"
expect_error "review6_private_ctor_in_pattern_explained" \
  "import \"$AOT_TMP_DIR/rev3/t_priv.ml\"; match wrap_s(1) { SS(v) => v, _ => 0 }" \
  "constructor 'SS' of type 'SecretOpt' is not exported by module 't_priv.ml'"
printf 'type Option = None | Some(val);\ndef mk = fn(x) => Some(x);\nexport mk;\n' > "$AOT_TMP_DIR/rev3/opt_a.ml"
printf 'type Option = Nada | Algo(v);\ndef mk2 = fn(x) => Algo(x);\nexport mk2;\n' > "$AOT_TMP_DIR/rev3/opt_b.ml"
expect_eval "review6_qualified_adt_prints_ctor_name" \
  "import \"$AOT_TMP_DIR/rev3/opt_a.ml\"; import \"$AOT_TMP_DIR/rev3/opt_b.ml\"; {a: mk(1), b: mk2(2)}" \
  "{ a: Some(1), b: Algo(2) }"
expect_eval "review6_analysis_macro_refs_def" \
  'def secret = 41; analysis_macro addsec1 => syntax_replace(syntax_parse("expr", "(__a__ + secret)"), "__a__", syntax_argument(syntax_form(), 0)); addsec1(1)' \
  "42"
expect_eval "review6_analysis_macro_def_not_captured_by_let" \
  'def secret = 41; analysis_macro addsec1 => syntax_replace(syntax_parse("expr", "(__a__ + secret)"), "__a__", syntax_argument(syntax_form(), 0)); let secret = 999 in addsec1(1)' \
  "42"

# A closure called from two sites with different constants: the closure-call
# inliner must not kill the closure construction that the other call still uses.
expect_eval "review6_closure_two_constant_calls" \
  'let s = 41 in let f = fn(x) => x + s in f(1) + f(2)' "85"
expect_eval "review6_closure_two_calls_runtime_capture" \
  'let s = runtime_val(41) in let f = fn(x) => x + s in f(1) + f(2) + f(3)' "129"
expect_eval "review6_closure_two_captures_two_calls" \
  'let a = 1 in let b = 2 in let g = fn(x, y) => x * a + y * b in g(1, 2) + g(3, 4)' "16"

# Constructor equality, reserved `_tag`, misplaced `import`.
ADT_PRE='type Option = None | Some(val); type Color = Red | Green | Blue;'
expect_eval "review7_eq_nullary_ctors" "$ADT_PRE {a: None == None, b: Red == Green, c: Red != Green}" \
  "{ a: true, b: false, c: true }"
expect_eval "review7_eq_union_vs_nullary" \
  "$ADT_PRE let o = if runtime_val(0) == 1 then Some(3) else None in {a: o == None, b: None != o, c: Some(1) == None}" \
  "{ a: true, b: false, c: false }"
expect_eval "review7_eq_enum_runtime" \
  "$ADT_PRE let c = if runtime_val(1) == 1 then Green else Red in {g: c == Green, r: c == Red}" \
  "{ g: true, r: false }"
expect_eval "review7_eq_in_function_contours" \
  "$ADT_PRE def is_none = fn(o) => o == None; {a: is_none(Some(1)), b: is_none(None)}" \
  "{ a: false, b: true }"
expect_error "review7_eq_payload_ctors_rejected" "$ADT_PRE Some(1) == Some(1)" \
  "invalid operand to '==': Option::Some"
expect_error "review7_eq_different_adts_rejected" "$ADT_PRE None == Red" "invalid operand to '=='"
expect_error "review7_assign_tag_rejected" "$ADT_PRE let o = None in { o._tag = 5; o }" \
  "cannot assign to '_tag': it is reserved for the variant of ADT values"
expect_eval "review7_assign_variant_field_allowed" "$ADT_PRE let o = Some(1) in { o.val = 5; o }" "Some(5)"
expect_error "review7_import_in_block_explained" '{ import "x.ml"; 1 }' \
  "'import' is only allowed at the top level of a file"
expect_eval "review7_ident_named_import_ok" 'let import = 3 in import + 1' "4"

# Recursive values print through per-type printer functions: any depth, with
# `<cycle>` for a value that reaches itself and `...` past 1000 levels.
LIST_PRE='type L = Nil | Cons(h, t); rec build = fn(n) => if n == 0 then Nil else Cons(n, build(n - 1)) in'
expect_eval "review7_print_cycle_self" \
  'type L = Nil | Cons(h, t); let c = Cons(1, Nil) in { c.t = c; c }' "Cons(1, <cycle>)"
expect_eval "review7_print_deep_list" "$LIST_PRE build(9)" \
  "Cons(9, Cons(8, Cons(7, Cons(6, Cons(5, Cons(4, Cons(3, Cons(2, Cons(1, Nil)))))))))"
expect_eval "review7_print_literal_list_past_old_limit" \
  'type L = Nil | Cons(h, t); Cons(1, Cons(2, Cons(3, Cons(4, Cons(5, Cons(6, Cons(7, Cons(8, Nil))))))))' \
  "Cons(1, Cons(2, Cons(3, Cons(4, Cons(5, Cons(6, Cons(7, Cons(8, Nil))))))))"
expect_eval "review7_print_shared_not_cycle" \
  'type L = Nil | Cons(h, t); let c = Cons(1, Nil) in {a: c, b: c}' "{ a: Cons(1, Nil), b: Cons(1, Nil) }"
deep_out=$("$LANGWB" -e "$LIST_PRE build(1200)" 2>&1 || true)
if [[ "$deep_out" == "Cons(1200, Cons(1199, "* ]] && [[ "$deep_out" == *"Cons(201, ...)"* ]] &&
   [[ "$deep_out" != *"<union>"* ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [review7_print_depth_limit]: got '${deep_out:0:120}...'" >&2
  FAIL=$((FAIL + 1))
fi

# Field assignment through a record class IFA split into clones (WbSymbol::copy
# must keep the clone's members).
LPRE='type L = Nil | Cons(h, t);'
expect_eval "review8_set_field_on_split_ctor" "$LPRE let c = Cons(1, Cons(2, Nil)) in { c.t.h = 5; c }" \
  "Cons(1, Cons(5, Nil))"
expect_eval "review8_set_tail_on_split_ctor" "$LPRE let c = Cons(1, Cons(2, Nil)) in { c.t.t = Cons(3, Nil); c }" \
  "Cons(1, Cons(2, Cons(3, Nil)))"
expect_eval "review8_set_cycle_through_nested_field" \
  "$LPRE let c = Cons(1, Cons(2, Cons(3, Nil))) in { c.t.t = c; c }" "Cons(1, Cons(2, <cycle>))"
expect_eval "review8_set_field_on_split_record" \
  'let mk = fn(a, b) => {h: a, t: b} in let c = mk(1, mk(2, 0)) in { c.t.h = 5; c }' \
  "{ h: 1, t: { h: 5, t: 0 } }"
expect_error "review8_set_field_maybe_nil_rejected" \
  "$LPRE let c = if runtime_val(1) == 1 then Cons(1, Nil) else Nil in { c.h = 5; c }" \
  "unresolved member 'h' of class 'L::Nil'"

# 2026-11-23 review of 7d79d9e..eecfcf9.
# §2.1: a union of two clones of one class with differently typed members
# gets distinct classtags (reads_fields demand), so printing picks the right one.
expect_eval "review9_print_union_split_ctor_int" \
  'type L = Nil | Cons(h, t); if runtime_val(1) == 1 then Cons(1, Nil) else Cons("a", Nil)' "Cons(1, Nil)"
expect_eval "review9_print_union_split_ctor_str" \
  'type L = Nil | Cons(h, t); if runtime_val(0) == 1 then Cons(1, Nil) else Cons("a", Nil)' 'Cons("a", Nil)'
expect_eval "review9_print_union_split_record" \
  '{ def mk = fn(x) => { a: x }; if runtime_val(0) == 1 then mk(1) else mk("hi") }' '{ a: "hi" }'
expect_eval "review9_print_union_split_nested" \
  'type L = Nil | Cons(h, t); let x = if runtime_val(1) == 1 then Cons(1, Nil) else Cons("a", Nil) in {v: x}' \
  "{ v: Cons(1, Nil) }"
# §2.2: `_tag` is reserved in type declarations and record literals.
expect_error "review9_tag_field_in_type_rejected" 'type Box = B(_tag); B(42)' \
  "'_tag' cannot be a field of variant 'B'"
expect_error "review9_tag_field_in_record_rejected" '{ _tag: 7 }' "'_tag' cannot be a record field"
# §2.3: exported macros can use the module's unexported helper macros; the
# helpers stay invisible to the importer, and same-named importer macros do not
# interfere. Exported guest `macro`s keep their module Workbench alive.
printf 'syntax_rule priv_inc($x:expr) => ($x + 1);\nsyntax_rule pub_inc2($x:expr) => priv_inc(priv_inc($x));\nexport pub_inc2;\n' > "$AOT_TMP_DIR/rev3/helper_mac.ml"
expect_eval "review9_exported_macro_uses_private_helper" \
  "import \"$AOT_TMP_DIR/rev3/helper_mac.ml\"; pub_inc2(40)" "42"
expect_eval "review9_exported_macro_helper_in_let_body" \
  "import \"$AOT_TMP_DIR/rev3/helper_mac.ml\"; let y = 5 in y + pub_inc2(0)" "7"
expect_error "review9_private_helper_hidden" \
  "import \"$AOT_TMP_DIR/rev3/helper_mac.ml\"; priv_inc(1)" "unbound identifier 'priv_inc'"
expect_eval "review9_private_helper_vs_importer_macro" \
  "import \"$AOT_TMP_DIR/rev3/helper_mac.ml\"; syntax_rule priv_inc(\$x:expr) => (\$x * 100); priv_inc(2) + pub_inc2(5)" \
  "207"
printf 'def secret = 41;\nmacro addsec => syntax_replace(syntax_parse("expr", "(__a__ + secret)"), "__a__", syntax_argument(syntax_form(), 0));\nexport addsec;\n' > "$AOT_TMP_DIR/rev3/guest_mac.ml"
expect_eval "review9_exported_guest_macro" \
  "import \"$AOT_TMP_DIR/rev3/guest_mac.ml\"; let secret = 9 in addsec(1)" "42"
expect_eval "review9_free_id_eq_top_level_def" \
  'def otherwise = 5; macro is_else => let c = syntax_form() in if syntax_free_identifiers_equal(syntax_argument(c, 0), syntax_parse("expr", "otherwise")) then syntax_parse("expr", "1") else syntax_parse("expr", "0"); {a: is_else(otherwise), b: is_else(foo), c: let otherwise = 2 in is_else(otherwise)}' \
  "{ a: 1, b: 0, c: 0 }"
# §2.4: an LSP diagnostic from a module whose name starts with a digit is
# placed at the top of the open document, not read as a line number.
mkdir -p "$AOT_TMP_DIR/rev3/digits"
printf 'def g = fn(y) =>\n  nope(y);\nexport g;\n' > "$AOT_TMP_DIR/rev3/digits/3mod.ml"
if python3 - "$LANGWB" "$AOT_TMP_DIR/rev3/digits" <<'PYEOF'
import json, subprocess, sys, urllib.parse
langwb, d = sys.argv[1], sys.argv[2]
def send(p, msg):
    body = json.dumps(msg).encode("utf-8")
    p.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
    p.stdin.flush()
def recv(p):
    headers = {}
    while True:
        line = p.stdout.readline()
        if not line: return None
        line = line.decode("ascii")
        if line in ("\r\n", "\n"): break
        k, v = line.split(":", 1)
        headers[k.strip().lower()] = v.strip()
    return json.loads(p.stdout.read(int(headers["content-length"])).decode("utf-8"))
p = subprocess.Popen([langwb, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
send(p, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
assert recv(p)["id"] == 1
uri = "file://" + urllib.parse.quote(d + "/main.ml")
send(p, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": uri, "languageId": "minilang", "version": 1,
                     "text": 'import "3mod.ml";\n\n\ng(1)'}}})
diags = recv(p)["params"]["diagnostics"]
mod = [x for x in diags if "3mod.ml:2:2" in x["message"]]
assert mod, f"no module diagnostic: {diags}"
assert mod[0]["range"]["start"]["line"] == 0, f"module diagnostic misplaced: {mod[0]}"
send(p, {"jsonrpc": "2.0", "id": 2, "method": "shutdown", "params": None})
assert recv(p)["id"] == 2
send(p, {"jsonrpc": "2.0", "method": "exit", "params": None})
p.wait(timeout=5)
PYEOF
then
  PASS=$((PASS + 1))
else
  echo "FAIL [review9_lsp_digit_module_name]: LSP test failed" >&2
  FAIL=$((FAIL + 1))
fi

# Transitive helper macros across module boundaries (b_priv -> b_pub -> a_pub)
printf 'syntax_rule b_priv($x:expr) => ($x + 1);\nsyntax_rule b_pub($x:expr) => b_priv($x);\nexport b_pub;\n' > "$AOT_TMP_DIR/rev3/trans_b.ml"
printf 'import "trans_b.ml";\nsyntax_rule a_pub($x:expr) => b_pub($x);\nexport a_pub;\n' > "$AOT_TMP_DIR/rev3/trans_a.ml"
expect_eval "review5_transitive_helper_macro_across_modules" \
  "import \"$AOT_TMP_DIR/rev3/trans_a.ml\"; a_pub(41)" \
  "42"
expect_error "review5_transitive_unexported_macro_stays_hidden" \
  "import \"$AOT_TMP_DIR/rev3/trans_a.ml\"; b_pub(41)" \
  "unbound identifier 'b_pub'"

# `for_syntax` helpers (including recursive functions) work in `macro`,
# `form_macro`, `analysis_macro`, `check`, `hook`, and `prim ... transfer` bodies
# after `expr := ...` replaces the guest grammar without any
# `let ... = ... in ...` rule.
cat > "$AOT_TMP_DIR/rev3/replaced_for_syntax.lang" <<'LANGEOF'
for_syntax k_bias => 10;
for_syntax mk_plus_bias => fn(x) =>
  syntax_replace(syntax_parse("expr", "(__x__ + 10)"), "__x__", x);

grammar {
  expr := 'bind' "[a-zA-Z_][a-zA-Z0-9_]*" ':=' expr 'within' expr right(0) core(let, bind=1, rhs=3, body=5)
        | 'lam' '(' params ')' '->' expr                          right(0) core(lambda, bind=2, body=5)
        | 'cond' expr 'then' expr 'else' expr                     right(0) core(if, test=1, then=3, else=5)
        | expr '==' expr                                          left(1)  core(binop, lhs=0, op=1, rhs=2)
        | expr '+' expr                                           left(3)  core(binop, lhs=0, op=1, rhs=2)
        | expr '-' expr                                           left(3)  core(binop, lhs=0, op=1, rhs=2)
        | expr '*' expr                                           left(4)  core(binop, lhs=0, op=1, rhs=2)
        | expr '(' args ')'                                       left(5)  core(app, fn=0, args=2)
        | expr '(' ')'                                            left(5)  core(app, fn=0)
        | '(' expr ')'                                                     core(paren, inner=1)
        | "\"([^\"\\]|\\[^])*\""                                           core(string)
        | "[0-9]+"                                                         core(datum)
        | biased_form                                                      core(passthrough)
        | "[a-zA-Z_][a-zA-Z0-9_]*"                                         core(ident);
  biased_form : 'biased' '(' expr ')';
};

for_syntax unroll_mul => lam(sym_stx, n) ->
  cond n == 1 then sym_stx
  else syntax_replace(
         syntax_replace(syntax_parse("expr", "(__a__ * __b__)"), "__a__", sym_stx),
         "__b__", unroll_mul(sym_stx, n - 1));

macro add_bias => mk_plus_bias(syntax_argument(syntax_form(), 0));

form_macro biased_form => mk_plus_bias(syntax_child(syntax_form(), 2));

analysis_macro pow_const =>
  bind c := syntax_form() within
    bind b := syntax_argument(c, 0) within
      bind e := syntax_argument(c, 1) within
        cond analysis_is_constant_int64(e) then
          syntax_replace(
            syntax_replace(syntax_parse("expr", "bind __t := __b__ within __body__"),
                       "__b__", b),
            "__body__", unroll_mul(syntax_parse("expr", "__t"), analysis_constant_int64(e)))
        else b;

prim my_abs c_call "llabs" transfer =>
  cond transfer_argument_is_constant_int64(0) then
    transfer_result_constant_int64(transfer_argument_constant_int64(0) + (k_bias - 10))
  else transfer_result_int64();

check call guard_fn =>
  bind n := syntax_form() within
    bind a := syntax_argument(n, 0) within
      cond analysis_is_constant_int64(a) then
        cond analysis_constant_int64(a) == k_bias then
          syntax_error(a, "forbidden bias constant")
        else 0
      else 0;
LANGEOF

expect_eval "for_syntax_under_replaced_grammar" \
  "$(printf '#lang %s/rev3/replaced_for_syntax.lang\nbind guard_fn := lam(x) -> x within bind x := add_bias(2) within pow_const(my_abs(3), 3) + guard_fn(x)' "$AOT_TMP_DIR")" \
  "39"
expect_error "for_syntax_check_under_replaced_grammar" \
  "$(printf '#lang %s/rev3/replaced_for_syntax.lang\nbind guard_fn := lam(x) -> x within guard_fn(10)' "$AOT_TMP_DIR")" \
  "forbidden bias constant"
expect_error "for_syntax_replaced_grammar_rejects_minilang_let" \
  "$(printf '#lang %s/rev3/replaced_for_syntax.lang\nlet x = 1 in x' "$AOT_TMP_DIR")" \
  "syntax error"
expect_eval "for_syntax_form_macro_under_replaced_grammar" \
  "$(printf '#lang %s/rev3/replaced_for_syntax.lang\nbind guard_fn := lam(x) -> x within biased(5)' "$AOT_TMP_DIR")" \
  "15"

# A child `#lang` declares a `for_syntax` helper in the replaced syntax and
# uses it from `hook module_begin`.
cat > "$AOT_TMP_DIR/rev3/replaced_for_syntax_hook.lang" <<LANGEOF
#lang $AOT_TMP_DIR/rev3/replaced_for_syntax.lang
for_syntax wrap_magic => lam(body) ->
  syntax_replace(
    syntax_replace(syntax_parse("expr", "bind __id__ := 32 within __body__"),
               "__id__", syntax_unhygienic_identifier("magic")),
    "__body__", body);
hook module_begin => wrap_magic(syntax_form());
LANGEOF
expect_eval "for_syntax_hook_under_replaced_grammar" \
  "$(printf '#lang %s/rev3/replaced_for_syntax_hook.lang\nbind guard_fn := lam(x) -> x within magic + 10' "$AOT_TMP_DIR")" \
  "42"

# Under the default minilang grammar: lambda helpers are bound recursively
# (`LetRec`), while non-lambda helpers stay non-recursive (`Let`), so a
# redefinition can still refer to the previous binding of the same name.
expect_eval "for_syntax_recursive_helper_minilang" \
  'for_syntax fact_stx => fn(n) => if n == 0 then 1 else n * fact_stx(n - 1); macro fact5 => syntax_int64(fact_stx(5)); fact5()' \
  "120"
expect_eval "for_syntax_nonlambda_shadows_previous" \
  'for_syntax k => 1; for_syntax k => k + 41; macro getk => syntax_int64(k); getk()' \
  "42"
# Step 14 M2 (C1): bool constants, after analysis and in a transfer.
expect_error "s14_analysis_constant_bool" \
  'check call cb => let c = syntax_argument(syntax_form(), 0) in if analysis_is_constant_bool(c) then (if analysis_constant_bool(c) then 0 else syntax_error(c, "always false")) else 0; prim cb c_call "_CG_wb_test_bool_not" (bool) -> bool; let v = 2 < 1 in cb(v)' \
  "always false"
expect_eval "s14_analysis_constant_bool_not_int64" \
  'check call cb => let c = syntax_argument(syntax_form(), 0) in if analysis_is_constant_bool(c) then syntax_error(c, "a bool") else 0; prim cb c_call "labs" (int64) -> int64; cb(7)' \
  "7"
expect_error "s14_transfer_constant_bool" \
  'prim both transfer => if transfer_argument_is_constant_bool(0) then transfer_result_constant_bool(if transfer_argument_constant_bool(0) then transfer_argument_constant_bool(1) else false) else transfer_result_bool(); check call cb => let c = syntax_argument(syntax_form(), 0) in if analysis_is_constant_bool(c) then syntax_error(c, if analysis_constant_bool(c) then "T" else "F") else 0; prim cb c_call "_CG_wb_test_bool_not" (bool) -> bool; cb(both(1 < 2, 4 < 3))' \
  "error: F"
# C2: bool and void in a prim's signature (a C `bool`; no value).
expect_eval "s14_prim_sig_bool" \
  'prim bnot c_call "_CG_wb_test_bool_not" (bool) -> bool; if bnot(runtime_val(5) < 3) then 10 else 20' \
  "10"
expect_eval "s14_prim_sig_bool_false" \
  'prim bnot c_call "_CG_wb_test_bool_not" (bool) -> bool; if bnot(runtime_val(1) < 3) then 10 else 20' \
  "20"
expect_error "s14_prim_sig_bool_given_int64" \
  'prim bnot c_call "_CG_wb_test_bool_not" (bool) -> bool; bnot(3)' \
  "invalid argument to 'bnot': int64"
expect_eval "s14_prim_sig_void" \
  'prim seed c_call "srand" (int64) -> void; prim r c_call "rand" () -> int64; { seed(7); r() >= 0 }' \
  "true"
expect_error "s14_prim_sig_void_value_used" \
  'prim seed c_call "srand" (int64) -> void; seed(1) + 1' \
  "invalid operand to '+': void_type"
expect_error "s14_prim_sig_void_parameter" \
  'prim seed c_call "srand" (void) -> int64; 1' \
  "'void' is only a result type: a parameter has a value"
# Step 14 M4 (A1): call targets, per contour. `ap`'s two contours (one per
# function passed) each reach one function; IFA's names are the function
# values' type names, so `analysis_call_target_is(c, f)` compares them.
expect_eval "s14_call_target_is_per_contour" \
  'analysis_macro isf => let c = syntax_argument(syntax_form(), 0) in if analysis_call_target_is(c, syntax_argument(syntax_form(), 1)) then syntax_int64(1) else syntax_int64(0); { def f = fn(x) => x + 1; def g = fn(x) => x * 2; def ap = fn(h, v) => isf(h(v), f) * 10 + isf(h(v), g); ap(f, 1) * 100 + ap(g, 2) }' \
  "1001"
expect_eval "s14_call_target_count_merged" \
  'analysis_macro tc => syntax_int64(analysis_call_target_count(syntax_argument(syntax_form(), 0))); { def f = fn(x) => x + 1; def g = fn(x) => x * 2; def k = fn(b) => if b == 1 then f else g; def ap = fn(h, v) => tc(h(v)); ap(k(runtime_val(1)), 1) }' \
  "2"
expect_eval "s14_call_target_count_primitive" \
  'analysis_macro tc => syntax_int64(analysis_call_target_count(syntax_argument(syntax_form(), 0))); tc(runtime_val(3))' \
  "0"
expect_error "s14_call_target_in_syntax_stage" \
  'macro tc => syntax_int64(analysis_call_target_count(syntax_argument(syntax_form(), 0))); tc(runtime_val(3))' \
  "reads analysis results"
# A2: liveness. A dropped value is not live; one used directly, through a
# `def`, or folded to a constant is.
expect_error "s14_is_live_dropped" \
  'check call runtime_val => if analysis_is_live(syntax_form()) then 0 else syntax_error(syntax_form(), "value dropped"); { runtime_val(4); 5 }' \
  "value dropped"
expect_error "s14_is_live_dropped_def" \
  'check call runtime_val => if analysis_is_live(syntax_form()) then 0 else syntax_error(syntax_form(), "value dropped"); { def u = runtime_val(4); 5 }' \
  "value dropped"
expect_eval "s14_is_live_used" \
  'check call runtime_val => if analysis_is_live(syntax_form()) then 0 else syntax_error(syntax_form(), "value dropped"); { def u = runtime_val(4); u * 2 }' \
  "8"
expect_eval "s14_is_live_folded_constant" \
  'analysis_macro lv => if analysis_is_live(syntax_argument(syntax_form(), 0)) then syntax_int64(1) else syntax_int64(0); { def k = fn(x) => x * 3; lv(k(2)) }' \
  "1"
# Step 14 M5: purity (A4). A call is pure when every function it may
# reach is, per contour; a primitive's when it is functional and, for a
# guest `prim`, declared `pure`.
S14_PU='analysis_macro pu => if analysis_is_pure(syntax_argument(syntax_form(), 0)) then syntax_int64(1) else syntax_int64(0);'
expect_eval "s14_is_pure_direct" \
  "$S14_PU"' { def sq = fn(x) => x * x; def sh = fn(x) => { println(x); x }; pu(sq(runtime_val(2))) * 10 + pu(sh(runtime_val(2))) }' \
  "10"
expect_eval "s14_is_pure_per_contour" \
  "$S14_PU"' { def sq = fn(x) => x * x; def sh = fn(x) => { println(x); x }; def ap = fn(h, v) => pu(h(v)); ap(sq, 3) * 10 + ap(sh, 4) }' \
  "10"
expect_eval "s14_is_pure_primitive" "$S14_PU"' pu(runtime_val(3)) * 10 + pu(println(3))' "10"
expect_eval "s14_is_pure_not_a_call" "$S14_PU"' { def k = 4; pu(k) }' "0"
expect_eval "s14_is_pure_guest_prim_declared" \
  "$S14_PU"' prim a1 pure c_call "labs" (int64) -> int64; prim a2 c_call "labs" (int64) -> int64; pu(a1(runtime_val(0 - 3))) * 10 + pu(a2(runtime_val(0 - 3)))' \
  "10"
# A record a function builds is its own; storing into one passed in is not
# pure, and nor is reading a field something stores into.
expect_eval "s14_is_pure_store" \
  "$S14_PU"' { def mk = fn(a) => { x: a, y: a }; def setx = fn(r) => { r.x = 7; 0 }; def rd = fn(r) => r.y + 1; def r = mk(runtime_val(2)); pu(mk(3)) * 100 + pu(setx(r)) * 10 + pu(rd(r)) }' \
  "100"
expect_eval "s14_is_pure_read_unstored" \
  "$S14_PU"' { def mk = fn(a) => { x: a, y: a }; def rd = fn(r) => r.y + 1; def r = mk(runtime_val(2)); pu(rd(r)) }' \
  "1"
expect_error "s14_is_pure_in_syntax_stage" \
  'macro pz => syntax_int64(analysis_is_pure(syntax_argument(syntax_form(), 0))); pz(runtime_val(3))' \
  "reads analysis results"
# FS-7: a call whose result is a constant still runs its effects (the
# inliner put `println(x)` where the constant result was, and code
# generation folded it away).
expect_eval "s14_fs7_effect_in_constant_call" '{ def f = fn(x) => { println(x); x + 1 }; f(2) }' "$(printf '2\n3')"
expect_eval "s14_fs7_effect_constant_reply" '{ def f = fn(x) => { println(x); 7 }; f(runtime_val(2)) }' "$(printf '2\n7')"
expect_eval "s14_fs7_calc_unused_let" "$(printf '#lang calc\nf(x) = let u = println(x) in x + 1;\nf 2')" "$(printf '2\n3')"
mkdir -p "$AOT_TMP_DIR/s14_fs7"
fl20_check "s14_fs7_effect_in_constant_call_aot" "$(printf '2\n3')" \
  bash -c "'$LANGWB_ABS' build -o '$AOT_TMP_DIR/s14_fs7/a' -e '{ def f = fn(x) => { println(x); x + 1 }; f(2) }' >/dev/null 2>&1 && '$AOT_TMP_DIR/s14_fs7/a'"
# Each rule on an MLite program, by `LANGWB_DEBUG_PURITY`'s verdicts.
mkdir -p "$AOT_TMP_DIR/s14_purity"
cat >"$AOT_TMP_DIR/s14_purity/rules.mlite" <<'MLITE'
#lang mlite
var c = 0;
fun sq(x) = x * x;
fun shout(x) = do println(int_to_str(x)); x end;
fun via(x) = shout(x) + 1;
fun inc() = do c := c + 1; 0 end;
fun get() = c + 0;
fun mk(a) = { x: a, y: a };
fun setx(r) = do r.x := 7; 0 end;
fun usesx(r) = r.y + 1;
fun loc(n) = do var t = n; t := t + 1; t end;
fun tick(x) = clock_ticks() + x;
fun ab(x) = abs_i(x);
val r = mk(2);
sq(clock_ticks()) + via(clock_ticks()) + inc() + get() + setx(r) + usesx(r) + mk(3).x + loc(4) + tick(1) + ab(-3)
MLITE
fl20_check "s14_purity_rules" "$(printf '%s\n' \
  "ab: pure" \
  "get: reads a field that is stored into" \
  "inc: stores into an object it did not create" \
  "loc: pure" \
  "mk: pure" \
  "setx: stores into an object it did not create" \
  "shout: calls 'println'" \
  "sq: pure" \
  "tick: calls 'clock_ticks'" \
  "usesx: reads a field that is stored into" \
  "via: calls '__wb_deffn_shout_2'")" \
  bash -c "LANGWB_DEBUG_PURITY=1 '$LANGWB_ABS' --dump-attrs '$AOT_TMP_DIR/s14_purity/rules.mlite' 2>&1 | grep '^purity __wb_deffn' | sed 's/^purity __wb_deffn_\([a-z]*\)_[0-9]*/\1/' | sort -u"
# Step 14 M1: building syntax.
# B3: helpers see each other (mutual recursion), and a value the functions
# declared before it.
expect_eval "s14_helpers_mutually_recursive" \
  'for_syntax ev => fn(n) => if n == 0 then 1 else od(n - 1); for_syntax od => fn(n) => if n == 0 then 0 else ev(n - 1); macro p4 => syntax_int64(ev(4) * 10 + od(3)); p4()' \
  "11"
expect_eval "s14_helper_value_calls_function" \
  'for_syntax f => fn(n) => n * 2; for_syntax k => f(21); macro m => syntax_int64(k); m()' \
  "42"
# FO-17: syntax_identifier_kind names a constructor.
expect_eval "fo17_identifier_kind_constructor" \
  'type Option = None | Some(val); macro k => syntax_parse("expr", string_concat(string_concat("\"", syntax_identifier_kind(syntax_argument(syntax_form(), 0))), "\"")); def f = fn(x) => x; string_concat(string_concat(k(Some), k(None)), k(f))' \
  "\"constructorconstructorbound\""
# FO-5: `&&` and `||` (below `==`, evaluating the right operand only when
# the left doesn't decide), `fn()` with no parameters, and `is_empty`, a
# bool `is_nil`, in programs and in compile-time code.
expect_eval "fo5_and_or_precedence" 'if 1 == 2 || 2 == 2 && 3 == 4 then 1 else 0' "0"
expect_eval "fo5_and_or_short_circuit" \
  'let t = fn() => { println("ran"); true } in if false && t() then 1 else 2' "2"
expect_eval "fo5_or_short_circuit" 'let t = fn() => { println("ran"); true } in if true || t() then 7 else 0' "7"
expect_eval "fo5_and_evaluates_right" 'let t = fn() => { println("ran"); true } in if true && t() then 7 else 0' "$(printf 'ran\n7')"
expect_error "fo5_and_operand_must_be_bool" 'if 1 && true then 1 else 0' \
  "left operand of '&&' must be bool, got int64"
expect_eval "fo5_zero_param_fn" 'let n = 5 in let g = fn() => n * 2 in g() + g()' "20"
expect_eval "fo5_is_empty" 'let l = [4] in if is_empty([]) && is_empty(l) == false then head(l) else 0' "4"
expect_eval "fo5_compile_time" \
  'for_syntax k => fn() => 7; for_syntax len => fn(l) => if is_empty(l) then 0 else 1 + len(tail(l)); for_syntax ok => fn(a, b) => a > 0 && b > 0 || a == k(); macro m => syntax_int64(if ok(7, 0) && ok(1, 1) then len([1, 2, 3]) else 0); m()' \
  "3"
# One value that may be a capturing closure or a plain function (a lambda
# that captures nothing): the call compares the value with each plain
# function's address first, then reads a closure's function from its slot
# 0 (the backend once refused it: "a candidate's formals do not match").
mkdir -p "$AOT_TMP_DIR/clomix"
cat > "$AOT_TMP_DIR/clomix/m.ml" <<'ML'
{
  def pick = fn(c, n) => if c == 1 then fn(y) => y + n else fn(y) => y + 1;
  def go = fn(c) => { let g = pick(c, 5) in g(10) };
  println(go(1));
  println(go(0));
  0
}
ML
got="$("$LANGWB" "$AOT_TMP_DIR/clomix/m.ml" 2>&1)" || true
if [[ "$got" == "$(printf '15\n11\n0')" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [closure_or_plain_function_call]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
if "$LANGWB" build "$AOT_TMP_DIR/clomix/m.ml" -o "$AOT_TMP_DIR/clomix/m" >/dev/null 2>&1 &&
   [[ "$("$AOT_TMP_DIR/clomix/m" 2>&1)" == "$(printf '15\n11\n0')" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [closure_or_plain_function_call_aot]: got '$("$AOT_TMP_DIR/clomix/m" 2>&1)'" >&2; FAIL=$((FAIL + 1)); fi
# `closure_is(v, id)` (FO-40): is `v` a function, or a closure of one,
# written at node `id` (`analysis_function_id`)? IFA narrows `v` on it, so
# each branch reads its own closure's captures (`mul`'s capture 1 does not
# exist in `add`'s closure); it compares a plain function's address, a
# closure's slot 0, or is known from the type alone. JIT and AOT.
cat > "$AOT_TMP_DIR/clomix/narrow.ml" <<'ML'
analysis_macro describe_as =>
  let g = syntax_argument(syntax_form(), 0) in
  let id = analysis_function_id(syntax_argument(syntax_form(), 1)) in
  if id == 0 then syntax_int64(0)
  else syntax_template("expr",
    "if closure_is($1, $2) then closure_capture($1, 0) * 100 + $1(1) else closure_capture($1, 1) * 100 + $1(1)",
    g, syntax_int64(id));
{
  def add = fn(n) => fn(y) => y + n;
  def mul = fn(n, m) => fn(y) => y * n * m;
  def pick = fn(c) => if c == 1 then add(5) else mul(2, 3);
  def describe = fn(g) => describe_as(g, add(0)) + g(0) * 0;
  println(describe(pick(1)));
  println(describe(pick(0)));
  0
}
ML
cat > "$AOT_TMP_DIR/clomix/mixed.ml" <<'ML'
analysis_macro is_add =>
  let id = analysis_function_id(syntax_argument(syntax_form(), 1)) in
  if id == 0 then syntax_int64(0)
  else syntax_template("expr", "if closure_is($1, $2) then 1 else 2", syntax_argument(syntax_form(), 0), syntax_int64(id));
{
  def add = fn(n) => fn(y) => y + n;
  def pick = fn(c, n) => if c == 1 then add(n) else fn(y) => y + 1;
  def which = fn(g) => is_add(g, add(0)) * 10 + g(1);
  println(which(pick(1, 5)));
  println(which(pick(0, 5)));
  println(which(add(7)));
  0
}
ML
# A closure that nothing calls (`add(0)` here, an argument the macro only
# reads) is still seen by the queries: IFA removes it from the program
# (remove_unused_closures), but keeps it for them (`unused_closures`).
sed 's|  def describe = fn(g) => describe_as(g, add(0)) + g(0) \* 0;|  def describe = fn(g) => describe_as(g, add(0));|' \
  "$AOT_TMP_DIR/clomix/narrow.ml" > "$AOT_TMP_DIR/clomix/whole.ml"
cat > "$AOT_TMP_DIR/clomix/uncalled.ml" <<'ML'
analysis_macro probe =>
  let e = syntax_argument(syntax_form(), 0) in
  syntax_int64((if string_equal(analysis_type_name(e, 0), "closure") then 100 else 0) +
               (if string_length(analysis_closure_type_name(e)) > 0 then 10 else 0) +
               (if analysis_function_id(e) != 0 then 1 else 0));
{
  def add = fn(n) => fn(y) => y + n;
  def d = fn(g) => probe(add(g));
  println(d(1));
  0
}
ML
for t in "narrow:506 306 0" "mixed:16 22 18 0" "whole:506 306 0" "uncalled:111 0"; do
  f="${t%%:*}"; want="$(printf '%s\n' ${t#*:})"
  got="$("$LANGWB" "$AOT_TMP_DIR/clomix/$f.ml" 2>&1)" || true
  if [[ "$got" == "$want" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [closure_is_$f]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
  if "$LANGWB" build "$AOT_TMP_DIR/clomix/$f.ml" -o "$AOT_TMP_DIR/clomix/$f" >/dev/null 2>&1 &&
     [[ "$("$AOT_TMP_DIR/clomix/$f" 2>&1)" == "$want" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [closure_is_${f}_aot]" >&2; FAIL=$((FAIL + 1)); fi
done
# Checks see what analysis macros write: the program's `twice` writes
# `half(0)`, which `check call half` reports (it ran on the syntax stage's
# output only). A check isn't run again on code it saw (`half(4)`, spliced
# by `twice` twice: one warning), and a language's checks don't check its
# own macros' output (Own's checker on Own's glue: the Own tests).
mkdir -p "$AOT_TMP_DIR/stage_checks"
cat > "$AOT_TMP_DIR/stage_checks/written.ml" <<'ML'
check call half =>
  let d = syntax_argument(syntax_form(), 0) in
  if analysis_is_constant_int64(d) then (if analysis_constant_int64(d) == 0 then syntax_error(d, "half of zero") else 0) else 0;
def half = fn(x) => x / 2;
analysis_macro twice => syntax_template("expr", "half($1) + half(0)", syntax_argument(syntax_form(), 0));
{
  println(twice(4));
  0
}
ML
cat > "$AOT_TMP_DIR/stage_checks/spliced.ml" <<'ML'
check call half =>
  let d = syntax_argument(syntax_form(), 0) in
  if analysis_is_constant_int64(d) then
    (if analysis_constant_int64(d) == 0 then syntax_error(d, "half of zero")
     else { syntax_warning(d, "half of a constant"); 0 })
  else 0;
def half = fn(x) => x / 2;
analysis_macro twice => syntax_template("expr", "$1 + $1", syntax_argument(syntax_form(), 0));
{
  println(twice(half(4)));
  0
}
ML
got="$("$LANGWB" "$AOT_TMP_DIR/stage_checks/written.ml" 2>&1)" || true
if [[ "$got" == *"7:10: error: half of zero"*"in expansion of 'twice'"* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [analysis_stage_output_checked]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
got="$("$LANGWB" "$AOT_TMP_DIR/stage_checks/spliced.ml" 2>&1)" || true
if [[ "$got" == "$(printf '%s\n4\n0' "$AOT_TMP_DIR/stage_checks/spliced.ml:10:21: warning: half of a constant")" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [analysis_stage_output_checked_once]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi

# A language's checks re-check what any macro but the language's own wrote:
# a program's `analysis_form_macro` (named by its form, `zz`, in provenance;
# the program-macro rule missed it) is checked, the language's `twice` is not.
cat > "$AOT_TMP_DIR/stage_checks/l.lang" <<'ML'
check call half =>
  let d = syntax_argument(syntax_form(), 0) in
  if analysis_is_constant_int64(d) then (if analysis_constant_int64(d) == 0 then syntax_error(d, "half of zero") else 0) else 0;
analysis_macro twice =>
  let a = syntax_argument(syntax_form(), 0) in
  syntax_template("expr", "$2($1) + $2(0)", a, syntax_identifier_like(a, "half"));
ML
printf '#lang %s/stage_checks/l.lang\ngrammar expr += zz_e;\ngrammar zz_e : '"'"'zz'"'"' expr core(paren, inner=1);\ndef half = fn(x) => x / 2;\nanalysis_form_macro zz_e => syntax_template("expr", "half(0) + $1", syntax_child(syntax_form(), 1));\nzz 4\n' \
  "$AOT_TMP_DIR" > "$AOT_TMP_DIR/stage_checks/prog_form.ml"
printf '#lang %s/stage_checks/l.lang\ndef half = fn(x) => x / 2;\ntwice(4)\n' "$AOT_TMP_DIR" > "$AOT_TMP_DIR/stage_checks/lang_macro.ml"
got="$("$LANGWB" "$AOT_TMP_DIR/stage_checks/prog_form.ml" 2>&1)" || true
if [[ "$got" == *"prog_form.ml:6:0: error: half of zero"*"in expansion of 'zz'"* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [lang_check_sees_program_form_macro_output]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
got="$("$LANGWB" "$AOT_TMP_DIR/stage_checks/lang_macro.ml" 2>&1)" || true
if [[ "$got" == "2" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [lang_check_skips_lang_macro_output]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi

# Integer division by zero stops the program with a message at the
# division's line (it was LLVM's undefined `sdiv x, 0`: garbage, or a crash
# when an `if` tested it), also inside a function the analysis inlined;
# INT64_MIN / -1 wraps; float division is IEEE's.
expect_error "div_zero_constant" 'if 1 / 0 == 3 then 1 else 2' "<input>:1: error: integer division by zero"
expect_error "div_zero_runtime" 'let z = runtime_val(0) in 7 / z' "<input>:1: error: integer division by zero"
expect_eval "div_neg1_wraps" 'let m = runtime_val(0 - 9223372036854775807 - 1) in m / runtime_val(0 - 1)' "-9223372036854775808"
# int64 wraps, so LLVM may not be told it can't (`nsw`, `fint_wraps`): it
# would fold each second test here to true. Run directly and built.
mkdir -p "$AOT_TMP_DIR/wraps"
cat > "$AOT_TMP_DIR/wraps/w.ml" <<'ML'
def add = fn(x) => if x + 1 > x then 1 else 0;
def sub = fn(x) => if x - 1 < x then 1 else 0;
def mul = fn(x) => if x * 2 / 2 == x then 1 else 0;
def neg = fn(x) => if x < 0 then (if 0 - x > 0 then 1 else 0) else 1;
println(add(runtime_val(5)));
println(add(runtime_val(9223372036854775807)));
println(sub(runtime_val(5)));
println(sub(runtime_val(0 - 9223372036854775807 - 1)));
println(mul(runtime_val(5)));
println(mul(runtime_val(9223372036854775807)));
println(neg(runtime_val(0 - 5)));
println(neg(runtime_val(0 - 9223372036854775807 - 1)))
ML
got="$("$LANGWB" "$AOT_TMP_DIR/wraps/w.ml" 2>&1 | tr '\n' ' ')" || true
if [[ "$got" == "1 0 1 0 1 0 1 0 0 " ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [int_wraps]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
rm -f "$AOT_TMP_DIR/wraps/w"
"$LANGWB" build "$AOT_TMP_DIR/wraps/w.ml" -o "$AOT_TMP_DIR/wraps/w" >/dev/null 2>&1 || true
got="$("$AOT_TMP_DIR/wraps/w" 2>&1 | tr '\n' ' ')" || true
if [[ "$got" == "1 0 1 0 1 0 1 0 0 " ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [int_wraps_aot]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
expect_eval "div_float_by_zero" '1.0 / 0.0' "inf"
mkdir -p "$AOT_TMP_DIR/divzero"
printf 'def g = fn(a, b) =>\n  a / b;\nprintln(g(8, runtime_val(2)));\nprintln(g(1, runtime_val(0)))\n' > "$AOT_TMP_DIR/divzero/d.ml"
printf '#lang mlite\nfun f(a, b) = a %% b;\nprintln(f(0 - 7, 3));\nprintln(f(7, 0 - 1));\nval r = { z: 1 };\nr.z := r.z - 1;\nprintln(f(7, r.z));\n' > "$AOT_TMP_DIR/divzero/m.mlite"
got="$("$LANGWB" "$AOT_TMP_DIR/divzero/d.ml" 2>&1 | head -2)" || true
if [[ "$got" == "$(printf '4\n%s' "$AOT_TMP_DIR/divzero/d.ml:2: error: integer division by zero")" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [div_zero_in_inlined_function]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
got="$("$LANGWB" "$AOT_TMP_DIR/divzero/m.mlite" 2>&1 | head -3)" || true
if [[ "$got" == "$(printf '2\n0\n%s' "$AOT_TMP_DIR/divzero/m.mlite:2: error: integer division by zero")" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [mod_zero_mlite]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
rm -f "$AOT_TMP_DIR/divzero/d"
rc=0
if "$LANGWB" build "$AOT_TMP_DIR/divzero/d.ml" -o "$AOT_TMP_DIR/divzero/d" >/dev/null 2>&1; then
  got="$("$AOT_TMP_DIR/divzero/d" 2>&1)" || rc=$?
  if [[ "$rc" == 1 && "$got" == "$(printf '4\n%s' "$AOT_TMP_DIR/divzero/d.ml:2: error: integer division by zero")" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [div_zero_aot]: rc=$rc got '$got'" >&2; FAIL=$((FAIL + 1)); fi
else echo "FAIL [div_zero_aot]: build failed" >&2; FAIL=$((FAIL + 1)); fi
# FO-27: a name a `let` bound, used after the `;` that ends its body.
expect_error "fo27_let_body_ends_at_semicolon" '{ let x = 1 in x; x + 1 }' \
  "1:6: note: 'x' is bound here, but a 'let ... in' body ends at the first ';'"
# FO-15: a macro that writes a call to itself: the nested expansion's
# unhygienic names are the user's at the first call (here a `let`'s), not
# the macro's, at the syntax stage and the analysis stage (a `.lang`).
expect_eval "fo15_nested_unhygienic" \
  'for_syntax cat3 => fn(a, b, c) => string_concat(string_concat(a, b), c); macro uw => let n = syntax_argument(syntax_form(), 0) in let e = syntax_argument(syntax_form(), 1) in if string_equal(syntax_text(n), "0") then syntax_template("expr", "$1($2)", syntax_unhygienic_identifier("userf"), e) else syntax_replace(syntax_parse("expr", cat3("uw(", int64_to_string(string_to_int64(syntax_text(n)) - 1), ", __e__)")), "__e__", e); let userf = fn(x) => x * 10 in uw(2, 4)' \
  "40"
mkdir -p "$AOT_TMP_DIR/fo15"
cat > "$AOT_TMP_DIR/fo15/nest.lang" <<'LANG'
for_syntax cat3 => fn(a, b, c) => string_concat(string_concat(a, b), c);
for_syntax down => fn(n) => int64_to_string(string_to_int64(syntax_text(n)) - 1);
macro uw =>
  let n = syntax_argument(syntax_form(), 0) in
  let e = syntax_argument(syntax_form(), 1) in
  if string_equal(syntax_text(n), "0") then syntax_template("expr", "$1($2)", syntax_unhygienic_identifier("userf"), e)
  else syntax_replace(syntax_parse("expr", cat3("uw(", down(n), ", __e__)")), "__e__", e);
analysis_macro auw =>
  let n = syntax_argument(syntax_form(), 0) in
  let e = syntax_argument(syntax_form(), 1) in
  if string_equal(syntax_text(n), "0") then syntax_template("expr", "$1($2)", syntax_unhygienic_identifier("userf"), e)
  else syntax_replace(syntax_parse("expr", cat3("auw(", down(n), ", __e__)")), "__e__", e);
LANG
printf '#lang nest\nlet userf = fn(x) => x * 10 in\nprintln(uw(0, 1) + uw(3, 2) + auw(0, 3) + auw(3, 4));\n' > "$AOT_TMP_DIR/fo15/t.nest"
got="$(cd "$AOT_TMP_DIR/fo15" && LANGWB_LANG_PATH="$AOT_TMP_DIR/fo15" "$LANGWB_ABS" t.nest 2>&1 | head -1)" || true
if [[ "$got" == "100" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [fo15_nested_unhygienic_lang]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# FO-42: a macro's helpers are gathered at its first use, so one declared
# below it counts; a helper redefined after a macro is not that macro's.
expect_eval "fo42_macro_uses_later_helper" \
  'macro bump => wrap_add1(syntax_argument(syntax_form(), 0)); for_syntax wrap_add1 => fn(h) => syntax_template("expr", "($1) + 1", h); bump(41)' \
  "42"
expect_eval "fo42_redefined_helper_after_macro" \
  'for_syntax w => fn(h) => syntax_template("expr", "($1) + 1", h); macro bump => w(syntax_argument(syntax_form(), 0)); for_syntax w => fn(h) => syntax_template("expr", "($1) + 100", h); macro bump2 => w(syntax_argument(syntax_form(), 0)); bump(1) * 1000 + bump2(1)' \
  "2101"
# B1: one template, several holes, each used any number of times.
expect_eval "s14_syntax_template" \
  'macro twice => syntax_template("expr", "($1) + ($1) * $2", syntax_argument(syntax_form(), 0), syntax_argument(syntax_form(), 1)); twice(3, 4)' \
  "15"
expect_error "s14_syntax_template_missing_value" \
  'macro bad => syntax_template("expr", "$1 + $3", syntax_form(), syntax_form()); bad()' \
  "syntax_template's text uses \$3, but only 2 values are given"
expect_error "s14_syntax_template_unused_value" \
  'macro bad => syntax_template("expr", "$1", syntax_form(), syntax_form()); bad()' \
  "syntax_template's text does not use \$2"
expect_error "s14_syntax_template_text_not_literal" \
  'macro bad => syntax_template("expr", syntax_text(syntax_form()), syntax_form()); bad()' \
  "syntax_template's template text must be a string literal"
# B2: children as a list; by production, not into a match (the nested
# block's statements are its own).
expect_eval "s14_syntax_children" \
  'for_syntax len => fn(l) => if is_nil(l) == 1 then 0 else 1 + len(tail(l)); macro kids => syntax_int64(len(syntax_children(syntax_argument(syntax_form(), 0)))); kids(1 + 2)' \
  "3"
expect_eval "s14_syntax_children_named" \
  'macro stmts => syntax_int64(list_len(syntax_children_named(syntax_argument(syntax_form(), 0), "stmt"))); stmts({ 1; 2; { 3; 4 } })' \
  "3"
expect_eval "for_syntax_paren_recursive_capturing_helper" \
  'for_syntax step => 7; for_syntax mul_step => (fn(n) => if n == 0 then 0 else step + mul_step(n - 1)); macro six_steps => syntax_int64(mul_step(6)); six_steps()' \
  "42"

# Macro-lowered operators in their own non-terminal (FL-2). The `|>`, `**` and
# prefix `-` stand-ins lower to subtraction so the grouping is observable:
# left-assoc `10 |> 3 |> 1` = 6, right-assoc = 8.
op_prio_grammar_head='grammar {
  expr := expr '"'"'+'"'"' expr left(6) core(binop, lhs=0, op=1, rhs=2)
        | expr '"'"'-'"'"' expr left(6) core(binop, lhs=0, op=1, rhs=2)
        | expr '"'"'*'"'"' expr left(7) core(binop, lhs=0, op=1, rhs=2)
        | '"'"'('"'"' expr '"'"')'"'"' core(paren, inner=1)
        | "[0-9]+" core(datum)
        | "[a-zA-Z_][a-zA-Z0-9_]*" core(ident);'
op_prio_grammar_macros='syntax_rule form pipe_e($a:expr, _, $b:expr) => "($a - $b)";
syntax_rule form neg_e(_, $e:expr) => "(0 - $e)";
syntax_rule form pow_e($a:expr, _, $b:expr) => "($a - $b)";'
cat > "$AOT_TMP_DIR/rev3/op_prio.lang" <<LANGEOF
$op_prio_grammar_head
  expr += pipe_e core(passthrough) | neg_e core(passthrough) | pow_e core(passthrough);
  pipe_e : expr pipe_op expr;   pipe_op : '|>' op_left(1);
  neg_e  : neg_op expr;         neg_op  : '-'  unary_op_right(8);
  pow_e  : expr pow_op expr;    pow_op  : '**' op_right(9);
};
$op_prio_grammar_macros
LANGEOF
cat > "$AOT_TMP_DIR/rev3/rule_prio.lang" <<LANGEOF
$op_prio_grammar_head
  expr += pipe_e left(1) core(passthrough);
  pipe_e : expr '|>' expr left(1);
};
$op_prio_grammar_macros
LANGEOF
op_prio_case() {
  expect_stdout "op_priority_subproduction_$1" \
    "$(printf '#lang %s/rev3/op_prio.lang\n%s' "$AOT_TMP_DIR" "$2")" "$3"
}
op_prio_case pipe_left_assoc '10 |> 3 |> 1' "6"
op_prio_case pow_right_assoc '10 ** 3 ** 1' "8"
op_prio_case neg_tighter_than_binary '- 10 - 3' "-13"
op_prio_case pow_tighter_than_neg '- 5 ** 3' "-2"
op_prio_case pow_neg_rhs '2 ** - 3' "5"
op_prio_case pipe_loosest '20 |> 2 * 3' "14"
op_prio_case pow_tighter_than_mul '2 * 10 ** 3' "14"
op_prio_case binary_minus_unaffected '1 - - 2' "3"
# Records the DParser behavior FL-2 works around: rule-level `$left` on a
# sub-production whose ends are not its own LHS is not treated as binary, so
# `|>` groups to the right. If this starts returning 6, revisit FL-2.
expect_stdout "op_priority_subproduction_rule_level_left_is_right_assoc" \
  "$(printf '#lang %s/rev3/rule_prio.lang\n10 |> 3 |> 1' "$AOT_TMP_DIR")" "8"
# Also recorded: mixing rule-level `left(7)` on `*` with a lower-priority
# operator production to its right groups wrongly (`2 * (10 |> 3)` = 14, not
# 17). With every binary operator as an operator-priority production, all
# combinations group correctly.
expect_stdout "op_priority_mixed_rule_level_lhs_groups_wrongly" \
  "$(printf '#lang %s/rev3/op_prio.lang\n2 * 10 |> 3' "$AOT_TMP_DIR")" "14"
# Step 12 M3 (FL-2): both shapes above are reported as warnings at the rule;
# the uniform operator-priority form below is not.
fl20_check "fl2_warns_rule_level_left_without_effect" \
  "rule_prio.lang:9:11: warning: rule-level 'left(1)' on 'pipe_e : expr '|>' expr' has no effect: neither end of the rule is 'pipe_e'; give the operator its own production with an operator priority (e.g. 'pipe_e : expr pipe_e_op expr; pipe_e_op : ... op_left(N)')" \
  bash -c "printf '#lang %s/rev3/rule_prio.lang\n1' '$AOT_TMP_DIR' > '$AOT_TMP_DIR/rev3/use_rule_prio.ml'; '$LANGWB_ABS' '$AOT_TMP_DIR/rev3/use_rule_prio.ml' 2>&1 >/dev/null | grep warning | sed 's|^.*/||'"
fl20_check "fl2_warns_mixed_rule_level_and_operator_priority" "1" \
  bash -c "printf '#lang %s/rev3/op_prio.lang\n1' '$AOT_TMP_DIR' > '$AOT_TMP_DIR/rev3/use_op_prio.ml'; '$LANGWB_ABS' '$AOT_TMP_DIR/rev3/use_op_prio.ml' 2>&1 >/dev/null | grep -c \"op_prio.lang:9:42: warning: operator production 'pipe_op' (.op_left(1).) is used between 'expr' operands, but 'expr' also has rule-level\""
cat > "$AOT_TMP_DIR/rev3/op_prio_uniform.lang" <<LANGEOF
grammar {
  expr := expr add_op expr core(binop, lhs=0, op=1, rhs=2)
        | expr mul_op expr core(binop, lhs=0, op=1, rhs=2)
        | '(' expr ')' core(paren, inner=1)
        | "[0-9]+" core(datum)
        | "[a-zA-Z_][a-zA-Z0-9_]*" core(ident);
  add_op : '+' op_left(6) | '-' op_left(6);
  mul_op : '*' op_left(7);
  expr += pipe_e core(passthrough) | neg_e core(passthrough) | pow_e core(passthrough);
  pipe_e : expr pipe_op expr;   pipe_op : '|>' op_left(1);
  neg_e  : neg_op expr;         neg_op  : '-'  unary_op_right(8);
  pow_e  : expr pow_op expr;    pow_op  : '**' op_right(9);
};
$op_prio_grammar_macros
LANGEOF
op_prio_uniform_case() {
  expect_eval "op_priority_uniform_$1" \
    "$(printf '#lang %s/rev3/op_prio_uniform.lang\n%s' "$AOT_TMP_DIR" "$2")" "$3"
}
op_prio_uniform_case mul_then_pipe '2 * 10 |> 3' "17"
op_prio_uniform_case pipe_then_mul '20 |> 2 * 3' "14"
op_prio_uniform_case mul_then_pow '2 * 10 ** 3' "14"
op_prio_uniform_case pow_then_mul '10 ** 3 * 2' "14"
op_prio_uniform_case sub_left_assoc '10 - 3 - 2' "5"
op_prio_uniform_case pipe_left_assoc '10 |> 3 |> 1' "6"
op_prio_uniform_case pow_right_assoc '10 ** 3 ** 1' "8"
op_prio_uniform_case neg_then_sub '- 10 - 3' "-13"
op_prio_uniform_case neg_then_pow '- 5 ** 3' "-2"
op_prio_uniform_case pow_neg_rhs '2 ** - 3' "5"
op_prio_uniform_case sub_neg '1 - - 2' "3"
op_prio_uniform_case add_then_mul '2 + 3 * 4' "14"
op_prio_uniform_case mul_then_add '2 * 3 + 4' "10"

# A module whose own `#lang` header names the importer's language starts from
# the pre-`#lang` base workbench; reloading the language on top of the
# importer's (which already declares `add_op`) used to fail with "production
# 'add_op' already exists" (FL-12). A header-less module is in the base
# language whoever imports it (Step 12.5 M3), so the importer's `|>` is a
# syntax error there.
printf '#lang %s/rev3/op_prio_uniform.lang\ndef k = 10 |> 3;\nexport k;\n' "$AOT_TMP_DIR" \
  > "$AOT_TMP_DIR/rev3/same_lang_mod.ml"
printf 'def j = 2 * 10 |> 3;\nexport j;\n' > "$AOT_TMP_DIR/rev3/inherit_lang_mod.ml"
expect_eval "import_module_with_same_lang_header" \
  "$(printf '#lang %s/rev3/op_prio_uniform.lang\nimport "%s/rev3/same_lang_mod.ml";\nk |> 1' "$AOT_TMP_DIR" "$AOT_TMP_DIR")" \
  "6"
expect_error "import_module_without_lang_header_uses_base_lang" \
  "$(printf '#lang %s/rev3/op_prio_uniform.lang\nimport "%s/rev3/inherit_lang_mod.ml";\nj' "$AOT_TMP_DIR" "$AOT_TMP_DIR")" \
  "inherit_lang_mod.ml:1:15: error: syntax error"
expect_eval "import_module_with_lang_header_from_default_lang" \
  "import \"$AOT_TMP_DIR/rev3/same_lang_mod.ml\"; k + 1" \
  "8"
# The same when `#lang` was loaded into a root workbench in place (`--repl`,
# embedders): it snapshots its pre-`#lang` state first. A module that imports
# another `#lang` module starts from that snapshot too. A REPL line starting
# with `import` is evaluated as a program (review 2026-11-26 §2.2).
printf '#lang %s/rev3/op_prio_uniform.lang\nimport "same_lang_mod.ml";\ndef k2 = k |> 2;\nexport k2;\n' "$AOT_TMP_DIR" \
  > "$AOT_TMP_DIR/rev3/same_lang_mod2.ml"
repl_lang_import=$(printf '#lang %s/rev3/op_prio_uniform.lang\ndef z = 0; import "%s/rev3/same_lang_mod.ml"; k |> 1 |> z\nimport "%s/rev3/same_lang_mod2.ml"; k2\n:q\n' \
  "$AOT_TMP_DIR" "$AOT_TMP_DIR" "$AOT_TMP_DIR" | "$LANGWB" --repl 2>&1)
if grep -q '^langwb> => 6$' <<<"$repl_lang_import" && grep -q '^langwb> => 5$' <<<"$repl_lang_import"; then
  PASS=$((PASS + 1))
else
  echo "FAIL [repl_lang_then_import_same_lang_module]: got '$repl_lang_import'" >&2
  FAIL=$((FAIL + 1))
fi
expect_eval "import_lang_module_importing_lang_module" \
  "$(printf '#lang %s/rev3/op_prio_uniform.lang\nimport "%s/rev3/same_lang_mod2.ml";\nk2' "$AOT_TMP_DIR" "$AOT_TMP_DIR")" \
  "5"

# FL-3: a malformed top-level form reports a syntax error where the form
# breaks (parsed as `stmts`), not "expected ';'" after a shorter `stmt`/`expr`
# prefix or at a leading keyword parsed as an identifier.
expect_error "top_level_error_inside_def_rhs" 'def x = 1 +; x' "1:11: error: syntax error"
expect_error "top_level_error_unclosed_paren_in_def" 'def x = 1; def y = (2; x' "1:21: error: syntax error"
expect_error "top_level_error_two_exprs_after_def" 'def x = 1; x x' "1:13: error: syntax error"
expect_error "top_level_error_missing_semicolon_no_semi_program" 'def x = 1 x' "1:10: error: syntax error"
expect_error "top_level_error_missing_semicolon_newline" "$(printf 'def x = 1\n x')" "2:1: error: syntax error"
expect_error "top_level_error_program_without_final_expr" 'def x = 1' \
  "1:0: error: expected an expression (a program must end with one)"
mkdir -p "$AOT_TMP_DIR/fl3"
printf 'export y;\ndef y = 2 +;\n' > "$AOT_TMP_DIR/fl3/bad_mod.ml"
expect_error "top_level_error_in_imported_module" \
  "import \"$AOT_TMP_DIR/fl3/bad_mod.ml\"; y" "fl3/bad_mod.ml:2:11: error: syntax error"
# Step 12 M2 (B5): diagnostics in a program read from a file name the file
# (`<input>` is only for `-e`, the REPL, and embedder strings).
printf 'def a = 1;\na + nope\n' > "$AOT_TMP_DIR/fl3/main_err.ml"
fl20_check "diag_main_file_named" "main_err.ml:2:4: error: unbound identifier 'nope'" \
  bash -c "'$LANGWB_ABS' '$AOT_TMP_DIR/fl3/main_err.ml' 2>&1 | head -1 | sed 's|^.*/||'"
expect_error "diag_eval_string_is_input" 'def a = 1;
a + nope' "<input>:2:4: error: unbound identifier 'nope'"

# FL-6: `syntax_text(h)` returns a node's source text as a string, so Phase-1
# code can build templates that name an identifier (e.g. as a string literal).
expect_eval "stx_text_ident_to_string_literal" \
  'macro name_of => syntax_parse("expr", string_concat(string_concat("\"", syntax_text(syntax_argument(syntax_form(), 0))), "\"")); name_of(hello)' \
  '"hello"'
expect_eval "stx_text_joins_terminals" \
  'macro t => syntax_int64(string_length(syntax_text(syntax_argument(syntax_form(), 0)))); t(foo + 12)' "8"
expect_eval "stx_text_string_literal_keeps_quotes" \
  'macro t => syntax_int64(string_length(syntax_text(syntax_argument(syntax_form(), 0)))); t("ab")' "4"

# FL-7: `syntax_copy_location(dst, src)` lets a guest macro point a template node at
# user syntax, so ADT pattern errors from `variant_matches` report the user's
# location; a non-ADT scrutinee is reported at the call site of any macro
# lowering to `variant_matches` (not only the built-in `match`).
expect_error "stx_copy_loc_variant_error_at_user_node" 'type Option = None | Some(v);
macro isv => let c = syntax_form() in let t = syntax_parse("expr", "variant_matches(__x__, \"Sme\", 0)") in let u = syntax_copy_location(t, syntax_argument(c, 1)) in syntax_replace(t, "__x__", syntax_argument(c, 0));
if isv(Some(1),
   zz) then 1 else 0' "<input>:4:3: error: unknown constructor 'Sme' in pattern"
expect_error "guest_macro_non_adt_scrutinee_at_call_site" 'type Option = None | Some(v);
macro isv => let c = syntax_form() in syntax_replace(syntax_parse("expr", "variant_matches(__x__, \"None\", 0)"), "__x__", syntax_argument(c, 0));
def q = 1;
if isv(5,
   zz) then 1 else 0' "<input>:4:3: error: value matched by 'isv' must be Option, got int64"

# FL-9: a `syntax_rule` template ends where the guest grammar's expression
# ends (followed by `;`), so keyword-delimited blocks may contain `;`.
expect_eval "syntax_rule_template_with_keyword_block_semicolons" \
  "grammar expr += 'blk' stmts 'end' core(seq, inner=1); syntax_rule twice(\$x:expr) => blk def t = \$x; t + t end; twice(21)" \
  "42"
expect_error "syntax_rule_template_error_location_unchanged" \
  'syntax_rule bad($x:expr) => ($x + ); 1' "1:34: error: syntax error"
# Step 11 — MLite (`examples/langs/mlite.lang`), M0: replaced `expr`/`stmt`
# grammar with `val` / `fun` / `fn` / `let ... in ... end` / `if` / calls.
mlite_case() {
  expect_eval "mlite_m0_$1" "$(printf '#lang mlite\n%s' "$2")" "$3"
}
mlite_case fact 'fun fact(n) = if n == 0 then 1 else n * fact(n - 1);
fact(10)' "3628800"
mlite_case zero_arg_fun 'fun main() = 42;
main()' "42"
mlite_case zero_arg_fn '(fn () => 7)()' "7"
mlite_case val_and_multi_arg_fun 'val y = 5; fun add(a, b) = a + b; add(y, 2) * 3' "21"
mlite_case let_val 'let val x = 3 in x * x end' "9"
mlite_case let_val_in_binop 'fun f(x) = let val y = x in y end + 1; f(1)' "2"
mlite_case let_fun_recursive 'let fun f(n) = if n < 1 then 0 else n + f(n - 1) in f(4) end' "10"
mlite_case fn_value 'val f = fn (a, b) => a - b; f(10, 3) - 1 - 1' "5"
mlite_case if_else_extends_right 'if 1 < 2 then 10 else 20 + 5' "10"
mlite_case top_level_mutual_recursion 'fun is_even(n) = if n == 0 then 1 else is_odd(n - 1);
fun is_odd(n) = if n == 0 then 0 else is_even(n - 1);
is_even(10) + is_odd(7)' "2"
mlite_case comments_and_trailing_semicolon '# comment
fun sq(x) =
  x * x;   # trailing
val k = sq(3);
k + 1;' "10"
mlite_case println 'fun f() = println("hi"); f()' "$(printf 'hi\n0')"
expect_error "mlite_m0_rejects_minilang_let" "$(printf '#lang mlite\nlet x = 1 in x')" "2:4: error: syntax error"
expect_error "mlite_m0_rejects_minilang_block" \
  "$(printf '#lang mlite\nfun f(x) = { def y = 1; y }; f(1)')" "2:17: error: syntax error"
expect_error "mlite_m0_missing_semicolon" "$(printf '#lang mlite\nfun f(x) = x\nf(1)')" "3:0: error: syntax error"
expect_error "mlite_m0_arity" "$(printf '#lang mlite\nfun f(x) = x + 1;\nf(1, 2)')" \
  "wrong number of arguments to 'f': expected 1, got 2"
# Phase-1 declarations after `expr := ...` are written in MLite (F1).
mkdir -p "$AOT_TMP_DIR/mlite"
cat > "$AOT_TMP_DIR/mlite/m0_phase1.lang" <<'LANGEOF'
#lang mlite
for_syntax fact_stx => fn (n) => if n == 0 then 1 else n * fact_stx(n - 1);
macro fact5 => syntax_int64(fact_stx(5));
macro twice => let val c = syntax_form() in
  syntax_replace(syntax_parse("expr", "(__a__ + __a__)"), "__a__", syntax_argument(c, 0)) end;
provide inherited, fact5, twice;
LANGEOF
expect_eval "mlite_m0_phase1_in_mlite_syntax" \
  "$(printf '#lang %s/mlite/m0_phase1.lang\nfact5() + twice(1)' "$AOT_TMP_DIR")" "122"

# Step 11 — MLite M1: `case ... of ... end` (a guest `form_macro`) over ADTs.
mlite_opt='type Option = None | Some(v);
'
mlite_m1_case() {
  expect_eval "mlite_m1_$1" "$(printf '#lang mlite\n%s%s' "$mlite_opt" "$2")" "$3"
}
mlite_m1_error() {
  expect_error "mlite_m1_$1" "$(printf '#lang mlite\n%s%s' "$mlite_opt" "$2")" "$3"
}
mlite_m1_case int_and_wildcard 'case 2 of 1 => 10 | 2 => 20 | _ => 30 end' "20"
mlite_m1_case option 'fun get(o) = case o of None => 0 | Some(x) => x end;
get(Some(5)) + get(None)' "5"
mlite_m1_case nested_case_in_arm 'fun f(o) = case o of Some(x) => case x of 0 => 1 | n => n * 2 end | None => 0 end;
f(Some(0)) + f(Some(4)) + f(None)' "9"
mlite_m1_case wildcard_field 'case Some(1) of Some(_) => 7 | _ => 8 end' "7"
mlite_m1_case multi_field 'type P = Pair(a, b);
case Pair(3, 4) of Pair(x, y) => x * 10 + y end' "34"
mlite_m1_case scrutinee_hygiene 'val __m__ = 100; case Some(2) of Some(x) => x + __m__ | None => 0 end' "102"
mlite_m1_case scrutinee_evaluated_once 'fun f() = do_print(); fun do_print() = println("eval"); case Some(f()) of Some(_) => 1 | None => 0 end' "$(printf 'eval\n1')"
mlite_m1_error arity 'case Some(1) of Some(a, b) => a | None => 0 end' \
  "<input>:3:16: error: pattern 'Some(a, b)' has 2 field(s); constructor 'Some' has 1"
mlite_m1_error unknown_variant 'case Some(1) of Some(a) => a | Nne => 0 end' \
  "<input>:3:31: error: unknown constructor 'Nne' in pattern"
mlite_m1_error non_adt_scrutinee 'val q = 1;
case 5 of Some(a) => a | None => 0 end' \
  "<input>:4:0: error: value matched by 'case' must be Option, got int64"
mlite_m1_error non_exhaustive 'case Some(3) of None => 0 end' "no pattern matched the value"
mlite_m1_error missing_bar 'case 1 of
  1 => 2
  2 => 3
end' "5:2: error: syntax error"

# Step 11 — MLite M2: `var` / `:=` / `while` / `for` / `do` / records and the
# macro-lowered operators `|>`, `and`, `or`, `not`, unary `-`.
mlite_m2_pre='fun inc(x) = x + 1; fun dbl(x) = x * 2; fun add(a, b) = a + b; val r = { x: 3, f: inc };
'
mlite_m2_case() {
  expect_eval "mlite_m2_$1" "$(printf '#lang mlite\n%s%s' "$mlite_m2_pre" "$2")" "$3"
}
mlite_m2_case var_assign 'var x = 1; x := x + 41; x' "42"
mlite_m2_case while 'var i = 0; while i < 5 do i := i + 1 end; i' "5"
mlite_m2_case for_sum 'var s = 0; for i = 1 to 10 do s := s + i end; s' "55"
mlite_m2_case for_nested 'var t = 0; for i = 1 to 3 do for j = 1 to i do t := t + j end end; t' "10"
mlite_m2_case for_hygiene_hi 'val hi = 3; var s = 0; for i = 1 to hi do s := s + hi end; s' "9"
mlite_m2_case for_hi_evaluated_once 'var n = 3; var s = 0; for i = 1 to n do n := n + 1; s := s + 1 end; s' "3"
# The bounds are evaluated left to right in the enclosing scope, before the
# loop variable exists (review 2026-11-26 §2.1).
mlite_m2_case for_lo_sees_outer_var 'val i = 5; var s = 0; for i = i + 1 to 8 do s := s + i end; s' "21"
mlite_m2_case for_bounds_left_to_right \
  'var order = 0; fun step(k) = do order := order * 10 + k; k end; for i = step(1) to step(2) do 0 end; order' "12"
mlite_m2_case for_hygiene_lo 'val lo = 2; val hi = 4; var s = 0; for i = lo to hi do s := s + i * 10 end; s' "90"
mlite_m2_case do_block 'do val a = 2; println(a); a * 21 end' "$(printf '2\n42')"
mlite_m2_case closure_counter 'fun mk() = do var n = 0; fn () => do n := n + 1; n end end; val c = mk(); c(); c(); c()' "3"
mlite_m2_case record_field_set 'val q = { x: 1, y: 2 }; q.x := 10; q.x + q.y' "12"
mlite_m2_case nested_field_set 'val q = { a: { b: 1 } }; q.a.b := 5; q.a.b' "5"
mlite_m2_case field_set_rhs_pipe 'r.x := 2 * 3 |> inc; r.x' "7"
mlite_m2_case record_fn_field_call 'r.f(2) * 2' "6"
mlite_m2_case pipe_chain '1 + 2 |> dbl |> add(1)' "7"
mlite_m2_case pipe_after_mul '2 * 10 |> inc' "21"
mlite_m2_case pipe_after_call 'dbl(3) |> inc' "7"
mlite_m2_case cmp_then_and '1 < 2 and true' "true"
mlite_m2_case and_or_not 'if 1 < 2 and not (3 < 2) or false then 1 else 0' "1"
mlite_m2_case eq_and_ne '1 == 1 and 2 != 3' "true"
mlite_m2_case or_short_circuit 'true or println("rhs") == 0' "true"
mlite_m2_case or_evaluates_rhs 'false or println("rhs") == 0' "$(printf 'rhs\ntrue')"
mlite_m2_case unary_minus '- 3 * 2 + 10 % 4' "-4"
mlite_m2_case unary_minus_field '- r.x' "-3"
mlite_m2_case unary_minus_call '- inc(1)' "-2"
mlite_m2_case left_assoc '10 - 2 - 3' "5"
mlite_m2_case mul_div_left_assoc '10 / 2 * 3' "15"
mlite_m2_case if_else_extends_right 'if true then 1 else 2 + 3' "1"
mlite_m2_case strings 'val s = "ab"; str_concat(s, int_to_str(str_len(s)))' '"ab2"'
# `not` binds like unary `-` (ML-style), so `not 1 == 2` is `(not 1) == 2`.
# Review 2026-11-27 §2.3.3: both operands of `or` / `and` must be bools.
expect_diag "mlite_m2_or_right_operand_bool" "$(printf '#lang mlite\n(false or 5) + 1')" \
  "$(printf "<input>:2:1: error: right operand of 'or' must be bool, got int64\n<input>:2:1: note: in expansion of 'or'")"
expect_error "mlite_m2_and_right_operand_bool" "$(printf '#lang mlite\nnot (true and 5)')" \
  "<input>:2:5: error: right operand of 'and' must be bool, got int64"
# ifa/issues/closed/214: a pass cap that stopped IFA right after a split left a
# call edge on an unanalyzed contour, and this program's `len_l(ws)` called
# the wrong `fold_l` clone (a pointer-sized garbage value instead of 3).
mkdir -p "$AOT_TMP_DIR/m2d"
printf '#lang mlite\nimport "%s/examples/mlite/std/list.mlite";\nfun words(s) = do\n  var acc = MNil;\n  for i = 0 to 2 do acc := MCons(s, acc) end;\n  rev_l(acc)\nend;\nval ws = words("abcdef");\nval counts = ws |> fold_l(MNil, fn (entries, w) => MCons({ word: w, count: 1 }, entries)) |> rev_l;\nval lw = ws |> filter_l(fn (w) => if str_len(w) > 4 then (if true then true else false) else false);\nval n = len_l(lw);\nlen_l(ws)\n' "$(pwd)" \
  > "$AOT_TMP_DIR/m2d/split_cap.mlite"
fl20_check "mlite_ifa_pass_cap_settles_split_edges" "3" \
  bash -c "'$LANGWB_ABS' '$AOT_TMP_DIR/m2d/split_cap.mlite' 2>/dev/null | tail -1"
expect_error "mlite_m2_not_binds_tighter_than_eq" "$(printf '#lang mlite\nnot 1 == 2')" \
  "<input>:2:0: error: operand of 'not' must be bool, got int64"
expect_error "mlite_m2_while_int_condition" "$(printf '#lang mlite\nwhile 1 do 0 end')" \
  "<input>:2:0: error: condition of 'while' must be bool, got int64"
expect_error "mlite_m2_assign_to_fun" "$(printf '#lang mlite\nfun f() = 1; f := 2; 0')" \
  "2:13: error: cannot assign to function definition 'f'"
expect_error "mlite_m2_unknown_field" "$(printf '#lang mlite\nval q = { x: 1 }; q.y')" \
  "<input>:2:20: error: unresolved member 'y' of class 'record { x }'"
# F2 / FL-10: `val` bindings are not immutable.
# Step 12 M3 (FL-4): MLite reserves its keywords.
expect_diag "mlite_m3_reserved_val_if" "$(printf '#lang mlite\nval if = 1; if')" \
  "<input>:2:4: error: syntax error: 'if' is a reserved keyword"
expect_diag "mlite_m3_reserved_fun_then" "$(printf '#lang mlite\nfun then() = 0; 1')" \
  "<input>:2:4: error: syntax error: 'then' is a reserved keyword"
expect_diag "mlite_m3_reserved_param_end" "$(printf '#lang mlite\nfun f(a, end) = a; 1')" \
  "<input>:2:9: error: syntax error: 'end' is a reserved keyword"
expect_diag "mlite_m3_incomplete_if_not_blamed" "$(printf '#lang mlite\nif 1 < 2 then 3 else')" \
  "<input>:2:20: error: syntax error"
# Step 12 M3 (FL-10): `val` bindings are `const` (`core(define|let, ..., const)`);
# `var` stays assignable.
expect_diag "mlite_m3_val_is_immutable_fl10" "$(printf '#lang mlite\nval x = 1; x := 2; x')" \
  "$(printf "<input>:2:11: error: cannot assign to 'x': it is immutable\n<input>:2:4: note: 'x' is bound here")"
expect_error "mlite_m3_let_val_is_immutable_fl10" "$(printf '#lang mlite\nlet val y = 1 in y := 5 end')" \
  "<input>:2:17: error: cannot assign to 'y': it is immutable"
mlite_m2_case var_is_assignable 'var z = 1; z := 2; z' "2"
expect_file "mlite_m2_graph_cycle" "examples/mlite/graph_cycle.mlite"

# Step 11 M3: the multi-file MLite stdlib (examples/mlite/std/), exports and
# private helpers. Import specs are relative to the working directory here
# (`-e` has no source file); the programs use file-relative imports.
mlite_m3_case() {
  expect_eval "mlite_m3_$1" "$(printf '#lang mlite\n%s' "$2")" "$3"
}
mlite_m3_error() {
  expect_error "mlite_m3_$1" "$(printf '#lang mlite\n%s' "$2")" "$3"
}
M3_STD="examples/mlite/std"
mlite_m3_case list_map_filter_range \
  "import \"$M3_STD/list.mlite\"; range_l(0, 6) |> filter_l(fn (x) => x % 2 == 0) |> map_l(fn (x) => x * x) |> fold_l(0, fn (a, x) => a + x)" \
  "20"
mlite_m3_case list_len_rev "import \"$M3_STD/list.mlite\"; case rev_l(range_l(1, 4)) of MCons(h, _) => h * 10 + len_l(range_l(1, 4)) | MNil => 0 end" "33"
mlite_m3_case option_fns \
  "import \"$M3_STD/option.mlite\"; unwrap_or(map_opt(Some(4), fn (x) => x + 1), 0) + unwrap_or(None, 10) + (if is_some(None) then 100 else 0)" \
  "15"
mlite_m3_case result_and_then_chain \
  "import \"$M3_STD/result.mlite\"; Ok(2) |> and_then(fn (x) => if x > 1 then Ok(x * 10) else Err(\"small\")) |> map_ok(fn (x) => x + 1) |> unwrap_ok_or(0)" \
  "21"
mlite_m3_case result_show_err \
  "import \"$M3_STD/result.mlite\"; show_result(Err(\"boom\"), fn (v) => int_to_str(v))" \
  '"Err boom"'
# Diamond: result imports option; importing both registers `Option` once.
mlite_m3_case diamond_import \
  "import \"$M3_STD/result.mlite\"; import \"$M3_STD/option.mlite\"; Ok(7) |> ok_opt |> unwrap_or(0)" \
  "7"
# FL-14: a top-level `val` may call imported functions.
mlite_m3_case val_calls_imported_fn \
  "import \"$M3_STD/list.mlite\"; val xs = range_l(0, 3); val n = len_l(xs); n" \
  "3"
# The exported `ok_or` macro evaluates its default lazily through a private
# helper that stays hygienic against an importer's own `pick_ok`.
mlite_m3_case exported_macro_lazy_default \
  "import \"$M3_STD/result.mlite\"; ok_or(Ok(1), println(\"default\") == 0)" \
  "1"
mlite_m3_case exported_macro_private_helper_hygiene \
  "import \"$M3_STD/result.mlite\"; val pick_ok = 99; ok_or(Err(\"x\"), pick_ok)" \
  "99"
# Unexported helpers are not visible to importers, and imports are not
# re-exported.
mlite_m3_error unexported_fun_hidden \
  "import \"$M3_STD/result.mlite\"; show_tagged(\"a\", \"b\")" \
  "unbound identifier 'show_tagged'"
mlite_m3_error unexported_recursive_helper_hidden \
  "import \"$M3_STD/list.mlite\"; range_acc(0, 3, MNil)" \
  "unbound identifier 'range_acc'"
mlite_m3_error unexported_macro_helper_hidden \
  "import \"$M3_STD/result.mlite\"; pick_ok(Ok(1), fn () => 0)" \
  "unbound identifier 'pick_ok'"
mlite_m3_error import_not_reexported \
  "import \"$M3_STD/result.mlite\"; unwrap_or(None, 0)" \
  "unbound identifier 'unwrap_or'"
# FL-15 (Step 12.5 M2): constructors, like functions, are visible only along
# import edges: `result` imports `option` but does not re-export `Option`.
mlite_m3_error ctor_not_visible_transitively_fl15 \
  "import \"$M3_STD/result.mlite\"; case Some(3) of Some(v) => v | None => 0 end" \
  "<input>:2:47: error: constructor 'Some' of type 'Option' is not imported here (module 'option.mlite' exports it; import it, or re-export 'Option' from each module that imports it on the way here)"
# Private constructors and exported `val`s.
mkdir -p "$AOT_TMP_DIR/mlite3"
printf '#lang mlite\ntype Tok = Tk(v);\nval answer = 42;\nfun mk(x) = Tk(x);\nfun get(t) = case t of Tk(v) => v end;\nexport answer, mk, get;\n' \
  > "$AOT_TMP_DIR/mlite3/priv.mlite"
mlite_m3_case exported_val_and_private_ctor_used_inside \
  "import \"$AOT_TMP_DIR/mlite3/priv.mlite\"; val a = answer + 1; get(mk(a))" \
  "43"
mlite_m3_error private_ctor_hidden \
  "import \"$AOT_TMP_DIR/mlite3/priv.mlite\"; Tk(1)" \
  "constructor 'Tk' of type 'Tok' is not exported by module 'priv.mlite'"
mlite_m3_error private_ctor_pattern_hidden \
  "import \"$AOT_TMP_DIR/mlite3/priv.mlite\"; case mk(1) of Tk(v) => v end" \
  "<input>:2:"
expect_file "mlite_m3_expr_eval" "examples/mlite/expr_eval.mlite"
expect_file "mlite_m3_wordcount" "examples/mlite/wordcount.mlite"

# Step 11 M4: analysis-stage `fast_pow`, `check call safe_div` / `assert`, C prims,
# `hook module_begin`, and `syntax_ext power`.
mlite_m4_case() {
  expect_eval "mlite_m4_$1" "$(printf '#lang mlite\n%s' "$2")" "$3"
}
mlite_m4_error() {
  expect_error "mlite_m4_$1" "$(printf '#lang mlite\n%s' "$2")" "$3"
}
M4_LIBS="import \"examples/mlite/std/result.mlite\"; import \"examples/mlite/std/assert.mlite\";"
mlite_m4_case fast_pow_const 'fast_pow(2, 0) + fast_pow(2, 1) + fast_pow(2, 8)' "259"
mlite_m4_case fast_pow_wrapper 'fun cube(x) = fast_pow(x, 3); cube(3) + cube(4)' "91"
mlite_m4_case fast_pow_runtime_loop 'fun p(b, e) = fast_pow(b, e); p(2, 10) + p(3, 2)' "1033"
mlite_m4_case fast_pow_negative_exp 'fast_pow(5, 0 - 1)' "1"
mlite_m4_case fast_pow_base_once \
  'var n = 0; fun nb() = do n := n + 1; 2 end; val v = fast_pow(nb(), 3); v * 100 + n' "801"
mlite_m4_case fast_pow_loop_hygiene 'fun p(r, i) = fast_pow(r, i); p(3, 4) + p(2, 5)' "113"
# Constant exponents unroll (no `while` left); a varying one loops. The
# exponent is per contour: `p(2, 3) + p(3, 3)` still unrolls.
m4_whiles() {
  "$LANGWB" -e "$(printf '#lang mlite\n%s' "$1")" --dump-expanded 2>&1 | grep -c '"while"' || true
}
_m4_expect_whiles() {
  local got
  got="$(m4_whiles "$2")"
  if [[ ( "$3" == "0" && "$got" == "0" ) || ( "$3" == "some" && "$got" -gt 0 ) ]]; then
    PASS=$((PASS + 1))
  else
    echo "FAIL [mlite_m4_$1]: $got while loops, expected $3" >&2
    FAIL=$((FAIL + 1))
  fi
}
m4_expect_whiles fast_pow_unrolls_const 'fun cube(x) = fast_pow(x, 3); cube(3)' 0
m4_expect_whiles fast_pow_unrolls_per_contour 'fun p(b, e) = fast_pow(b, e); p(2, 3) + p(3, 3)' 0
m4_expect_whiles fast_pow_loops_varying 'fun p(b, e) = fast_pow(b, e); p(2, 3) + p(3, 10)' some
# `check call safe_div` (zero divisor proven by IFA).
mlite_m4_case safe_div_ok "$M4_LIBS safe_div(7, 2) |> unwrap_ok_or(0)" "3"
mlite_m4_case safe_div_runtime_err "$M4_LIBS fun d(x) = safe_div(7, x); (d(0 + 1) |> unwrap_ok_or(0)) + (d(2 - 2 + 2) |> unwrap_ok_or(0))" "10"
mlite_m4_error safe_div_const_zero "$M4_LIBS safe_div(7, 0)" \
  "<input>:2:96: error: safe_div: divisor is always zero"
mlite_m4_error safe_div_zero_through_val "$M4_LIBS val z = 0; safe_div(7, z)" \
  "safe_div: divisor is always zero"
mlite_m4_error safe_div_zero_through_if "$M4_LIBS val z = if 1 < 2 then 0 else 3; safe_div(7, z)" \
  "safe_div: divisor is always zero"
mlite_m4_error safe_div_zero_through_pipe "$M4_LIBS 7 |> safe_div(0)" \
  "safe_div: divisor is always zero"
mlite_m4_error safe_div_zero_through_helper "$M4_LIBS fun h(d) = safe_div(10, d); h(0)" \
  "safe_div: divisor is always zero"
# Step 14 C3: when `h(0)` and `h(5)` share a contour the divisor is not a
# constant there; the check's demand splits `h` by its constant argument
# and checks again, so the zero is caught, with a note at the call.
mlite_m4_error safe_div_shared_contour \
  "$M4_LIBS fun h(d) = safe_div(10, d); (h(0) |> unwrap_ok_or(0)) + (h(5) |> unwrap_ok_or(0))" \
  "safe_div: divisor is always zero"
mlite_m4_error safe_div_shared_contour_note \
  "$M4_LIBS fun h(d) = safe_div(10, d); (h(5) |> unwrap_ok_or(0)) + (h(0) |> unwrap_ok_or(0))" \
  "2:141: note: in the copy for this call"
# Through a wrapper: `g` is split first, then `h`; the notes reach `g(0)`.
mlite_m4_error safe_div_shared_contour_wrapper \
  "$M4_LIBS fun h(d) = safe_div(10, d); fun g(x) = h(x); (g(5) |> unwrap_ok_or(0)) + (g(0) |> unwrap_ok_or(0))" \
  "2:158: note: in the copy for this call"
# Step 14 A2: a `safe_div` whose `Result` is never used loses its `Err`.
mlite_m4_error safe_div_result_dropped "$M4_LIBS do safe_div(10, clock_ticks()); 3 end" \
  "safe_div: its result is never used, so an Err would be lost"
mlite_m4_error safe_div_result_dropped_val "$M4_LIBS val r = safe_div(10, clock_ticks()); 3" \
  "safe_div: its result is never used, so an Err would be lost"
mlite_m4_case safe_div_result_used_constant "$M4_LIBS val r = safe_div(10, 2); unwrap_ok_or(r, 0)" "5"
# No zero: the split finds none, and the program runs.
mlite_m4_case safe_div_shared_contour_nonzero \
  "$M4_LIBS fun h(d) = safe_div(10, d); (h(2) |> unwrap_ok_or(0)) + (h(5) |> unwrap_ok_or(0))" "7"
# `check call assert` and run-time assertions.
mlite_m4_case assert_passes "$M4_LIBS assert(clock_ticks() >= 0, \"ok\")" "true"
# A condition that is always `true` passes, with a warning.
mlite_m4_case assert_always_true_warns "$M4_LIBS assert(1 < 2, \"ok\")" \
  "$(printf '<input>:2:91: warning: assert: condition is always true\ntrue')"
mlite_m4_error assert_literal_false "$M4_LIBS assert(false, \"never\")" \
  "assert: condition is always false"
# Step 14 C1: a condition that is a constant `false` after analysis.
mlite_m4_error assert_const_false "$M4_LIBS assert(2 < 1, \"never\")" \
  "assert: condition is always false"
mlite_m4_error assert_const_false_through_val "$M4_LIBS val f = 2 < 1; assert(f, \"never\")" \
  "assert: condition is always false"
mlite_m4_error assert_const_false_through_if "$M4_LIBS val f = if 1 < 2 then 3 > 4 else true; assert(f, \"never\")" \
  "assert: condition is always false"
mlite_m4_error assert_fails_at_runtime "$M4_LIBS val f = clock_ticks() < 0; assert(f, \"boom\"); println(\"unreached\")" \
  "assertion failed: boom"
out_m4_assert=$("$LANGWB" -e "$(printf '#lang mlite\n%s val f = clock_ticks() < 0; assert(f, "boom"); println("unreached")' "$M4_LIBS")" 2>&1 || true)
if ! grep -q unreached <<<"$out_m4_assert"; then
  PASS=$((PASS + 1))
else
  echo "FAIL [mlite_m4_assert_stops_program]: got '$out_m4_assert'" >&2
  FAIL=$((FAIL + 1))
fi
# C prims.
mlite_m4_case abs_i_const 'abs_i(- 5) + abs_i(3)' "8"
mlite_m4_case abs_i_runtime 'fun f(x) = abs_i(x); f(0 - 9) + f(4)' "13"
mlite_m4_case clock_non_negative 'clock_ticks() >= 0' "true"
# `hook module_begin` binds `mlite_version` around the entry module, whether
# it is a single expression or a sequence of forms.
mlite_m4_case module_begin_single_expr 'mlite_version' "4"
mlite_m4_case module_begin_seq 'val a = 1; mlite_version + a' "5"
# FL-18 (Step 12.5 M1): the hook wraps only the entry module's own forms, so
# its unhygienic binding does not reach imported modules, even in MLite.
printf '#lang mlite\nfun mv() = mlite_version;\nexport mv;\n' > "$AOT_TMP_DIR/mlite3/mv.mlite"
mlite_m4_error module_begin_entry_only_fl18 "import \"$AOT_TMP_DIR/mlite3/mv.mlite\"; mv()" \
  "mv.mlite:2:11: error: unbound identifier 'mlite_version'"
# `syntax_ext power`.
mlite_m4_case power_right_assoc 'using syntax power in { 2 ** 3 ** 2 }' "512"
# Step 12 M2 (B6): an error in a nested expansion (`**` -> `pow_e` ->
# Analysis-stage `fast_pow`) is at the user's `**`, with one note per step.
expect_diag "mlite_m2_diag_nested_expansion_b6" "$(printf '#lang mlite\nusing syntax power in { 2 ** "a" }')" \
  "$(printf "<input>:2:24: error: invalid operand in '**': string\n<input>:2:24: note: in expansion of 'fast_pow'\n<input>:2:24: note: in expansion of '**'")"
# Step 12 M2 (B2): swapped list-function arguments give one error, in MLite's
# terms, noting the program's own call.
mkdir -p "$AOT_TMP_DIR/m2d"
printf '#lang mlite\nimport "%s/examples/mlite/std/list.mlite";\nval xs = MCons(1, MCons(2, MNil));\nfilter_l(fn (x) => x > 1, xs)\n' "$(pwd)" > "$AOT_TMP_DIR/m2d/swapped.mlite"
fl20_check "mlite_m2_diag_swapped_args_b2" \
  "$(printf "list.mlite:8:2: error: value matched by 'case' must be MList, got function at 4:9 or int64\nlist.mlite:8:2: note: in expansion of 'case'\nlist.mlite:20:2: note: called from here\nswapped.mlite:4:0: note: called from here\nlist.mlite:13:16: note: called from here")" \
  bash -c "'$LANGWB_ABS' '$AOT_TMP_DIR/m2d/swapped.mlite' 2>&1 | grep -v 'GC Warning' | grep -v 'evaluation failed' | sed 's|^.*/||'"
mlite_m4_case power_above_neg 'using syntax power in { - 2 ** 2 }' "-4"
mlite_m4_case power_above_mul 'using syntax power in { 2 * 3 ** 2 }' "18"
mlite_m4_case power_neg_exponent_rhs 'using syntax power in { 2 ** - 1 }' "1"
mlite_m4_case power_var 'val x = 3; using syntax power in { x ** 2 + 1 }' "10"
mlite_m4_error power_not_outside 'val y = using syntax power in { 2 ** 2 }; y ** 2' "syntax error"
expect_file "mlite_m4_aot_cli" "examples/mlite/aot_cli.mlite"

# Step 11 M5 cleanup: multi-binding `let` (pure grammar, nested core(let) /
# core(letrec)) and `unless`.
mlite_m5_case() {
  expect_eval "mlite_m5_$1" "$(printf '#lang mlite\n%s' "$2")" "$3"
}
mlite_m5_case multi_let 'let val x = 1; val y = x + 1; fun f(z) = z * y in f(x) + y end' "4"
mlite_m5_case multi_let_fun_first 'let fun sq(n) = n * n; val k = sq(4) in k end' "16"
mlite_m5_case multi_let_sequential_scope 'val x = 10; let val x = x + 1; val y = x * 2 in y end' "22"
mlite_m5_case multi_let_recursive_fun 'let fun fact(n) = if n == 0 then 1 else n * fact(n - 1); val k = 5 in fact(k) end' "120"
# SML-style: separate `fun` bindings in one `let` are not mutually recursive.
expect_error "mlite_m5_multi_let_not_mutually_recursive" \
  "$(printf '#lang mlite\nlet fun ev(n) = if n == 0 then true else od(n - 1); fun od(n) = if n == 0 then false else ev(n - 1) in ev(10) end')" \
  "2:41: error: unbound identifier 'od'"
mlite_m5_case unless_runs_body 'var n = 0; unless n > 0 do n := 5 end; unless n > 0 do n := 99 end; n' "5"
mlite_m5_case unless_skips_body 'unless true do println("no") end' "0"

# Step 11 M5: AOT builds of every MLite target program (from another working
# directory, so `#lang mlite` and file-relative imports are resolved the same
# way as under the JIT; H5) and LSP on an MLite document.
mkdir -p "$AOT_TMP_DIR/m5"
_mlite_m5_aot_check() {
  local prog="$1"
  local src_abs
  src_abs="$(pwd)/examples/mlite/$prog.mlite"
  if (cd "$AOT_TMP_DIR/m5" && "$LANGWB_ABS" build "$src_abs" -o "$prog" >/dev/null 2>&1) \
     && [[ "$("$AOT_TMP_DIR/m5/$prog" 2>&1)" == "$(cat "examples/mlite/$prog.expected")" ]]; then
    PASS=$((PASS + 1))
  else
    echo "FAIL [mlite_m5_aot_$prog]: standalone binary output differs from $prog.expected" >&2
    FAIL=$((FAIL + 1))
  fi
}
for prog in aot_cli expr_eval wordcount graph_cycle tokens; do
  run_test_async _mlite_m5_aot_check "$prog"
done
printf '#lang mlite\nimport "%s/examples/mlite/std/result.mlite";\nsafe_div(1, 0)\n' "$(pwd)" > "$AOT_TMP_DIR/m5/bad.mlite"
fl20_check "mlite_m5_aot_build_runs_checks" "$(printf 'bad.mlite:3:12: error: safe_div: divisor is always zero\nlangwb: build failed\n1')" \
  bash -c "'$LANGWB_ABS' build '$AOT_TMP_DIR/m5/bad.mlite' -o '$AOT_TMP_DIR/m5/bad' 2>&1 | sed 's|^.*/||'; echo \${PIPESTATUS[0]}"
printf '#lang mlite\nimport "%s/examples/mlite/std/assert.mlite";\nval f = clock_ticks() < 0;\nprintln("before");\nassert(f, "boom");\nprintln("after");\n0\n' "$(pwd)" > "$AOT_TMP_DIR/m5/as.mlite"
fl20_check "mlite_m5_aot_assert_exits" "$(printf 'before\nassertion failed: boom\n1')" \
  bash -c "'$LANGWB_ABS' build '$AOT_TMP_DIR/m5/as.mlite' -o '$AOT_TMP_DIR/m5/as' >/dev/null && '$AOT_TMP_DIR/m5/as'; echo \$?"

# LSP on an MLite document importing the stdlib: hover / definition on
# `fun`, `val`, `var`, `case` arm variables, `fn` parameters, `|>` operands,
# Analysis-stage `fast_pow` (folded), and an imported function; diagnostics for
# syntax, type, and static-check errors.
cat > "$AOT_TMP_DIR/m5/doc.mlite" <<MLEOF
#lang mlite
import "$(pwd)/examples/mlite/std/list.mlite";
type Shape = Circle(r) | Square(side);
val scale = 41;
fun area(s) =
  case s of
    Circle(r) => 3 * fast_pow(r, 2)
  | Square(side) => side * side
  end;
fun total(xs) = xs |> fold_l(0, fn (acc, s) => acc + area(s));
var count = 0;
for i = 1 to 3 do count := count + i end;
val shapes = MCons(Circle(2), MCons(Square(3), MNil));
total(shapes) + scale + count + using syntax power in { 2 ** 3 }
MLEOF
lsp_expect "mlite_m5_lsp_hover_definition" "$AOT_TMP_DIR/m5/doc.mlite" \
  '[["h",13,17],["d",13,17],["h",7,23],["d",7,23],["h",6,30],["h",6,24],["h",9,48],["d",9,48],["h",5,7],["d",13,26],["d",9,24],["h",13,57]]' \
  "$(printf '%s\n' 'DIAG ' \
    'H scale : int64 = 41' 'D 3:4 doc.mlite' \
    'H side : int64 = 3' 'D 7:11 doc.mlite' \
    'H r : int64 = 2' 'H 3 * fast_pow(r, 2) : int64 = 12' \
    'H acc : int64' 'D 9:36 doc.mlite' \
    'H s : Shape::Circle | Shape::Square { side, r }' \
    'D 10:4 doc.mlite' 'D 6:4 list.mlite' 'H 2 : int64 = 2')"
# Step 12 M4 (B7, B8): the same document: binders (`val scale`, `fun area`),
# library functions by name, and constructors in expressions and patterns.
lsp_expect "mlite_m4_lsp_binders_ctors_display_names" "$AOT_TMP_DIR/m5/doc.mlite" \
  '[["h",3,4],["h",4,4],["h",9,26],["d",12,19],["d",6,5],["h",6,5],["d",7,4]]' \
  "$(printf '%s\n' 'DIAG ' 'H scale : int64 = 41' "H area : function 'area'" '' 'Parameter modes:' '' '`area(s: read)`' \
    "H fold_l : function 'fold_l'" '' 'Parameter modes:' '' '`fold_l(xs: read, acc, f)`' \
    'D 2:13 doc.mlite' 'D 2:13 doc.mlite' 'H None' 'D 2:25 doc.mlite')"
printf '#lang mlite\nval x = 1;\nfun f(a) = a +;\nx\n' > "$AOT_TMP_DIR/m5/e_syntax.mlite"
lsp_expect "mlite_m5_lsp_syntax_error" "$AOT_TMP_DIR/m5/e_syntax.mlite" '[]' \
  "DIAG 2:14 syntax error"
printf '#lang mlite\nimport "%s/examples/mlite/std/result.mlite";\nval z = 0;\nsafe_div(4, z)\n' "$(pwd)" > "$AOT_TMP_DIR/m5/e_check.mlite"
lsp_expect "mlite_m5_lsp_check_error" "$AOT_TMP_DIR/m5/e_check.mlite" '[]' \
  "DIAG 3:12 safe_div: divisor is always zero"
printf '#lang mlite\nval n = 3;\ncase n of Some(v) => v | None => 0 end\n' > "$AOT_TMP_DIR/m5/e_variant.mlite"
lsp_expect "mlite_m5_lsp_unknown_variant" "$AOT_TMP_DIR/m5/e_variant.mlite" '[]' \
  "DIAG 2:10 unknown constructor 'Some' in pattern"

# Step 12.5 M0: module-semantics baselines (docs/STEP12_5_MODULE_SEMANTICS.md
# §1.3), pinned as they behave today. A1, C1 and H3 are pinned above
# (`mlite_m4_module_begin_reaches_imports_fl18`,
# `mlite_m3_ctor_visible_transitively_fl15`,
# `import_module_without_lang_header_inherits_importer_lang`).
S125="$AOT_TMP_DIR/s125"
mkdir -p "$S125"
# A hook that binds `magic = 32` unhygienically around the entry module.
S125_HOOK='for_syntax w => fn(b) => syntax_replace(syntax_replace(syntax_parse("expr", "let __id__ = 32 in __body__"), "__id__", syntax_unhygienic_identifier("magic")), "__body__", b);
hook module_begin => w(syntax_form());'
printf 'def lib_v = fn(u) => magic + u;\nexport lib_v;\n' > "$S125/lib.ml"
printf 'def lib_w = fn(u) => u + 10;\nexport lib_w;\n' > "$S125/lib_ok.ml"
printf 'print("lib");\ndef q = 1;\nexport q;\n' > "$S125/se.ml"
printf 'def twice = fn(u) => u * 2;\ndef use_t = fn(u) => twice(u);\nexport use_t;\n' > "$S125/tw.ml"
printf 'syntax_rule twice($x:expr) => "($x + 1000)";\nimport "tw.ml";\ndef via_m = fn(u) => use_t(u);\nexport via_m;\n' > "$S125/m.ml"
printf 'def inc = fn(x) => x + 1;\nexport inc;\n' > "$S125/inc.ml"
printf '#lang prelude\nimport "inc.ml";\ninc(1)\n' > "$S125/bare_entry.ml"
printf 'type Opt = Non | Som(v);\ndef mk = fn(x) => Som(x);\nexport Opt, mk;\n' > "$S125/a.ml"
printf 'import "a.ml";\ndef wrap = fn(x) => mk(x);\nexport wrap;\n' > "$S125/b.ml"
printf 'import "a.ml";\ndef wrap = fn(x) => mk(x);\nexport wrap, Opt;\n' > "$S125/b2.ml"
printf 'import "a.ml";\ndef cget = fn(o) => match o { Som(v) => v + 100, Non => 0 };\nexport cget;\n' > "$S125/c.ml"
printf 'type Opt = Zip | Zap(v);\ndef z = fn(x) => Zap(x);\nexport Opt, z;\n' > "$S125/other.ml"
# FL-18 (§2, M1): the entry's `module_begin` wraps only its own forms;
# imports run first.
expect_error "s125_m1_a2_hook_does_not_reach_import" \
  "$(printf '%s\nimport "%s/lib.ml";\nlib_v(10)' "$S125_HOOK" "$S125")" \
  "lib.ml:1:21: error: unbound identifier 'magic'"
expect_error "s125_m1_a2_uncalled_import_still_resolved" \
  "$(printf '%s\nimport "%s/lib.ml";\nmagic' "$S125_HOOK" "$S125")" \
  "lib.ml:1:21: error: unbound identifier 'magic'"
expect_eval "s125_m0_a3_hook_import_after_own_form" \
  "$(printf '%s\ndef k = magic; import "%s/lib_ok.ml"; lib_w(k)' "$S125_HOOK" "$S125")" "42"
expect_eval "s125_m1_a4_imports_run_first" \
  "print(\"own\"); import \"$S125/se.ml\"; q" "$(printf 'libown\n1')"
expect_eval "s125_m1_a5_def_wins_over_later_import" \
  "def lib_w = fn(u) => u; import \"$S125/lib_ok.ml\"; lib_w(1)" "1"
expect_eval "s125_m0_a5_later_def_shadows_import" \
  "import \"$S125/lib_ok.ml\"; def lib_w = fn(u) => u; lib_w(1)" "1"
expect_eval "s125_m1_a6_use_before_import" \
  "def k = lib_w(1); import \"$S125/lib_ok.ml\"; k" "11"
expect_error "s125_m1_a7_import_only_program" "import \"$S125/lib_ok.ml\";" \
  "expected expression after declarations"
expect_eval "s125_m1_a8_hook_does_not_reexpand_imports" \
  "$(printf '%s\nimport "%s/tw.ml";\nsyntax_rule twice($x:expr) => "($x + 1000)";\nuse_t(1)' "$S125_HOOK" "$S125")" "2"
expect_eval "s125_m0_a8_no_hook" \
  "$(printf 'import "%s/tw.ml";\nsyntax_rule twice($x:expr) => "($x + 1000)";\nuse_t(1)' "$S125")" "2"
# §4 (M3): a header-less module is in the base language, whoever imports it.
expect_eval "s125_m3_h1_importer_macro_does_not_reach" \
  "import \"$S125/m.ml\"; import \"$S125/tw.ml\"; use_t(1)" "2"
expect_eval "s125_m0_h1_other_order" \
  "import \"$S125/tw.ml\"; import \"$S125/m.ml\"; use_t(1)" "2"
expect_eval "s125_m3_h2_entry_macro_does_not_reach" \
  "$(printf 'syntax_rule twice($x:expr) => "($x + 1000)";\nimport "%s/tw.ml"; use_t(1)' "$S125")" "2"
fl20_check "s125_m3_h4_bare_headerless_import" \
  "inc.ml:1:0: error: module has no '#lang' header and the base language has no grammar (add '#lang prelude')" \
  bash -c "cd '$S125' && '$LANGWB_ABS' --bare bare_entry.ml 2>&1 | grep -v 'evaluation failed'"
printf '#lang prelude\ndef inc = fn(x) => x + 1;\nexport inc;\n' > "$S125/inc_prelude.ml"
printf '#lang prelude\nimport "inc_prelude.ml";\ninc(1)\n' > "$S125/bare_entry2.ml"
fl20_check "s125_m3_h4_bare_import_with_header" "2" \
  bash -c "cd '$S125' && '$LANGWB_ABS' --bare bare_entry2.ml"
# A header-less module cannot use a macro its importer declares; declared in
# the module, it works.
printf 'def use_q = fn(u) => quad(u);\nexport use_q;\n' > "$S125/needs_quad.ml"
expect_error "s125_m3_importer_macro_not_inherited" \
  "$(printf 'syntax_rule quad($x:expr) => "($x * 4)";\nimport "%s/needs_quad.ml"; use_q(1)' "$S125")" \
  "needs_quad.ml:1:21: error: unbound identifier 'quad'"
printf 'syntax_rule quad($x:expr) => "($x * 4)";\ndef use_q = fn(u) => quad(u);\nexport use_q;\n' > "$S125/has_quad.ml"
expect_eval "s125_m3_module_declares_its_macro" \
  "import \"$S125/has_quad.ml\"; use_q(2)" "8"
# Under `#lang mlite`, a header-less module is minilang: a minilang helper
# works, an MLite form in it is a syntax error located in the module.
expect_eval "s125_m3_headerless_minilang_into_mlite" \
  "$(printf '#lang mlite\nimport "%s/inc.ml";\ninc(41)' "$S125")" "42"
printf 'val y = if true then 1 else 2;\nexport y;\n' > "$S125/mlite_frag.ml"
expect_error "s125_m3_headerless_mlite_form_is_minilang" \
  "$(printf '#lang mlite\nimport "%s/mlite_frag.ml";\ny' "$S125")" \
  "mlite_frag.ml:1:4: error: syntax error"
# A module in another language is imported only when the program's language
# has its analysis macros, checks, primitives and analysis hooks (they run in
# the program's session only): an Own module in an MLite program would lose
# Own's checks, a Calc one its operators. The error says so at the module.
# Through a header-less module, the program's language is what counts.
printf '#lang own\ntype Box = Box(v);\nfn unbox(b) { match b { Box(v) => v } }\nfn mk(v) { Box(v) }\nexport mk, unbox, Box;\n' > "$S125/ownlib.own"
printf '#lang calc\nf(x) = 2x + 1;\nexport f;\n' > "$S125/clib.calc"
printf 'import "ownlib.own";\ndef five = fn(u) => unbox(mk(5));\nexport five;\n' > "$S125/via_minilang.ml"
expect_error "s125_import_other_lang_own_into_mlite" \
  "$(printf '#lang mlite\nimport "%s/ownlib.own";\nunbox(mk(5))' "$S125")" \
  "ownlib.own:1:0: error: a module in 'own' can't be imported into a program in 'mlite': own's check 'define', check 'field', check 'lambda', … would not run on it"
expect_error "s125_import_other_lang_calc_into_mlite" \
  "$(printf '#lang mlite\nimport "%s/clib.calc";\nf(3)' "$S125")" \
  "clib.calc:1:0: error: a module in 'calc' can't be imported into a program in 'mlite': calc's analysis macro 'qtimes'"
expect_stdout "s125_import_own_through_minilang_into_own" \
  "$(printf '#lang own\nimport "%s/via_minilang.ml";\nfn main() { println(five(0)); 0 }' "$S125")" "$(printf '5\n0')"
# Positions in an imported `#lang` module count its header line.
printf '# A language that adds nothing to minilang.\n' > "$S125/tiny.lang"
printf '#lang %s/tiny.lang\n\ndef f = fn(x) => nope + x;\nexport f;\n' "$S125" > "$S125/hdr.ml"
expect_error "import_lang_module_positions_count_header" \
  "import \"$S125/hdr.ml\"; f(1)" "hdr.ml:3:17: error: unbound identifier 'nope'"
# FL-15 (§3, M2): constructors are visible along import edges only.
expect_error "s125_m2_c2_ctor_not_visible_transitively" \
  "import \"$S125/b.ml\"; Som(1)" \
  "error: constructor 'Som' of type 'Opt' is not imported here (module 'a.ml' exports it; import it, or re-export 'Opt' from each module that imports it on the way here)"
expect_error "s125_m2_c2_pattern_not_visible_transitively" \
  "import \"$S125/b.ml\"; match wrap(1) { Som(v) => v, _ => 0 }" \
  "constructor 'Som' of type 'Opt' is not imported here"
expect_error "s125_m2_c2_nullary_not_visible_transitively" \
  "import \"$S125/b.ml\"; Non" "constructor 'Non' of type 'Opt' is not imported here"
# Re-export: `export Opt;` in b2 passes on a's constructors, also over two
# hops; one constructor can be re-exported by name.
expect_eval "s125_m2_c3_reexport" \
  "import \"$S125/b2.ml\"; match wrap(2) { Som(v) => v, Non => 0 }" "2"
printf 'import "b2.ml";\ndef wrap2 = fn(x) => wrap(x);\nexport wrap2, Opt;\n' > "$S125/hop.ml"
expect_eval "s125_m2_c3_reexport_two_hops" \
  "import \"$S125/hop.ml\"; match wrap2(4) { Som(v) => v, Non => 0 }" "4"
printf 'import "a.ml";\ndef wrap = fn(x) => mk(x);\nexport wrap, Som;\n' > "$S125/b_som.ml"
expect_eval "s125_m2_c3_reexport_one_ctor" \
  "import \"$S125/b_som.ml\"; match wrap(5) { Som(v) => v, _ => 0 }" "5"
expect_error "s125_m2_c3_reexport_one_ctor_only" \
  "import \"$S125/b_som.ml\"; Non" \
  "constructor 'Non' of type 'Opt' is not imported here (module 'a.ml' exports it; import it, or re-export 'Opt' from each module that imports it on the way here)"
# A module cannot re-export another module's private constructor.
printf 'type Tok = Tk(v);\ndef mk_t = fn(x) => Tk(x);\nexport mk_t;\n' > "$S125/tok.ml"
printf 'import "tok.ml";\ndef w5 = fn(x) => mk_t(x);\nexport w5, Tok;\n' > "$S125/tok_re.ml"
expect_error "s125_m2_c3_no_reexport_of_private" \
  "import \"$S125/tok_re.ml\"; Tk(1)" \
  "constructor 'Tk' of type 'Tok' is not exported by module 'tok.ml' (add 'export Tk;' or 'export Tok;' there)"
expect_error "s125_m2_c3_private_reexport_warns" \
  "import \"$S125/tok_re.ml\"; Tk(1)" "'Tok' exported from 'tok_re.ml' is not defined"
# LSP: definition of a directly imported constructor; a hidden one is an
# error diagnostic.
printf 'import "a.ml";\nmatch Som(1) { Som(v) => v, Non => 0 }\n' > "$S125/lsp_ctor.ml"
lsp_expect "s125_m2_lsp_imported_ctor_definition" "$S125/lsp_ctor.ml" '[["d",1,6]]' \
  "$(printf 'DIAG \nD 0:17 a.ml')"
printf 'import "b.ml";\nSom(1)\n' > "$S125/lsp_hidden.ml"
lsp_expect "s125_m2_lsp_hidden_ctor_diagnostic" "$S125/lsp_hidden.ml" '[]' \
  "DIAG 1:0 constructor 'Som' of type 'Opt' is not imported here (module 'a.ml' exports it; import it, or re-export 'Opt' from each module that imports it on the way here)"
# A macro exported by b builds a's constructor for an importer of b only.
printf 'import "a.ml";\nsyntax_rule mksom($x:expr) => "Som($x)";\nexport mksom;\n' > "$S125/b_mac.ml"
expect_eval "s125_m2_exported_macro_builds_hidden_ctor" \
  "import \"$S125/b_mac.ml\"; mksom(6)" "Som(6)"
expect_eval "s125_m0_c4_diamond" \
  "import \"$S125/b.ml\"; import \"$S125/a.ml\"; match wrap(3) { Som(v) => v, Non => 0 }" "3"
expect_eval "s125_m0_c4s_siblings" \
  "import \"$S125/b.ml\"; import \"$S125/c.ml\"; cget(wrap(1))" "101"
# A type reached by two import edges after a same-named type was imported:
# the first edge qualified it (`a::Opt`), and the second must still find it.
expect_eval "s125_m2_c4q_collision_diamond" \
  "import \"$S125/other.ml\"; import \"$S125/b.ml\"; import \"$S125/a.ml\"; match wrap(3) { Som(v) => v, Non => 0 }" "3"
expect_eval "s125_m2_c4q_collision_diamond_both_types" \
  "import \"$S125/other.ml\"; import \"$S125/b.ml\"; import \"$S125/a.ml\"; {x: wrap(3), y: z(1)}" \
  "{ x: Som(3), y: Zap(1) }"

# A language's macros carry the using module's scope wherever the language
# was loaded: in place into a root workbench (`--repl`, embedders), and in a
# `.lang`'s `syntax_ext` (review 2026-11-27 §2.2).
cat > "$S125/issom.lang" <<'EOF'
grammar expr += issom_e core(passthrough);
grammar issom_e : 'issom' expr right(0);
syntax_rule form issom_e(_, $x:expr) => if variant_matches($x, "Som", 1) then 1 else 0;
syntax_ext issom_x {
  grammar expr += issomx_e core(passthrough);
  grammar issomx_e : 'issomx' expr right(0);
  syntax_rule form issomx_e(_, $x:expr) => if variant_matches($x, "Som", 1) then 1 else 0;
};
EOF
expect_eval "s125_lang_macro_names_imported_ctor" \
  "$(printf '#lang %s/issom.lang\nimport "%s/a.ml";\nissom mk(5)' "$S125" "$S125")" "1"
repl_lang_ctor=$(printf '#lang %s/issom.lang\nimport "%s/a.ml"; issom mk(5)\n:q\n' "$S125" "$S125" \
  | "$LANGWB" --repl 2>&1)
if grep -q '^langwb> => 1$' <<<"$repl_lang_ctor"; then
  PASS=$((PASS + 1))
else
  echo "FAIL [s125_repl_lang_macro_names_imported_ctor]: got '$repl_lang_ctor'" >&2
  FAIL=$((FAIL + 1))
fi
expect_eval "s125_lang_syntax_ext_names_imported_ctor" \
  "$(printf '#lang %s/issom.lang\nimport "%s/a.ml";\nusing syntax issom_x in { issomx mk(5) }' "$S125" "$S125")" "1"

# A procedural macro declared in a `syntax_ext` runs after the declaration
# returns: the extension's workbench, which it captures, outlives it
# (review 2026-11-27 §2.2 item 3; it crashed).
expect_eval "syntax_ext_procedural_macro_outlives_decl" \
  "$(printf 'syntax_ext dbl { macro twice_x => let a = syntax_argument(syntax_form(), 0) in syntax_replace(syntax_parse("expr", "__x__ + __x__"), "__x__", a); };\nusing syntax dbl in { twice_x(21) }')" "42"
printf 'syntax_ext dbl { macro twice_x => let a = syntax_argument(syntax_form(), 0) in syntax_replace(syntax_parse("expr", "__x__ + __x__"), "__x__", a); };\ndef k = 1;\nexport dbl, k;\n' > "$S125/se_mod.ml"
expect_eval "syntax_ext_procedural_macro_from_module" \
  "import \"$S125/se_mod.ml\"; using syntax dbl in { twice_x(20) + k }" "41"
# A `type` declared after an import keeps an imported type of the same name
# (and its constructors): the imported one is qualified, as when the `type`
# comes first (review 2026-11-27 §2.1).
printf 'type Opt = Non | Som(v);\ndef mk = fn(x) => Som(x);\ndef get = fn(o) => match o { Som(v) => v, Non => 0 };\nexport mk, get;\n' > "$S125/priv_opt.ml"
printf 'import "priv_opt.ml";\ndef wrap = fn(x) => get(mk(x));\nexport wrap;\n' > "$S125/priv_wrap.ml"
expect_eval "s125_type_before_import_of_private_same_name" \
  "type Opt = Foo | Bar(x); import \"$S125/priv_wrap.ml\"; match Bar(wrap(10)) { Bar(v) => v, Foo => 0 }" "10"
expect_eval "s125_type_after_import_of_private_same_name" \
  "import \"$S125/priv_wrap.ml\"; type Opt = Foo | Bar(x); match Bar(wrap(10)) { Bar(v) => v, Foo => 0 }" "10"
expect_eval "s125_type_after_import_of_exported_same_name" \
  "import \"$S125/a.ml\"; type Opt = Foo | Bar(x); { a: Bar(1), b: Som(2) }" "{ a: Bar(1), b: Som(2) }"
printf 'import "priv_opt.ml";\ntype Opt = Foo | Bar(x);\ndef wrap2 = fn(x) => match Bar(get(mk(x))) { Bar(v) => v, Foo => 0 };\nexport wrap2;\n' > "$S125/priv_wrap2.ml"
expect_eval "s125_module_type_after_import_of_same_name" \
  "import \"$S125/priv_wrap2.ml\"; wrap2(7)" "7"
expect_error "s125_type_reusing_imported_ctor_name" \
  "import \"$S125/a.ml\"; type Opt = Foo | Som(x); 1" "variant 'Som' is already defined by type 'Opt'"
expect_eval "type_redeclared_replaces" "type Opt = Foo; type Opt = Bar; Bar" "Bar"
# Definition on a binder named like a constructor the document cannot name
# (a's, imported only by b.ml) finds nothing, rather than a's `type` (review 2026-11-27 §2.3).
printf 'import "b.ml";\ndef Som = 42;\ndef f = fn(Non) => Non + Som;\nf(1)\n' > "$S125/lsp_binder.ml"
lsp_expect "s125_lsp_binder_named_like_hidden_ctor" "$S125/lsp_binder.ml" \
  '[["d",1,4],["d",2,11]]' "$(printf 'DIAG \nD None\nD None')"
# On a binder named like a constructor the document can name, definition is
# null too (a binder is not a constructor word); on a constructor in a
# pattern it is still the `type` declaration.
printf 'import "a.ml";\ndef Som = 42;\ndef g = fn(Non) => Non + Som;\ng(1) + match mk(2) { Som(v) => v, Non => 0 }\n' > "$S125/lsp_binder_vis.ml"
lsp_expect "s125_lsp_binder_named_like_visible_ctor" "$S125/lsp_binder_vis.ml" \
  '[["d",1,4],["d",2,11],["d",3,22]]' "$(printf 'DIAG \nD None\nD None\nD 0:17 a.ml')"
# A constructor name another module's type uses: the error names the
# module, and no "invalid declaration" follows it (review 2026-11-27 §3.1).
fl20_check "s125_ctor_name_taken_by_module_type" \
  "<input>:1:$(( ${#S125} + 29 )): error: variant 'Som' is already defined by type 'Opt' of module 'a.ml'" \
  bash -c "'$LANGWB_ABS' -e 'import \"$S125/b.ml\"; type MyOpt = Som(x); 1' 2>&1 | grep -v 'evaluation failed'"
# Two hops: the hint asks each module on the way to re-export the type, and
# doing so works (review 2026-11-27 §3.2).
printf 'import "b.ml";\ndef w2 = fn(x) => wrap(x);\nexport w2, Opt;\n' > "$S125/hop2.ml"
expect_error "s125_ctor_hint_two_hops" "import \"$S125/hop2.ml\"; Som(1)" \
  "constructor 'Som' of type 'Opt' is not imported here (module 'a.ml' exports it; import it, or re-export 'Opt' from each module that imports it on the way here)"
printf 'import "b2.ml";\ndef w2 = fn(x) => wrap(x);\nexport w2, Opt;\n' > "$S125/hop2_ok.ml"
expect_eval "s125_ctor_reexported_two_hops" \
  "import \"$S125/hop2_ok.ml\"; match w2(4) { Som(v) => v, Non => 0 }" "4"
# Re-exporting an imported function (Step 12.5 §5, C6): `export inc;` in a
# module that imported `inc` passes it on, over any number of hops, and
# importing it both directly and through the re-export is not ambiguous.
mkdir -p "$S125/rex"
printf 'def inc = fn(x) => x + 1;\nexport inc;\n' > "$S125/rex/a.ml"
printf 'import "a.ml";\ndef twice = fn(x) => inc(inc(x));\nexport twice, inc;\n' > "$S125/rex/b.ml"
printf 'import "b.ml";\ndef t3 = fn(x) => twice(inc(x));\nexport t3, inc;\n' > "$S125/rex/d.ml"
printf 'def inc = fn(x) => x + 100;\nexport inc;\n' > "$S125/rex/other.ml"
expect_eval "s125_reexport_function" "import \"$S125/rex/b.ml\"; twice(1) + inc(10)" "14"
expect_eval "s125_reexport_function_two_hops" "import \"$S125/rex/d.ml\"; t3(0) + inc(0)" "4"
fl20_check "s125_reexport_and_direct_import_not_ambiguous" "5" \
  "$LANGWB_ABS" -e "import \"$S125/rex/a.ml\"; import \"$S125/rex/b.ml\"; inc(1) + twice(1)"
fl20_check "s125_reexport_still_ambiguous_with_another_def" \
  "$(printf '%s\n' "langwb: warning: ambiguous import of 'inc' (already imported from 'a.ml', shadowed by 'other.ml')" '101')" \
  "$LANGWB_ABS" -e "import \"$S125/rex/b.ml\"; import \"$S125/rex/other.ml\"; inc(1)"
printf 'import "a.ml";\nexport nope;\n' > "$S125/rex/bad.ml"
fl20_check "s125_export_of_unknown_name_warns" \
  "$(printf '%s\n' "langwb: warning: 'nope' exported from 'bad.ml' is not defined" '2')" \
  "$LANGWB_ABS" -e "import \"$S125/rex/bad.ml\"; 2"
# A module that declares only a type, and an entry that is one expression:
# definition on its pattern constructor is still the declaration (review
# 2026-11-28 §1.1: the single-expression path left the entry scope unset).
printf 'type Opt2 = Non2 | Som2(v);\nexport Opt2;\n' > "$S125/types_only.ml"
printf 'import "types_only.ml";\nmatch Som2(4) { Som2(v) => v, Non2 => 0 }\n' > "$S125/lsp_types_only.ml"
lsp_expect "s125_lsp_ctor_from_types_only_module" "$S125/lsp_types_only.ml" \
  '[["d",1,16]]' "$(printf 'DIAG \nD 0:19 types_only.ml')"
# A procedural macro in a `syntax_ext` expands its body with the outer
# macros, here the quasiquote (review 2026-11-28 §1.2).
expect_eval "syntax_ext_procedural_macro_uses_outer_macros" \
  'syntax_ext dbl { macro twice_x => let a = syntax_argument(syntax_form(), 0) in syntax_replace(`[expr | __x__ + __x__], "__x__", a); }; using syntax dbl in { twice_x(21) }' "42"
# Step 13 M1: a recorder sees a failing evaluation's forms, its diagnostic,
# and its end (tests/golden.sh pins the traces of successful ones).
S13="$AOT_TMP_DIR/s13"
mkdir -p "$S13"
fl20_check "s13_trace_failed_evaluation" "$(printf '%s\n' 'begin' \
  'module 0 <input> lang=- scope=1 source_bytes=42' \
  '  form 0 stmt 1:0 parser-choices=1 cst=stmt/19 syntax_stage=stmt/19 "def f = fn(x) => x + 1"' \
  '  form 0 stmt 1:24 parser-choices=1 cst=stmt/29 syntax_stage=stmt/29 "f(2) + f({ a: 1 })"' \
  'syntax_stage module/49' \
  "diagnostic error type -:1:19 invalid operand to '+': record { a }" \
  'run 0 syntax_stage failed passes=3' \
  'end module 0 failed forms=2' \
  'end failed modules=1')" \
  bash -c "LANGWB_RECORD_TRACE='$S13/fail.trace' '$LANGWB_ABS' -e 'def f = fn(x) => x + 1; f(2) + f({ a: 1 })' >/dev/null 2>&1; cat '$S13/fail.trace'"
# Step 13 M2: the compilation record. `s13_rq <db> <sql> <eval args...>`
# records an evaluation into <db>, then prints the query's rows.
s13_rq() {
  local db="$1" sql="$2"
  shift 2
  "$LANGWB_ABS" explore --record "$db" "$@" </dev/null >/dev/null 2>&1
  "$LANGWB_ABS" explore --query "$sql" "$db"
}
# A macro step: the argument spliced twice is two occurrences of one syntax
# object; only the template's `*` carries the step's intro scope.
fl20_check "s13_record_macro_step_and_scopes" "$(printf '%s\n' 'macro|sq|rewrote|macro-intro' \
  'y|module' '*|module,macro-intro' 'y|module' '3|1')" \
  s13_rq "$S13/sq.db" "select e.kind, e.macro, e.outcome, s.kind from expansion_step e
      join scope s on s.id = e.intro_scope;
    select n.text, (select group_concat(sc.kind) from node_scope ns join scope sc on sc.id = ns.scope_id
                    where ns.occ_id = n.occ_id)
      from node n join expansion_step e on n.step_id = e.id
      where n.stage = 'step' and n.occ_id >= e.after_occ and n.kind = 'terminal' order by n.occ_id;
    select count(*), count(distinct syntax_id) from node where stage = 'step' and text = 'y'" \
  -e 'syntax_rule sq($x:expr) => $x * $x; def y = 3; sq(y)'
# The template's nodes link back to the call; the spliced ones do not.
fl20_check "s13_record_derived_from" "$(printf '%s\n' 'y|0' '*|1' 'y|0')" \
  s13_rq "$S13/sq2.db" "select n.text, n.derived_from_occ is not null
      from node n join expansion_step e on n.step_id = e.id
      where n.stage = 'step' and n.occ_id >= e.after_occ and n.kind = 'terminal'
        and n.text in ('*', 'y') order by n.occ_id" \
  -e 'syntax_rule sq($x:expr) => $x * $x; def y = 3; sq(y)'
# A macro that local-expands its argument: the inner step's parent is the outer.
fl20_check "s13_record_nested_step" "$(printf '%s\n' '1|outer|' '2|inner|1')" \
  s13_rq "$S13/nest.db" "select id, macro, parent_step from expansion_step order by id" \
  -e 'macro inner => syntax_parse("expr", "40"); macro outer => let e = syntax_expand(syntax_argument(syntax_form(), 0)) in syntax_replace(syntax_parse("expr", "__e__ + 2"), "__e__", e); outer(inner())'
# MLite: `case` is a form macro step after the language's module_begin hook.
fl20_check "s13_record_mlite_case" "$(printf '%s\n' 'hook|module_begin|rewrote' 'form|case_expr|rewrote' \
  '0|lang|#lang mlite' '0|decl|type O = N | S(v);' '0|expr|case S(4) of S(v) => v | N => 0 end')" \
  s13_rq "$S13/case.db" "select kind, macro, outcome from expansion_step order by id;
    select module_id, kind, text from form where module_id = 0 order by form_index" \
  -e "$(printf '#lang mlite\ntype O = N | S(v);\ncase S(4) of S(v) => v | N => 0 end')"
# Modules and import edges: a diamond records both edges to the shared module.
printf 'def a1 = 1;\nexport a1;\n' > "$S13/d_a.ml"
printf 'import "d_a.ml";\ndef b1 = a1 + 1;\nexport b1;\n' > "$S13/d_b.ml"
printf 'import "d_a.ml";\ndef c1 = a1 + 2;\nexport c1;\n' > "$S13/d_c.ml"
printf 'import "d_b.ml";\nimport "d_c.ml";\nb1 + c1\n' > "$S13/diamond.ml"
fl20_check "s13_record_module_imports" "$(printf '%s\n' '0|0|1|d_b.ml' '0|1|3|d_c.ml' '1|0|2|d_a.ml' '3|0|2|d_a.ml')" \
  s13_rq "$S13/imp.db" "select i.importer_id, i.seq, i.imported_id, replace(m.path, rtrim(m.path, replace(m.path, '/', '')), '')
      from module_import i join module m on m.id = i.imported_id order by i.importer_id, i.seq" \
  "$S13/diamond.ml"
# Tier-2 GLR resolution: both alternatives of each `Amb` survive expansion
# (IFA picks in Tier 3).
fl20_check "s13_record_amb_tier2" "$(printf '%s\n' '2|0|survived' '2|1|survived' '2|0|survived' '2|1|survived')" \
  s13_rq "$S13/amb.db" "select tier, alt_index, outcome from amb_resolution where tier = 2" \
  "$PWD/examples/minilang/scoped_glr.ml"
# A failed evaluation: its diagnostic, and the result.
fl20_check "s13_record_failed_evaluation" "$(printf '%s\n' "error|type|1|19|invalid operand to '+': record { a }|1" 'failed')" \
  s13_rq "$S13/fail.db" "select severity, code, line, col, message, notes is not null from diagnostic;
    select value from meta where key = 'result'" \
  -e 'def f = fn(x) => x + 1; f(2) + f({ a: 1 })'
# A `.lang` is a module of the evaluation: its source, its declarations (with
# the grammar rules each adds), and the `#lang` edge to it.
printf 'grammar expr += twice_e;\ngrammar twice_e : "twice" expr;\nsyntax_rule form twice_e(_, $x:expr) => "($x * 2)";\n' > "$S13/twice.lang"
printf '#lang twice\ntwice 21\n' > "$S13/use_twice.ml"
fl20_check "s13_record_lang_module" "$(printf '%s\n' '0|lang|1' '1|3|1' \
  'add|expr|twice_e' 'add|twice_e|"twice" expr' 'form|twice_e|rewrote')" \
  s13_rq "$S13/lang.db" "select module_id, kind, imported_id from form where kind = 'lang';
    select m.id, count(f.form_index), length(s.text) > 0 from module m join form f on f.module_id = m.id
      join source s on s.module_id = m.id where m.id = 1 group by m.id;
    select op, production, rhs from grammar_rule where module_id = 1 order by form_index;
    select kind, macro, outcome from expansion_step" \
  "$S13/use_twice.ml"
# `using syntax ... in { }` is one step, and the macro steps in its body are
# its children.
fl20_check "s13_record_using_syntax_region" "$(printf '%s\n' '1|region|ext||' '2|form|op_e|1')" \
  s13_rq "$S13/region.db" "select id, kind, macro, parent_step, intro_scope from expansion_step where id = 1;
    select id, kind, macro, parent_step from expansion_step where id = 2" \
  -e 'syntax_ext ext { grammar { expr += op_e core(passthrough); op_e : "op" expr; }; syntax_rule form op_e(_, $x:expr) => "($x + 1)"; }; using syntax ext in { op 41 }'
# Step 13 M3: analysis runs. MLite's wordcount, in a fresh process: 10 runs,
# each labelled by what asked for it (most are the language's macros' first
# JITs), and the final run's IFA clones of fold_l (from std/list.mlite).
# The string primitives' argument checks split contours that merge a string
# and an int64 argument, so the final run takes 13 passes.
fl20_check "s13_record_runs_labelled" "$(printf '%s\n' \
  '10|prim-transfer abs_i,prim-transfer clock_ticks,form-macro-jit case_expr,form-macro-jit pipe_e,form-macro-jit or_e,form-macro-jit and_e,form-macro-jit not_e,hook-jit module_begin,syntax_stage,final' \
  '13|12|list.mlite' 'contour-def|fold_l|declined|its contours expand alike|8')" \
  s13_rq "$S13/wc.db" "select count(*), group_concat(purpose, ',') from analysis_run;
    select r.passes, count(*), json_extract(f.value, '\$.filename') from analysis_run r,
      json_each(json_extract(r.summary_json, '\$.phase2_cfg.functions')) f
      where r.purpose = 'final' and json_extract(f.value, '\$.name') like '%fold_l%';
    select strategy, function, outcome, reason, probe_run_id from clone_decision where function = 'fold_l'" \
  "$PWD/examples/mlite/wordcount.mlite"
# Every run has its passes stored one per row, and the JIT runs their IR.
fl20_check "s13_record_passes_and_ir" "$(printf '%s\n' '3|comptime,syntax_stage,final' '0' '2')" \
  s13_rq "$S13/ct.db" "select count(*), group_concat(purpose, ',') from analysis_run;
    select count(*) from analysis_run r where passes != (select count(*) from analysis_pass p where p.run_id = r.id);
    select count(*) from analysis_run where codegen like '%define %'" \
  "$PWD/examples/minilang/comptime.ml"
# A type error: the failed run still has its functions, AVars and passes.
fl20_check "s13_record_failed_run_not_empty" "$(printf '%s\n' 'syntax_stage|failed|0|2|1|3')" \
  s13_rq "$S13/frun.db" "select purpose, outcome, liveness_computed,
      json_array_length(json_extract(summary_json, '\$.phase2_cfg.functions')),
      json_array_length(json_extract(summary_json, '\$.phase3_ifa.avar_info')) > 0,
      (select count(*) from analysis_pass where run_id = id) from analysis_run" \
  -e 'def f = fn(x) => x + 1; f(2) + f({ a: 1 })'
# Analysis stage: clone decisions with their tuples and clones, the round they led
# to, and the attributes of the run they used.
fl20_check "s13_record_clone_decisions" "$(printf '%s\n' \
  'contour-let|sum_rec|cloned|2|["__c_sum_rec_0","__c_sum_rec_1"]|0' \
  'value-split-let|sum_rec|cloned|2|["__c_sum_rec_0","__c_sum_rec_1"]|0' \
  'value-split-let|pow2|cloned|3|["__c_pow2_0","__c_pow2_1","__c_pow2_2"]|0' \
  '0|syntax_stage' '1|clone-round 1' '2|final' '1')" \
  s13_rq "$S13/clone.db" "select strategy, function, outcome, redirected, clone_names, probe_run_id from clone_decision order by id;
    select id, purpose from analysis_run;
    select count(*) > 0 from attr where run_id = 0 and constant = 3" \
  "$PWD/examples/minilang/contour_spec.ml"
# Tier 3: each alternative of each `Amb` is an IFA probe, kept with its run
# and, for the rejected one, the type error that rejected it.
fl20_check "s13_record_amb_tier3" "$(printf '%s\n' \
  "valid|amb-probe|" "invalid|amb-probe|unresolved member 'x' of class 'int64'" \
  "invalid|amb-probe|invalid operand in '@': record { x }" "valid|amb-probe|")" \
  s13_rq "$S13/glr.db" "select a.outcome, substr(r.purpose, 1, 9), coalesce(a.reason, '') from amb_resolution a
      join analysis_run r on r.id = a.probe_run_id where a.tier = 3 order by a.amb_syntax_id, a.alt_index" \
  "$PWD/examples/minilang/scoped_glr.ml"
# Step 13 M4: the pages. An export holds the app, a data script per module
# and step (each `lwData(name, json)`), and IFA's page for each run, whose
# embedded data has its passes back and every module's source as a file.
cat > "$S13/check_export.py" <<'PYEOF'
import json, os, re, sys
d = sys.argv[1]
def data(name):
    text = open(os.path.join(d, "data", name + ".js")).read()
    m = re.match(r'lwData\("([^"]+)", (.*)\);\n$', text, re.S)
    assert m and m.group(1) == name, name
    return json.loads(m.group(2))
meta = data("meta")
print("top", " ".join(sorted(os.listdir(d))))
steps = sorted(int(f[5:-3]) for f in os.listdir(os.path.join(d, "data")) if f.startswith("step-"))
print("modules", len(meta["modules"]), "steps", len(steps), steps == [s["id"] for s in meta["steps"]])
for m in meta["modules"]:
    mod = data("module-%d" % m["id"])
    print("module", m["id"], os.path.basename(m["path"] or "<input>"), "forms", len(mod["forms"]), "trees", len(mod["trees"]))
for s in meta["steps"]:
    data("step-%d" % s["id"])
data("stage-syntax_stage"); data("stage-final")
for r in meta["runs"]:
    page = open(os.path.join(d, "ifa", "run-%d.html" % r["id"])).read()
    doc = json.loads(re.search(r'<script id="pyc-compiler-data" type="application/json">\n(.*?)\n</script>', page, re.S).group(1))
    print("run", r["id"], r["purpose"], r["outcome"], "passes", len(doc["phase3_ifa"]["passes"]) == r["passes"],
          "files", ",".join(os.path.basename(f["path"]) for f in doc["phase1_source"]["files"]))
PYEOF
fl20_check "s13_export_minilang" "$(printf '%s\n' 'top app.css app.js data ifa index.html record.db' \
  'modules 1 steps 8 True' 'module 0 contour_spec.ml forms 1 trees 1' \
  'run 0 syntax_stage ok passes True files contour_spec.ml' 'run 1 clone-round 1 ok passes True files contour_spec.ml' \
  'run 2 final ok passes True files contour_spec.ml')" \
  bash -c "'$LANGWB_ABS' explore --export '$S13/export_cs' '$PWD/examples/minilang/contour_spec.ml' >/dev/null 2>&1 &&
    python3 -I '$S13/check_export.py' '$S13/export_cs'"
fl20_check "s13_export_mlite" "$(printf '%s\n' 'top app.css app.js data ifa index.html record.db' \
  'modules 3 steps 25 True' 'module 0 wordcount.mlite forms 14 trees 12' 'module 1 mlite.lang forms 47 trees 0' \
  'module 2 list.mlite forms 10 trees 7' \
  'run 8 syntax_stage ok passes True files wordcount.mlite,mlite.lang,list.mlite' \
  'run 9 final ok passes True files wordcount.mlite,mlite.lang,list.mlite')" \
  bash -c "'$LANGWB_ABS' explore --export '$S13/export_wc' '$PWD/examples/mlite/wordcount.mlite' </dev/null >/dev/null 2>&1 &&
    python3 -I '$S13/check_export.py' '$S13/export_wc' | grep -v '^run [0-7] '"
# The server serves the same files on localhost, and nothing else.
cat > "$S13/check_serve.py" <<'PYEOF'
import subprocess, sys, urllib.request, urllib.error
p = subprocess.Popen([sys.argv[1], "explore", "--serve", "--port", "0", sys.argv[2]], stdout=subprocess.PIPE, text=True)
try:
    url = p.stdout.readline().split()[2]
    print(url.startswith("http://127.0.0.1:"))
    for path in ["", "data/meta.js", "ifa/run-0.html", "nope.js"]:
        try:
            with urllib.request.urlopen(url + path, timeout=10) as r:
                body = r.read()
                print(path or "/", r.status, r.headers["Content-Type"].split(";")[0],
                      body == open(sys.argv[3] + "/" + (path or "index.html"), "rb").read())
        except urllib.error.HTTPError as e:
            print(path, e.code)
finally:
    p.kill()
PYEOF
fl20_check "s13_serve_record" "$(printf '%s\n' 'True' '/ 200 text/html True' 'data/meta.js 200 text/javascript True' \
  'ifa/run-0.html 200 text/html True' 'nope.js 404')" \
  bash -c "'$LANGWB_ABS' explore --export '$S13/export_srv' -e 'def f = fn(x) => x + 1; f(2)' >/dev/null 2>&1 &&
    python3 -I '$S13/check_serve.py' '$LANGWB_ABS' '$S13/export_srv/record.db' '$S13/export_srv'"
# Module cache keys (§0): a module's key changes with its text or an
# import's key, and nothing else's does. A diamond (entry -> b, c -> a);
# then c's text changes.
mkdir -p "$S13/ck"
printf 'def a1 = 1;\nexport a1;\n' > "$S13/ck/d_a.ml"
printf 'import "d_a.ml";\ndef b1 = a1 + 1;\nexport b1;\n' > "$S13/ck/d_b.ml"
printf 'import "d_a.ml";\ndef c1 = a1 + 2;\nexport c1;\n' > "$S13/ck/d_c.ml"
printf 'import "d_b.ml";\nimport "d_c.ml";\nb1 + c1\n' > "$S13/ck/entry.ml"
fl20_check "s13_record_cache_keys" "$(printf '%s\n' 'entry.ml|changed' 'd_b.ml|same' 'd_a.ml|same' 'd_c.ml|changed')" \
  bash -c "cd '$S13/ck' && '$LANGWB_ABS' explore --record k1.db entry.ml >/dev/null 2>&1 &&
    printf 'import \"d_a.ml\";\ndef c1 = a1 + 3;\nexport c1;\n' > d_c.ml &&
    '$LANGWB_ABS' explore --record k2.db entry.ml >/dev/null 2>&1 &&
    '$LANGWB_ABS' explore --query \"attach 'k2.db' as k2;
      select replace(m.path, rtrim(m.path, replace(m.path, '/', '')), ''),
        case when m.cache_key = n.cache_key then 'same' else 'changed' end
      from module m join k2.module n on n.id = m.id where length(m.cache_key) = 16 order by m.id\" k1.db"
# Tier 1: the parser's own decisions (DParser's disambiguation_fn). Each
# derivation `$left N` priorities rule out is recorded with the child that
# could not appear there.
fl20_check "s13_record_parser_choices" "$(printf '%s\n' \
  "rule-priority|expr '-' expr \$left 5|right|expr '-' expr \$left 5|1:0-1:9|1 - 2 - 3" \
  "rule-priority|expr '*' expr \$left 6|left|expr '-' expr \$left 5|1:0-1:13|1 - 2 - 3 * 4" \
  "rule-priority|expr '-' expr \$left 5|right|expr '-' expr \$left 5|1:0-1:13|1 - 2 - 3 * 4" \
  "rule-priority|expr '*' expr \$left 6|left|expr '-' expr \$left 5|1:4-1:13|2 - 3 * 4")" \
  s13_rq "$S13/choices.db" "select kind, dropped_rule, child, kept_rule, line || ':' || col || '-' || end_line || ':' || end_col, text
      from parse_choice order by col, end_col, dropped_rule" \
  -e '1 - 2 - 3 * 4'
# A record is recognized by its contents, not its name: `explore` on it
# exports (or serves) it instead of reading it as a program (review
# 2026-11-28 0f6204e..1e8503d9 §2.5).
fl20_check "s13_explore_record_by_content" "$(printf '%s\n' 'exported the recording' 'no new record')" \
  bash -c "cd '$S13' && '$LANGWB_ABS' explore --record rec.sqlite -e '1 + 2' >/dev/null 2>&1 &&
    '$LANGWB_ABS' explore --export out_rec rec.sqlite >/dev/null 2>&1 &&
    grep -q '1 + 2' out_rec/data/meta.js && echo 'exported the recording';
    test -e out_rec/record.db -o -e rec.sqlite.explore.db && echo 'recorded the record' || echo 'no new record'"
# `--serve <file>` names an existing record: a file that is not one fails to
# open (before serving) rather than being evaluated as a program.
fl20_check "s13_explore_serve_non_record" "$(printf '%s\n' 'not a database' 'exit 1' 'no new record')" \
  bash -c "cd '$S13' && printf '1 + 2\n' > notrec.ml;
    '$LANGWB_ABS' explore --serve --port 0 notrec.ml 2>&1 >/dev/null </dev/null | grep -o 'not a database';
    '$LANGWB_ABS' explore --serve --port 0 notrec.ml >/dev/null 2>&1 </dev/null; echo \"exit \$?\";
    test -e notrec.ml.explore.db && echo 'recorded it' || echo 'no new record'"
# A run belongs to the module that defined what it compiled: mlite.lang's
# macros are compiled lazily while other modules expand, and stay
# mlite.lang's; whole-program runs have no module (review 2026-11-28
# 0f6204e..1e8503d9 §2.3). An entry module's macro is the entry's.
fl20_check "s13_record_run_modules" "$(printf '%s\n' '8|mlite.lang' '2|' 'macro-jit two|0')" \
  bash -c "'$LANGWB_ABS' explore --record '$S13/runmod.db' '$PWD/examples/mlite/wordcount.mlite' </dev/null >/dev/null 2>&1 &&
    '$LANGWB_ABS' explore --query \"select count(*), replace(m.path, rtrim(m.path, replace(m.path, '/', '')), '')
      from analysis_run r left join module m on m.id = r.module_id group by r.module_id order by r.module_id desc\" '$S13/runmod.db' &&
    '$LANGWB_ABS' explore --record '$S13/runmod2.db' -e 'macro two => syntax_parse(\"expr\", \"2\"); two() + 1' >/dev/null 2>&1 &&
    '$LANGWB_ABS' explore --query \"select purpose, module_id from analysis_run where purpose like 'macro-jit%'\" '$S13/runmod2.db'"
# Tier 1 inside a `using syntax` body (parsed while its form expands), and
# for a form that fails to parse: a non-associative operator (a bare rule
# priority) chained (review 2026-11-28 0f6204e..1e8503d9 §2.4).
fl20_check "s13_record_using_syntax_parser_choices" "$(printf '%s\n' \
  '1|right|1:154-1:163|1 - 2 - 3' '1|right|1:154-1:167|1 - 2 - 3 * 4' \
  '1|left|1:154-1:167|1 - 2 - 3 * 4' '1|left|1:158-1:167|2 - 3 * 4')" \
  s13_rq "$S13/us_choices.db" "select form_index, child, line || ':' || col || '-' || end_line || ':' || end_col, text
      from parse_choice order by col, end_col, child desc" \
  -e 'syntax_ext ext { grammar { expr += op_e core(passthrough); op_e : "op" expr; }; syntax_rule form op_e(_, $x:expr) => "($x + 1)"; }; using syntax ext in { 1 - 2 - 3 * 4 }'
printf '%s\n' 'macro install_cmp =>' \
  '  let r1 = grammar_add_rule("expr", "expr '"'"'<=>'"'"' expr", "2") in' \
  '  syntax_parse("expr", "0");' 'install_cmp(0);' '1 <=> 2 <=> 3' > "$S13/nonassoc.ml"
fl20_check "s13_record_failed_parse_choices" "$(printf '%s\n' \
  "2|stmt|1 <=> 2 <=> 3|" "2|rule-priority|left|5:0-5:13" "2|operator-priority||5:0-5:13")" \
  s13_rq "$S13/nonassoc.db" "select form_index, kind, text, parsed_occ from form where form_index = 2;
    select form_index, kind, coalesce(child, ''), line || ':' || col || '-' || end_line || ':' || end_col
      from parse_choice order by kind desc" \
  "$S13/nonassoc.ml"
# A reference in code IFA never analyzed (a function nobody calls) still
# records its binder (review 2026-11-28 0f6204e..1e8503d9 §3.1).
fl20_check "s13_record_binder_in_dead_code" "x|20|14" \
  s13_rq "$S13/binder.db" "select n.text, n.col, (select b.col from node b where b.syntax_id = a.binder and b.stage = 'parsed')
      from attr a join node n on n.syntax_id = a.syntax_id and n.stage = 'parsed'
      where n.text = 'x' and a.binder is not null" \
  -e 'def dead = fn(x) => x + 1; def y = 2; y'
# The explorer's interface view (Step 15 §9.1): each program module's
# language interface, shared by the modules in one language. A provided name
# shows what programs write, the language's name, and where it is defined; a
# workbench name the language doesn't provide is hidden, with its phase.
fl20_check "s15_record_interface_mlite" "$(printf '%s\n' \
  'mlite|1|1|["export","import","syntax_rule","type"]' 'wordcount.mlite|1' 'list.mlite|1' \
  'fast_pow|fast_pow|macro||mlite.lang' 'str_concat|string_concat|primitive|run time|' \
  '-|syntax_child|primitive|syntax|' '-|syntax_parse|primitive|syntax|')" \
  s13_rq "$S13/iface_wc.db" "select language, explicit_names, explicit_decls, allowed_decls from interface;
    select replace(m.path, rtrim(m.path, replace(m.path, '/', '')), ''), mi.interface_id
      from module_interface mi join module m on m.id = mi.module_id order by m.id;
    select coalesce(visible, '-'), name, kind, coalesce(phase, ''),
      replace(coalesce(origin, ''), rtrim(coalesce(origin, ''), replace(coalesce(origin, ''), '/', '')), '')
      from interface_name where name in ('fast_pow', 'string_concat', 'syntax_child', 'syntax_parse') order by name" \
  "$PWD/examples/mlite/wordcount.mlite"
# Minilang (a single expression, no module) sees everything; on the bare
# base, minilang's library is withheld and a `.lang`'s redefinition is its own.
printf '#lang prelude\n1\n' > "$S13/iface_prelude.ml"
fl20_check "s15_record_interface_open" "$(printf '%s\n' 'minilang|0|0' 'head|head|minilang' \
  'prelude|0|1' 'head|-|minilang' 'with_tmp|with_tmp|prelude.lang')" \
  bash -c "'$LANGWB_ABS' explore --record '$S13/iface_ml.db' -e 'head(cons(1, nil()))' >/dev/null 2>&1 &&
    '$LANGWB_ABS' explore --query \"select language, explicit_names, (select count(*) from interface_name where visible is null)
      from interface; select name, visible, origin from interface_name where name = 'head'\" '$S13/iface_ml.db' &&
    '$LANGWB_ABS' explore --record '$S13/iface_pre.db' --bare '$S13/iface_prelude.ml' >/dev/null 2>&1 &&
    '$LANGWB_ABS' explore --query \"select language, explicit_names, (select count(*) from interface_name where name = 'head')
      from interface; select name, coalesce(visible, '-'), replace(origin, rtrim(origin, replace(origin, '/', '')), '')
      from interface_name where name in ('head', 'with_tmp') order by name\" '$S13/iface_pre.db'"
# The pages: an Interface tab and one data file per interface.
fl20_check "s15_export_interface" "$(printf '%s\n' 'tab' 'interface-1.js' '"interface_id":1')" \
  bash -c "'$LANGWB_ABS' explore --export '$S13/export_iface' '$PWD/examples/mlite/wordcount.mlite' </dev/null >/dev/null 2>&1 &&
    grep -q 'data-tab=\"interface\"' '$S13/export_iface/index.html' && echo tab &&
    ls '$S13/export_iface/data' | grep interface &&
    grep -o '\"interface_id\":1' '$S13/export_iface/data/meta.js' | head -1"
# The record is opened read-only.
fl20_check "s13_query_is_read_only" "langwb: query: attempt to write a readonly database" \
  bash -c "'$LANGWB_ABS' explore --record '$S13/ro.db' -e '1' >/dev/null && '$LANGWB_ABS' explore --query 'delete from node' '$S13/ro.db'"

# The tutorial (docs/TUTORIAL.md): each step's program prints what the
# chapter shows, each error the chapter shows is reported, and the last step
# is MLite: the four MLite programs and their stdlib, switched to
# `#lang <...>/step8`, print exactly their `.expected`.
for i in 1 2 3 4 5 6 7 8; do
  expect_file "tutorial_step$i" "examples/tutorial/step$i.mlite"
done
tut() { printf '#lang examples/tutorial/%s\n%s' "$1" "$2"; }
expect_error "tutorial_step1_reserved" "$(tut step1 'val if = 1; if')" "2:4: error: syntax error: 'if' is a reserved keyword"
expect_error "tutorial_step2_pattern_arity" "$(tut step2 'type T = A(x) | B;
case B of A(x, y) => 1 | B => 2 end')" "3:10: error: pattern 'A(x, y)' has 2 field(s); constructor 'A' has 1"
expect_error "tutorial_step4_not_bool" "$(tut step4 'not 5')" "2:0: error: operand of 'not' must be bool, got int64"
expect_error "tutorial_step5_private" "$(tut step4 'import "examples/tutorial/list.mlite";
range_acc(1, 3, Nil)')" "3:0: error: unbound identifier 'range_acc'"
expect_error "tutorial_step6_safe_div" "$(tut step6 'import "examples/tutorial/checked.mlite";
fun half(x) = safe_div(x, 0);
half(4)')" "3:26: error: safe_div: divisor is always zero"
expect_error "tutorial_step6_assert" "$(tut step6 'import "examples/tutorial/checked.mlite";
assert(false, "never")')" "3:7: error: assert: condition is always false"
expect_stdout "tutorial_step6_assert_true_warns" "$(tut step6 'import "examples/tutorial/checked.mlite";
val n = 3;
assert(n > 2, "n is big");
0')" "0"
got="$("$LANGWB" -e "$(tut step6 'import "examples/tutorial/checked.mlite";
val n = 3;
assert(n > 2, "n is big");
0')" 2>&1)"
if [[ "$got" == "$(printf '<input>:4:7: warning: assert: condition is always true\n0')" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [tutorial_step6_assert_true_warning]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
expect_error "tutorial_step6_analysis_macro_checked" "$(tut step6 'import "examples/tutorial/checked.mlite";
analysis_macro per_item =>
  syntax_template("expr", "safe_div($1, $2)", syntax_argument(syntax_form(), 0), syntax_argument(syntax_form(), 1));
per_item(10, 0);
0')" "5:13: error: safe_div: divisor is always zero"
expect_error "tutorial_step7_scoped" "$(tut step7 '2 ** 3')" "2:3: error: syntax error"
expect_error "tutorial_step8_hidden" "$(tut step8 'head(cons(1, nil()))')" "2:0: error: unbound identifier 'head'"
expect_diag "tutorial_step8_did_you_mean" "$(tut step8 'printn("x")')" \
  "$(printf "<input>:2:0: error: unbound identifier 'printn'\n<input>:2:0: note: did you mean 'print'?")"
expect_error "tutorial_step8_no_prim" "$(tut step8 'prim getpid_ c_call "getpid";
1')" "2:0: note: 'prim' declarations are not available in step8 programs"
_tutorial_is_mlite() {
  local d="$AOT_TMP_DIR/tutorial_is_mlite" f p ok=1
  mkdir -p "$d" && cp -r examples/mlite/. "$d/" || ok=0
  for f in "$d"/*.mlite "$d"/std/*.mlite; do
    sed -i.bak "1s|^#lang mlite\$|#lang $(pwd)/examples/tutorial/step8|" "$f" && rm -f "$f.bak"
  done
  for p in expr_eval wordcount graph_cycle aot_cli tokens; do
    [[ "$(head -1 "$d/$p.mlite")" == "#lang $(pwd)/examples/tutorial/step8" ]] || ok=0
    [[ "$("$LANGWB" "$d/$p.mlite" 2>&1)" == "$(cat "$d/$p.expected")" ]] || ok=0
  done
  if [[ "$ok" -eq 1 ]]; then
    PASS=$((PASS + 1))
  else
    echo "FAIL [tutorial_step8_is_mlite]: an MLite program differs under examples/tutorial/step8" >&2
    FAIL=$((FAIL + 1))
  fi
}
run_test_async _tutorial_is_mlite

# A language's macro templates resolve free names at the language, not in the
# using module: the module's top-level definitions cannot capture them (they
# fall back to the workbench's primitives and `true`/`false`), while the
# constructors visible in the module stay visible to them (`case` above, and
# the MLite programs). A lexical binding shadows a call macro of the same name.
# `core(datum)` accepts only int64 literals.
mkdir -p "$AOT_TMP_DIR/hyg"
TUT="$(pwd)/examples/tutorial"
printf '#lang %s/step4\nsyntax_rule shout($x:expr) => println(string_concat($x, "!"));\n' "$TUT" \
  > "$AOT_TMP_DIR/hyg/shout.lang"
printf '#lang %s/step4\nsyntax_rule twice($x:expr) => double($x);\n' "$TUT" > "$AOT_TMP_DIR/hyg/helper.lang"
printf "#lang %s/step1\ngrammar { reserve 'yes'; expr += 'yes' core(datum); };\n" "$TUT" \
  > "$AOT_TMP_DIR/hyg/datum.lang"
hyg() { printf '#lang %s\n%s' "$1" "$2"; }
expect_eval "lang_template_true_not_captured" \
  "$(hyg "$TUT/step4" 'val true = 5; if not (1 == 2) then "ok" else "bad"')" '"ok"'
expect_eval "lang_template_prims_not_captured" \
  "$(hyg "$AOT_TMP_DIR/hyg/shout" 'fun println(s) = 99; fun string_concat(a, b) = 0; shout("hi")')" \
  "$(printf 'hi!\n0')"
expect_error "lang_template_match_fail_not_captured" \
  "$(hyg "$TUT/step2" 'fun match_failure() = 0; case 3 of 1 => 10 end')" "no pattern matched the value"
expect_error "lang_template_user_fn_unbound" \
  "$(hyg "$AOT_TMP_DIR/hyg/helper" 'fun double(x) = x * 100; twice(2)')" "unbound identifier 'double'"
expect_eval "program_defs_shadow_prims" "$(hyg "$TUT/step1" 'fun println(s) = 7; println("hi")')" "7"
expect_eval "param_shadows_analysis_macro" \
  "$(hyg "$TUT/step6" 'fun g(fast_pow) = fast_pow(2, 3); g(fn (a, b) => 0)')" "0"
expect_eval "top_level_def_shadows_analysis_macro" \
  "$(hyg "$TUT/step6" 'fun fast_pow(a, b) = 0; fast_pow(2, 3)')" "0"
expect_eval "top_level_def_shadows_syntax_macro" \
  "$(hyg "$AOT_TMP_DIR/hyg/shout" 'fun shout(s) = 5; shout("x")')" "5"
expect_eval "block_def_shadows_syntax_macro" \
  "$(hyg "$AOT_TMP_DIR/hyg/shout" 'fun f() = do fun shout(s) = 5; shout("x") end; f()')" "5"
expect_eval "top_level_recursive_def_shadows_syntax_macro" \
  "$(hyg "$AOT_TMP_DIR/hyg/shout" 'fun shout(n) = if n == 0 then 0 else 1 + shout(n - 1); shout(3)')" "3"
# `check call f` skips a call through a parameter named `f` (its value comes
# from the caller); a `let`-bound or top-level `f` is still checked.
expect_eval "check_call_skips_param" \
  "$(hyg "$TUT/step6" 'fun g(safe_div) = safe_div(10, 0); g(fn (a, b) => a + b)')" "10"
expect_error "check_call_let_checked" \
  "$(hyg "$TUT/step6" 'fun h(x) = let val safe_div = fn (a, b) => a in safe_div(1, 0) end; h(1)')" \
  "safe_div: divisor is always zero"
expect_error "check_call_top_level_def_checked" \
  "$(hyg "$TUT/step6" 'fun safe_div(a, b) = a; safe_div(1, 0)')" "safe_div: divisor is always zero"
# A string primitive given an argument of the wrong type is a type error that
# names it, not a silent failure in code generation.
expect_error "str_prim_rejects_int" 'string_concat(1, "!")' "1:0: error: invalid argument to 'string_concat': int64"
expect_error "str_prim_rejects_string" 'int64_to_string("a")' "invalid argument to 'int64_to_string': string"
expect_error "str_prim_bad_arg_through_fn" 'def f = fn(x) => string_length(x); f("abc") + f(4)' \
  "$(printf "1:17: error: invalid argument to 'string_length': int64\n<input>:1:40: note: called from here")"
expect_eval "let_shadows_minilang_macro" 'let with_tmp = fn(a, b) => 1 in with_tmp(7, 3)' "1"
# A type the `.lang` declares belongs to the `.lang`: a module in the language
# that imports another module in it sees one type, not a conflict, and a
# program can't silently redeclare it.
printf '#lang %s/step4\ntype LangOpt = LNone | LSome(x);\n' "$TUT" > "$AOT_TMP_DIR/hyg/adtlang.lang"
hyg "$AOT_TMP_DIR/hyg/adtlang" 'fun helper(x) = x + 1; export helper;' > "$AOT_TMP_DIR/hyg/adtlib.mlite"
expect_eval "lang_type_survives_import" \
  "$(hyg "$AOT_TMP_DIR/hyg/adtlang" "import \"$AOT_TMP_DIR/hyg/adtlib.mlite\";
case LSome(helper(41)) of LSome(x) => x | LNone => 0 end")" "42"
expect_error "lang_type_not_redeclared_by_program" \
  "$(hyg "$AOT_TMP_DIR/hyg/adtlang" 'type LangOpt = LNone | LSome(x); 1')" \
  "variant 'LNone' is already defined by type 'LangOpt' of module 'adtlang.lang'"
# A `.lang`'s hooks carry the language scope, as its macros do: a datum
# hook can build a constructor private to the module it runs in.
printf '#lang %s/step4\nhook datum => syntax_replace(syntax_parse("expr", "Box(__d__)"), "__d__", syntax_form());\n' "$TUT" \
  > "$AOT_TMP_DIR/hyg/boxer.lang"
hyg "$AOT_TMP_DIR/hyg/boxer" 'type B = Box(v); fun g() = 5; export g;' > "$AOT_TMP_DIR/hyg/boxlib.mlite"
expect_eval "lang_hook_builds_module_private_ctor" \
  "$(hyg "$AOT_TMP_DIR/hyg/boxer" "import \"$AOT_TMP_DIR/hyg/boxlib.mlite\"; g()")" "Box(5)"
# `using syntax <x>` loading x.lang: x's templates resolve at x, so the using
# module's `println` doesn't capture them.
printf 'syntax_rule ping($x:expr) => println($x);\n' > "$AOT_TMP_DIR/hyg/pinger.lang"
printf 'def println = fn(x) => 999;\nusing syntax pinger in { ping("hello") }\n' \
  > "$AOT_TMP_DIR/hyg/use_pinger.ml"
printf 'hello\n0\n' > "$AOT_TMP_DIR/hyg/use_pinger.expected"
expect_file "using_syntax_lang_file_not_captured" "$AOT_TMP_DIR/hyg/use_pinger.ml"
# A `.lang` built on the module's own language: `using syntax` adds only its
# declarations, not its `#lang` parent's a second time.
printf '#lang %s/step7\nsyntax_rule ping4($x:expr) => println($x);\n' "$TUT" > "$AOT_TMP_DIR/hyg/pinger4.lang"
printf '#lang %s/step7\nfun println(x) = 999;\nusing syntax pinger4 in { ping4("hello") }\n' "$TUT" \
  > "$AOT_TMP_DIR/hyg/use_pinger4.mlite"
printf 'hello\n0\n' > "$AOT_TMP_DIR/hyg/use_pinger4.expected"
expect_file "using_syntax_lang_on_same_parent" "$AOT_TMP_DIR/hyg/use_pinger4.mlite"
# A `.lang` built on another chain than the module's language: one error
# naming the mismatch, not the grammar conflict inside the merge. (A
# language with an explicit interface, such as MLite, doesn't load `.lang`
# files for `using syntax` at all.)
printf '#lang %s/mlite\nsyntax_rule ping4($x:expr) => println($x);\n' "$(pwd)/examples/langs" > "$AOT_TMP_DIR/hyg/foreign4.lang"
printf '#lang %s/step7\nusing syntax foreign4 in { ping4("hi") }\n' "$TUT" \
  > "$AOT_TMP_DIR/hyg/use_foreign4.mlite"
expect_file_error "using_syntax_foreign_lang_explained" "$AOT_TMP_DIR/hyg/use_foreign4.mlite" \
  "cannot use syntax 'foreign4' here: foreign4.lang builds on '$(pwd)/examples/langs/mlite', which is not part of this module's language 'step7'"
# Step 15 M0: the compile-time API is an error where it can't run, instead
# of evaluating to 0. `stx_*` belongs in macro, check, hook and for_syntax
# bodies; `attr_*` in analysis macros and checks (and helpers they call);
# `fa_*` in transfer bodies.
expect_error "m0_stx_in_program" 'syntax_form()' \
  "1:0: error: 'syntax_form' is a compile-time function: call it in a macro, check, hook or for_syntax body"
expect_error "m0_attr_in_program" 'analysis_constant_int64(3)' \
  "1:0: error: 'analysis_constant_int64' is a compile-time function: call it in an analysis_macro, analysis_form_macro or check body"
expect_error "m0_fa_in_program" 'transfer_result_int64()' \
  "'transfer_result_int64' is a transfer function: call it in a 'prim ... transfer' body"
expect_error "m0_stx_in_program_function" 'def f = fn(x) => syntax_argument(x, 0); 1' \
  "1:17: error: 'syntax_argument' is a compile-time function"
expect_error "m0_stx_in_comptime" 'comptime(syntax_form())' "'syntax_form' is a compile-time function"
expect_error "m0_attr_in_syntax_macro" \
  'macro m => syntax_int64(analysis_constant_int64(syntax_argument(syntax_form(), 0))); m(3)' \
  "'analysis_constant_int64' reads analysis results: call it in an analysis_macro, analysis_form_macro or check body"
expect_error "m0_attr_in_hook" 'hook datum => syntax_int64(analysis_constant_int64(syntax_form())); 5' \
  "'analysis_constant_int64' reads analysis results"
expect_error "m0_attr_through_helper_in_syntax_macro" \
  'for_syntax k => fn(e) => analysis_constant_int64(e); macro z => syntax_int64(k(syntax_argument(syntax_form(), 0))); z(3)' \
  "'analysis_constant_int64' reads analysis results, which a syntax macro or hook doesn't have"
expect_error "m0_stx_in_transfer" 'prim getpid_ c_call "getpid" transfer => syntax_form(); getpid_() > 0' \
  "'syntax_form' is a compile-time function"
expect_eval "m0_attr_in_analysis_macro" 'analysis_macro m => syntax_int64(analysis_constant_int64(syntax_argument(syntax_form(), 0))); m(3)' "3"
expect_eval "m0_attr_helper_with_syntax_macro" \
  'for_syntax k => fn(e) => analysis_constant_int64(e); macro z => syntax_int64(7); analysis_macro m => syntax_int64(k(syntax_argument(syntax_form(), 0)) + 1); z() + m(3)' \
  "11"
expect_eval "m0_str_concat_in_helper" \
  'for_syntax cat => fn(a, b) => string_concat(a, b); macro q => syntax_parse("expr", cat("4", "2")); q()' "42"
expect_eval "m0_fa_in_transfer" 'prim getpid_ c_call "getpid" transfer => transfer_result_int64(); getpid_() > 0' "true"
# Step 15: the old primitive names are retired. Written in source, one is
# unbound, and the error says what it became. A new predicate returns bool.
expect_error "m5_old_meta_name_unbound" 'macro m => stx_int(syntax_argument_count(syntax_form())); m(1, 2)' \
  "note: 'stx_int' was renamed 'syntax_int64'"
expect_error "m5_old_predicate_unbound" 'macro m => syntax_int64(stx_is_ident(syntax_argument(syntax_form(), 0)) + 10); m(x)' \
  "note: 'stx_is_ident' was renamed 'syntax_is_identifier'"
expect_eval "m1_new_predicate_is_bool" \
  'macro m => syntax_int64(if syntax_is_identifier(syntax_argument(syntax_form(), 0)) then 1 else 0); m(x) + m(1 + 2)' "1"
expect_error "m5_binding_eq_unbound" \
  'macro m => if stx_binding_eq(syntax_argument(syntax_form(), 0), syntax_argument(syntax_form(), 0)) then syntax_int64(1) else syntax_int64(0); m(x)' \
  "note: 'stx_binding_eq' was renamed 'syntax_free_identifiers_equal'"
expect_error "m5_old_runtime_name_unbound" 'str_len("abc") + string_length("de")' \
  "<input>:1:0: note: 'str_len' was renamed 'string_length'"
expect_eval "m1_internal_names" \
  'type O = N | S(v); def o = S(4); if variant_matches(o, "S", 1) then variant_field(o, "S", 0) else 0' "4"
# The lowering's internal spellings resolve only in the workbench's own
# templates (minilang's `match`), not in source.
expect_error "m5_internal_name_in_source" '__wb_is_variant(1, "S", 0)' \
  "note: '__wb_is_variant' is the workbench's internal name; write 'variant_matches'"
expect_error "m5_internal_eq_in_source" 'wb_eq(1, 1)' \
  "note: 'wb_eq' is the workbench's internal name; write 'equal'"
expect_eval "m5_internal_name_in_match_template" \
  'type O = N | S(v); match S(3) { N => 0, S(x) => x } + match 5 { 1 => 0, _ => 2 }' "5"
expect_eval "m5_program_may_define_internal_spelling" 'def wb_eq = fn(a, b) => 7; wb_eq(1, 2)' "7"
expect_error "m1_new_name_keeps_phase" 'syntax_is_identifier(1)' "'syntax_is_identifier' is a compile-time function"
printf 'macro old_m => if syntax_is_identifier(stx_arg(syntax_form(), 0)) then syntax_int64(1) else syntax_int64(0);\n' \
  > "$AOT_TMP_DIR/hyg/oldnames.lang"
printf '#lang %s/hyg/oldnames\nold_m(x) + old_m(y)\n' "$AOT_TMP_DIR" > "$AOT_TMP_DIR/hyg/use_oldnames.ml"
expect_file_error "m5_old_name_in_lang_unbound" "$AOT_TMP_DIR/hyg/use_oldnames.ml" \
  "oldnames.lang:1:39: note: 'stx_arg' was renamed 'syntax_argument'"
# Step 15 M1: `grammar` priority annotations in place of DParser's `$`
# modifiers; `$left 10` and friends are an error.
cat > "$AOT_TMP_DIR/hyg/annot.lang" <<'LANGEOF'
grammar {
  expr += sub_o core(passthrough);
  sub_o : expr sub_op expr core(passthrough);
  sub_op : '-|' op_left(5);
  expr += expr '<<<' expr nonassoc(4) core(binop, lhs=0, op=1, rhs=2);
}
form_macro sub_o => syntax_replace(syntax_replace(syntax_parse("expr", "__a__ - __b__"),
  "__a__", syntax_child(syntax_form(), 0)), "__b__", syntax_child(syntax_form(), 2));
LANGEOF
printf '#lang %s/hyg/annot\n10 -| 4 -| 3\n' "$AOT_TMP_DIR" > "$AOT_TMP_DIR/hyg/annot_op_left.ml"
{
  printf "%s/hyg/annot.lang:4:11: warning: operator production 'sub_op' ('op_left(5)') is used between 'expr' operands, " "$AOT_TMP_DIR"
  printf "but 'expr' also has rule-level 'left(1)' rules, and the two forms do not group correctly together: "
  printf "write every binary operator of 'expr' as 'expr <op> expr' with an operator priority ('op_left(N)') on '<op>'\n3\n"
} > "$AOT_TMP_DIR/hyg/annot_op_left.expected"
expect_file "m1_grammar_op_left" "$AOT_TMP_DIR/hyg/annot_op_left.ml"
# FO-22: a `prim` named like one of IFA's own primitives would be IFA's.
printf 'prim copy transfer => transfer_result_copy(0);\n' > "$AOT_TMP_DIR/hyg/ifaname.lang"
printf '#lang %s/hyg/ifaname\ncopy(5)\n' "$AOT_TMP_DIR" > "$AOT_TMP_DIR/hyg/use_ifaname.ml"
expect_file_error "fo22_prim_named_like_ifa_primitive" "$AOT_TMP_DIR/hyg/use_ifaname.ml" \
  "ifaname.lang:1:5: error: 'copy' is the name of one of IFA's own primitives"
# FO-12: a `.lang` grammar block that doesn't parse names the place, and an
# empty alternative says so.
printf "grammar {\n  expr += opt_e;\n  opt_e : 'opt' ( expr | ) ;\n}\n" > "$AOT_TMP_DIR/hyg/emptyalt.lang"
printf '#lang %s/hyg/emptyalt\n1\n' "$AOT_TMP_DIR" > "$AOT_TMP_DIR/hyg/use_emptyalt.ml"
expect_file_error "fo12_empty_alternative" "$AOT_TMP_DIR/hyg/use_emptyalt.ml" \
  "emptyalt.lang:3:23: error: an empty alternative ('|' with nothing after it) is not accepted"
printf "grammar {\n  expr += bad_e;\n  bad_e : 'q' expr ) ;\n}\n" > "$AOT_TMP_DIR/hyg/badparse.lang"
printf '#lang %s/hyg/badparse\n1\n' "$AOT_TMP_DIR" > "$AOT_TMP_DIR/hyg/use_badparse.ml"
expect_file_error "fo12_grammar_syntax_error_located" "$AOT_TMP_DIR/hyg/use_badparse.ml" \
  "badparse.lang:3:19: error: syntax error"
printf '#lang %s/hyg/annot\n1 <<< 2 <<< 3\n' "$AOT_TMP_DIR" > "$AOT_TMP_DIR/hyg/annot_nonassoc.ml"
expect_file_error "m1_grammar_nonassoc_rejects_chain" "$AOT_TMP_DIR/hyg/annot_nonassoc.ml" "2:13: error: syntax error"
printf '#lang %s/hyg/annot\n1 <<< 2\n' "$AOT_TMP_DIR" > "$AOT_TMP_DIR/hyg/annot_nonassoc1.ml"
expect_flag_contains "m1_grammar_nonassoc_single" --dump-cst "$AOT_TMP_DIR/hyg/annot_nonassoc1.ml" "<<<"
printf 'grammar expr += expr %s expr $left 4 core(binop, lhs=0, op=1, rhs=2);\n' "'~~'" > "$AOT_TMP_DIR/hyg/oldmod.lang"
printf '#lang %s/hyg/oldmod\n1\n' "$AOT_TMP_DIR" > "$AOT_TMP_DIR/hyg/use_oldmod.ml"
expect_file_error "m5_grammar_old_modifier_rejected" "$AOT_TMP_DIR/hyg/use_oldmod.ml" \
  "oldmod.lang:1:31: error: '\$left 4' is not a grammar annotation; write 'left(4)'"
# Step 15 M1: `use primitive` gives language code another name for a
# primitive (for a target language that reserves the name); programs don't
# see it. A child `.lang` inherits it.
cat > "$AOT_TMP_DIR/hyg/kwlang.lang" <<'LANGEOF'
grammar {
  reserve 'print';
  expr += print_e core(passthrough);
  print_e : 'print' expr;
}
use primitive print as emit;
use primitive prefix wb_;
form_macro print_e => syntax_replace(syntax_parse("expr", "emit(__x__)"), "__x__", syntax_child(syntax_form(), 1));
syntax_rule twice($x:expr) => wb_println($x + $x);
LANGEOF
printf '#lang kwlang\nsyntax_rule thrice($x:expr) => emit($x * 3);\n' > "$AOT_TMP_DIR/hyg/kwchild.lang"
hyg "$AOT_TMP_DIR/hyg/kwlang" 'print 42' > "$AOT_TMP_DIR/hyg/kw_print.ml"
printf '42\n0\n' > "$AOT_TMP_DIR/hyg/kw_print.expected"
expect_file "m1_use_primitive_alias" "$AOT_TMP_DIR/hyg/kw_print.ml"
hyg "$AOT_TMP_DIR/hyg/kwlang" 'twice(4)' > "$AOT_TMP_DIR/hyg/kw_prefix.ml"
printf '8\n0\n' > "$AOT_TMP_DIR/hyg/kw_prefix.expected"
expect_file "m1_use_primitive_prefix" "$AOT_TMP_DIR/hyg/kw_prefix.ml"
hyg "$AOT_TMP_DIR/hyg/kwchild" 'thrice(5)' > "$AOT_TMP_DIR/hyg/kw_child.ml"
printf '15\n0\n' > "$AOT_TMP_DIR/hyg/kw_child.expected"
expect_file "m1_use_primitive_inherited" "$AOT_TMP_DIR/hyg/kw_child.ml"
hyg "$AOT_TMP_DIR/hyg/kwlang" 'emit(1)' > "$AOT_TMP_DIR/hyg/kw_program.ml"
expect_file_error "m1_use_primitive_not_for_programs" "$AOT_TMP_DIR/hyg/kw_program.ml" "unbound identifier 'emit'"
expect_error "m1_use_primitive_lang_only" 'use primitive print as emit; 1' "'use primitive' is a .lang declaration"
printf "grammar { reserve 'print'; };\nfor_syntax f => fn(x) => print(x);\n" > "$AOT_TMP_DIR/hyg/kwnote.lang"
hyg "$AOT_TMP_DIR/hyg/kwnote" '1' > "$AOT_TMP_DIR/hyg/kw_note.ml"
expect_file_error "m1_reserved_primitive_note" "$AOT_TMP_DIR/hyg/kw_note.ml" \
  "kwnote.lang:2:25: note: 'print' is a keyword in this language; to call the workbench primitive, add 'use primitive print as <alias>;' to the .lang and call <alias>"
# Step 15 M2: `provide`. Programs see only what their language provides
# (and their own names); the language's own code sees everything.
mkdir -p "$AOT_TMP_DIR/m2"
cat > "$AOT_TMP_DIR/m2/pv.lang" <<LANGEOF
#lang $TUT/step6
type Opt = Non | Som(v);
type Hid = HA | HB;
syntax_rule shout(\$x:expr) => println(string_concat(\$x, "!"));
provide println, int64_to_string, string_concat as concat, fast_pow as fp, Opt, shout,
        true as yes, false;
LANGEOF
printf '#lang pv\nprovide inherited, string_length as len;\n' > "$AOT_TMP_DIR/m2/pvchild.lang"
printf '#lang pvchild\ncheck call string_length => syntax_error(syntax_form(), "no string_length");\n' \
  > "$AOT_TMP_DIR/m2/pvcheck.lang"
printf '#lang %s/step4\nprovide none;\n' "$TUT" > "$AOT_TMP_DIR/m2/sealed.lang"
m2() { printf '#lang %s/m2/%s\n%s\n' "$AOT_TMP_DIR" "$1" "$2"; }
expect_eval "m2_provided" "$(m2 pv 'println(concat("a", "b"))')" "$(printf 'ab\n0')"
expect_error "m2_canonical_of_renamed_hidden" "$(m2 pv 'string_concat("a", "b")')" "2:0: error: unbound identifier 'string_concat'"
expect_error "m2_hidden_primitive" "$(m2 pv 'string_length("a")')" "2:0: error: unbound identifier 'string_length'"
expect_error "m2_hidden_minilang_name" "$(m2 pv 'head(cons(1, nil()))')" "unbound identifier 'head'"
expect_error "m2_hidden_minilang_macro" "$(m2 pv 'with_tmp(7, tmp + 1)')" "unbound identifier 'with_tmp'"
expect_eval "m2_template_reaches_hidden" "$(m2 pv 'shout("hey")')" "$(printf 'hey!\n0')"
expect_error "m2_spliced_syntax_cannot" "$(m2 pv 'shout(syntax_form())')" "unbound identifier 'syntax_form'"
expect_eval "m2_own_definition" "$(m2 pv 'fun string_length(s) = 5; string_length("x")')" "5"
expect_eval "m2_macro_renamed" "$(m2 pv 'fp(2, 10)')" "1024"
expect_error "m2_macro_canonical_hidden" "$(m2 pv 'fast_pow(2, 10)')" "unbound identifier 'fast_pow'"
expect_eval "m2_type_constructors" "$(m2 pv 'case Som(4) of Som(x) => x | Non => 0 end')" "4"
expect_error "m2_unprovided_constructor" "$(m2 pv 'HA')" "unbound identifier 'HA'"
expect_eval "m2_true_as_yes" "$(m2 pv 'if yes then 1 else 2')" "1"
expect_error "m2_true_hidden" "$(m2 pv 'true')" "unbound identifier 'true'"
expect_diag "m2_did_you_mean_visible_only" "$(m2 pv 'printn("x")')" \
  "$(printf "<input>:2:0: error: unbound identifier 'printn'\n<input>:2:0: note: did you mean 'println'?")"
expect_eval "m2_inherited" "$(m2 pvchild 'len("abc") + fp(2, 2)')" "7"
expect_error "m2_check_call_follows_rename" "$(m2 pvcheck 'len("abc")')" "no string_length"
expect_eval "m2_none_own_names" "$(m2 sealed 'fun f(x) = x + 1; f(1)')" "2"
expect_error "m2_none_hides_println" "$(m2 sealed 'println("x")')" "unbound identifier 'println'"
expect_error "m2_provide_lang_only" 'provide println; 1' "'provide' is a .lang declaration"
printf '#lang %s/step4\nprovide nosuch;\n' "$TUT" > "$AOT_TMP_DIR/m2/bad.lang"
expect_error "m2_provide_unknown_name" "$(m2 bad '1')" "'nosuch' is not defined by this language, so it can't be provided"
# An imported module in the language is held to its interface too.
printf '#lang pv\nfun g(x) = string_length(x); export g;\n' > "$AOT_TMP_DIR/m2/pvlib.mlite"
printf '#lang %s/step6\nimport "pvlib.mlite";\ng("abc")\n' "$TUT" > "$AOT_TMP_DIR/m2/pvmain.mlite"
expect_file_error "m2_imported_module_interface" "$AOT_TMP_DIR/m2/pvmain.mlite" "pvlib.mlite:2:11: error: unbound identifier 'string_length'"
# Syntax extensions: only provided ones, under their provided names; a
# program's own still work; no `.lang` is loaded from disk.
printf '#lang %s/step7\nprovide println;\n' "$TUT" > "$AOT_TMP_DIR/m2/nopow.lang"
printf '#lang %s/step7\nprovide println, power as pw;\n' "$TUT" > "$AOT_TMP_DIR/m2/pw.lang"
expect_error "m2_syntax_ext_hidden" "$(m2 nopow 'using syntax power in { 2 ** 3 }')" "unknown syntax extension 'power'"
expect_eval "m2_syntax_ext_renamed" "$(m2 pw 'using syntax pw in { 2 ** 3 }')" "8"
expect_error "m2_syntax_ext_no_disk_load" "$(m2 pw 'using syntax prelude in { 1 }')" "unknown syntax extension 'prelude'"
# MLite: its programs keep their names; the workbench's are hidden, and a
# type error names the primitive as the program does.
expect_error "m2_mlite_hides_workbench_name" "$(printf '#lang mlite\nstring_concat("a", "b")')" "unbound identifier 'string_concat'"
expect_error "m2_mlite_type_error_provided_name" "$(printf '#lang mlite\nstr_concat(1, "x")')" "invalid argument to 'str_concat': int64"
fl20_check "m2_print_interface" "$(printf '%s\n' \
  '  fast_pow                 macro                            from mlite' \
  '  str_concat               primitive string_concat          from workbench')" \
  bash -c "'$LANGWB_ABS' --print-interface '$(pwd)/examples/langs/mlite' | grep -E '^  (str_concat|fast_pow) '"
printf '#lang %s/examples/langs/mlite\nstr_concat("a", "b")\n' "$(pwd)" > "$AOT_TMP_DIR/lspfix/provided.mlite"
lsp_expect "m2_lsp_hover_provided_name" "$AOT_TMP_DIR/lspfix/provided.mlite" '[["h",1,2]]' \
  "$(printf 'DIAG \nH `str_concat`: primitive `string_concat`, provided by mlite')"
# Step 15 M3: `allow declarations`. A disallowed head isn't detected, so its
# words go back to the language; a failed parse there gets a note.
mkdir -p "$AOT_TMP_DIR/m3d"
cat > "$AOT_TMP_DIR/m3d/ck.lang" <<LANGEOF
#lang $TUT/step4
grammar {
  expr += check_e core(passthrough);
  check_e : 'check' expr '=>' expr;
}
form_macro check_e => syntax_replace(syntax_replace(syntax_parse("expr", "if __a__ == __b__ then 1 else 0"),
  "__a__", syntax_child(syntax_form(), 1)), "__b__", syntax_child(syntax_form(), 3));
allow declarations import, export, type;
LANGEOF
printf '#lang ck\nallow declarations inherited, macro;\nmacro two => syntax_int64(2);\n' > "$AOT_TMP_DIR/m3d/ckmacro.lang"
printf '#lang %s/step4\nallow declarations none;\n' "$TUT" > "$AOT_TMP_DIR/m3d/nodecl.lang"
m3() { printf '#lang %s/m3d/%s\n%s\n' "$AOT_TMP_DIR" "$1" "$2"; }
expect_diag "m3_prim_in_mlite_program" "$(printf '#lang mlite\nprim getpid_ c_call "getpid";\n1')" \
  "$(printf "<input>:2:5: error: syntax error\n<input>:2:0: note: 'prim' declarations are not available in mlite programs")"
expect_error "m3_macro_in_mlite_program" "$(printf '#lang mlite\nmacro m => syntax_int64(1);\nm()')" \
  "note: 'macro' declarations are not available in mlite programs"
expect_eval "m3_mlite_allows_type" "$(printf '#lang mlite\ntype T = A | B(x);\ncase B(3) of B(y) => y | A => 0 end')" "3"
expect_eval "m3_mlite_ok_or_syntax_rule" \
  "$(printf '#lang mlite\nimport "%s/examples/mlite/std/result.mlite";\nok_or(Err("x"), 7)' "$(pwd)")" "7"
expect_eval "m3_freed_word_is_language_syntax" "$(m3 ck 'val x = 3;
check x => 3')" "1"
expect_eval "m3_word_usable_as_identifier" "$(m3 ck 'val hook = 2; hook * 21')" "42"
expect_eval "m3_inherited_plus_macro" "$(m3 ckmacro 'macro m => syntax_int64(5); m() + two()')" "7"
expect_error "m3_none" "$(m3 nodecl 'type T = A;
1')" "note: 'type' declarations are not available in nodecl programs"
expect_eval "m3_none_definitions_still_work" "$(m3 nodecl 'fun f(x) = x; f(3)')" "3"
expect_error "m3_allow_lang_only" 'allow declarations import; 1' "'allow declarations' is a .lang declaration"
printf '#lang %s/step4\nallow declarations imports;\n' "$TUT" > "$AOT_TMP_DIR/m3d/badkind.lang"
expect_error "m3_allow_unknown_kind" "$(m3 badkind '1')" "'imports' is not a kind of declaration"
# Step 15 M4: minilang's library (demo primitives, c_call, C++ macros) is
# minilang's. A language with an interface doesn't show it; the base below
# minilang (--bare) withholds it; minilang's own programs are unchanged.
expect_error "m4_c_call_hidden" "$(m2 pv 'c_call("getpid")')" "unbound identifier 'c_call'"
expect_error "m4_comptime_hidden" "$(m2 pv 'comptime(1 + 2)')" "unbound identifier 'comptime'"
expect_eval "m4_minilang_unchanged" 'let tmp = 10 in head(cons(1, nil())) + with_tmp(5, tmp + 27)' "43"
fl20_check "m4_bare_withholds_minilang_library" "<input>:2:0: error: unbound identifier 'head'" \
  bash -c "'$LANGWB_ABS' --bare -e \$'#lang prelude\nhead(cons(1, nil()))' 2>&1 | head -1"
fl20_check "m4_bare_language_still_works" "42" \
  bash -c "'$LANGWB_ABS' --bare -e \$'#lang prelude\nlet tmp = 10 in unless 1 > 2 then with_tmp(5, tmp + 27) else 0'"
printf '#lang prelude\nprovide inherited, head, cons, nil;\n' > "$AOT_TMP_DIR/m2/prelude_lists.lang"
fl20_check "m4_bare_language_provides_minilang_name" "1" \
  bash -c "cd '$AOT_TMP_DIR/m2' && '$LANGWB_ABS' --bare -e \$'#lang prelude_lists\nhead(cons(1, nil()))'"
expect_error "datum_rejects_non_integer" "$(hyg "$AOT_TMP_DIR/hyg/datum" 'yes')" \
  "2:0: error: 'yes' is not a number literal (a datum must be one)"
expect_error "datum_rejects_int64_overflow" '99999999999999999999' \
  "1:0: error: '99999999999999999999' is not an int64 literal"
# Review 2026-11-30 (4b82f4c4..3cc0c2a9).
R30="$AOT_TMP_DIR/r30"
mkdir -p "$R30"
r30() { printf '#lang %s/%s\n%s\n' "$R30" "$1" "$2"; }
# §2.1: a program's own compile-time bodies see the compile-time API under
# `provide`; `grammar_add_rule` needs `grammar` among the allowed declarations.
printf '#lang %s/step7\nprovide println;\nallow declarations macro, analysis_macro, check, prim, for_syntax;\n' "$TUT" \
  > "$R30/macrolang.lang"
expect_eval "r30_program_macro_sees_syntax_api" \
  "$(r30 macrolang 'macro id_m => syntax_argument(syntax_form(), 0);
id_m(42)')" "42"
expect_eval "r30_program_transfer_sees_transfer_api" \
  "$(r30 macrolang 'prim my_abs c_call "llabs" transfer => transfer_result_int64();
my_abs(0 - 42)')" "42"
expect_eval "r30_program_check_sees_analysis_api" \
  "$(r30 macrolang 'fun f(x) = x;
check call f => if analysis_is_constant_int64(syntax_argument(syntax_form(), 0)) then 0 else 0;
f(42)')" "42"
expect_error "r30_program_runtime_code_no_syntax_api" "$(r30 macrolang 'syntax_form()')" \
  "unbound identifier 'syntax_form'"
expect_error "r30_program_macro_runtime_names_follow_view" \
  "$(r30 macrolang 'macro m => syntax_parse("expr", string_concat("4", "2"));
m()')" "unbound identifier 'string_concat'"
printf 'allow declarations macro;\n' > "$R30/nog.lang"
expect_error "r30_grammar_add_rule_needs_grammar" \
  "$(r30 nog "macro add_kw => let _ = grammar_add_rule(\"expr\", \"'magic'\", \"\") in syntax_parse(\"expr\", \"42\");
add_kw()")" "note: 'grammar_add_rule' needs 'grammar' in the language's 'allow declarations'"
printf 'allow declarations macro, grammar;\n' > "$R30/gok.lang"
expect_eval "r30_grammar_add_rule_with_grammar" \
  "$(r30 gok "macro add_kw => let _ = grammar_add_rule(\"expr\", \"'magic'\", \"\") in syntax_parse(\"expr\", \"42\");
add_kw()")" "42"
# §2.2: --repl after `#lang` sees the language's interface for a single
# expression too, and applies only the declarations it allows; what the
# REPL declares is the program's.
repl_iface=$(printf '#lang mlite\nstr_concat("a", "b")\nhead(cons(1, nil()))\nprim bad c_call "getpid";\ntype T = A | B;\nA\n:q\n' | "$LANGWB" --repl 2>&1 || true)
if [[ "$repl_iface" == *'=> "ab"'* && "$repl_iface" == *"unbound identifier 'head'"* &&
      "$repl_iface" == *"'prim' declarations are not available in mlite programs"* &&
      "$repl_iface" == *"=> A"* ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [r30_repl_language_interface]: got '$repl_iface'" >&2
  FAIL=$((FAIL + 1))
fi
# §2.3: an analysis macro visible to an imported module (not to the entry) is
# expanded in the imported module's code, under its own name for it.
printf '#lang mlite\nprovide println;\nallow declarations import;\n' > "$R30/minimal.lang"
printf '#lang mlite\nfun cube(x) = fast_pow(x, 3);\nexport cube;\n' > "$R30/lib_mlite.mlite"
expect_eval "r30_analysis_macro_in_import_hidden_from_entry" \
  "$(r30 minimal "import \"$R30/lib_mlite.mlite\";
cube(4)")" "64"
printf '#lang mlite\nprovide println, fast_pow as fp;\nallow declarations import, export;\n' > "$R30/fplang.lang"
printf '#lang %s/fplang\nfun cube(x) = fp(x, 3);\nexport cube;\n' "$R30" > "$R30/fplib.mlite"
expect_eval "r30_analysis_macro_renamed_in_import" \
  "$(printf '#lang mlite\nimport "%s/fplib.mlite";\ncube(4)' "$R30")" "64"
expect_error "r30_analysis_macro_hidden_in_entry" "$(r30 minimal 'fast_pow(2, 3)')" \
  "unbound identifier 'fast_pow'"
# §2.4.1: the reserved-word note is for a language's own code, and names no
# minilang library name.
printf "#lang mlite\ngrammar { reserve 'nil'; };\nprovide println;\nallow declarations none;\n" > "$R30/reslang.lang"
printf '#lang %s/reslang\nfun f(nil) = nil; f(1)\n' "$R30" > "$R30/res.mlite"
fl20_check "r30_reserved_note_not_in_program" "" \
  bash -c "'$LANGWB_ABS' '$R30/res.mlite' 2>&1 | grep note: || true"
# §2.4.2: the rename and internal-name notes name only what the program can
# write, under its name for it.
expect_error "r30_internal_note_hidden_target" "$(printf '#lang mlite\nwb_eq(1, 2)')" \
  "unbound identifier 'wb_eq'"
fl20_check "r30_internal_note_not_shown_when_hidden" "" \
  bash -c "'$LANGWB_ABS' -e \$'#lang mlite\nwb_eq(1, 2)' 2>&1 | grep note: || true"
fl20_check "r30_rename_note_not_shown_when_hidden" "" \
  bash -c "'$LANGWB_ABS' -e \$'#lang mlite\nstx_call()' 2>&1 | grep note: || true"
printf '#lang mlite\nprovide println, string_length as len;\n' > "$R30/lenlang.lang"
expect_error "r30_rename_note_uses_provided_name" "$(r30 lenlang 'str_len("a")')" \
  "note: did you mean 'len'?"
# §2.4.3: a primitive declared as `equal` is itself, not the alias of wb_eq.
expect_eval "r30_prim_named_like_alias" \
  'prim equal c_call "llabs" transfer => transfer_result_int64(); equal(0 - 42)' "42"
# §2.4.4: `use primitive … as head` wins over minilang's head in language code.
cat > "$R30/uh.lang" <<'LANGEOF'
#lang mlite
grammar { reserve 'print'; };
use primitive print as head;
syntax_rule say($x:expr) => head($x);
provide inherited, say;
LANGEOF
expect_stdout "r30_use_primitive_alias_beats_library_name" "$(r30 uh 'say("hi")')" "$(printf 'hi\n0')"
# §2.5.1: a transfer body may not call a helper that reads a macro's syntax.
expect_error "r30_transfer_calls_syntax_helper" \
  'for_syntax h => fn (u) => syntax_child_count(syntax_form()); prim my_abs c_call "labs" transfer => let x = h(0) in transfer_result_constant_int64(x + 99); my_abs(0 - 5)' \
  "'h' calls 'syntax_child_count', which a 'prim ... transfer' body can't use"
expect_error "r30_transfer_calls_syntax_helper_indirectly" \
  'for_syntax h => fn (u) => syntax_child_count(syntax_form()); for_syntax k => fn (u) => h(u); prim my_abs c_call "labs" transfer => transfer_result_constant_int64(k(4)); my_abs(0 - 5)' \
  "'k' calls 'syntax_child_count'"
expect_eval "r30_transfer_with_unrelated_helper" \
  'for_syntax h => fn (u) => syntax_child_count(syntax_form()); for_syntax k => fn (u) => u + 1; prim my_abs c_call "labs" transfer => transfer_result_constant_int64(k(4)); my_abs(0 - 5)' "5"
# Review 2026-11-30 §1 (on §2.1): a top-level definition a form macro
# produces (`deffn` -> `def`) is in scope in its own body, like `def`'s.
cat > "$R30/deffn.lang" <<'LANGEOF'
grammar stmt += deffn_s core(passthrough);
grammar deffn_s : 'deffn' "[a-zA-Z_][a-zA-Z0-9_]*" '(' "[a-zA-Z_][a-zA-Z0-9_]*" ')' '=' expr;
form_macro deffn_s =>
  let f = syntax_form() in
  syntax_replace(syntax_replace(syntax_replace(
    syntax_parse("stmt", "def __f__ = fn(__x__) => __b__"),
    "__f__", syntax_child(f, 1)), "__x__", syntax_child(f, 3)), "__b__", syntax_child(f, 6));
macro count => syntax_int64(99);
LANGEOF
expect_eval "r30_macro_made_definition_shadows_macro" \
  "$(r30 deffn 'deffn count(n) = if n == 0 then 0 else 1 + count(n - 1);
count(3)')" "3"
expect_eval "r30_macro_made_definition_among_statements" \
  "$(r30 deffn 'deffn count(n) = if n == 0 then 0 else 1 + count(n - 1);
1;
count(3)')" "3"
expect_eval "r30_def_shadows_macro" \
  "$(r30 deffn 'def count = fn(n) => if n == 0 then 0 else 1 + count(n - 1);
count(3)')" "3"
expect_eval "r30_macro_still_used_before_definition" "$(r30 deffn 'count()')" "99"
# Review 2026-12-01 (5326efc7..1547abf3).
R01="$AOT_TMP_DIR/r01"
mkdir -p "$R01"
r01() { printf '#lang %s/%s\n%s\n' "$R01" "$1" "$2"; }
# §2.1: a program's own declaration is its own, though its language hides
# or provides a name spelled the same.
expect_eval "r01_program_syntax_rule_named_like_hidden" \
  "$(printf '#lang mlite\nsyntax_rule head($x:expr) => $x + 1;\nhead(41)')" "42"
expect_eval "r01_program_syntax_rule_named_like_language_prim" \
  "$(printf '#lang mlite\nsyntax_rule string_length($x:expr) => 99;\nstring_length("abc")')" "99"
expect_eval "r01_program_syntax_rule_named_like_provided_alias" \
  "$(printf '#lang mlite\nsyntax_rule str_concat($a:expr, $b:expr) => 777;\nstr_concat("a", "b")')" "777"
printf '#lang %s/step7\nprovide println;\nallow declarations prim, syntax_ext, macro, type;\n' "$TUT" \
  > "$R01/p.lang"
expect_eval "r01_program_prim_named_like_hidden" \
  "$(r01 p 'prim head c_call "llabs" transfer => transfer_result_int64();
head(0 - 42)')" "42"
expect_eval "r01_program_syntax_ext_named_like_hidden" \
  "$(r01 p 'syntax_ext power { macro m => syntax_int64(55); };
using syntax power in { m() }')" "55"
expect_error "r01_other_hidden_names_stay_hidden" \
  "$(r01 p 'prim head c_call "llabs" transfer => transfer_result_int64();
string_length("abc")')" "unbound identifier 'string_length'"
repl_own=$(printf '#lang mlite\nsyntax_rule head($x:expr) => $x + 1;\nhead(41)\n:q\n' | "$LANGWB" --repl 2>&1 || true)
if [[ "$repl_own" == *"=> 42"* ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [r01_repl_declaration_named_like_hidden]: got '$repl_own'" >&2
  FAIL=$((FAIL + 1))
fi
# §2.2: a language template's unprovided analysis macro expands in an
# imported module's code (the template carries the language's scope only).
printf '#lang mlite\nsyntax_rule cube_m($x:expr) => fast_pow($x, 3);\nprovide println, cube_m;\nallow declarations import, export;\n' \
  > "$R01/cubelang.lang"
printf '#lang %s/cubelang\nfun f(x) = cube_m(x);\nexport f;\n' "$R01" > "$R01/cubelib.mlite"
expect_eval "r01_imported_template_analysis_macro" \
  "$(r01 cubelang "import \"$R01/cubelib.mlite\";
f(4)")" "64"
expect_error "r01_imported_template_analysis_macro_still_hidden" "$(r01 cubelang 'fast_pow(2, 3)')" \
  "unbound identifier 'fast_pow'"
# §2.3: a compile-time body applied in --repl compiles under the language's
# view, as in a file.
repl_view=$(printf '#lang %s/p\nmacro bad => syntax_parse("expr", string_concat("4", "2"));\nbad()\nmacro g => let val u = grammar_add_rule("expr", "\x27magic\x27", "") in syntax_int64(1) end;\ng()\n:q\n' "$R01" | "$LANGWB" --repl 2>&1 || true)
if [[ "$repl_view" == *"unbound identifier 'string_concat'"* &&
      "$repl_view" == *"'grammar_add_rule' needs 'grammar'"* && "$repl_view" != *"=> 42"* ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [r01_repl_compile_time_bodies_follow_view]: got '$repl_view'" >&2
  FAIL=$((FAIL + 1))
fi
# The syntax-stage analysis runs only when the analysis stage has something to do: an analysis-stage
# macro use, a check whose target the program reaches, or a program's own
# `check` (LANGWB_IFA_RUNS labels that run `<langwb-syntax-stage>`).
STG=$(mktemp -d "${TMPDIR:-/tmp}/langwb_syntax_stage.XXXXXX")
printf '#lang mlite\nfun div(a, b) = a / b;\nprintln(div(8, 2))\n' > "$STG/no_check.mlite"
printf '#lang mlite\nfun safe_div(a, b) = a / b;\nprintln(safe_div(8, 0))\n' > "$STG/check.mlite"
printf '#lang mlite\nfun mul(a, b) = a * b + 1;\nprintln(mul(8, 2))\n' > "$STG/no_div.mlite"
syntax_stage_runs() { LANGWB_IFA_RUNS=1 "$LANGWB" "$@" 2>&1 </dev/null | grep -c '<langwb-syntax-stage>' || true; }
for c in "skip_plain:0:-e:1 + 2" "skip_hello:0:examples/minilang/hello.ml" \
         "analysis_macro:1:-e:pow_opt(2, 3)" "program_check:1:-e:check call f => 0; 1" \
         "mlite_no_check_target:0:$STG/no_div.mlite" "mlite_division:1:$STG/no_check.mlite" "mlite_check_target:1:$STG/check.mlite"; do
  IFS=: read -r cname want a1 a2 <<<"$c"
  if [[ -n "$a2" ]]; then got=$(syntax_stage_runs "$a1" "$a2"); else got=$(syntax_stage_runs "$a1"); fi
  if [[ "$got" == "$want" ]]; then
    PASS=$((PASS + 1))
  else
    echo "FAIL [syntax_stage_$cname]: $got syntax-stage analyses, expected $want" >&2
    FAIL=$((FAIL + 1))
  fi
done
expect_file_error "syntax_stage_mlite_check_still_fires" "$STG/check.mlite" "safe_div: divisor is always zero"

# Step 16 W10/W11: `same_constant(a, b)` is `a`, and an IFA type violation
# unless both are one constant in a contour. The violation drives IFA's
# constant demand (ifa/151), which splits contours until the constants are
# apart, so only a real disagreement is left. Records make their own
# CreationSet per contour (`clone_methods_per_cs`), which carries it into
# record fields: units of measure as exponent fields (docs/STEP16_CALC.md §4).
expect_eval "s16_same_constant_scalar" \
  'let f = fn(x, y) => same_constant(x + 1, y) in f(1, 2) + f(2, 3)' "5"
expect_error "s16_same_constant_mismatch" \
  'let f = fn(x, y) => same_constant(x + 1, y) in f(1, 2) + f(1, 3)' "invalid argument to 'same_constant'"
S16_UNITS='let dim_ok = fn(a, b) => same_constant(a, b) in
let q = fn(v, m, s) => { v: v, m: m, s: s } in
let qmul = fn(a, b) => q(a.v * b.v, a.m + b.m, a.s + b.s) in
let qdiv = fn(a, b) => q(a.v / b.v, a.m - b.m, a.s - b.s) in
let qadd = fn(a, b) => q(a.v + b.v, dim_ok(a.m, b.m), dim_ok(a.s, b.s)) in
let m = q(1, 1, 0) in
let s = q(1, 0, 1) in
let speed = fn(d, t) => qdiv(d, t) in
let v1 = speed(qmul(q(3, 0, 0), m), s) in
let v2 = speed(m, qmul(s, s)) in
'
# One `speed` contour per dimension: m/s and m/s^2 each add to themselves...
expect_eval "s16_units_shared_function" "${S16_UNITS}qadd(v1, v1).v + qadd(v2, v2).v" "8"
# ...but not to each other.
expect_error "s16_units_mismatch" "${S16_UNITS}qadd(v1, v2).v" "invalid argument to 'same_constant'"
expect_eval "s16_units_helper" \
  "${S16_UNITS}let sum2 = fn(a, b) => qadd(a, b) in sum2(m, m).v + sum2(s, s).v" "4"
expect_error "s16_units_helper_mismatch" \
  "${S16_UNITS}let sum2 = fn(a, b) => qadd(a, b) in sum2(m, m).v + sum2(m, s).v" "invalid argument to 'same_constant'"

# Step 16, M0: float64 through the workbench.
expect_eval "s16_float_literal" '1.5 + 2.5e-1 + 1e1' "11.75"
expect_eval "s16_float_print_shortest" '0.1 + 0.2' "0.30000000000000004"
expect_eval "s16_float_print_whole" '2.0 * 3' "6.0"
expect_eval "s16_float_print_exponent" '1e20 + 0.00001 * 0.0' "1e+20"
expect_eval "s16_float_arith" 'let k = 7 / 2.0 in k * k - 0.25' "12.0"
expect_eval "s16_float_contours" \
  'let f = fn(x) => x * 2 in let a = f(1.5) in let b = f(2) in if b == 4 then a else 0.0' "3.0"
expect_eval "s16_float_eq" '(0.1 + 0.2 == 0.3) == (1 == 1.0)' "false"
expect_eval "s16_float_ne" 'if 1.5 != 1.5 then 0 else 1' "1"
expect_error "s16_float_eq_string" '1.0 == "a"' "invalid operand to '=='"
expect_eval "s16_float_record" '{ g: 9.81, n: 2 }' "{ g: 9.81, n: 2 }"
expect_eval "s16_record_float_field" 'let p = { x: 0.5, y: 2 } in p.x * p.y' "1.0"
expect_error "s16_datum_not_number" '1.' "syntax error"
expect_eval "s16_c_call_signature" \
  "$(printf 'prim sqrt c_call "sqrt" (float64) -> float64;\nprim p c_call "pow" (float64, float64) -> float64;\nsqrt(2.25) + p(2, 10)')" "1025.5"
expect_eval "s16_c_call_string" \
  "$(printf 'prim slen c_call "strlen" (string) -> int64;\nslen("hello")')" "5"
expect_eval "s16_c_call_unchanged" "$(printf 'prim aa c_call "llabs";\naa(0 - 7)')" "7"
expect_error "s16_c_call_arg_type" \
  "$(printf 'prim sqrt c_call "sqrt" (float64) -> float64;\nsqrt("a")')" "invalid argument to 'sqrt': string"
expect_error "s16_c_call_int_param" \
  "$(printf 'prim aa c_call "llabs" (int64) -> int64;\naa(1.5)')" "invalid argument to 'aa': float64"
expect_error "s16_c_call_arity" \
  "$(printf 'prim sqrt c_call "sqrt" (float64) -> float64;\nsqrt(1, 2)')" \
  "wrong number of arguments to 'sqrt': expected 1, got 2"
expect_error "s16_analysis_f64" '
  check binop =>
    let n = syntax_form() in
    if syntax_text_is(syntax_child(n, 1), "/") then
      if analysis_is_constant_float64(syntax_child(n, 2)) then
        if analysis_constant_float64(syntax_child(n, 2)) == 0.0
        then syntax_error(n, "float division by zero") else 0
      else 0
    else 0;
  let k = 0.5 - 0.5 in 1.0 / k' "float division by zero"
expect_eval "s16_analysis_f64_split" '
  analysis_macro halve =>
    let a = syntax_argument(syntax_form(), 0) in
    if analysis_is_constant_float64(a)
    then syntax_float64(analysis_constant_float64(a) / 2.0)
    else syntax_float64(0.0 - 1.0);
  let h = fn(x) => halve(x) in h(3.0) + h(5.0) * 10.0' "26.5"
expect_eval "s16_transfer_f64" \
  "$(printf 'prim fsq c_call "sqrt" (float64) -> float64 transfer =>\n  if transfer_argument_is_constant_float64(0)\n  then transfer_result_constant_float64(transfer_argument_constant_float64(0) * 2.0)\n  else transfer_result_float64();\nfsq(2.25) + fsq(runtime_val(4) * 1.0)')" "6.5"
# Step 16, M1: W8 (quiet Tier-2 losers), W9 (syntax_call), Calc's grammar.
S16_AMB='grammar {
    expr += amb_a core(passthrough) | amb_b core(passthrough);
    amb_a : '"'"'@'"'"' expr;
    amb_b : '"'"'@'"'"' expr;
  };
'
expect_eval "s16_tier2_quiet" "${S16_AMB}"'
  form_macro amb_a => syntax_error(syntax_form(), "not as a");
  syntax_rule form amb_b(_, $e:expr) => "($e + 2)";
  @40' "42"
expect_error "s16_tier2_all_fail" "${S16_AMB}"'
  form_macro amb_a => syntax_error(syntax_form(), "not as a");
  form_macro amb_b => syntax_error(syntax_child(syntax_form(), 1), "not as b either");
  @40' "no reading of '@40' is valid"
expect_error "s16_tier2_all_fail_notes" "${S16_AMB}"'
  form_macro amb_a => syntax_error(syntax_form(), "not as a");
  form_macro amb_b => syntax_error(syntax_child(syntax_form(), 1), "not as b either");
  @40' "note: as amb_b: not as b either"
expect_eval "s16_syntax_call" '
  macro mk => syntax_call(syntax_argument(syntax_form(), 0), syntax_argument(syntax_form(), 1));
  let inc = fn(x) => x + 1 in mk(inc, 40) + mk(inc, 2 * 3)' "48"
# A call template that is itself a juxtaposition re-creates its ambiguity
# (the Step 16 §1.1 prototype hung): reported, not expanded forever.
mkdir -p "$AOT_TMP_DIR/s16"
cat > "$AOT_TMP_DIR/s16/loop.lang" <<'LANGEOF'
form_macro jmul =>
  let f = syntax_form() in
  syntax_replace(syntax_replace(syntax_parse("expr", "(__a__) * (__b__)"), "__a__", syntax_child(f, 0)), "__b__", syntax_child(f, 1));
form_macro jcall =>
  let f = syntax_form() in
  syntax_replace(syntax_replace(syntax_parse("expr", "__a__(__b__)"), "__a__", syntax_child(f, 0)), "__b__", syntax_child(f, 1));
grammar {
  expr := jux core(passthrough);
  jux   : jmul core(passthrough) | jcall core(passthrough) | atom core(passthrough);
  jmul  : jux atom;
  jcall : jux atom;
  atom  : '(' expr ')' core(paren, inner=1) | "[0-9]+" core(datum) | "[a-zA-Z_][a-zA-Z0-9_]*" core(ident);
  stmt := "[a-zA-Z_][a-zA-Z0-9_]*" '=' expr core(define, bind=0, rhs=2, const)
        | expr core(passthrough, inner=0);
};
LANGEOF
expect_error "s16_syntax_call_loop" \
  "$(printf '#lang %s/s16/loop.lang\nk = 3;\nk(4)' "$AOT_TMP_DIR")" \
  "re-creates the ambiguity it came from"
expect_eval "calc_juxt" \
  "$(printf '#lang calc\nf(x) = x + 1;\nk = 3;\na = 2;\nb = 5;\nc = 7;\nprintln(k 2);\nprintln(k (2 + 1));\nprintln(f (2 + 1));\nprintln(f(4) + k(2) + 2k);\na b c')" \
  "$(printf '6\n9\n4\n17\n70')"
expect_eval "calc_precedence" \
  "$(printf '#lang calc\ng = 10;\nt = 3;\nx = 4;\ny = 3;\nprintln(g t^2 / 2);\nprintln(1/2x);\nprintln(-y^2);\nprintln(1/2);\nsin y^2 == sin(9.0)')" \
  "$(printf '45.0\n0.125\n-9\n0.5\ntrue')"
expect_eval "calc_float_literals" "$(printf '#lang calc\n1e3 + 2.5e-1')" "1000.25"
expect_eval "calc_tuple_call" "$(printf '#lang calc\nh(x, y) = x - y;\nh(5, 2)')" "3"
expect_error "calc_tuple_call_number" "$(printf '#lang calc\nk = 3;\nk(1, 2)')" "illegal call argument type 'k'"
expect_error "calc_tuple_operand" "$(printf '#lang calc\n2 (3, 4)')" "note: as jmul: a tuple is not a number"
expect_error "calc_no_reading" "$(printf '#lang calc\nf(x) = x + 1;\na = 2;\nf a f a')" \
  "rejected: in 'f a': as jmul: invalid operand to '*': function 'f'"
# Step 16 M5 (W5): `h y` is a call in one call of `g` and a product in the
# other; `g` is cloned per call site and each clone decided on its own,
# also when `g` is reached through a caller with one call site.
expect_eval "calc_w5_per_call_site" "$(printf '#lang calc\ng(h, y) = h y;\ninc(x) = x + 1;\ng(inc, 2) + g(3, 2)')" "9"
expect_eval "calc_w5_through_caller" "$(printf '#lang calc\ng(h, y) = h y;\nk(h, y) = g(h, y);\ninc(x) = x + 1;\nprintln(k(inc, 2));\nk(3, 2)')" \
  "$(printf '3\n6')"
expect_error "calc_w5_no_reading" "$(printf '#lang calc\ng(h, y) = h y;\ninc(x) = x + 1;\ng(inc, 2) + g(3, 2) + g(inc, inc)')" \
  "<input>:2:10: error: unresolved syntax ambiguity for 'h y' (0 of 2 alternatives valid)"
# Step 16, M2.4: `^` with a small int64 constant exponent is multiplied out
# by the analysis stage, per contour; otherwise it calls libm's `pow`.
expect_eval "calc_pow_unrolled" "$(printf '#lang calc\nx = 1.5;\nprintln(2^10);\nprintln(x^3);\nprintln(x^0);\n2^0.5')" \
  "$(printf '1024\n3.375\n1\n1.4142135623730951')"
expect_eval "calc_pow_per_contour" "$(printf '#lang calc\np(x, n) = x^n;\np(2, 3) + p(3, 2)')" "17"
expect_eval "calc_pow_large" "$(printf '#lang calc\nx = 2;\nx^20')" "1048576.0"
got="$("$LANGWB" --dump-expanded -e "$(printf '#lang calc\nx = 1.5;\nx^3')" 2>&1 || true)"
if [[ "$got" != *'"pow"'* && "$got" == *'"__t"'* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [calc_pow_no_call]: x^3 should be multiplied out, with no call of pow" >&2; FAIL=$((FAIL + 1)); fi
# Step 16, M2.5: `sum(i, lo, hi, body)`: written out with constant bounds
# (at most 16 terms), a loop otherwise; `i` is hygienic.
expect_eval "calc_sum" "$(printf '#lang calc\ns(n) = sum(i, 1, n, i);\nprintln(sum(i, 1, 4, i^2));\nprintln(s(10) + s(100));\nprintln(sum(k, 1, 3, 1/k));\nsum(i, 5, 1, i)')" \
  "$(printf '30\n5105\n1.8333333333333333\n0')"
expect_eval "calc_sum_hygiene" "$(printf '#lang calc\ni = 100;\nj = i;\nsum(i, 1, 3, i + j)')" "306"
expect_eval "calc_sum_juxtaposition" "$(printf '#lang calc\nf(x) = x + 1;\nsum(k, 1, 3, f k)')" "9"
got="$("$LANGWB" --dump-expanded -e "$(printf '#lang calc\nsum(i, 1, 4, i^2)')" 2>&1 || true)"
got2="$("$LANGWB" --dump-expanded -e "$(printf '#lang calc\ns(n) = sum(i, 1, n, i);\ns(100)')" 2>&1 || true)"
if [[ "$got" != *'"while"'* && "$got" != *'"pow"'* && "$got2" == *'"while"'* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [calc_sum_unroll]: sum(i, 1, 4, i^2) should be written out; s(100) should loop" >&2; FAIL=$((FAIL + 1)); fi
expect_file "calc_poly" "examples/calc/poly.calc"
got="$("$LANGWB" --dump-expanded examples/calc/poly.calc 2>&1 || true)"
if [[ "$got" != *'"pow"'* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [calc_poly_unroll]: poly.calc should have no call of pow" >&2; FAIL=$((FAIL + 1)); fi
# Step 16, M3 (W12): `*` on numbers and quantities by analysis-stage dispatch. A
# type-only `prim` gives the pending analysis_macro call its syntax-stage type.
S16_W12="$(cat <<'W12EOF'
prim qtimes transfer =>
  if transfer_argument_is_known(0) == 0 then 0
  else if transfer_argument_is_known(1) == 0 then 0
  else if transfer_argument_has_field(0, "m") == 1 then transfer_result_argument(0)
  else transfer_result_argument(1);
prim qplus transfer => transfer_result_argument(0);
analysis_macro qtimes =>
  let c = syntax_form() in
  let a = syntax_argument(c, 0) in
  let b = syntax_argument(c, 1) in
  let qa = analysis_has_field(a, "m") in
  let qb = analysis_has_field(b, "m") in
  let t = if qa then (if qb then "qmul(__a__, __b__)" else "qscale(__b__, __a__)")
          else (if qb then "qscale(__a__, __b__)" else "(__a__) * (__b__)") in
  syntax_replace(syntax_replace(syntax_parse("expr", t), "__a__", a), "__b__", b);
analysis_macro qplus =>
  let c = syntax_form() in
  let a = syntax_argument(c, 0) in
  let b = syntax_argument(c, 1) in
  let t = if analysis_has_field(a, "m") then "qadd(__a__, __b__)" else "(__a__) + (__b__)" in
  syntax_replace(syntax_replace(syntax_parse("expr", t), "__a__", a), "__b__", b);
def dim_ok = fn(a, b) => same_constant(a, b);
def q = fn(v, m, s) => { v: v, m: m, s: s };
def qmul = fn(a, b) => q(a.v * b.v, a.m + b.m, a.s + b.s);
def qscale = fn(k, b) => q(k * b.v, b.m, b.s);
def qadd = fn(a, b) => q(a.v + b.v, dim_ok(a.m, b.m), dim_ok(a.s, b.s));
def m = q(1, 1, 0);
def s = q(1, 0, 1);
W12EOF
)
"
expect_eval "s16_w12_numbers" "${S16_W12}qtimes(6, 7) + qtimes(2, 3)" "48"
expect_eval "s16_w12_scale" "${S16_W12}qtimes(9.81, m).v + qtimes(2.0, m).v" "11.81"
expect_eval "s16_w12_shared_function" \
  "${S16_W12}def area = fn(w, h) => qtimes(w, h); area(2, 3) + area(qtimes(2, m), qtimes(3, m)).v" "12"
expect_eval "s16_w12_nested" "${S16_W12}def sq = fn(x) => qtimes(x, x); sq(3) + sq(m).m + sq(sq(s)).s" "15"
expect_eval "s16_w12_kinematics" \
  "${S16_W12}def g = qtimes(9.81, q(1, 1, 0 - 2)); def v0 = qtimes(3.0, q(1, 1, 0 - 1)); qplus(qtimes(g, qtimes(2.0, s)), v0).v" "22.62"
expect_error "s16_w12_mismatch" "${S16_W12}qplus(qtimes(9.81, m), qtimes(2.0, s)).v" \
  "invalid argument to 'same_constant'"
# Step 16 M5: an analysis hook runs after the analysis stage's final round and reads
# that program's analysis; `module_begin` has no analysis hook.
expect_eval "s16_analysis_stage_hook_field" \
  "$(printf 'hook analysis_field => let f = syntax_form() in if analysis_is_constant_int64(f) then syntax_int64(analysis_constant_int64(f) + 100) else f;\ndef r = { a: 1, b: 2 };\nr.b')" "102"
expect_error "s16_analysis_stage_hook_kind" "$(printf 'hook analysis_module_begin => syntax_form();\n1')" \
  "'analysis_module_begin' is not a kind of hook"
expect_error "s16_w12_type_only_left" \
  "$(printf 'prim pid c_call "getpid" transfer => transfer_result_int64();\nprim never transfer => transfer_result_argument(0);\nnever(pid()) > 0')" \
  "'never' has no run-time definition"

expect_file "calc_kinematics" "examples/calc/kinematics.calc"
# Step 16 M3: units are quantity records; Calc's operators are type-only
# prims whose analysis macros write the arithmetic, and the dimension checks
# wait for the analysis stage's final round (W4), when every unit is exact.
expect_file_error "calc_kinematics_bad" "examples/calc/kinematics_bad.calc" \
  "kinematics_bad.calc:19:0: error: cannot add s and m/s"
CALC_U='#lang calc\nm = { v: 1, m: 1, s: 0, kg: 0 };\ns = { v: 1, m: 0, s: 1, kg: 0 };\nkg = { v: 1, m: 0, s: 0, kg: 1 };\n'
expect_eval "calc_units_print" "$(printf "${CALC_U}"'println(2 kg (3 m) / s^2);\nprintln((6 m) / (2 m));\nprintln(-(3 m));\nprintln(sqrt(16 m^2 / s^2));\n(s^2).s')" \
  "$(printf '6.0 kg m/s^2\n3.0\n-3 m\n4.0 m/s\n2')"
expect_eval "calc_units_sum" "$(printf "${CALC_U}"'d(n) = sum(i, 1, n, i m);\nprintln(d(4));\nf(x) = x x;\nprintln(f(2 m));\nf(3)')" \
  "$(printf '10 m\n4 m^2\n9')"
expect_error "calc_units_subtract" "$(printf "${CALC_U}"'t = 2.0 s;\nv = 3.0 m / s;\nprintln(v);\nv - t')" \
  "8:0: error: cannot subtract m/s and s"
expect_error "calc_units_odd_root" "$(printf "${CALC_U}"'sqrt(4 m)')" \
  "error: cannot take the square root of a quantity with an odd power of a unit"
expect_file "calc_newton" "examples/calc/newton.calc"
# Step 16 M5 (FC-38): compiled grammar tables are cached on disk, keyed by
# the grammar and this binary; a file that does not match is rebuilt, and
# `off` disables the cache.
GC_DIR="$AOT_TMP_DIR/gcache"
mkdir -p "$GC_DIR"
got1="$(LANGWB_GRAMMAR_CACHE="$GC_DIR" "$LANGWB" -e "$(printf '#lang calc\n2^10')" 2>&1)"
n1=$(ls "$GC_DIR"/*.dpt 2>/dev/null | wc -l | tr -d ' ')
for f in "$GC_DIR"/*.dpt; do printf 'not tables' > "$f"; done
got2="$(LANGWB_GRAMMAR_CACHE="$GC_DIR" "$LANGWB" -e "$(printf '#lang calc\n2^10')" 2>&1)"
got3="$(LANGWB_GRAMMAR_CACHE="$GC_DIR" "$LANGWB" -e "$(printf '#lang calc\n2^10')" 2>&1)"
mkdir -p "$AOT_TMP_DIR/gcache_off"
got4="$(cd "$AOT_TMP_DIR/gcache_off" && HOME="$AOT_TMP_DIR/gcache_off" XDG_CACHE_HOME= LANGWB_GRAMMAR_CACHE=off "$LANGWB_ABS" -e 1 2>&1)"
n4=$(find "$AOT_TMP_DIR/gcache_off" -name '*.dpt' | wc -l | tr -d ' ')
if [[ "$got1" == 1024 && "$got2" == 1024 && "$got3" == 1024 && "$n1" -ge 2 && "$got4" == 1 && "$n4" == 0 ]] \
   && ! grep -q 'not tables' "$GC_DIR"/*.dpt; then PASS=$((PASS + 1)); else
  echo "FAIL [grammar_table_cache]: got '$got1' '$got2' '$got3' '$got4', $n1 files, $n4 with off" >&2; FAIL=$((FAIL + 1)); fi
# Step 16 M4: vectors and matrices as records, from std/vec.calc; `2 v`,
# `v + w` and `R v` choose their arithmetic by shape. A library function the
# program does not call is never analyzed: its juxtapositions take their
# first reading. `println x` and `cos t` are never products (Tier 2, by
# `syntax_identifier_kind`), so no ambiguity needs a single probe.
expect_file "calc_vectors" "examples/calc/vectors.calc"
expect_file_error "calc_vectors_bad" "examples/calc/vectors_bad.calc" \
  "vectors_bad.calc:18:0: error: cannot add a 2-D vector and a 3-D vector"
CALC_V='#lang calc\nv = { x: 1, y: 2 };\nw = { x: 1, y: 2, z: 3 };\n'
expect_error "calc_vectors_dot_dims" "$(printf "${CALC_V}"'dot(v, w)')" \
  "4:0: error: cannot take the dot product of a 2-D vector and a 3-D vector"
expect_error "calc_vectors_matrix_dims" "$(printf "${CALC_V}"'S = using syntax matrix in { [1, 0, 0; 0, 1, 0; 0, 0, 1] };\nS v')" \
  "5:0: error: cannot multiply a 3-by-3 matrix and a 2-D vector"
expect_error "calc_vectors_product" "$(printf "${CALC_V}"'v * v')" "invalid operand to '*'"
expect_eval "calc_vectors_unused_library" \
  "$(printf '#lang calc\nimport "%s/examples/calc/std/vec.calc";\nprintln(vec2(1, 2));\n0' "$PWD")" "$(printf '(1, 2)\n0')"
rm -f "$AOT_TMP_DIR/calc_vectors.db" "$AOT_TMP_DIR/calc_unused.db"
"$LANGWB" explore --record "$AOT_TMP_DIR/calc_vectors.db" examples/calc/vectors.calc >/dev/null 2>&1
got="$("$LANGWB" explore --query "select count(*) from analysis_run where purpose like 'amb-probe%'" "$AOT_TMP_DIR/calc_vectors.db")"
if [[ "$got" -le 4 ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [calc_vectors_few_single_probes]: expected at most 4 amb-probe runs (78 before Tier 2 knew println); got '$got'" >&2; FAIL=$((FAIL + 1)); fi
"$LANGWB" explore --record "$AOT_TMP_DIR/calc_unused.db" \
  -e "$(printf '#lang calc\nimport "%s/examples/calc/std/vec.calc";\nprintln(vec2(1, 2));\n0' "$PWD")" >/dev/null 2>&1
got="$("$LANGWB" explore --query "select count(*) from amb_resolution where outcome = 'unreached'; select count(*) from analysis_run where purpose like 'amb-probe%'" "$AOT_TMP_DIR/calc_unused.db" | tr '\n' ' ')"
if [[ "$got" == "7 0 " ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [calc_vectors_unreached]: std/vec.calc's unused functions: expected 7 unreached readings and no single probe; got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# Only Calc's names: the workbench's and the lowering's are hidden.
fl20_check "calc_interface" "$(printf '%s\n' cos dot exp false ln matrix pow print println sin sqrt true)" \
  bash -c "'$LANGWB_ABS' --print-interface examples/langs/calc | awk 'NR > 1 { print \$1 }'"
# Step 14 A4: `e * e` with `e` a pure call computes `e` once; an impure
# one (it prints) twice; and a different call is not shared.
CALC_SH="$(printf '#lang calc\nimport "%s/examples/calc/std/vec.calc";\nimport "%s/examples/calc/std/units.calc";\nv = vec2(3.0, 4.0);\nprintln(norm(v) * norm(v));\nprintln(norm(v) * norm(vec2(1.0, 0.0)));\nd = 2.0 m;\nprintln(sqrt(d * d) * sqrt(d * d));\n0' "$PWD" "$PWD")"
expect_eval "calc_shares_pure_call" "$CALC_SH" "$(printf '25.0\n5.0\n4.0 m^2\n0')"
fl20_check "calc_shares_pure_call_expanded" "2" \
  bash -c "'$LANGWB_ABS' --dump-expanded -e \"\$1\" 2>&1 | grep -c 'let __qs'" _ "$CALC_SH"
CALC_IMP="$(printf '#lang calc\nf(x) = if println(x) == 0 then x + 1 else x + 1;\nprintln(f 2 * f 2);\n0')"
expect_eval "calc_impure_call_not_shared" "$CALC_IMP" "$(printf '2\n2\n9\n0')"
expect_error "calc_interface_hides_lowering" "$(printf '#lang calc\nqtimes(2, 3)')" "unbound identifier 'qtimes'"
# Every target program as a standalone binary, with the JIT's output.
mkdir -p "$AOT_TMP_DIR/calc_aot"
_calc_aot_check() {
  local prog="$1"
  if "$LANGWB_ABS" build "examples/calc/$prog.calc" -o "$AOT_TMP_DIR/calc_aot/$prog" >/dev/null 2>&1 \
     && [[ "$("$AOT_TMP_DIR/calc_aot/$prog" 2>&1)" == "$(cat "examples/calc/$prog.expected")" ]]; then
    PASS=$((PASS + 1))
  else
    echo "FAIL [calc_aot_$prog]: standalone binary output differs from $prog.expected" >&2
    FAIL=$((FAIL + 1))
  fi
}
for prog in kinematics newton poly vectors; do run_test_async _calc_aot_check "$prog"; done
# Step 16 M5: units are erased after checking. No quantity record is left
# in the IR (vectors keep their records, of erased components).
_calc_units_erased() {
  local d="$AOT_TMP_DIR/calc_erased"
  mkdir -p "$d"
  if "$LANGWB_ABS" build examples/calc/kinematics.calc -o "$d/kin.ll" --emit-llvm >/dev/null 2>&1 \
     && "$LANGWB_ABS" build examples/calc/vectors.calc -o "$d/vec.ll" --emit-llvm >/dev/null 2>&1 \
     && ! grep -q 'record { v, m, s, kg }' "$d/kin.ll" "$d/vec.ll" \
     && ! grep -q 'record' "$d/kin.ll" && grep -q 'record { x, y }' "$d/vec.ll"; then
    PASS=$((PASS + 1))
  else
    echo "FAIL [calc_units_erased]: a quantity record is left in the IR" >&2
    FAIL=$((FAIL + 1))
  fi
}
run_test_async _calc_units_erased
# The LSP on Calc: hover through the units and vectors, definition into
# std/vec.calc, and the bad twins' diagnostics.
lsp_expect "calc_lsp_vectors" "$PWD/examples/calc/vectors.calc" '[["h",10,0],["d",12,10],["d",13,8],["h",13,8],["h",14,8]]' \
  "$(printf '%s\n' 'DIAG ' 'H v : record { x, y } { x, y }' 'D 10:0 vectors.calc' 'D 12:0 vec.calc' 'H norm(v) : float64' 'H (dot(v, w)) : float64 = -3.5')"
lsp_expect "calc_lsp_vectors_bad" "$PWD/examples/calc/vectors_bad.calc" '[]' \
  'DIAG 17:0 cannot add a 2-D vector and a 3-D vector'
lsp_expect "calc_lsp_kinematics_bad" "$PWD/examples/calc/kinematics_bad.calc" '[]' \
  'DIAG 18:0 cannot add s and m/s'
wait_for_tests

# `2x` is settled in Tier 2: no IFA probe.
rm -f "$AOT_TMP_DIR/calc_2x.db"
"$LANGWB" explore --record "$AOT_TMP_DIR/calc_2x.db" -e "$(printf '#lang calc\nx = 3;\n2x')" >/dev/null 2>&1
if [[ "$("$LANGWB" explore --query "select count(*) from analysis_run where purpose like 'amb-probe%'" "$AOT_TMP_DIR/calc_2x.db")" == "0" ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [calc_probe_count]: '2x' should need no amb-probe run" >&2
  FAIL=$((FAIL + 1))
fi
# The explorer's Parse page data lists newton.calc's juxtapositions with their
# probes: `r r` is not a call (a float is not a function).
if "$LANGWB" explore --export "$AOT_TMP_DIR/calc_newton_site" examples/calc/newton.calc >/dev/null 2>&1 \
   && grep -q '"tier":3,"alt_index":1,"outcome":"invalid","reason":"illegal call argument type '"'"'r'"'"' illegal: float64"' \
        "$AOT_TMP_DIR/calc_newton_site/data/meta.js"; then
  PASS=$((PASS + 1))
else
  echo "FAIL [calc_explore]: the export of newton.calc should list the probe that rejected 'r r' as a call" >&2
  FAIL=$((FAIL + 1))
fi

# Step 16, M2.1: exclusive ambiguities are decided in batches (W3).
S16_EXCL='grammar {
    expr += at_rec core(passthrough, exclusive) | at_int core(passthrough, exclusive);
    at_rec : '"'"'@'"'"' expr;
    at_int : '"'"'@'"'"' expr;
  };
  syntax_rule form at_rec(_, $e:expr) => "$e.x";
  syntax_rule form at_int(_, $e:expr) => "($e + 100)";
  let p = { x: 2 } in let n = 40 in '
s16_amb_runs() {  # $1 program, $2 db; prints "<batches> <probes> <result>"
  rm -f "$2"
  local out
  out="$("$LANGWB" explore --record "$2" -e "$1" 2>&1 | sed -n 1p)"
  echo "$("$LANGWB" explore --query "select count(*) from analysis_run where purpose like 'amb-batch%'" "$2") $("$LANGWB" explore --query "select count(*) from analysis_run where purpose like 'amb-probe%'" "$2") $out"
}
got="$(s16_amb_runs "${S16_EXCL}$(for i in $(seq 1 10); do printf '(@p) + (@n) + '; done)0" "$AOT_TMP_DIR/s16_batch.db")"
if [[ "$got" == "2 0 1420" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s16_batch_probe]: expected 2 batches, 0 probes, 1420; got '$got'" >&2; FAIL=$((FAIL + 1)); fi
got="$(s16_amb_runs "${S16_EXCL}$(for i in $(seq 1 20); do printf '(@p) + '; done)0" "$AOT_TMP_DIR/s16_batch_flip.db")"
if [[ "$got" == "2 0 40" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s16_batch_probe_flip]: expected 2 batches (every first reading wrong), 0 probes, 40; got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# Readings in a function nobody calls both type-check. The batch does not
# decide it; when nothing else is left, an exclusive ambiguity in code the
# program never reaches takes its first reading (Step 16 M4: a library's
# unused functions), recorded as `unreached`.
got="$(s16_amb_runs "${S16_EXCL}let u = fn(q) => @q in (@p) + (@n)" "$AOT_TMP_DIR/s16_unreached.db")"
unr="$("$LANGWB" explore --query "select count(*) from amb_resolution where outcome = 'unreached'" "$AOT_TMP_DIR/s16_unreached.db")"
if [[ "$got" == *" 142" && "$unr" == "1" ]]; then
  PASS=$((PASS + 1)); else
  echo "FAIL [s16_batch_probe_unreached]: an unreached exclusive ambiguity should take its first reading; got '$got', $unr unreached" >&2; FAIL=$((FAIL + 1)); fi
# A program's own ambiguity that it reaches is still an error.
expect_error "s16_reached_still_ambiguous" "${S16_EXCL}let u = fn(q) => @q in u({ x: 1 }) + u(1)" "unresolved syntax ambiguity"
# The budget (STEP16_CALC.md §12.3): 102 chained Calc juxtapositions in under 2 s.
{ echo '#lang calc'; echo 'a = 2;'; echo 'f(x) = x + 1;'; echo 'y1 = f a + a a + f(a);'
  for i in $(seq 2 34); do echo "y$i = f a + a a + f(y$((i-1)));"; done; echo 'y34'; } > "$AOT_TMP_DIR/calc_scale.calc"
# Portable: macOS has no `timeout` (coreutils) and its `date` has no %N.
if command -v timeout >/dev/null; then with_timeout() { timeout "$@"; }
else with_timeout() { perl -e 'alarm shift; exec @ARGV' "$@"; }; fi
start=${EPOCHREALTIME/[.,]/}
got="$(with_timeout 20 "$LANGWB" "$AOT_TMP_DIR/calc_scale.calc" 2>&1)"
ms=$(( (${EPOCHREALTIME/[.,]/} - start) / 1000 ))
if [[ "$got" == "274" && "$ms" -lt 2000 ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [calc_probe_scale]: 102 ambiguities: got '$got' in ${ms} ms (want 274 in under 2000 ms)" >&2; FAIL=$((FAIL + 1)); fi

# Step 16, M0: a float64 program built ahead of time links libm.
printf 'prim sqrt c_call "sqrt" (float64) -> float64;\nsqrt(2) + 0.5\n' > "$AOT_TMP_DIR/s16_float.ml"
if "$LANGWB" build "$AOT_TMP_DIR/s16_float.ml" -o "$AOT_TMP_DIR/s16_float" >/dev/null 2>&1 \
   && [[ "$("$AOT_TMP_DIR/s16_float")" == "1.9142135623730951" ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [s16_aot_float]: expected the standalone binary to print 1.9142135623730951" >&2
  FAIL=$((FAIL + 1))
fi
# The record keeps a float64 constant as a REAL, every digit of it.
rm -f "$AOT_TMP_DIR/s16_float.db"
"$LANGWB" explore --record "$AOT_TMP_DIR/s16_float.db" -e 'let k = 0.25 + 0.5 in k * 2.0' >/dev/null 2>&1
if [[ "$("$LANGWB" explore --query "select count(*) from attr where typeof(constant) = 'real' and constant = 0.75" "$AOT_TMP_DIR/s16_float.db")" != "0" ]]; then
  PASS=$((PASS + 1))
else
  echo "FAIL [s16_record_float]: expected attr.constant 0.75 as a REAL" >&2
  FAIL=$((FAIL + 1))
fi
# Step 17, M0 (docs/STEP17_OWNERSHIP.md §10): parameter modes, and the
# spike's guest move checker on its three programs and their bad twins.
mkdir -p "$AOT_TMP_DIR/own_m0"
for f in stack buffer apply stack_bad apply_bad; do
  cat examples/own/m0/own_prims.ml examples/own/m0/own_check.ml "examples/own/m0/$f.ml" > "$AOT_TMP_DIR/own_m0/$f.ml"
  [[ -e "examples/own/m0/$f.expected" ]] && cp "examples/own/m0/$f.expected" "$AOT_TMP_DIR/own_m0/$f.expected"
done
_expect_file "s17_m0_stack" "$AOT_TMP_DIR/own_m0/stack.ml"
_expect_file "s17_m0_buffer" "$AOT_TMP_DIR/own_m0/buffer.ml"
_expect_file "s17_m0_apply" "$AOT_TMP_DIR/own_m0/apply.ml"
_expect_file_error "s17_m0_use_after_move" "$AOT_TMP_DIR/own_m0/stack_bad.ml" "'p' is used after it was moved"
_expect_file_error "s17_m0_ref_to_writer" "$AOT_TMP_DIR/own_m0/stack_bad.ml" "needs own_mut, not own_ref: push stores into its field 'items'"
_expect_file_error "s17_m0_ref_to_keeper" "$AOT_TMP_DIR/own_m0/stack_bad.ml" "needs an owned value, not a borrow: push stores it into field 'head' of a new object"
_expect_file_error "s17_m0_moved_in_branch" "$AOT_TMP_DIR/own_m0/stack_bad.ml" "'r' is used after it was moved"
_expect_file_error "s17_m0_keep_per_contour" "$AOT_TMP_DIR/own_m0/apply_bad.ml" "apply2 passes it to 'put', which keeps it"
_expect_file_error "s17_m0_write_per_contour" "$AOT_TMP_DIR/own_m0/apply_bad.ml" "each passes it to 'bump', which writes it"
_expect_file_error "s17_m0_closure_keeps" "$AOT_TMP_DIR/own_m0/apply_bad.ml" "the function at 158:18 passes it to 'put', which keeps it"
# The query itself, in minilang: write, keep, and a part taken out without
# putting one back (keep) or put back (write).
_expect_stdout "s17_m0_param_modes" '
type L = Nil | Cons(head, tail);
type S = S(items);
check call push => { println(analysis_param_mode(syntax_form(), 0)); println(analysis_param_mode(syntax_form(), 1)); 0 };
check call first => { println(analysis_param_mode(syntax_form(), 0)); 0 };
check call pop => { println(analysis_param_mode(syntax_form(), 0)); println(analysis_param_mode_reason(syntax_form(), 0)); 0 };
{
  def push = fn(s, x) => s.items = Cons(x, s.items);
  def first = fn(l) => match l { Nil => S(Nil), Cons(h, t) => h };
  def pop = fn(s) => let t = s.items in { s.items = Nil; match t { Nil => S(Nil), Cons(h, r) => { s.items = r; h } } };
  let s = S(Nil) in { push(s, S(Nil)); first(Cons(S(Nil), Nil)); pop(s); 0 }
}' "$(printf '1\n2\n2\n1\npop stores into its field %s\n0' "'items'")"

# Step 17, M1 (docs/STEP17_OWNERSHIP.md): Own, examples/langs/own.lang.
_expect_file "s17_m1_stack" "examples/own/stack.own"
_expect_file "s17_m1_buffer" "examples/own/buffer.own"
_expect_file "s17_m1_apply" "examples/own/apply.own"
_expect_file_error "s17_m1_use_after_move" "examples/own/stack_bad.own" "19:2: error: 'p' was moved into 'push' at 18:15"
# The note is the callee's reason, where it happens (M2: the store in push).
_expect_file_error "s17_m1_move_reason" "examples/own/stack_bad.own" "10:4: note: push stores it into field 'items' of another object"
_expect_file_error "s17_m1_shared_to_writer" "examples/own/stack_bad.own" "23:7: error: needs &mut, not &"
_expect_file_error "s17_m2_writer_note" "examples/own/stack_bad.own" "11:4: note: push stores into its field 'size'"
_expect_file_error "s17_m1_borrow_to_keeper" "examples/own/stack_bad.own" "28:15: error: needs an owned value, not a borrow"
_expect_file_error "s17_m1_moved_in_branch" "examples/own/stack_bad.own" "error: 'r' was moved into 't' at 33:28"
_expect_file_error "s17_m1_field_not_put_back" "examples/own/stack_bad.own" "error: 's.items' is moved out and never put back"
_expect_file_error "s17_m1_whole_after_field" "examples/own/stack_bad.own" "error: 's.items' was moved out, and not put back, at 43:14"
_expect_file_error "s17_m1_moved_in_loop" "examples/own/stack_bad.own" "error: 'p' was moved into 'push' in an earlier iteration of the loop"
_expect_file_error "s17_m1_keep_per_call" "examples/own/apply_bad.own" "10:21: note: apply2 passes it to 'put', which keeps it"
_expect_file_error "s17_m1_write_per_call" "examples/own/apply_bad.own" "14:38: note: each passes it to 'bump', which writes it"
# Each mistake is reported, not only the first check's (7 errors in all).
got="$( ("$LANGWB" examples/own/stack_bad.own 2>&1 || true) | grep -c ': error: ' || true)"
if [[ "$got" == "7" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s17_m1_all_checks_run]: expected 7 errors from stack_bad.own, got $got" >&2; FAIL=$((FAIL + 1)); fi
# The general pieces, in minilang. W9: a core form's slots by name; a node's
# location; the types a node's values may have, and a record type's fields.
_expect_stdout "s17_m1_core_slots" '
type L = Nil | Cons(head, tail);
type P = P(x, y);
for_syntax types => fn(e, i) => if i >= analysis_type_count(e) then 0 else {
  println(analysis_type_name(e, i)); println(analysis_type_field_count(e, i)); types(e, i + 1) };
check call show => {
  let a = syntax_argument(syntax_form(), 0) in { types(a, 0); println(syntax_location(a)) };
  println(syntax_text(syntax_core_child(syntax_argument(syntax_form(), 1), "rhs")));
  println(syntax_text(syntax_core_child(syntax_argument(syntax_form(), 1), "body")));
  println(analysis_record_field_count("L::Cons"));
  println(analysis_record_field_type_name("L::Cons", 0, 0));
  println(analysis_record_field_type_count("L::Cons", 1));
  println(analysis_record_field_count("int64"));
  0 };
{
  def show = fn(a, b) => 0;
  let l = if runtime_val(1) == 1 then Nil else Cons(P(1, 2), Nil) in
  show(l, let z = 5 in z)
}' "$(printf 'L::Cons\n2\nL::Nil\n0\n18:7\n5\nz\n2\nP::P\n1\n-1\n0')"
# An error with a note elsewhere.
printf 'check call f => { syntax_error_note(syntax_argument(syntax_form(), 0), "the error", syntax_form(), "the note"); 0 };\n{ def f = fn(x) => x; f(1) }\n' > "$AOT_TMP_DIR/s17_note.ml"
_expect_file_error "s17_m1_error_note" "$AOT_TMP_DIR/s17_note.ml" "2:22: note: the note"
# A top-level form that ends with `}` needs no `;`.
_expect_eval "s17_m1_brace_ends_form" 'def g = 1;
def f = fn(x) => { x + g }
f(2)' 3

# Step 17, M2 (docs/STEP17_OWNERSHIP.md): borrows (rules 3 and 4), reasons
# with locations, and modes on hover and in the record.
_expect_file "s17_m2_tree" "examples/own/tree.own"
_expect_file_error "s17_m2_return_borrow" "examples/own/tree_bad.own" "14:2: error: a borrow of a local can't be returned (rule 3)"
_expect_file_error "s17_m2_return_borrow_local" "examples/own/tree_bad.own" "25:2: error: a borrow of a local can't be returned (rule 3): 'r' is one"
# M5 (W8 a): a function may return a borrow of a parameter; a call's
# result borrows its argument (rule 4), which must be a borrow.
_expect_file_error "s17_m5_return_call_borrow" "examples/own/tree_bad.own" "19:2: error: a borrow of a local can't be returned (rule 3)"
_expect_file_error "s17_m5_result_borrow_conflict" "examples/own/tree_bad.own" "30:2: error: can't assign to 'm.root' while 'r' borrows 'm' (rule 4)"
_expect_file_error "s17_m5_result_needs_borrow" "examples/own/tree_bad.own" "60:11: error: needs a borrow: 'root_ref' returns a borrow of it"
_expect_file_error "s17_m2_field_not_put_back" "examples/own/tree_bad.own" "error: 'n.left' is moved out and never put back"
_expect_file_error "s17_m2_store_borrow" "examples/own/tree_bad.own" "40:19: error: a borrow can't be stored in a new object (rule 3)"
_expect_file_error "s17_m2_mut_through_shared" "examples/own/tree_bad.own" "error: can't lend 'sub' mutably: it is a shared borrow (rule 4)"
_expect_file_error "s17_m2_lend_twice" "examples/own/buffer_bad.own" "19:17: error: can't lend 'b' to this call: argument 1 lends it mutably (rule 4)"
_expect_file_error "s17_m2_lend_overlap" "examples/own/buffer_bad.own" "error: can't lend 'b.pieces' to this call: argument 1 lends 'b' mutably (rule 4)"
_expect_file_error "s17_m2_borrow_then_write" "examples/own/buffer_bad.own" "28:13: error: can't lend 'b' mutably while 'cur' borrows 'b.pieces' (rule 4)"
_expect_file_error "s17_m2_borrow_used_later" "examples/own/buffer_bad.own" "29:11: note: 'cur' is used here, later"
_expect_file_error "s17_m2_write_then_read" "examples/own/buffer_bad.own" "34:16: error: can't lend 'b' while 'w' borrows it mutably (rule 4)"
_expect_file_error "s17_m2_move_while_borrowed" "examples/own/buffer_bad.own" "42:17: error: can't move 'p' while 'r' borrows it (rule 4)"
for f in tree_bad:8 buffer_bad:5; do
  got="$( ("$LANGWB" "examples/own/${f%%:*}.own" 2>&1 || true) | grep -c ': error: ' || true)"
  if [[ "$got" == "${f##*:}" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s17_m2_error_count]: expected ${f##*:} errors from ${f%%:*}.own, got $got" >&2; FAIL=$((FAIL + 1)); fi
done
# The general pieces, in minilang: where a mode comes from
# (`analysis_param_mode_site`), and a primitive whose result is a copy
# (`transfer_result_copy`): a function returning one keeps nothing.
_expect_stdout "s17_m2_mode_site_and_copy" '
type S = S(v);
prim dup transfer => transfer_result_copy(0);
analysis_macro dup => syntax_argument(syntax_form(), 0);
check call keep => { println(syntax_location(analysis_param_mode_site(syntax_form(), 0))); 0 };
check call fresh => { println(analysis_param_mode(syntax_form(), 0)); 0 };
{
  def keep = fn(s) => S(s);
  def fresh = fn(s) => dup(s);
  keep(S(1)); fresh(S(2)); 0
}' "$(printf '8:24\n0\n0')"
# FO-21: helpers that name later helpers, called from a check (IFA gave a
# top-level helper the depth of the closure that reached it first).
_expect_eval "s17_m2_helper_forward_refs" 'for_syntax a => fn(n) => b(n);
for_syntax b => fn(n) => c(n);
for_syntax c => fn(n) => n > 1;
for_syntax d => fn(n) => if c(n) then b(n) else a(n);
check core lambda => { d(3); 0 };
def f = fn(x) => x + 1;
f(2)' 3
# W6: the record's param_mode rows: apply2's two contours.
rm -f "$AOT_TMP_DIR/s17_apply.db"
"$LANGWB" explore --record "$AOT_TMP_DIR/s17_apply.db" examples/own/apply.own </dev/null >/dev/null 2>&1
got="$("$LANGWB" explore --query "select group_concat(name || ':' || coalesce(mode, '-'), ' ') from (select distinct contour, param, name, mode from param_mode where function = 'apply2' and run_id = (select max(run_id) from param_mode) order by contour, param)" "$AOT_TMP_DIR/s17_apply.db")"
if [[ "$got" == "f:- a:read x:read f:- a:write x:keep" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s17_m2_record_param_modes]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# W6: hover on a function shows its modes, per contour, with the reasons.
if python3 - "$LANGWB" <<'PYEOF'
import json, os, subprocess, sys
def send(p, msg):
    body = json.dumps(msg).encode("utf-8")
    p.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
    p.stdin.flush()
def recv(p):
    headers = {}
    while True:
        line = p.stdout.readline().decode("ascii")
        if line in ("\r\n", "\n", ""): break
        k, v = line.split(":", 1)
        headers[k.strip().lower()] = v.strip()
    return json.loads(p.stdout.read(int(headers["content-length"])).decode("utf-8"))
p = subprocess.Popen([sys.argv[1], "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
send(p, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}); recv(p)
send(p, {"jsonrpc": "2.0", "method": "initialized", "params": {}})
uri = "file://" + os.path.abspath("examples/own/apply.own")
send(p, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": uri, "languageId": "own", "version": 1, "text": open("examples/own/apply.own").read()}}})
recv(p)
send(p, {"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover", "params": {
    "textDocument": {"uri": uri}, "position": {"line": 10, "character": 4}}})
h = recv(p)["result"]["contents"]["value"]
for want in ["`apply2(f, a: read, x: read)`", "`apply2(f, a: write, x: keep)`",
             "- `x`: keep, apply2 passes it to 'put', which keeps it (line 11)"]:
    assert want in h, f"missing {want!r} in {h!r}"
send(p, {"jsonrpc": "2.0", "id": 99, "method": "shutdown"}); recv(p)
PYEOF
then PASS=$((PASS + 1)); else echo "FAIL [s17_m2_hover_modes]" >&2; FAIL=$((FAIL + 1)); fi

# Step 17, M3 (docs/STEP17_OWNERSHIP.md): closures. Making one moves or lends
# each capture by the closure's own mode for it.
_expect_file "s17_m3_higher_order" "examples/own/higher_order.own"
_expect_file_error "s17_m3_lend_to_keeper" "examples/own/higher_order_bad.own" "16:17: error: needs an owned value, not a borrow"
_expect_file_error "s17_m3_closure_stored" "examples/own/higher_order_bad.own" "20:17: error: a closure that borrows 'bag' can't be stored in a new object (rule 3)"
# FO-33: at one mode, the nearest reason: the call that keeps it, not the
# new object the result is.
_expect_file_error "fo33_nearest_reason" "examples/own/higher_order_bad.own" "10:17: note: apply passes it to 'keep_it', which keeps it"
_expect_file_error "s17_m3_closure_to_keeper" "examples/own/higher_order_bad.own" "13:19: note: store stores it into field 'f' of another object"
_expect_file_error "s17_m3_moved_into_closure" "examples/own/higher_order_bad.own" "34:2: error: 'owned' was moved into the closure at 32:13"
_expect_file_error "s17_m3_capture_reason" "examples/own/higher_order_bad.own" "32:17: note: the function at 32:13 passes it to 'put', which keeps it"
_expect_file_error "s17_m3_use_while_captured" "examples/own/higher_order_bad.own" "39:10: error: can't use 'bag.n' while 'give' borrows 'bag' mutably (rule 4)"
_expect_file_error "s17_m3_used_up" "examples/own/higher_order_bad.own" "48:2: error: 'take' was used up by a call at 47:2"
_expect_file_error "s17_m3_closure_returned" "examples/own/higher_order_bad.own" "52:2: error: a closure that borrows 'bag' can't be returned (rule 3)"
got="$( ("$LANGWB" examples/own/higher_order_bad.own 2>&1 || true) | grep -c ': error: ' || true)"
if [[ "$got" == "7" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s17_m3_error_count]: expected 7 errors from higher_order_bad.own, got $got" >&2; FAIL=$((FAIL + 1)); fi
# The general pieces, in minilang: a function value's parameters, a
# closure's captures first, with their modes and why.
_expect_stdout "s17_m3_function_params" '
type B = B(v);
type L = Nil | Cons(head, tail);
for_syntax show => fn(f, i) => if i >= analysis_function_param_count(f) then 0 else {
  println(analysis_function_param_name(f, i)); println(analysis_function_param_mode(f, i));
  println(analysis_function_param_mode_reason(f, i)); show(f, i + 1) };
check call apply => { show(syntax_argument(syntax_form(), 0), 0); 0 };
{
  def apply = fn(f, x) => f(x);
  let bag = B(Nil) in let k = 2 in
  apply(fn(x) => { bag.v = Cons(x, bag.v); k }, B(1))
}' "$(printf "bag\n1\nthe function at 11:8 stores into its field 'v'\nk\n0\n\nx\n2\nthe function at 11:8 stores it into field 'head' of a new object\n2")"
# apply keeps x in one contour and reads it in another: the record and hover.
rm -f "$AOT_TMP_DIR/s17_ho.db"
"$LANGWB" explore --record "$AOT_TMP_DIR/s17_ho.db" examples/own/higher_order.own </dev/null >/dev/null 2>&1
got="$("$LANGWB" explore --query "select group_concat(name || ':' || coalesce(mode, '-'), ' ') from (select distinct contour, param, name, mode from param_mode where function = 'apply' and run_id = (select max(run_id) from param_mode) order by contour, param)" "$AOT_TMP_DIR/s17_ho.db")"
if [[ "$got" == "f:- x:read f:read x:keep" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s17_m3_apply_contours]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi

# Step 17, M4 (docs/STEP17_OWNERSHIP.md): drops (W4) and the oracle (W7).
_expect_file "s17_m4_files" "examples/own/files.own"
_expect_file_error "s17_m4_use_after_drop" "examples/own/files_bad.own" "16:2: error: 'f' was dropped at 15:7"
_expect_file_error "s17_m4_use_after_keep" "examples/own/files_bad.own" "22:2: error: 'f' was moved into 'keep_open' at 21:22"
_expect_file_error "s17_m4_drop_a_borrow" "examples/own/files_bad.own" "26:7: error: drop needs an owned value, not a borrow"
_expect_file_error "s17_m4_one_path" "examples/own/files_bad.own" "31:32: error: 'f' is moved on this path but not on the other, and it has a drop"
got="$( ("$LANGWB" examples/own/files_bad.own 2>&1 || true) | grep -c ': error: ' || true)"
if [[ "$got" == "4" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s17_m4_error_count]: expected 4 errors from files_bad.own, got $got" >&2; FAIL=$((FAIL + 1)); fi
# Every accepted Own program runs the same under the oracle, JIT and AOT.
for prog in stack buffer apply tree higher_order files; do
  got="$(OWN_ORACLE=1 "$LANGWB" "examples/own/$prog.own" 2>&1)" || true
  if [[ "$got" == "$(cat "examples/own/$prog.expected")" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s17_m4_oracle_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
for prog in files tree; do
  rm -f "$AOT_TMP_DIR/s17_$prog"
  if OWN_ORACLE=1 "$LANGWB" build "examples/own/$prog.own" -o "$AOT_TMP_DIR/s17_$prog" >/dev/null 2>&1 &&
     [[ "$("$AOT_TMP_DIR/s17_$prog" 2>&1)" == "$(grep -v ': warning: ' "examples/own/$prog.expected")" ]]; then
    PASS=$((PASS + 1)); else echo "FAIL [s17_m4_aot_$prog]" >&2; FAIL=$((FAIL + 1)); fi
done
# A record holding a closure drops what the closure keeps (FO-40, once a
# gap the oracle found); calling it out of the record uses it up.
_expect_file "s17_fo40_closure_in_record" "examples/own/files_gap.own"
got="$(OWN_ORACLE=1 "$LANGWB" examples/own/files_gap.own 2>&1)" || true
if [[ "$got" == "$(cat examples/own/files_gap.expected)" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s17_fo40_oracle]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# FO-39: a value moved on one path only has a drop flag; each path drops
# it once (the oracle traps a second drop), JIT and AOT, freed or not.
_expect_file "s17_fo39_drop_flags" "examples/own/drop_flags.own"
for mode in "OWN_ORACLE=1" "LANGWB_FREE_SCRIBBLE=1"; do
  got="$(env $mode "$LANGWB" examples/own/drop_flags.own 2>&1)" || true
  if [[ "$got" == "$(cat examples/own/drop_flags.expected)" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s17_fo39_drop_flags_$mode]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
rm -f "$AOT_TMP_DIR/s17_drop_flags"
if "$LANGWB" build examples/own/drop_flags.own -o "$AOT_TMP_DIR/s17_drop_flags" >/dev/null 2>&1 &&
   [[ "$("$AOT_TMP_DIR/s17_drop_flags" 2>&1)" == "$(cat examples/own/drop_flags.expected)" ]]; then
  PASS=$((PASS + 1)); else echo "FAIL [s17_fo39_aot]" >&2; FAIL=$((FAIL + 1)); fi
# LANGWB_ALLOC_STATS=1: a built program reports what it allocated and what
# its drops freed (with the collector off, the rest would leak); under the
# JIT, which shares langwb's heap, nothing is reported.
got="$(GC_DONT_GC=1 LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s17_drop_flags" 2>&1 >/dev/null | sed -n 1p)"
if [[ "$got" =~ ^alloc\ bytes=[1-9][0-9]*\ freed_by_drops=[1-9][0-9]*\ \(60\ blocks\)\ not_freed=[0-9]+\ collections=0$ ]]; then
  PASS=$((PASS + 1)); else echo "FAIL [alloc_stats_built]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
got="$(LANGWB_ALLOC_STATS=1 "$LANGWB" examples/own/drop_flags.own 2>&1 >/dev/null)"
if [[ -z "$got" ]]; then PASS=$((PASS + 1)); else echo "FAIL [alloc_stats_jit_silent]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# FO-49: a temporary whose borrow a call returns lives to the end of its
# statement (bound first, dropped after), JIT and AOT, freed or not.
_expect_file "s17_fo49_temporaries" "examples/own/temporaries.own"
for mode in "OWN_ORACLE=1" "LANGWB_FREE_SCRIBBLE=1"; do
  got="$(env $mode "$LANGWB" examples/own/temporaries.own 2>&1)" || true
  if [[ "$got" == "$(cat examples/own/temporaries.expected)" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s17_fo49_temporaries_$mode]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
rm -f "$AOT_TMP_DIR/s17_temporaries"
if "$LANGWB" build examples/own/temporaries.own -o "$AOT_TMP_DIR/s17_temporaries" >/dev/null 2>&1 &&
   [[ "$("$AOT_TMP_DIR/s17_temporaries" 2>&1)" == "$(cat examples/own/temporaries.expected)" ]]; then
  PASS=$((PASS + 1)); else echo "FAIL [s17_fo49_aot]" >&2; FAIL=$((FAIL + 1)); fi
# A match on a borrow, or on a parameter the function reads or writes,
# binds borrows of the parts (FO-24's other half): not dropped there, and
# rule 4 holds while one is in use. Parts out of a value with a drop can't
# be moved (Rust's E0509).
_expect_file "s17_match_borrow" "examples/own/match_borrow.own"
got="$(OWN_ORACLE=1 "$LANGWB" examples/own/match_borrow.own 2>&1)" || true
if [[ "$got" == "$(cat examples/own/match_borrow.expected)" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s17_match_borrow_oracle]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
_expect_file_error "s17_match_clobber" "examples/own/match_borrow_bad.own" \
  "17:39: error: can't assign to 'l' while 'h' borrows 'l.head' (rule 4)"
_expect_file_error "s17_match_clobber_field" "examples/own/match_borrow_bad.own" \
  "20:38: error: can't assign to 'l.head' while 'h' borrows it mutably (rule 4)"
_expect_file_error "s17_match_steal" "examples/own/match_borrow_bad.own" \
  "23:52: error: needs an owned value, not a borrow"
_expect_file_error "s17_match_move_part" "examples/own/match_borrow_bad.own" \
  "26:32: error: can't move 'h' out of a Cons, which has a drop: take it apart by borrowing it (match &...)"
got="$( ("$LANGWB" examples/own/match_borrow_bad.own 2>&1 || true) | grep -c ': error: ' || true)"
if [[ "$got" == "5" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s17_match_error_count]: expected 5 errors from match_borrow_bad.own, got $got" >&2; FAIL=$((FAIL + 1)); fi
# Every constructor given a silent drop: the oracle then tracks every record
# value, and the checker must reject the program or the oracle find
# nothing.
mkdir -p "$AOT_TMP_DIR/drop_everything"
for prog in apply higher_order match_borrow tree; do
  python3 -I tests/own_drop_everything.py "examples/own/$prog.own" > "$AOT_TMP_DIR/drop_everything/$prog.own"
  got="$(OWN_ORACLE=1 "$LANGWB" "$AOT_TMP_DIR/drop_everything/$prog.own" 2>&1)" || true
  if [[ "$got" == "$(cat "examples/own/$prog.expected")" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s17_drop_everything_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
for prog in stack buffer files callbacks; do
  python3 -I tests/own_drop_everything.py "examples/own/$prog.own" > "$AOT_TMP_DIR/drop_everything/$prog.own"
  got="$(OWN_ORACLE=1 "$LANGWB" "$AOT_TMP_DIR/drop_everything/$prog.own" 2>&1)" || true
  if [[ "$got" == *"which has a drop: take it apart by borrowing it"* && "$got" != *"own oracle"* ]]; then
    PASS=$((PASS + 1)); else echo "FAIL [s17_drop_everything_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
# FO-50: a drop frees what it drops. Every program, with every type given
# a drop and freed memory scribbled over, prints the same (a use after a
# free would read the scribble).
for prog in apply higher_order match_borrow tree; do
  got="$(LANGWB_FREE_SCRIBBLE=1 "$LANGWB" "$AOT_TMP_DIR/drop_everything/$prog.own" 2>&1)" || true
  if [[ "$got" == "$(cat "examples/own/$prog.expected")" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [fo50_free_drop_everything_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
for prog in apply buffer callbacks files higher_order match_borrow stack tree; do
  got="$( (LANGWB_FREE_SCRIBBLE=1 "$LANGWB" "examples/own/$prog.own" 2>&1 || true) | grep -v ': warning: ')" || true
  if [[ "$got" == "$(grep -v ': warning: ' "examples/own/$prog.expected")" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [fo50_free_scribbled_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
# FO-43: the oracle checks moves and borrows. With a checker that reports
# nothing (its errors silenced), each mistake below is caught at run time.
mkdir -p "$AOT_TMP_DIR/oracle_moves"
{ printf 'for_syntax own_noerr4 => fn(a, b, c, d) => 0;\nfor_syntax own_noerr2 => fn(a, b) => 0;\n'
  sed 's/syntax_error_note(/own_noerr4(/g; s/syntax_error(/own_noerr2(/g' examples/langs/own.lang; } \
  > "$AOT_TMP_DIR/oracle_moves/quiet.lang"
fo43_case() {
  local name="$1" body="$2" want="$3"
  printf '#lang %s/oracle_moves/quiet\ntype Box = Box(v);\ntype Holder = Holder(b);\nfn keep(b) { b.v = b.v; Holder(b) }\nfn twice(b) { let h = keep(b); b.v }\nfn main() { %s }\n' \
    "$AOT_TMP_DIR" "$body" > "$AOT_TMP_DIR/oracle_moves/$name.own"
  local got
  got="$(OWN_ORACLE=1 "$LANGWB" "$AOT_TMP_DIR/oracle_moves/$name.own" 2>&1)" || true
  if [[ "$got" == *"$want"* ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [fo43_$name]: expected '$want'; got '$got'" >&2; FAIL=$((FAIL + 1)); fi
}
fo43_case use_after_move 'let b = Box(1); let h = keep(b); b.v' "own oracle: 'b' used after it was moved (6:45)"
fo43_case moved_in_loop 'let c = Box(2); let i = 0; while i < 2 { let k = keep(c); i = i + 1 }; 0' \
  "own oracle: 'c' used after it was moved (6:66)"
fo43_case param_moved 'twice(Box(3))' "own oracle: 'b' used after it was moved (5:31)"
fo43_case borrow_outlives_move 'let b = Box(1); let r = &b; let h = keep(b); r.v' \
  "own oracle: 'r' used after what it borrows was moved (6:57)"
fo43_case shared_borrow_then_write 'let b = Box(1); let r = &b; b.v = 5; r.v' \
  "own oracle: 'r' used after what it borrows was changed or used while borrowed (rule 4) (6:49)"
fo43_case mut_borrow_then_read 'let b = Box(1); let r = &mut b; let y = b.v; r.v' \
  "own oracle: 'r' used after what it borrows was changed or used while borrowed (rule 4) (6:57)"
fo43_case assigned_again 'let b = Box(1); let h = keep(b); b = Box(4); b.v' "4"
fo43_case shared_borrow_then_read 'let b = Box(1); let r = &b; let y = b.v; r.v' "1"
# A field set drops the old value by what the field held, not what is
# stored (FO-52: `l.tail = Nil` drops the old Cons); an assignment's value
# is 0, so `set` returns nothing its caller would drop again (FO-53).
mkdir -p "$AOT_TMP_DIR/field_set"
cat > "$AOT_TMP_DIR/field_set/set.own" <<'OWN'
#lang own
type List  = Nil | Cons(head, tail);
type Entry = Entry(name);
type Box   = Box(f);
drop Entry(name) { println(str_concat("drop ", name)) }
fn set(b, e) { b.f = e }
fn clear_rest(l) { l.tail = Nil }
fn main() {
  let b = Box(Entry("old"));
  set(&mut b, Entry("new"));
  let l = Cons(Entry("first"), Cons(Entry("second"), Nil));
  clear_rest(&mut l);
  println("end");
  0
}
OWN
for oracle in 0 1; do
  got="$(OWN_ORACLE=$oracle "$LANGWB" "$AOT_TMP_DIR/field_set/set.own" 2>&1)" || true
  want="$(printf 'drop old\ndrop second\nend\ndrop first\ndrop new\n0')"
  if [[ "$got" == "$want" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s17_fo52_fo53_oracle_$oracle]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
# A lent temporary (`&make("t1")`, owned by no variable) is dropped after
# the call; one whose borrow the call returns is an error (FO-49).
mkdir -p "$AOT_TMP_DIR/temporary"
cat > "$AOT_TMP_DIR/temporary/tmp.own" <<'OWN'
#lang own
type Box = Box(v);
type Entry = Entry(name);
drop Entry(name) { println(str_concat("drop ", name)) }
fn make(n) { Box(Entry(n)) }
fn name_in(b) { b.v.name }
fn inner(b) { &b.v }
fn main() {
  println(name_in(&make("t1")));
  0
}
OWN
for oracle in 0 1; do
  # (`inner` is for tmp_bad.own: here nothing calls it, which Own warns of.)
  got="$( (OWN_ORACLE=$oracle "$LANGWB" "$AOT_TMP_DIR/temporary/tmp.own" 2>&1 || true) | grep -v ': warning: ')" || true
  if [[ "$got" == "$(printf 'drop t1\nt1\n0')" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s17_fo49_temporary_oracle_$oracle]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
sed 's|  println(name_in(&make("t1")));|  let e = inner(\&make("t2"));|' "$AOT_TMP_DIR/temporary/tmp.own" > "$AOT_TMP_DIR/temporary/tmp_bad.own"
_expect_file_error "s17_fo49_temporary_outlived" "$AOT_TMP_DIR/temporary/tmp_bad.own" \
  "9:16: error: a borrow of a temporary: 'inner' returns a borrow of it, which would outlive it: bind it to a local first"
# FO-40: one field holding closures of different functions. They keep the
# same captures, so they drop alike (with the oracle too).
for oracle in 0 1; do
  got="$(OWN_ORACLE=$oracle "$LANGWB" examples/own/callbacks.own 2>&1)" || true
  if [[ "$got" == "$(cat examples/own/callbacks.expected)" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s17_fo40_callbacks_oracle_$oracle]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
# Closures that keep different captures, or a plain function, in one field:
# the drop asks which function it is (`closure_is`). JIT, oracle, freed
# and scribbled, AOT.
_expect_file "s17_fo40_callbacks_differ" "examples/own/callbacks_differ.own"
for mode in "OWN_ORACLE=1" "LANGWB_FREE_SCRIBBLE=1"; do
  got="$(env $mode "$LANGWB" examples/own/callbacks_differ.own 2>&1)" || true
  if [[ "$got" == "$(cat examples/own/callbacks_differ.expected)" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s17_fo40_callbacks_differ_$mode]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
rm -f "$AOT_TMP_DIR/s17_callbacks_differ"
if "$LANGWB" build examples/own/callbacks_differ.own -o "$AOT_TMP_DIR/s17_callbacks_differ" >/dev/null 2>&1 &&
   [[ "$("$AOT_TMP_DIR/s17_callbacks_differ" 2>&1)" == "$(cat examples/own/callbacks_differ.expected)" ]]; then
  PASS=$((PASS + 1)); else echo "FAIL [s17_fo40_callbacks_differ_aot]" >&2; FAIL=$((FAIL + 1)); fi
sed 's/fn fire(c) { match c { Callback(g) => g(10) } }/fn fire(c) { match c { Callback(g) => { g(10); g(10) } } }/' \
    examples/own/callbacks.own > "$AOT_TMP_DIR/callbacks_twice.own"
_expect_file_error "s17_fo40_callbacks_used_up" "$AOT_TMP_DIR/callbacks_twice.own" \
  "13:47: error: 'g' was used up by a call at 13:40"
# Compiled meta modules are cached on disk (LANGWB_META_CACHE): a second
# run compiles none and prints the same; a damaged entry is compiled again.
MC="$AOT_TMP_DIR/meta_cache"
mkdir -p "$MC"
got1="$(LANGWB_META_CACHE="$MC" "$LANGWB" examples/own/tree.own 2>&1)" || true
n1="$(ls "$MC" | wc -l)"
got2="$(LANGWB_META_CACHE="$MC" "$LANGWB" examples/own/tree.own 2>&1)" || true
n2="$(ls "$MC" | wc -l)"
if [[ "$got1" == "$(cat examples/own/tree.expected)" && "$got2" == "$got1" && "$n1" -gt 0 && "$n2" == "$n1" ]]; then
  PASS=$((PASS + 1)); else echo "FAIL [meta_cache_warm]: $n1 then $n2 entries; got '$got2'" >&2; FAIL=$((FAIL + 1)); fi
for f in "$MC"/*.o; do printf 'not an object' > "$f"; done
got3="$(LANGWB_META_CACHE="$MC" "$LANGWB" examples/own/tree.own 2>&1)" || true
if [[ "$got3" == "$got1" ]] && ! grep -q 'not an object' "$MC"/*.o; then PASS=$((PASS + 1)); else
  echo "FAIL [meta_cache_damaged]: got '$got3'" >&2; FAIL=$((FAIL + 1)); fi
# Entries are named by content: another build (a copy of langwb is one)
# overwrites them rather than adding to them. A run that writes to a cache
# prunes entries unused for 30 days and temporaries over a day old; one
# used since stays.
cp "$LANGWB" "$AOT_TMP_DIR/langwb_rebuilt"
got4="$(LANGWB_META_CACHE="$MC" "$AOT_TMP_DIR/langwb_rebuilt" examples/own/tree.own 2>&1)" || true
n4="$(ls "$MC" | wc -l)"
if [[ "$got4" == "$got1" && "$n4" == "$n1" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [meta_cache_rebuild_overwrites]: $n1 then $n4 entries; got '$got4'" >&2; FAIL=$((FAIL + 1)); fi
for which in META GRAMMAR; do
  PD="$AOT_TMP_DIR/prune_$which"
  mkdir -p "$PD"
  python3 -c '
import os, sys, time
now = time.time()
for path, days in ((sys.argv[1], 40), (sys.argv[2], 2), (sys.argv[3], 10)):
    open(path, "a").close()
    t = now - days * 86400
    os.utime(path, (t, t))
' "$PD/old.o" "$PD/half.o.tmp.123" "$PD/recent.o"
  env "LANGWB_${which}_CACHE=$PD" "$LANGWB" examples/own/tree.own >/dev/null 2>&1 || true
  left="$(ls "$PD" | grep -E '^(old|half|recent)' | tr '\n' ' ')"
  if [[ "$left" == "recent.o " ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [cache_prune_$which]: left '$left'" >&2; FAIL=$((FAIL + 1)); fi
done
# FO-30: a function or closure nothing calls has no analysis; Own warns at
# each (not at `main`, a `drop`, a closure inside an unreached function, or
# a function reached only through its contour copies, as in tree.own).
mkdir -p "$AOT_TMP_DIR/unreached"
cat > "$AOT_TMP_DIR/unreached/u.own" <<'OWN'
#lang own
type File = File(name);
type Holder = Holder(f);
drop File(name) { println(str_concat("close ", name)) }
fn discard(f) { drop(f) }
fn twice() {
  let a = File("a");
  discard(a);
  discard(a)
}
fn make() {
  let a = File("b");
  Holder(|y| discard(a))
}
fn main() {
  let a = File("m");
  let h = Holder(|y| y + 1);
  0
}
OWN
got="$("$LANGWB" "$AOT_TMP_DIR/unreached/u.own" 2>&1 | grep -o '[0-9]*:[0-9]*: warning' | tr '\n' ' ')" || true
if [[ "$got" == "5:10: warning 6:8: warning 11:7: warning 17:17: warning " ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s17_fo30_unreached_warnings]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
got="$("$LANGWB" examples/own/tree.own 2>&1 | grep -c ': warning: ' || true)"
if [[ "$got" == "0" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s17_fo30_contour_copies_reached]: $got warnings in tree.own" >&2; FAIL=$((FAIL + 1)); fi
# The oracle's birth hook wraps a constructor call before the call around
# it reads its marks: an owned argument to a parameter the callee never
# uses is still dropped after the call.
cat > "$AOT_TMP_DIR/unreached/unused_param.own" <<'OWN'
#lang own
type File = File(name);
type Holder = Holder(f);
drop File(name) { println(str_concat("close ", name)) }
fn mk(f) { Holder(0) }
fn main() {
  let h = mk(File("x"));
  0
}
OWN
for oracle in 0 1; do
  got="$(OWN_ORACLE=$oracle "$LANGWB" "$AOT_TMP_DIR/unreached/unused_param.own" 2>&1)" || true
  if [[ "$got" == "$(printf 'close x\n0')" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s17_oracle_unused_param_$oracle]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
# The LSP: the twin's errors as diagnostics; hover shows `drop` keeping.
_lsp_expect "s17_m4_lsp_files_bad" "$PWD/examples/own/files_bad.own" '[]' \
  "DIAG 15:2 'f' was dropped at 15:7 | 21:2 'f' was moved into 'keep_open' at 21:22 | 25:7 drop needs an owned value, not a borrow | 30:32 'f' is moved on this path but not on the other, and it has a drop: drop it on the other (drop(f))"
_lsp_expect "s17_m4_lsp_hover_discard" "$PWD/examples/own/files.own" '[["h",19,4]]' \
  "$(printf '%s\n' "DIAG 47:15 Own can't fully check this: nothing calls it, so the analysis never reached it" "H discard : function 'discard'" '' 'Parameter modes:' '' '`discard(f: keep)`' \
    "- \`f\`: keep, discard drops it (line 20)")"
# The general pieces, in minilang: a check's note for an analysis macro
# (`syntax_annotate`), the compile-time store, and a primitive that keeps.
_expect_stdout "s17_m4_annotate" '
prim mark transfer => transfer_result_argument(0);
check core let => { syntax_annotate(syntax_core_child(syntax_form(), "rhs"), "k", 7); 0 };
analysis_macro mark => syntax_int64(syntax_property(syntax_form(), "k"));
{ def f = fn(a) => { let y = mark(a) in y }; println(f(1)); f("s") }' "$(printf '7\n7')"
_expect_stdout "s17_m4_compile_time_store" '
macro remember => { compile_time_set("seen", 41); syntax_int64(0) };
macro recall => syntax_int64(compile_time_get("seen") + 1);
{ remember(); println(recall()); 0 }' "$(printf '42\n0')"
# A closure's captures, counted (FO-29): its first parameters.
_expect_stdout "s17_m4_capture_count" '
type B = B(v);
check call keep => { let a = syntax_argument(syntax_form(), 0) in { println(analysis_function_capture_count(a)); println(analysis_function_param_count(a)) }; 0 };
{ def keep = fn(f) => f(1); let bag = B(1) in let k = 2 in let c = fn(x) => bag.v + k + x in keep(c) }' "$(printf '2\n3\n4')"
_expect_stdout "s17_m4_transfer_keeps" '
type B = B(v);
prim sink transfer => { transfer_keeps(0); transfer_result_int64() };
analysis_macro sink => syntax_int64(0);
check call give => { println(analysis_param_mode(syntax_form(), 0)); 0 };
{ def give = fn(x) => sink(x); give(B(1)) }' "$(printf '2\n0')"

# Step 17, M5 (W8): borrows in results, and implicit borrows. tree.own's
# entry_ref returns a borrow of a parameter (its tests are with M2's).
# examples/own/implicit/ is each program and twin with no `&` at call
# sites: the programs run the same (JIT, oracle, AOT), and each twin
# still has one error per function.
for prog in stack buffer apply tree higher_order files; do
  _expect_file "s17_m5_implicit_$prog" "examples/own/implicit/$prog.own"
  # (A warning's line is the twin's own: compare what the program prints.)
  got="$( (OWN_ORACLE=1 "$LANGWB" "examples/own/implicit/$prog.own" 2>&1 || true) | grep -v ': warning: ')" || true
  if [[ "$got" == "$(grep -v ': warning: ' "examples/own/$prog.expected")" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s17_m5_implicit_oracle_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
rm -f "$AOT_TMP_DIR/s17_implicit_tree"
if "$LANGWB" build examples/own/implicit/tree.own -o "$AOT_TMP_DIR/s17_implicit_tree" >/dev/null 2>&1 &&
   [[ "$("$AOT_TMP_DIR/s17_implicit_tree" 2>&1)" == "$(cat examples/own/tree.expected)" ]]; then
  PASS=$((PASS + 1)); else echo "FAIL [s17_m5_implicit_aot_tree]" >&2; FAIL=$((FAIL + 1)); fi
for f in stack_bad:7 apply_bad:2 tree_bad:8 buffer_bad:5 higher_order_bad:7 files_bad:4; do
  got="$( ("$LANGWB" "examples/own/implicit/${f%%:*}.own" 2>&1 || true) | grep -c ': error: ' || true)"
  if [[ "$got" == "${f##*:}" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s17_m5_implicit_errors_${f%%:*}]: expected ${f##*:} errors, got $got" >&2; FAIL=$((FAIL + 1)); fi
done
_expect_file_error "s17_m5_implicit_lend_twice" "examples/own/implicit/buffer_bad.own" "21:12: error: can't lend 'b' mutably to this call: argument 1 lends it (rule 4)"
_expect_file_error "s17_m5_implicit_write_shared" "examples/own/implicit/stack_bad.own" "26:7: error: needs &mut, not &"
_expect_file_error "s17_m5_implicit_keep_moves" "examples/own/implicit/apply_bad.own" "24:10: error: 'b1' was moved into 'apply2' at 23:19"
_expect_file_error "s17_m5_implicit_result_conflict" "examples/own/implicit/tree_bad.own" "32:2: error: can't assign to 'm.root' while 'r' borrows 'm' (rule 4)"
# Hover says which parameters the result borrows.
_lsp_expect "s17_m5_lsp_hover_entry_ref" "$PWD/examples/own/tree.own" '[["h",47,4]]' \
  "$(printf '%s\n' 'DIAG ' "H entry_ref : function 'entry_ref'" '' 'Parameter modes:' '' '`entry_ref(t: read, k, missing: read)`' \
    '- `t`: read, entry_ref returns a borrow of it' '- `missing`: read, entry_ref returns a borrow of it')"
# The general pieces, in minilang: a primitive whose result lends its
# argument (`transfer_result_lends`), and a call's result borrowing an
# argument (`analysis_result_borrow`: 1 shared, 2 mutable), through a
# function that forwards it (`first` is checked at both its calls); the
# parameter is read, or written, not kept.
_expect_stdout "s17_m5_result_borrow" '
type L = Nil | Cons(head, tail);
type B = B(v);
prim lend transfer => transfer_result_lends(0, 0);
prim lendm transfer => transfer_result_lends(0, 1);
analysis_macro lend => syntax_argument(syntax_form(), 0);
analysis_macro lendm => syntax_argument(syntax_form(), 0);
check call first => { println(analysis_result_borrow(syntax_form(), 0)); println(analysis_param_mode(syntax_form(), 0)); 0 };
check call firstm => { println(analysis_result_borrow(syntax_form(), 0)); println(analysis_param_mode(syntax_form(), 0)); 0 };
check call via => { println(analysis_result_borrow(syntax_form(), 0)); println(analysis_param_mode(syntax_form(), 0)); 0 };
{
  def first = fn(l) => lend(l.head);
  def firstm = fn(l) => lendm(l.head);
  def via = fn(l) => first(l);
  let l = Cons(B(1), Nil) in
  first(l).v + firstm(l).v + via(l).v
}' "$(printf '1\n0\n1\n0\n2\n1\n1\n0\n3')"

# A JIT run that ends on its own says how, and langwb exits as the built
# program would: a signal is 128 + its number (FO-44; a crash was only
# "evaluation failed", exit 1).
mkdir -p "$AOT_TMP_DIR/run_end"
printf 'prim boom_abort c_call "abort" () -> void;\nprim boom_exit c_call "exit" (int64) -> void;\n' \
  > "$AOT_TMP_DIR/run_end/boom.lang"
printf '#lang boom\nboom_abort(); 1\n' > "$AOT_TMP_DIR/run_end/abort.ml"
printf '#lang boom\nboom_exit(70); 1\n' > "$AOT_TMP_DIR/run_end/exit.ml"
for case in "abort|134|langwb: error: the program was killed by signal 6 (" \
            "exit|70|langwb: error: the program exited with status 70"; do
  IFS='|' read -r name want_rc want_out <<<"$case"
  rc=0
  got="$(LANGWB_LANG_PATH="$AOT_TMP_DIR/run_end" "$LANGWB" "$AOT_TMP_DIR/run_end/$name.ml" 2>&1)" || rc=$?
  if [[ "$rc" == "$want_rc" && "$got" == "$want_out"* ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [run_end_$name]: rc $rc, got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done

# Step 18, M0 (docs/STEP18_CONCURRENCY.md §10): the spike's answers, in
# minilang (examples/own/m0_tasks/). LANGWB_DEBUG_EFFECTS prints each object
# group (where it is made, written or not) and each contour's reads and
# writes. SEP runs the program as `#lang shared_ml` (`separate written
# objects;`, the store demand). The spike's root demand (the `task...`
# functions) is gone: Own's `spawn` names the roots (s18_m3_own_cells). Each case: name | env |
# program | a line the output must have (an extended regex) | a line it
# must not have.
cp examples/own/m0_tasks/shared_ml.lang "$STG/"
s18_effects() {
  local env="$1" prog="$2" file="examples/own/m0_tasks/$2.ml"
  if [[ " $env " == *" SEP "* ]]; then
    file="$STG/$prog.ml"
    # In place of the first line (a comment), so the lines are the same.
    { echo "#lang shared_ml"; tail -n +2 "examples/own/m0_tasks/$prog.ml"; } >"$file"
    env="${env//SEP/}"
  fi
  env $env LANGWB_DEBUG_EFFECTS=1 "$LANGWB" "$file" 2>&1 </dev/null
}
SPLIT="SEP"
for case in \
  "dag_unwritten||dag|group Node::Node#[0-9]+ made at \[9:13 10:10 11:10 12:13\] .* UNWRITTEN| written" \
  "dag_split_one_group||dag_split|group Node::Node#[0-9]+ made at \[10:13 11:10 12:10 13:13\] .* written|UNWRITTEN.*Node::Node|" \
  "dag_split_store_demand|$SPLIT|dag_split|group Node::Node#[0-9]+ made at \[10:13 11:10 12:10\] .* UNWRITTEN|" \
  "dag_split_cons_unwritten|$SPLIT|dag_split|group List::Cons#[0-9]+ made at .* UNWRITTEN|" \
  "dag_helper_one_group||dag_helper|group Node::Node#[0-9]+ made at \[11:13 12:13\] .* written|" \
  "dag_helper_store_demand|SEP|dag_helper|group Node::Node#[0-9]+ made at \[11:13\] .* UNWRITTEN|" \
  "cells_seen_unwritten|$SPLIT|cells|group Shared::Shared#[0-9]+ made at \[20:13\] .* UNWRITTEN|" \
  "par_map_show_reads|$SPLIT|par_map|task_each_3/es[0-9]+ .* writes \[ \] calls|" \
  "par_map_tally_writes|$SPLIT|par_map|task_each_3/es[0-9]+ .* writes \[ Shared::Shared#[0-9]+ \] calls|"; do
  IFS='|' read -r name env prog want unwanted <<<"$case"
  got="$(s18_effects "$env" "$prog")"
  if grep -Eq -- "$want" <<<"$got" && { [[ -z "$unwanted" ]] || ! grep -Eq -- "$unwanted" <<<"$got"; }; then
    PASS=$((PASS + 1))
  else
    echo "FAIL [s18_m0_$name]: wanted /$want/${unwanted:+, not /$unwanted/}; got:" >&2
    echo "$got" | head -20 >&2
    FAIL=$((FAIL + 1))
  fi
done
# Whether two tasks write the same groups: one group for both before the
# demand, one each after it; a real race (counter_bad) stays one.
s18_writes() { s18_effects "$1" "$2" | grep -E "contour __wb_deffn_$3_[0-9]+/" | sed -E 's/.* writes \[([^]]*)\].*/\1/'; }
for case in "cells_one_group||cells|same" "cells_deep_one_group||cells_deep|same" \
            "counter_bad_stays_one|$SPLIT|counter_bad|same"; do
  IFS='|' read -r name env prog want <<<"$case"
  w1="$(s18_writes "$env" "$prog" task1)" w2="$(s18_writes "$env" "$prog" task2)"
  if [[ -z "$w1" || -z "$w2" ]]; then got=missing; elif [[ "$w1" == "$w2" ]]; then got=same; else got=differ; fi
  if [[ "$got" == "$want" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s18_m0_$name]: the tasks' writes are $got ('$w1' / '$w2'), expected $want" >&2; FAIL=$((FAIL + 1)); fi
done

# Step 18, M1 (rule 8): a value nothing writes, with no drop, is shared, not
# moved (docs/STEP18_CONCURRENCY.md §2.2). Each program runs the same under
# the JIT, AOT and the oracle; each twin's error names the write that stops
# sharing, and the call that reaches it.
for prog in dag dag_split persist; do
  _expect_file "s18_m1_$prog" "examples/own/$prog.own"
  got="$(OWN_ORACLE=1 "$LANGWB" "examples/own/$prog.own" 2>&1)" || true
  if [[ "$got" == "$(cat "examples/own/$prog.expected")" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s18_m1_${prog}_oracle]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
  rm -f "$AOT_TMP_DIR/s18_$prog"
  if "$LANGWB" build "examples/own/$prog.own" -o "$AOT_TMP_DIR/s18_$prog" >/dev/null 2>&1 &&
     [[ "$("$AOT_TMP_DIR/s18_$prog" 2>&1)" == "$(cat "examples/own/$prog.expected")" ]]; then
    PASS=$((PASS + 1)); else echo "FAIL [s18_m1_${prog}_aot]" >&2; FAIL=$((FAIL + 1)); fi
done
_expect_file_error "s18_m1_dag_bad" "examples/own/dag_bad.own" "23:25: error: 'leaf' was moved into 'Cons' at 22:25"
_expect_file_error "s18_m1_dag_bad_write" "examples/own/dag_bad.own" \
  "17:17: note: it can't be shared: a Node it may be is written here"
_expect_file_error "s18_m1_dag_bad_call" "examples/own/dag_bad.own" "21:2: note: the write is reached through this call"
_expect_file_error "s18_m1_persist_bad" "examples/own/persist_bad.own" "16:18: error: 'tail' was moved into 'Cons' at 15:18"
_expect_file_error "s18_m1_persist_bad_write" "examples/own/persist_bad.own" \
  "11:22: note: it can't be shared: a Cons it may be is written here"
# A borrow of a value that may be shared can be stored, as the value can
# (persist.own's `insert` builds new nodes from a `match`'s borrowed parts).
got="$("$LANGWB" examples/own/persist.own 2>&1 | grep -c "can't be stored" || true)"
if [[ "$got" == "0" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s18_m1_store_shared_borrow]: $got rule 3 errors in persist.own" >&2; FAIL=$((FAIL + 1)); fi
# With every type given a drop, nothing is shared: the twins' moves are
# errors again (and the oracle agrees with the checker).
for prog in dag persist; do
  python3 -I tests/own_drop_everything.py "examples/own/$prog.own" > "$AOT_TMP_DIR/drop_everything/$prog.own"
  got="$(OWN_ORACLE=1 "$LANGWB" "$AOT_TMP_DIR/drop_everything/$prog.own" 2>&1)" || true
  if [[ "$got" == *"error: "* && "$got" != *"own oracle"* ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s18_m1_drop_everything_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done

# Step 18, M2: `scope` and `spawn`, run in order at the scope's end (W4). A
# task's borrows last to the scope's end (rule 9), so rule 4 rejects a
# `&mut` two tasks take, and the parent using what a task borrows; a value
# rule 8 shares can be kept by every task.
for prog in par_sum par_read; do
  _expect_file "s18_m2_$prog" "examples/own/$prog.own"
  got="$(OWN_ORACLE=1 "$LANGWB" "examples/own/$prog.own" 2>&1)" || true
  if [[ "$got" == "$(cat "examples/own/$prog.expected")" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s18_m2_${prog}_oracle]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
  rm -f "$AOT_TMP_DIR/s18_$prog"
  if "$LANGWB" build "examples/own/$prog.own" -o "$AOT_TMP_DIR/s18_$prog" >/dev/null 2>&1 &&
     [[ "$("$AOT_TMP_DIR/s18_$prog" 2>&1)" == "$(cat "examples/own/$prog.expected")" ]]; then
    PASS=$((PASS + 1)); else echo "FAIL [s18_m2_${prog}_aot]" >&2; FAIL=$((FAIL + 1)); fi
done
_expect_file_error "s18_m2_two_tasks_mut" "examples/own/par_sum_bad.own" \
  "20:33: error: can't lend 'total' mutably while the task spawned at 19:4 borrows it mutably (rule 4)"
_expect_file_error "s18_m2_scope_note" "examples/own/par_sum_bad.own" \
  "19:4: note: spawned here: it may run until its scope ends (rule 9)"
_expect_file_error "s18_m2_parent_reads" "examples/own/par_sum_bad.own" \
  "29:12: error: can't use 'total.n' while the task spawned at 28:4 borrows 'total' mutably (rule 4)"
_expect_file_error "s18_m2_task_moves" "examples/own/par_read_bad.own" \
  "23:24: error: 'root' was moved into the task spawned at 22:4"
_expect_file_error "s18_m2_task_reason" "examples/own/par_read_bad.own" \
  "22:12: note: the task spawned at 22:4 passes it to 'see', which keeps it"
_expect_file_error "s18_m2_task_unshared" "examples/own/par_read_bad.own" \
  "14:17: note: it can't be shared: a Node it may be is written here"
# Tasks run at the scope's end, the last spawned first, after the parent's
# code in the scope.
cat > "$STG/order.own" <<'OWN'
#lang own
fn main() {
  scope {
    spawn { println(1); }
    println(0);
    spawn { println(2); }
  }
  println(3);
}
OWN
got="$("$LANGWB" "$STG/order.own" 2>&1 | tr '\n' ' ')"
if [[ "$got" == "0 2 1 3 0 " ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s18_m2_order]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi

# Step 18, M3: cells (`shared`, `get`, `set`), mutexes (`mutex`, `lock`), and
# rule 10: two pieces of code that may run at once (two tasks of a scope, or
# a task and its parent's code after the spawn) can't touch one cell with a
# write among them, directly or through calls (W1's effects).
_expect_file "s18_m3_counter" "examples/own/counter.own"
got="$(OWN_ORACLE=1 "$LANGWB" examples/own/counter.own 2>&1)" || true
if [[ "$got" == "$(cat examples/own/counter.expected)" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s18_m3_counter_oracle]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
rm -f "$AOT_TMP_DIR/s18_counter"
if "$LANGWB" build examples/own/counter.own -o "$AOT_TMP_DIR/s18_counter" >/dev/null 2>&1 &&
   [[ "$("$AOT_TMP_DIR/s18_counter" 2>&1)" == "$(cat examples/own/counter.expected)" ]]; then
  PASS=$((PASS + 1)); else echo "FAIL [s18_m3_counter_aot]" >&2; FAIL=$((FAIL + 1)); fi
_expect_file_error "s18_m3_race" "examples/own/counter_bad.own" \
  "28:4: error: tasks may race on the shared cell made at 25:13 (rule 10)"
_expect_file_error "s18_m3_race_first" "examples/own/counter_bad.own" "27:36: note: written here, in the task spawned at 27:4"
_expect_file_error "s18_m3_race_second" "examples/own/counter_bad.own" "28:37: note: written here, in the task spawned at 28:4"
_expect_file_error "s18_m3_race_help" "examples/own/counter_bad.own" \
  "25:13: note: help: make it a mutex, or give each task its own cell"
cat > "$STG/races.own" <<'OWN'
#lang own
fn bump(c) { set(c, get(c) + 1) }
fn parent_writes() {
  let c = shared(0);
  scope {
    spawn { println(get(c)); }
    set(c, 5);
  }
  get(c)
}
fn through_call() {
  let c = shared(0);
  scope {
    spawn { bump(c); }
    spawn { println(get(c)); }
  }
  get(c)
}
fn main() { parent_writes(); through_call() }
OWN
_expect_file_error "s18_m3_parent_writes" "$STG/races.own" \
  "7:4: error: a task and its parent may race on the shared cell made at"
_expect_file_error "s18_m3_parent_note" "$STG/races.own" "7:4: note: written here, in the parent's code, while that task may run"
_expect_file_error "s18_m3_through_call" "$STG/races.own" "2:13: note: written here, in the task spawned at 14:4"
cat > "$STG/reads.own" <<'OWN'
#lang own
type Count = Count(n);
fn main() {
  let c = shared(7);
  let m = mutex(Count(0));
  scope {
    spawn { println(get(c)); lock m as x { x.n = x.n + 1; } }
    spawn { println(get(c)); lock m as x { x.n = x.n + 2; } }
    println(get(c));
  }
  set(c, 1);
  lock m as x { println(x.n); }
  println(get(c));
}
OWN
# Each task's cells are its own, even made by one helper, one or two calls
# deep (W2's root demand: a `spawn`'s closure is a root, M3); a cell the
# parent makes with that helper is still one cell.
cat > "$STG/own_cells.own" <<'OWN'
#lang own
fn fresh() { shared(0) }
fn deeper() { fresh() }
fn work(k) { let c = fresh(); set(c, get(c) + k); get(c) }
fn work2(k) { let c = deeper(); set(c, get(c) + k); get(c) }
fn main() {
  scope {
    spawn { println(work(1)); println(work2(3)); }
    spawn { println(work(2)); println(work2(4)); }
  }
}
OWN
got="$("$LANGWB" "$STG/own_cells.own" 2>&1 | tr '\n' ' ')"
if [[ "$got" == "2 4 1 3 0 " ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s18_m3_own_cells]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
cat > "$STG/shared_fresh.own" <<'OWN'
#lang own
fn fresh() { shared(0) }
fn main() {
  let c = fresh();
  scope {
    spawn { set(c, 1); }
    spawn { set(c, 2); }
  }
  println(get(c));
}
OWN
_expect_file_error "s18_m3_shared_fresh" "$STG/shared_fresh.own" \
  "7:4: error: tasks may race on the shared cell made at 2:13 (rule 10)"
got="$("$LANGWB" "$STG/reads.own" 2>&1 | tr '\n' ' ')"
if [[ "$got" == "7 7 7 3 1 0 " ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s18_m3_reads_and_locks]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi

# Step 18, M4: per-cell and per-contour races, nested scopes, and W6. Each
# program runs the same under the JIT, AOT and the oracle.
for prog in cells par_map nested; do
  _expect_file "s18_m4_$prog" "examples/own/$prog.own"
  got="$(OWN_ORACLE=1 "$LANGWB" "examples/own/$prog.own" 2>&1)" || true
  if [[ "$got" == "$(cat "examples/own/$prog.expected")" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s18_m4_${prog}_oracle]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
  rm -f "$AOT_TMP_DIR/s18_$prog"
  if "$LANGWB" build "examples/own/$prog.own" -o "$AOT_TMP_DIR/s18_$prog" >/dev/null 2>&1 &&
     [[ "$("$AOT_TMP_DIR/s18_$prog" 2>&1)" == "$(cat "examples/own/$prog.expected")" ]]; then
    PASS=$((PASS + 1)); else echo "FAIL [s18_m4_${prog}_aot]" >&2; FAIL=$((FAIL + 1)); fi
done
_expect_file_error "s18_m4_cells_bad" "examples/own/cells_bad.own" \
  "28:4: error: a task and its parent may race on the shared cell made at 24:13 (rule 10)"
_expect_file_error "s18_m4_cells_bad_read" "examples/own/cells_bad.own" "18:16: note: read here, in the task spawned at 27:4"
_expect_file_error "s18_m4_par_map_bad" "examples/own/par_map_bad.own" \
  "15:6: error: a task and its parent may race on the shared cell made at 22:14 (rule 10)"
_expect_file_error "s18_m4_par_map_bad_call" "examples/own/par_map_bad.own" \
  "24:18: note: written here, in the call at 15:6 in the parent's code, while that task may run"
_expect_file_error "s18_m4_par_map_bad_contour" "examples/own/par_map_bad.own" \
  "24:2: note: the race is in the calls from here (not every call races)"
_expect_file_error "s18_m4_nested_bad" "examples/own/nested_bad.own" \
  "21:4: error: tasks may race on the shared cell made at 10:14 (rule 10)"
_expect_file_error "s18_m4_nested_bad_subtasks" "examples/own/nested_bad.own" \
  "17:8: error: tasks may race on the shared cell made at 10:14 (rule 10)"
# W6: hover on a spawn shows what its task reads and writes; on a value,
# whether nothing writes it or the write that stops it.
got="$(cd examples/own && python3 "$AOT_TMP_DIR/lsp_query.py" "$LANGWB_ABS" cells.own '[["h",27,4]]' 2>&1)"
if grep -q "^- OwnCell::OwnCell made at 9:17, written at line 14" <<<"$got" &&
   grep -q "^- OwnCell::OwnCell made at 26:13, read at line 20" <<<"$got"; then PASS=$((PASS + 1)); else
  echo "FAIL [s18_m4_hover_task]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
got="$(cd examples/own && python3 "$AOT_TMP_DIR/lsp_query.py" "$LANGWB_ABS" dag_split.own '[["h",20,6],["h",23,6]]' 2>&1)"
if grep -q "^Unwritten: nothing writes it, or anything it reaches." <<<"$got" &&
   grep -q "^Written: a Node it may be is written (line 18), through the call at line 25." <<<"$got"; then
  PASS=$((PASS + 1)); else echo "FAIL [s18_m4_hover_sharing]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# The explorer's record has the effects, with the call per contour.
rm -f "$STG/pm.db"
"$LANGWB" explore --record "$STG/pm.db" examples/own/par_map_bad.own >/dev/null 2>&1 </dev/null || true
got="$(python3 -c "import sqlite3,sys; c=sqlite3.connect(sys.argv[1]); print(c.execute(\"select count(*) from effect where kind='write' and type like 'OwnCell%' and via_line=24\").fetchone()[0])" "$STG/pm.db" 2>&1)"
if [[ "$got" =~ ^[1-9] ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s18_m4_record_effects]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi

# Step 18, M5 (W5): the oracle checks rule 10 and rule 8 at run time. With
# a checker that reports nothing (FO-43's quiet Own), each race twin traps
# at an access that races; with one that shares every value it moves, a
# store into the shared value traps. (The programs run the same under the
# oracle: the s18_m1..m4 tests.)
mkdir -p "$STG/w5"
{ printf 'for_syntax own_noerr4 => fn(a, b, c, d) => 0;\nfor_syntax own_noerr2 => fn(a, b) => 0;\n'
  sed 's/syntax_error_note(/own_noerr4(/g; s/syntax_error(/own_noerr2(/g' examples/langs/own.lang; } > "$STG/w5/quiet.lang"
for case in \
  "counter_bad|a shared cell read while code that may run at the same time writes it (27:46)" \
  "cells_bad|a shared cell read while code that may run at the same time writes it (18:16)" \
  "par_map_bad|a shared cell read while code that may run at the same time writes it (24:29)" \
  "nested_bad|a shared cell written while code that may run at the same time reads it (17:45)"; do
  IFS='|' read -r prog want <<<"$case"
  sed "1s|.*|#lang $STG/w5/quiet|" "examples/own/$prog.own" > "$STG/w5/$prog.own"
  got="$(OWN_ORACLE=1 "$LANGWB" "$STG/w5/$prog.own" 2>&1)" || true
  if [[ "$got" == *"own oracle: a race (rule 10): $want"* ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s18_m5_oracle_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
sed 's/^  if analysis_is_unwritten(u) then own_set_needs_drop(/  if true then own_set_needs_drop(/' \
  "$STG/w5/quiet.lang" > "$STG/w5/allshare.lang"
cat > "$STG/w5/share_bug.own" <<OWN
#lang $STG/w5/allshare
type Node = Node(label, n);
type List = Nil | Cons(head, tail);
fn rename(n) { n.label = "renamed"; }
fn main() {
  let a = Node("a", 1);
  let l = Cons(a, Nil);
  rename(&mut a);
  println(a.label);
}
OWN
got="$(OWN_ORACLE=1 "$LANGWB" "$STG/w5/share_bug.own" 2>&1)" || true
if [[ "$got" == *"own oracle: a shared value written: 'n.label' (4:17)"* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s18_m5_oracle_shared_write]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# The LSP shows the twins' errors, with their notes.
for case in \
  "counter_bad|DIAG 27:4 tasks may race on the shared cell made at 25:13 (rule 10)" \
  "par_map_bad|DIAG 14:6 a task and its parent may race on the shared cell made at 22:14 (rule 10)" \
  "par_sum_bad|DIAG 19:33 can't lend 'total' mutably while the task spawned at 19:4 borrows it mutably (rule 4) | 28:12 can't use 'total.n' while the task spawned at 28:4 borrows 'total' mutably (rule 4)"; do
  IFS='|' read -r prog want <<<"$case"
  want="${case#*|}"
  got="$(cd examples/own && python3 "$AOT_TMP_DIR/lsp_query.py" "$LANGWB_ABS" "$prog.own" '[]' 2>&1)"
  if [[ "$got" == "$want" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s18_m5_lsp_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
got="$(cd examples/own && python3 - "$LANGWB_ABS" <<'PY' 2>&1
import json, os, subprocess, sys
p = subprocess.Popen([sys.argv[1], "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
def send(m):
    b = json.dumps(m).encode(); p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(b) + b); p.stdin.flush()
def recv():
    n = 0
    while True:
        l = p.stdout.readline().decode()
        if l in ("\r\n", "\n"): break
        if l.lower().startswith("content-length"): n = int(l.split(":")[1])
    return json.loads(p.stdout.read(n))
send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}); recv()
send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {
    "uri": "file://" + os.path.abspath("counter_bad.own"), "languageId": "x", "version": 1,
    "text": open("counter_bad.own").read()}}})
d = recv()["params"]["diagnostics"][0]
print(" | ".join(r["message"] for r in d.get("relatedInformation", [])))
send({"jsonrpc": "2.0", "id": 9, "method": "shutdown"}); recv(); send({"jsonrpc": "2.0", "method": "exit"}); p.wait()
PY
)"
if [[ "$got" == *"written here, in the task spawned at 27:4"* && "$got" == *"help: make it a mutex"* ]]; then
  PASS=$((PASS + 1)); else echo "FAIL [s18_m5_lsp_notes]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi

# Step 18, M6 (W7, rule 11): `OWN_THREADS=1` runs each task on a thread from
# its spawn to its scope's end, and `lock` takes a lock. Each program's
# output is the same, sorted (the order tasks print in is the schedule's).
for prog in par_sum par_read counter cells par_map nested; do
  got="$(OWN_THREADS=1 timeout 60 "$LANGWB" "examples/own/$prog.own" 2>&1 | sort)" || true
  if [[ "$got" == "$(sort "examples/own/$prog.expected")" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s18_m6_threads_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
  rm -f "$AOT_TMP_DIR/s18_thr_$prog"
  if OWN_THREADS=1 "$LANGWB" build "examples/own/$prog.own" -o "$AOT_TMP_DIR/s18_thr_$prog" >/dev/null 2>&1 &&
     [[ "$(timeout 60 "$AOT_TMP_DIR/s18_thr_$prog" 2>&1 | sort)" == "$(sort "examples/own/$prog.expected")" ]]; then
    PASS=$((PASS + 1)); else echo "FAIL [s18_m6_threads_${prog}_aot]" >&2; FAIL=$((FAIL + 1)); fi
done
# The tasks run at once: the task spawned last (which the sequential
# schedule runs first) waits for the other to set a flag.
cat > "$STG/handshake.own" <<'OWN'
#lang own
type Flag = Flag(set, spins);
fn wait(m) {
  let done = 0;
  while done == 0 { lock m as f { done = f.set; f.spins = f.spins + 1; } }
  0
}
fn main() {
  let m = mutex(Flag(0, 0));
  scope {
    spawn { lock m as f { f.set = 1; } }
    spawn { wait(m); println("the other task ran at the same time"); lock m as f { println(f.spins > 0); } }
  }
}
OWN
got="$(OWN_THREADS=1 timeout 30 "$LANGWB" "$STG/handshake.own" 2>&1)" || true
if [[ "$got" == *"the other task ran at the same time"* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s18_m6_handshake]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# A task with no captures, beside one with: each thread runs its own task.
cat > "$STG/no_captures.own" <<'OWN'
#lang own
fn main() {
  let c = shared(1);
  scope {
    spawn { println(get(c)); }
    spawn { println(2); }
  }
}
OWN
got="$(OWN_THREADS=1 timeout 30 "$LANGWB" "$STG/no_captures.own" 2>&1 | sort | tr '\n' ' ')" || true
if [[ "$got" == "0 1 2 " ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s18_m6_no_captures]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# Rule 11: a scope that ends inside a lock of a mutex its task locks.
_expect_file_error "s18_m6_deadlock" "examples/own/deadlock_bad.own" \
  "16:6: error: this task may wait forever: its scope ends inside a lock of the mutex made at 12:14, which the task locks (rule 11)"
_expect_file_error "s18_m6_deadlock_lock" "examples/own/deadlock_bad.own" "13:2: note: it is locked here, until after the scope ends"
_expect_file_error "s18_m6_deadlock_task" "examples/own/deadlock_bad.own" "9:17: note: the task spawned at 16:6 locks it here"
# ... but not of another mutex, even through a function that locks both.
cat > "$STG/two_locks.own" <<'OWN'
#lang own
type Stats = Stats(hits);
fn bump(m) { lock m as s { s.hits = s.hits + 1; } }
fn main() {
  let a = mutex(Stats(0));
  let b = mutex(Stats(0));
  lock a as s {
    s.hits = 1;
    scope { spawn { bump(b); } }
  }
  bump(a);
  lock b as s { println(s.hits); }
}
OWN
for env in "" "OWN_THREADS=1"; do
  got="$(env $env timeout 30 "$LANGWB" "$STG/two_locks.own" 2>&1 | tr '\n' ' ')" || true
  if [[ "$got" == "1 0 " ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s18_m6_two_locks${env:+_threads}]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done

# FT-38: a loop or a recursion that never ends, with no effect used, is
# kept (the program hangs, as written) unless the language declares
# `assume loops terminate;` (C's and C++'s rule), when IFA removes it and
# LLVM functions are `mustprogress`.
cat > "$STG/spin.own" <<'OWN'
#lang own
type Flag = Flag(set, spins);
fn spin(f) {
  let d = 0;
  while d == 0 { d = f.set; f.spins = f.spins + 1; }
  0
}
fn main() {
  let f = Flag(0, 0);
  spin(&mut f);
  println("removed");
}
OWN
cat > "$STG/rec.own" <<'OWN'
#lang own
fn r(n) { if n == 0 { r(n) } else { 0 } }
fn main() { r(0); println("removed"); }
OWN
{ echo "assume loops terminate;"; cat examples/langs/own.lang; } > "$STG/ownc.lang"
for prog in spin rec; do
  rc=0; timeout 5 "$LANGWB" "$STG/$prog.own" >/dev/null 2>&1 || rc=$?
  if [[ "$rc" == 124 ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [ft38_${prog}_hangs]: exit $rc" >&2; FAIL=$((FAIL + 1)); fi
  rm -f "$AOT_TMP_DIR/ft38_$prog"
  "$LANGWB" build "$STG/$prog.own" -o "$AOT_TMP_DIR/ft38_$prog" >/dev/null 2>&1 || true
  rc=0; timeout 5 "$AOT_TMP_DIR/ft38_$prog" >/dev/null 2>&1 || rc=$?
  if [[ "$rc" == 124 ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [ft38_${prog}_hangs_aot]: exit $rc" >&2; FAIL=$((FAIL + 1)); fi
  sed 's/^#lang own$/#lang ownc/' "$STG/$prog.own" > "$STG/${prog}_c.own"
  got="$(LANGWB_LANG_PATH="$STG" timeout 30 "$LANGWB" "$STG/${prog}_c.own" 2>&1 | head -1)" || true
  if [[ "$got" == "removed" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [ft38_${prog}_assume]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
if LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/spin_c.own" -o "$AOT_TMP_DIR/ft38_spin.ll" --emit-llvm >/dev/null 2>&1 &&
   grep -q mustprogress "$AOT_TMP_DIR/ft38_spin.ll"; then PASS=$((PASS + 1)); else
  echo "FAIL [ft38_mustprogress]" >&2; FAIL=$((FAIL + 1)); fi
if grep -q mustprogress <("$LANGWB" build "$STG/spin.own" -o /dev/stdout --emit-llvm 2>/dev/null); then
  echo "FAIL [ft38_no_mustprogress]" >&2; FAIL=$((FAIL + 1)); else PASS=$((PASS + 1)); fi
printf 'assume loops terminate;\n1;\n' > "$STG/assume.mini"
got="$("$LANGWB" "$STG/assume.mini" 2>&1)" || true
if [[ "$got" == *"'assume loops terminate' is a .lang declaration"* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [ft38_lang_only]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi

# Step 20 M0: a name that shadows another is its own variable to a check
# (`syntax_free_identifiers_equal` compares what the lowering resolved), so
# nested locks (each a `let __lk__`) of two mutexes are fine, ...
own20() { printf '#lang own\ntype B = B(n);\ntype M = M(val);\n%s\n' "$1"; }
expect_eval "s20_shadowed_borrow" "$(own20 'fn main() { let k = M(B(1)); let x = &mut k.val; { let k = M(B(2)); let y = &mut k.val; x.n = x.n + y.n; println(x.n) }; 0 }')" "$(printf '3\n0')"
expect_eval "s20_shadowed_move" "$(own20 'drop B(n) { println(n) }
fn eat(b) { drop(b); 0 }
fn go(c) { let a = B(10); if c > 0 { eat(a) } else { 0 }; { let a = B(20); println(a.n + 1) }; 0 }
fn main() { go(1); go(0); 0 }')" "$(printf '10\n21\n20\n21\n20\n10\n0')"
expect_error "s20_shadow_keeps_outer_move" "$(own20 'drop B(n) { println(n) }
fn eat(b) { drop(b); 0 }
fn main() { let a = B(1); eat(a); { let a = B(2); println(a.n) }; println(a.n); 0 }')" "6:74: error: 'a' was moved into 'eat' at 6:30"
OWN20_BOTH='fn both(a, b) { lock a as x { lock b as y { x.n = x.n + y.n; y.n = 0; } } }'
expect_eval "s20_nested_locks" "$(own20 "$OWN20_BOTH
fn main() { let a = mutex(B(1)); let b = mutex(B(2)); both(a, b); lock a as x { println(x.n) }; 0 }")" "$(printf '3\n0')"
# ... and rule 12: a lock inside a lock of the same mutex is an error, also
# when only some calls make them the same.
expect_error "s20_relock" "$(own20 'fn main() { let a = mutex(B(1)); lock a as x { lock a as y { x.n = y.n } }; 0 }')" \
  "4:47: error: this may wait forever: it locks the mutex made at 4:20, inside a lock of it (rule 12)"
expect_error "s20_relock_some_calls" "$(own20 "$OWN20_BOTH
fn main() { let a = mutex(B(1)); let b = mutex(B(2)); let c = mutex(B(3)); both(a, c); both(b, b); 0 }")" \
  "it locks the mutex made at 5:41, inside a lock of it (rule 12)"
# Rule 12 on the whole program: the target programs, and locks taken by a
# closure, a recursion, a task inside a lock, and one of two mutexes.
for prog in transfer lock_chain; do
  expect_file "s20_$prog" "examples/own/$prog.own"
  for env in OWN_THREADS=1 OWN_ORACLE=1; do
    got="$(env $env timeout 60 "$LANGWB" "examples/own/$prog.own" 2>&1)" || true
    if [[ "$got" == "$(cat "examples/own/$prog.expected")" ]]; then PASS=$((PASS + 1)); else
      echo "FAIL [s20_${prog}_$env]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
  done
done
expect_file_error "s20_transfer_bad" "examples/own/transfer_bad.own" "16:50: error: tasks may wait for each other forever: this locks the mutex made at 12:14 while the mutex made at 13:12 is locked"
expect_file_error "s20_transfer_bad_other" "examples/own/transfer_bad.own" "9:24: note: the mutex made at 13:12 is locked here while the mutex made at 12:14 is, by the lock at 15:12"
expect_file_error "s20_relock_bad" "examples/own/relock_bad.own" "15:4: error: this may wait forever: it locks the mutex made at 12:14, inside a lock of it (rule 12)"
expect_file_error "s20_relock_bad_inner" "examples/own/relock_bad.own" "8:13: note: and again here"
expect_file_error "s20_lock_cycle_bad" "examples/own/lock_cycle_bad.own" "8:15: note: the mutex made at 16:10 is locked here while the mutex made at 15:10 is, by the lock at 10:18"
OWN20_PUT='fn put(m) { lock m as y { y.n = y.n + 1; } }'
expect_error "s20_relock_closure" "$(own20 "$OWN20_PUT
fn app(f) { f(1) }
fn main() { let a = mutex(B(1)); lock a as x { x.n = 5; app(|z| { put(a); z }); }; 0 }")" "it locks the mutex made at 6:20, inside a lock of it (rule 12)"
expect_error "s20_relock_recursion" "$(own20 'fn go(m, k) { lock m as x { x.n = k; if k > 0 { go(m, k - 1) } else { 0 } } }
fn main() { let a = mutex(B(1)); go(a, 3); 0 }')" "it locks the mutex made at 5:20, inside a lock of it (rule 12)"
expect_error "s20_relock_maybe" "$(own20 "$OWN20_PUT
fn main() { let a = mutex(B(1)); let b = mutex(B(2)); let k = if get(shared(1)) > 0 { a } else { b }; lock a as x { x.n = 5; put(k); }; 0 }")" "it locks the mutex made at 5:20, inside a lock of it (rule 12)"
expect_error "s20_cycle_task_in_lock" "$(own20 "$OWN20_PUT
fn main() { let a = mutex(B(1)); let b = mutex(B(2)); scope { spawn { lock b as x { x.n = 1; put(a); } } spawn { lock a as y { y.n = 2; scope { spawn { put(b); } } } } }; 0 }")" "tasks may wait for each other forever"
# M4: locks a type's `drop` takes, wherever Own writes the drop.
OWN20_DROP="$OWN20_PUT"'
type L = L(m);
drop L(m) { put(m) }
fn use(l) { println(1); }
fn mk(a) { L(a) }
fn main() { let a = mutex(B(1)); '
for case in \
  "let|lock a as x { x.n = 5; let l = L(a); println(1); }; 0 }|9:56" \
  "arg|lock a as x { x.n = 5; use(L(a)); }; 0 }|9:56" \
  "result|lock a as x { x.n = 5; mk(a); println(1); }; 0 }|9:56" \
  "assign|let l = L(a); lock a as x { x.n = 5; l = L(mutex(B(3))); }; 0 }|9:70" \
  "explicit|let l = L(a); lock a as x { x.n = 5; drop(l); }; 0 }|9:70" \
  "closure|let l = L(a); let f = \|\| { drop(l); 1 }; lock a as x { x.n = 5; f(); }; 0 }|9:97"; do
  name="${case%%|*}"; at="${case##*|}"; body="${case#*|}"; body="${body%|*}"; body="${body//\\|/|}"
  expect_error "s20_drop_$name" "$(own20 "$OWN20_DROP$body")" \
    "$at: error: this may wait forever: it locks the mutex made at 9:20, inside a lock of it (rule 12)"
done
expect_error "s20_drop_cycle" "$(own20 "${OWN20_DROP}let b = mutex(B(2)); lock a as x { x.n = 5; use(L(b)); }; lock b as x { x.n = 5; put(a); }; 0 }")" \
  "a lock here is taken by a type's 'drop'"
# (A handle's drop reads its mutex, and is no lock.)
expect_eval "s20_drop_ok" "$(own20 'type L = L(m);
drop L(m) { lock m as y { y.n = y.n + 1; } }
fn main() { let a = mutex(B(1)); let b = mutex(B(2)); let l = L(b); lock a as x { x.n = 5; let c = a; let d = mutex(B(3)); lock d as q { q.n = 1; }; let e = b; println(x.n); }; 0 }')" "$(printf '5\n0')"
# Step 21 M0: integer ranges (a spike, printed by LANGWB_DEBUG_RANGES).
for prog in average div_loop div_input; do expect_file "s21_$prog" "examples/own/$prog.own"; done
ranges21() {  # name, program, expected line, level
  got="$(LANGWB_DEBUG_RANGES=${4:-1} timeout 60 "$LANGWB" "$2" 2>&1)" || true
  if [[ "$got" == *"$3"* ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [$1]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
}
ranges21 "s21_ranges_guard" examples/own/average.own "in average: divisor [1, 4]: never zero"
ranges21 "s21_ranges_zero" examples/own/average_bad.own "in average: divisor [0, 0]: ALWAYS ZERO"
ranges21 "s21_ranges_loop" examples/own/div_loop.own "in main: divisor [1, 5]: never zero"
ranges21 "s21_ranges_sum_fits" examples/own/div_loop.own "+ fits: " 3
ranges21 "s21_ranges_input" examples/own/div_input.own "in main: divisor [min, max]: may be zero"
ranges21 "s21_ranges_call" examples/own/div_call_bad.own "in div: ALWAYS ZERO in the call at 6:10"
mkdir -p "$STG/r21"
# M2: a divisor that is always zero, in every call or in one, is an error.
expect_file_error "s21_average_bad" examples/own/average_bad.own "average_bad.own:3:39: error: this divisor is always zero"
expect_file_error "s21_div_call_bad" examples/own/div_call_bad.own "div_call_bad.own:3:19: error: this divisor is always zero in one call"
expect_file_error "s21_div_call_bad_note" examples/own/div_call_bad.own "div_call_bad.own:6:10: note: in this call"
printf '#lang mlite\nfun avg(s, n) = if n == 0 then s %% n else 0;\nprintln(avg(0, 0));\nprintln(avg(12, 4))\n' > "$STG/r21/avg_bad.mlite"
expect_file_error "s21_mlite_average_bad" "$STG/r21/avg_bad.mlite" "avg_bad.mlite:2:35: error: this divisor is always zero"
printf '#lang mlite\nfun div(a, b) = a / b;\nprintln(div(7, 2));\nprintln(div(7, 0))\n' > "$STG/r21/call_bad.mlite"
expect_file_error "s21_mlite_call_bad" "$STG/r21/call_bad.mlite" "call_bad.mlite:4:8: note: in this call"
expect_error "s21_check_ops_binop_only" "check core lambda '/' => 0; 1" "only 'check core binop' takes operators, not 'lambda'"
# Not errors: what guards the division is a function of its own, or a flag.
printf '#lang own\nfn pos(n) { n > 0 }\nfn div(a, b) { if pos(b) { a / b } else { 0 } }\nfn f(a, b, ok) { if ok { a / b } else { 1 } }\nfn main() { println(div(7, 0)); println(div(7, 2)); println(f(7, 0, false)); println(f(9, 3, true)); }\n' > "$STG/r21/guard.own"
printf '0\n3\n1\n3\n0\n' > "$STG/r21/guard.expected"
expect_file "s21_guard_elsewhere" "$STG/r21/guard.own"
# int64 wraps (LLVM was told that it can't, and printed anything).
cat > "$STG/r21/wrap.own" <<'OWN'
#lang own
type P = P(x, y);
fn main() {
  let i = 2;
  while i < 4 {
    let k = 0;
    while k != 2 {
      let r = P(4611686018427387904 * i, k);
      println(r.x + 1);
      println(r.x + 1);
      k = k + 1;
    }
    i = i + 1;
  }
}
OWN
printf '%s\n' -9223372036854775807 -9223372036854775807 -9223372036854775807 -9223372036854775807 \
  -4611686018427387903 -4611686018427387903 -4611686018427387903 -4611686018427387903 0 > "$STG/r21/wrap.expected"
expect_file "s21_int64_wraps" "$STG/r21/wrap.own"
# The queries, from a program's own check.
cat > "$STG/r21/query.ml" <<'ML'
check core binop =>
  let e = syntax_form() in
  let d = syntax_core_child(e, "rhs") in
  if syntax_text_is(syntax_core_child(e, "op"), "/") then
    (if analysis_int_minimum(d) == 1 then (if analysis_int_maximum(d) == 6 then (if analysis_int_zero(d) == 0 then syntax_error(d, "1 to 6, never 0") else 0) else 0) else 0)
  else 0;
def f = fn(n) => if n < 1 then 0 else 10 / n;
f(runtime_val(3) * 0 + 6) + f(0)
ML
expect_file_error "s21_queries" "$STG/r21/query.ml" "1 to 6, never 0"
printf '#lang own\nfn f(a, n) { if n > 2 { a / n } else { 0 } }\nfn main() { let c = shared(3); set(c, get(c) + 1); println(f(9, get(c))); }\n' > "$STG/r21/hover.own"
lsp_expect "s21_hover" "$STG/r21/hover.own" '[["h", 1, 28]]' "DIAG 
H n : int64

Range: 3 or more."
# With nothing cached, `own.lang` takes longer to compile (some 15 s) than an evaluation
# may: the time limit doesn't count that.
got="$(cd "$STG/r21" && LANGWB_META_CACHE="$STG/r21/cold" LANGWB_LSP_TIMEOUT_MS=12000 python3 "$AOT_TMP_DIR/lsp_query.py" "$LANGWB_ABS" hover.own '[["h", 1, 28]]' 2>&1)" || true
if [[ "$got" == "DIAG "$'\n'"H n : int64"* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s21_hover_cold]: $got" >&2; FAIL=$((FAIL + 1)); fi
cat > "$STG/r21/tests.own" <<'OWN'
#lang own
fn f(a, n) { if a > 1 and n != 0 { a / n } else { 0 } }
fn g(a, n) { if a < 1 or n == 0 { 0 } else { a / n } }
fn h(a, n) { if not (n == 0) { a / n } else { 1 } }
fn m(a, n) { match n { 0 => 0, _ => a / n } }
fn p(a, n) { if a > 1 or n != 0 { a / n } else { 0 } }
fn main() { let c = shared(3); set(c, get(c) + 1); let n = get(c);
  println(f(9, n)); println(g(9, n)); println(h(9, n)); println(m(9, n)); println(p(9, n)); }
OWN
for fn in f g h m; do ranges21 "s21_ranges_test_$fn" "$STG/r21/tests.own" "in $fn: divisor [min, max] not 0: never zero"; done
cat > "$STG/r21/calls.own" <<'OWN'
#lang own
type P = P(x, y);
fn sq(x) { if x < 100 { if x > 0 - 100 { x * x + 1 } else { 1 } } else { 1 } }
fn fact(n) { if n <= 1 { 1 } else { if n > 9 { 1 } else { n * fact(n - 1) } } }
fn main() {
  let c = shared(3); set(c, get(c) + 1); let n = get(c);
  println(7 / sq(n));
  let p = P(3, 4);
  println(100 / p.x);
  if n > 90 { p.x = 5; } else { p.x = 6; }
  println(5 / (fact(n) + n * n));
  let f = |z| { 30 / z };
  println(f(9) + f(10));
}
OWN
ranges21 "s21_ranges_result" "$STG/r21/calls.own" "7:12 in main: divisor [1, 9802]: never zero"
ranges21 "s21_ranges_field" "$STG/r21/calls.own" "9:14 in main: divisor [3, 6]: never zero"
ranges21 "s21_ranges_closure" "$STG/r21/calls.own" "divisor [9, 10]: never zero"
printf '#lang own\nfn main() { let x = 3; x = x; println(x + 1); }\n' > "$STG/r21/self.own"
printf '4\n0\n' > "$STG/r21/self.expected"
expect_file "s21_assign_itself" "$STG/r21/self.own"
printf '#lang mlite\ntype List = Nil | Cons(head, tail);\nfun len(xs) = case xs of Nil => 0 | Cons(_, t) => 1 + len(t) end;\nprintln(len(Cons(1, Cons(2, Nil))));\nprintln(len(Cons("x", Cons("y", Cons("z", Nil)))))\n' > "$STG/r21/len.mlite"
# Step 21 M1: the ranges tested as the programs run: the same output, and no
# value outside its range.
_ranges_hold() {
  local f="$1" exp="${1%.*}.expected" want got
  want="$([[ -f "$exp" ]] && cat "$exp" || "$LANGWB" "$f" 2>&1)"
  got="$(LANGWB_CHECK_RANGES=1 timeout 60 "$LANGWB" "$f" 2>&1)" || true
  if [[ "$got" == "$want" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s21_ranges_hold $f]: expected '$want', got '$got'" >&2; FAIL=$((FAIL + 1)); fi
}
for f in "$STG/r21/calls.own" "$STG/r21/tests.own" "$STG/r21/len.mlite" examples/own/*.own examples/mlite/*.mlite; do
  [[ "$f" == examples/* && ! -f "${f%.*}.expected" ]] && continue
  run_test_async _ranges_hold "$f"
done
ranges21 "s21_ranges_test_p" "$STG/r21/tests.own" "in p: divisor [min, max]: may be zero"

# M4: the oracle on lock order, with a checker that reports nothing.
mkdir -p "$STG/o20"
{ printf 'for_syntax own_noerr4 => fn(a, b, c, d) => 0;\nfor_syntax own_noerr2 => fn(a, b) => 0;\n'
  sed 's/syntax_error_note(/own_noerr4(/g; s/syntax_error(/own_noerr2(/g' examples/langs/own.lang; } > "$STG/o20/quiet.lang"
for case in \
  "transfer_bad|mutexes locked in an order that another lock reverses (rule 12) (9:24)" \
  "relock_bad|a lock inside a lock of the same mutex (rule 12) (8:13)" \
  "lock_cycle_bad|mutexes locked in an order that another lock reverses (rule 12) (8:15)" \
  "deadlock_bad|a lock inside a lock of the same mutex (rule 12) (9:17)"; do
  IFS='|' read -r prog want <<<"$case"
  sed "1s|.*|#lang $STG/o20/quiet|" "examples/own/$prog.own" > "$STG/o20/$prog.own"
  got="$(OWN_ORACLE=1 timeout 60 "$LANGWB" "$STG/o20/$prog.own" 2>&1)" || true
  if [[ "$got" == *"own oracle: $want"* ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s20_oracle_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
# `check output`: the final program, only when a check asks for it.
expect_error "s20_check_output" 'check program => analysis_check_output(); check output => syntax_error(syntax_form(), "seen at the end"); 1' "seen at the end"
expect_eval "s20_check_output_unasked" 'check output => syntax_error(syntax_form(), "seen at the end"); 1' "1"
# Step 24 C8: `analysis_share_functions(prefix)`: local functions that are the same and
# use nothing around them are written once: name|value|the ones made|program.
_s24_share() {
  local name="$1" want="$2" made="$3" pre="$4" prog="$5" got tree
  got="$("$LANGWB" -e "$pre$prog" 2>&1 | tail -n 1)" || true
  tree="$("$LANGWB" --dump-expanded -e "$pre$prog" 2>&1 | grep -o '"__h_[a-z]*_[0-9]*"' | sort -u | tr -d '"' | tr '\n' ' ')" || true
  if [[ "$got" == "$want" && "${tree% }" == "$made" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s24_share_$name]: got '$got', made '$tree'" >&2; FAIL=$((FAIL + 1)); fi
}
while IFS='|' read -r name want made prog; do
  run_test_async _s24_share "$name" "$want" "$made" 'check program => analysis_share_functions("__h_"); def z = fn(q) => q; ' "$prog"
done <<'SHARE'
same|1015|__h_f_1|let a = (rec __h_f = fn(x) => if x < 1 then 0 else x + __h_f(x - 1) in __h_f(4)) in let b = (rec __h_f = fn(x) => if x < 1 then 0 else x + __h_f(x - 1) in __h_f(5)) in a * 100 + b
captures|1112||let k = 7 in let a = (rec __h_f = fn(x) => x + k in __h_f(4)) in let b = (rec __h_f = fn(x) => x + k in __h_f(5)) in a * 100 + b
differ|507||let a = (rec __h_f = fn(x) => x + 1 in __h_f(4)) in let b = (rec __h_f = fn(x) => x + 2 in __h_f(5)) in a * 100 + b
nested|91118|__h_f_1 __h_g_2|let a = (rec __h_g = fn(x) => (rec __h_f = fn(y) => y * 2 in __h_f(x) + 1) in __h_g(4)) in let b = (rec __h_g = fn(x) => (rec __h_f = fn(y) => y * 2 in __h_f(x) + 1) in __h_g(5)) in let c = (rec __h_f = fn(z) => z * 2 in __h_f(9)) in a * 10000 + b * 100 + c
types|6|__h_f_1|let a = (rec __h_f = fn(x) => x in __h_f(4)) in let b = (rec __h_f = fn(x) => x in __h_f("ab")) in a + string_length(b)
shadow|808|__h_f_1 __h_f_2|let a = (rec __h_f = fn(x) => x + 1 in (rec __h_f = fn(x) => x + 2 in __h_f(4)) + __h_f(1)) in let b = (rec __h_f = fn(x) => x + 1 in (rec __h_f = fn(x) => x + 2 in __h_f(4)) + __h_f(1)) in a * 100 + b
value|203|__h_f_1|let a = (rec __h_f = fn(x) => x + 1 in __h_f) in let b = (rec __h_f = fn(x) => x + 1 in __h_f) in a(1) * 100 + b(2)
SHARE
run_test_async _s24_share unasked 1015 "" 'def z = fn(q) => q; ' "let a = (rec __h_f = fn(x) => if x < 1 then 0 else x + __h_f(x - 1) in __h_f(4)) in let b = (rec __h_f = fn(x) => if x < 1 then 0 else x + __h_f(x - 1) in __h_f(5)) in a * 100 + b"
# `check program`: once, on the whole program, if the other checks pass.
got="$("$LANGWB" -e 'check program => syntax_warning(syntax_form(), "whole program"); def f = fn(a) => a + 1; f(f(2))' 2>&1)" || true
if [[ "$(grep -c 'whole program' <<<"$got")" == 1 && "$got" == *4 ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s20_check_program]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
expect_error "s20_check_program_error" 'check program => syntax_error(syntax_form(), "no programs"); 1' "no programs"

# Before Step 20: a store into a field uses the borrow it goes through and
# writes the place that borrow is of (rule 4), however deep the path.
store20() { printf '#lang own\ntype B = B(n);\ntype M = M(val, w);\nfn main() { let k = M(B(1), B(2)); %s 0 }\n' "$1"; }
expect_error "s20_store_stale_borrow" "$(store20 'let x = &mut k.val; let y = &mut k.val; y.n = 4; x.n = 7;')" "can't use 'k.val' while 'x' borrows it mutably (rule 4)"
expect_error "s20_store_owner_assigned" "$(store20 'let x = &mut k.val; k.val = B(9); x.n = 7;')" "can't assign to 'k.val' while 'x' borrows it mutably (rule 4)"
expect_error "s20_store_reborrowed" "$(store20 'let x = &mut k.val; let r = &x; x.n = 7; println(r.n);')" "can't assign to 'x.n' while 'r' borrows 'k.val' (rule 4)"
expect_error "s20_store_deep" "$(store20 'let r = &k.val; k.val.n = 7; println(r.n);')" "can't assign to 'k.val.n' while 'r' borrows 'k.val' (rule 4)"
expect_error "s20_store_shared" "$(store20 'let r = &k.val; r.n = 7;')" "can't write through 'r': it is a shared borrow (rule 4)"
expect_eval "s20_store_ok" "$(store20 'let x = &mut k.val; let y = &mut k.w; x.n = 3; y.n = 4; x.n = 5; println(k.val.n + k.w.n); let z = &mut k.val; z.n = 6; let r = &k.w; k.val.n = k.val.n + 1; println(r.n + k.val.n);')" "$(printf '9\n11\n0')"

# Step 19 M1: a language with `no collector;` (here Own with it, `ownnc`)
# allocates with calloc and frees with free; its programs print the same
# under the JIT and AOT, a built one links no libgc, and its drops free
# memory valgrind finds no misuse of. Nullary variants are one object each.
{ echo "no collector;"; cat examples/langs/own.lang; } > "$STG/ownnc.lang"
for prog in tree counter drop_flags stack persist par_map; do
  sed 's/^#lang own$/#lang ownnc/' "examples/own/$prog.own" > "$STG/$prog.own"
  got="$(LANGWB_LANG_PATH="$STG" timeout 60 "$LANGWB" "$STG/$prog.own" 2>&1 | sed "s|$STG/|examples/own/|")" || true
  if [[ "$got" == "$(cat "examples/own/$prog.expected")" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s19_m1_nc_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
  rm -f "$AOT_TMP_DIR/s19_nc_$prog"
  if LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/$prog.own" -o "$AOT_TMP_DIR/s19_nc_$prog" >/dev/null 2>&1 &&
     [[ "$(LANGWB_FREE_SCRIBBLE=1 timeout 60 "$AOT_TMP_DIR/s19_nc_$prog" 2>&1)" == "$(cat "examples/own/$prog.expected")" ]]; then
    PASS=$((PASS + 1)); else echo "FAIL [s19_m1_nc_${prog}_aot]" >&2; FAIL=$((FAIL + 1)); fi
  if command -v ldd >/dev/null && ldd "$AOT_TMP_DIR/s19_nc_$prog" 2>/dev/null | grep -q libgc; then
    echo "FAIL [s19_m1_nc_${prog}_no_libgc]" >&2; FAIL=$((FAIL + 1)); else PASS=$((PASS + 1)); fi
done
if command -v valgrind >/dev/null; then
  for prog in drop_flags stack; do
    if LANGWB_FREE_SCRIBBLE=1 valgrind -q --error-exitcode=9 "$AOT_TMP_DIR/s19_nc_$prog" >/dev/null 2>&1; then
      PASS=$((PASS + 1)); else echo "FAIL [s19_m1_nc_${prog}_valgrind]" >&2; FAIL=$((FAIL + 1)); fi
  done
fi
for mode in OWN_ORACLE=1 LANGWB_FREE_SCRIBBLE=1; do
  got="$(env $mode LANGWB_LANG_PATH="$STG" "$LANGWB" "$STG/drop_flags.own" 2>&1)" || true
  if [[ "$got" == "$(cat examples/own/drop_flags.expected)" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s19_m1_nc_drop_flags_$mode]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
got="$(OWN_THREADS=1 LANGWB_LANG_PATH="$STG" timeout 60 "$LANGWB" build "$STG/par_map.own" -o "$AOT_TMP_DIR/s19_nc_thr" >/dev/null 2>&1 &&
       timeout 60 "$AOT_TMP_DIR/s19_nc_thr" 2>&1 | sort)" || true
if [[ "$got" == "$(sort examples/own/par_map.expected)" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s19_m1_nc_threads]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# ... a program with the collector still links it.
rm -f "$AOT_TMP_DIR/s19_gc_tree"
if "$LANGWB" build examples/own/tree.own -o "$AOT_TMP_DIR/s19_gc_tree" >/dev/null 2>&1 &&
   { ! command -v ldd >/dev/null || ldd "$AOT_TMP_DIR/s19_gc_tree" | grep -q libgc; }; then
  PASS=$((PASS + 1)); else echo "FAIL [s19_m1_gc_links_libgc]" >&2; FAIL=$((FAIL + 1)); fi
# Stats by kind (W4), with and without the collector.
got="$(LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s19_nc_tree" 2>&1 >/dev/null)"
if [[ "$got" == *"collections=0"* && "$got" == *"alloc record  blocks="* && "$got" == *"alloc global  blocks="* ]]; then
  PASS=$((PASS + 1)); else echo "FAIL [s19_m1_stats_nc]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
got="$(GC_DONT_GC=1 LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s17_drop_flags" 2>&1 >/dev/null)"
if [[ "$got" == *"alloc record  blocks="*"freed="[1-9]* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s19_m1_stats_gc]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# W3: `None` made in a loop allocates nothing.
cat > "$STG/nullary.own" <<'OWN'
#lang own
type Option = None | Some(val);
fn pick(i) { if i > 100 { Some(i) } else { None } }
fn count(i, n) { if i == 0 { n } else { match pick(i) { None => count(i - 1, n + 1), Some(v) => count(i - 1, n) } } }
fn main() { println(count(50, 0)); }
OWN
rm -f "$AOT_TMP_DIR/s19_nullary"
"$LANGWB" build "$STG/nullary.own" -o "$AOT_TMP_DIR/s19_nullary" >/dev/null 2>&1 || true
got="$(LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s19_nullary" 2>&1)" || true
if [[ "$got" == "50"* && "$got" != *"alloc record  blocks="[2-9][0-9]* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s19_m1_nullary_once]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# ... and a drop on one runs per value, under the oracle too.
cat > "$STG/tok.own" <<'OWN'
#lang own
type Tok = Tok;
drop Tok { println("drop") }
fn main() { let a = Tok; let b = Tok; 0 }
OWN
for env in "" "OWN_ORACLE=1"; do
  got="$(env $env "$LANGWB" "$STG/tok.own" 2>&1 | tr '\n' ' ')" || true
  if [[ "$got" == "drop drop 0 " ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s19_m1_nullary_drop${env:+_oracle}]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
printf 'no collector;\n1;\n' > "$STG/nc.mini"
got="$("$LANGWB" "$STG/nc.mini" 2>&1)" || true
if [[ "$got" == *"'no collector' is a .lang declaration"* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s19_m1_lang_only]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi

# Step 19 M2: Own frees every owned value where its owner lets it go, with
# or without a `drop`: records (a match's shell when an arm moved the
# fields out), closures (after a call uses one up, a local one that only
# lends, one made for a call that doesn't keep it). Without sharing or
# handles, a program frees every record and closure it makes, and valgrind
# finds no misuse with freed memory scribbled.
for prog in tree stack buffer callbacks files match_borrow temporaries drop_flags rebalance; do
  sed 's/^#lang own$/#lang ownnc/' "examples/own/$prog.own" > "$STG/$prog.own"
  rm -f "$AOT_TMP_DIR/s19_m2_$prog"
  LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/$prog.own" -o "$AOT_TMP_DIR/s19_m2_$prog" >/dev/null 2>&1 || true
  got="$(LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s19_m2_$prog" 2>&1 >/dev/null | grep -E '^alloc (record|partial) ')" || true
  if [[ -n "$got" && "$(grep -cv 'not_freed=0$' <<<"$got")" == 0 ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s19_m2_frees_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
  if command -v valgrind >/dev/null; then
    if got="$(LANGWB_FREE_SCRIBBLE=1 valgrind -q --error-exitcode=9 "$AOT_TMP_DIR/s19_m2_$prog" 2>/dev/null)" &&
       [[ "$got" == "$(grep -v "warning: Own can't" "examples/own/$prog.expected")" ]]; then
      PASS=$((PASS + 1)); else echo "FAIL [s19_m2_valgrind_$prog]" >&2; FAIL=$((FAIL + 1)); fi
  fi
done
# The pieces, one each: a match that moves the fields out frees the shell;
# a closure called once, one that lends, one passed to a reading parameter.
cat > "$STG/m2.own" <<'OWN'
#lang ownnc
type P = P(a, b);
type Box = Box(v);
fn apply(f, x) { f(x) }
fn take(b) { b.v }
fn main() {
  let s = match P(Box(1), Box(2)) { P(x, y) => take(x) + take(y) };
  let b = Box(10);
  let k = 5;
  let once = |z| take(b) + z;
  let t = Box(0);
  let lend = |z| { t.v = t.v + z };
  lend(3);
  println(s + once(1) + apply(|z| z + k, 2) + t.v);
}
OWN
rm -f "$AOT_TMP_DIR/s19_m2_pieces"
LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/m2.own" -o "$AOT_TMP_DIR/s19_m2_pieces" >/dev/null 2>&1 || true
got="$(LANGWB_FREE_SCRIBBLE=1 LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s19_m2_pieces" 2>&1 | grep -v '^alloc \(bytes\|global\)')" || true
want="$(printf '24\nalloc record  blocks=5 bytes=88 freed=88 (5 blocks) not_freed=0\nalloc partial blocks=3 bytes=48 freed=48 (3 blocks) not_freed=0\n0')"
if [[ "$got" == "$want" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s19_m2_pieces]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# ... the same under the JIT, the oracle and OWN_FREE=0 (nothing freed).
for env in "" "OWN_ORACLE=1" "OWN_FREE=0"; do
  got="$(env $env LANGWB_FREE_SCRIBBLE=1 LANGWB_LANG_PATH="$STG" "$LANGWB" "$STG/m2.own" 2>&1)" || true
  if [[ "$got" == "$(printf '24\n0')" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s19_m2_pieces_jit${env:+_$env}]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
# Rule 8: a value used after it moved is shared, and its type's values are
# not freed (persist.own's tail; M4 counts them): built, scribbled, it
# prints the same.
sed 's/^#lang own$/#lang ownnc/' examples/own/persist.own > "$STG/persist.own"
rm -f "$AOT_TMP_DIR/s19_m2_persist"
LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/persist.own" -o "$AOT_TMP_DIR/s19_m2_persist" >/dev/null 2>&1 || true
got="$(LANGWB_FREE_SCRIBBLE=1 "$AOT_TMP_DIR/s19_m2_persist" 2>&1)" || true
if [[ "$got" == "$(cat examples/own/persist.expected)" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s19_m2_shared_kept]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi

# Step 19 M3: strings and cell/mutex handles are counted (copied into a
# new holder: one more; a holder lets go: one less, the last frees). Every
# program but the four that share under rule 8 (M4, below) frees all it
# makes but its globals, with threads too; valgrind finds no misuse.
for prog in apply buffer callbacks callbacks_differ cells counter drop_flags files files_gap \
            higher_order match_borrow nested par_map par_sum rebalance stack temporaries tree; do
  sed 's/^#lang own$/#lang ownnc/' "examples/own/$prog.own" > "$STG/$prog.own"
  rm -f "$AOT_TMP_DIR/s19_m3_$prog"
  LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/$prog.own" -o "$AOT_TMP_DIR/s19_m3_$prog" >/dev/null 2>&1 || true
  got="$(LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s19_m3_$prog" 2>&1 >/dev/null | grep -E '^alloc [a-z]+ ' | grep -v '^alloc global')" || true
  if [[ -n "$got" && "$(grep -cv 'not_freed=0$' <<<"$got")" == 0 ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s19_m3_frees_$prog]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
for prog in nested par_map counter; do
  rm -f "$AOT_TMP_DIR/s19_m3_thr_$prog"
  OWN_THREADS=1 LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/$prog.own" -o "$AOT_TMP_DIR/s19_m3_thr_$prog" >/dev/null 2>&1 || true
  got="$(LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s19_m3_thr_$prog" 2>&1 >/dev/null | grep -E '^alloc [a-z]+ ' | grep -v '^alloc global')" || true
  out="$(LANGWB_FREE_SCRIBBLE=1 "$AOT_TMP_DIR/s19_m3_thr_$prog" 2>&1 | sort)" || true
  if [[ -n "$got" && "$(grep -cv 'not_freed=0$' <<<"$got")" == 0 && "$out" == "$(sort "examples/own/$prog.expected")" ]]; then
    PASS=$((PASS + 1)); else echo "FAIL [s19_m3_threads_$prog]: got '$got' '$out'" >&2; FAIL=$((FAIL + 1)); fi
done
if command -v valgrind >/dev/null; then
  for prog in files cells nested temporaries; do
    if got="$(LANGWB_FREE_SCRIBBLE=1 valgrind -q --error-exitcode=9 "$AOT_TMP_DIR/s19_m3_$prog" 2>/dev/null)" &&
       [[ "$got" == "$(grep -v "warning: Own can't" "examples/own/$prog.expected")" ]]; then
      PASS=$((PASS + 1)); else echo "FAIL [s19_m3_valgrind_$prog]" >&2; FAIL=$((FAIL + 1)); fi
  done
fi
# The pieces: a string copied into a field and used again; one made for a
# reading call, inside a call whose own argument is dropped after it; a
# `drop`'s body (reached only through glue) releasing what it makes; a
# handle copied into a record that outlives the variable; a cell's value
# dropped by its last holder.
cat > "$STG/m3.own" <<'OWN'
#lang ownnc
type F = F(name);
type Box = Box(v);
type Holder = Holder(c);
drop F(name) { println(str_concat("close ", name)) }
fn both(a, b) { str_concat(a, b) }
fn tag(s) { println(str_concat("tag ", s)); s }
fn hold(c) { Holder(c) }
fn main() {
  let s = str_concat("a", "b");
  let f = F(s);
  println(s);
  println(both(tag("x"), str_concat("y", "z")));
  let c = shared(Box(1));
  let h = hold(c);
  set(c, Box(2));
  println(get(h.c).v);
  0
}
OWN
rm -f "$AOT_TMP_DIR/s19_m3_pieces"
LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/m3.own" -o "$AOT_TMP_DIR/s19_m3_pieces" >/dev/null 2>&1 || true
got="$(LANGWB_FREE_SCRIBBLE=1 LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s19_m3_pieces" 2>&1 | grep -v '^alloc \(bytes\|global\)' | sed 's/ blocks=.*not_freed=/ not_freed=/')" || true
want="$(printf 'ab\ntag x\nxyz\n2\nclose ab\nalloc record  not_freed=0\nalloc string  not_freed=0\n0')"
if [[ "$got" == "$want" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s19_m3_pieces]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
for env in "" "OWN_ORACLE=1" "OWN_FREE=0"; do
  got="$(env $env LANGWB_FREE_SCRIBBLE=1 LANGWB_LANG_PATH="$STG" "$LANGWB" "$STG/m3.own" 2>&1)" || true
  if [[ "$got" == "$(printf 'ab\ntag x\nxyz\n2\nclose ab\n0')" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s19_m3_pieces_jit${env:+_$env}]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done

# Step 19 M4: a value rule 8 shares is counted too (a copy from a place
# into a holder retains; a holder, a parameter it was copied from included,
# releases; a match moving parts out of one copies them and releases the
# whole). The four programs that share free everything but their globals,
# with threads too (counts change under the block table's lock), and
# valgrind finds no misuse and no leak.
for prog in dag dag_split par_read persist; do
  sed 's/^#lang own$/#lang ownnc/' "examples/own/$prog.own" > "$STG/$prog.own"
  for thr in 0 1; do
    bin="$AOT_TMP_DIR/s19_m4_${prog}_$thr"
    rm -f "$bin"
    OWN_THREADS=$thr LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/$prog.own" -o "$bin" >/dev/null 2>&1 || true
    got="$(LANGWB_ALLOC_STATS=1 "$bin" 2>&1 >/dev/null | grep -E '^alloc [a-z]+ ' | grep -v '^alloc global')" || true
    out="$(LANGWB_FREE_SCRIBBLE=1 "$bin" 2>&1 | sort)" || true
    if [[ -n "$got" && "$(grep -cv 'not_freed=0$' <<<"$got")" == 0 && "$out" == "$(sort "examples/own/$prog.expected")" ]]; then
      PASS=$((PASS + 1)); else echo "FAIL [s19_m4_frees_${prog}_$thr]: got '$got' '$out'" >&2; FAIL=$((FAIL + 1)); fi
  done
  if command -v valgrind >/dev/null; then
    if LANGWB_FREE_SCRIBBLE=1 valgrind -q --leak-check=full --errors-for-leak-kinds=definite,indirect --error-exitcode=9 \
         "$AOT_TMP_DIR/s19_m4_${prog}_0" >/dev/null 2>&1; then
      PASS=$((PASS + 1)); else echo "FAIL [s19_m4_valgrind_$prog]" >&2; FAIL=$((FAIL + 1)); fi
  fi
done
# The pieces: a shared value kept by a function from its parameter (the
# caller copies it in, the parameter lets go at the end); one copied out of
# a `match` on a value that is shared; a shared value whose part a `drop`
# reads (the `drop` is on another type). Same output under the JIT, the
# oracle and without frees.
cat > "$STG/m4.own" <<'OWN'
#lang ownnc
type List = Nil | Cons(head, tail);
type Node = Node(label, kids);
type Holder = Holder(n);
drop Holder(n) { println(str_concat("let go of ", n.label)) }
fn hold(n) { Holder(n) }
fn first(l) { match l { Nil => Node("none", Nil), Cons(h, t) => h } }
fn main() {
  let leaf = Node("leaf", Nil);
  let a = Node("a", Cons(leaf, Nil));
  let h1 = hold(leaf);
  let l = Cons(a, Cons(leaf, Nil));
  let f = first(l);
  println(f.label);
  println(l.head.label);
  0
}
OWN
want="$(printf 'a\na\nlet go of leaf\n0')"
rm -f "$AOT_TMP_DIR/s19_m4_pieces"
LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/m4.own" -o "$AOT_TMP_DIR/s19_m4_pieces" >/dev/null 2>&1 || true
got="$(LANGWB_FREE_SCRIBBLE=1 LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s19_m4_pieces" 2>&1 | grep -v '^alloc \(bytes\|global\)' | sed 's/ blocks=.*not_freed=/ not_freed=/')" || true
if [[ "$got" == "$(printf 'a\na\nlet go of leaf\nalloc record  not_freed=0\nalloc string  not_freed=0\n0')" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s19_m4_pieces]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
for env in "" "OWN_ORACLE=1" "OWN_FREE=0"; do
  got="$(env $env LANGWB_FREE_SCRIBBLE=1 LANGWB_LANG_PATH="$STG" "$LANGWB" "$STG/m4.own" 2>&1)" || true
  if [[ "$got" == "$want" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s19_m4_pieces_jit${env:+_$env}]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done

# Step 19 M5: the oracle frees too, without the collector or with it: a
# block it keeps a state for stays in quarantine when freed (its address
# is never reused). Every program runs the same under the oracle without
# the collector, and frees everything but its globals (its own
# bookkeeping too: a variable's counts are cells freed at its end, a
# borrow's flag a closure freed at its own).
for prog in apply buffer callbacks callbacks_differ cells counter dag dag_split drop_flags files files_gap \
            higher_order match_borrow nested par_map par_read par_sum persist rebalance stack temporaries tree; do
  bin="$AOT_TMP_DIR/s19_m5_oracle_$prog"
  rm -f "$bin"
  OWN_ORACLE=1 LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/$prog.own" -o "$bin" >/dev/null 2>&1 || true
  out="$(LANGWB_FREE_SCRIBBLE=1 "$bin" 2>&1)" || true
  got="$(LANGWB_ALLOC_STATS=1 "$bin" 2>&1 >/dev/null | grep -E '^alloc [a-z]+ ' | grep -v '^alloc global')" || true
  if [[ "$out" == "$(grep -v "warning: Own can't" "examples/own/$prog.expected")" && -n "$got" &&
        "$(grep -cv 'not_freed=0$' <<<"$got")" == 0 ]]; then
    PASS=$((PASS + 1)); else echo "FAIL [s19_m5_oracle_$prog]: got '$out' '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
# A match's shell that is a nullary constant (`insert(Leaf, ..)`) is never
# freed (a global lives to the end; freeing `Leaf` let the next
# allocation reuse it), and a variable bound to a constant and assigned a
# record later is dropped at its end.
cat > "$STG/m5.own" <<'OWN'
#lang own
type Tree = Leaf | Node(key, val, left, right);
fn insert(t, k, v) {
  match t {
    Leaf => Node(k, v, Leaf, Leaf),
    Node(key, val, l, r) =>
      if k < key { Node(key, val, insert(l, k, v), r) }
      else if k > key { Node(key, val, l, insert(r, k, v)) }
      else { Node(k, v, l, r) },
  }
}
fn find(t, k) {
  match &t { Leaf => 0, Node(key, val, l, r) => if k == key { val } else if k < key { find(&l, k) } else { find(&r, k) } }
}
fn main() {
  let a = insert(insert(insert(Leaf, 1, 10), 2, 20), 3, 30);
  let m = Leaf;
  let i = 0;
  while i < 5 { m = insert(m, i, i * 100); i = i + 1; }
  println(find(&a, 3) + find(&m, 4));
  0
}
OWN
for env in "" "OWN_ORACLE=1" "OWN_FREE=0"; do
  got="$(env $env LANGWB_FREE_SCRIBBLE=1 "$LANGWB" "$STG/m5.own" 2>&1)" || true
  if [[ "$got" == "$(printf '430\n0')" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s19_m5_constants${env:+_$env}]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
sed 's/^#lang own$/#lang ownnc/' "$STG/m5.own" > "$STG/m5nc.own"
rm -f "$AOT_TMP_DIR/s19_m5_constants"
LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/m5nc.own" -o "$AOT_TMP_DIR/s19_m5_constants" >/dev/null 2>&1 || true
got="$(LANGWB_FREE_SCRIBBLE=1 LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s19_m5_constants" 2>&1 | grep -v '^alloc \(bytes\|global\)' | sed 's/ blocks=.*not_freed=/ not_freed=/')" || true
if [[ "$got" == "$(printf '430\nalloc record  not_freed=0\n0')" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s19_m5_constants_nc]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# The measurements' workload: the same total with and without the
# collector, and without it every block but the globals freed.
rm -f "$AOT_TMP_DIR/s19_m5_bench"
sed 's/^#lang own$/#lang ownnc/' examples/own/bench/alloc_bench.own > "$STG/alloc_bench.own"
LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/alloc_bench.own" -o "$AOT_TMP_DIR/s19_m5_bench" >/dev/null 2>&1 || true
got="$(LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s19_m5_bench" 2>&1 | grep -v '^alloc \(bytes\|global\)' | sed 's/ blocks=.*not_freed=/ not_freed=/')" || true
if [[ "$got" == "$(printf '602098890\nalloc record  not_freed=0\nalloc string  not_freed=0\n0')" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s19_m5_bench]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi

# Step 19 friction: a closure in a variable that borrows a counted value
# and is passed on is lent (its capture isn't released by the call), a
# counted field read from a fresh value is released by the call it is an
# argument of (the oracle's closures and count cells, `partial` and
# `other`, are checked by s19_m5_oracle), and a cell whose value can reach
# a handle to itself is an error (counted, it would never be freed): the
# analysis's groups (by where objects are made) reaching themselves.
cat > "$STG/fr.own" <<'OWN'
#lang ownnc
type N = N(s);
fn mk() { N(str_concat("a", "b")) }
fn call(g) { g(0) }
fn main() {
  println(mk().s);
  let t = mk().s;
  println(t);
  let s = str_concat("c", "d");
  let f = |x| N(s);
  let n = call(f);
  println(n.s);
  println(s);
  0
}
OWN
for env in "" "OWN_ORACLE=1"; do
  rm -f "$AOT_TMP_DIR/s19_fr"
  env $env LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/fr.own" -o "$AOT_TMP_DIR/s19_fr" >/dev/null 2>&1 || true
  got="$(LANGWB_FREE_SCRIBBLE=1 LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s19_fr" 2>&1 | grep -v '^alloc \(bytes\|global\|partial\|other\)' | sed 's/ blocks=.*not_freed=/ not_freed=/')" || true
  if [[ "$got" == "$(printf 'ab\nab\ncd\ncd\nalloc record  not_freed=0\nalloc string  not_freed=0\n0')" ]]; then
    PASS=$((PASS + 1)); else echo "FAIL [s19_friction_frees${env:+_$env}]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
cat > "$STG/cyc.own" <<'OWN'
#lang own
type Holder = Holder(c, n);
fn main() {
  let c = shared(Holder(0, 1));
  set(c, Holder(c, 2));
  println(get(c).n);
  0
}
OWN
got="$("$LANGWB" "$STG/cyc.own" 2>&1)" || true
if [[ "$got" == *"4:10: error: this cell may come to hold a handle to itself"* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s19_friction_cycle]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
# Its twin: a cell holding a record that holds another cell (whose value
# can't reach the first) is fine: by site, not by type.
sed -e 's/set(c, Holder(c, 2))/set(c, Holder(shared(7), 2))/' "$STG/cyc.own" > "$STG/cyc_ok.own"
got="$("$LANGWB" "$STG/cyc_ok.own" 2>&1)" || true
if [[ "$got" == "$(printf '2\n0')" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s19_friction_cycle_ok]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi

# After Step 19 (FN-39 to FN-41): a shared record with only plain fields is
# released, not freed, by each holder's drop; a variable that takes a value
# its function was only lent is a borrow (`let x = b`) or one more holder;
# and a copy made by a branch's value is counted. Each `eat` is called with
# a value used again; no collector, so a block freed early is scribbled.
i=0
while IFS= read -r eat; do
  i=$((i + 1))
  { echo '#lang ownnc'; echo 'type B = B(n);'; echo "$eat"
    echo 'fn main() { let a = B(1); eat(a); let c = B(2); println(c.n); println(a.n); 0 }'; } > "$STG/lent$i.own"
  LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/lent$i.own" -o "$AOT_TMP_DIR/s19_lent$i" >/dev/null 2>&1 || true
  got="$(LANGWB_FREE_SCRIBBLE=1 LANGWB_ALLOC_STATS=1 "$AOT_TMP_DIR/s19_lent$i" 2>&1 | sed -n 's/^alloc record .*not_freed=/not_freed=/p; /^[0-9]/p' | tr '\n' ' ')" || true
  if [[ "$got" == "2 1 not_freed=0 0 " || "$got" == "2 1 0 not_freed=0 " ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s19_lent_$i]: '$eat' got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done <<'OWN'
fn eat(b) { drop(b); 0 }
fn eat(b) { let x = b; 0 }
fn eat(b) { let x = b; let y = x; 0 }
fn eat(b) { let x = B(7); x = b; 0 }
fn eat(b) { let x = if b.n > 0 { b } else { B(3) }; 0 }
fn eat(b) { let r = &b; let x = if r.n > 0 { r } else { B(3) }; 0 }
fn eat(b) { let f = |z| { let x = b; x.n + z }; f(1); 0 }
OWN
lent19() { printf '#lang own\ntype B = B(n);\ndrop B(n) { println(n) }\n%s\nfn main() { let a = B(1); eat(a); println(a.n + 100); 0 }\n' "$1"; }
expect_eval "s19_lent_let_drops_once" "$(lent19 'fn eat(b) { let x = b; 0 }')" "$(printf '101\n1\n0')"
expect_eval "s19_lent_capture_drops_once" "$(lent19 'fn eat(b) { let f = |z| { let x = b; x.n + z }; println(f(1)); 0 }')" "$(printf '2\n101\n1\n0')"
expect_error "s19_lent_move_in_branch" "$(lent19 'fn eat(b) { let x = if b.n > 0 { b } else { B(2) }; 0 }')" "4:33: error: can't move 'b' into 'x': it is lent to this function, and its owner drops it"
expect_error "s19_lent_move_by_assignment" "$(lent19 'fn eat(b) { let x = B(7); x = b; 0 }')" "4:30: error: can't move 'b' into 'x': it is lent to this function, and its owner drops it"

# Step 22 M0: every value with a drop is dropped once (MU-1 to MU-5), run
# plainly and under the oracle: a field that holds a number, a string or a
# record of another type elsewhere; a cell or a mutex of such values; one
# moved out through a borrow, a lock's variable or a path.
mu22() {
  printf '#lang own\ntype Tx = Tx(id);\ntype P = P(q);\ntype Box = Box(v, w);\ndrop Tx(id) { println(0 - id); }\nfn keep(t) { Box(t, 9) }\nfn peek(t) { println(t.id); 0 }\nfn bump(t) { t.id = t.id + 1; 0 }\n%s\n' "$1"
}
mu22_run() {  # name, program, expected output
  local got mode f="$STG/mu22_$1.own"
  mu22 "$2" > "$f"
  for mode in OWN_ORACLE=0 OWN_ORACLE=1; do
    got="$(env "$mode" "$LANGWB" "$f" 2>&1 | grep -v "nothing calls it" | tr '\n' ' ')" || true
    if [[ "$got" == "$3 " ]]; then PASS=$((PASS + 1)); else
      echo "FAIL [s22_$1 $mode]: expected '$3', got '$got'" >&2; FAIL=$((FAIL + 1)); fi
  done
}
while IFS='|' read -r name want prog; do
  run_test_async mu22_run "$name" "$prog" "$want"
done <<'OWN'
mixed_number|4 -3 0|fn main() { let a = Box(1, 2); let b = Box(Tx(3), 2); println(a.w + b.w); 0 }
mixed_all|8 -3 0|fn main() { let a = Box("s", 2); let b = Box(Tx(3), 2); let c = Box(7, 2); let d = Box(P(4), 2); println(a.w + b.w + c.w + d.w); 0 }
mixed_copy|3 -3 -3 0|fn main() { let a = Box(1, 2); let b = Box(Tx(3), 2); let c = copy(&a); let d = copy(&b); println(c.v + d.w); 0 }
mixed_store|-3 7 -6 0|fn s(b, v) { b.v = v; 0 } fn main() { let a = Box(1, 2); let b = Box(Tx(3), 2); s(&mut a, 5); s(&mut b, Tx(6)); println(7); 0 }
cell_set|-1 5 -2 0|fn main() { let s = shared(Tx(1)); set(s, Tx(2)); println(5); 0 }
mutex_lock|1 1 9 -1 0|fn f(m) { lock m as t { println(t.id); }; 0 } fn main() { let m = mutex(Tx(1)); f(m); f(m); println(9); 0 }
mutex_nested|3 1 -2 -1 0|fn main() { let m = mutex(Tx(1)); let n = mutex(Tx(2)); lock m as t { lock n as u { println(t.id + u.id); }; println(t.id); }; 0 }
mutex_store|-1 9 -2 0|fn main() { let m = mutex(Box(Tx(1), 1)); lock m as t { t.v = Tx(2); }; println(9); 0 }
handle_temporary|-1 1 -2 1 9 0|fn z(m) { 1 } fn main() { println(z(mutex(Tx(1)))); println(z(shared(Tx(2)))); println(9); 0 }
handle_thrown|-1 9 0|fn main() { mutex(Tx(1)); println(9); 0 }
borrow_replace|1 -1 -2 0|fn main() { let b = Box(Tx(1), 1); let t = &mut b; let o = replace(t.v, Tx(2)); println(o.id); 0 }
borrow_put_back|1 -1 -2 0|fn main() { let b = Box(Tx(1), 1); let t = &mut b; let o = t.v; t.v = Tx(2); println(o.id); 0 }
borrow_lends|1 2 7 -2 0|fn main() { let b = Box(Tx(1), 1); let t = &mut b; peek(t.v); bump(t.v); peek(t.v); println(7); 0 }
borrow_shared_lends|1 1 7 -1 0|fn main() { let b = Box(Tx(1), 1); let t = &b; peek(t.v); let o = t.v; println(o.id); println(7); 0 }
borrow_loop|-1 -4 -5 0|fn main() { let b = Box(Tx(1), 1); let t = &mut b; let i = 0; while i < 2 { drop(t.v); t.v = Tx(4 + i); i = i + 1; }; 0 }
lock_replace|1 -1 -2 0|fn main() { let m = mutex(Box(Tx(1), 1)); let o = lock m as t { replace(t.v, Tx(2)) }; println(o.id); 0 }
match_replace|1 -1 7 -5 0|fn main() { let b = Box(Box(Tx(1), 3), 1); match &mut b { Box(v, w) => { let o = replace(v.v, Tx(5)); println(o.id); } }; println(7); 0 }
path_replace|1 5 -1 -5 0|fn main() { let b = Box(Box(Tx(1), 2), 1); let o = replace(b.v.v, Tx(5)); println(o.id); println(b.v.v.id); 0 }
path_lends|1 1 -1 0|fn main() { let b = Box(Box(Tx(1), 2), 1); peek(b.v.v); peek(b.v.v); 0 }
name_body|3 -3 0|fn id(t) { t } fn main() { let y = id(Tx(3)); println(y.id); 0 }
temporary_field|-1 1 -1 0|fn main() { let t = Tx(1); println(copy(&t).id); 0 }
OWN
while IFS='|' read -r name want prog; do expect_error "s22_$name" "$(mu22 "$prog")" "$want"; done <<'OWN'
borrow_keep_bad|9:64: error: 't.v' is moved out and never put back|fn main() { let b = Box(Tx(1), 1); let t = &mut b; let k = keep(t.v); println(k.w); 0 }
borrow_use_bad|error: 't.v' was moved out at|fn main() { let b = Box(Tx(1), 1); let t = &mut b; let k = keep(t.v); peek(t.v); t.v = Tx(2); println(k.w); 0 }
borrow_loop_bad|error: 't.v' was dropped in an earlier iteration of the loop|fn main() { let b = Box(Tx(1), 1); let t = &mut b; let i = 0; while i < 2 { drop(t.v); i = i + 1; }; t.v = Tx(4); 0 }
shared_keep_bad|error: can't move 't.v' out of a shared borrow|fn main() { let b = Box(Tx(1), 1); let t = &b; keep(t.v); 0 }
shared_bump_bad|error: can't lend 't.v' mutably: 't' is a shared borrow (rule 4)|fn main() { let b = Box(Tx(1), 1); let t = &b; bump(t.v); 0 }
shared_part_bad|error: can't assign to 'b.v' while 'o' borrows|fn main() { let b = Box(Tx(1), 1); let t = &b; let o = t.v; b.v = Tx(2); println(o.id); 0 }
path_keep_bad|error: can't move 'b.v.v' out: only a variable's own field can be|fn main() { let b = Box(Box(Tx(1), 2), 1); keep(b.v.v); 0 }
path_borrow_bad|(rule 4)|fn main() { let b = Box(Box(Tx(1), 2), 1); let r = &b.v.v; b.v.v = Tx(2); println(r.id); 0 }
OWN
wait_for_tests

# Step 22 M1: rule 13 (`must Tx by commit, rollback;`), for every way a value
# can end. An accepted program runs alike under the oracle, which finds a
# must-use value that is never finished, or finished twice.
for prog in tx tx_list tx_state tx_closure; do expect_file "s22_$prog" "examples/own/$prog.own"; done
expect_file_error "s22_tx_bad" examples/own/tx_bad.own "10:6: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)"
expect_file_error "s22_tx_bad_path" examples/own/tx_bad.own "11:58: note: it moves here, but not on every path"
expect_file_error "s22_tx_list_bad" examples/own/tx_list_bad.own "12:12: error: 'rest' may be dropped with a Tx in it, which must go to commit (rule 13)"
expect_file_error "s22_tx_state_bad" examples/own/tx_state_bad.own "14:2: error: 'c' is overwritten while it may hold an Open, which must go to close (rule 13)"
expect_file_error "s22_tx_closure_bad" examples/own/tx_closure_bad.own "10:6: error: the closure that keeps 't' may be dropped without a call: a Tx must go to commit (rule 13)"
must22() {
  cat <<'OWN'
#lang own
type Tx = Tx(id);
type Box = Box(v, w);
type List = Nil | Cons(head, tail);
type Opt = None | Some(x);
must Tx by commit, rollback;
fn commit(t) { println(t.id); drop(t); }
fn rollback(t) { println(0 - t.id); drop(t); }
fn peek(t) { t.id }
fn id(t) { t }
OWN
  printf '%s\n' "$1"
}
must22_run() {  # name, program, expected output
  local got mode f="$STG/must22_$1.own"
  must22 "$2" > "$f"
  for mode in OWN_ORACLE=0 OWN_ORACLE=1; do
    got="$(env "$mode" "$LANGWB" "$f" 2>&1 | grep -v "nothing calls it" | tr '\n' ' ')" || true
    if [[ "$got" == "$3 " ]]; then PASS=$((PASS + 1)); else
      echo "FAIL [s22_must_$1 $mode]: expected '$3', got '$got'" >&2; FAIL=$((FAIL + 1)); fi
  done
}
while IFS='|' read -r name want prog; do run_test_async must22_run "$name" "$prog" "$want"; done <<'OWN'
assign|1 2 0|fn main() { let t = Tx(1); commit(t); t = Tx(2); commit(t); 0 }
both|1 2 0|fn main() { let b = Box(Tx(1), Tx(2)); match b { Box(v, w) => { commit(v); commit(w); } }; 0 }
boxclo|1 0|fn main() { let t = Tx(1); let b = Box(|| { commit(t); 0 }, 2); match b { Box(f, w) => f() }; 0 }
clo|1 0|fn main() { let t = Tx(1); let f = || commit(t); f(); 0 }
copybox|3 1 0|fn main() { let b = Box(3, 2); let c = copy(&b); println(c.v); let d = Box(Tx(1), 2); match d { Box(v, w) => commit(v) }; 0 }
dropmust|1 101 0|drop Tx(id) { println(100 + id) } fn main() { let t = Tx(1); commit(t); 0 }
flag|1 5 0|fn main() { let t = Tx(1); if t.id > 0 { commit(t); t = Tx(5); } else { 0 }; commit(t); 0 }
id|1 0|fn main() { commit(id(Tx(1))); 0 }
list|1 2 0|fn all(l) { match l { Nil => 0, Cons(h, t) => { commit(h); all(t) } } } fn main() { all(Cons(Tx(1), Cons(Tx(2), Nil))); 0 }
loop|0 1 2 0|fn main() { let i = 0; while i < 3 { let t = Tx(i); commit(t); i = i + 1; }; 0 }
loopafter|1 0|fn f(n) { let v = Some(Tx(1)); let i = 0; while i < n { match v { Some(t) => commit(t), None => 0 }; v = None; i = i + 1; }; match v { Some(t) => commit(t), None => 0 }; 0 } fn main() { f(2); 0 }
mainconst|1 0|fn main() { let t = Tx(1); if 1 > 2 { println(5); } else { commit(t); }; 0 }
mixed|2 3 0|fn main() { let a = Box(1, 2); let b = Box(Tx(3), 2); println(a.w); match b { Box(v, w) => commit(v) }; 0 }
mixed2|3 0|fn main() { let a = Box(1, 2); drop(a); let b = Box(Tx(3), 2); match b { Box(v, w) => commit(v) }; 0 }
one|1 0|fn main() { let t = Tx(1); commit(t); 0 }
optlocal|3 0|fn main() { let o = Some(Tx(3)); match replace(o, None) { Some(v) => commit(v), None => 0 }; 0 }
optnone|3 9 0|fn main() { let a = None; let b = Some(Tx(3)); match b { Some(v) => commit(v), None => 0 }; match a { None => println(9), Some(q) => commit(q) }; 0 }
other|1 0|fn main() { let b = Box(1, 2); drop(b); let t = Tx(1); commit(t); 0 }
out|1 2 0|fn main() { let b = Box(Tx(1), 2); match b { Box(v, w) => { commit(v); println(w); } }; 0 }
param|1 -2 0|fn f(t, c) { if c > 0 { commit(t) } else { rollback(t) } } fn main() { f(Tx(1), 1); f(Tx(2), 0 - 1); 0 }
paths|1 0|fn main() { let t = Tx(1); if t.id > 0 { commit(t); } else { rollback(t); }; 0 }
paths2|1 0|fn main() { let t = Tx(1); let c = 5; if c > 0 { commit(t); } else { commit(t); }; 0 }
paths3|1 -1 0|fn f(c) { let t = Tx(1); if c > 0 { commit(t); } else { rollback(t); }; 0 } fn main() { f(1); f(0 - 1); 0 }
paths4|1 -1 0|fn f(c) { let t = Tx(1); if c > 0 { commit(t) } else { rollback(t) } } fn main() { f(1); f(0 - 1); 0 }
paths5|1 -1 0|fn f(c) { let t = Tx(1); if c > 0 { commit(t); 0 } else { rollback(t); 0 }; 0 } fn main() { f(1); f(0 - 1); 0 }
peek|1 1 0|fn main() { let t = Tx(1); println(peek(t)); commit(t); 0 }
repl|1 2 0|fn main() { let b = Box(Tx(1), 2); commit(replace(b.v, Tx(2))); match b { Box(v, w) => commit(v) }; 0 }
replace|1 -2 0|fn main() { let b = Box(Tx(1), 2); let r = &mut b; commit(replace(r.v, Tx(2))); match b { Box(v, w) => rollback(v) }; 0 }
result|4 0|fn mk(i) { Tx(i) } fn main() { let t = mk(4); commit(t); 0 }
retry|1 0|fn step(t, n) { if n == 0 { commit(t) } else { step(t, n - 1) } } fn main() { step(Tx(1), 3); 0 }
state|5 0|type Conn = Open(fd) | Closed(why); must Open by close; fn close(c) { println(c.fd); drop(c); Closed(3) } fn main() { let c = Open(5); let d = close(c); 0 }
state2|5 3 0|type Conn = Open(fd) | Closed(why); must Open by close; fn close(c) { match &c { Open(fd) => println(fd), Closed(w) => println(w) }; drop(c); Closed(3) } fn main() { let c = Open(5); c = close(c); c = close(c); 0 }
task|1 0|fn main() { let t = Tx(1); scope { spawn { commit(t); } } 0 }
tmpnum|2 1 0|fn mk() { Box(5, Box(2, 3)) } fn main() { let k = mk().w; println(k.v); commit(Tx(1)); 0 }
twodecl|7 2 0|must Tx by abort; fn abort(t) { println(7); drop(t) } fn main() { abort(Tx(1)); commit(Tx(2)); 0 }
unused|3 0|fn main() { println(3); 0 }
OWN
while IFS='|' read -r name want prog; do expect_error "s22_must_${name}_bad" "$(must22 "$prog")" "$want"; done <<'OWN'
assign|11:27: error: 't' is overwritten while it may hold a Tx, which must go to commit or rollback (rule 13)|fn main() { let t = Tx(1); t = Tx(2); commit(t); 0 }
box|11:16: error: 'b' may be dropped with a Tx in it, which must go to commit or rollback (rule 13)|fn main() { let b = Box(Tx(1), 2); println(b.w); 0 }
boxclo|11:16: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn main() { let t = Tx(1); let b = Box(|| { commit(t); 0 }, 2); println(b.w); 0 }
cell|11:16: error: 'c' holds a Tx, and no one place finishes what a cell or a mutex holds: it must go to commit or rollback (rule 13)|fn main() { let c = shared(Tx(1)); println(3); 0 }
cellget|11:42: error: what a cell or a mutex holds can't be copied: a Tx must go to commit or rollback (rule 13)|fn main() { let c = shared(Tx(1)); commit(get(c)); 0 }
cellset|11:35: error: what a cell or a mutex holds is overwritten while it may hold a Tx, which must go to commit or rollback (rule 13)|fn main() { let c = shared(Tx(1)); set(c, Tx(2)); 0 }
clo0|11:16: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn main() { let t = Tx(1); let f = || commit(t); println(3); 0 }
clo1|11:16: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn main() { let t = Tx(1); let f = || commit(t); if peek(t) > 3 { f(); } else { 0 }; 0 }
unreached_nested_if|11:120: error: 'o' may be dropped with a Tx in it, which must go to commit or rollback (rule 13)|fn all(l) { match l { Nil => 0, Cons(a, s) => { commit(a); all(s) } } } fn f(b, c) { let l = Cons(Tx(b + 10), Nil); let o = Some(Tx(b)); if c > 0 { match o { Some(x) => { commit(x); 0 }, None => 0 }; 0 } else { if c > 0 { println(9); 0 } else { 0 }; 0 }; all(l); 0 } fn main() { f(1, 0); f(2, 0); f(3, 1); f(4, 1); 0 }
unreached_loop|11:120: error: 'o' may be dropped with a Tx in it, which must go to commit or rollback (rule 13)|fn all(l) { match l { Nil => 0, Cons(a, s) => { commit(a); all(s) } } } fn f(b, c) { let l = Cons(Tx(b + 10), Nil); let o = Some(Tx(b)); if c > 0 { match o { Some(x) => { commit(x); 0 }, None => 0 }; 0 } else { let i = c; while i > 0 { println(i); i = i - 1; }; 0 }; all(l); 0 } fn main() { f(1, 0); f(2, 0); f(3, 1); f(4, 1); 0 }
clo_both|11:69: error: the closure that keeps 't' may be dropped without a call: a Tx must go to commit or rollback (rule 13)|fn main() { let i = 0; while i < 2 { let t = Tx(1); let z = "s"; let f = || { println(z); commit(t); 0 }; if i > 0 { f(); 0 } else { 0 }; i = i + 1; }; 0 }
clo_both_alias|11:110: error: the closure that keeps 't' may be dropped without a call: a Tx must go to commit or rollback (rule 13)|fn main() { let i = 0; while i < 2 { let t = Tx(1); let z = "s"; let f = || { println(z); commit(t); 0 }; let h = f; if i > 0 { h(); 0 } else { 0 }; i = i + 1; }; 0 }
clo_passed|11:6: error: the closure that keeps 't' may be dropped without a call: a Tx must go to commit or rollback (rule 13)|fn go(k, c) { if c > 3 { k(); } else { 0 }; 0 } fn main() { let i = 0; while i < 9 { let t = Tx(1); let f = || commit(t); go(f, i); i = i + 1; }; 0 }
clo2|11:30: error: the closure that keeps 't' may be dropped without a call: a Tx must go to commit or rollback (rule 13)|fn go(c) { let t = Tx(1); let f = || commit(t); if c > 3 { f(); } else { 0 }; 0 } fn main() { go(1); go(5); 0 }
closcopy|11:16: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn main() { let t = Tx(1); let b = Box(|| { commit(t); 0 }, 2); let c = copy(&b); 0 }
copy|11:41: error: 't' can't be copied: a Tx must go to commit or rollback (rule 13)|fn main() { let t = Tx(1); let u = copy(&t); commit(t); commit(u); 0 }
copybox|11:49: error: 'b' can't be copied: a Tx must go to commit or rollback (rule 13)|fn main() { let b = Box(Tx(1), 2); let c = copy(&b); match b { Box(v, w) => commit(v) }; match c { Box(v, w) => commit(v) }; 0 }
ctor|11:12: error: a Tx is thrown away here: it must go to commit or rollback (rule 13)|fn main() { Tx(1); println(5); 0 }
deadmove|11:16: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn main() { let t = Tx(1); if 1 > 2 { commit(t); } else { println(5); }; 0 }
drop|11:32: error: this drop doesn't finish 't': a Tx must go to commit or rollback (rule 13)|fn main() { let t = Tx(1); drop(t); 0 }
dropbody|11:56: error: 'r' may be dropped with a Tx in it, which must go to commit or rollback (rule 13)|type R = R(q); drop R(q) { println(4) } fn main() { let r = R(Tx(1)); 0 }
dropbox|11:40: error: 'b' may be dropped with a Tx in it, which must go to commit or rollback (rule 13)|fn main() { let b = Box(Tx(1), 2); drop(b); 0 }
dropin|11:35: error: 'u' may be dropped with a Tx in it, which must go to commit or rollback (rule 13)|type U = U(t); fn finish(u) { drop(u) } must U by finish; fn main() { finish(U(Tx(1))); 0 }
dropmust|11:50: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|drop Tx(id) { println(100 + id) } fn main() { let t = Tx(1); 0 }
end|11:16: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn main() { let t = Tx(1); println(t.id); 0 }
generic|11:21: error: this drop doesn't finish 'x': a Tx must go to commit or rollback (rule 13)|fn discard(x) { drop(x) } fn main() { discard(Box(1, 2)); discard(Tx(1)); 0 }
helper|11:17: error: this drop doesn't finish 't': a Tx must go to commit or rollback (rule 13)|fn fin(t) { drop(t) } fn main() { fin(Tx(1)); 0 }
ignored|11:28: error: this value is dropped after the call to 'z', which doesn't finish it: a Tx must go to commit or rollback (rule 13)|fn z(t) { 0 } fn main() { z(Tx(1)); 0 }
list|11:16: error: 'l' may be dropped with a Tx in it, which must go to commit or rollback (rule 13)|fn main() { let l = Cons(Tx(1), Nil); println(3); 0 }
loop|11:41: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn main() { let i = 0; while i < 3 { let t = Tx(i); i = i + 1; }; 0 }
loopempty|11:14: error: 'v' may be dropped with a Tx in it, which must go to commit or rollback (rule 13)|fn f(n) { let v = Some(Tx(1)); let i = 0; while i < n { match v { Some(t) => commit(t), None => 0 }; v = None; i = i + 1; }; 0 } fn main() { f(2); 0 }
loopmove|11:16: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn main() { let t = Tx(1); let i = 0; while i < 2 { if i == 5 { commit(t); t = Tx(2); } else { 0 }; i = i + 1; }; 0 }
main|11:0: error: main's result may hold a Tx, which nothing finishes: it must go to commit or rollback (rule 13)|fn main() { Tx(1) }
match|11:16: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn main() { let t = Tx(1); match t.id { 1 => commit(t), _ => println(5) }; 0 }
mixed|11:35: error: 'b' may be dropped with a Tx in it, which must go to commit or rollback (rule 13)|fn main() { let a = Box(1, 2); let b = Box(Tx(3), 2); println(a.w + b.w); 0 }
mixedcalls|11:14: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn f(c) { let t = Tx(1); if c > 0 { commit(t); } else { if c > 5 { println(5); } else { println(6); } }; 0 } fn main() { f(1); f(0 - 1); 0 }
mutex|11:16: error: 'm' holds a Tx, and no one place finishes what a cell or a mutex holds: it must go to commit or rollback (rule 13)|fn main() { let m = mutex(Tx(1)); lock m as t { println(t.id); }; 0 }
noctor|11:5: error: must: 'Foo' is not a constructor|must Foo by commit; fn main() { commit(Tx(2)); 0 }
nofn|11:49: error: must: 'shut' is not a function of the program|type Conn = Open(fd) | Closed(why); must Open by shut; fn main() { let c = Closed(5); 0 }
optmain|11:0: error: main's result may hold a Tx, which nothing finishes: it must go to commit or rollback (rule 13)|fn main() { Some(Tx(1)) }
order|11:70: error: 't' was moved into 'return0' in an earlier iteration of the loop, at 11:70|fn f(c) { let t = Tx(1); while c > 0 { c = c - 1; if c == 2 { return0(t) } else { 0 }; }; 0 } fn return0(t) { commit(t) } fn main() { f(3); 0 }
param|11:5: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn f(t, c) { if c > 0 { commit(t) } else { 0 } } fn main() { f(Tx(1), 1); f(Tx(2), 0 - 1); 0 }
paramplain|11:36: error: 't' is overwritten while it may hold a Tx, which must go to commit or rollback (rule 13)|fn f(t) { let u = t; println(u.id); t = Tx(5); 0 } fn main() { f(Tx(1)); 0 }
part|11:49: error: 'v' may not be finished: a Tx must go to commit or rollback (rule 13)|fn main() { let b = Box(Tx(1), 2); match b { Box(v, w) => println(w) }; 0 }
partial|11:56: error: 'w' may not be finished: a Tx must go to commit or rollback (rule 13)|fn main() { let b = Box(Tx(1), Tx(2)); match b { Box(v, w) => commit(v) }; 0 }
path|11:14: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn f(c) { let t = Tx(1); if c > 0 { commit(t); } else { println(5); }; 0 } fn main() { f(1); f(0 - 1); 0 }
some|11:16: error: 'l' may be dropped with a Tx in it, which must go to commit or rollback (rule 13)|fn main() { let l = Some(Tx(1)); println(3); 0 }
state|11:135: error: 'c' is overwritten while it may hold an Open, which must go to close (rule 13)|type Conn = Open(fd) | Closed(why); must Open by close; fn close(c) { println(c.fd); drop(c); Closed(3) } fn main() { let c = Open(5); c = Closed(1); 0 }
store|11:37: error: 'b.v' is overwritten while it may hold a Tx, which must go to commit or rollback (rule 13)|fn main() { let b = Box(Tx(1), 2); b.v = Tx(2); match b { Box(v, w) => commit(v) }; 0 }
temp|11:25: error: this value is dropped after the call to 'peek', which doesn't finish it: a Tx must go to commit or rollback (rule 13)|fn main() { println(peek(Tx(1))); 0 }
threeway|11:14: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn f(c) { let t = Tx(1); match c { 1 => commit(t), 2 => rollback(t), _ => println(5) }; 0 } fn main() { f(1); f(2); f(3); 0 }
thrown|11:12: error: a Tx is thrown away here: it must go to commit or rollback (rule 13)|fn main() { id(Tx(1)); 0 }
tmpfield|11:54: error: this takes 'w' out of a value nothing holds, and the rest of it would never be dropped: bind it first (let x = ...;)|fn mk() { Box(Tx(1), Box(2, 3)) } fn main() { let k = mk().w; println(k.v); 0 }
twice|11:45: error: 't' was moved into 'commit' at 11:34|fn main() { let t = Tx(1); commit(t); commit(t); 0 }
unused|11:39: error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|fn f(t) { println(3) } fn main() { let t = Tx(1); f(t); 0 }
wild|11:35: error: a part this match doesn't take may be a Tx, which must go to commit or rollback (rule 13)|fn main() { let b = Box(Tx(1), 2); match b { Box(_, w) => println(w) }; 0 }
OWN
# M2: the notes: each move of a value one path forgets, and a call that
# passes a function the value it doesn't finish (also in the editor).
while IFS='|' read -r name want prog; do expect_error "s22_must_note_$name" "$(must22 "$prog")" "$want"; done <<'OWN'
path_first|11:47: note: it moves here, but not on every path|fn f(c) { let t = Tx(1); match c { 1 => commit(t), 2 => rollback(t), _ => println(5) }; 0 } fn main() { f(1); f(2); f(3); 0 }
path_second|11:65: note: it moves here, but not on every path|fn f(c) { let t = Tx(1); match c { 1 => commit(t), 2 => rollback(t), _ => println(5) }; 0 } fn main() { f(1); f(2); f(3); 0 }
param|11:31: note: it moves here, but not on every path|fn f(t, c) { if c > 0 { commit(t) } else { 0 } } fn main() { f(Tx(1), 1); f(Tx(2), 0 - 1); 0 }
call|11:58: note: a Tx is passed to 'discard' here|fn discard(x) { drop(x) } fn main() { discard(Box(1, 2)); discard(Tx(1)); 0 }
call_assigned|11:63: note: a Tx is passed to 'f' here|fn f(t) { let u = t; println(u.id); t = Tx(5); 0 } fn main() { f(Tx(1)); 0 }
twice|7:30: note: commit drops it|fn main() { let t = Tx(1); commit(t); commit(t); 0 }
OWN
lsp_expect "s22_must_lsp" "$PWD/examples/own/tx_bad.own" '[]' "DIAG 6:11 Own can't fully check this: nothing calls it, so the analysis never reached it | 9:6 't' may not be finished: a Tx must go to commit or rollback (rule 13)"

# Copies of a function split by its arguments' types keep types of their own
# (MU-15): their nodes had the same ids, so `size`, which waits a round, read
# the number's type in the string's copy (120).
COPY_TYPES="$(cat <<'ML'
prim kind transfer => { transfer_result_int64() };
prim size transfer => { transfer_result_int64() };
analysis_macro kind =>
  let y = syntax_argument(syntax_form(), 0) in
  syntax_template("expr", "size($1, $2)",
                  syntax_int64(if string_equal(analysis_type_name(y, 0), "int64") then 1 else 20), y);
analysis_macro size =>
  let y = syntax_argument(syntax_form(), 1) in
  syntax_template("expr", "$1 + $2", syntax_argument(syntax_form(), 0),
                  syntax_int64(if string_equal(analysis_type_name(y, 0), "int64") then 100 else 300));
ML
)"
expect_eval "copy_types_let" "$COPY_TYPES
let f = fn(x) => let y = x in kind(y) in
{ println(f(1)); println(f(\"ab\")); 0 }" "$(printf '101\n320\n0')"
expect_eval "copy_types_def" "$COPY_TYPES
def f = fn(x) => let y = x in kind(y);
{ println(f(1)); println(f(\"ab\")); 0 }" "$(printf '101\n320\n0')"
# Local functions that name later ones, a chain of them (MU-22): the last got
# the depth of the function that reached it first, and the analysis stopped on
# an assertion when their owner named it too.
expect_eval "local_fn_chain" 'def f = fn(n) => { def a = fn(k) => b(k) + 1; def b = fn(k) => c(k) + 1; def c = fn(k) => d(k) + 1; def d = fn(k) => k * 2; a(n) + d(n) };
{ println(f(3)); println(f(4)); 0 }' "$(printf '15\n19\n0')"
expect_eval "local_fn_chain_recursive" 'def f = fn(n) => { def a = fn(k) => b(k) + 1; def b = fn(k) => c(k) + 1; def c = fn(k) => d(k) + n; def d = fn(k) => if k > 0 then a(k - 1) else 0; a(n) + d(n) };
{ println(f(3)); 0 }' "$(printf '35\n0')"
# A variable is boxed only if it may be assigned after a closure captured it,
# or by one (MU-23): each way it may, and ones where it can't.
_BOX() { expect_eval "closure_var_$1" "$2" "$3"; }
_BOX assigned_after 'let x = 1 in let g = fn(u) => x in { x = 2; g(0) }' 2
_BOX assigned_before 'let x = 1 in { x = 2; let g = fn(u) => x in g(0) }' 2
_BOX assigned_inside 'let x = 1 in let g = fn(u) => { x = x + 1; x } in { g(0); g(0); x }' 3
_BOX next_turn 'let x = 1 in let i = 0 in let s = 0 in { while i < 3 do { x = x + 1; let g = fn(u) => x in s = s + g(0); i = i + 1 }; s }' 9
_BOX kept_over_a_turn 'let x = 1 in let i = 0 in let g = fn(u) => 0 in let r = 0 in { while i < 2 do { x = x + 10; r = r + g(0); let h = fn(u) => x in g = h; i = i + 1 }; r + g(0) }' 42
_BOX branches 'let x = 1 in { if x > 5 then let g = fn(u) => x in g(0) else { x = 7; x }; x }' 7
_BOX after_a_branch 'let x = 1 in let r = 0 in let g = fn(u) => 0 in { if x < 5 then g = fn(u) => x else 0; x = 7; g(0) }' 7
_BOX definitions_first '{ let x = 1 in { x = 2; def g = fn(u) => x; g(0) } }' 2
_BOX in_its_own_value 'let g = fn(u) => 5 in { g = let h = g in fn(u) => h(0) + 1; g(0) }' 6
# An operand is what it was when it was evaluated (MU-24).
_BOX operand 'let x = 1 in x + { x = 3; x }' 4
_BOX argument 'let f = fn(a, b) => a * 10 + b in let x = 1 in f(x, { x = 3; x })' 13
_BOX operand_captured 'let x = 1 in let r = x + { x = 3; x } in let g = fn(u) => x in r * 10 + g(0)' 43
# Statements of an inlined function run in order (MU-25: IFA's inliner read
# the function's nodes backwards).
expect_eval "inlined_in_order" 'let v = 9 in let g = fn(a) => { println(77); println(v + 0); println(44); 6 } in { g(v); v = 3; v }' "$(printf '77\n9\n44\n3')"
# Step 22 M3: random programs (tests/own_must_random.py) found these. Drops:
# a part a match doesn't name, a variant with no fields freed, a value two
# contours of a function disagree on, a flag's mark left on a copy of a
# function, a counted field's glue.
own22_run() {  # name, program, expected output: plainly, by the oracle, without frees
  local got mode f="$STG/own22_$1.own"
  printf '#lang own\ntype Tx = Tx(id);\ntype Box = Box(v, w);\ntype List = Nil | Cons(head, tail);\ntype E = A(v) | B(w, k) | C;\ntype Opt = None | Some(x);\ndrop Tx(id) { println(100 + id) }\nfn commit(t) { println(t.id); drop(t); }\n%s\n' "$2" > "$f"
  for mode in OWN_ORACLE=0 OWN_ORACLE=1 OWN_FREE=0; do
    got="$(env "$mode" "$LANGWB" "$f" 2>&1 | grep -v "nothing calls it" | tr '\n' ' ')" || true
    if [[ "$got" == "$3 " ]]; then PASS=$((PASS + 1)); else
      echo "FAIL [s22_m3_$1 $mode]: expected '$3', got '$got'" >&2; FAIL=$((FAIL + 1)); fi
  done
}
while IFS='|' read -r name want prog; do own22_run "$name" "${prog//@/|}" "$want"; done <<'OWN'
empty_then_captured|1 101 0|fn f(c) { let v = None; if c > 0 { v = Some(Tx(1)); 0 } else { 0 }; let g = || { match v { Some(x) => { commit(x); 0 }, None => 0 }; 0 }; g(); 0 } fn main() { f(0); f(1); 0 }
unnamed_part|1 101 102 0|fn main() { let b = Box(Tx(1), Tx(2)); match b { Box(v, _) => { commit(v); 0 } }; 0 }
other_arm|1 101 102 0|fn f(e) { match e { A(v) => { commit(v); 0 }, B(_, k) => k, C => 0 } } fn main() { f(A(Tx(1))); f(B(Tx(2), 3)); f(C); 0 }
catch_all|1 101 102 0|fn f(e) { match e { A(v) => { commit(v); 0 }, _ => 0 } } fn main() { f(A(Tx(1))); f(B(Tx(2), 3)); f(C); 0 }
catch_all_nested|1 101 107 108 102 107 108 0|fn f(e) { match e { A(v) => { commit(v); 0 }, _ => match e2() { A(v) => { commit(v); 0 }, _ => 5 } } } fn e2() { B(Tx(7), Tx(8)) } fn main() { f(A(Tx(1))); f(B(Tx(2), 3)); f(C); 0 }
bound_all|1 101 7 102 7 0|fn f(e) { match e { A(v) => { commit(v); 0 }, x => { println(7); 0 } } } fn main() { f(A(Tx(1))); f(B(Tx(2), 3)); f(C); 0 }
by_contour|101 102 0|fn f(e) { match e { A(v) => { drop(v); 0 }, B(x, k) => 5 } } fn main() { f(A(Tx(1))); f(B(Tx(2), 3)); 0 }
dead_arm|102 0|fn f(e) { match e { A(v) => { drop(v); 0 }, B(x, k) => k, C => 0 } } fn main() { f(B(Tx(2), 3)); f(C); 0 }
drop_part|101 0|fn f(p) { match p { Box(a, b) => { drop(a); 0 } }; 0 } fn main() { f(Box(Tx(1), 2)); 0 }
copied_param|1 101 102 0|fn f(t, c) { if c > 0 { 0 } else { match Cons(3, Cons(4, Nil)) { Nil => 0, Cons(a, s) => 0 }; commit(t); 0 }; 0 } fn main() { f(Tx(1), 0); f(Tx(2), 1); 0 }
copied_let|101 101 0|fn all(l) { match l { Nil => 0, Cons(h, t) => { drop(h); all(t) } } } fn sk(l) { match l { Nil => 0, Cons(h, t) => sk(t) } } fn f(c) { let v = Cons(Tx(1), Nil); if c > 0 { all(v); 0 } else { sk(v); 0 }; 0 } fn main() { f(0); f(1); 0 }
task_one_path|101 101 0|fn f(b, c) { let v = Tx(b); if c > 0 { scope { spawn { drop(v); } }; 0 } else { 0 }; 0 } fn main() { let i = 0; while i < 2 { f(1, i); i = i + 1; }; 0 }
task_param_one_path|101 101 0|fn f(v, c) { if c > 0 { scope { spawn { drop(v); } }; 0 } else { 0 }; 0 } fn main() { let i = 0; while i < 2 { f(Tx(1), i); i = i + 1; }; 0 }
assign_nullary|701 0|fn main() { let v = Some(Tx(601)); v = None; 0 }
assign_nullary_back|701 0|fn main() { let v = None; v = Some(Tx(601)); v = None; 0 }
assign_nullary_captured|701 0|fn main() { let v = Some(Tx(601)); let g = || { v = None; 0 }; g(); 0 }
assign_nullary_loop|701 701 0|fn main() { let v = None; let i = 0; while i < 4 { v = if i == 1 { None } else { if i == 3 { None } else { Some(Tx(601)) } }; i = i + 1; }; 0 }
assign_nullary_one_path|701 701 0|fn f(c) { let v = Some(Tx(601)); if c > 0 { drop(v); 0 } else { 0 }; v = None; 0 } fn main() { f(0); f(1); 0 }
clone_names_original|101 0|fn all(l) { match l { Nil => 0, Cons(a, s) => { drop(a); all(s) } } } fn h(p) { match p { Some(a) => { all(a); 0 }, None => 0 }; 0 } fn id(t) { t } fn one(p) { drop(p); 0 } fn f(b) { let v = Some(Some(Cons(3, Cons(Tx(b + 1), Nil)))); let w = Box(4, 3); let u = id(v); match w { Box(_, a) => { one(a); 0 } }; match u { Some(a) => { h(a); 0 }, None => 0 }; 0 } fn main() { f(0); 0 }
copied_task|101 101 0|fn one(l) { match l { Nil => 0, Cons(h, t) => { drop(h); 0 } } } fn f(b, c) { let v = Cons(Tx(b), Nil); if c > 0 { scope { spawn { one(v); } }; 0 } else { 0 }; 0 } fn main() { f(1, 0); f(1, 1); 0 }
OWN
# MU-26: a closure freed twice, by its call and by its owner: its call had
# the mark of the function before it was copied per contour, or was in a
# function other closures are passed to. `alloc error` counts such frees.
own26_run() {  # name, body of f after `v` is an empty or a full Some
  local got f="$STG/own26_$1"
  printf '#lang own\ntype Tx = Tx(id);\ntype Opt = None | Some(x);\ndrop Tx(id) { println(100 + id) }\nfn commit(t) { println(t.id); drop(t); }\nfn ap(k) { k(); 0 }\nfn aq(k) { ap(k); 0 }\nfn f(c) { let v = None; if c > 0 { v = Some(Tx(1)); 0 } else { 0 }; %s 0 }\nfn main() { f(0); f(1); 0 }\n' "$2" > "$f.own"
  "$LANGWB" build "$f.own" -o "$f" 2>/dev/null || true
  got="$(LANGWB_ALLOC_STATS=1 "$f" 2>&1 >/dev/null | grep -v '^alloc \(bytes\|global\)' | grep -vc 'not_freed=0$')$("$f" 2>&1 | tr '\n' ' ')" || true
  if [[ "$got" == "01 101 0 " ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [own26_$1]: expected '01 101 0 ' (lines not freed once, output), got '$got'" >&2; FAIL=$((FAIL + 1)); fi
}
own26_g='let g = || { match v { Some(x) => { commit(x); 0 }, None => 0 }; 0 };'
own26_run called "$own26_g g();"
own26_run alias "$own26_g let h = g; h();"
own26_run passed "$own26_g ap(g);"
own26_run passed_alias "$own26_g let h = g; ap(h);"
own26_run passed_on "$own26_g aq(g);"
own26_run inline 'ap(|| { match v { Some(x) => { commit(x); 0 }, None => 0 }; 0 });'
# A program langwb runs itself: what only a global holds (a constructor with
# no fields) is not collected. Its globals are in the JIT's memory, which the
# collector didn't know. Enough garbage here for several collections.
cat > "$STG/jit_roots.ml" <<'ML'
type L = Nil | C(h, t);
type T = Red | Green | Blue | Mix(p, q);
rec build = fn(n, acc) => if n == 0 then acc else build(n - 1, C(n, acc)) in
rec sum = fn(l) => match l { Nil => 0, C(h, t) => h + sum(t) } in
rec churn = fn(k, s) => if k == 0 then s else churn(k - 1, s + sum(build(1000, Nil))) in
let pick = fn(i) => if i == 0 then Red else if i == 1 then Green else if i == 2 then Blue else Mix(i, i) in
let code = fn(t) => match t { Red => 1, Green => 2, Blue => 3, Mix(p, q) => p + q } in
rec all = fn(i) => if i == 5 then 0 else { println(code(pick(i))); all(i + 1) } in
{ all(0); println(churn(20000, 0)); all(0); 0 }
ML
got="$("$LANGWB" "$STG/jit_roots.ml" 2>&1 | tr '\n' ' ')" || true
if [[ "$got" == "1 2 3 6 8 10010000000 1 2 3 6 8 0 " ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [jit_roots]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
while IFS='|' read -r name want prog; do expect_error "s22_must_${name}_bad" "$(must22 "$prog")" "$want"; done <<'OWN'
unnamed|11:39: error: a part this match doesn't take may be a Tx, which must go to commit or rollback (rule 13)|fn main() { let b = Box(Tx(1), Tx(2)); match b { Box(v, _) => commit(v) }; 0 }
assign_nullary|11:33: error: 'v' is overwritten while it may hold a Tx, which must go to commit or rollback (rule 13)|fn main() { let v = Some(Tx(1)); v = None; 0 }
lost_type|11:66: error: 'q' may not be finished: a Tx must go to commit or rollback (rule 13)|fn all8(l) { match l { Nil => 0, Cons(a, s) => { match a { Box(p, q) => { commit(p); 0 } }; all8(s) } } } fn all15(l) { match l { Nil => 0, Cons(a, s) => { all15(s) } } } fn f(b, c2, c3) { let e = Nil; let v = if c2 > 0 { e } else { Cons(Box(Tx(b + 3), Tx(b + 4)), Cons(Box(Tx(b + 1), Tx(b + 2)), Nil)) }; if c3 > 0 { let g = || { all8(v); 0 }; g(); let w = Tx(b + 5); rollback(w); 0 } else { all15(v); 0 }; 0 } fn main() { f(5000, 0, 1); f(7000, 1, 1); 0 }
drop_head|11:53: error: this drop doesn't finish 'a': a Tx must go to commit or rollback (rule 13)|fn all(l) { match l { Nil => 0, Cons(a, s) => { drop(a); all(s) } } } fn main() { all(Cons(Tx(1), Nil)); 0 }
OWN
# Objects of one type that hold different things (MU-20, MU-21). The same
# types in different fields: the analysis told creation points apart by the
# types stored, not by the field, and one `Box` held a number and an object.
while IFS='|' read -r name want prog; do own22_run "$name" "${prog//@/|}" "$want"; done <<'OWN'
swapped_fields|101 102 0|fn main() { let a = Box(Tx(1), 5); let c = Box(4, Tx(2)); drop(a); drop(c); 0 }
swapped_read|5 4 102 101 0|fn main() { let a = Box(Tx(1), 5); let c = Box(4, Tx(2)); println(a.w); println(c.v); 0 }
swapped_nested|101 102 0|fn main() { let a = Box(Box(Tx(1), 2), Box(3, Tx(2))); drop(a); 0 }
swapped_helpers|4 102 101 0|fn p(x) { Box(x, 5) } fn q(y) { Box(4, y) } fn main() { let a = p(Tx(1)); let c = q(Tx(2)); println(c.v); 0 }
closure_passed_one_path|101 1 101 0|fn ap(k, c) { if c > 0 { k(); 0 } else { 0 }; 0 } fn main() { let i = 0; while i < 2 { let v = Tx(1); let g = || { commit(v); 0 }; ap(g, i); i = i + 1; }; 0 }
closure_passed_dropped|101 1 101 0|fn ap(k, c) { if c > 0 { k(); 0 } else { drop(k); 0 }; 0 } fn main() { let i = 0; while i < 2 { let v = Tx(1); let g = || { commit(v); 0 }; ap(g, i); i = i + 1; }; 0 }
closure_returned|101 1 101 0|fn mk() { let v = Tx(1); let g = || { commit(v); 0 }; g } fn main() { let i = 0; while i < 2 { let h = mk(); if i > 0 { h(); 0 } else { 0 }; i = i + 1; }; 0 }
closure_passed_same_name|101 50 150 1 101 50 150 0|fn ap(k, v, c) { if c > 0 { k(); 0 } else { drop(k); 0 }; println(v.id); 0 } fn main() { let i = 0; while i < 2 { let v = Tx(1); let g = || { commit(v); 0 }; let z = Tx(50); ap(g, z, i); i = i + 1; }; 0 }
closure_returned_same_name|101 70 170 1 101 71 171 0|fn mk() { let v = Tx(1); let g = || { commit(v); 0 }; g } fn main() { let i = 0; while i < 2 { let h = mk(); let v = Tx(70 + i); if i > 0 { h(); 0 } else { drop(h); 0 }; println(v.id); i = i + 1; }; 0 }
closure_reads_none|0|fn ap(k, c) { if c > 0 { k(); 0 } else { drop(k); 0 }; 0 } fn main() { let i = 0; while i < 2 { let o = None; let g = || { match o { None => 0, Some(t) => { commit(t); 0 } } }; ap(g, i); i = i + 1; }; 0 }
closure_reads_none_beside|100 1 101 0|fn ap(k, c) { if c > 0 { k(); 0 } else { drop(k); 0 }; 0 } fn main() { let i = 0; while i < 2 { let o = None; let g = || { match o { None => 0, Some(t) => { commit(t); 0 } } }; ap(g, i); let p = Some(Tx(i)); let h = || { match p { None => 0, Some(t) => { commit(t); 0 } } }; ap(h, i); i = i + 1; }; 0 }
closure_reads_none_keeps|100 1 101 0|fn ap(k, c) { if c > 0 { k(); 0 } else { drop(k); 0 }; 0 } fn main() { let i = 0; while i < 2 { let v = Tx(i); let o = None; let g = || { match o { None => 0, Some(t) => { commit(t); 0 } }; commit(v); 0 }; ap(g, i); i = i + 1; }; 0 }
closure_reads_none_one_path|100 1 101 0|fn main() { let i = 0; while i < 2 { let v = Tx(i); let o = None; let g = || { match o { None => 0, Some(t) => { commit(t); 0 } }; commit(v); 0 }; if i > 0 { g(); 0 } else { 0 }; i = i + 1; }; 0 }
closure_reads_none_reused|0|fn ap(k, c) { if c > 0 { k(); 0 } else { drop(k); 0 }; 0 } fn main() { let i = 0; while i < 2 { let o = None; let g = || { match o { None => 0, Some(t) => { commit(t); 0 } } }; ap(g, i); ap(g, i); g(); i = i + 1; }; 0 }
closure_reads_none_returned|0|fn mk() { let o = None; let g = || { match o { None => 0, Some(t) => { commit(t); 0 } } }; g } fn main() { let i = 0; while i < 2 { let h = mk(); h(); h(); i = i + 1; }; 0 }
unreached_nested_if|11 111 101 12 112 102 3 103 13 113 4 104 14 114 0|fn all(l) { match l { Nil => 0, Cons(a, s) => { commit(a); all(s) } } } fn f(b, c) { let l = Cons(Tx(b + 10), Nil); let o = Some(Tx(b)); if c > 0 { match o { Some(x) => { commit(x); 0 }, None => 0 }; 0 } else { if c > 0 { println(9); 0 } else { 0 }; 0 }; all(l); 0 } fn main() { f(1, 0); f(2, 0); f(3, 1); f(4, 1); 0 }
unreached_loop|11 111 101 12 112 102 3 103 13 113 4 104 14 114 0|fn all(l) { match l { Nil => 0, Cons(a, s) => { commit(a); all(s) } } } fn f(b, c) { let l = Cons(Tx(b + 10), Nil); let o = Some(Tx(b)); if c > 0 { match o { Some(x) => { commit(x); 0 }, None => 0 }; 0 } else { let i = c; while i > 0 { println(i); i = i - 1; }; 0 }; all(l); 0 } fn main() { f(1, 0); f(2, 0); f(3, 1); f(4, 1); 0 }
borrow_unused|3 101 0|fn main() { let v = Tx(1); let r = &v; println(3); 0 }
borrow_unused_mut|3 101 0|fn main() { let v = Tx(1); let r = &mut v; println(3); 0 }
borrow_unused_number|3 0|fn main() { let v = 1; let r = &v; println(3); 0 }
borrow_unused_param|3 101 0|fn f(v) { let r = &v; println(3); 0 } fn main() { f(Tx(1)); 0 }
borrow_unreached|101 0|fn f(c) { let v = Tx(1); let r = &v; if c > 0 { println(r.id); 0 } else { 0 }; 0 } fn main() { f(0); 0 }
borrow_in_closure|1 101 0|fn main() { let v = Tx(1); let r = &v; let g = || { println(r.id); 0 }; g(); 0 }
borrow_of_closure|1 101 0|fn main() { let v = Tx(1); let g = || { commit(v); 0 }; let r = &g; g(); 0 }
closure_renamed_plain|1 0|fn main() { let i = 0; while i < 2 { let v = Box(i, 4); let g = || { println(v.v); drop(v); 0 }; let h = g; if i > 0 { h(); 0 } else { 0 }; i = i + 1; }; 0 }
closure_renamed_twice|1 0|fn main() { let i = 0; while i < 2 { let v = Box(i, 4); let g = || { println(v.v); drop(v); 0 }; let h = g; let k = h; if i > 0 { k(); 0 } else { 0 }; i = i + 1; }; 0 }
closure_renamed_borrows|48 1 0|fn main() { let i = 0; while i < 2 { let v = Box(i, 4); let z = Box(48, 1); let g = || { println(z.v); println(v.v); drop(v); 0 }; let h = g; if i > 0 { h(); 0 } else { 0 }; i = i + 1; }; 0 }
closure_both_one_path|100 150 50 1 101 150 0|fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = Tx(50); let g = || { println(z.id); commit(v); 0 }; if i > 0 { g(); 0 } else { 0 }; i = i + 1; }; 0 }
closure_both_string|100 s 1 101 0|fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = "s"; let g = || { println(z); commit(v); 0 }; if i > 0 { g(); 0 } else { 0 }; i = i + 1; }; 0 }
closure_both_uncalled|100 150 101 150 0|fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = Tx(50); let g = || { println(z.id); commit(v); 0 }; if i > 5 { g(); 0 } else { 0 }; i = i + 1; }; 0 }
closure_both_early|50 0 100 150 50 101 150 0|fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = Tx(50); let g = || { println(z.id); commit(v); 0 }; if i > 0 { println(z.id); 0 } else { g(); 0 }; i = i + 1; }; 0 }
closure_both_alias|100 150 50 1 101 150 0|fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = Tx(50); let g = || { println(z.id); commit(v); 0 }; let h = g; if i > 0 { h(); 0 } else { 0 }; i = i + 1; }; 0 }
closure_both_alias_called|50 0 100 150 50 1 101 150 0|fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = Tx(50); let g = || { println(z.id); commit(v); 0 }; let h = g; h(); i = i + 1; }; 0 }
closure_both_alias_one_path|100 150 50 1 101 150 0|fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = Tx(50); let g = || { println(z.id); commit(v); 0 }; if i > 0 { let h = g; h(); 0 } else { 0 }; i = i + 1; }; 0 }
closure_both_unused_param|100 150 50 1 101 150 0|fn ig(k) { 0 } fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = Tx(50); let g = || { println(z.id); commit(v); 0 }; ig(g); if i > 0 { g(); 0 } else { 0 }; i = i + 1; }; 0 }
closure_both_dropped|100 150 50 1 101 150 0|fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = Tx(50); let g = || { println(z.id); commit(v); 0 }; if i > 0 { g(); 0 } else { drop(g); 0 }; i = i + 1; }; 0 }
OWN
# A closure that keeps one value and borrows another (MU-30).
while IFS='|' read -r name want prog; do
  expect_error "s22_closure_both_${name}_bad" "$(printf '#lang own\ntype Tx = Tx(id);\ndrop Tx(id) { println(100 + id) }\nfn commit(t) { println(t.id); drop(t); }\n%s\n' "$prog")" "$want"
done <<'OWN'
alias_used|'g' was moved into 'h'|fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = Tx(50); let g = || { println(z.id); commit(v); 0 }; let h = g; h(); g(); i = i + 1; }; 0 }
borrow_called|this call uses 'r' up, and it is a borrow of a closure: call the closure itself|fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = Tx(50); let g = || { println(z.id); commit(v); 0 }; let q = &g; let r = q; r(); i = i + 1; }; 0 }
assigned|can't move 'g' into 'h' here: it is a closure that borrows a value and keeps another (rule 3); only 'let h = g' can move it|fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = Tx(50); let g = || { println(z.id); commit(v); 0 }; let h = || 0; h = g; h(); i = i + 1; }; 0 }
alias_borrows|can't move 'z' while 'h' borrows it (rule 4)|fn main() { let i = 0; while i < 2 { let v = Tx(i); let z = Tx(50); let g = || { println(z.id); commit(v); 0 }; let h = g; commit(z); h(); i = i + 1; }; 0 }
OWN
# And rule 13 on what holds a must-use value beside what doesn't (`must T`
# asks `analysis_separate_contents`): accepted, with the output.
while IFS='|' read -r name want prog; do
  must22 "$prog" > "$STG/own22_ok_$name.own"
  got="$("$LANGWB" "$STG/own22_ok_$name.own" 2>&1 | grep -v "nothing calls it" | tr '\n' ' ')" || true
  if [[ "$got" == "$want " ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s22_must_apart_$name]: expected '$want', got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done <<'OWN'
unreached_value|1 7 1 2 2 9 1 7 1 2 2 0|fn all(l) { match l { Nil => 0, Cons(a, s) => { commit(a); all(s) } } } fn f(d) { let v = Tx(1); let u = Cons(Tx(7), Nil); let g = || { println(v.id); all(u); 0 }; g(); let i = 0; while i < 2 { commit(v); v = Tx(2); i = i + 1; }; let w = if d > 0 { v } else { commit(v); Tx(9) }; commit(w); 0 } fn main() { f(0); f(1); 0 }
beside_plain|2 0|fn main() { let a = Some(Box(3, 4)); let b = Some(Tx(2)); match b { Some(p) => { commit(p); 0 }, None => 0 }; 0 }
two_depths|1 2 0|fn main() { let a = Some(Box(3, Tx(1))); let b = Some(Some(Tx(2))); match a { Some(x) => { match x { Box(p, q) => { commit(q); 0 } }; 0 }, None => 0 }; match b { Some(x) => { match x { Some(p) => { commit(p); 0 }, None => 0 }; 0 }, None => 0 }; 0 }
OWN
# (A branch that is only the value, where nothing reaches it, is no path that
# forgets it, MU-38: `unreached_value` above; this one is.)
expect_error s22_must_unreached_value_bad "$(must22 'fn all(l) { match l { Nil => 0, Cons(a, s) => { commit(a); all(s) } } } fn f(d) { let v = Tx(1); let u = Cons(Tx(7), Nil); let g = || { println(v.id); all(u); 0 }; g(); let i = 0; while i < 2 { commit(v); v = Tx(2); i = i + 1; }; if d > 0 { v } else { commit(v); 4 }; 0 } fn main() { f(0); f(1); 0 }')" \
  "'v' may not be finished"
expect_error s22_must_apart_bad "$(must22 'fn main() { let a = Some(Box(3, 4)); let b = Some(Tx(2)); 0 }')" \
  "must go to commit or rollback (rule 13)"
# Closures of plain values: each is freed, with what it keeps, called or not
# (MU-35), and holds its own count of a value rule 8 shares, which may be
# dropped before it (MU-36). Freed memory is overwritten.
while IFS='|' read -r name want prog; do
  printf '#lang own\ntype Bx = Bx(id);\ntype H = H(f);\ntype F = F(n);\ndrop F(n) { println(100 + n) }\n%s\n' "${prog//@/|}" > "$STG/own22_c_$name.own"
  "$LANGWB" build "$STG/own22_c_$name.own" -o "$STG/own22_c_$name" >/dev/null 2>&1 || true
  got="$(LANGWB_FREE_SCRIBBLE=1 "$STG/own22_c_$name" 2>/dev/null | tr '\n' ' ')" || true
  left="$(LANGWB_ALLOC_STATS=1 "$STG/own22_c_$name" 2>&1 >/dev/null | grep -E '^alloc (record|partial|error) ' | grep -v 'not_freed=0$' | tr '\n' ' ')" || true
  oracle="$(OWN_ORACLE=1 "$LANGWB" "$STG/own22_c_$name.own" 2>/dev/null | tr '\n' ' ')" || true
  if [[ "$got" == "$want " && "$oracle" == "$want " && -z "$left" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s22_closure_plain_$name]: expected '$want', got '$got', oracle '$oracle', left '$left'" >&2; FAIL=$((FAIL + 1)); fi
done <<'OWN'
one_path|1 0|fn main() { let i = 0; while i < 2 { let v = Bx(i); let g = @@ { println(v.id); drop(v); 0 }; if i > 0 { g(); 0 } else { 0 }; i = i + 1; }; 0 }
renamed|1 0|fn main() { let i = 0; while i < 2 { let v = Bx(i); let g = @@ { println(v.id); drop(v); 0 }; let h = g; if i > 0 { h(); 0 } else { 0 }; i = i + 1; }; 0 }
passed|1 0|fn ap(k, c) { if c > 0 { k(); 0 } else { drop(k); 0 }; 0 } fn main() { let i = 0; while i < 2 { let v = Bx(i); let g = @@ { println(v.id); drop(v); 0 }; ap(g, i); i = i + 1; }; 0 }
returned|1 0|fn mk(i) { let v = Bx(i); let g = @@ { println(v.id); drop(v); 0 }; g } fn main() { let i = 0; while i < 2 { let h = mk(i); let k = h; if i > 0 { k(); 0 } else { 0 }; i = i + 1; }; 0 }
two|8 0|fn main() { let i = 0; while i < 2 { let v = Bx(i); let g = if i > 5 { @@ { drop(v); 0 } } else { @@ { println(8); drop(v); 0 } }; if i > 0 { g(); 0 } else { 0 }; i = i + 1; }; 0 }
shared|0 1 1 0|fn main() { let i = 0; while i < 2 { let v = Bx(i); let g = @@ { println(v.id); drop(v); 0 }; if i > 0 { g(); 0 } else { 0 }; println(v.id); i = i + 1; }; 0 }
uncalled_dropped|1 2 0|fn ap(k, c) { if c > 0 { k(); 0 } else { drop(k); 0 } } fn f(b, c) { let v = Bx(b); let w = Bx(b + 1); let g = @@ { println(v.id); drop(v); 0 }; let h = @@ { g(); println(w.id); drop(w); 0 }; ap(h, c); 0 } fn main() { f(0, 0); f(1, 1); 0 }
outlives|7 7 9 0|fn mk(i) { let v = Bx(i); let g = @@ { println(v.id); drop(v); 0 }; println(v.id); g } fn main() { let h = mk(7); let w = Bx(9); h(); println(w.id); 0 }
outlives_kept|7 16 0|fn mk(i) { let v = Bx(i); let g = @@ H(v); println(v.id); g } fn main() { let h = mk(7); let w = Bx(9); let q = h(); println(q.f.id + w.id); 0 }
outlives_tail|0 0 50 2 1 50 0|fn mk(c) { let v = Bx(c); let a = H(v); println(a.f.id + v.id); @@ { println(v.id); drop(v); 0 } } fn main() { let i = 0; while i < 2 { let h = mk(i); h(); println(50); i = i + 1; }; 0 }
outlives_two|0 8 50 1 1 50 0|fn mk(c) { let v = Bx(c); let g = if c > 0 { @@ { println(v.id); drop(v); 0 } } else { @@ { println(8); drop(v); 0 } }; println(v.id); g } fn main() { let i = 0; while i < 2 { let h = mk(i); h(); println(50); i = i + 1; }; 0 }
outlives_maybe|7 8 8 0|fn mk(i) { let v = Bx(i); let g = @@ { println(v.id); drop(v); 0 }; println(v.id); g } fn main() { let i = 0; while i < 2 { let h = mk(7 + i); if i > 0 { h(); 0 } else { 0 }; i = i + 1; }; 0 }
outlives_beside_drop|0 100 1 1 101 0|fn mk(c) { let v = Bx(c); let f = F(c); let g = @@ { println(v.id); drop(v); drop(f); 0 }; println(v.id); g } fn main() { let i = 0; while i < 2 { let h = mk(i); if i > 0 { h(); 0 } else { 0 }; i = i + 1; }; 0 }
outlives_nested|0 1 5 1 0|fn mk(c) { let v = Bx(c); let g = @@ { println(v.id); drop(v); 0 }; let h = @@ { println(5); g(); 0 }; println(v.id); h } fn main() { let i = 0; while i < 2 { let h = mk(i); if i > 0 { h(); 0 } else { 0 }; i = i + 1; }; 0 }
OWN
expect_error s22_closure_field_moved_bad "$(printf '#lang own\ntype Bx = Bx(id);\ntype H = H(f);\nfn main() { let v = Bx(1); let g = || { drop(v); 0 }; let c = H(g); let f = c.f; f(); 0 }\n')" "'c.f' is moved out and never put back"
got="$(python3 -I tests/own_share_random.py --langwb "$LANGWB" --seed 1 --programs 16 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s22_share_random]: $got" >&2; FAIL=$((FAIL + 1)); }
# A closure nothing calls, passed around (MU-37).
expect_eval "s22_closure_uncalled" 'let ap = fn(k, c) => if c > 0 then k(0) else 0 in let f = fn(i) => let v = i + 6 in let g = fn(z) => i + 15 in let h = fn(z) => { g; v } in ap(h, i) in { f(0); f(1) }' "7"
expect_eval "s22_lambda_hook" 'hook analysis_lambda => syntax_template("expr", "let f = $1 in fn(x) => f(x) + 100", syntax_form());
let f = fn(x) => x + 1 in f(2)' "103"
# A few random programs (with more: `tests/own_must_random.py --programs 400
# --seed N`), and that the tester sees a rule 13 that misses values.
got="$(python3 -I tests/own_must_random.py --langwb "$LANGWB" --seed 1 --programs 16 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s22_m3_random]: $got" >&2; FAIL=$((FAIL + 1)); }
sed 's/^for_syntax own_must_n => fn(t) => .*/for_syntax own_must_n => fn(t) => 0;/' \
  examples/langs/own.lang > "$STG/own_no_rule13.lang"
got="$(python3 -I tests/own_must_random.py --langwb "$LANGWB" --seed 1 --programs 10 --jobs "$TEST_JOBS" --only forgotten --lang "$STG/own_no_rule13.lang" 2>&1)" || true
if [[ "$got" == *"missed: "* && "$got" != *"broken"* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s22_m3_random_misses]: $got" >&2; FAIL=$((FAIL + 1)); fi

# ---------------------------------------------------------------------------
# Step 23 M1 (docs/STEP23_PATTERNS.md): patterns that were accepted and meant
# something else, and the head of an empty list.
S23='type L = Cons(h, t) | Nil; type O = Some(v) | None; '
expect_eval "s23_false" 'match false { true => 1, false => 0 }' "0"
expect_eval "s23_bool_arms" 'let f = fn(b) => match b { false => 3, true => 4 } in f(1 == 1) * 10 + f(1 == 2)' "43"
expect_eval "s23_bool_default" 'match 1 == 2 { true => 1, _ => 7 }' "7"
expect_eval "s23_wildcards_repeat" "$S23 match Cons(1, Nil) { Cons(_, _) => 7, _ => 0 }" "7"
expect_error "s23_bool_on_number" 'match 1 { true => 1, _ => 2 }' "invalid operand in 'match': bool"
expect_error "s23_named_twice" "$S23 match Cons(1, Nil) { Cons(a, a) => a, _ => 0 }" "1:82: error: 'a' is named twice in one pattern"
expect_error "s23_named_twice_list" 'match [1, 2] { [h | h] => 1, _ => 0 }' "'h' is named twice in one pattern"
expect_error "s23_named_twice_record" 'match {a: 1, b: 2} { {a, b: a} => a }' "'a' is named twice in one pattern"
for fn in head head_str head_bool head_list tail; do
  expect_error "s23_empty_$fn" "$fn([])" "langwb: $fn of an empty list"
done
expect_eval "s23_guarded_head" 'let f = fn(l) => if is_nil(l) == 1 then 5 else head(l) in f([]) * 10 + f([3])' "53"
expect_eval "s23_head_tag_asks" 'head_tag([])' "-1"
# In a macro or a check, it is an error where that is used, and the compiler
# goes on (the REPL too).
S23E="error: compile-time code failed here:"
expect_error "s23_macro_head" 'macro m => syntax_int64(head([])); let x = 1 in x + m(1)' "1:52: $S23E head of an empty list"
expect_error "s23_macro_match" 'for_syntax h => fn(x) => match x { 1 => 2 }; macro m => syntax_int64(h(5)); m(1)' "1:76: $S23E no pattern matched the value"
expect_error "s23_check_tail" 'check call f => tail([]); def f = fn(x) => x; f(3)' "1:46: $S23E tail of an empty list"
got="$(printf 'macro m => syntax_int64(head([]));\nm(1)\n1 + 2\n' | "$LANGWB" --repl 2>&1)" || true
if [[ "$got" == *"<input>:1:0: $S23E head of an empty list"* && "$got" == *"=> 3"* ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s23_repl_after_failure]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
mkdir -p "$STG/s23"
printf 'macro m => syntax_int64(head([]));\nlet x = 1 in\n  x + m(1)\n' > "$STG/s23/lsp_head.ml"
lsp_expect "s23_lsp_macro_head" "$STG/s23/lsp_head.ml" '[]' \
  "DIAG 2:6 compile-time code failed here: head of an empty list"
# The same in MLite and Own: `name|output or error|program`.
while IFS='|' read -r name want prog; do
  printf '%s\n' "#lang ${name%%_*}" "${prog//@/|}" > "$STG/s23/$name.txt"
  got="$("$LANGWB" "$STG/s23/$name.txt" 2>&1 | tr '\n' ' ')" || true
  if [[ "$got" == "$want "* || ( "$want" == *error* && "$got" == *"$want"* && "$got" != *"' failed"* ) ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s23_$name]: expected '$want', got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done <<'LANGS'
mlite_false|0|case false of true => 1 @ false => 0 end
mlite_named_twice|2:39: error: 'x' is named twice in one pattern|type P = P(a, b); case P(1, 2) of P(x, x) => 1 end
own_bools|0 1 0|fn f(b) { match b { true => 1, false => 0 } } fn main() { println(f(false)); println(f(true)); 0 }
own_bool_inside|7 0|type P = P(a, b); fn main() { match P(true, 7) { P(false, _) => println(1), P(true, x) => println(x) }; 0 }
own_drop_bool|2:25: error: 'true' can't name a field of the dropped value|type P = P(a, b); drop P(true, x) { println(x); } fn main() { let p = P(1, 2); 0 }
own_named_twice|2:51: error: 'x' is named twice in one pattern|type P = P(a, b); fn main() { match P(1, 2) { P(x, x) => println(x) }; 0 }
own_drop_named_twice|2:28: error: 'x' is named twice in one pattern|type P = P(a, b); drop P(x, x) { println(x); } fn main() { let p = P(1, 2); 0 }
LANGS

# M2 and M3: patterns inside patterns, negative numbers and strings, one
# table for minilang, MLite and Own: `name|output or error|matched value|arms`, the arms
# separated by `;`. `L`, `O` and `E` are the types below.
S23T='type L = Cons(h, t) | Nil; type O = Some(v) | None; type E = Num(n) | Add(a, b) | Neg(e);'
while IFS='|' read -r name want value arms; do
  printf '%s\nlet f = fn(v) => match v { %s } in f(%s)\n' "$S23T" "${arms//;/,}" "$value" > "$STG/s23/both_$name.ml"
  printf '#lang mlite\n%s fun f(v) = case v of %s end;\nf(%s)\n' "$S23T" "${arms//;/ |}" "$value" > "$STG/s23/both_$name.mlite"
  printf '#lang own\n%s fn f(v) { match v { %s } }\nfn main() { f(%s) }\n' "$S23T" "${arms//;/,}" "$value" > "$STG/s23/both_$name.own"
  for ext in ml mlite own; do
    got="$("$LANGWB" "$STG/s23/both_$name.$ext" 2>&1 | tr '\n' ' ')" || true
    if [[ "$got" == "$want " || ( "$want" == *error* && "$got" == *"${want#error}"* && "$got" == *error* ) ]]; then PASS=$((PASS + 1)); else
      echo "FAIL [s23_both_$name.$ext]: expected '$want', got '$got'" >&2; FAIL=$((FAIL + 1)); fi
  done
done <<'BOTH'
nullary_inside|2|Some(Some(1))|Some(None) => 1; _ => 2
second_arm|1|Some(Some(1))|Some(None) => 7; Some(Some(x)) => x; _ => 2
later_field|0|Cons(1, Cons(2, Nil))|Cons(h, Nil) => h; _ => 0
two_fields|7|Add(Num(3), Num(4))|Add(Num(x), Num(y)) => x + y; Add(Neg(Num(x)), _) => x; _ => 2
three_deep|1|Add(Neg(Num(1)), Num(5))|Add(Num(x), Num(y)) => x + y; Add(Neg(Num(x)), _) => x; _ => 2
wrong_ctor|2|Num(9)|Add(Num(x), Num(y)) => x + y; Add(Neg(Num(x)), _) => x; _ => 2
number_inside|40|Add(Num(4), Num(0))|Add(Num(0), a) => 1; Add(Num(x), Num(0)) => x * 10; _ => 2
negative|3|0 - 5|-4 => 1; 5 => 2; -5 => 3; _ => 4
negative_inside|9|Some(0 - 1)|Some(1) => 1; Some(-1) => 9; _ => 0
string|2|"b"|"a" => 1; "b" => 2; _ => 3
string_escape|5|"a\"b"|"a\"b" => 5; _ => 3
string_inside|2|Some("b")|Some("a") => 1; Some("b") => 2; _ => 3
bool_inside|6|Some(true)|Some(false) => 1; Some(true) => 6
none_left|error: the program exited with status 1|Some(None)|Some(Some(x)) => x
unknown_inside|error: unknown constructor 'Zed' in pattern|Some(None)|Some(Zed) => 1; _ => 0
named_twice_deep|error: 'a' is named twice in one pattern|Add(Num(1), Num(2))|Add(Num(a), Num(a)) => a; _ => 0
fields_inside|error: pattern 'Some("q", Num(x))' has 2 field(s); constructor 'Some' has 1|Some(Some(1))|Some(Some("q", Num(x))) => 1; _ => 0
number_for_string|error: invalid operand|"a"|1 => 5; _ => 6
number_for_ctor|error: value matched by|Some(5)|Some(None) => 1; _ => 0
BOTH
# minilang's lists and records.
expect_eval "s23_list_two_heads" 'let f = fn(l) => match l { [a, b | t] => a + b, [a] => a, _ => 0 } in f([1, 2, 9]) * 100 + f([2]) * 10 + f([])' "320"
expect_eval "s23_list_exact" 'let f = fn(l) => match l { [a, b] => 2, _ => 0 } in f([1]) * 100 + f([1, 2]) * 10 + f([1, 2, 3])' "20"
expect_eval "s23_list_elem_types" 'let f = fn(l) => match l { ["x" | _] => 3, [1 | _] => 1, [true] => 2, _ => 0 } in f(["x"]) * 1000 + f([1, 2]) * 100 + f([true]) * 10 + f([false])' "3120"
expect_eval "s23_list_of_lists" 'match [[1, 2], [3]] { [[a, b], [c]] => a + b + c, _ => 0 }' "6"
expect_eval "s23_record_inside" 'match {x: {y: 5}, z: "q"} { {x: {y: b}, z: "p"} => 0, {x: {y: b}, z: "q"} => b }' "5"
expect_error "s23_list_ctor" "$S23 match [1] { [Some(x) | t] => 1, _ => 0 }" "a list's element can't be taken apart by 'Some(x)'"
expect_error "s23_float" 'match 2.5 { 2.5 => 1, _ => 0 }' "1:12: error: a float can't be a pattern"
expect_stdout "s23_simplify" "$(cat examples/minilang/simplify.ml)" $'Var("x")\nMul(Num(5), Var("y"))\nNum(0)'

# M3: Own. `rebalance.own` moves parts out of two levels (and is in the lists
# of programs that free everything, above).
expect_file "s23_rebalance" examples/own/rebalance.own
expect_file_error "s23_rebalance_bad_gone" examples/own/rebalance_bad.own "15:17: error: 't' was moved into a match at 14:8"
expect_file_error "s23_rebalance_bad_borrow" examples/own/rebalance_bad.own "17:57: error: needs an owned value, not a borrow"
# Rule 13 (a must-use value) inside a pattern: `name|output or error|arms`.
while IFS='|' read -r name want arms; do
  printf '%s\n' '#lang own' 'type O = None | Some(v); type P = P(a, b); type T = Tx(n); must Tx by commit, rollback;' \
    'fn commit(t) { println(t.n); drop(t); 0 }' 'fn rollback(t) { println(0 - t.n); drop(t); 0 }' \
    "fn f(m) { match m { $arms } }" 'fn main() { f(Some(P(Tx(5), 1))); f(Some(P(Tx(6), 2))); f(None); 0 }' > "$STG/s23/must_$name.own"
  got="$("$LANGWB" "$STG/s23/must_$name.own" 2>&1 | tr '\n' ' ')" || true
  if [[ "$got" == "$want " || ( "$want" == *error* && "$got" == *"$want"* ) ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s23_must_$name]: expected '$want', got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done <<'MUST'
finished|5 -6 0|Some(P(t, 1)) => commit(t), Some(P(t, _)) => rollback(t), None => 0
wildcard|5:10: error: a part this match doesn't take may be a Tx|Some(P(t, 1)) => commit(t), Some(P(_, k)) => k, None => 0
default|5:10: error: a part this match doesn't take may be a Tx|Some(P(t, 1)) => commit(t), _ => 0
unused|error: 't' may not be finished: a Tx must go to commit or rollback (rule 13)|Some(P(t, 1)) => commit(t), Some(P(t, k)) => k, None => 0
apart|error: this value may be dropped with a Tx in it|Some(P(Tx(k), n)) => k + n, None => 0
MUST
# PM-1, PM-7: a match frees its value's shell when another arm names the
# whole value, and a field that is a number in one value and a record in
# another is freed. PM-8: a match inside an arm isn't the outer match's (its
# `drop` didn't run). `name|output|program`.
while IFS='|' read -r name want prog; do
  printf '%s\n' '#lang ownnc' "${prog//@/|}" > "$STG/s23/leak_$name.own"
  bin="$AOT_TMP_DIR/s23_leak_$name"
  LANGWB_LANG_PATH="$STG" "$LANGWB" build "$STG/s23/leak_$name.own" -o "$bin" >/dev/null 2>&1 || true
  got="$(LANGWB_FREE_SCRIBBLE=1 "$bin" 2>&1 | tr '\n' ' ')" || true
  left="$(LANGWB_ALLOC_STATS=1 "$bin" 2>&1 >/dev/null | grep '^alloc record ')" || true
  if [[ "$got" == "$want " && "$left" == *"not_freed=0" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s23_leak_$name]: got '$got' '$left'" >&2; FAIL=$((FAIL + 1)); fi
done <<'LEAK'
whole_dropped|0|type E = Num(n) @ Add(l, r) @ Leaf; fn f(v) { match v { Add(a, b) => { drop(a); 0 }, w => { drop(w); 0 } } } fn main() { f(Num(1)); f(Leaf); f(Add(Num(1), Leaf)); 0 }
whole_kept|-4 0|type E = Num(n) @ Add(l, r) @ Item(k); drop Item(k) { println(0 - k); } fn f(v) { match v { Add(a, b) => a, w => w } } fn main() { drop(f(Num(1))); drop(f(Add(Num(1), Item(4)))); 0 }
inner_match|4 -5 -4 0|type E = Num(n) @ Flag(b) @ Hold(i, x) @ Neg(e); type I = Item(k); drop Item(k) { println(0 - k); } fn f(v) { match v { Hold(p, q) => match p { Item(x) => match q { Hold(_, r) => match r { Flag(y) => { println(x); 0 } } } }, Neg(z) => { drop(z); 0 } } } fn main() { f(Neg(Num(1))); f(Hold(Item(4), Hold(Item(5), Flag(false)))); 0 }
mixed_field|7 5 0|type O = None @ Some(v); fn f(m) { match m { Some(k) => match k { Some(x) => x, None => 1 }, None => 2 } } fn main() { println(f(Some(Some(7)))); println(f(Some(Some(5)))); 0 }
mixed_drop|0|type O = None @ Some(v); fn f(m) { drop(m); 0 } fn main() { f(Some(1)); f(Some(Some(2))); f(Some("a")); f(None); 0 }
mixed_shared|0|type O = None @ Some(v); fn f(m) { match m { Some(x) => { let a = x; let b = x; 0 }, None => 0 } } fn main() { f(Some(4)); f(Some(Some(2))); 0 }
LEAK
# PM-9: IFA stopping at its pass limit right after a split. The answer can't
# depend on the limit (100, unless set).
cat > "$STG/s23/size.ml" <<'ML'
type E = Num(n) | Flag(b) | Neg(e) | Hold(i, x) | Add(l, r);
def size = fn(q) => match q { Num(n) => 1, Flag(b) => 1, Neg(e) => 1 + size(e), Hold(i, x) => 2 + size(x), Add(l, r) => 1 + size(l) + size(r) };
def g = fn(v) => size(v);
{ println(size(Neg(Add(Flag(true), Neg(Flag(true)))))); println(g(Flag(true))); println(g(Add(Hold(7, Num(2)), Flag(true)))) }
ML
for n in "" 4 5 6 7 8 9 10 98 99 101; do
  got="$(IFA_PASS_LIMIT="${n:-100}" "$LANGWB" "$STG/s23/size.ml" 2>&1 | tr '\n' ' ')" || true
  if [[ "$got" == "5 1 5 0 " ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s23_pass_limit_${n:-default}]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done
# PM-11: its last pass moved a call to a copy that hadn't seen it (a crash).
cat > "$STG/s23/size2.ml" <<'ML'
type E = Num(n) | Add(l, r) | Hold(i, x) | Leaf | Items(l);
def size = fn(e) => match e { Num(_) => 1, Add(a, b) => 1 + size(a) + size(b), Hold(i, a) => 2 + size(a), Leaf => 1, Items(_) => 1 };
def f = fn(v) => size(v);
{ println(size(Num(1))); println(f(Items(1))); println(f(Hold(1, Add(Leaf, Leaf)))) }
ML
expect_stdout "s23_last_pass_route" "$(cat "$STG/s23/size2.ml")" $'1\n1\n5\n0'
# Random patterns in the three languages (with more: `tests/pattern_random.py
# --programs 200 --seed N --leaks`).
got="$(python3 -I tests/pattern_random.py --langwb "$LANGWB" --seed 1 --programs 12 --jobs "$TEST_JOBS" --leaks 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s23_random]: $got" >&2; FAIL=$((FAIL + 1)); }

# Step 24 (docs/STEP24_FAILURE.md §9): code given a string in one call and a
# number or a record in another (FV-3, FV-4); a shared value moved on one path
# (FV-5), and a value moved twice on some paths and not on others (FV-6).
# Freed memory is overwritten, and every record and string is freed.
OWN24_TYPES='type B = B(k);
type F = F(k);
drop F(k) { println(100 + k) }
type Res = Ok(v) @ Failed;
type List = Nil @ Cons(head, tail);
fn st(k) { str_concat("s", int_to_str(k)) }
fn peek(x) { 0 }'
# <file> <output>: what is wrong with it, by an interpreter of Own that shares nothing with
# the compiler (tests/own_model.py); nothing if it is right. What a test expects is checked
# so too: one that took down a wrong answer would pass for ever.
_own24_wrong() { python3 -B -I tests/own_model.py "$1" "$2" 2>&1; }
printf '#lang own\nfn main() { println(1 + 2); 0 }\n' > "$STG/own24_wrong.own"
if [[ -z "$(_own24_wrong "$STG/own24_wrong.own" '3 0')" && -n "$(_own24_wrong "$STG/own24_wrong.own" '4 0')" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s24_own_model]: it doesn't tell a wrong answer from a right one" >&2; FAIL=$((FAIL + 1)); fi
# <name> <expected> <program, @ for |>: built and run, the same under the
# oracle, with every record and string freed.
_own24_freed() {
  local f="$STG/own24_$1" got left oracle wrong
  printf '#lang own\n%s\n' "$3" | tr '@' '|' > "$f.own"
  "$LANGWB" build "$f.own" -o "$f" >/dev/null 2>&1 || true
  got="$(LANGWB_FREE_SCRIBBLE=1 "$f" 2>/dev/null | tr '\0\n' '? ')" || true
  left="$(LANGWB_ALLOC_STATS=1 "$f" 2>&1 >/dev/null | grep -aE '^alloc (record|string|partial|error) ' | grep -v 'not_freed=0$' | tr '\n' ' ')" || true
  oracle="$(OWN_ORACLE=1 "$LANGWB" "$f.own" 2>/dev/null | tr '\0\n' '? ')" || true
  wrong="$(_own24_wrong "$f.own" "$2")" || true
  if [[ -z "$wrong" && "$got" == "$2 " && "$oracle" == "$2 " && -z "$left" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s24_$1]: expected '$2', got '$got', oracle '$oracle', left '$left'; $wrong" >&2; FAIL=$((FAIL + 1)); fi
}
own24_freed() { run_test_async _own24_freed "$@"; }
while IFS='|' read -r name want prog; do own24_freed "mixed_$name" "$want" "$OWN24_TYPES"$'\n'"$prog"; done <<'OWN'
same|s9 s1 2 103 0|fn f(x) { x } fn main() { let a = f(st(1)); println(st(9)); println(a); println(f(2)); let b = f(F(3)); 0 }
ok|s9 s1 2 s1 3 103 0|fn f(x) { Ok(x) } fn main() { let s = st(1); let a = f(s); let b = f(2); let c = f(F(3)); println(st(9)); println(a.v); println(b.v); println(s); println(c.v.k); 0 }
dropped|s0 s1 0|fn f(x) { drop(x); 0 } fn main() { let a = st(1); f(a); println(st(0)); println(a); f(B(2)); 0 }
passed_on|s9 s1 2 3 102 0|fn h(x) { Ok(x) } fn g(x) { h(x) } fn f(x) { g(x) } fn a(k) { let s = st(k); f(s) } fn main() { let r = a(1); let q = f(F(2)); let n = f(3); println(st(9)); println(r.v); println(q.v.k); println(n.v); 0 }
recursive|s1 2 s9 s1 0|fn rep(x, n) { if n == 0 { x } else { rep(x, n - 1) } } fn main() { let s = st(1); println(rep(s, 5)); let b = rep(B(2), 4); println(b.k); println(st(9)); println(s); 0 }
renamed|s1 2 0|fn f(x) { let y = x; y } fn g(x) { f(x) } fn main() { let r = g(st(1)); println(r); let q = g(B(2)); println(q.k); 0 }
matched|s0 s1 s1 103 0|fn f(x) { peek(x); Cons(x, Nil) } fn main() { let a = st(1); let r = f(a); println(st(0)); println(a); match r { Nil => 0, Cons(v, t) => { println(v); 0 } }; f(B(2)); f(F(3)); 0 }
unreached|0 0 0|fn sh(r) { match r { Ok(v) => 1, Failed => 0 } } fn f(x, c) { peek(x); if c > 1 { Ok(x) } else { Failed } } fn main() { println(sh(f(st(18), 1))); println(sh(f(B(1), 1))); 0 }
unreached_used|0 0 s5 0|fn sh(r) { match r { Ok(v) => 1, Failed => 0 } } fn f(x, c) { peek(x); if c > 1 { Ok(x) } else { Failed } } fn main() { let s = st(5); println(sh(f(s, 1))); println(sh(f(B(1), 1))); println(s); 0 }
unreached_once|0 1 s5 0|fn sh(r) { match r { Ok(v) => 1, Failed => 0 } } fn f(x, c) { peek(x); if c > 1 { Ok(x) } else { Failed } } fn main() { let s = st(5); println(sh(f(s, 1))); println(sh(f(B(1), 2))); println(s); 0 }
unreached_cell|0 0 0 4 0|fn sh(r) { match r { Ok(v) => 1, Failed => 0 } } fn f(x, c) { peek(x); if c > 1 { Ok(x) } else { Failed } } fn main() { let c = shared(4); println(sh(f(c, 1))); println(sh(f(B(1), 1))); println(sh(f(st(3), 1))); println(get(c)); 0 }
one_path|s0 s0 s4 s4 0|fn f(x, c) { if c > 0 { Ok(x) } else { Failed } } fn main() { let i = 0; while i < 2 { f(B(7), i); let s = st(4); let a = f(s, i); println(st(0)); if i > 0 { match a { Ok(v) => { println(v); 0 }, Failed => 0 }; println(s); 0 } else { 0 }; i = i + 1; }; 0 }
constant|s0 s9 s0 s9 0|fn f(x, c) { drop(x); 0 } fn main() { let i = 0; while i < 2 { let a = st(9); f(a, i); println(st(0)); println(a); f(B(8), 1); i = i + 1; }; 0 }
handle|1 4 s2 9 0|fn f(x) { x } fn a(k) { let c = shared(k); f(c) } fn main() { let r = a(1); let n = f(4); let s = f(st(2)); let z = shared(9); println(get(r)); println(n); println(s); println(get(z)); 0 }
shared_one_path|5 50 6 50 6 0|fn f(x, c) { if c > 0 { Ok(x) } else { Failed } } fn main() { let i = 0; while i < 2 { let b = B(5 + i); let r = f(b, i); let z = B(50); println(b.k); println(z.k); match r { Ok(v) => { println(v.k); 0 }, Failed => 0 }; i = i + 1; }; 0 }
unreached_move|112 s0 s9 112 s0 s9 0|fn f(x, c) { if c > 0 { Failed } else { let y = if c > 0 { x } else { x }; Ok(y) } } fn main() { let i = 0; while i < 2 { f(F(12), i); let a = st(9); f(a, 1); println(st(0)); println(a); i = i + 1; }; 0 }
never_moved|174 5 175 5 0|fn f(x, c) { if c > 0 { peek(x); if c > 1 { Ok(x) } else { Failed } } else { Failed } } fn main() { let i = 0; while i < 2 { let r = f(F(74 + i), 1); let z = B(5); match r { Ok(v) => { println(v.k); 0 }, Failed => 0 }; println(z.k); i = i + 1; }; 0 }
kept_by_other_calls|12 112 112 0|fn f(x, c) { if c > 0 { Failed } else { Ok(x) } } fn main() { let i = 0; while i < 2 { let a = F(12); let r = f(a, i); if i == 0 { match r { Ok(v) => { println(v.k); 0 }, Failed => 0 } } else { drop(r); 0 }; let b = B(66); let q = f(b, 1); match q { Ok(v) => { println(v.k); 0 }, Failed => 0 }; i = i + 1; }; 0 }
moved_twice|86 0|fn f(x, c) { if c > 1 { Ok(x) } else { if c > 5 { Ok(x) } else { Failed } } } fn main() { let i = 0; while i < 3 { let r = f(B(84 + i), i); match r { Ok(v) => { println(v.k); 0 }, Failed => 0 }; i = i + 1; }; 0 }
moved_twice_drop|100 101 86 186 0|fn f(x, c) { if c > 1 { Ok(x) } else { if c > 5 { Ok(x) } else { Failed } } } fn main() { let i = 0; while i < 3 { let r = f(F(if i > 1 { 86 } else { i }), i); match r { Ok(v) => { println(v.k); 0 }, Failed => 0 }; i = i + 1; }; 0 }
OWN
# (FV-7) A function with many `match`es in a row: the list of its moves doubled
# at each, and the compiler ran out of stack.
{ printf '#lang own\ntype Res = Ok(v) | Failed;\nfn f(x, c) { if c > 0 { Ok(x) } else { Failed } }\ntype B = B(k);\nfn main() { let i = 1;\n'
  for n in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18; do printf 'let r%s = f(B(%s), i); match r%s { Ok(v) => { println(v.k); 0 }, Failed => 0 };\n' $n $n $n; done; printf '0 }\n'; } > "$STG/own24_many.own"
got="$("$LANGWB" "$STG/own24_many.own" 2>&1 | tr '\n' ' ')" || true
if [[ "$got" == "1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 0 " ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [s24_many_matches]: got '${got:0:300}'" >&2; FAIL=$((FAIL + 1)); fi
got="$(python3 -I tests/own_mixed_random.py --langwb "$LANGWB" --seed 1 --programs 16 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s24_mixed_random]: $got" >&2; FAIL=$((FAIL + 1)); }

# M1: `fail`, `f(x)?` and `try`: right, the same under the oracle, and every
# record and string freed.
while IFS='|' read -r name want prog; do own24_freed "try_$name" "$want" "$prog"; done <<'OWN'
field_then|41 0|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn main() { let a = Acct(1, 2); try { let v = half(a.n)?; } then { a.n = v + 40; } println(a.n); 0 }
fnin|3 0|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn g(k) { fn d(x) { x + 1 } let a = half(k)?; d(a) } fn main() { try { let v = g(4)?; } then { println(v); } 0 }
ifs|1 2 4 -1 0|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn g(k) { if k > 3 { may(5 - k)?; } let x = if k > 1 { half(k)? } else { 1 }; let y = 0; y = half(k)?; x + y } fn main() { let i = 0; while i < 8 { println(try { let v = g(i)?; } then { v } else { 0 - 1 }); i = i + 2; } 0 }
local|7 11 0|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn main() { try { let a = Acct(1, 2); a.n = a.n + 5; let x = a.n; x = x + 1; may(0 - 1)?; } then { println(a.n) } else { println(7) } try { let a = Acct(1, 2); a.n = 5; let x = a.n; x = x + 1; may(x)?; } then { println(a.n + x) } 0 }
match|4 9 8 0|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } type O = S(v) @ N; fn g(o) { match o { S(v) => { let a = half(v)?; a + 1 }, N => fail } } fn main() { try { let x = g(S(6))?; } then { println(x); } try { let x = g(N)?; } then { println(x); } else { println(9); } try { let x = g(S(60))?; } then { println(x); } else { println(8); } 0 }
mixed|none 100 none s1 1 101 7 0|type File = File(k); drop File(k) { println(100 + k) } fn or_fail(v, c) { if c > 0 { v } else { fail } } fn main() { let i = 0; while i < 2 { try { let a = or_fail(str_concat("s", int_to_str(i)), i)?; } then { println(a); } else { println("none"); } try { let b = or_fail(File(i), i)?; } then { println(b.k); } else { println("none"); } try { let c = or_fail(7, i)?; } then { println(c); } i = i + 1; } 0 }
must|5 1 -6 0 0|type Tx = Tx(id); must Tx by commit, rollback; fn commit(t) { println(t.id); drop(t); } fn rollback(t) { println(0 - t.id); drop(t); } fn may(k) { if k < 0 { fail } } fn go(t, k) { try { may(k)?; } then { commit(t); 1 } else { rollback(t); 0 } } fn main() { println(go(Tx(5), 1)); println(go(Tx(6), 0 - 1)); 0 }
nested|12 0|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn main() { println(try { let a = half(4)?; let b = try { let c = half(40)?; } then { c } else { a + 10 }; may(b - 11)?; } then { b } else { 0 }); 0 }
noelse|0 0 4 0|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn main() { println(try { half(4)?; }); println(try { half(40)?; }); println(try { let a = half(8)?; } then { a } else { 0 - 1 }); 0 }
outer|-1 0 1 3 4 -1 0|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn g(k) { try { may(k)?; } then { half(k)? } else { may(k + 2)?; 50 } } fn main() { let i = 0 - 3; while i < 13 { println(try { let v = g(i)?; } then { v } else { 0 - 1 }); i = i + 3; } 0 }
rec|75 0 0|fn dn(k) { if k == 0 { fail } else { if k == 7 { 70 } else { let r = dn(k - 1)?; r + 1 } } } fn main() { println(try { let v = dn(12)?; } then { v } else { 0 }); println(try { let v = dn(5)?; } then { v } else { 0 }); 0 }
shadow|6 2 d 102 101 7 102 101 7 0|type File = File(k); drop File(k) { println(100 + k) } fn may(k) { if k < 0 { fail } } fn main() { let a = 7; try { let a = File(1); let b = File(2); let c = 3; may(1)?; let c = c + 1; let d = "d"; } then { c = c + 1; println(a.k + c); println(b.k); println(d); } else { println(a); } println(a); try { let a = File(1); let b = File(2); may(0 - 1)?; } then { println(a.k); println(b.k); } else { println(a); } }
share|1 2 1 0|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } type List = Nil @ Cons(h, t); fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn main() { let l = Cons(1, Nil); let i = 0 - 1; while i < 2 { try { let m = Cons(i, l); may(i)?; } then { println(len(m)); } else { println(len(l)); } i = i + 2; } println(len(l)); 0 }
strings|s2s3 no 0|fn nm(k) { if k > 5 { fail } else { str_concat("s", int_to_str(k)) } } fn main() { try { let a = nm(2)?; let b = nm(3)?; } then { println(str_concat(a, b)); } else { println("no"); } try { let a = nm(2)?; let b = nm(9)?; } then { println(a); } else { println("no"); } 0 }
then_uses|9 -1 99 101 1 0|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn main() { let i = 0 - 1; while i < 2 { let f = File(i); try { may(i)?; } then { drop(f); } else { println(9); } println(i); i = i + 2; } 0 }
through|101 -2 4 104 -10 0|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn g(k) { let a = half(k)?; let f = File(a); may(k - 4)?; f } fn h(k) { let f = g(k)?; f.k = f.k + 1; f } fn main() { let i = 2; while i < 12 { try { let f = h(i)?; } then { println(f.k); } else { println(0 - i); } i = i + 4; } 0 }
OWN
while IFS='|' read -r name want prog; do
  expect_error "s24_try_${name}_bad" "$(printf '#lang own\n%s\n' "$prog" | tr '@' '|')" "$want"
done <<'OWN'
unasked|this call of 'half' may fail: write '?' after it|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn main() { half(3); 0 }
unasked2|this call of 'half' may fail: write '?' after it|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn g(k) { half(k) } fn main() { println(g(3)); 0 }
cannot|'?' after a call of 'sq', which can't fail|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn sq(k) { k * k } fn g(k) { let a = sq(k)?; a } fn main() { try { g(3)?; } 0 }
main|'?' here would leave main: use a 'try'|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn main() { half(3)?; 0 }
drop|'?' here would leave a 'drop'|type T = T(k); fn may(k) { if k < 0 { fail } } drop T(k) { may(k)?; println(k) } fn main() { let t = T(1); 0 }
move|'f' is moved in a 'try'|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn main() { let f = File(1); try { drop(f); may(1)?; } 0 }
move2|'f' is moved in a 'try'|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn main() { let f = File(1); try { let g = f; may(1)?; } 0 }
lock|a 'lock' in a 'try': others could see|type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); fn may(k) { if k < 0 { fail } } fn half(k) { if k > 9 { fail } else { k / 2 } } fn main() { let m = mutex(Acct(1, 2)); try { lock m as x { x.n = 3; } may(1)?; } 0 }
borrow|'q' is a borrow made in the 'try', so 'then' can't use it|type P = P(n); fn may(k) { if k < 0 { fail } } fn main() { let a = P(1); try { let q = &a; may(1)?; } then { println(q.n); } a.n = 2; println(a.n); }
retborrow|a function that may fail can't return a borrow|type A = A(p); type P = P(n); fn part(o, k) { if k < 0 { fail } else { &o.p } } fn main() { let a = A(P(1)); try { let q = part(&a, 1)?; } then { println(q.n); } a.p.n = 2; println(a.p.n); }
OWN
# M2: a `try` that fails puts back what it changed outside it.
OWN24_UNDO='type File = File(k); drop File(k) { println(100 + k) } type Acct = Acct(name, n); type List = Nil @ Cons(head, tail); type Stack = Stack(items, n); fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn st(k) { str_concat("s", int_to_str(k)) } fn may(k) { if k < 0 { fail } }'
while IFS='|' read -r name want prog; do own24_freed "undo_$name" "$want" "$OWN24_UNDO"$'\n'"$prog"; done <<'OWN'
var_int|0 1 0|fn main() { let x = 0; try { x = 5; may(0 - 1)?; } println(x); try { x = 1; may(1)?; } println(x); 0 }
var_str|a sb9 0|fn main() { let x = "a"; try { x = st(4); may(0 - 1)?; } println(x); try { x = str_concat("s", "b9"); may(1)?; } println(x); 0 }
var_str2|s7 s9 s7 0|fn main() { let x = st(7); let i = 0; while i < 2 { try { x = st(8); x = st(9); may(i - 1)?; } println(x); i = i + 1; } try { x = st(7); } println(x); 0 }
var_list|1 1 3 0|fn main() { let l = Cons(1, Nil); println(len(&l)); try { l = Cons(2, l); l = Cons(3, l); may(0 - 1)?; } println(len(&l)); try { l = Cons(2, l); l = Cons(3, l); may(1)?; } println(len(&l)); 0 }
field_str|q s1 0|fn w(a, k) { a.name = st(k); a.n = k; if k > 5 { fail } } fn main() { let a = Acct("q", 0); try { w(a, 9)?; } println(a.name); try { w(a, 1)?; } println(a.name); 0 }
two|50 80 40 90 40 90 0|fn wd(a, k) { a.n = a.n - k; if a.n < 0 { fail } } fn dp(a, k) { a.n = a.n + k; if a.n > 100 { fail } } fn mv(a, b, k) { try { wd(a, k)?; dp(b, k)?; } } fn main() { let a = Acct("a", 50); let b = Acct("b", 80); mv(a, b, 60); println(a.n); println(b.n); mv(a, b, 10); println(a.n); println(b.n); mv(a, b, 20); println(a.n); println(b.n); 0 }
nested_rec|3 5 0|type Bank = Bank(from, to); fn wd(b, k) { b.from.n = b.from.n - k; b.to.n = b.to.n + k; if b.from.n < 0 { fail } } fn main() { let b = Bank(Acct("a", 3), Acct("b", 5)); try { wd(b, 1)?; wd(b, 9)?; } println(b.from.n); println(b.to.n); 0 }
borrow|1 7 0|fn main() { let a = Acct("x", 1); try { let b = &mut a; b.n = 7; may(0 - 1)?; } println(a.n); try { let b = &mut a; b.n = 7; may(1)?; } println(a.n); 0 }
borrow_out|1 7 0|fn main() { let a = Acct("x", 1); let b = &mut a; try { b.n = 7; may(0 - 1)?; } println(b.n); try { b.n = 7; may(1)?; } println(b.n); 0 }
borrow_field|3 9 0|type Bank = Bank(from, to); fn main() { let b = Bank(Acct("a", 3), Acct("b", 5)); try { let f = &mut b.from; f.n = 9; may(0 - 1)?; } println(b.from.n); try { let f = &mut b.from; f.n = 9; may(1)?; } println(b.from.n); 0 }
borrow_var|2 1 2 0|fn main() { let l = Cons(1, Cons(2, Nil)); let cur = &l; println(len(cur)); try { cur = &l; may(0 - 1)?; } println(match cur { Nil => 0, Cons(h, t) => h }); println(len(cur)); 0 }
cell|1 2 0|fn main() { let c = shared(1); try { set(c, 2); may(0 - 1)?; } println(get(c)); try { set(c, 2); may(1)?; } println(get(c)); 0 }
cell_call|1 5 0|fn s(c) { set(c, 5); } fn main() { let c = shared(1); try { s(c); may(0 - 1)?; } println(get(c)); try { s(c); may(1)?; } println(get(c)); 0 }
cell_str|a s3 0|fn s(c) { set(c, st(3)); } fn main() { let c = shared("a"); try { s(c); may(0 - 1)?; } println(get(c)); try { s(c); may(1)?; } println(get(c)); 0 }
cell_alias|1 0|fn main() { let c = shared(1); try { let d = c; set(d, 2); may(0 - 1)?; } println(get(c)); 0 }
cell_field|1 4 0|type H = H(c); fn s(h) { set(h.c, 4); } fn main() { let c = shared(1); let h = H(c); try { s(h); may(0 - 1)?; } println(get(c)); try { s(h); may(1)?; } println(get(c)); 0 }
cell_new|3 1 0|fn main() { let c = shared(1); try { let d = shared(2); set(d, 3); may(1)?; } then { println(get(d)); } println(get(c)); 0 }
lock_in|1 6 0|fn main() { let m = mutex(Acct("x", 1)); lock m as x { try { x.n = 6; may(0 - 1)?; } println(x.n); try { x.n = 6; may(1)?; } println(x.n); 0 }; 0 }
inner_undone|0 3 0|fn push(s, x) { if s.n == 3 { fail } else { s.items = Cons(x, s.items); s.n = s.n + 1; } } fn two(s, x) { try { push(s, x)?; push(s, x + 1)?; } then { 1 } else { 0 } } fn main() { let s = Stack(Nil, 0); try { two(s, 1); push(s, 9)?; push(s, 10)?; } println(s.n); try { two(s, 1); two(s, 5); push(s, 8)?; } println(len(&s.items)); 0 }
loop_in|0 45 0|fn main() { let x = 0; let k = 0 - 1; while k < 2 { try { let i = 0; while i < 10 { x = x + i; i = i + 1; } may(k)?; } println(x); k = k + 2; } 0 }
param|1 2 1 2 0|fn f(l, k) { try { l = Cons(7, l); may(k)?; } len(&l) } fn main() { let l = Cons(1, Nil); println(f(l, 0 - 1)); println(f(l, 1)); println(f(Cons(4, Nil), 0 - 1)); println(f(Cons(4, Nil), 1)); 0 }
param_lent|1 1 1 0 1 0|fn f(l, k) { println(len(&l)); try { l = Nil; may(k)?; } len(&l) } fn main() { let l = Cons(1, Nil); println(f(l, 0 - 1)); println(f(l, 1)); println(len(&l)); 0 }
param_str|s1 s1 s1 b s1 0|fn f(s, k) { println(s); try { s = str_concat("b", ""); may(k)?; } println(s); 0 } fn main() { let s = st(1); f(s, 0 - 1); f(s, 1); println(s); 0 }
fn_fails|0 2 0|fn f(a) { a.n = 1; may(a.n - 2)?; a.n = 2; } fn g(a) { a.n = 1; may(1)?; a.n = 2; } fn main() { let a = Acct("x", 0); try { f(a)?; } println(a.n); try { g(a)?; } println(a.n); 0 }
then_sees|7 0|fn main() { let a = Acct("x", 1); try { a.n = 7; may(1)?; } then { println(a.n); } else { println(0 - 1); } 0 }
else_sees|1 0|fn main() { let a = Acct("x", 1); try { a.n = 7; may(0 - 1)?; } then { println(a.n); } else { println(a.n); } 0 }
mixed_f|1 q s4 0|fn w(a, v, k) { a.n = v; may(k)?; } fn main() { let a = Acct("x", 1); try { w(a, 5, 0 - 1)?; } println(a.n); let b = Acct("x", "q"); try { w(b, st(3), 0 - 1)?; } println(b.n); try { w(b, st(4), 1)?; } println(b.n); 0 }
drop_made|101 1 0|fn main() { let a = Acct("x", 1); try { let f = File(1); a.n = f.k + 5; may(0 - 1)?; } println(a.n); 0 }
moved_before|2 1 1 0|fn main() { let l = Cons(1, Nil); let k = l; println(len(&k) + 1); try { l = Nil; may(0 - 1)?; } println(len(&l)); println(len(&k)); 0 }
while_try|3 3 0|fn main() { let s = Stack(Nil, 0); let i = 0; while i < 6 { try { s.items = Cons(i, s.items); s.n = s.n + 1; may(if i > 2 { 0 - 1 } else { 0 })?; } i = i + 1; } println(s.n); println(len(&s.items)); 0 }
pop|2 1 1 0|fn pop(s) { let l = replace(s.items, Nil); match l { Nil => fail, Cons(h, t) => { s.items = t; s.n = s.n - 1; h } } } fn main() { let s = Stack(Cons(1, Cons(2, Nil)), 2); try { let a = pop(s)?; let b = pop(s)?; let c = pop(s)?; } println(len(&s.items)); try { let a = pop(s)?; } then { println(a); } println(len(&s.items)); 0 }
variant|1 9 0|type O = Som(a) @ Non; fn w(o) { match &mut o { Som(a) => { a.n = 9; 0 }, Non => 0 } } fn main() { let o = Som(Acct("x", 1)); try { w(o); may(0 - 1)?; } match &o { Som(a) => println(a.n), Non => 0 }; try { w(o); may(1)?; } match &o { Som(a) => println(a.n), Non => 0 }; 0 }
clo_inside|5 1 0|fn main() { let x = 1; try { let a = Acct("x", 1); let g = @k@ { a.n = k; 0 }; g(5); may(1)?; let n = a.n; } then { println(n); } println(x); 0 }
clo_reads|6 0|fn apply(f) { f(1) } fn main() { let x = 5; let y = 0; let g = @k@ x + k; try { y = apply(g); may(1)?; } println(y); 0 }
three|1 1 1 2 4 8 0|fn main() { let a = Acct("x", 1); let b = Acct("y", 1); let x = 1; let i = 0 - 1; while i < 2 { try { a.n = 2; b.n = 4; x = 8; may(i)?; } println(a.n); println(b.n); println(x); i = i + 2; } 0 }
nested_else|0 6 0|fn main() { let x = 0; try { try { x = 5; may(0 - 1)?; } else { x = x + 6; } may(0 - 1)?; } println(x); try { try { x = 5; may(0 - 1)?; } else { x = x + 6; } may(1)?; } println(x); 0 }
fail_in_then|1 0|fn f(a) { try { a.n = 5; may(1)?; } then { a.n = 6; may(0 - 1)?; } } fn main() { let a = Acct("x", 1); try { f(a)?; } println(a.n); 0 }
flagged|s1 s1 s1 s2 0|fn main() { let s = st(1); let i = 0; while i < 2 { let t = s; try { s = st(2); may(i - 1)?; } println(t); println(s); i = i + 1; } 0 }
OWN
while IFS='|' read -r name want prog; do
  expect_error "s24_undo_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_UNDO" "$prog" | tr '@' '|')" "$want"
done <<'OWN'
drop_var|'f' is changed in a 'try', which can't undo that: what it holds has a 'drop'|fn main() { let f = File(1); try { f = File(2); may(0 - 1)?; } println(f.k); 0 }
drop_field|has a 'drop'|type H = H(f); fn w(h) { h.f = File(2); may(0 - 1)?; } fn main() { let h = H(File(1)); try { w(h)?; } println(h.f.k); 0 }
cell_in|in a 'try', which can't undo that|type H = H(c); fn s(h) { set(h.c, 4); } fn main() { let c = shared(1); try { let h = H(c); s(h); may(0 - 1)?; } println(get(c)); 0 }
cell_in2|in a 'try', which can't undo that|type H = H(c); fn main() { let c = shared(1); try { let h = H(c); set(h.c, 5); may(0 - 1)?; } println(get(c)); 0 }
cell_ret|in a 'try', which can't undo that|type H = H(c); fn id(h) { h } fn main() { let c = shared(1); try { let d = id(c); set(d, 5); may(0 - 1)?; } println(get(c)); 0 }
cell_if|in a 'try', which can't undo that|fn main() { let c = shared(1); let e = shared(2); try { let d = if get(c) > 0 { c } else { e }; set(d, 5); may(0 - 1)?; } println(get(c)); 0 }
dropped|'x' was dropped|fn main() { let x = Cons(1, Nil); drop(x); try { x = Nil; may(0 - 1)?; } println(len(&x)); 0 }
moved|'f' is moved in a 'try'|fn main() { let f = File(1); try { let g = f; may(1)?; } 0 }
moved_f|in a 'try'|type H = H(f); fn main() { let h = H(File(1)); try { let g = h.f; h.f = File(2); may(1)?; } 0 }
mutexcell|others could see|fn main() { let m = mutex(Acct("x", 1)); try { lock m as x { x.n = 3; } may(1)?; } 0 }
apply3|in a 'try', which can't undo that|fn apply(f) { f(1) } fn go(h) { try { apply(h); may(0 - 1)?; } 0 } fn main() { let a = Acct("x", 1); go(@k@ { a.n = 9; 0 }); println(a.n); 0 }
clo_if|in a 'try', which can't undo that|fn main() { let a = Acct("x", 1); let g = @k@ { a.n = k; 0 }; let g2 = @k@ { a.n = k + 1; 0 }; try { let h = if a.n > 0 { g } else { g2 }; h(5); may(0 - 1)?; } println(a.n); 0 }
OWN
# (FV-1, FV-2) A shared value's place given another; (FV-10) a string given to
# a call by a block, a branch, a longer path or a `copy`.
while IFS='|' read -r name want prog; do own24_freed "held_$name" "$want" "$OWN24_UNDO"$'\n'"$prog"; done <<'OWN'
old_var|1 2 0|fn main() { let l = Cons(1, Nil); let old = l; l = Cons(2, l); println(len(&old)); println(len(&l)); 0 }
old_field|0 1 0|fn main() { let s = Stack(Nil, 0); let old = s.items; s.items = Cons(1, s.items); println(len(&old)); println(len(&s.items)); 0 }
old_call|1 2 0|fn push(s, x) { s.items = Cons(x, s.items); s.n = s.n + 1; } fn main() { let s = Stack(Nil, 0); push(s, 1); let old = s.items; push(s, 2); println(len(&old)); println(len(&s.items)); 0 }
old_back|1 0|fn push(s, x) { s.items = Cons(x, s.items); s.n = s.n + 1; } fn main() { let s = Stack(Nil, 0); push(s, 1); let old = s.items; push(s, 2); s.items = old; println(len(&s.items)); 0 }
old_loop|1 2 3 4 0|fn main() { let l = Cons(0, Nil); let i = 0; while i < 3 { let k = l; l = Cons(i, l); println(len(&k)); i = i + 1; } println(len(&l)); 0 }
old_path|0 1 2 1 1 2 1 1 2 0|fn main() { let i = 0; while i < 3 { let l = Cons(i, Nil); let o = Nil; if i > 0 { o = l; } l = Cons(7, Nil); println(len(&o)); println(len(&l)); let q = l; println(len(&l) + len(&q)); i = i + 1; } 0 }
old_param|23 1 0|fn f(l) { l = Cons(1, l); let k = l; l = Cons(2, l); len(&k) * 10 + len(&l) } fn main() { let l = Cons(5, Nil); println(f(l)); println(len(&l)); 0 }
let|s9 s9 s5 0|fn main() { let s = st(9); println({ let c = 1; s }); let z = st(5); println(s); println(z); 0 }
borrow|s9 s9 s5 0|type A = A(v); fn main() { let a = A(st(9)); println({ let c = &a; copy(&c.v) }); let z = st(5); println(a.v); println(z); 0 }
field|s9 s9 s5 0|type A = A(v); fn main() { let a = A(st(9)); println({ let c = 1; a.v }); let z = st(5); println(a.v); println(z); 0 }
if|s9 s9 s5 0|type A = A(v); fn main() { let a = A(st(9)); println(if len(Nil) == 0 { a.v } else { st(3) }); let z = st(5); println(a.v); println(z); 0 }
seq|1 s9 s9 s5 0|fn main() { let s = st(9); println({ println(1); s }); let z = st(5); println(s); println(z); 0 }
copy|s9 s9 s5 0|fn main() { let s = st(9); println({ let c = 1; copy(s) }); let z = st(5); println(s); println(z); 0 }
copy_let|s9 s9 s9 s5 0|fn main() { let s = st(9); let y = { let c = 1; copy(s) }; println(y); let z = st(5); println(s); println(y); println(z); 0 }
copy_let2|s9 s9 s9 s5 0|fn main() { let s = st(9); let y = copy(s); println(y); let z = st(5); println(s); println(y); println(z); 0 }
match|s9 s9 s5 0|type A = A(v); fn main() { let s = st(9); println(match A(1) { A(v) => s }); let z = st(5); println(s); println(z); 0 }
param|s9 s9 s9 s5 0|fn g(s, k) { println({ let c = k; s }); 0 } fn main() { let s = st(9); g(s, 1); g(s, 2); let z = st(5); println(s); println(z); 0 }
fn_in|s9 s9 s5 0|fn main() { let s = st(9); println({ fn h(x) { x } h(1); s }); let z = st(5); println(s); println(z); 0 }
fn_let|s9 s9 s9 s5 0|fn main() { let s = st(9); let y = { fn h(x) { x } h(1); s }; println(y); let z = st(5); println(s); println(y); println(z); 0 }
cell|s9 s9 s9 s5 0|fn main() { let d = shared("d"); set(d, st(9)); println(get(d)); let y = get(d); println(y); let z = st(5); println(get(d)); println(z); 0 }
cell_block|s9 s9 s5 0|fn main() { let d = shared(st(9)); println({ let k = d; get(k) }); let z = st(5); println(get(d)); println(z); 0 }
handle|1 1 s5 0|fn main() { let d = shared(1); println(get({ let k = 1; d })); let z = st(5); println(get(d)); println(z); 0 }
made|s7 s5 0|fn main() { println({ let c = 1; let t = st(7); t }); let z = st(5); println(z); 0 }
made2|s7 s5 0|fn main() { println({ let c = 1; st(7) }); let z = st(5); println(z); 0 }
mixed|2 s9 s9 s5 0|fn f(x, k) { println({ let c = k; x }); 0 } fn main() { let s = st(9); f(2, 1); f(s, 1); let z = st(5); println(s); println(z); 0 }
copy_made|s4 s4 s5 0|fn main() { println(copy(st(4))); let y = copy(st(4)); println(y); let z = st(5); println(z); 0 }
copy_block|s9 s9 s9 s5 0|fn main() { let s = st(9); let y = copy({ let c = 1; s }); println(copy({ let c = 1; s })); let z = st(5); println(s); println(y); println(z); 0 }
copy_store|s9 s9 s5 0|type A = A(v); fn main() { let s = st(9); let a = A(copy(s)); s = st(3); let z = st(5); println(a.v); a.v = copy(&a.v); println(a.v); println(z); 0 }
copy_ret|s9 s9 s5 0|type A = A(v); fn g(a) { copy(&a.v) } fn main() { let a = A(st(9)); let y = g(&a); let z = st(5); println(y); println(a.v); println(z); 0 }
copy_deep|s9 s9 s5 0|type A = A(v); fn main() { let a = A(A(st(9))); let y = copy(&a.v.v); let z = st(5); println(y); println(a.v.v); println(z); 0 }
copy_handle|3 3 s5 0|fn main() { let c = shared(3); let d = copy(c); let z = st(5); println(get(c)); println(get(d)); println(z); 0 }
copy_mixed|2 2 s9 s9 0|fn g(x) { let y = copy(&x); println(y); y } fn main() { println(g(2)); let s = st(9); g(s); println(s); 0 }
copy_rec|1 2 0|fn main() { let a = Acct("x", 1); let b = copy(&a); b.n = 2; println(a.n); println(b.n); 0 }
copy_list|2 2 0|fn main() { let l = Cons(1, Cons(2, Nil)); let m = copy(&l); let k = l; println(len(&m)); println(len(&l)); 0 }
fn_arg_rec|1 0|fn main() { let l = Cons(1, Nil); let m = { fn h(x) { x } h(1); l }; println(len(&m)); 0 }
deep_let|s9 s9 s5 0|type A = A(v); fn main() { let a = A(A(st(9))); let y = a.v.v; let z = st(5); println(y); println(a.v.v); println(z); 0 }
deep_store|s9 s9 s5 0|type A = A(v); fn main() { let a = A(A(st(9))); let y = A(copy(&a.v.v)); let z = st(5); println(y.v); println(a.v.v); println(z); 0 }
deep_arg|s9 s9 s9 s5 0|type A = A(v); fn g(b) { println(b.v.v); 0 } fn main() { let a = A(A(st(9))); println(a.v.v); g(a); let z = st(5); println(a.v.v); println(z); 0 }
deep_op|1 s9 s5 0|type A = A(v); fn main() { let a = A(A(A(st(9)))); println(if a.v.v.v == "s9" { 1 } else { 0 }); let z = st(5); println(a.v.v.v); println(z); 0 }
call_field|s9 s5 0|type A = A(v); fn g(k) { A(st(k)) } fn main() { let r = g(9); println(r.v); println(st(5)); 0 }
OWN
# FV-12: a match's parts are apart from each other (rule 4) in code the
# analysis never reached too, and what does conflict is still an error there.
FV12_TYPES='type R = R(h, t) | End; type A = A(name, n);'
expect_eval "constructor_field_name" \
  'type T = Nope | Pair(left, right); macro k => syntax_parse("expr", string_concat(string_concat("\"", string_concat(syntax_constructor_field_name("Pair", 1), string_concat("|", string_concat(syntax_constructor_field_name("Pair", 2), syntax_constructor_field_name("Other", 0))))), "\"")); { println(k(0)); 0 }' "$(printf 'right|\n0')"
expect_stdout "s24_unreached_parts" "$(printf '#lang own\n%s\n%s' "$FV12_TYPES" 'fn f(l) { match &mut l { End => 0, R(h, t) => { h.n = 1; f(t); 0 } } } fn main() { println(1); 0 }')" "$(printf '1\n0')"
expect_stdout "s24_unreached_arm" "$(printf '#lang own\n%s\n%s' "$FV12_TYPES" 'fn f(l) { match &mut l { End => 0, R(h, t) => { h.n = 1; f(t); 0 } } } fn main() { let l = End; f(&mut l); println(2); 0 }')" "$(printf '2\n0')"
expect_error "s24_unreached_same_bad" "$(printf '#lang own\n%s\n%s' "$FV12_TYPES" 'fn f(l) { match &mut l { End => 0, R(h, t) => { l.h = A("z", 1); h.n = 1; f(t); 0 } } } fn main() { println(1); 0 }')" "3:48: error: can't assign to 'l.h' while 'h' borrows it mutably (rule 4)"
expect_error "s24_own_name_taken" "$(printf '#lang own\n%s\n%s' 'type File = File(k); drop File(k) { println(100 + k) }' 'fn main() { let a = File(3); let g = |k| { let f = |a| a + 1; drop(a); f(k) }; println(g(0)); println(a.k); 0 }')" "3:102: error: 'a' was moved into the closure at 3:37"
expect_error "s24_unreached_whole_bad" "$(printf '#lang own\n%s\n%s' "$FV12_TYPES" 'fn f(l) { match &mut l { End => 0, R(h, t) => { l = End; f(t); 0 } } } fn main() { println(1); 0 }')" "3:48: error: can't assign to 'l' while 't' borrows 'l.t' mutably (rule 4)"
# FV-16: a move in code that never runs, of a parameter the code that runs only
# reads, is no error. FV-17: what only such code keeps is still dropped once.
# FV-18: so is the value a field is read from, `f(File(1)).k`, when the call
# drops an argument too.
OWN24_DEAD="$OWN24_UNDO"$'\ntype Res = Ok(v) | Failed; fn peek(x) { 0 }'
while IFS='|' read -r name want prog; do own24_freed "dead_$name" "$want" "$OWN24_DEAD"$'\n'"$prog"; done <<'OWN'
move|101 0|fn f(x, c) { if c > 1 { let y = if c > 0 { x } else { x }; Ok(y) } else { let z = x; if c > 1 { Ok(z) } else { Failed } } } fn main() { let a = File(1); let r = f(a, 1); match r { Ok(v) => { println(v.k); 0 }, Failed => 0 }; 0 }
move_read|101 0|fn f(x, c) { if c > 1 { let y = if c > 0 { x } else { x }; Ok(y) } else { peek(x); Failed } } fn main() { let a = File(1); let r = f(a, 1); match r { Ok(v) => { println(v.k); 0 }, Failed => 0 }; 0 }
part|1 101 0|fn f(o, c) { match o { Ok(v) => { if c > 1 { Ok(v) } else { println(v.k); Failed } }, Failed => Failed } } fn main() { let r = f(Ok(File(1)), 1); match r { Ok(v) => { println(v.k); 0 }, Failed => 0 }; 0 }
kept|107 7 101 0|fn f(x, c) { if c > 1 { x } else { File(7) } } fn main() { let a = File(1); println(f(a, 1).k); 0 }
kept_assign|107 7 101 0|fn f(x, c) { let y = File(7); if c > 1 { y = x; 0 } else { 0 }; y } fn main() { let a = File(1); println(f(a, 1).k); 0 }
kept_once|101 107 7 102 2 0|fn f(x, c) { if c > 1 { x } else { File(7) } } fn main() { let a = File(1); println(f(a, 1).k); let b = File(2); println(f(b, 2).k); 0 }
field|101 107 7 0|fn f(x) { File(7) } fn main() { println(f(File(1)).k); 0 }
field_nested|103 107 107 7 0|fn f(x) { File(7) } fn main() { println(f(f(File(3))).k); 0 }
OWN
while IFS='|' read -r name want prog; do expect_error "s24_dead_${name}_bad" "$(printf '#lang own\n%s\n%s' "$OWN24_DEAD" "$prog" | tr '@' '|')" "$want"; done <<'OWN'
ref|a borrow can't be stored in a new object (rule 3)|fn f(x, c) { let z = &x; if c > 1 { Ok(z) } else { println(z.k); Failed } } fn main() { let a = File(1); let r = f(a, 1); 0 }
live|can't move 'x' into 'y': it is lent to this function|fn f(x, c) { let y = if c > 5 { x } else { x }; println(y.k); 0 } fn main() { let a = File(1); f(&a, 1); println(a.k); 0 }
must|'a' may not be finished: a File must go to fin (rule 13)|must File by fin; fn fin(f) { println(f.k); drop(f) } fn f(x, c) { if c > 1 { x } else { File(7) } } fn main() { let a = File(1); fin(f(a, 1)); 0 }
must_field|a File is thrown away here: it must go to fin (rule 13)|must File by fin; fn fin(f) { println(f.k); drop(f) } fn f(x) { File(7) } fn main() { println(f(Acct("a", 1)).k); 0 }
OWN
# FV-13: closures and the boxes of the variables they assign, freed; FV-15: a
# parameter a closure assigns is not its caller's value.
while IFS='|' read -r name want prog; do own24_freed "box_$name" "$want" "$OWN24_UNDO"$'\n'"$prog"; done <<'OWN'
b1|5 0|fn main() { let x = 1; let g = @k@ { x = k; 0 }; g(5); println(x); 0 }
b2|5 0|fn main() { let x = 1; let g = @k@ { x = k; 0 }; g(4); g(5); println(x); 0 }
b3|5 0|fn main() { let x = 1; let g = @k@ { println(x); 0 }; x = 5; g(1); 0 }
b4|s2 0|fn main() { let x = st(1); let g = @k@ { x = st(k); 0 }; g(2); println(x); 0 }
b5|2 0|fn main() { let l = Nil; let g = @k@ { l = Cons(k, l); 0 }; g(5); g(6); println(len(&l)); 0 }
b6|0|fn main() { let i = 0; while i < 3 { let x = 1; let g = @k@ { x = k; 0 }; g(5); i = i + 1; } 0 }
b7|5 0|fn f(x) { let g = @k@ { x = k; 0 }; g(5); x } fn main() { println(f(1)); 0 }
b9|6 0|fn main() { let x = 1; let g = @k@ { x = k; 0 }; let h = @k@ { g(k + 1); 0 }; h(5); println(x); 0 }
c1|5 0|fn main() { let a = Acct("x", 1); let g = @k@ { a.n = k; 0 }; g(5); println(a.n); 0 }
c2|5 0|fn main() { let a = Acct("x", 1); let g = @k@ { a.n = k; 0 }; g(4); g(5); println(a.n); 0 }
c3|5 0|fn main() { let a = Acct("x", 1); fn w(k) { a.n = k; } w(4); w(5); println(a.n); 0 }
c4|5 0|fn ap(f) { f(5) } fn main() { let a = Acct("x", 1); let g = @k@ { a.n = k; 0 }; ap(g); println(a.n); 0 }
c5|5 5 0|fn main() { let a = Acct("x", 1); fn w(k) { a.n = k; } w(5); println(a.n); fn v(k) { a.n = k; } v(5); println(a.n); 0 }
c6|6 0|fn main() { let a = Acct("x", 1); let g = @k@ { a.n = k; 0 }; let h = @k@ g(k + 1); h(5); println(a.n); 0 }
c7|6 0|fn main() { let y = 3; let g = @k@ y + k; println(g(3)); 0 }
c8|6 7 0|fn main() { let y = 3; let g = @k@ y + k; println(g(3)); println(g(4)); 0 }
c9|6 7 0|fn main() { let y = 3; fn g(k) { y + k } println(g(3)); println(g(4)); 0 }
d1|7 0|fn main() { let x = 1; let g = @k@ { x = k; 0 }; let h = g; h(7); println(x); 0 }
d2|3 6 0|fn tw(f) { f(1); f(2) } fn main() { let x = 0; tw(@k@ { x = x + k; 0 }); println(x); tw(@k@ { x = x + k; 0 }); println(x); 0 }
d3|s3 s3 0|fn f(s) { let g = @k@ { s = st(k); 0 }; g(2); g(3); println(s); s } fn main() { println(f(st(1))); 0 }
d4|103 5 105 0|fn main() { let f = File(3); let g = @k@ { f = File(k); 0 }; g(5); println(f.k); 0 }
d5|15 0|fn main() { let t = 0; let i = 0; while i < 5 { i = i + 1; let j = i; let g = @k@ { j = j + k; t = t + j; 0 }; g(0); } println(t); 0 }
d6|120 0|fn main() { let y = 1; fn fac(k) { if k < 2 { y } else { k * fac(k - 1) } } println(fac(5)); 0 }
d7|1 0|fn main() { let x = 1; let g = @k@ { x = k; 0 }; println(x); 0 }
d8|3 0|fn main() { let x = 1; let i = 0; let g = @k@ { x = x + k; 0 }; while i < 2 { g(1); i = i + 1; } println(x); 0 }
x1|5 0|fn f(y) { let x = y; let g = @k@ { x = k; 0 }; g(5); x } fn main() { println(f(1)); 0 }
x2|5 0|fn f(x) { let g = @k@ { x = k; 0 }; g(5); println(x); 0 } fn main() { f(1); 0 }
x3|5 0|fn f(x) { let g = @k@ { x = k; 0 }; g(5); let r = x; r } fn main() { println(f(1)); 0 }
x4|5 0|fn main() { println({ let x = 1; let g = @k@ { x = k; 0 }; g(5); x }); 0 }
x5|7 5 0|fn f(x) { let g = @k@ { k = k + 1; let h = @j@ { k = k + j; x = k; 0 }; h(1); k }; println(g(5)); println(x - 2); 0 } fn main() { f(1); 0 }
x6|9 9 0|fn f(x, y) { let g = @k@ { x = k; y = k; 0 }; g(9); println(x); println(y); 0 } fn main() { f(1, 2); 0 }
x7|1 2 0|fn f(x) { if x > 1 { f(x - 1); 0 } else { 0 }; let g = @k@ { x = x + k; 0 }; g(0); println(x); 0 } fn main() { let r = f(2); 0 }
n2|5 0|fn ap(f, k) { f(k); 0 } fn main() { let e = 1; { let g = @j@ { e = j; 0 }; g(5); try { may(1)?; } else { ap(g, 9); 0 } } println(e); 0 }
s1|s3 s3 0|fn f(s) { let g = @k@ { s = st(k); 0 }; g(2); g(3); println(s); s } fn main() { println(f(st(1))); 0 }
s2|s3 s3 0|fn f(s) { s = st(2); s = st(3); println(s); s } fn main() { println(f(st(1))); 0 }
s3|s3 s1 0|fn f(s) { let g = @k@ { s = st(k); 0 }; g(3); println(s); 0 } fn main() { let t = st(1); f(t); println(t); 0 }
s4|s3 0|fn f(t) { let s = t; let g = @k@ { s = st(k); 0 }; g(2); g(3); s } fn main() { println(f(st(1))); 0 }
s5|2 1 0|fn f(l) { let g = @k@ { l = Cons(k, l); 0 }; g(3); println(len(&l)); 0 } fn main() { let t = Cons(1, Nil); f(t); println(len(&t)); 0 }
s7|3 2 0|fn f(a) { a = Acct(st(3), 3); a.n = a.n + 0; println(a.n); 0 } fn main() { let t = Acct(st(1), 2); f(t); println(t.n); 0 }
s8|s3 s1 0|fn main() { let h = @s@ { let g = @k@ { s = st(k); 0 }; g(3); println(s); 0 }; let t = st(1); h(t); println(t); 0 }
s9|s3 s1 -1 0|fn f(s, k) { let g = @k@ { may(k)?; s = st(k); 0 }; g(k)?; s } fn main() { let t = st(1); try { let r = f(t, 3)?; } then { println(r); } println(t); try { let r = f(t, 0 - 3)?; } then { println(r); } else { println(0 - 1); } 0 }
s10|s1 0|fn f(s) { let g = @s@ { s = st(3); 0 }; g(st(2)); println(s); 0 } fn main() { f(st(1)); 0 }
s11|7 1 0|fn main() { let h = @s, k@ { let g = @j@ { s = j; 0 }; g(k); println(s); 0 }; let t = 1; h(t, 7); println(t); 0 }
s12|s7 s1 -1 0|fn main() { let h = @s, k@ { let g = @j@ { s = st(j); 0 }; g(k); may(k)?; s }; let t = st(1); try { let r = h(t, 7)?; } then { println(r); } println(t); try { let r = h(t, 0 - 7)?; } then { println(r); } else { println(0 - 1); } 0 }
s13|s2 s1 0|fn main() { let h = @s@ { let g = @s@ { s = st(2); println(s); 0 }; g(s); println(s); 0 }; h(st(1)); 0 }
OWN
# (A closure of copies that outlives its variable: right, and not freed.)
while IFS='|' read -r name want prog; do
  printf '#lang own\n%s\n%s\n' "$OWN24_UNDO" "$prog" | tr '@' '|' > "$STG/own24_esc_$name.own"
  "$LANGWB" build "$STG/own24_esc_$name.own" -o "$STG/own24_esc_$name" >/dev/null 2>&1 || true
  got="$(LANGWB_FREE_SCRIBBLE=1 "$STG/own24_esc_$name" 2>/dev/null | tr '\n' ' ')" || true
  if [[ "$got" == "$want " ]]; then PASS=$((PASS + 1)); else echo "FAIL [s24_esc_$name]: got '$got'" >&2; FAIL=$((FAIL + 1)); fi
done <<'OWN'
b8|1 2 0|fn cnt() { let n = 0; @k@ { n = n + k; n } } fn main() { let c = cnt(); println(c(1)); println(c(1)); 0 }
e1|6 0|fn mk() { let y = 3; let g = @k@ y + k; g } fn main() { let h = mk(); println(h(3)); 0 }
e2|6 7 0|fn mk() { let y = 3; let g = @k@ y + k; let h = @k@ g(k); h } fn main() { let h = mk(); println(h(3)); println(h(4)); 0 }
e3|1 2 3 1 0|fn cnt() { let n = 0; let g = @k@ { n = n + k; n }; g(1); n = 0; g } fn main() { let c = cnt(); println(c(1)); println(c(1)); println(c(1)); let d = cnt(); println(d(1)); 0 }
e4|3 4 0|type H = H(f); fn call(h, k) { match h { H(f) => f(k) } } fn main() { let n = 1; let g = @k@ { n = n + k; n }; let h = H(g); println(call(h, 2)); println(g(1)); 0 }
OWN
# M4: closures that may fail, and what a closure changes.
while IFS='|' read -r name want prog; do own24_freed "clo_$name" "$want" "$OWN24_UNDO"$'\n'"$prog"; done <<'OWN'
may_clo|1 0 0|fn main() { let f = @x@ { may(x)?; x }; println(try { let v = f(1)?; } then { v } else { 0 }); println(try { let v = f(0 - 1)?; } then { v } else { 0 }); 0 }
may_expr|3 -1 0|fn half(k) { if k > 9 { fail } else { k / 2 } } fn main() { let f = @x@ half(x)?; let g = @x@ { if x > 50 { fail } half(x)? }; println(try { let v = f(6)?; } then { v } else { 0 - 1 }); println(try { let v = g(60)?; } then { v } else { 0 - 1 }); 0 }
may_pass|5 -1 0|fn ap(f, k) { let r = f(k)?; r + 1 } fn main() { let g = @x@ { may(x)?; x }; println(try { let v = ap(g, 4)?; } then { v } else { 0 - 1 }); println(try { let v = ap(g, 0 - 4)?; } then { v } else { 0 - 1 }); 0 }
may_keep|3 103 1 0|fn main() { { let f = File(3); let g = @k@ { may(k)?; f.k + k }; try { let v = g(0)?; } then { println(v); } } println(1); 0 }
clo_rec|1 5 0|fn main() { let a = Acct(st(1), 1); let g = @k@ { a.n = k; 0 }; try { g(5); may(0 - 1)?; } println(a.n); let g2 = @k@ { a.n = k; 0 }; try { g2(5); may(1)?; } println(a.n); 0 }
clo_str|s1 s5 0|fn main() { let a = Acct(st(1), 1); let g = @k@ { a.name = st(k); 0 }; try { g(5); may(0 - 1)?; } println(a.name); let g2 = @k@ { a.name = st(k); 0 }; try { g2(5); may(1)?; } println(a.name); 0 }
clo_pass|1 9 0|fn ap(f) { f(9) } fn main() { let a = Acct("x", 1); let g = @k@ { a.n = k; 0 }; try { ap(g); may(0 - 1)?; } println(a.n); let g2 = @k@ { a.n = k; 0 }; try { ap(g2); may(1)?; } println(a.n); 0 }
clo_made|1 9 0|fn ap(f) { f(9) } fn main() { let a = Acct("x", 1); try { ap(@k@ { a.n = k; 0 }); may(0 - 1)?; } println(a.n); try { let h = @k@ { a.n = k; 0 }; h(9); may(1)?; } println(a.n); 0 }
clo_cell|1 5 0|fn main() { let c = shared(1); let g = @k@ { set(c, k); 0 }; try { g(5); may(0 - 1)?; } println(get(c)); let g2 = @k@ { set(c, k); 0 }; try { g2(5); may(1)?; } println(get(c)); 0 }
clo_alias|1 5 0|fn main() { let a = Acct("x", 1); let g = @k@ { a.n = k; 0 }; try { let h = g; h(5); may(0 - 1)?; } println(a.n); let g2 = @k@ { a.n = k; 0 }; let h = g2; try { h(5); may(1)?; } println(a.n); 0 }
clo_fn_in2|1 5 0|fn main() { let a = Acct("x", 1); try { { fn w(k) { a.n = k; } w(5); 0 }; may(0 - 1)?; } println(a.n); try { { fn w(k) { a.n = k; } w(5); 0 }; may(1)?; } println(a.n); 0 }
clo_stack|0 1 1 0|fn push(s, x) { s.items = Cons(x, s.items); s.n = s.n + 1; } fn main() { let s = Stack(Nil, 0); let g = @k@ { push(s, k); 0 }; try { g(5); may(0 - 1)?; } println(s.n); let g2 = @k@ { push(s, k); 0 }; try { g2(5); may(1)?; } println(s.n); println(len(&s.items)); 0 }
clo_param|1 5 0|fn f(a, k) { let g = @j@ { a.n = j; 0 }; try { g(5); may(k)?; } 0 } fn main() { let a = Acct("x", 1); f(a, 0 - 1); println(a.n); f(a, 1); println(a.n); 0 }
clo_after|3 0|fn main() { let a = Acct("x", 1); let g = @k@ { a.n = a.n + k; 0 }; try { g(5); may(0 - 1)?; } g(0); g(2); println(a.n); 0 }
clo_tree|3 5 0|type N = N(v); type T = Lf @ Nd(l, n, r); fn inc(t) { match &mut t { Lf => 0, Nd(l, n, r) => { n.v = n.v + 1; inc(l); inc(r); 0 } } } fn sum(t) { match &t { Lf => 0, Nd(l, n, r) => sum(l) + n.v + sum(r) } } type B = B(t); fn main() { let b = B(Nd(Nd(Lf, N(1), Lf), N(2), Lf)); let g = @k@ { inc(&mut b.t); k }; try { g(1); may(0 - 1)?; } println(sum(&b.t)); let g2 = @k@ { inc(&mut b.t); k }; try { g2(1); may(1)?; } println(sum(&b.t)); 0 }
as_apply|1 0|fn apply(f) { f(1) } fn main() { let a = Acct("x", 1); let g = @k@ { a.n = 9; 0 }; try { apply(g); may(0 - 1)?; } println(a.n); 0 }
as_apply2|1 0|fn apply(f) { f(1) } fn main() { let a = Acct("x", 1); try { apply(@k@ { a.n = 9; 0 }); may(0 - 1)?; } println(a.n); 0 }
as_cell_clo|1 0|fn main() { let c = shared(1); let g = @k@ { set(c, k); 0 }; try { g(5); may(0 - 1)?; } println(get(c)); 0 }
as_clo_alias|1 0|fn main() { let a = Acct("x", 1); let g = @k@ { a.n = k; 0 }; try { let h = g; h(5); may(0 - 1)?; } println(a.n); 0 }
as_clo_wrap|1 0|fn main() { let a = Acct("x", 1); let g = @k@ { a.n = k; 0 }; try { let h = @k@ g(k + 1); h(5); may(0 - 1)?; } println(a.n); 0 }
clo_copies|10 0|fn main() { let e = Acct("x", 1); { let g = @j@ { e.n = e.n + j; may(j - 2)?; 0 }; try { g(9)?; } try { g(1)?; } } println(e.n); 0 }
OWN
# (FV-13: a variable's box, and a closure of copies, are freed.)
while IFS='|' read -r name want prog; do own24_freed "clo_$name" "$want" "$OWN24_UNDO"$'\n'"$prog"; done <<'OWN'
may_change|1 6 0|fn main() { let x = 1; let g = @k@ { x = x + 5; may(k)?; }; try { g(0 - 1)?; } println(x); try { g(1)?; } println(x); 0 }
clo_var|1 5 0|fn main() { let x = 1; let g = @k@ { x = k; 0 }; try { g(5); may(0 - 1)?; } println(x); try { g(5); may(1)?; } println(x); 0 }
clo_twice|1 3 0|fn ap(f) { f(1) } fn twice(f) { ap(f); ap(f) } fn main() { let x = 1; let g = @k@ { x = x + k; 0 }; try { twice(g); may(0 - 1)?; } println(x); try { twice(g); may(1)?; } println(x); 0 }
clo_fn|1 5 0|fn main() { let a = Acct("x", 1); fn w(k) { a.n = k; } try { w(5); may(0 - 1)?; } println(a.n); fn v(k) { a.n = k; } try { v(5); may(1)?; } println(a.n); 0 }
clo_fnvar|1 5 0|fn main() { let x = 1; fn w(k) { x = k; } try { w(5); may(0 - 1)?; } println(x); try { w(5); may(1)?; } println(x); 0 }
clo_fn_in|1 5 0|fn main() { let x = 1; try { { fn w(k) { x = k; } w(5); 0 }; may(0 - 1)?; } println(x); try { { fn w(k) { x = k; } w(5); 0 }; may(1)?; } println(x); 0 }
clo_wrap|1 6 0|fn main() { let a = Acct("x", 1); let g = @k@ { a.n = k; 0 }; let h = @k@ g(k + 1); try { h(5); may(0 - 1)?; } println(a.n); let g2 = @k@ { a.n = k; 0 }; try { let i = @k@ g2(k + 1); i(5); may(1)?; } println(a.n); 0 }
clo_list|1 2 0|fn main() { let l = Cons(1, Nil); let g = @k@ { l = Cons(k, l); 0 }; try { g(5); may(0 - 1)?; } println(len(&l)); let h = @k@ { l = Cons(k, l); 0 }; try { h(5); may(1)?; } println(len(&l)); 0 }
clo_newrec|1 s1 5 0|fn main() { let a = Acct(st(1), 1); let g = @k@ { a = Acct(st(k), k); 0 }; try { g(5); may(0 - 1)?; } println(a.n); println(a.name); let h = @k@ { a = Acct(st(k), k); 0 }; try { h(5); may(1)?; } a.n = a.n + 0; println(a.n); 0 }
as_clo_var|1 0|fn main() { let x = 1; let g = @k@ { x = k; 0 }; try { g(5); may(0 - 1)?; } println(x); 0 }
as_apply4|1 0|fn apply(f) { f(1) } fn twice(f) { apply(f); apply(f) } fn main() { let x = 1; let g = @k@ { x = x + k; 0 }; try { twice(g); may(0 - 1)?; } println(x); 0 }
as_clo_letfn|1 0|fn main() { let a = Acct("x", 1); fn w(k) { a.n = k; } try { w(5); may(0 - 1)?; } println(a.n); 0 }
as_clo_letvar|1 0|fn main() { let x = 1; fn w(k) { x = k; } try { w(5); may(0 - 1)?; } println(x); 0 }
clo_new_in|8 0|fn main() { let e = Acct("x", 1); let a = Acct("a", 1); { let g = @j@ { e = Acct(st(j), j); e.n = e.n + j; may(j - 1)?; 0 }; try { g(9)?; } try { g(4)?; a = Acct("b", 5); may(1)?; } } println(e.n); 0 }
OWN
while IFS='|' read -r name want prog; do
  expect_error "s24_clo_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_UNDO" "$prog" | tr '@' '|')" "$want"
done <<'OWN'
clo_many|in a 'try'|fn go(g, h, k) { let f = if k > 0 { g } else { h }; try { f(5); may(0 - 1)?; } 0 } fn main() { let a = Acct("x", 1); go(@j@ { a.n = j; 0 }, @j@ { j }, 1); println(a.n); 0 }
clo_shadow|bound more than once|fn main() { let x = 1; let g = @k@ { x = k; x }; let x = 7; try { g(5); may(0 - 1)?; } println(x); println(g(2)); 0 }
clo_hidden|in a 'try'|fn main() { let g = { let z = Acct("z", 1); @k@ { z.n = z.n + k; z.n } }; try { g(5); may(0 - 1)?; } println(g(1)); 0 }
clo_once|in a 'try'|fn main() { let f = File(1); let g = @k@ { drop(f); 0 }; try { g(5); may(0 - 1)?; } 0 }
clo_tree_var|a closure keeps it|type N = N(v); type T = Lf @ Nd(l, n, r); fn inc(t) { match &mut t { Lf => 0, Nd(l, n, r) => { n.v = n.v + 1; inc(l); inc(r); 0 } } } fn sum(t) { match &t { Lf => 0, Nd(l, n, r) => sum(l) + n.v + sum(r) } } fn main() { let t = Nd(Nd(Lf, N(1), Lf), N(2), Lf); let u = Lf; inc(&mut u); if sum(&t) > 100 { t = Lf; } let g = @k@ { inc(&mut t); k }; try { g(1); may(0 - 1)?; } g(1); 0 }
task|'?' here would leave a task|fn main() { scope { spawn { may(1)?; } } 0 }
clo_unasked|may fail: write '?' after it|fn main() { let f = @x@ { may(x)?; x }; println(f(1)); 0 }
clo_drop|what it holds has a 'drop'|type H = H(f); fn main() { let h = H(File(1)); let g = @k@ { h.f = File(k); 0 }; try { g(5); may(0 - 1)?; } 0 }
once_pass|in a 'try'|fn ap(h) { h(2) } fn main() { let f = File(1); let g = @k@ { drop(f); 0 }; try { ap(g); may(0 - 1)?; } 0 }
once_in|in a 'try'|fn main() { let f = File(1); try { let g = @k@ { drop(f); 0 }; g(1); may(0 - 1)?; } 0 }
once_fn|in a 'try'|fn main() { let f = File(1); try { { fn w(k) { drop(f); } w(1); 0 }; may(0 - 1)?; } 0 }
once_wrap|in a 'try'|fn main() { let f = File(1); let g = @k@ { drop(f); 0 }; let h = @k@ g(k); try { h(1); may(0 - 1)?; } 0 }
clo_two|while 'g' borrows it mutably (rule 4)|fn main() { let e = Acct("x", 1); let g = @j@ { e.n = j; 0 }; let h = @j@ { e.n = j; 0 }; g(1); h(2); 0 }
OWN
# M3: what the program writes is copied; output and locks in what it calls.
while IFS='|' read -r name want prog; do own24_freed "undo_$name" "$want" "$OWN24_UNDO"$'\n'"$prog"; done <<'OWN'
two_types|2 7 0|type O = A1(p) @ A2(p, q); fn up(o) { match &mut o { A1(p) => { p.n = p.n + 1; 0 }, A2(p, q) => { p.n = q + 0; 0 } } } fn pn(o) { match &o { A1(p) => p.n, A2(p, q) => p.n } } fn main() { let i = 0; let o = A1(Acct(st(1), 1)); while i < 2 { try { up(&mut o); may(0)?; } println(pn(&o)); try { up(&mut o); may(0 - 1)?; } o = A2(Acct("z", 1), 7); i = i + 1; } 0 }
written_var|2 3 s2 0|fn main() { let a = Acct(st(1), 1); try { a = Acct(st(2), 2); may(0 - 1)?; } a.n = a.n + 1; println(a.n); try { a = Acct(st(2), 2); may(1)?; } a.n = a.n + 1; println(a.n); println(a.name); 0 }
written_field|4 s1 3 0|type H = H(a); fn w(h, k) { h.a = Acct(st(3), 3); may(k)?; } fn main() { let h = H(Acct(st(1), 1)); h.a.n = 4; try { w(h, 0 - 1)?; } println(h.a.n); println(h.a.name); try { w(h, 1)?; } println(h.a.n); 0 }
borrow_ret|3 9 5 0|type Bank = Bank(from, to); fn pick(b, k) { if k > 0 { &mut b.from } else { &mut b.to } } fn main() { let b = Bank(Acct("a", 3), Acct("b", 5)); let k = 0 - 1; while k < 2 { try { let f = pick(&mut b, 1); f.n = 9; may(k)?; } println(b.from.n); k = k + 2; } println(b.to.n); 0 }
borrow_field|3 5 0|type N = N(v); type T = Lf @ Nd(l, n, r); fn inc(t) { match &mut t { Lf => 0, Nd(l, n, r) => { n.v = n.v + 1; inc(l); inc(r); 0 } } } fn sum(t) { match &t { Lf => 0, Nd(l, n, r) => sum(l) + n.v + sum(r) } } type B = B(t, k); fn main() { let b = B(Nd(Nd(Lf, N(1), Lf), N(2), Lf), 1); let q = &mut b; try { inc(&mut q.t); q.k = 4; may(0 - 1)?; } println(sum(&q.t)); try { inc(&mut q.t); may(1)?; } println(sum(&b.t)); 0 }
drop_made|107 3 0|fn mk(k) { let f = File(7); drop(f); k } fn main() { let x = 1; try { x = mk(3); may(1)?; } println(x); 0 }
within|1 s1 7 0|type H = H(a); fn w(h, k) { h.a = Acct(st(3), 3); h.a.n = 7; may(k)?; } fn main() { let h = H(Acct(st(1), 1)); try { h.a.n = 5; w(h, 0 - 1)?; } println(h.a.n); println(h.a.name); try { w(h, 1)?; } println(h.a.n); 0 }
variant_in|1 9 0|type O = Som(a) @ Non; fn main() { let o = Som(Acct(st(1), 1)); let k = 0 - 1; while k < 2 { try { match &mut o { Som(a) => { a.n = 9; 0 }, Non => 0 }; may(k)?; } match &o { Som(a) => println(a.n), Non => println(0) }; k = k + 2; } 0 }
variant_gone|s1 1 0 0|type O = Som(a) @ Non; fn main() { let o = Som(Acct(st(1), 1)); let k = 0 - 1; while k < 2 { try { match &mut o { Som(a) => { a.n = 9; 0 }, Non => 0 }; o = Non; may(k)?; } match &o { Som(a) => { println(a.name); println(a.n); 0 }, Non => { println(0); 0 } }; k = k + 2; } 0 }
tree|6 6 9 0|type N = N(v); type T = Lf @ Nd(l, n, r); fn inc(t) { match &mut t { Lf => 0, Nd(l, n, r) => { n.v = n.v + 1; inc(l); inc(r); 0 } } } fn sum(t) { match &t { Lf => 0, Nd(l, n, r) => sum(l) + n.v + sum(r) } } fn main() { let t = Nd(Nd(Lf, N(1), Lf), N(2), Nd(Lf, N(3), Lf)); println(sum(&t)); try { inc(&mut t); may(0 - 1)?; } println(sum(&t)); try { inc(&mut t); may(1)?; } println(sum(&t)); 0 }
tree_field|3 5 0|type N = N(v); type T = Lf @ Nd(l, n, r); fn inc(t) { match &mut t { Lf => 0, Nd(l, n, r) => { n.v = n.v + 1; inc(l); inc(r); 0 } } } fn sum(t) { match &t { Lf => 0, Nd(l, n, r) => sum(l) + n.v + sum(r) } } type S = S(t, n); fn up(s, k) { inc(&mut s.t); s.n = 1; may(k)?; } fn main() { let s = S(Nd(Nd(Lf, N(1), Lf), N(2), Lf), 0); try { up(s, 0 - 1)?; } println(sum(&s.t) + s.n); try { up(s, 1)?; } println(sum(&s.t)); 0 }
tree_param|3 5 0|type N = N(v); type T = Lf @ Nd(l, n, r); fn inc(t) { match &mut t { Lf => 0, Nd(l, n, r) => { n.v = n.v + 1; inc(l); inc(r); 0 } } } fn sum(t) { match &t { Lf => 0, Nd(l, n, r) => sum(l) + n.v + sum(r) } } fn up(t, k) { try { inc(t); may(k)?; } 0 } fn main() { let t = Nd(Nd(Lf, N(1), Lf), N(2), Lf); up(t, 0 - 1); println(sum(&t)); up(t, 1); println(sum(&t)); 0 }
tree_borrow|3 5 0|type N = N(v); type T = Lf @ Nd(l, n, r); fn inc(t) { match &mut t { Lf => 0, Nd(l, n, r) => { n.v = n.v + 1; inc(l); inc(r); 0 } } } fn sum(t) { match &t { Lf => 0, Nd(l, n, r) => sum(l) + n.v + sum(r) } } fn main() { let t = Nd(Nd(Lf, N(1), Lf), N(2), Lf); let b = &mut t; try { inc(b); may(0 - 1)?; } println(sum(b)); try { inc(b); may(1)?; } println(sum(b)); 0 }
list_recs|1 2 0|fn all(l, k) { match &mut l { Nil => 0, Cons(h, t) => { h.n = h.n + k; all(t, k); 0 } } } fn main() { let l = Cons(Acct(st(1), 1), Cons(Acct(st(2), 5), Nil)); let k = 0 - 1; while k < 2 { try { all(&mut l, 1); may(k)?; } match &l { Nil => 0, Cons(h, t) => println(h.n) }; k = k + 2; } 0 }
list_grow|1 2 0|fn hd(l) { match &l { Nil => 0, Cons(h, t) => h.n } } fn add(s, k) { let l = replace(s.items, Nil); s.items = Cons(Acct(st(k), k), l); s.n = s.n + 1; } fn main() { let s = Stack(Cons(Acct("q", 1), Nil), 1); match &mut s.items { Nil => 0, Cons(h, t) => { h.n = 1; 0 } }; let k = 0 - 1; while k < 2 { try { add(s, 2); may(k)?; } println(hd(&s.items)); k = k + 2; } 0 }
drop_ok|105 1 0|fn main() { let a = Acct("x", 1); try { let f = File(5); a.n = 3; may(0 - 1)?; } println(a.n); 0 }
match_ok|3 0|type O = Som(a) @ Non; fn g(o) { match o { Som(a) => a, Non => 0 } } fn main() { let x = 0; try { x = g(Som(3)); may(1)?; } println(x); 0 }
flagged_rec|1 1 2 0|fn main() { let i = 0; while i < 2 { let a = Acct(st(1), 1); a.n = a.n + 0; let k = i - 1; try { a = Acct(st(2), 2); may(k)?; } println(a.n); if i > 0 { let b = a; 0 } else { println(a.n); 0 }; i = i + 1; } 0 }
loop_tree|3 5 7 7 0|type N = N(v); type T = Lf @ Nd(l, n, r); fn inc(t) { match &mut t { Lf => 0, Nd(l, n, r) => { n.v = n.v + 1; inc(l); inc(r); 0 } } } fn sum(t) { match &t { Lf => 0, Nd(l, n, r) => sum(l) + n.v + sum(r) } } fn main() { let t = Nd(Nd(Lf, N(1), Lf), N(2), Lf); println(sum(&t)); let i = 0; while i < 3 { try { inc(&mut t); may(1 - i)?; } println(sum(&t)); i = i + 1; } 0 }
nest_tree|7 3 0|type N = N(v); type T = Lf @ Nd(l, n, r); fn inc(t) { match &mut t { Lf => 0, Nd(l, n, r) => { n.v = n.v + 1; inc(l); inc(r); 0 } } } fn sum(t) { match &t { Lf => 0, Nd(l, n, r) => sum(l) + n.v + sum(r) } } fn go(t, k) { try { inc(t); try { inc(t); may(0 - 1)?; } else { inc(t); } may(k)?; } 0 } fn main() { let t = Nd(Nd(Lf, N(1), Lf), N(2), Lf); go(&mut t, 1); println(sum(&t)); let u = Nd(Nd(Lf, N(1), Lf), N(2), Lf); go(&mut u, 0 - 1); println(sum(&u)); 0 }
lock_tree|3 5 0|type N = N(v); type T = Lf @ Nd(l, n, r); fn inc(t) { match &mut t { Lf => 0, Nd(l, n, r) => { n.v = n.v + 1; inc(l); inc(r); 0 } } } fn sum(t) { match &t { Lf => 0, Nd(l, n, r) => sum(l) + n.v + sum(r) } } type B = B(t); fn main() { let m = mutex(B(Nd(Nd(Lf, N(1), Lf), N(2), Lf))); lock m as b { try { inc(&mut b.t); may(0 - 1)?; } println(sum(&b.t)); try { inc(&mut b.t); may(1)?; } println(sum(&b.t)); } 0 }
fn_scope|1 5 0|fn t(a) { scope { spawn { a.n = 5; } } 0 } fn main() { let a = Acct("x", 1); try { t(a); may(0 - 1)?; } println(a.n); try { t(a); may(1)?; } println(a.n); 0 }
split_str|s1 s2 0|fn re(a, k) { a.name = st(k); a.n = k; } fn main() { let a = Acct(st(1), 1); let b = &mut a; try { re(b, 9); may(0 - 1)?; } println(b.name); try { re(b, 2); may(1)?; } println(a.name); 0 }
OWN
while IFS='|' read -r name want prog; do
  expect_error "s24_undo_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_UNDO" "$prog" | tr '@' '|')" "$want"
done <<'OWN'
prints|'println' is called in a 'try', and output can't be undone|fn main() { try { println(1); may(1)?; } 0 }
prints_in|'say' is called in a 'try', and it calls 'println': output can't be undone|fn say(k) { println(k); } fn main() { try { say(1); may(1)?; } 0 }
prints_deep|'b' is called in a 'try', and it calls 'println'|fn say(k) { println(k); } fn b(k) { if k > 0 { b(k - 1) } else { say(k); 0 } } fn main() { try { b(3); may(1)?; } 0 }
prints_clo|output can't be undone|fn ap(f) { f(1) } fn main() { try { ap(@k@ { println(k); 0 }); may(1)?; } 0 }
prints_clo2|output can't be undone|fn main() { let g = @k@ { println(k); 0 }; try { g(2); may(1)?; } 0 }
prints_asks|'mp' is called in a 'try', and it calls 'println'|fn mp(k) { println(k); may(k)?; } fn main() { try { mp(1)?; } 0 }
locks_in|'lk' is called in a 'try', and it locks a mutex|fn lk(m) { lock m as x { x.n = 3; } } fn main() { let m = mutex(Acct("x", 1)); try { lk(m); may(1)?; } 0 }
locks_deep|and it locks a mutex|fn lk(m) { lock m as x { x.n = 3; } } fn l2(m) { lk(m); 0 } fn main() { let m = mutex(Acct("x", 1)); try { l2(m); may(1)?; } 0 }
holds_cell|which has no copy|type H = H(c, n); type J = J(h); fn w(j) { j.h = H(shared(2), 3); } fn main() { let j = J(H(shared(1), 2)); j.h.n = 5; try { w(j); may(0 - 1)?; } println(j.h.n); 0 }
param_rec|it is a parameter|fn f(a, k) { let n = a.n; try { a = Acct("n", 9); may(k)?; } a.n = a.n + 1; n } fn main() { let a = Acct("x", 1); println(f(a, 0 - 1)); println(a.n); 0 }
param_tree|and may hold one of several types|type N = N(v); type T = Lf @ Nd(l, n, r); fn inc(t) { match &mut t { Lf => 0, Nd(l, n, r) => { n.v = n.v + 1; inc(l); 0 } } } fn f(t, k) { try { inc(t); may(k)?; } 0 } fn main() { let t = Nd(Lf, N(1), Lf); let e = Lf; f(t, 1); f(e, 1); 0 }
two_ret|in a 'try', which can't undo that|fn pick(a, b, k) { if k > 0 { &mut a } else { &mut b } } fn main() { let a = Acct("a", 1); let b = Acct("b", 1); try { let p = pick(&mut a, &mut b, 1); p.n = 5; may(0 - 1)?; } println(a.n); 0 }
own_param|it is a parameter|fn f(a, k) { try { a = Acct("n", 8); may(k)?; } a.n = a.n + 1; a } fn main() { let r = f(Acct(st(1), 1), 0 - 1); println(r.n); let q = f(Acct(st(1), 1), 1); println(q.n); 0 }
clo_drop|what it holds has a 'drop'|type H = H(f, n); type J = J(h); fn discard(f) { drop(f) } fn call(h) { match h { H(f, n) => f(3) } } fn mk(k) { let z = File(k); H(@y@ { discard(z); y }, k) } fn w(j, k) { j.h = mk(7); may(k)?; } fn main() { let j = J(mk(5)); j.h.n = 5; try { w(j, 0 - 1)?; } println(j.h.n); let j2 = mk(3); println(call(j2)); 0 }
holds_clo|it holds a closure|type H = H(f, n); type J = J(h); fn discard(f) { drop(f) } fn call(h) { match h { H(f, n) => f(3) } } fn mk(k) { let z = Acct(st(k), k); H(@y@ { discard(z); y }, k) } fn w(j, k) { j.h = mk(7); may(k)?; } fn main() { let j = J(mk(5)); j.h.n = 7; println(j.h.n); j.h.n = 5; try { w(j, 0 - 1)?; } println(j.h.n); let j2 = mk(3); println(call(j2)); 0 }
alias_live|(rule 4)|fn re(a) { a.n = 9; 0 } fn main() { let a = Acct(st(1), 1); let q = &a; try { re(a); may(0 - 1)?; } println(q.n); 0 }
spawn_try|a 'scope' in a 'try': others could see|fn main() { let a = Acct("x", 1); try { scope { spawn { a.n = 5; } } may(1)?; } 0 }
drop_out|what it holds has a 'drop'|type H = H(f, n); fn main() { let h = H(File(1), 2); try { h.f = File(3); may(1)?; } println(h.n); 0 }
OWN
# (FV-11) `copy` of a record that holds strings.
while IFS='|' read -r name want prog; do own24_freed "copy_$name" "$want" "$OWN24_UNDO"$'\n'"$prog"; done <<'OWN'
rec_str|s1 s1 s2 s5 0|fn main() { let a = Acct(st(1), 1); let b = copy(&a); println(b.name); a.name = st(2); println(b.name); println(a.name); println(st(5)); 0 }
rec_drop|s1 s5 0|fn main() { let a = Acct(st(1), 1); { let b = copy(&a); b.n = 2; } println(a.name); println(st(5)); 0 }
rec_param|s1 s1 0|fn f(a) { let b = copy(&a); b.n = 2; b } fn main() { let a = Acct(st(1), 1); let b = f(&a); println(a.name); println(b.name); 0 }
list_str|s1 s2 s1 0|type L = L(items); fn first(l) { match l { Nil => "none", Cons(h, t) => copy(&h) } } fn main() { let l = L(Cons(st(1), Cons(st(2), Nil))); let m = copy(&l); println(first(&m.items)); l.items = Cons(st(2), Nil); println(first(&l.items)); println(first(&m.items)); 0 }
nest|s1 9 1 0|type H = H(a, b); fn main() { let h = H(Acct(st(1), 1), Acct(st(2), 2)); let g = copy(&h); g.a.n = 9; println(h.a.name); println(g.a.n); println(h.a.n); 0 }
field|s1 9 1 0|type H = H(a, b); fn main() { let h = H(Acct(st(1), 1), Acct(st(2), 2)); let g = copy(&h.a); g.n = 9; println(h.a.name); println(g.n); println(h.a.n); 0 }
shared_in|1 3 0|type H = H(l, n); fn main() { let l = Cons(1, Nil); let h = H(l, 1); println(len(&l)); let g = copy(&h); g.n = 2; g.l = Cons(2, Cons(3, g.l)); println(len(&g.l)); 0 }
variant|s1 9 0|type O = Som(a) @ Non; fn main() { let o = Som(Acct(st(1), 9)); let p = copy(&o); match &mut o { Som(a) => { a.name = "z"; 0 }, Non => 0 }; match &p { Som(a) => { println(a.name); println(a.n); 0 }, Non => 0 }; 0 }
tree|4 14 0|type N = N(v); type T = Lf @ Nd(l, n, r); fn inc(t, k) { match &mut t { Lf => 0, Nd(l, n, r) => { n.v = n.v + k; inc(l, k); inc(r, k); 0 } } } fn sum(t) { match &t { Lf => 0, Nd(l, n, r) => sum(l) + n.v + sum(r) } } fn main() { let t = Nd(Nd(Lf, N(1), Lf), N(3), Lf); let u = copy(&t); inc(&mut u, 5); println(sum(&t)); println(sum(&u)); 0 }
mixed|s1 4 0|type C = C(v); type P = P(c, k); fn main() { let a = P(C(st(1)), 1); let b = P(C(4), 2); let c = copy(&a); let d = copy(&b); a.k = 3; b.k = 3; println(c.c.v); println(d.c.v); 0 }
mixed_rec|s1 2 0|type C = C(v); fn main() { let a = C(st(1)); let b = C(Cons(1, Nil)); let c = copy(&a); let d = copy(&b); println(c.v); match &d.v { Nil => 0, Cons(h, t) => { println(h + 1); 0 } }; 0 }
OWN
for want in "'println' is called in a 'try', and output can't be undone" "'f' is moved in a 'try'" "a 'lock' in a 'try'" "this call of 'may' may fail"; do
  expect_error "s24_move_money_bad" "$(cat examples/own/m0_failure/move_money_bad.own)" "$want"; done
printf '#lang own\nfn may(k) { if k < 0 { fail } }\nfn ok(k) { k }\nfn main() { try { may(1)?; ok(2); } 0 }\n' > "$STG/s24_hover.own"
lsp_expect "s24_hover" "$STG/s24_hover.own" '[["h",1,3],["h",2,3],["h",3,18],["h",3,27]]' "DIAG 
H may : function 'may'

May fail.
H ok : function 'ok'
H may : function 'may'

May fail.
H ok : function 'ok'"
for prog in "move_money|1 0 0 40 90 0" "parse|5 5 0" "try_nested|0 0 1 2 0"; do
  own24_freed "${prog%%|*}" "${prog#*|}" "$(sed 1d "examples/own/m0_failure/${prog%%|*}.own" | tr '|' '@')"; done
got="$(python3 -I tests/own_undo_random.py --langwb "$LANGWB" --seed 1 --programs 8 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s24_undo_random]: $got" >&2; FAIL=$((FAIL + 1)); }
# M5: `?` inside an expression. The parts run in order, each once, and one that
# fails drops what those before it made.
while IFS='|' read -r name want prog; do own24_freed "in_$name" "$want" "$OWN24_UNDO"$'\n'"$prog"; done <<'OWN'
ctor|3 0|fn mv(k) { may(k)?; k } type R = R(h, t); fn f(n) { let r = R(mv(n)?, mv(1)?); r.h + r.t } fn main() { try { let r = f(2)?; } then { println(r); } 0 }
ctor_list|4 0|fn mv(k) { may(k)?; k } fn f(n) { let r = Cons(mv(n)?, Cons(mv(2)?, Nil)); match r { Nil => 0, Cons(a, b) => a + len(b) } } fn main() { try { let r = f(3)?; } then { println(r); } 0 }
deep|6 0|fn mv(k) { may(k)?; k } fn f(n) { mv(mv(mv(n)? + 1)? + mv(1)?)? + 2 } fn main() { try { let r = f(2)?; } then { println(r); } 0 }
drops|107 3 0|fn mv(k) { may(k)?; k } fn mk(k) { mv(k)?; File(k) } fn g(x, a) { a + 1 } fn f(n) { let r = g(File(7), mv(n)?); r } fn main() { let r = 0; try { r = f(2)?; } println(r); 0 }
rd|109 9 109 5 0|fn mv(k) { may(k)?; k } fn mk(k) { mv(k)?; File(k) } fn main() { try { let a = mk(9)?.k + 0; } then { println(a); } try { let b = mk(9)?.k; } then { println(5); } 0 }
lent_name|2 4 0|fn mv(k) { may(k)?; k } fn rd(x, a) { x.n + a } fn f(x, n) { rd(x, mv(n)?) + x.n - 0 } fn main() { let a = Acct("a", 1); println(2); try { let r = f(&a, 2)?; } then { println(r); } 0 }
moved_name|1 0|fn mv(k) { may(k)?; k } fn f(n) { let x = Acct("a", 1); let r = Cons(x, Cons(mv(n)?, Nil)); len(r) - 1 } fn main() { try { let r = f(2)?; } then { println(r); } 0 }
lend|3 1 0|fn mv(k) { may(k)?; k } fn rd(x, a) { x.n + a } fn f(n) { let x = Acct("a", 1); let r = rd(&x, mv(n)?); println2(x.n); r } fn println2(k) { 0 } fn main() { try { let r = f(2)?; } then { println(r); println(1); } 0 }
iftest|5 6 7 0|fn mv(k) { may(k)?; k } fn f(n) { if mv(n)? > 1 { 5 } else if mv(n)? == 1 { 6 } else { mv(0 - n - 1)?; 8 } } fn main() { try { let r = f(2)?; } then { println(r); } try { let r = f(1)?; } then { println(r); } try { let r = f(0)?; } then { println(r); } else { println(7); } 0 }
if1|1 2 0|fn mv(k) { may(k)?; k } fn f(n) { let r = 1; if mv(n)? > 1 { r = 2; } r } fn main() { try { let r = f(1)?; } then { println(r); } try { let r = f(2)?; } then { println(r); } 0 }
match|s7 8 9 0|fn mv(k) { may(k)?; k } fn mk(k) { mv(k)?; if k > 5 { Cons(st(k), Nil) } else { Nil } } fn f(n) { match mk(n)? { Nil => "8", Cons(a, b) => a } } fn main() { try { let r = f(7)?; } then { println(r); } try { let r = f(0)?; } then { println(r); } try { let r = f(0 - 7)?; } then { println(r); } else { println(9); } 0 }
match_arm|12 0|fn mv(k) { may(k)?; k } fn f(n) { match mv(n)? { 2 => mv(5)? + mv(7)?, _ => 0 } } fn main() { try { let r = f(2)?; } then { println(r); } 0 }
andor|1 0 1 9 0|fn mv(k) { may(k)?; k } fn b(k) { if k < 0 { fail } k > 0 } fn f(x, y) { if b(x)? and b(y)? { 1 } else { 0 } } fn g(x, y) { if b(x)? or b(y)? { 1 } else { 0 } } fn main() { try { let r = f(1, 1)?; } then { println(r); } try { let r = f(0, 0 - 1)?; } then { println(r); } try { let r = g(1, 0 - 1)?; } then { println(r); } try { let r = g(0, 0 - 1)?; } then { println(r); } else { println(9); } 0 }
not|4 0|fn mv(k) { may(k)?; k } fn b(k) { if k < 0 { fail } k > 0 } fn f(x) { if not b(x)? { 4 } else { 5 } } fn main() { try { let r = f(0)?; } then { println(r); } 0 }
setf|8 1 0|fn mv(k) { may(k)?; k } fn f(a, n) { a.n = mv(n)? + 1; a.n } fn main() { let a = Acct("a", 1); let q = 0; try { q = f(&mut a, 7)?; } println(q); let b = Acct("b", 1); try { b.n = mv(0 - 1)? + 5; } println(b.n); 0 }
assign|7 1 0|fn mv(k) { may(k)?; k } fn main() { let x = 1; let y = 1; try { x = 2 + mv(5)?; y = x + mv(0 - 1)?; } else { x = 7; } println(x); println(y); 0 }
stmt|1 0|fn mv(k) { may(k)?; k } fn g(a) { a } fn main() { try { g(mv(1)?); g(File2(mv(2)?)); } then { println(1); } 0 } type F2 = File2(k);
in_try_undo|1 a 0|fn mv(k) { may(k)?; k } fn main() { let a = Acct("a", 1); try { a.n = 5; a.name = st(mv(4)?); let z = 1 + mv(0 - 1)?; } then { println(z); } println(a.n); println(a.name); 0 }
closure|9 1 0|fn mv(k) { may(k)?; k } fn main() { let x = 1; let g = @k@ { x = x + 1; mv(k)? + 2 }; try { let r = g(mv(7)?)? + 0; } then { println(r); } try { let r = 1 + g(0 - 1)?; } then { println(r); } else { println(x - 1); } 0 }
clo_arg|6 0|fn mv(k) { may(k)?; k } fn ap(f, k) { f(k)? + 1 } fn main() { try { let r = ap(@k@ mv(k)? + 1, mv(4)?)?; } then { println(r); } 0 }
ref_fresh|107 7 0|fn mv(k) { may(k)?; k } fn mk(k) { mv(k)?; File(k) } fn rd(x) { x.k } fn main() { let r = 0; try { r = rd(&mk(7)?); } println(r); 0 }
nested_fail_drop|104 103 1 0|fn mv(k) { may(k)?; k } fn two(a, b, c) { 0 } fn main() { try { let r = two(File(3), File(4), mv(0 - 1)?); } then { println(r); } else { println(1); } 0 }
own_moved_fail|105 1 0|fn mv(k) { may(k)?; k } fn two(a, c) { drop(a); 0 } fn f(k) { let a = File(5); two(a, mv(k)?) } fn main() { try { let r = f(0 - 1)?; } then { println(r); } else { println(1); } 0 }
paren|9 0|fn mv(k) { may(k)?; k } fn f(n) { (mv(n)? + 1) * (mv(n)? + 1) } fn main() { try { let r = f(2)?; } then { println(r); } 0 }
other_field|4 0|fn mv(k) { may(k)?; k } fn f(a, n) { a.n + mv(n + a.n)? } fn main() { let a = Acct("a", 1); try { let r = f(&a, 2)?; } then { println(r); } 0 }
strs|xs2 0|fn mv(k) { may(k)?; k } fn sm(k) { mv(k)?; st(k) } fn f(s, k) { str_concat(s, sm(k)?) } fn main() { let s = "x"; try { let r = f(s, 2)?; } then { println(r); } 0 }
mvfail|101 1 101 0 101 1 9 0|fn mv(k) { may(k)?; k } fn fin(f) { drop(f) } fn g(a, b) { fin(a); b } fn f(n) { g(File(1), mv(n)?) } fn main() { let i = 0 - 1; while i < 2 { try { let r = f(i)?; } then { println(r); } else { println(1); } i = i + 1; } println(9); 0 }
mvfail2|102 101 1 0|fn mv(k) { may(k)?; k } fn g(a, c, b) { drop(a); drop(c); b } fn f(n) { g(File(1), File(2), mv(n)?) } fn main() { try { let r = f(0 - 1)?; } then { println(r); } else { println(1); } 0 }
mvctor|101 1 0|fn mv(k) { may(k)?; k } fn f(n) { let l = Cons(File(1), Cons(mv(n)?, Nil)); 0 } fn main() { try { let r = f(0 - 1)?; } then { println(r); } else { println(1); } 0 }
mvstr|1 s3 0|fn mv(k) { may(k)?; st(k) } fn f(n) { Cons(st(4), Cons(mv(n)?, Nil)) } fn main() { try { let r = f(0 - 1)?; } else { println(1); } try { let l = f(3)?; } then { match l { Nil => 0, Cons(a, b) => { match b { Nil => 0, Cons(c, d) => { println(c); 0 } } } } } 0 }
sib|3 4 0|fn mv(k) { may(k)?; k } type W = W(v, n); fn rd(x) { may(x.n)?; x.n } fn main() { let w = W(Acct("a", 1), 2); try { let r = w.n + rd(w.v)?; } then { println(r); } try { let r = w.n + mv(w.n)?; } then { println(r); } 0 }
refok|2 0|fn rd(x) { may(x.n)?; x.n } fn main() { let a = Acct("a", 1); try { let r = a.n + rd(&a)?; } then { println(r); } 0 }
order1|1234 10 0|fn lg(a, k) { a.n = a.n * 10 + k; k } fn lq(a, k) { a.n = a.n * 10 + k; may(k)?; k } fn g(a, b, c, d) { a + b + c + d } fn main() { let a = Acct("a", 0); let q = 0; try { q = g(lg(a, 1), lq(a, 2)?, lg(a, 3), lq(a, 4)?); } println(a.n); println(q); 0 }
order2|0 0 0|fn lg(a, k) { a.n = a.n * 10 + k; k } fn lq(a, k) { a.n = a.n * 10 + k; may(3 - k)?; k } fn g(a, b, c, d) { a + b + c + d } fn main() { let a = Acct("a", 0); let q = 0; try { q = g(lg(a, 1), lq(a, 2)?, lg(a, 3), lq(a, 4)?); } println(a.n); println(q); 0 }
binmix|57 0|fn mv(k) { may(k)?; k } fn main() { try { let r = 2 + mv(3)? * (4 + mv(7)?) + 22 * mv(1)?; } then { println(r); } 0 }
str_args|abc abc 0|fn cat(a, b) { str_concat(a, b) } fn sm(s) { may(1)?; s } fn f(s) { cat(s, cat("b", sm("c")?)) } fn main() { let s = "a"; try { let r = f(s)?; } then { println(r); println(str_concat(s, "bc")); } 0 }
field_move|1 a 0|type W = W(v, n); fn mv(k) { may(k)?; k } fn f(w, k) { Acct(w.v, mv(k)?) } fn main() { let w = W("a", 1); try { let r = f(w, 1)?; } then { println(r.n); println(r.name); } 0 }
clo_op|15 0|fn ap(k, f) { f(k) } fn mv(k) { may(k)?; k } fn main() { let y = 10; try { let r = ap(mv(5)?, @k@ k + y); } then { println(r); } 0 }
fnval|6 0|fn pick(k) { may(k)?; @x@ x + 1 } fn main() { try { let r = pick(1)?(5); } then { println(r); } 0 }
OWN
while IFS='|' read -r name want prog; do
  expect_error "s24_in_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_UNDO" "$prog" | tr '@' '|')" "$want"
done <<'OWN'
chg_mut|may change 'a.n'|fn mv(k) { may(k)?; k } fn bump(x) { x.n = x.n + 1; mv(x.n)? } fn main() { let a = Acct("a", 1); try { let r = a.n + bump(&mut a)?; } then { println(r); } 0 }
chg_assign|may change 'x'|fn mv(k) { may(k)?; k } fn g(a, b) { a + b } fn main() { let x = 1; try { let r = g(x, { x = 5; mv(1)? }); } then { println(r); } 0 }
chg_implicit|may change 'a.n'|fn mv(k) { may(k)?; k } fn bump(x) { x.n = x.n + 1; mv(x.n)? } fn main() { let a = Acct("a", 1); try { let r = a.n + bump(a)?; } then { println(r); } 0 }
chg_clo|may change 'x'|fn mv(k) { may(k)?; k } fn main() { let x = 1; let g = @k@ { x = x + k; mv(x)? }; try { let r = x + g(2)?; } then { println(r); } 0 }
chg_fn|may change 'x'|fn mv(k) { may(k)?; k } fn main() { let x = 1; fn g(k) { x = x + k; mv(x)? } try { let r = x + g(2)?; } then { println(r); } 0 }
chg_lend|may change 'a'|fn mv(k) { may(k)?; k } fn bump(x) { x.n = x.n + 1; mv(x.n)? } fn rd(x, k) { x.n + k } fn main() { let a = Acct("a", 1); try { let r = rd(&a, bump(&mut a)?); } then { println(r); } 0 }
fail_in|a 'fail' inside an expression|fn mv(k) { may(k)?; k } fn f(n) { 1 + fail } fn main() { try { let r = f(2)?; } then { println(r); } 0 }
must|rule 13|fn mv(k) { may(k)?; k } must File by fin; fn fin(f) { drop(f) } fn g(a, b) { fin(a); b } fn f(n) { g(File(1), mv(n)?) } fn main() { try { let r = f(2)?; } then { println(r); } 0 }
deep_set|may change 'w.v.n'|type W = W(v, n); fn mv(k) { may(k)?; k } fn main() { let w = W(Acct("a", 1), 1); let g = @k@ { w.v.n = k; mv(k)? }; try { let r = w.v.n + g(2)?; } then { println(r); } 0 }
eaten|was moved|fn eat(a) { drop(a); may(1)?; 1 } fn g(a, b) { b } fn main() { let x = File(1); try { let r = g(x, eat(x)?); } then { println(r); } 0 }
lend_twice|rule 4|fn bump(x) { x.n = x.n + 1; may(x.n)?; x.n } fn rd(x, k) { x.n + k } fn main() { let a = Acct("a", 1); try { let t = &a; let r = rd(t, bump(&mut a)?); } then { println(r); } 0 }
prefix|may change 'w.v.n'|type W = W(v, n); fn bump(x) { x.n = x.n + 1; may(x.n)?; x.n } fn main() { let w = W(Acct("a", 1), 1); try { let r = w.v.n + bump(w.v)?; } then { println(r); } 0 }
lent_field|may change 'a.n'|fn bump(x) { x.n = x.n + 1; may(x.n)?; x.n } fn rd(x, k) { x + k } fn main() { let a = Acct("a", 1); try { let r = rd(&a.n, bump(a)?); } then { println(r); } 0 }
OWN
own24_freed "in_calc" "17 11 -1 0 3 3 0" "$(sed 1d examples/own/m0_failure/calc.own | tr '|' '@')"
# FV-19, FV-20: a variable moved, then assigned on one path or in a loop, is
# dropped at its end, and once. FV-22: a shared value that was in a field which
# holds a number in another value of its type is released.
OWN24_AGAIN="$OWN24_UNDO"$'\n'"type Res = Ok(v) @ Bad;
type Rj = Oj(v) @ Bj;
fn sum(l) { match l { Nil => 0, Cons(h, t) => h + sum(t) } }
fn mw(k) { if k < 0 { Bad } else { Ok(k) } }
fn mv(k) { may(k)?; k }
"
while IFS='|' read -r name want prog; do own24_freed "again_$name" "$want" "$OWN24_AGAIN"$'\n'"$prog"; done <<'OWN'
k1|107 108 107 0|fn f(k) { let l = File(7); drop(l); if k == 1 { l = File(8); } 0 } fn main() { f(1); f(2); 0 }
k3|3 0|fn f(k) { let l = Cons(7, Nil); drop(l); if k == 1 { l = Cons(3, Nil); println(sum(&l)); } 0 } fn main() { f(1); f(2); 0 }
k6|107 108 108 107 0|fn f(k) { let l = File(7); drop(l); while k > 0 { l = File(8); k = k - 1; } 0 } fn main() { f(2); f(0); 0 }
k7|107 108 107 107 109 0|fn f(k) { let l = File(7); drop(l); match k { 1 => { l = File(8); 0 }, 2 => 0, _ => { l = File(9); 0 } }; 0 } fn main() { f(1); f(2); f(3); 0 }
k8|107 109 1 107 108 109 2 107 108 109 0|fn f(c, d) { let l = File(7); drop(l); if c == 1 { l = File(8); if d == 1 { drop(l); } } l = File(9); 0 } fn main() { f(0, 0); println(1); f(1, 0); println(2); f(1, 1); 0 }
k9|107 1 107 108 108 2 107 108 108 0|fn f(c, d) { let l = File(7); drop(l); while c > 0 { l = File(8); if d == 1 { drop(l); } c = c - 1; } 0 } fn main() { f(0, 0); println(1); f(2, 0); println(2); f(2, 1); 0 }
ka|107 1 107 108 2 107 0|fn f(c, d) { let l = File(7); drop(l); while c > 0 { if d == c { l = File(8); } c = c - 1; } 0 } fn main() { f(0, 0); println(1); f(3, 2); println(2); f(1, 9); 0 }
kc|107 1 107 102 122 101 121 0|fn f(c) { let l = File(7); drop(l); while c > 0 { l = File(c); drop(l); l = File(c + 20); c = c - 1; } 0 } fn main() { f(0); println(1); f(2); 0 }
kd|7 2 1 7 0|fn f(c) { let l = Cons(7, Nil); let z = l; while c > 0 { l = Cons(c, Nil); println(sum(&l)); c = c - 1; } sum(&z) } fn main() { println(f(0)); println(f(2)); 0 }
ja|107 108 1 0|fn f(k) { let l = File(7); match (match mw(k) { Ok(p) => Ok(Cons(p, l)), Bad => Bad }) { Ok(v) => { drop(v); l = File(8); Ok(1) }, Bad => Bad } } fn main() { match f(1) { Ok(v) => println(v), Bad => 0 }; 0 }
y1|2 0|fn mk(k) { if k < 0 { Bad } else { Ok(Cons(k, Nil)) } } fn f(k) { match mk(k) { Bad => Bad, Ok(z) => { let y = z; Ok(sum(&z) + sum(&y)) } } } fn main() { match f(1) { Bad => 0, Ok(v) => println(v) }; 0 }
y3|1 2 0|fn main() { let a = Ok(1); let b = Ok(Cons(1, Nil)); match a { Ok(v) => println(v), Bad => 0 }; match b { Ok(z) => { let y = z; println(sum(&z) + sum(&y)); 0 }, Bad => 0 }; 0 }
z3|4 1 2 2 0|fn main() { let a = Ok(1); let q = Cons(2, Nil); let q2 = q; let b = Ok(q); let c = b; println(sum(&q) + sum(&q2)); match a { Ok(v) => println(v), Bad => 0 }; match c { Ok(v) => println(sum(&v)), Bad => 0 }; match b { Ok(v) => println(sum(&v)), Bad => 0 }; 0 }
z4|4 1 5 0|fn main() { let a = Ok(1); let q = Cons(2, Nil); let q2 = q; let b = Ok(q); b = Ok(Cons(3, q)); println(sum(&q) + sum(&q2)); match a { Ok(v) => println(v), Bad => 0 }; match &b { Ok(v) => println(sum(&v)), Bad => 0 }; 0 }
z5|2 3 103 1 0|fn main() { let a = Ok(1); let b = Ok(File(3)); let c = Ok(Cons(1, Nil)); match c { Ok(z) => { let y = z; println(sum(&z) + sum(&y)); 0 }, Bad => 0 }; match b { Ok(f) => { println(f.k); 0 }, Bad => 0 }; match a { Ok(v) => println(v), Bad => 0 }; 0 }
zb|1 2 1 0|fn main() { let a = Ok(1); let b = Ok(Cons(1, Nil)); match &b { Ok(z) => { println(sum(&z)); 0 }, Bad => 0 }; match b { Ok(z) => { let y = z; println(sum(&z) + sum(&y)); 0 }, Bad => 0 }; match a { Ok(v) => println(v), Bad => 0 }; 0 }
q1|8 0|fn f(k) { let l = Cons(7, Nil); l = { let p = mv(k)?; Cons(p, l) }; sum(&l) } fn main() { try { let r = f(1)?; } then { println(r); } 0 }
v1|1 0|fn mk(k) { may(k)?; Cons(k, Nil) } fn main() { let l = Cons(7, Nil); try { l = mk(1)?; } println(sum(&l)); 0 }
v8|1 0|fn mk(k) { may(k)?; Cons(k, Nil) } fn main() { let l = Nil; try { l = mk(1)?; may(0 - 1)?; } println(1); 0 }
w3|1 0|fn mk(k) { may(k)?; Cons(k, Nil) } fn f(k) { let l = Cons(5, Nil); let q = l; let z = mk(k)?; l = z; sum(&l) + sum(&q) + sum(&z) } fn main() { try { let r = f(1)?; } println(1); 0 }
OWN
expect_error "s24_again_must_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_UNDO" 'must File by fin; fn fin(f) { drop(f) } fn f(k) { let l = File(7); fin(l); if k == 1 { l = File(8); } 0 } fn main() { f(1); 0 }' | tr '@' '|')" "rule 13"
# FV-21: a closure that assigns a variable which may be moved when it is called
# drops the old value by the variable's flag. FV-23: one that only assigns a
# variable borrows it, as `&mut` does. A closure leaves a value in it.
while IFS='|' read -r name want prog; do own24_freed "cset_$name" "$want" "$OWN24_UNDO"$'\n'"fn ap(f) { f(8) }"$'\n'"$prog"; done <<'OWN'
twice|109 108 107 0|fn main() { let l = File(9); drop(l); let g = @k@ { l = File(k); 0 }; g(8); g(7); 0 }
uncalled|109 0|fn main() { let l = File(9); drop(l); let g = @k@ { l = File(k); 0 }; 0 }
onepath|109 108 0|fn main() { let l = File(9); if len(Nil) == 0 { drop(l); 0 } else { 0 }; let g = @k@ { l = File(k); 0 }; g(8); 0 }
otherpath|109 108 0|fn main() { let l = File(9); if len(Nil) == 1 { drop(l); 0 } else { 0 }; let g = @k@ { l = File(k); 0 }; g(8); 0 }
param|109 108 1 0|fn f(l) { drop(l); let g = @k@ { l = File(k); 0 }; g(8); 0 } fn main() { f(File(9)); println(1); 0 }
list|1 0 0|fn eat(x) { println(len(x)); 0 } fn main() { let l = Cons(1, Nil); eat(l); let g = @k@ { l = Cons(k, Nil); 0 }; g(8); println(0); 0 }
callif|109 1 108 0|fn main() { let l = File(9); drop(l); let g = @k@ { l = File(k); 0 }; if len(Nil) == 0 { g(8); 0 } else { 0 }; println(1); 0 }
inloop|109 100 101 0|fn main() { let l = File(9); drop(l); let g = @k@ { l = File(k); 0 }; let i = 0; while i < 2 { g(i); i = i + 1 }; 0 }
made_in_loop|109 100 120 101 121 0|fn main() { let i = 0; let l = File(9); while i < 2 { drop(l); let g = @k@ { l = File(k); 0 }; g(i); l = File(20 + i); i = i + 1 }; 0 }
arg|109 108 0|fn main() { let l = File(9); drop(l); ap(@k@ { l = File(k); 0 }); 0 }
fn|109 108 0|fn main() { let l = File(9); drop(l); fn g(k) { l = File(k); } g(8); 0 }
nested|109 108 107 0|fn main() { let l = File(9); drop(l); let g = @k@ { let h = @j@ { l = File(j); 0 }; h(k); 0 }; g(8); g(7); 0 }
moves_in|109 101 111 102 112 0|fn main() { let l = File(9); let g = @k@ { drop(l); let h = @j@ { l = File(j); 0 }; h(k); l = File(k + 10); 0 }; g(1); g(2); 0 }
again|109 108 7 107 0|fn main() { let l = File(9); drop(l); let g = @k@ { l = File(k); 0 }; g(8); l = File(7); println(l.k); 0 }
undo|109 0 103 104 0|fn main() { let l = File(9); drop(l); let g = @k@ { l = File(k); 0 }; g(3); let r = try { may(0 - 1)?; 1 } else { 2 }; println(r); g(4); 0 }
number|1 0|fn mk() { let l = 1; @k@ { l = k; 0 } } fn main() { let g = mk(); g(8); println(1); 0 }
OWN
while IFS='|' read -r name want prog; do expect_error "s24_cset_${name}_bad" "$(printf '#lang own\n%s\nfn ap(f) { f(8) }\n%s\n' "$OWN24_UNDO" "$prog" | tr '@' '|')" "$want"; done <<'OWN'
leaves|the closure leaves 'l' moved, and its variable is outside the closure: assign it again before the closure ends, or use a local|fn main() { let l = File(9); let g = @k@ { l = File(k); drop(l); 0 }; g(8); 0 }
read_moved|'l' was dropped at|fn main() { let l = File(9); drop(l); let g = @k@ { if k == 1 { l = File(k); 0 } else { 0 }; println(l.k); 0 }; g(8); 0 }
borrow|can't use 'l' while 'g' borrows it mutably (rule 4)|fn main() { let l = File(9); let g = @k@ { l = File(k); 0 }; let r = &l; g(8); println(r.k); 0 }
borrowed|can't lend 'l' mutably while 'r' borrows it (rule 4)|fn main() { let l = File(9); let r = &l; let g = @k@ { l = File(k); 0 }; g(8); println(r.k); 0 }
part|can't use 'l' while 'g' borrows it mutably (rule 4)|fn main() { let l = Cons(File(9), Nil); let g = @k@ { l = Nil; 0 }; match &l { Nil => 0, Cons(h, t) => { g(8); println(h.k); 0 } } }
between|can't lend 'l' while 'g' borrows it mutably (rule 4)|fn main() { let l = Cons(1, Nil); let g = @k@ { l = Cons(k, l); 0 }; g(5); println(len(&l)); g(5); 0 }
between_field|can't use 'a.n' while 'g' borrows 'a' mutably (rule 4)|fn main() { let a = Acct("a", 1); let g = @k@ { a = Acct("b", k); 0 }; g(5); println(a.n); g(6); 0 }
string|can't lend 'l' mutably while 'r' borrows it (rule 4)|fn main() { let l = st(1); let r = &l; let g = @k@ { l = st(k); 0 }; g(8); println(r); 0 }
move|can't use 'l' while 'g' borrows it mutably (rule 4)|fn main() { let l = File(9); let g = @k@ { l = File(k); 0 }; drop(l); g(8); 0 }
returned|a closure that borrows 'l' can't be returned (rule 3)|fn mk() { let l = File(9); @k@ { l = File(k); 0 } } fn main() { let g = mk(); g(8); 0 }
OWN
# FV-24: a local `fn` that captures is a closure: it borrows or takes what it
# names. FV-25: a closure in a call, against the call's other arguments. FV-26:
# a variable a closure took is not assigned while the closure may be called.
OWN24_LFN="$OWN24_UNDO"$'\n'"type Bx = Bx(f);
fn ap(f) { f(1) } fn id(f) { f }
fn two(f, a) { f(1); println(a.k); 0 } fn owt(a, f) { f(1); println(a.k); 0 }
fn hd(a) { &a.items }"
while IFS='|' read -r name want prog; do own24_freed "lfn_$name" "$want" "$OWN24_LFN"$'\n'"$prog"; done <<'OWN'
takes|109 1 0|fn main() { let l = File(9); fn g(k) { drop(l); 0 } g(8); println(1); 0 }
uncalled|1 109 0|fn main() { let l = File(9); fn g(k) { drop(l); 0 } println(1); 0 }
one_path|109 9 109 0|fn f(c) { let l = File(9); fn g(k) { println(l.k); drop(l); 0 } if c == 1 { g(2); 0 } else { 0 } } fn main() { f(0); f(1); 0 }
made_one_path|109 6 5 109 109 5 0|fn f(c, d) { let l = File(9); if c == 1 { fn g(k) { drop(l); 0 } if d == 1 { g(2); 0 } else { println(6); 0 }; println(5); 0 } else { 0 } } fn main() { f(0, 1); f(1, 0); f(1, 1); 0 }
passed|9 109 1 0|fn main() { let l = File(9); fn g(k) { println(l.k); drop(l); 0 } ap(g); println(1); 0 }
returned|109 0|fn mk() { let l = File(9); fn g(k) { drop(l); 0 } g } fn main() { let g = mk(); g(2); 0 }
lent|9 9 109 0|fn main() { let l = File(9); fn g(k) { println(l.k); 0 } ap(g); println(l.k); 0 }
calls_itself|9 9 109 0|fn main() { let l = File(9); fn g(k) { if k == 0 { println(l.k); 0 } else { g(k - 1) } } g(3); println(l.k); 0 }
sets_itself|109 103 102 1 101 0|fn main() { let l = File(9); fn g(k) { if k == 0 { 0 } else { l = File(k); g(k - 1) } } g(3); println(l.k); 0 }
calls_other|9 9 9 109 0|fn main() { let l = File(9); fn g(k) { println(l.k); 0 } fn h(k) { g(k); 0 } h(3); println(l.k); h(4); 0 }
two_types|109 3 104 a 4 104 0|fn main() { let l = File(9); fn g(x) { l = File(4); println(x); 0 } g(3); g("a"); println(l.k); 0 }
list|2 0|fn main() { let l = Cons(1, Nil); fn g(k) { Cons(k, l) } let z = g(3); println(len(z)); 0 }
arg_reads|9 9 9 109 0|fn main() { let l = File(9); two(@k@ { println(l.k); 0 }, &l); println(l.k); 0 }
again|9 109 105 0|fn main() { let l = File(9); let t = @k@ { println(l.k); drop(l); 0 }; t(1); l = File(5); 0 }
again_loop|9 109 0 100 101 0|fn main() { let l = File(9); let i = 0; while i < 2 { let t = @k@ { println(l.k); drop(l); 0 }; t(1); l = File(i); i = i + 1 }; 0 }
OWN
while IFS='|' read -r name want prog; do expect_error "s24_lfn_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_LFN" "$prog" | tr '@' '|')" "$want"; done <<'OWN'
borrowed|can't lend 'l' mutably while 'r' borrows it (rule 4)|fn main() { let l = File(9); let r = &l; fn g(k) { l = File(k); } g(8); println(r.k); 0 }
between|can't use 'a.n' while 'w' borrows 'a' mutably (rule 4)|fn main() { let a = Acct("x", 1); fn w(k) { a.n = k; } w(5); println(a.n); w(5); println(a.n); 0 }
borrow|can't use 'l' while 'g' borrows it mutably (rule 4)|fn main() { let l = File(9); fn g(k) { l = File(k); } let r = &l; g(8); println(r.k); 0 }
moved|can't move 'l' while 'g' borrows it (rule 4)|fn main() { let l = File(9); fn g(k) { println(l.k); 0 } drop(l); g(8); 0 }
took|'l' was moved into the closure|fn main() { let l = File(9); fn g(k) { drop(l); 0 } g(8); println(l.k); 0 }
returned|a borrow of a local can't be returned (rule 3): 'g' is one|fn mk() { let l = File(9); fn g(k) { println(l.k); 0 } g } fn main() { let g = mk(); g(8); 0 }
stored|a borrow can't be stored in a new object (rule 3)|fn mk() { let l = File(9); fn g(k) { println(l.k); 0 } Bx(g) } fn main() { let b = mk(); let f = b.f; f(1); 0 }
through|can't use 'l' while 'h' borrows it mutably (rule 4)|fn main() { let l = File(9); let g = @k@ { l = File(k); 0 }; let h = @k@ { g(k); 0 }; let r = &l; h(3); println(r.k); 0 }
through_moved|can't move 'l' while 'h' borrows it (rule 4)|fn main() { let l = File(9); let g = @k@ { println(l.k); 0 }; let h = @k@ { g(k); 0 }; drop(l); h(3); 0 }
through_returned|a closure that has 'g', a borrow of a local, can't be returned (rule 3)|fn mk() { let l = File(9); let g = @k@ { println(l.k); 0 }; @k@ { g(k); 0 } } fn main() { let h = mk(); h(3); 0 }
arg_after|this closure changes 'l', and argument 2 of the same call borrows it (rule 4)|fn main() { let l = File(9); two(@k@ { l = File(k); 0 }, &l); 0 }
arg_before|this closure changes 'l', and argument 1 of the same call borrows it (rule 4)|fn main() { let l = File(9); owt(&l, @k@ { l = File(k); 0 }); 0 }
arg_bare|this closure changes 'l', and argument 1 of the same call borrows it (rule 4)|fn main() { let l = File(9); owt(l, @k@ { l = File(k); 0 }); 0 }
arg_name|this closure changes 'l', and argument 1 of the same call borrows it (rule 4)|fn main() { let l = File(9); let r = &l; owt(r, @k@ { l = File(k); 0 }); 0 }
arg_part|this closure changes 'l', and argument 1 of the same call borrows it (rule 4)|fn main() { let l = Stack(File(9), 1); owt(&l.items, @k@ { l.items = File(k); 0 }); 0 }
arg_call|this closure changes 'l', and argument 1 of the same call borrows it (rule 4)|fn main() { let l = Stack(File(9), 1); owt(hd(&l), @k@ { l = Stack(File(k), 2); 0 }); 0 }
arg_takes|this closure takes 'l', and argument 1 of the same call borrows it (rule 4)|fn main() { let l = File(9); owt(&l, @k@ { drop(l); 0 }); 0 }
arg_taken|this closure reads 'l', and argument 2 of the same call takes it (rule 4)|fn eat(f, a) { drop(a); f(1); 0 } fn main() { let l = File(9); eat(@k@ { println(l.k); 0 }, l); 0 }
arg_closures|this closure reads 'l', and argument 2 of the same call changes it (rule 4)|fn b(f, h) { f(1); h(2); 0 } fn main() { let l = File(9); b(@k@ { println(l.k); 0 }, @k@ { l = File(k); 0 }); 0 }
arg_string|this closure changes 's', and argument 2 of the same call borrows it (rule 4)|fn b(f, s) { f(1); println(s); 0 } fn main() { let s = st(4); b(@k@ { s = st(k); 0 }, s); 0 }
again|can't assign to 'l' here: a closure took it, and would find the new value: assign a new local instead|fn main() { let l = File(9); let t = @k@ { println(l.k); drop(l); 0 }; l = File(5); t(1); 0 }
again_other|can't assign to 'l' here: a closure took it|fn main() { let l = File(9); let t = @k@ { println(l.k); drop(l); 0 }; let g = @k@ { l = File(k); 0 }; g(5); t(1); 0 }
again_fn|can't assign to 'l' here: a closure took it|fn main() { let l = File(9); fn t(k) { println(l.k); drop(l); 0 } l = File(5); t(1); 0 }
again_name|can't assign to 'l' here: a closure took it|fn main() { let l = File(9); let t = @k@ { println(l.k); drop(l); 0 }; let h = t; l = File(5); h(1); 0 }
again_given|can't assign to 'l' here: a closure took it|fn main() { let l = File(9); let t = id(@k@ { println(l.k); drop(l); 0 }); l = File(5); t(1); 0 }
again_stored|can't assign to 'l' here: a closure took it|fn main() { let l = File(9); let b = Bx(@k@ { println(l.k); drop(l); 0 }); l = File(5); let f = b.f; f(1); 0 }
again_one_path|can't assign to 'l' here: a closure took it|fn f(c) { let l = File(9); let t = @k@ { println(l.k); drop(l); 0 }; if c == 1 { t(1); 0 } else { 0 }; l = File(5); 0 } fn main() { f(0); f(1); 0 }
OWN
# Random closures (with more: `tests/own_closure_random.py --programs 200 --seed N`).
got="$(python3 -I tests/own_closure_random.py --langwb "$LANGWB" --seed 1 --programs 16 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s24_closure_random]: $got" >&2; FAIL=$((FAIL + 1)); }
# M6a: `?` and `fail` in a loop, and in its test, leave the loop and what it is in.
while IFS='|' read -r name want prog; do own24_freed "loop_$name" "$want" "$OWN24_UNDO"$'\n'"$prog"; done <<'OWN'
stmt|321 0|fn g(k) { let t = 0; while k > 0 { may(k)?; t = t * 10 + k; k = k - 1; } t } fn main() { try { let r = g(3)?; } then { println(r); } 0 }
stmtf|9 0|fn g(k) { while k > 0 - 9 { may(k - 1)?; k = k - 1; } 77 } fn main() { try { let r = g(3)?; } then { println(r); } else { println(9); } 0 }
item|6 3 0|fn it(k) { may(k)?; k } fn sum(l) { match l { Nil => 0, Cons(h, t) => h + sum(t) } } fn rd(n) { let l = Nil; let i = 1; while i <= n { l = Cons(it(i)?, l); i = i + 1; } l } fn main() { try { let l = rd(3)?; } then { println(sum(&l)); println(len(&l)); } 0 }
itemf|7 0|fn it(k) { may(3 - k)?; k } fn rd(n) { let l = Nil; let i = 1; while i <= n { l = Cons(it(i)?, l); i = i + 1; } l } fn main() { try { let l = rd(9)?; } then { println(len(&l)); } else { println(7); } 0 }
filesl|103 102 101 7 0|fn it(k) { may(3 - k)?; File(k) } fn rd(n) { let l = Nil; let i = 1; while i <= n { l = Cons(it(i)?, l); i = i + 1; } l } fn main() { try { let l = rd(9)?; } then { println(len(&l)); } else { println(7); } 0 }
filesok|3 103 102 101 0|fn it(k) { may(3 - k)?; File(k) } fn rd(n) { let l = Nil; let i = 1; while i <= n { l = Cons(it(i)?, l); i = i + 1; } l } fn main() { try { let l = rd(3)?; } then { println(len(&l)); } else { println(7); } 0 }
nested|10 0|fn it(k) { may(9 - k)?; k } fn rd(n) { let t = 0; let i = 1; while i <= n { let j = 1; while j <= i { t = t + it(j * i)?; j = j + 1; } i = i + 1; } t } fn main() { try { let r = rd(2)?; } then { println(r + 3); } else { println(7); } 0 }
nestedf|7 0|fn it(k) { may(5 - k)?; k } fn rd(n) { let t = 0; let i = 1; while i <= n { let j = 1; while j <= i { t = t + it(j * i)?; j = j + 1; } i = i + 1; } t } fn main() { try { let r = rd(3)?; } then { println(r + 3); } else { println(7); } 0 }
test|7 2 0|fn more(k, n) { may(2 - k)?; k < n } fn rd(n) { let i = 0; while more(i, n)? { i = i + 1; } i } fn main() { try { let r = rd(9)?; } then { println(r); } else { println(7); } try { let r = rd(2)?; } then { println(r); } else { println(7); } 0 }
testand|2 7 0|fn more(k) { may(3 - k)?; true } fn rd(n) { let i = 0; while i < n and more(i)? { i = i + 1; } i } fn main() { try { let r = rd(2)?; } then { println(r); } else { println(7); } try { let r = rd(8)?; } then { println(r); } else { println(7); } 0 }
testfile|100 101 101 102 102 1 0|fn mk(k) { may(3 - k)?; File(k) } fn rd(n) { let i = 0; while mk(i)?.k < n { let f = File(i + 1); i = i + 1; } i } fn main() { try { let r = rd(2)?; } then { println(r - 1); } else { println(7); } 0 }
intry|7 1 1 0|fn it(k) { may(3 - k)?; k } fn main() { let l = Cons(1, Nil); try { let i = 1; while i <= 9 { l = Cons(it(i)?, l); i = i + 1; } } else { println(7); } println(len(&l)); println(l.head); 0 }
intryok|4 0|fn it(k) { may(3 - k)?; k } fn main() { let l = Cons(1, Nil); try { let i = 1; while i <= 3 { l = Cons(it(i)?, l); i = i + 1; } } else { println(7); } println(len(&l)); 0 }
fail|7 0|fn rd(n) { let i = 1; while i < 9 { if i > n { fail }; i = i + 1; } 0 } fn main() { try { rd(2)?; } else { println(7); } 0 }
tryin|1 9 9 0|fn it(k) { may(1 - k)?; k } fn rd(n) { let i = 1; while i <= n { try { let r = it(i)?; } then { println(r); } else { println(9); } i = i + 1; } 0 } fn main() { rd(3); 0 }
tryelse|7 0|fn it(k) { may(1 - k)?; k } fn rd(n) { let i = 1; let t = 0; while i <= n { try { let r = it(i)?; } then { t = t + r; } else { may(3 - i)?; t = t + 10; } i = i + 1; } t } fn main() { try { let r = rd(9)?; } then { println(r); } else { println(7); } 0 }
tryelse2|21 0|fn it(k) { may(1 - k)?; k } fn rd(n) { let i = 1; let t = 0; while i <= n { try { let r = it(i)?; } then { t = t + r; } else { may(3 - i)?; t = t + 10; } i = i + 1; } t } fn main() { try { let r = rd(3)?; } then { println(r); } else { println(7); } 0 }
match|3 7 0|type Tk = Num(v) @ Bad2; fn tk(k) { if k > 2 { Bad2 } else { Num(k) } } fn rd(n) { let i = 1; let t = 0; while i <= n { match tk(i) { Num(v) => { t = t + v; 0 }, Bad2 => fail }; i = i + 1; } t } fn main() { try { let r = rd(2)?; } then { println(r); } try { rd(9)?; } else { println(7); } 0 }
field|3 4 0|fn it(k) { may(k)?; k } fn rd(n) { let a = Stack(Nil, 1); while a.n <= n { a.items = Cons(it(a.n)?, a.items); a.n = a.n + 1; } a } fn main() { try { let a = rd(3)?; } then { println(len(&a.items)); println(a.n); } 0 }
fieldf|7 0|fn it(k) { may(2 - k)?; k } fn rd(n) { let a = Stack(Nil, 1); while a.n <= n { a.items = Cons(it(a.n)?, a.items); a.n = a.n + 1; } a } fn main() { try { let a = rd(3)?; } then { println(a.n); } else { println(7); } 0 }
last|0 0|fn g(k) { while k > 0 { may(k)?; k = k - 1; } } fn main() { try { let r = g(3)?; } then { println(r); } 0 }
inif|3 0|fn g(k, c) { let t = 0; if c { while k > 0 { may(k)?; t = t + 1; k = k - 1; } } t } fn main() { try { let r = g(3, true)?; } then { println(r); } 0 }
early|104 4 0|fn g(k) { let f = File(k); while k > 0 { if k == 2 { fail } k = k - 1; } 0 } fn main() { try { g(4)?; } else { println(4); } 0 }
turn|104 103 102 4 0|fn g(k) { while k > 0 { let f = File(k); if k == 2 { fail } k = k - 1; } 0 } fn main() { try { g(4)?; } else { println(4); } 0 }
strs|s1s2s3 3 0|fn it(k) { may(k)?; st(k) } fn rd(n) { let s = ""; let i = 1; while i <= n { s = str_concat(s, it(i)?); i = i + 1; } s } fn main() { try { let r = rd(3)?; } then { println(r); } println(3); 0 }
strsf|3 0|fn it(k) { may(2 - k)?; st(k) } fn rd(n) { let s = ""; let i = 1; while i <= n { s = str_concat(s, it(i)?); i = i + 1; } s } fn main() { try { let r = rd(3)?; } then { println(r); } println(3); 0 }
clo|6 0|fn rd(n) { let t = 0; let add = @k@ { may(k)?; t = t + k; 0 }; let i = 1; while i <= n { add(i)?; i = i + 1; } t } fn main() { try { let r = rd(3)?; } then { println(r); } 0 }
inclo|9 7 0|fn main() { let g = @k@ { while k > 0 - 5 { may(k - 1)?; k = k - 1; } 0 }; try { g(3)?; } else { println(9); } println(7); 0 }
lets|3 0|fn it(k) { may(k)?; k } fn rd(n) { let l = Nil; let i = 1; while i <= n { let a = it(i)?; let b = it(i + 1)?; l = Cons(a + b, l); i = i + 1; } l } fn main() { try { let l = rd(3)?; } then { println(len(&l)); } 0 }
nestop|4 0|fn it(k) { may(k)?; k } fn rd(n) { let l = Nil; let i = 1; while i <= n { l = Cons(1, Cons(it(i)?, l)); i = i + 1; } l } fn main() { try { let l = rd(2)?; } then { println(len(&l)); } 0 }
named|2 101 106 0|fn it(k) { may(k)?; File(k) } fn rd(n) { let l = Nil; let i = 1; while i <= n { let a = it(i)?; let b = it(i + 5)?; l = Cons(a, Cons(b, l)); i = i + 1; } l } fn main() { try { let l = rd(1)?; } then { println(len(&l)); } 0 }
letmv|2 0|fn it(k) { may(k)?; k } fn rd(n) { let l = Nil; let i = 1; while i <= n { let m = Cons(it(i)?, l); l = m; i = i + 1; } l } fn main() { try { let l = rd(2)?; } then { println(len(&l)); } 0 }
two2|3 0|fn a(k) { let t = 0; while k > 0 { may(k)?; t = t + 1; k = k - 1; } while t < 3 { may(t)?; t = t + 1; } t } fn main() { try { let r = a(2)?; } then { println(r); } 0 }
OWN
while IFS='|' read -r name want prog; do expect_error "s24_loop_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_UNDO" "$prog" | tr '@' '|')" "$want"; done <<'OWN'
unasked|this call of 'may' may fail: write '?' after it|fn g(k) { while k > 0 { may(k); k = k - 1; } 0 } fn main() { g(3); 0 }
main|'?' here would leave main: use a 'try'|fn main() { let k = 3; while k > 0 { may(k)?; k = k - 1; } 0 }
scope|'?' here would leave a 'scope': use a 'try' in it|fn g(k) { while k > 0 { scope { may(k)?; } k = k - 1; } 0 } fn main() { try { g(3)?; } 0 }
move|'l' is moved in a 'try'|fn main() { let l = File(1); try { let i = 0; while i < 1 { let m = l; may(i)?; i = i + 1; } } 0 }
plain|'t' was moved into 'eat' in an earlier iteration of the loop, at|fn eat(x) { drop(x); 0 } fn main() { let t = File(1); let k = 2; while k > 0 { eat(t); k = k - 1; } 0 }
OWN
own24_freed "loop_items" "12 5 -1 0 -1 0 0" "$(sed 1d examples/own/m0_failure/items.own | tr '|' '@')"
# M6b: a path that fails ends there: what it moved is not moved on the others, in
# a function, a `try` and a loop. FV-28: a loop's turn that assigns a value, then
# moves it. FV-29: a parameter only assigned where nothing gets. FV-30: a closure
# made in a loop that takes a variable from outside.
OWN24_LEAVE="$OWN24_UNDO fn eat(x) { drop(x); 0 } fn mf(k) { if k < 0 { fail } File(k) }"
while IFS='|' read -r name want prog; do own24_freed "leave_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
fnif|103 102 7 0|fn f(k) { let t = File(k); if k == 2 { eat(t); fail } eat(t); 0 } fn main() { try { f(3)?; } else { println(6); } try { f(2)?; } else { println(7); } 0 }
fnifuse|103 102 7 0|fn f(k) { let t = File(k); if k == 2 { eat(t); fail } let q = t.k; eat(t); q } fn main() { try { f(3)?; } else { println(6); } try { f(2)?; } else { println(7); } 0 }
fnlet|103 102 7 0|fn f(k) { let t = File(k); let q = if k == 2 { eat(t); fail } else { t.k }; eat(t); q } fn main() { try { f(3)?; } else { println(6); } try { f(2)?; } else { println(7); } 0 }
fnmatch|103 102 7 0|fn f(k) { let t = File(k); let q = match k { 2 => { eat(t); fail }, _ => 4 }; eat(t); q } fn main() { try { f(3)?; } else { println(6); } try { f(2)?; } else { println(7); } 0 }
zero|109 0|fn main() { let t = File(9); let k = 0; while k > 0 { t = File(k); eat(t); k = k - 1; } 0 }
zero2|109 102 101 0|fn main() { let t = File(9); let k = 2; while k > 0 { t = File(k); eat(t); k = k - 1; } 0 }
loopif|103 7 0|fn g(k) { let t = File(k); while k > 0 { if k == 2 { eat(t); fail } k = k - 1; } eat(t); 0 } fn main() { try { g(3)?; } else { println(7); } 0 }
loopif1|101 0|fn g(k) { let t = File(k); while k > 0 { if k == 2 { eat(t); fail } k = k - 1; } eat(t); 0 } fn main() { try { g(1)?; } else { println(7); } 0 }
loopuse|103 7 0|fn g(k) { let t = File(k); while k > 0 { if k == 2 { eat(t); fail } k = k - 1 + t.k * 0; } eat(t); 0 } fn main() { try { g(3)?; } else { println(7); } 0 }
loopboth|103 7 105 7 101 0|fn g(k, n) { let t = File(k); while k > 0 { if k == n { eat(t); fail } may(4 - k)?; k = k - 1; } eat(t); 0 } fn main() { try { g(3, 2)?; } else { println(7); } try { g(5, 2)?; } else { println(7); } try { g(1, 9)?; } 0 }
looptest|103 7 103 7 0|fn mr(k) { may(k - 1)?; k > 0 } fn g(k, n) { let t = File(k); while mr(k)? { if k == n { eat(t); fail } k = k - 1; } eat(t); 0 } fn main() { try { g(3, 2)?; } else { println(7); } try { g(3, 9)?; } else { println(7); } 0 }
loopnest|103 7 101 0|fn g(k, n) { let t = File(k); while k > 0 { let j = k; while j > 0 { if j == n { eat(t); fail } j = j - 1; } k = k - 1; } eat(t); 0 } fn main() { try { g(3, 2)?; } else { println(7); } try { g(1, 9)?; } else { println(7); } 0 }
loopmust|101 7 0|must File by fin; fn fin(f) { drop(f) } fn rb(f) { fin(f) } fn g(k, n) { let t = File(1); while k > 0 { if k == n { rb(t); fail } k = k - 1; } fin(t); 9 } fn main() { try { g(3, 2)?; } else { println(7); } 0 }
inner0|109 5 105 0|fn main() { let t = File(9); let k = 1; while k > 0 { let j = 0; while j > 0 { t = File(k); j = j - 1; } eat(t); k = k - 1; t = File(5); } println(5); 0 }
inlet|101 7 102 105 0|fn g(k) { let q = { let x = File(k); if k == 1 { eat(x); fail } k + x.k }; let y = File(5); eat(y); q } fn main() { try { g(1)?; } else { println(7); } try { g(2)?; } 0 }
twofail|101 7 102 7 103 0|fn g(k) { let x = File(k); if k == 1 { eat(x); fail } if k == 2 { fail } eat(x); 0 } fn main() { try { g(1)?; } else { println(7); } try { g(2)?; } else { println(7); } try { g(3)?; } 0 }
param|101 7 102 7 103 0|fn g(x) { if x.k == 1 { eat(x); fail } if x.k == 2 { fail } eat(x); 0 } fn main() { try { g(File(1))?; } else { println(7); } try { g(File(2))?; } else { println(7); } try { g(File(3))?; } 0 }
tryin|101 7 102 7 0|fn main() { let k = 1; while k < 3 { try { let x = File(k); let i = 0; while i < 3 { if i == k { eat(x); fail } i = i + 1; } eat(x); } else { println(7); } k = k + 1; } 0 }
turn2|109 102 7 0|fn g(k) { let t = File(9); while k > 0 { may(k - 2)?; t = File(k); eat(t); k = k - 1; } 0 } fn main() { try { g(2)?; } else { println(7); } 0 }
turn3|109 103 102 7 0|fn g(k) { let t = File(9); while k > 0 { eat(t); may(k - 2)?; t = File(k); k = k - 1; } 0 } fn main() { try { g(3)?; } else { println(7); } 0 }
newer|109 103 102 7 0|fn g(k) { let t = File(9); drop(t); while k > 0 { may(k - 2)?; t = File(k); k = k - 1; } 0 } fn main() { try { g(3)?; } else { println(7); } 0 }
p119|101 7 101 7 101 100 0|fn g(v1, k) { if k == 1 { eat(v1); fail } v1 = mf(k - 2)?; 0 } fn main() { try { g(File(1), 0)?; } else { println(7); } try { g(File(1), 1)?; } else { println(7); } try { g(File(1), 2)?; } else { println(7); } 0 }
p119d|101 7 100 101 0|fn g(v1, k) { v1 = mf(k - 2)?; 0 } fn main() { try { g(File(1), 0)?; } else { println(7); }  try { g(File(1), 2)?; } else { println(7); } 0 }
must_ok|7 1 0|type Tx = Tx(k); must Tx by commit, rollback; fn commit(t) { let k = t.k; drop(t); k } fn rollback(t) { let k = t.k; drop(t); k } fn g(k, n) { let t = Tx(1); while k > 0 { if k == n { rollback(t); fail } k = k - 1; } commit(t) } fn main() { try { g(3, 2)?; } else { println(7); } try { let r = g(3, 9)?; } then { println(r); } 0 }
bor1|5 7 0|type P = P(n); fn g(k) { let a = P(5); let q = &mut a; while k > 0 { if k == 2 { a.n = 9; fail } q.n = q.n + 0; k = k - 1; } q.n } fn main() { try { let r = g(1)?; } then { println(r); } try { g(3)?; } else { println(7); } 0 }
clo1|105 7 105 0|fn g(k) { let a = File(5); let h = |j| { eat(a) }; while k > 0 { if k == 2 { h(1); fail } k = k - 1; } h(1) } fn main() { try { g(3)?; } else { println(7); } try { g(1)?; } 0 }
clo2|105 7 105 0|fn g(k) { let a = File(5); while k > 0 { if k == 2 { let h = |j| { eat(a) }; h(1); fail } k = k - 1; } eat(a) } fn main() { try { g(3)?; } else { println(7); } try { g(1)?; } 0 }
clo4|105 7 105 0|fn main() { let g = |k| { let a = File(5); while k > 0 { if k == 2 { eat(a); fail } k = k - 1; } eat(a) }; try { g(3)?; } else { println(7); } try { g(1)?; } 0 }
fld1|105 7 105 0|type B = B(f, n); fn g(k) { let b = B(File(5), 1); while k > 0 { if k == 2 { eat(b); fail } k = k - 1; } eat(b) } fn main() { try { g(3)?; } else { println(7); } try { g(1)?; } 0 }
fld3|105 106 7 105 0|type B = B(f, n); fn g(k) { let b = B(File(5), 1); while k > 0 { if k == 2 { eat(b.f); b.f = File(6); fail } k = k - 1; } eat(b) } fn main() { try { g(3)?; } else { println(7); } try { g(1)?; } 0 }
mat1|105 7 105 0|type M = N @ S(v); fn g(m, k) { match m { N => 0, S(v) => { while k > 0 { if k == 2 { eat(v); fail } k = k - 1; } eat(v) } } } fn main() { try { g(S(File(5)), 3)?; } else { println(7); } try { g(S(File(5)), 1)?; } 0 }
mat3|105 7 105 0|type M = N @ S(v); fn g(m, k) { let v = match m { N => { fail }, S(v) => { if k == 2 { eat(v); fail } v } }; eat(v) } fn main() { try { g(S(File(5)), 2)?; } else { println(7); } try { g(S(File(5)), 1)?; } else { println(8); } try { g(N, 1)?; } 0 }
els|105 6 105 0|fn main() { let z = 0; while z < 2 { try { let a = File(5); let k = 3; while k > z * 3 { if k == 2 { eat(a); fail } k = k - 1; } eat(a); } else { println(6); } z = z + 1; } 0 }
elseuse|105 0|fn g(k) { let a = File(5); try { may(k)?; } else { eat(a); fail } eat(a); 0 } fn main() { try { g(0 - 1)?; } 0 }
must_ok2|7 7 1 0|type Tx = Tx(k); must Tx by commit, rollback; fn commit(t) { let k = t.k; drop(t); k } fn rollback(t) { let k = t.k; drop(t); k } fn g(k, n) { let t = Tx(1); if k == n { rollback(t); fail } let q = match k { 1 => { rollback(t); fail }, _ => k }; commit(t) } fn main() { let z = 0; while z < 3 { try { let r = g(z, 0)?; } then { println(r); } else { println(7); } z = z + 1; } 0 }
str|7 s1 0|type S = S(s); fn g(k) { let s = S(str_concat("s", int_to_str(k))); let n = k; while n > 0 { if n == 2 { let t = s; drop(t); fail } n = n - 1; } let u = s; u } fn main() { let k = 2; while k > 0 { try { let r = g(k)?; } then { println(r.s); } else { println(7); } k = k - 1; } 0 }
mat2|105 7 105 0|type M = N @ S(v); fn g(m, k) { match m { N => { fail }, w => { if k == 2 { eat(w); fail } eat(w) } } } fn main() { try { g(S(File(5)), 2)?; } else { println(7); } try { g(S(File(5)), 1)?; } 0 }
clo7|105 102 101 100 0|fn main() { let a = File(5); let k = 3; while k > 0 { let h = |j| { eat(a) }; h(1); k = k - 1; a = File(k); } 0 }
l1|101 101 0|fn ap(f) { f(1); } fn g(k) { let v = File(1); if k == 1 { ap(|j| { eat(v) }); } 0 } fn main() { let z = 0; while z < 2 { g(z); z = z + 1; } 0 }
l2|101 101 0|fn ap(f) { f(1); } fn g(k) { let v = File(1); ap(|j| { eat(v) }); 0 } fn main() { let z = 0; while z < 2 { g(z); z = z + 1; } 0 }
l3|101 101 0|fn g(k) { let v = File(1); if k == 1 { let h = |j| { eat(v) }; h(1); } 0 } fn main() { let z = 0; while z < 2 { g(z); z = z + 1; } 0 }
l4|101 101 0|fn g(k) { let v = File(1); if k == 1 { fn h(j) { eat(v) } h(1); } 0 } fn main() { let z = 0; while z < 2 { g(z); z = z + 1; } 0 }
l5|101 7 101 0|fn g(k) { let v = File(1); if k == 0 { fn h(j) { eat(v) } h(1); fail } 0 } fn main() { let z = 0; while z < 2 { try { g(z)?; } else { println(7); } z = z + 1; } 0 }
l6|101 7 101 0|fn g(k) { let v = File(1); if k == 0 { let h = |j| { eat(v) }; h(1); fail } 0 } fn main() { let z = 0; while z < 2 { try { g(z)?; } else { println(7); } z = z + 1; } 0 }
two|2 101 106 0|fn it(k) { may(k)?; File(k) } fn rd(n) { let l = Nil; let i = 1; while i <= n { l = Cons(it(i)?, Cons(it(i + 5)?, l)); i = i + 1; } l } fn main() { try { let l = rd(1)?; } then { println(len(&l)); match l { Nil => 0, Cons(a, b) => { drop(a); drop(b); 0 } }; } 0 }
OWN
while IFS='|' read -r name want prog; do expect_error "s24_leave_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_LEAVE" "$prog" | tr '@' '|')" "$want"; done <<'OWN'
must_forget|'t' may not be finished|type Tx = Tx(k); must Tx by commit, rollback; fn commit(t) { let k = t.k; drop(t); k } fn rollback(t) { let k = t.k; drop(t); k } fn g(k, n) { let t = Tx(1); while k > 0 { if k == n { fail } k = k - 1; } commit(t) } fn main() { try { g(3, 2)?; } else { println(7); } 0 }
must_forget2|'t' may not be finished|type Tx = Tx(k); must Tx by commit, rollback; fn commit(t) { let k = t.k; drop(t); k } fn rollback(t) { let k = t.k; drop(t); k } fn g(k, n) { let t = Tx(1); while k > 0 { may(k - 1)?; if k == n { rollback(t); fail } k = k - 1; } commit(t) } fn main() { try { g(3, 2)?; } else { println(7); } 0 }
must_forget3|'t' may not be finished|type Tx = Tx(k); must Tx by commit, rollback; fn commit(t) { let k = t.k; drop(t); k } fn rollback(t) { let k = t.k; drop(t); k } fn g(k, n) { let t = Tx(1); if k == n { rollback(t); fail } 0 } fn main() { try { g(3, 2)?; } else { println(7); } 0 }
bor2|can't assign to 'a.n' while 'q' borrows 'a' mutably|type P = P(n); fn g(k) { let a = P(5); let q = &mut a; while k > 0 { if k == 2 { a.n = 9; } q.n = q.n + 0; k = k - 1; } q.n } fn main() { let r = g(1); println(r); 0 }
bor3|can't move 'a' while 'q' borrows it|fn g(k) { let a = File(5); let q = &a; let n = 0; while k > 0 { if k == 2 { eat(a); n = q.k; fail } k = k - 1; } n } fn main() { try { g(3)?; } else { println(7); } 0 }
clo3|'a' was moved into the closure at|fn g(k) { let a = File(5); while k > 0 { let h = |j| { eat(a) }; h(1); may(k - 2)?; k = k - 1; } 0 } fn main() { try { g(3)?; } else { println(7); } 0 }
fld2|'b.f' is moved out and never put back|type B = B(f, n); fn g(k) { let b = B(File(5), 1); while k > 0 { if k == 2 { eat(b.f); fail } k = k - 1; } eat(b) } fn main() { try { g(3)?; } else { println(7); } try { g(1)?; } 0 }
trym|'a' is moved in a 'try'|fn main() { let a = File(5); try { let k = 3; while k > 0 { if k == 2 { eat(a); fail } k = k - 1; } } 0 }
must_loop|'t' may not be finished|type Tx = Tx(k); must Tx by commit, rollback; fn commit(t) { let k = t.k; drop(t); k } fn rollback(t) { let k = t.k; drop(t); k } fn g(k, n) { while k > 0 { let t = Tx(1); may(k - n)?; commit(t); k = k - 1; } 0 } fn main() { try { g(3, 2)?; } else { println(7); } 0 }
clo5|in an earlier iteration of the loop|fn main() { let a = File(5); let k = 3; while k > 0 { let h = |j| { eat(a) }; h(1); k = k - 1; } 0 }
clo6|in an earlier iteration of the loop|fn main() { let a = File(5); let k = 3; while k > 0 { fn h(j) { eat(a) } h(1); k = k - 1; } 0 }
clo8|in an earlier iteration of the loop|fn main() { let a = File(5); let k = 3; while k > 0 { let h = |j| { a.k }; println(h(1)); eat(a); k = k - 1; } 0 }
clo9|in an earlier iteration of the loop|fn ap(f) { f(1) } fn main() { let a = File(5); let k = 3; while k > 0 { ap(|j| { eat(a) }); k = k - 1; } 0 }
fld|'a.f' is moved out, and the loop's next turn assigns it|type B = B(f); fn main() { let a = B(File(9)); let k = 3; while k > 1 { a.f = File(k); eat(a.f); k = k - 1; } a.f = File(5); 0 }
OWN
# Random ones (with more: `tests/own_fail_random.py --programs 200 --seed N`).
got="$(python3 -I tests/own_fail_random.py --langwb "$LANGWB" --seed 1 --programs 24 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s24_fail_random]: $got" >&2; FAIL=$((FAIL + 1)); }
# FV-31, FV-32: a variable is a borrow all its life, or has a value of its own; what
# a branch lends is followed only if it is a part of what the variable borrows.
# FV-33: a must-use parameter used up, then assigned.
while IFS='|' read -r name want prog; do own24_freed "own_or_lent_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
q6|109 0|fn look(x) { x.k } fn f(p) { let l = p; look(l); 0 } fn main() { f(File(9)); 0 }
q10|109 122 123 0|fn look(x) { x.k } fn f(p) { let l = p; let g = |k| { l = File(k); 0 }; g(22); g(23); look(l); 0 } fn main() { f(File(9)); 0 }
q12|s9 s22 s23 0|fn look(x) { println(x); } fn f(p) { let l = p; look(l); l = st(22); look(l); l = st(23); look(l); 0 } fn main() { f(st(9)); 0 }
q39|122 109 0|fn look(x) { x.k } fn main() { let a = File(9); let r = &a; let q = &a; r = q; look(r); let b = File(22); look(b); 0 }
q40|122 109 0|fn look(x) { x.k } fn main() { let a = File(9); let b = File(22); let r = &a; r = &b; look(r); 0 }
w1|3 109 109 109 0|fn is(c) { match c { Nil => false, Cons(h, t) => true } } fn main() { let l = Cons(File(9), Cons(File(9), Cons(File(9), Nil))); let c = &l; let n = 0; while is(&c) { n = n + 1; c = match c { Nil => Nil, Cons(h, t) => &t }; } println(n); 0 }
z1|101 102 0|must File by eat; fn g(v, k) { eat(v); v = File(2); eat(v); 0 } fn main() { g(File(1), 0); 0 }
z2|101 102 0|must File by eat; fn g(k) { let v = File(1); eat(v); v = File(2); eat(v); 0 } fn main() { g(0); 0 }
z3|101 102 101 0|must File by eat; fn g(v, k) { eat(v); if k == 0 { v = File(2); eat(v); } 0 } fn main() { let z = 0; while z < 2 { g(File(1), z); z = z + 1; } 0 }
z4|101 102 7 101 102 0|must File by eat; fn g(v, k) { eat(v); v = File(2); if k == 0 { eat(v); fail } eat(v); 0 } fn main() { let z = 0; while z < 2 { try { g(File(1), z)?; } else { println(7); } z = z + 1; } 0 }
z5|101 7 101 102 0|must File by eat; fn g(v, k) { eat(v); if k == 0 { fail } v = File(2); eat(v); 0 } fn main() { let z = 0; while z < 2 { try { g(File(1), z)?; } else { println(7); } z = z + 1; } 0 }
z6|101 7 101 102 0|must File by eat; fn g(v, k) { if k == 0 { eat(v); fail } eat(v); v = File(2); eat(v); 0 } fn main() { let z = 0; while z < 2 { try { g(File(1), z)?; } else { println(7); } z = z + 1; } 0 }
z7|101 101 102 0|must File by eat; fn g(v, k) { if k == 0 { eat(v); } else { eat(v); v = File(2); eat(v); } 0 } fn main() { let z = 0; while z < 2 { g(File(1), z); z = z + 1; } 0 }
OWN
while IFS='|' read -r name want prog; do expect_error "s24_own_or_lent_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_LEAVE" "$prog" | tr '@' '|')" "$want"; done <<'OWN'
q1|a value of its own: it borrows|fn look(x) { x.k } fn f(p) { let l = p; look(l); l = File(22); l = File(23); 0 } fn main() { f(File(9)); 0 }
q2|a value of its own: it borrows|fn look(x) { x.k } fn f(p, c) { let l = p; look(l); if c == 1 { l = File(22); } 0 } fn main() { let z = 0; while z < 2 { f(File(9), z); z = z + 1; } 0 }
q3|a value of its own: it borrows|fn look(x) { x.k } fn f(p) { let l = p; l = File(22); look(l); 0 } fn main() { let a = File(9); f(&a); 0 }
q4|a value of its own: it borrows|fn look(x) { x.k } fn f(p) { let l = p; look(p); l = File(22); 0 } fn main() { f(File(9)); 0 }
q5|a value of its own: it borrows|fn look(x) { x.k } fn f(p) { let l = p; l = File(22); 0 } fn main() { let a = File(9); f(a); println(a.k); 0 }
q8|a value of its own: it borrows|type M = N @ S(v); fn look(x) { x.k } fn f(p) { match p { N => 0, S(v) => { look(v); v = File(22); 0 } } } fn main() { f(S(File(9))); 0 }
q9|a value of its own: it borrows|fn look(x) { x.k } fn main() { let a = File(9); let r = &a; r = File(22); look(r); 0 }
q11|a value of its own: it borrows|fn look(x) { x.k } fn f(p) { let l = p; let i = 22; while i < 24 { l = File(i); i = i + 1; } look(l); 0 } fn main() { f(File(9)); 0 }
q13|a value of its own: it borrows|fn f(p) { let l = p; println(len(&l)); l = Cons(1, Cons(2, Nil)); println(len(&l)); println(len(&p)); 0 } fn main() { f(Cons(File(9), Nil)); 0 }
q15|a value of its own: it borrows|fn look(x) { x.k } fn f(p, c) { let l = p; if c == 1 { l = File(22); } let m = l; look(m); 0 } fn main() { f(File(9), 1); 0 }
q16|a value of its own: it borrows|fn look(x) { x.k } fn f(p, c) { let l = p; let m = l; if c == 1 { m = File(22); } look(m); 0 } fn main() { let z = 1; while z > 0 - 1 { f(File(9), z); z = z - 1; } 0 }
q17|a value of its own: it borrows|fn look(x) { x.k } fn f(p, c) { let l = p; l = File(22); may(c)?; l = File(23); look(l); 0 } fn main() { let z = 0; while z > 0 - 2 { try { f(File(9), z)?; } else { println(7); } z = z - 1; } 0 }
q20|a value of its own: it borrows|fn look(x) { x.k } fn main() { let a = File(9); let b = File(8); let r = &a; r = File(22); r = &b; look(r); 0 }
q21|a value of its own: it borrows|fn look(x) { x.k } fn main() { let b = File(9); let a = File(8); let r = &a; let i = 0; while i < 4 { if i == 1 { r = File(22); } else { r = &b; } look(r); i = i + 1; } 0 }
q22|a borrow from a branch or a block, bound to a variable|fn look(x) { x.k } fn main() { let z = 0; while z < 2 { let b = File(9); let a = File(8); let r = &a; r = if z == 1 { &b } else { File(3) }; look(r); z = z + 1; } 0 }
q24|a borrow: it has a value of its own|fn look(x) { x.k } fn main() { let r = File(9); let a = File(22); r = &a; look(r); 0 }
q25|a value of its own: it borrows|fn look(x) { x.k } fn main() { let a = File(9); let r = &a; let q = r; r = File(22); look(r); look(q); 0 }
q26|a borrow: it has a value of its own|fn look(x) { x.k } fn main() { let a = File(9); let r = File(1); r = &a; r = File(22); look(r); 0 }
q27|a value of its own: it borrows|fn look(x) { x.k } fn f(p) { let l = p; l = File(22); l } fn main() { let a = File(9); let q = f(&a); look(q); 0 }
q28|a borrow from a branch or a block, bound to a variable|fn look(x) { x.k } fn main() { let z = 0; while z < 2 { let b = File(9); let r = if z == 1 { &b } else { File(3) }; look(r); z = z + 1; } 0 }
q29|a borrow from a branch or a block, bound to a variable|fn look(x) { x.k } fn main() { let z = 0; while z < 2 { let b = File(9); let a = File(8); let r = &a; r = if z == 1 { &b } else { &a }; look(r); z = z + 1; } 0 }
q30|a borrow from a branch or a block, bound to a variable|fn look(x) { x.k } fn main() { let z = 0; while z < 2 { let b = File(9); let a = File(8); let r = if z == 1 { &b } else { &a }; look(r); z = z + 1; } 0 }
q31|a borrow: it has a value of its own|fn look(x) { x.k } fn main() { let r = File(9); let a = File(22); eat(r); r = &a; look(r); 0 }
q32|a borrow: it has a value of its own|fn look(x) { x.k } fn main() { let z = 0; while z < 2 { let r = File(9); let a = File(22); if z == 1 { r = &a; } look(r); z = z + 1; } 0 }
q34|can't move 'q' into 'r'|fn look(x) { x.k } fn main() { let r = File(9); let a = File(22); let q = &a; r = q; look(r); 0 }
q35|a borrow from a branch or a block, bound to a variable|fn look(x) { x.k } fn main() { let a = File(22); let q = { let b = 1; &a }; look(q); 0 }
q37|a borrow from a branch or a block, bound to a variable|fn look(x) { x.k } fn main() { let a = File(22); let q = match a.k { 1 => &a, _ => &a }; look(q); 0 }
w2|a borrow from a branch or a block, bound to a variable|fn main() { let l = Cons(File(9), Nil); let m = Cons(File(8), Nil); let c = &l; c = match c { Nil => Nil, Cons(h, t) => &m }; println(len(&c)); 0 }
w4|a borrow from a branch or a block, bound to a variable|fn main() { let l = Cons(File(9), Nil); let c = &l; c = match c { Nil => Nil, Cons(h, t) => { let t = Cons(File(3), Nil); &t } }; println(len(&c)); 0 }
w5|can't move 'l' while 'c' borrows it|fn main() { let l = Cons(File(9), Cons(File(8), Nil)); let c = &l; c = match c { Nil => Nil, Cons(h, t) => &t }; let m = l; println(len(&c)); println(len(&m)); 0 }
w6|can't assign to 'l' while 'c' borrows it|fn main() { let l = Cons(File(9), Cons(File(8), Nil)); let c = &l; c = match c { Nil => Nil, Cons(h, t) => &t }; l = Nil; println(len(&c)); 0 }
OWN
got="$(python3 -I tests/own_fail_random.py --must --langwb "$LANGWB" --seed 1 --programs 16 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s24_fail_random_must]: $got" >&2; FAIL=$((FAIL + 1)); }
# FV-27: what a call that uses its closure up gives another call is dropped after
# it; so is a block's, an `if`'s or a `match`'s value (FV-34), and that of
# `match &f(x)` (FV-35). FV-36: a variable's box, when a call used its closure up.
while IFS='|' read -r name want prog; do own24_freed "own_made_for_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
a1|2 105 0|fn main() { let l = Cons(File(5), Nil); let r = { let g = |k| Cons(k, Nil); len(g(3)) + 1 }; println(r); 0 }
a2|2 0|fn main() { let l = Cons(1, Nil); let g = |k| Cons(k, l); println(len(g(3))); 0 }
a7|103 101 2 0|fn main() { let l = Cons(File(1), Nil); let g = |k| Cons(File(k), l); println(len(g(3))); 0 }
a9|2 0|fn main() { let l = Cons(1, Nil); let g = || Cons(3, l); println(len(g())); 0 }
n3|101 102 0|fn ap(f) { f(1) } fn main() { let x = File(1); ap(|k| { drop(x); k }); x = File(2); 0 }
n8|101 1 102 0|fn main() { let x = File(1); let g = |k| Cons(x, Nil); println(len(g(1))); x = File(2); 0 }
n9|101 102 0|fn main() { let x = File(1); let g = |k| { drop(x); k }; drop(g); x = File(2); 0 }
c1|2 0|fn main() { let l = Cons(1, Nil); let g = |k| Cons(k, l); len(g(3)); println(2); 0 }
c2|103 101 2 0|fn main() { let l = Cons(File(1), Nil); let g = |k| Cons(File(k), l); let z = len(g(3)); println(z); 0 }
c5|101 1 0|fn h(f) { len(f(3)) } fn main() { let l = Cons(File(1), Nil); let g = |k| l; println(h(g)); 0 }
c6|101 1 0|fn main() { let l = Cons(File(1), Nil); let g = |k| l; println(len(g(3))); 0 }
c7|103 101 2 0|fn main() { let l = Cons(File(1), Nil); println(len({ let g = |k| Cons(File(k), l); g(3) })); 0 }
c8|103 101 2 0|fn main() { let l = Cons(File(1), Nil); let g = |k| Cons(File(k), l); println(match &g(3) { Nil => 0, Cons(h, t) => 1 + len(t) }); 0 }
c10|101 1 0|fn main() { let f = File(1); let g = |k| Cons(f, Nil); let h = |z| len(g(z)); println(h(3)); 0 }
d1|102 101 1 0|fn h(f) { f(); Cons(File(1), Nil) } fn main() { let x = File(2); let i = 0; if i < 1 { println(len(h(|| drop(x)))); } else { i = 2; } 0 }
d3|101 1 0|fn mk(s) { |k| Cons(s, Nil) } fn main() { let g = mk(File(1)); println(len(g(3))); 0 }
d4|103 101 2 0|fn main() { let l = Cons(File(1), Nil); let g = |k| Cons(File(k), l); println(len(&g(3))); 0 }
d5|1 101 1 0|fn main() { let l = Cons(File(1), Nil); let g = |a| { println(len(a)); l }; println(len(g(Cons(4, Nil)))); 0 }
d6|105 101 1 0|fn main() { let l = Cons(File(1), Nil); let g = |a| { len(a); l }; println(len(g(&Cons(File(5), Nil)))); 0 }
d8|101 1 0|fn f(l) { let g = |k| l; len(g(3)) } fn main() { println(f(Cons(File(1), Nil))); 0 }
e1|102 101 1 0|fn main() { println(len({ let f = File(2); Cons(File(1), Nil) })); 0 }
e2|101 1 0|fn mk(k) { Cons(File(k), Nil) } fn main() { println(match &mk(1) { Nil => 0, Cons(h, t) => 1 + len(t) }); 0 }
e3|101 1 0|fn main() { let g = |k| Cons(File(k), Nil); println(match &g(1) { Nil => 0, Cons(h, t) => 1 + len(t) }); 0 }
e4|101 1 0|fn main() { println(len({ let g = |k| Cons(File(k), Nil); g(1) })); 0 }
e5|102 101 1 0|fn main() { println(len({ let f = File(2); let g = |k| { drop(f); Cons(File(k), Nil) }; g(1) })); 0 }
e6|101 1 0|fn main() { let l = Cons(File(1), Nil); println(len({ let g = |k| l; g(1) })); 0 }
e8|101 1 0|fn main() { let l = Cons(File(1), Nil); let k = len(l); println(if k > 0 { let g = |k| l; len(g(1)) } else { 5 }); 0 }
g2|101 1 0|fn main() { println(len({ 3; Cons(File(1), Nil) })); 0 }
g4|101 1 0|fn main() { let l = Cons(File(1), Nil); println(len(if str_len("a") > 0 { l } else { Nil })); 0 }
g5|101 1 0|fn main() { println(len(if str_len("a") > 0 { let z = 1; Cons(File(z), Nil) } else { Nil })); 0 }
g6|101 1 0|fn main() { let k = Cons(1, Nil); println(len(match k { Nil => Nil, Cons(h, t) => Cons(File(h), Nil) })); 0 }
m1|101 1 101 0|type R = R(l); fn main() { let r = R(Cons(File(1), Nil)); println(match &copy(&r.l) { Nil => 0, Cons(h, t) => 1 }); drop(r); 0 }
m2|1 101 0|fn first(l) { &l } fn main() { let l = Cons(File(1), Nil); println(match &first(&l) { Nil => 0, Cons(h, t) => 1 }); 0 }
m3|1 101 5 0|fn mk(k) { Cons(File(k), Nil) } fn main() { let r = match &mk(1) { Nil => 0, Cons(h, t) => { println(h.k); 5 } }; println(r); 0 }
m5|101 7 0|fn mk(k) { Acct(File(k), 7) } fn main() { let r = match &mut mk(1) { Acct(f, n) => n }; println(r); 0 }
n15|3 102 0|fn ap(f, n) { f(n) } fn main() { let x = 1; let r = ap(|k| x + k, 2); let y = File(2); x = 4; println(r); 0 }
n16|101 3 102 0|fn ap(f, n) { f(n) } fn main() { let x = File(1); println(ap(|k| { drop(x); k }, 3)); x = File(2); 0 }
p6|1 0|fn main() { let k = 1; println(match &(if k > 0 { Cons(1, Nil) } else { Nil }) { Nil => 0, Cons(h, t) => h }); 0 }
p9|3 0|fn main() { let k = 1; println(len(match Cons(k, Nil) { Nil => Nil, Cons(h, t) => Cons(st(1), Cons(st(2), Cons(st(3), t))) })); 0 }
OWN
# FV-37: a borrow, or a closure that borrows, used after what it borrows ended, by
# way of a block's value, a branch or an assignment. FV-40: an argument whose
# branches lend is not dropped after the call.
while IFS='|' read -r name want prog; do own24_freed "own_lent_on_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
r1|1 102 101 0|fn main() { let a = Cons(File(1), Nil); let b = Cons(File(2), Nil); println(len(if str_len("a") > 0 { &a } else { &b })); 0 }
r2|1 102 101 0|fn main() { let a = Cons(File(1), Nil); let b = Cons(File(2), Nil); let r = &a; let q = &b; println(len(if str_len("a") > 0 { r } else { q })); 0 }
r3|1 101 0|fn main() { let a = Cons(File(1), Cons(1, Nil)); println(len(match &a { Nil => Nil, Cons(h, t) => t })); 0 }
r9|1 101 0|fn first(l) { &l } fn main() { let a = Cons(File(1), Nil); println(len(if str_len("a") > 0 { first(&a) } else { &a })); 0 }
r10|2 0|fn main() { let s = st(1); println(str_len(if str_len("a") > 0 { &s } else { "ab" })); 0 }
r11|1 101 0|fn main() { let a = Cons(File(1), Nil); println(len(if str_len("a") > 0 { &a } else { Nil })); 0 }
r12|1 101 0|fn main() { let a = Cons(File(1), Nil); println(len({ 3; &a })); 0 }
r13|2 101 0|fn main() { let a = Cons(File(1), Nil); println(len(if str_len("a") > 0 { Cons(1, Nil) } else { Nil }) + len({ let r = &a; r })); 0 }
r19|1 1 101 0|fn main() { let a = Cons(File(1), Nil); println(len(if str_len("a") > 0 { println(len(if str_len("b") > 0 { Cons(5, Nil) } else { Nil })); &a } else { &a })); 0 }
r20|1 1 101 0|fn main() { let a = Cons(File(1), Nil); println(len(if str_len("a") > 0 { println(len(if str_len("b") > 0 { &a } else { Nil })); Cons(5, Nil) } else { Nil })); 0 }
r17|3 0|fn main() { let s = st(1); println(str_len(if str_len("a") > 0 { let t = &s; str_concat(t, "x") } else { "ab" })); 0 }
r18|2 2 0|fn main() { let k = 2; let s = st(1); while k > 0 { println(str_len({ let t = &s; t })); k = k - 1; } 0 }
r4|1 101 102 0|fn main() { let a = Cons(File(1), Cons(File(2), Nil)); println(len(match &a { Nil => Nil, Cons(h, t) => &t })); 0 }
r8|1 101 0|fn g(p) { len(if str_len("a") > 0 { p } else { p }) } fn main() { let a = Cons(File(1), Nil); println(g(&a)); 0 }
r23|1 101 0|fn g(p) { match p { Nil => 0, Cons(h, t) => len({ 3; t }) + 1 } } fn main() { let a = Cons(File(1), Nil); println(g(&a)); 0 }
r24|1 101 0|fn g(p) { match p { Nil => 0, Cons(h, t) => len(if str_len("a") > 0 { p } else { t }) } } fn main() { let a = Cons(File(1), Nil); println(g(&a)); 0 }
r26|101 1 0|fn g(p) { let k = len(if str_len("a") > 0 { p } else { Nil }); k } fn main() { println(g(Cons(File(1), Nil))); 0 }
r27|1 101 0|type R = R(l); fn main() { let a = R(Cons(File(1), Nil)); println(len(if str_len("a") > 0 { &a.l } else { &a.l })); 0 }
r28|101 1 0|fn main() { let a = Cons(File(1), Nil); println(len(if str_len("a") > 0 { a } else { Nil })); 0 }
r29|1 1 101 0|fn main() { let k = 2; let a = Cons(File(1), Nil); while k > 0 { println(len(if k > 0 { &a } else { Nil })); k = k - 1; } 0 }
h7|1 102 101 0|fn main() { let a = Cons(File(1), Nil); let b = Cons(File(2), Nil); println(len(if str_len("a") > 0 { &a } else { &b })); 0 }
h12|5 101 0|fn main() { let l = Cons(File(1), Nil); let g = { let k = 3; |j| len(l) + j + k }; println(g(1)); 0 }
h14|1 101 0|fn main() { let l = Cons(File(1), Nil); let k = { let m = { let t = &l; len(t) }; m }; println(k); 0 }
h21|2 102 1 101 0|fn main() { let a = Cons(File(1), Nil); let r = &a; if str_len("a") > 0 { let l = Cons(File(2), Cons(1, Nil)); r = &l; println(len(r)); r = &a; } else { 0 }; println(len(r)); 0 }
h24|102 1 101 0|fn main() { let f = File(2); let l = Cons(File(1), Nil); let g = { let z = 3; |k| { let n = len(l); drop(f); n } }; println(g(1)); 0 }
h25|5 0|fn main() { let r = { let n = 5; let m = &n; m }; println(r); 0 }
h26|102 2 101 0|fn main() { let l = Cons(File(1), Nil); let k = match &l { Nil => 0, Cons(h, t) => { let u = Cons(File(2), Nil); let c = &u; len(c) + 1 } }; println(k); 0 }
h27|1 0|fn main() { let g = |k| 0; { let n = 1; g = |k| n; }; println(g(0)); 0 }
k3|1 101 0|fn main() { let a = Cons(File(1), Nil); let g = |k| 0; g = |k| len(a); println(g(1)); 0 }
OWN
while IFS='|' read -r name want prog; do expect_error "s24_own_lent_on_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_LEAVE" "$prog" | tr '@' '|')" "$want"; done <<'OWN'
h1|which ends with the block (rule 3)|fn main() { let g = { let s = st(3); let h = |k| s; h }; println(g(0)); 0 }
h2|which ends with the block the closure leaves (rule 3)|fn ap(f) { f(1) } fn main() { println(ap({ let s = st(3); |k| str_concat(s, "x") })); 0 }
h3|which ends with the block the closure leaves (rule 3)|fn main() { println({ let s = st(3); |k| str_concat(s, "x") }(1)); 0 }
h4|which ends with the block (rule 3)|fn main() { println(len({ let l = Cons(File(1), Nil); &l })); 0 }
h10|which ends with the block (rule 3)|fn main() { let g = { let l = Cons(File(1), Nil); fn h(k) { len(l) + k } h }; println(g(1)); 0 }
h15|which ends with the block (rule 3)|fn main() { let r = { let l = Cons(File(1), Nil); let g = |k| len(l); let h = g; h }; println(r(1)); 0 }
h16|which ends with the block (rule 3)|fn main() { println({ let s = st(3); &s }); 0 }
f1|which ends with the block the closure leaves (rule 3)|fn main() { let g = { let s = st(3); |k| str_concat(s, "x") }; println(g(0)); 0 }
h6| ends (rule 3)|fn main() { let g = |k| 0; if str_len("a") > 0 { let l = Cons(File(1), Nil); g = |k| len(l); } else { 0 }; println(g(1)); 0 }
h17| ends (rule 3)|fn main() { let s = st(1); let r = &s; if str_len("a") > 0 { let t = st(3); r = &t; } else { 0 }; println(r); 0 }
h18| ends (rule 3)|fn main() { let a = Cons(File(1), Nil); let r = &a; { let l = Cons(File(2), Nil); let m = &l; r = m; }; println(len(r)); 0 }
k1| ends (rule 3)|fn main() { let a = Cons(File(1), Nil); let r = &a; if str_len("a") > 0 { let l = Cons(File(2), Nil); r = &l; } else { 0 }; println(len(r)); 0 }
h5|can't move 'l' while 'g' borrows it (rule 4)|fn main() { let l = Cons(File(1), Nil); let g = if str_len("a") > 0 { |k| len(l) } else { |k| 0 }; drop(l); println(g(1)); 0 }
h19|can't move 'b' while 'r' borrows it (rule 4)|fn main() { let a = Cons(File(1), Nil); let b = Cons(File(2), Nil); let r = &a; let m = &b; r = m; drop(b); println(len(r)); 0 }
k2|can't move 'a' while 'g' borrows it (rule 4)|fn main() { let a = Cons(File(1), Nil); let g = |k| 0; g = |k| len(a); drop(a); println(g(1)); 0 }
r5|one branch lends a value and another makes one|fn main() { let a = Cons(File(1), Nil); println(len(if str_len("a") > 0 { &a } else { Cons(File(2), Nil) })); 0 }
r14|one branch lends a value and another makes one|fn main() { let a = Cons(File(1), Nil); println(len(if str_len("a") > 0 { let r = &a; r } else { Cons(File(2), Nil) })); 0 }
r6|needs an owned value, not a borrow|fn main() { let a = Cons(File(1), Nil); println(eat(if str_len("a") > 0 { &a } else { &a })); 0 }
r7|a borrow can't be stored in a new object|fn main() { let a = Cons(File(1), Nil); let l = Cons(if str_len("a") > 0 { &a } else { &a }, Nil); println(len(&l)); 0 }
OWN
got="$(python3 -I tests/own_lend_random.py --langwb "$LANGWB" --seed 1 --programs 24 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s24_lend_random]: $got" >&2; FAIL=$((FAIL + 1)); }
# FV-41: what an argument borrows is borrowed until the call runs. FV-38: a borrow
# bound to a borrow holds no count. FV-39: a field read of what a block or an `if` makes.
while IFS='|' read -r name want prog; do own24_freed "own_until_call_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
v1|2 3 0|fn two(a, n) { len(a) + n } fn main() { let l = Cons(1, Cons(2, Nil)); println(two(l, eat(l))); let k = Cons(1, Nil); println(two(&k, { let j = k; len(j) + 1 })); 0 }
u4|s1x 0|fn main() { let s = st(1); println(str_concat(s, { drop(s); "x" })); 0 }
u8|4 101 0|type B = B(l, n); fn add(b, k) { b.n = b.n + k; b.n } fn main() { let b = B(Cons(File(1), Nil), 1); println(add(&mut b, add(&mut b, len(&b.l)))); 0 }
u9|3 101 0|type B = B(l, n); fn add(b, k) { b.n = b.n + k; b.n } fn main() { let b = B(Cons(File(1), Nil), 1); println(add(&mut b, len(&b.l) + b.n)); 0 }
u12|101 1 0|fn two(a, n) { a + n } fn main() { let l = Cons(File(1), Nil); println(two(len(&l), eat(l))); 0 }
v2|2 101 0|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); println(two(l, len(l))); 0 }
v5|101 2 102 0|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); let k = Cons(File(2), Cons(3, Nil)); println(two(&k, eat(l))); 0 }
v7|101 102 0 0|fn two(a, n) { len(a) + n } fn main() { let k = 2; while k > 0 { let l = Cons(File(3 - k), Nil); let q = 0; q = two(&l, k); k = k - 1; } println(0); 0 }
m1|s1 0|fn main() { let s = st(1); match &s { x => println(x) }; 0 }
m2|s1 s1 0|fn main() { let s = st(1); match &s { x => println(x) }; println(s); 0 }
m6|s1 0|type R = R(s); fn main() { let r = R(st(1)); match &r.s { x => println(x) }; 0 }
m8|s1 0|fn main() { let s = st(1); match &s { "q" => println("no"), x => println(x) }; 0 }
m11|s1 0|fn main() { let s = st(1); let x = &s; let y = x; println(y); 0 }
m13|2 3 0|fn main() { let l = Cons(1, Cons(2, Nil)); let r = &l; let y = r; println(len(y)); let k = Cons(5, l); println(len(k)); 0 }
m15|s1 s1 0|fn g(p) { let y = p; println(y); y } fn main() { let s = st(1); println(g(s)); 0 }
m16|s1 s1 0|fn g(p) { let x = &p; let y = x; println(y); y } fn main() { let s = st(1); println(g(s)); 0 }
m17|s1 0|fn main() { let k = { let s = st(1); let x = &s; let y = x; Cons(y, Nil) }; match k { Nil => 0, Cons(h, t) => println(h) }; 0 }
m18|s1 s1 0|fn main() { let s = st(1); let x = &s; let y = x; let g = |k| y; println(g(1)); println(s); 0 }
m20|s1 s1 0|fn main() { let k = 2; let s = st(1); while k > 0 { match &s { x => println(x) }; k = k - 1; } 0 }
m21|s1 0|fn main() { let s = st(1); let r = match &s { x => x }; println(r); 0 }
m22|s1 0|fn main() { let q = st(1); let x = &q; let z = "a"; if str_len("a") > 0 { let y = x; z = y; } else { 0 }; println(z); 0 }
o1|101 7 0|type Acct = Acct(f, n); fn main() { println({ let f = File(1); Acct(f, 7) }.n); 0 }
o4|101 7 0|type Acct = Acct(f, n); fn main() { println((if str_len("a") > 0 { Acct(File(1), 7) } else { Acct(File(2), 8) }).n); 0 }
o5|101 7 0|type Acct = Acct(f, n); fn main() { println({ let x = Acct(File(1), 7); x }.n); 0 }
o9|101 7 0|type Acct = Acct(f, n); fn main() { let c = 1; println((if c == 1 { let k = 7; Acct(File(1), k) } else { if c == 2 { Acct(File(2), 8) } else { Acct(File(3), 9) } }).n); 0 }
o10|101 s7 0|type Acct = Acct(f, n); fn main() { println((if str_len("a") > 0 { Acct(File(1), st(7)) } else { Acct(File(2), st(8)) }).n); 0 }
o11|103 101 7 0|type Acct = Acct(f, n); fn main() { println({ let q = File(3); Acct(File(1), 7) }.n); 0 }
o12|101 7 0|type Acct = Acct(f, n); fn main() { println({ let q = { let z = 2; Acct(File(1), 5 + z) }; q }.n); 0 }
OWN
while IFS='|' read -r name want prog; do expect_error "s24_own_until_call_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_LEAVE" "$prog" | tr '@' '|')" "$want"; done <<'OWN'
t1|before this call uses it|fn ap(f, n) { f(n) } fn main() { let l = Cons(File(1), Nil); println(ap(if str_len("a") > 0 { |k| len(l) } else { |k| 0 }, eat(l))); 0 }
t2|before this call uses it|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); println(two(if str_len("a") > 0 { &l } else { &l }, eat(l))); 0 }
t3|before this call uses it|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); println(two({ let m = &l; m }, eat(l))); 0 }
t4|before this call uses it|fn ap(f, n) { f(n) } fn main() { let l = Cons(File(1), Nil); println(ap({ let m = &l; |k| len(m) }, eat(l))); 0 }
t5|before this call uses it|fn ap(f, n) { f(n) } fn main() { let l = Cons(File(1), Nil); println(ap({ let g = |k| len(l); g }, eat(l))); 0 }
t6|before this call uses it|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); println(two(&l, eat(l))); 0 }
t7|before this call uses it|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); println(two(&l, if str_len("a") > 0 { eat(l) } else { 0 })); 0 }
t8|before this call uses it|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); println(two(&l, { drop(l); 3 })); 0 }
t9|before this call uses it|fn ap(f, n) { f(n) } fn main() { let l = Cons(File(1), Nil); println(ap(|k| len(l), { drop(l); 3 })); 0 }
t10|before this call uses it|fn first(l) { &l } fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); println(two(first(&l), eat(l))); 0 }
t12|before this call uses it|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); println(two(match &l { Nil => Nil, Cons(h, t) => &t }, eat(l))); 0 }
t14|before this call uses it|fn ap(f, n) { f(n) } fn main() { let l = Cons(File(1), Nil); let g = |k| len(l); println(ap(if str_len("a") > 0 { g } else { |k| 0 }, eat(l))); 0 }
t13|can't move 'l' while 'g' borrows it (rule 4)|fn ap(f, n) { f(n) } fn main() { let l = Cons(File(1), Nil); let g = |k| len(l); println(ap(g, eat(l))); 0 }
u1|before this call uses it|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); println(two(l, eat(l))); 0 }
u2|before this call uses it|fn two(a, b) { let n = len(a); drop(b); n } fn main() { let l = Cons(File(1), Nil); println(two(&l, l)); 0 }
u11|before this call uses it|fn two(a, n) { a.k + n } fn main() { let f = File(1); println(two(f, eat(f))); 0 }
u3|can't assign to 's' while argument 1 of the same call borrows it (rule 4)|fn main() { let s = st(1); println(str_concat(s, { s = st(2); "x" })); 0 }
u5|can't assign to 'l' while argument 1 of the same call borrows it (rule 4)|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); println(two(&l, { l = Nil; 3 })); 0 }
u6|can't move 'l' while 'r' borrows it (rule 4)|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); let r = &l; println(two(r, eat(l))); 0 }
u7|can't lend 'b' mutably while argument 1 of the same call borrows 'b.l' (rule 4)|type B = B(l); fn two(a, n) { len(a) + n } fn cut(b) { b.l = Nil; 0 } fn main() { let b = B(Cons(File(1), Nil)); println(two(&b.l, cut(&mut b))); 0 }
u10|can't assign to 'b.l' while argument 1|type B = B(l); fn two(a, n) { len(a) + n } fn main() { let b = B(Cons(File(1), Nil)); println(two(&b.l, { b.l = Nil; 1 })); 0 }
u13|can't assign to 's' while 'r' borrows it (rule 4)|fn main() { let s = st(1); let r = &s; println(str_concat(r, { s = st(2); "x" })); 0 }
u14|can't move 'l' while 'h' borrows 'l.head' (rule 4)|fn fst(l) { match l { Nil => 0, Cons(h, t) => h.k } } fn two(a, n) { a.k + n } fn main() { let l = Cons(File(1), Nil); println(match &l { Nil => 0, Cons(h, t) => two(h, eat(l)) }); 0 }
v3|can't move 'l' while argument 1|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); println(two(l, { drop(l); l = Nil; 0 })); 0 }
v4|can't assign to 'r' here: argument 1 of the same call is the borrow it holds (rule 4)|fn two(a, n) { len(a) + n } fn main() { let l = Cons(File(1), Nil); let k = Cons(File(2), Nil); let r = &l; println(two(r, { r = &k; eat(l) })); 0 }
h20|before this call uses it|fn ap(f, n) { f(n) } fn main() { let l = Cons(File(1), Nil); println(ap(if str_len("a") > 0 { |k| len(l) } else { |k| 0 }, eat(l))); 0 }
OWN
# FV-42: a closure a branch gives is freed. FV-43, FV-44: a field of a value no
# variable names, lent by a call, a branch or a block, or made there.
while IFS='|' read -r name want prog; do own24_freed "own_unnamed_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
a1|1 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); println(ap(if str_len("a") > 0 { |k| len(l) } else { |k| 0 })); 0 }
a2|1 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); println(ap(if str_len("a") > 0 { |k| len(l) } else { |k| len(l) + 1 })); 0 }
a3|1 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); println(ap({ let z = 1; |k| len(l) })); 0 }
a4|1 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); println(ap({ let m = &l; |k| len(m) })); 0 }
a5|1 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); println(ap(|k| len(l))); 0 }
a6|1 1 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); let g = |k| len(l); println(ap(if str_len("a") > 0 { g } else { |k| 0 })); println(g(0)); 0 }
a7|0 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); let g = |k| len(l); println(ap(if str_len("a") > 5 { g } else { |k| len(l) - 1 })); 0 }
a8|1 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); let g = if str_len("a") > 0 { |k| len(l) } else { |k| 0 }; println(ap(g)); 0 }
a9|1 101 0|fn main() { let l = Cons(File(1), Nil); let g = if str_len("a") > 0 { |k| len(l) } else { |k| 0 }; println(g(1)); 0 }
a10|s3x 0|fn main() { let s = st(3); let g = if str_len("a") > 0 { |k| str_concat(s, "x") } else { |k| "a" }; println(g(1)); 0 }
a11|1 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); println(ap(if str_len("a") > 5 { |k| len(l) } else { if str_len("b") > 0 { |k| len(l) } else { |k| 0 } })); 0 }
a13|1 101 0|type H = H(f); fn mk(f) { H(f) } fn main() { let l = Cons(File(1), Nil); let h = mk(if str_len("a") > 0 { |k| 1 } else { |k| 0 }); println(h.f(1)); 0 }
a14|1 1 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); let i = 2; while i > 0 { println(ap(if str_len("a") > 0 { |k| len(l) } else { |k| 0 })); i = i - 1; } 0 }
b1|0 0|fn ap(f, n) { f(0) + n } fn main() { let l = Nil; println(ap(if str_len("a") > 0 { |k| len(l) } else { |k| 0 }, 0)); l = Cons(1, Nil); 0 }
b2|3 0|fn ap(f) { f(0) } fn main() { let n = 1; println(ap(if str_len("a") > 0 { |k| n + 2 } else { |k| 0 })); n = 4; 0 }
b3|3 0|fn ap(f) { f(0) } fn main() { let n = 1; println(ap(|k| n + 2)); n = 4; 0 }
b4|3 0|fn main() { let n = 1; let g = if str_len("a") > 0 { |k| n + 2 } else { |k| 0 }; println(g(0)); n = 4; 0 }
c1|102 8 101 0|fn main() { let x = Acct(File(1), 7); println((if str_len("b") > 0 { Acct(File(2), 8) } else { &x }).n); 0 }
c2|7 101 0|fn main() { let x = Acct(File(1), 7); println((if str_len("b") > 5 { Acct(File(2), 8) } else { &x }).n); 0 }
c3|102 8 101 0|fn main() { let x = Acct(File(1), 7); println((if str_len("b") > 0 { Acct(File(2), 8) } else { x }).n); 0 }
c4|7 101 0|fn main() { let x = Acct(File(1), 7); println((if str_len("b") > 5 { &x } else { x }).n); 0 }
c5|s8 0|fn main() { let x = Acct(1, st(7)); println((if str_len("b") > 0 { Acct(2, st(8)) } else { &x }).n); 0 }
c6|102 8 101 0|fn main() { let x = Acct(File(1), 7); println({ let z = 3; if str_len("b") > 0 { Acct(File(2), 8) } else { &x } }.n); 0 }
c7|7 7 101 0|fn main() { let x = Acct(File(1), 7); println({ &x }.n); println({ let m = &x; m }.n); 0 }
c8|102 101 8 0|fn g(p) { (if str_len("b") > 0 { Acct(File(2), 8) } else { p }).n } fn main() { println(g(Acct(File(1), 7))); 0 }
a15|1 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); println(ap({ let g = |k| len(l); g })); 0 }
a16|1 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); let h = { let g = |k| len(l); g }; println(ap(h)); 0 }
a17|s3x 0|fn ap(f) { f(0) } fn main() { let s = st(3); println(ap(if str_len("a") > 0 { |k| str_concat(s, "x") } else { |k| "a" })); 0 }
a18|1 1 101 0|fn ap(f) { f(0) } fn main() { let l = Cons(File(1), Nil); let g = if str_len("a") > 0 { |k| len(l) } else { |k| 0 }; let h = g; println(h(1)); println(ap(g)); 0 }
a19|3 0|fn mk(n) { if n > 0 { |k| k + n } else { |k| k } } fn main() { let g = mk(2); println(g(1)); 0 }
a20|3 0|fn main() { let n = 2; let g = if n > 0 { |k| k + n } else { |k| k }; let h = Cons(g, Nil); println(match &h { Nil => 0, Cons(f, t) => f(1) }); 0 }
a21|0 0|fn ap(f) { f(0) } fn main() { println(ap(if str_len("a") > 5 { |k| 1 } else { |k| 0 })); 0 }
b5|2 5 0|fn ap(f) { f(0) } fn main() { let n = 1; println(ap(if str_len("a") > 0 { |k| { n = n + 1; n } } else { |k| 0 })); println(n + 3); 0 }
b6|2 3 0|fn main() { let n = 1; let g = if str_len("a") > 0 { |k| { n = n + 1; n } } else { |k| 0 }; println(g(0)); println(g(0)); 0 }
c9|s7 s7 0|fn main() { let x = Acct(1, st(7)); println((if str_len("b") > 5 { Acct(2, st(8)) } else { &x }).n); println(x.n); 0 }
c10|102 8 7 101 0|fn main() { let x = Acct(File(1), 7); let i = 2; while i > 0 { println((if i == 2 { Acct(File(2), 8) } else { &x }).n); i = i - 1; } 0 }
c11|102 103 9 101 0|fn main() { let x = Acct(File(1), 7); println((if (if str_len("b") > 0 { Acct(File(2), 8) } else { &x }).n == 8 { Acct(File(3), 9) } else { &x }).n); 0 }
c12|102 s8 7 101 0|fn main() { let x = Acct(File(1), 7); println((if x.n == 7 { let q = File(2); Acct(1, st(8)) } else { Acct(5, st(6)) }).n); println(x.n); 0 }
c13|102 103 8 101 0|fn main() { let x = Acct(File(1), 7); println((if x.n == 7 { let q = File(2); Acct(File(3), 8) } else { &x }).n); 0 }
c14|s7 s7 0|fn main() { let x = Acct(1, st(7)); let y = Acct(2, st(8)); println((if str_len("b") > 5 { &y } else { &x }).n); println(x.n); 0 }
c15|s7 s7 0|fn main() { let x = Acct(1, st(7)); println({ &x }.n); println(x.n); 0 }
c16|s7 s7 0|fn main() { let x = Acct(1, st(7)); println({ let m = &x; m }.n); println(x.n); 0 }
c17|s7 s7 0|fn main() { let x = Acct(1, st(7)); println((if str_len("b") > 5 { &x } else { x }).n); println(x.n); 0 }
c18|s7 s7 0|fn main() { let x = Acct(1, st(7)); let n = (if str_len("b") > 0 { &x } else { &x }).n; println(n); println(x.n); 0 }
c19|s7 s7 0|fn main() { let x = Acct(1, st(7)); let n = (if str_len("b") > 5 { Acct(2, st(8)) } else { &x }).n; println(n); println(x.n); 0 }
c20|s8 s7 0|fn main() { let x = Acct(1, st(7)); let n = (if str_len("b") > 0 { Acct(2, st(8)) } else { &x }).n; println(n); println(x.n); 0 }
c21|s7 s7 0|fn f(l) { &l } fn main() { let x = Acct(1, st(7)); println(f(&x).n); println(x.n); 0 }
c22|3 s7 0|fn main() { let x = Acct(1, st(7)); println(str_len(str_concat((if str_len("b") > 0 { &x } else { &x }).n, "a"))); println(x.n); 0 }
c23|s7 s7 0|fn g(p) { println((if str_len("b") > 0 { p } else { p }).n); 0 } fn main() { let x = Acct(1, st(7)); g(&x); println(x.n); 0 }
c24|s7 s7 0|fn main() { let x = Acct(1, st(7)); println(match &x { Acct(a, b) => b }); println(x.n); 0 }
c25|s7 s7 0|fn main() { let x = Acct(Acct(1, st(7)), 2); println((if str_len("b") > 0 { &x.name } else { &x.name }).n); println(x.name.n); 0 }
c26|1 101 0|fn main() { let x = Acct(Cons(File(1), Nil), 2); println(len((if str_len("b") > 0 { &x } else { &x }).name)); 0 }
a22|1 101 0|fn id(f) { f } fn main() { let l = Cons(File(1), Nil); let h = id(if str_len("a") > 0 { |k| 1 } else { |k| 0 }); println(h(1)); 0 }
a24|3 0|fn id(f) { f } fn main() { let n = 2; let h = id(|k| k + n); println(h(1)); 0 }
a25|3 0|fn ap(f) { f(1) } fn main() { let n = 2; let h = Cons(1, Nil); println(ap(if str_len("a") > 0 { |k| ap(|j| k + n) - 0 } else { |k| 0 })); 0 }
d1|1 1 101 0|fn f(l) { &l } fn main() { let x = Acct(Cons(File(1), Nil), 2); println(len(f(&x).name)); println(len(x.name)); 0 }
d2|1 1 101 0|fn f(l) { &l } fn main() { let x = Acct(Cons(File(1), Nil), 2); let y = f(&x).name; println(len(y)); println(len(x.name)); 0 }
d5|1 1 101 0|fn f(l) { &l } fn main() { let x = Acct(Cons(File(1), Nil), 2); println(match f(&x).name { Nil => 0, Cons(h, t) => 1 }); println(len(x.name)); 0 }
d6|1 1 101 0|fn f(l) { &l } fn main() { let x = Acct(Acct(Cons(File(1), Nil), 2), 3); println(len(f(&x).name.name)); println(len(x.name.name)); 0 }
d7|s7 s7 0|fn f(l) { &l } fn main() { let x = Acct(Acct(1, st(7)), 3); println(f(&x).name.n); println(x.name.n); 0 }
d8|s7 s7 0|fn f(l) { &l } fn main() { let x = Acct(1, st(7)); let k = Cons(f(&x).n, Nil); println(match &k { Nil => "", Cons(h, t) => h }); println(x.n); 0 }
d9|s7 s7 0|fn f(l) { &l } fn g(p) { f(&p).n } fn main() { let x = Acct(1, st(7)); println(g(&x)); println(x.n); 0 }
d10|2 s7 0|fn f(l) { &l } fn main() { let x = Acct(1, st(7)); println(str_len(f(&x).n)); println(x.n); 0 }
d11|yes s7 0|fn f(l) { &l } fn main() { let x = Acct(1, st(7)); println(if f(&x).n == "s7" { "yes" } else { "no" }); println(x.n); 0 }
d12|s7 s7 0|fn f(l) { &l } fn main() { let x = Acct(1, st(7)); println(f(f(&x)).n); println(x.n); 0 }
d13|0 s7 0|fn f(l) { &l } fn main() { let x = Acct(1, st(7)); f(&x).n; println(0); println(x.n); 0 }
d14|7 7 101 0|fn f(l) { &l } fn main() { let x = Acct(File(1), 7); println(f(&x).n); println(x.n); 0 }
d15|1 101 0|fn f(l) { &l } fn main() { let x = Acct(File(1), 7); println(f(&x).name.k); 0 }
d16|1 1 101 0|fn f(l) { &l } fn main() { let x = Acct(Cons(File(1), Nil), 2); println(len(&f(&x).name)); println(len(x.name)); 0 }
d17|101 s7 0|fn main() { println({ let x = Acct(File(1), st(7)); x }.n); 0 }
d20|1 1 101 0|fn main() { let x = Acct(Cons(File(1), Nil), 7); let y = Acct(Nil, 3); println(len((if str_len("a") > 0 { x } else { y }).name)); println(len(x.name)); 0 }
d23|2 2 0|fn f(l) { &l } fn main() { let x = Acct(Cons(1, Cons(2, Nil)), 7); println(len(f(&x).name)); println(len(x.name)); 0 }
d24|2 2 3 0|fn f(l) { &l } fn main() { let x = Acct(Cons(1, Cons(2, Nil)), 7); let y = f(&x).name; println(len(y)); println(len(x.name)); let k = Cons(1, f(&x).name); println(len(k)); 0 }
d27|s7 s7 0|fn f(l) { &l } fn main() { let x = Acct(1, st(7)); let y = "a"; y = f(&x).n; println(y); println(x.n); 0 }
d28|s7! s7 0|fn f(l) { &l } fn main() { let x = Acct(1, st(7)); println(str_concat(f(&x).n, "!")); println(x.n); 0 }
d29|1 1 101 0|fn f(l) { &l } fn main() { let x = Acct(Cons(File(1), Nil), 2); println(len(if str_len("a") > 0 { f(&x).name } else { &x.name })); println(len(x.name)); 0 }
d30|1 101 0|fn main() { let x = Acct(Cons(File(1), Nil), 2); println(len({ &x }.name)); 0 }
d32|101 s7 s9 0|fn main() { let y = Acct(2, st(9)); println((if str_len("a") > 0 { let x = Acct(File(1), st(7)); x } else { &y }).n); println(y.n); 0 }
d33|s9 s9 0|fn main() { let y = Acct(2, st(9)); println((if str_len("a") > 5 { let x = Acct(File(1), st(7)); x } else { &y }).n); println(y.n); 0 }
d34|s7 s7 0|fn f(l) { &l } fn main() { let x = Acct(1, st(7)); let y = f(&x).n; println(y); println(x.n); 0 }
d35|s7 s7 0|fn f(l) { &l } fn main() { let x = Acct(1, st(7)); let y = Acct(2, f(&x).n); println(y.n); println(x.n); 0 }
d36|s7 s7 0|fn f(l) { &l } fn main() { let x = Acct(1, st(7)); let y = { let q = 1; f(&x).n }; println(y); println(x.n); 0 }
d38|101 7 0|fn main() { println({ let x = Acct(File(1), 7); let z = x; z }.n); 0 }
d39|103 101 7 0|fn main() { println({ let q = File(3); let x = Acct(File(1), 7); x }.n); 0 }
OWN
while IFS='|' read -r name want prog; do expect_error "s24_own_unnamed_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_LEAVE" "$prog" | tr '@' '|')" "$want"; done <<'OWN'
c27|one branch lends a value and another makes one, whose part this is|fn main() { let x = Acct(Cons(File(1), Nil), 2); println(len((if str_len("b") > 5 { Acct(Nil, 3) } else { &x }).name)); 0 }
d40|one branch lends a value and another makes one, whose part this is|fn main() { let y = Acct(Cons(File(1), Nil), 1); println(len((if str_len("a") > 5 { let x = Acct(Cons(File(2), Nil), 1); x } else { &y }).name)); 0 }
d3|a borrow can't be stored in a new object|fn f(l) { &l } fn main() { let x = Acct(Cons(File(1), Nil), 2); let y = Acct(f(&x).name, 3); println(len(x.name)); 0 }
d4|needs an owned value, not a borrow|fn f(l) { &l } fn main() { let x = Acct(Cons(File(1), Nil), 2); println(eat(f(&x).name)); println(len(x.name)); 0 }
d19|it is part of a value that is only borrowed (rule 3)|fn f(l) { &l } fn g(p) { f(&p).name } fn main() { let x = Acct(Cons(File(1), Nil), 7); println(len(g(&x))); println(len(x.name)); 0 }
d26|it is part of a value that is only borrowed (rule 3)|fn f(l) { &l } fn main() { let x = Acct(Cons(File(1), Nil), 2); let y = Nil; y = f(&x).name; println(len(y)); 0 }
d21|before this call uses it|fn two(a, n) { len(a) + n } fn f(l) { &l } fn main() { let x = Acct(Cons(File(1), Nil), 7); println(two(f(&x).name, eat(x))); 0 }
d22|the block's value borrows 'x'|fn f(l) { &l } fn main() { println(len({ let x = Acct(Cons(File(1), Nil), 7); f(&x).name })); 0 }
d25|can't move 'x' while 'y' borrows it (rule 4)|fn f(l) { &l } fn main() { let x = Acct(Cons(File(1), Nil), 2); let y = f(&x).name; drop(x); println(len(y)); 0 }
d37|'y' was moved into a value whose field is read|fn main() { let y = Acct(File(2), st(9)); println((if str_len("a") > 5 { let x = Acct(File(1), st(7)); x } else { y }).n); println(y.n); 0 }
OWN
# FV-47 to 57, found by `tests/own_wide_random.py`: what is made and lent, thrown away or
# read in one expression, a copy of a string just made, a closure that ends in a `match`.
while IFS='|' read -r name want prog; do own24_freed "own_made_here_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
e1|s3 0|fn rf(x) { &x } fn main() { println(rf(st(3))); 0 }
e2|s3 0|fn rf(x) { &x } fn main() { let a = rf(st(3)); println(a); 0 }
e3|0 0|fn rf(x) { &x } fn main() { rf(st(3)); println(0); 0 }
e4|s3 s3 0|fn rf(x) { &x } fn main() { let s = st(3); println(rf(rf(&s))); println(s); 0 }
e5|s3 0|fn rf(x) { &x } fn main() { println(rf(rf(st(3)))); 0 }
e6|s3 s4 0|fn pk(a, b, c) { if c > 0 { &a } else { &b } } fn main() { let s = st(3); println(pk(s, st(4), 1)); println(pk(&s, &st(4), 0)); 0 }
e7|s3 0|fn rf(x) { &x } fn main() { println(rf(if str_len("a") > 0 { st(3) } else { "b" })); 0 }
i1|101 0 0|fn main() { if str_len("a") > 0 { File(1) } else { File(2) }; println(0); 0 }
i2|101 0 0|fn main() { { let q = 2; File(1) }; println(0); 0 }
i3|101 101 0|fn main() { let k = 2; while k > 0 { k = k - 1; File(1) } 0 }
i4|101 0 0|fn main() { let l = Cons(1, Nil); match &l { Nil => File(2), Cons(h, t) => File(h) }; println(0); 0 }
j1|101 1 0|type B = B(l, s); fn main() { println(len(B(Cons(File(1), Nil), st(2)).l)); 0 }
j3|101 7 0|type B = B(l, s); fn main() { println(B(Acct(File(1), 7), st(3)).l.n); 0 }
j4|101 s7 0|type B = B(l, s); fn main() { println(B(Acct(File(1), st(7)), st(3)).l.n); 0 }
j5|3 101 0|type B = B(l, s); fn main() { let f = B(File(1), st(3)).l; println(3); 0 }
j6|101 1 0|type B = B(l, s); type C = C(b, n); fn main() { println(len(C(B(Cons(File(1), Nil), st(2)), 2).b.l)); 0 }
j8|2 0|type B = B(l, s); fn main() { println(str_len({ let x = B(Cons(1, Nil), st(2)); x }.s)); 0 }
l2|s1 0|fn main() { let x = &st(1); println(x); 0 }
n2|1 101 0|fn shf(x) { x.k } fn rf(x) { &x } fn main() { println(shf(rf(&File(1)))); 0 }
n3|1 102 101 0|fn shf(x) { x.k } fn pk(a, b, c) { if c > 0 { &a } else { &b } } fn main() { println(shf(pk(&File(1), &File(2), 1))); 0 }
n4|s2 101 0|fn rf(x) { &x } fn main() { println(rf(&Acct(File(1), st(2))).n); 0 }
n5|s2 101 0|fn rf(x) { &x } fn sh(x) { x } fn main() { println(sh(rf(&Acct(File(1), st(2))).n)); 0 }
n6|s2 101 0|fn rf(x) { &x } fn main() { println(rf(rf(&Acct(File(1), st(2))).n)); 0 }
n7|1 101 0|fn shf(x) { x.k } fn rf(x) { &x } fn main() { { println(shf(rf(&File(1)))); 0 }; 0 }
n8|101 s2 0|fn main() { println((Acct(File(1), st(2))).n); 0 }
n9|101 0 0|fn mkA(f, s) { Acct(f, s) } fn main() { (mkA(File(1), st(2))).n; println(0); 0 }
n10|101 1 0|fn shf(x) { x.k } fn main() { println(shf({ &File(1) })); 0 }
n11|101 1 0|fn shf(x) { x.k } fn main() { println(shf(if str_len("a") > 0 { &File(1) } else { &File(2) })); 0 }
n12|101 s2 0|fn main() { println((&Acct(File(1), st(2))).n); 0 }
n13|101 0 0|fn main() { Acct(File(1), st(2)).name; println(0); 0 }
q3|102 1 101 0|fn two(a, b) { &a } fn shf(x) { x.k } fn main() { let a = File(1); let b = File(2); println(shf(two(&a, eat(b)))); 0 }
A1|101 7 0|type B = B(r, s); fn main() { println((match B(Acct(File(1), 7), st(2)) { B(a, b) => a }).n); 0 }
A2|101 s7 0|type B = B(r, s); fn main() { let x = B(Acct(File(1), st(7)), st(2)); println((match x { B(a, b) => a }).n); 0 }
A3|s7 s7 101 0|type B = B(r, s); fn main() { let x = B(Acct(File(1), st(7)), st(2)); println((match &x { B(a, b) => a }).n); println(x.r.n); 0 }
A5|101 7 0|fn main() { let x = Acct(File(1), 7); println({ let g = |k| x; g(1) }.n); 0 }
A6|101 0|fn f(c) { let x = Acct(File(1), 7); if c > 0 { { let g = |k| x; g(1) }.n; 0 }; 0 } fn main() { f(1); 0 }
A7|101 0|fn f(c) { let x = Acct(File(1), 7); if c > 0 { { let g = |k| x; g(1) }.n; 0 }; 0 } fn main() { f(0); 0 }
A8|1 101 0|fn rf(x) { &x } fn pk(a, b, c) { if c > 0 { &a } else { &b } } fn main() { let x = Acct(File(1), 7); println(match rf(pk(&x, &x, 1)) { m => m.name.k }); 0 }
A9|1 101 0|fn rf(x) { &x } fn pk(a, b, c) { if c > 0 { &a } else { &b } } fn main() { let x = Acct(File(1), 7); match rf(pk(&x, &x, 1)) { m => 1 }; println(1); 0 }
A10|s7 0|type B = B(r, s); fn rf(x) { &x } fn main() { let q = &(rf(&B(1, st(7)))).s; println(q); 0 }
A11|1 101 0|fn main() { let x = Acct(File(1), 7); let y = { let g = |k| x; g(1) }; println(y.name.k); 0 }
A12|1 101 0|fn rf(x) { &x } fn main() { let x = Acct(File(1), 7); match rf(&x) { m => 1 }; println(1); 0 }
A13|1 101 0|fn main() { let x = Acct(File(1), 7); match &x { m => 1 }; println(1); 0 }
A14|1 101 0|fn rf(x) { &x } fn main() { let x = Acct(File(1), 7); println(match rf(&x) { m => 1 }); 0 }
A15|s7 0|type B = B(r, s); fn rf(x) { &x } fn main() { let q = rf(&B(1, st(7))).s; println(q); 0 }
C1|s2 s2 0|fn main() { let s = st(2); let b = Cons(&s, Nil); println(s); println(match &b { Nil => "", Cons(h, t) => h }); 0 }
C2|101 102 0 0|type R = R(f, l); type B = B(r, s); fn main() { B(R(File(1), File(2)), 16).r.l; println(0); 0 }
C3|101 0 0|type R = R(f, l); type B = B(r, s); fn main() { B(R(File(1), 5), 16).r.f; println(0); 0 }
C4|101 0 102 0|type R = R(f, l); type B = B(r, s); fn main() { let x = B(R(File(1), File(2)), 16).r.l; println(0); 0 }
C5|1 102 101 0|fn f(a, b) { 1 } fn pk(a, b, c) { if c > 0 { &a } else { &b } } fn main() { println(f(3, pk(&File(1), &File(2), 1))); 0 }
C6|102 101 0 0|fn f(a, b) { 1 } fn pk(a, b, c) { if c > 0 { &a } else { &b } } fn main() { { f(3, pk(&File(1), &File(2), 1)); 0 }; println(0); 0 }
C8|101 7 0|type B = B(r, s); fn main() { println(match &B(Acct(File(1), 7), st(2)) { B(a, b) => a.n }); 0 }
C9|s2 0|type B = B(r, s); fn main() { println(match &B(Acct(1, 7), st(2)) { B(a, b) => b }); 0 }
C10|103 1 102 101 0|fn f(a, b) { 1 } fn pk(a, b, c) { if c > 0 { &a } else { &b } } fn main() { println(f(Cons(File(3), Nil), pk(&File(1), &File(2), 1))); 0 }
C11|101 0 0|fn f(a, b) { 1 } fn main() { f(3, &File(1)); println(0); 0 }
C12|101 0 0|fn f(a, b) { 1 } fn main() { f(3, File(1)); println(0); 0 }
C13|103 1 0|fn f(a, b) { 1 } fn main() { println(f(Cons(File(3), Nil), 5)); 0 }
C14|103 1 0|fn f(a, b) { 1 } fn main() { println(f(File(3), 5)); 0 }
C15|103 1 102 101 0|fn f(a, b) { len(a) } fn pk(a, b, c) { if c > 0 { &a } else { &b } } fn main() { println(f(Cons(File(3), Nil), pk(&File(1), &File(2), 1))); 0 }
C16|103 1 101 0|fn f(a, b) { 1 } fn rf(x) { &x } fn main() { println(f(File(3), rf(&File(1)))); 0 }
D1|103 101 1 0|fn f(a, b) { 1 } fn rf(x) { &x } fn main() { let r = f(File(3), rf(&File(1))); println(r); 0 }
D2|103 1 101 0|fn f(a, b) { 1 } fn rf(x) { &x } fn main() { println(f(File(3), rf(&File(1)).k)); 0 }
D3|1 101 0|fn f(a, b) { 1 } fn rf(x) { &x } fn main() { println(f(st(3), rf(&File(1)))); 0 }
D4|103 1 101 0|fn f(a, b) { 1 } fn rf(x) { &x } fn main() { println(f(&File(3), rf(&File(1)))); 0 }
D5|103 1 101 0|fn f(a, b) { 1 } fn rf(x) { &x } fn main() { println(f(rf(&File(1)), File(3))); 0 }
D6|103 1 101 0|fn f(a, b) { 1 } fn rf(x) { &x } fn mk(x) { File(x) } fn main() { println(f(mk(3), rf(&File(1)))); 0 }
D7|103 1 101 0|fn f(a, b) { 1 } fn rf(x) { &x } fn main() { println(f(if str_len("a") > 0 { File(3) } else { File(4) }, rf(&File(1)))); 0 }
D8|103 1 101 0|fn f(a, b, c) { 1 } fn rf(x) { &x } fn main() { println(f(Cons(File(3), Nil), st(2), rf(&File(1)))); 0 }
D9|101 3 0 103 0|fn f(a, b) { a } fn rf(x) { &x } fn main() { { let r = f(File(3), rf(&File(1))); println(r.k); println(0); 0 }; 0 }
D10|101 3 103 0|fn f(a, b) { a } fn rf(x) { &x } fn main() { let r = f(File(3), rf(&File(1))); println(r.k); 0 }
D11|101 s3 0|fn f(a, b) { a } fn rf(x) { &x } fn main() { let r = f(st(3), rf(&File(1))); println(r); 0 }
E1|101 0 0|type R = R(f, s, l, n); fn main() { let c = 2; { R(if c > 1 { File(1) } else { File(2) }, copy(st(31)), Nil, 1); 0 }; println(0); 0 }
E2|101 0 0|type R = R(f, s); fn main() { let c = 2; { R(if c > 1 { File(1) } else { File(2) }, 1) }; println(0); 0 }
E3|0 0|type R = R(f, s); fn main() { { R(1, copy(st(31))) }; println(0); 0 }
E4|101 0 0|type R = R(f, s); fn main() { let c = 2; R(1, if c > 1 { Cons(File(1), Nil) } else { Cons(File(3), Cons(File(2), Nil)) }); println(0); 0 }
E5|101 0 0|type R = R(f, s); fn main() { let c = 2; { R(1, if c > 1 { Cons(File(1), Nil) } else { Cons(File(3), Cons(File(2), Nil)) }) }; println(0); 0 }
E6|101 102 0 0|type R = R(f, s); fn main() { let c = 2; R(if c > 1 { File(1) } else { File(3) }, if c > 1 { Cons(File(2), Nil) } else { Nil }); println(0); 0 }
F1|101 102 1 0|type R = R(f, l); type B = B(r, s); fn main() { println(len(B(R(File(1), Cons(File(2), Nil)), 16).r.l)); 0 }
F2|101 102 1 0|type R = R(f, l); type B = B(r, s); fn main() { println(len((&B(R(File(1), Cons(File(2), Nil)), 16)).r.l)); 0 }
F3|101 102 1 0|type R = R(f, l); type B = B(r, s); fn main() { println(len((&(&B(R(File(1), Cons(File(2), Nil)), 16)).r).l)); 0 }
F4|101 102 1 0|type R = R(f, l); type B = B(r, s); fn main() { println(len((&B(R(File(1), Cons(File(2), Nil)), 16).r).l)); 0 }
F6|101 0|type R = R(f, l); type B = B(r, s); fn main() { let x = &(&B(R(File(1), Nil), "a")).r.l; 0 }
F7|101 0|type R = R(f, l); type B = B(r, s); fn main() { let x = (&B(R(File(1), Nil), "a").r).l; 0 }
G1|s2 0|type B = B(r, s); fn main() { let x = B(1, st(2)); println({ let g = |k| { match Nil { Nil => x, m => x } }; g(1) }.s); 0 }
G2|s2 0|type B = B(r, s); fn main() { let x = B(1, st(2)); let g = |k| { match Nil { Nil => x, m => x } }; let y = g(1); println(y.s); 0 }
G3|s2 0|type B = B(r, s); fn main() { let x = B(1, st(2)); let g = |k| { if k > 0 { x } else { x } }; let y = g(1); println(y.s); 0 }
G4|1 101 0|fn main() { let x = File(1); let g = |k| { match Nil { Nil => x, m => x } }; let y = g(1); println(y.k); 0 }
G5|1 101 0|fn main() { let x = File(1); let y = match Nil { Nil => x, m => x }; println(y.k); 0 }
G6|1 101 0|fn main() { let x = File(1); let g = |k| { match k { 3 => x, m => x } }; let y = g(1); println(y.k); 0 }
G7|1 101 0|fn main() { let x = File(1); let l = Cons(1, Nil); let g = |k| { match &l { Nil => x, Cons(a, b) => x } }; let y = g(1); println(y.k); 0 }
E7|s3 0|type R = R(f, s); fn main() { let x = R(1, copy(st(3))); println(x.s); 0 }
E8|0 0|type R = R(f, s); fn main() { R(1, copy(st(31))); println(0); 0 }
E9|0 0|type R = R(f, s); fn main() { let s = st(31); { R(1, copy(s)) }; println(0); 0 }
E10|0 0|type R = R(f, s); fn main() { { R(1, st(31)) }; println(0); 0 }
E11|0 0|type R = R(f, s); fn main() { if str_len("a") > 0 { R(1, copy(st(31))) } else { R(1, "a") }; println(0); 0 }
E12|0 0|fn main() { copy(st(31)); println(0); 0 }
E13|0 0|fn main() { { copy(st(31)) }; println(0); 0 }
E14|0 0|fn main() { { Cons(copy(st(31)), Nil) }; println(0); 0 }
E15|s31 0|fn main() { println(copy(st(31))); 0 }
E16|s31 0|type R = R(f, s); fn main() { println(R(1, copy(st(31))).s); 0 }
E17|0 0|type R = R(f, s); fn main() { let b = { R(1, copy(st(31))) }; println(0); 0 }
E18|0 0|type R = R(f, s); fn main() { let b = R(1, { copy(st(31)) }); println(0); 0 }
E19|1 0|type R = R(f, s); fn g(r) { 1 } fn main() { println(g({ R(1, copy(st(31))) })); 0 }
G8|1 101 0|fn main() { let x = File(1); let g = |k| { let q = k; x }; let y = g(1); println(y.k); 0 }
G9|1 101 0|fn main() { let x = File(1); let g = |k| { match Cons(k, Nil) { Nil => File(4), Cons(a, b) => x } }; let y = g(1); println(y.k); 0 }
G10|1 101 0|fn main() { let x = File(1); let g = |k| { if k > 0 { let q = k; x } else { x } }; let y = g(1); println(y.k); 0 }
G11|1 101 0|fn f(x, k) { match k { 3 => x, m => x } } fn main() { let y = f(File(1), 1); println(y.k); 0 }
G12|1 101 0|fn main() { let x = File(1); let g = |k| { let z = x; match k { 3 => z, m => z } }; let y = g(1); println(y.k); 0 }
H1|1 101 0|fn main() { let x = File(1); let g = |k| { let z = Nil; match z { Nil => x } }; let y = g(1); println(y.k); 0 }
H2|1 101 0|fn main() { let x = File(1); let g = |k| { let m = k; if m > 0 { x } else { let q = m; x } }; let y = g(1); println(y.k); 0 }
H3|101 1 0|fn main() { let x = File(1); let g = |k| { match k { 3 => x, m => x } }; g(1); println(1); 0 }
H4|101 1 0|fn main() { let x = File(1); let g = |k| { match k { 3 => eat(x), m => eat(x) } }; g(1); println(1); 0 }
H5|5 1 101 0|fn main() { let x = File(1); { let g = |k| { match k { 3 => x, m => x } }; println(5); 0 }; println(1); 0 }
H6|1 101 0|fn main() { let x = File(1); let g = |k| { match k { 3 => x, m => x } }; println(1); 0 }
H7|1 101 0|fn main() { let x = File(1); let g = |k| { match k { m => x } }; let y = g(1); println(1); 0 }
I1|101 1 0|fn main() { let x = File(1); match str_len("abc") { 3 => eat(x), m => 0 }; println(1); 0 }
I2|1 101 0|fn main() { let x = File(1); match str_len("ab") { 3 => eat(x), m => 0 }; println(1); 0 }
I3|101 1 102 0|fn main() { let x = File(1); match str_len("abc") { 3 => eat(x), m => 0 }; x = File(2); println(1); 0 }
I4|101 1 102 0|fn main() { let x = File(1); match str_len("ab") { 3 => eat(x), m => 0 }; x = File(2); println(1); 0 }
I7|101 1 102 0|fn main() { let x = File(1); let g = |k| { match k { 3 => { x = File(2); 0 }, m => m } }; g(3); println(1); 0 }
I8|-1 101 0|fn main() { let x = File(1); let g = |k| { match k { 3 => x.k, m => m } }; println(g(3) - 2); 0 }
I9|101 1 102 0|fn main() { let x = File(1); let g = |k| { match k { 3 => { eat(x); x = File(2); 0 }, m => m } }; g(3); println(1); 0 }
I10|101 1 0|fn f(x, k) { match k { 3 => eat(x), m => 0 } } fn main() { f(File(1), 3); println(1); 0 }
I11|101 1 0|fn f(x, k) { match k { 3 => eat(x), m => 0 } } fn main() { f(File(1), 2); println(1); 0 }
I13|101 1 0|fn main() { let x = File(1); let l = Cons(2, Nil); let g = |k| { match &l { Nil => 0, Cons(x, t) => x }; x }; println(g(3).k); 0 }
I14|101 1 0|fn main() { let x = File(1); let l = Cons(2, Nil); let g = |k| { match &l { Nil => x, Cons(a, t) => x } }; let h = g; println(h(3).k); 0 }
I15|101 102 0|fn main() { let x = File(1); let i = 2; while i > 0 { i = i - 1; match i { 1 => { x = File(2); 0 }, m => 0 } } 0 }
I16|101 102 0|fn main() { let x = File(1); let i = 2; while i > 0 { i = i - 1; match i { 1 => { eat(x); x = File(2); 0 }, m => 0 } } 0 }
K1|s2 0|fn main() { let x = Acct(5, st(2)); x.n = match 16 { m => &x.n }; println(x.n); 0 }
K3|s3 s3 0|fn main() { let x = Acct(5, st(2)); let s = st(3); x.n = if str_len("a") > 0 { &s } else { st(4) }; println(x.n); println(s); 0 }
M1|101 1 0|type B = B(r, s); fn f(a) { 1 } fn main() { println(f({ let q = 1; &(B(Acct(File(1), 2), 3)).r })); 0 }
M2|101 1 0|type B = B(r, s); fn f(a) { 1 } fn main() { println(f({ let q = 1; (B(Acct(File(1), 2), 3)).r })); 0 }
M3|101 1 0|type B = B(r, s); fn f(a) { 1 } fn main() { println(f(&(B(Acct(File(1), 2), 3)).r)); 0 }
M7|101 2 0|type B = B(r, s); fn main() { println({ let q = 1; &(B(Acct(File(1), 2), 3)).r }.n); 0 }
L1|s2 s2 0|fn main() { let x = st(2); println(&(if str_len("a") > 0 { x } else { x })); println(x); 0 }
L2|s2 s2 0|fn main() { let x = st(2); println(&({ let q = 1; x })); println(x); 0 }
L3|s2 0|fn main() { println(&(if str_len("a") > 0 { st(2) } else { st(3) })); 0 }
L4|101 1 102 0|fn shf(x) { x.k } fn main() { let x = File(1); let y = File(2); println(shf(&(if str_len("a") > 0 { x } else { y }))); 0 }
L6|101 1 0|fn shf(x) { x.k } fn main() { println(shf(&({ let x = File(1); x }))); 0 }
L7|101 1 102 0|fn shf(x) { x.k } fn main() { let y = File(2); println(shf(&(if str_len("a") > 0 { File(1) } else { y }))); 0 }
L8|s2 s2 0|fn main() { let x = Acct(1, st(2)); println(&(if str_len("a") > 0 { x.n } else { x.n })); println(x.n); 0 }
L9|s2 s2 0|fn sh(s) { s } fn main() { let x = st(2); println(sh(&(if str_len("a") > 0 { x } else { x }))); println(x); 0 }
L10|s2x s2 0|fn main() { let x = st(2); println(str_concat(&({ let q = 1; x }), "x")); println(x); 0 }
L11|1 1 101 0|fn main() { let x = Acct(File(1), 2); println((&(if str_len("a") > 0 { x } else { x })).name.k); println(x.name.k); 0 }
L12|s2 s2 0|fn main() { let x = Acct(1, st(2)); println((&({ let q = 1; x })).n); println(x.n); 0 }
p60|101 1 0|fn main() { println(match &(if str_len("a") > 0 { Cons(File(1), Nil) } else { Nil }) { Nil => 0, Cons(h, t) => h.k }); 0 }
p61|101 1 0|fn main() { println(match &(if str_len("a") > 0 { File(1) } else { File(2) }) { m => m.k }); 0 }
p62|101 1 0|fn main() { println(match &({ let q = 1; File(q) }) { m => m.k }); 0 }
p63|101 1 102 0|fn main() { let y = File(2); println(match &(if str_len("a") > 0 { File(1) } else { y }) { m => m.k }); 0 }
p64|s1 0|fn main() { println(match &(if str_len("a") > 0 { st(1) } else { st(2) }) { m => str_concat(m, "") }); 0 }
p65|1 101 0|fn main() { match &(if str_len("a") > 0 { Acct(File(1), 1) } else { Acct(File(2), 1) }) { Acct(a, b) => println(a.k) }; 0 }
p66|101 1 0|fn main() { println(match &(match str_len("a") { 1 => File(1), m => File(2) }) { m => m.k }); 0 }
p67|1 101 0 0|fn main() { println(match &{ println(1); let z = 3; File(1) } { m => 0 * m.k }); 0 }
p68|105 5 0|fn f(x) { x.k = 5; 0 } fn main() { println(match &mut (if str_len("a") > 0 { File(1) } else { File(2) }) { m => { f(m); m.k } }); 0 }
p69|101 1 102 0|fn main() { let y = File(2); let x = File(1); println(match &(if str_len("a") > 0 { x } else { y }) { m => m.k }); 0 }
M4|101 1 0|type B = B(r, s); fn f(a) { 1 } fn main() { println(f(if str_len("a") > 0 { &(B(Acct(File(1), 2), 3)).r } else { &Acct(File(2), 1) })); 0 }
OWN
while IFS='|' read -r name want prog; do expect_error "s24_own_made_here_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_LEAVE" "$prog" | tr '@' '|')" "$want"; done <<'OWN'
j2|out of a value nothing holds|type B = B(l, s); fn main() { println(len(B(Cons(File(1), Nil), Cons(File(3), Nil)).l)); 0 }
j7|out of a value nothing holds|type B = B(l, s); drop B(l, s) { println(9) } fn main() { println(len(B(Cons(File(1), Nil), st(2)).l)); 0 }
l1|a borrow of a value made here, which nothing would drop|fn main() { let x = &File(1); println(3); 0 }
n1|returns a borrow of it, which would outlive|fn shf(x) { x.k } fn rf(x) { &x } fn main() { println(shf(rf(File(1)))); 0 }
n14|a borrow of a temporary|fn shf(x) { x.k } fn rf(x) { &x } fn main() { let g = |k| shf(rf(&File(k))); println(g(1)); 0 }
n15|a borrow of a temporary|fn shf(x) { x.k } fn rf(x) { &x } fn main() { println(if str_len("a") > 0 { shf(rf(&File(1))) } else { 0 }); 0 }
q1|'b' was moved into 'eat'|fn two(a, b) { &a } fn shf(x) { x.k } fn main() { let a = File(1); let b = File(2); println(shf(two(&a, eat(b)))); println(b.k); 0 }
q2|before this call uses it|fn two(a, b) { &a } fn shf(x) { x.k } fn main() { let a = File(1); println(shf(two(&a, eat(a)))); 0 }
C7|borrows a part of what the 'match' takes apart|type B = B(r, s); fn main() { println((match &B(Acct(File(1), 7), st(2)) { B(a, b) => a }).n); 0 }
F5|out of a value nothing holds|type R = R(f, l); fn main() { println(len((&R(File(1), Cons(File(2), Nil))).l)); 0 }
I5|can't move 'x' while 'g' borrows it|fn main() { let x = File(1); let g = |k| { match k { 3 => x.k, m => m } }; eat(x); println(g(3)); 0 }
I6|can't use 'x' while 'g' borrows it mutably|fn main() { let x = File(1); let g = |k| { match k { 3 => { x = File(2); 0 }, m => m } }; let y = &x; g(3); println(y.k); 0 }
M5|one branch lends a value and another makes one|type B = B(r, s); fn f(a) { 1 } fn main() { let y = Acct(File(3), 1); println(f(if str_len("a") > 0 { &(B(Acct(File(1), 2), 3)).r } else { &y })); 0 }
M6|one branch lends a value and another makes one|type B = B(r, s); fn f(a) { 1 } fn main() { let y = Acct(File(3), 1); println(f(if str_len("a") > 0 { &Acct(File(1), 2) } else { &y })); 0 }
L5|'x' was moved into 'shf'|fn shf(x) { x.k } fn main() { let x = File(1); let y = File(2); println(shf(&(if str_len("a") > 0 { x } else { y }))); println(x.k); 0 }
OWN
# FV-45, 46, 58 to 61: what an operator, or a call given a part of a new value, lets go
# of; and closures that functions give.
while IFS='|' read -r name want prog; do own24_freed "own_let_go_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
eq_a1|1 0|fn main() { if Acct(1, st(7)).n == "s7" { println(1) } else { println(0) }; }
eq_a4|1 0|fn main() { if st(7) == st(7) { println(1) } else { println(0) }; }
eq_a5|1 0|fn main() { let a = Acct(1, st(7)); if a.n == st(7) { println(1) } else { println(0) }; }
eq_a8|1 0|fn main() { let k = 3; if (if k > 2 { st(7) } else { "x" }) == "s7" { println(1) } else { println(0) }; }
eq_a9|1 0|fn main() { let k = 3; let a = Acct(1, st(7)); if (if k > 2 { a.n } else { st(1) }) == "s7" { println(1) } else { println(0) }; }
eq_a12|1 0|fn main() { if copy(st(7)) == copy(st(7)) { println(1) } else { println(0) }; }
eq_a14|101 1 0|fn mk() { let f = File(1); st(7) } fn main() { if mk() == "s7" { println(1) } else { println(0) }; }
eq_a17|1 1 0|fn main() { let i = 0; while i < 2 { if Acct(1, st(i)).n == st(i) { println(1) } else { println(0) }; i = i + 1; }; }
eq_b1|1 0|fn main() { let b = { let z = st(1); z } == "s1"; println(if b { 1 } else { 0 }); }
eq_b2|1 0|fn main() { println(if ({ let z = st(1); z }) == "s1" { 1 } else { 0 }); }
eq_b5|1 0|fn main() { println(if "s1" == (if len(Nil) == 0 { let z = st(1); z } else { "q" }) { 1 } else { 0 }); }
eq_b6|1 0|fn f(z) { z } fn main() { println(if f(st(1)) == "s1" { 1 } else { 0 }); }
eq_b8|1 0|fn main() { println(if (match Cons(st(1), Nil) { Nil => "", Cons(h, t) => h }) == "s1" { 1 } else { 0 }); }
eq_b9|1 0|fn main() { let a = Acct(1, st(1)); println(if { let z = a.n; z } == "s1" { 1 } else { 0 }); }
eq_b10|1 0|fn main() { println(if { let z = st(1); let y = 2; z } == "s1" { 1 } else { 0 }); }
eq_h1|1 0|fn main() { let s = st(1); println(if s == { s = st(2); "s1" } { 1 } else { 0 }); }
eq_h2|1 0|fn main() { let a = Acct(1, st(1)); println(if a.n == { a.n = st(2); "s1" } { 1 } else { 0 }); }
eq_h5|1 0|fn main() { let a = Acct(1, st(1)); println(if a.n == { drop(a); "s1" } { 1 } else { 0 }); }
eq_h11|0 0|fn rf(s) { &s } fn main() { let s = st(1); println(if rf(&s) == rf(&st(2)) { 1 } else { 0 }); }
eq_h12|1 0|fn main() { let s = st(1); println(if (if len(Nil) == 0 { &s } else { st(3) }) == "s1" { 1 } else { 0 }); }
lent_r1|s7 0|fn main() { println(&Acct(1, st(7)).n); }
lent_r5|s7 0|fn main() { println(&(if len(Nil) == 0 { Acct(1, st(7)) } else { Acct(2, st(8)) }).n); }
lent_r8|s7 1 0|fn main() { let a = Acct(1, st(7)); println(&(if a.name > 0 { &a } else { Acct(2, st(8)) }).n); println(a.name); }
lent_r10|s7s7 0|fn main() { println(str_concat(&Acct(1, st(7)).n, &Acct(1, st(7)).n)); }
lent_r11|s7 0|fn rf(s) { &s } fn main() { println(rf(&Acct(1, st(7)).n)); }
lent_r12|101 s7 0|fn main() { println(&Acct(File(1), st(7)).n); }
lent_r7|2 2 0|fn sl(s) { str_len(s) } fn main() { let a = Acct(1, st(7)); println(sl(&a.n)); println(sl(&Acct(1, st(7)).n)); }
clo_c2|4 0|fn id(f) { f } fn mk(c, n) { id(if c > 0 { |k| k + n } else { |k| k }) } fn main() { let g = mk(str_len("a"), str_len("a")); println(g(3)); }
clo_c3|4 0|fn mk(n) { |k| k + n } fn main() { let g = mk(str_len("a")); println(g(3)); }
clo_c8|4 0|fn mk(n) { let g = |k| k + n; g } fn main() { println(mk(str_len("a"))(3)); }
clo_c9|4 0|fn mk(n) { if n > 0 { |k| k + n } else { |k| k - n } } fn main() { let g = mk(str_len("a")); println(g(3)); }
clo_c14|4 0|fn mk(n) { let g = if n > 0 { |k| k + n } else { |k| k - n }; g } fn main() { let g = mk(str_len("a")); println(g(3)); }
clo_c16|4 5 0|fn mk(n) { |k| k + n } fn main() { let g = mk(str_len("a")); println(g(3)); println(g(4)); }
clo_c17|4 0|fn id(f) { f } fn mk(n) { |k| k + n } fn main() { let g = id(id(mk(str_len("a")))); println(g(3)); }
clo_c20|4 0|fn ap(f) { f(3) } fn mk(n) { |k| k + n } fn main() { println(ap(mk(str_len("a")))); }
clo_c21|4 0|fn mk(n) { |k| k + n } fn go(n) { let g = if n > 0 { mk(n) } else { mk(2) }; g(3) } fn main() { println(go(str_len("a"))); }
clo_c23|4 7 0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); let i = 0; while i < 2 { println(g(3)); g = mk(n + 3); i = i + 1; } } fn main() { go(str_len("a")); }
clo_c27|4 0|fn ap(f) { f(3) } fn id(f) { f } fn go(n) { ap(id(|k| k + n)) } fn main() { println(go(str_len("a"))); }
clo_u1|5 4 0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(2); println(g(3)); let h = mk(n); h(3) } fn main() { println(go(str_len("a"))); }
clo_u4|4 6 0|fn mk(n) { |k| k + n } fn go(n) { println(mk(n)(3)); let h = mk(n + 2); println(h(3)); } fn main() { go(str_len("a")); }
clo_u6|4 0|fn mk(n) { let f = |k| k + n; let g = |i| f; g(0) } fn main() { let h = mk(str_len("a")); println(h(3)); }
clo_u9|2 0|fn mk(n) { |s| str_len(s) + n } fn main() { println(mk(str_len(""))(st(7))); }
clo_u10|101 2 0|fn mk(n) { |f| f.k + n } fn main() { println(mk(str_len("a"))(File(1))); }
clo_k12|4 5 0|fn mk(n) { |k| k + n } fn go(n) { let i = 0; while i < 2 { let g = mk(n + i); println(g(3)); i = i + 1; } } fn main() { go(str_len("a")); }
clo_k14|4 4 0|fn mk(n) { |k| k + n } fn w(f) { println(f(3)); f } fn go(n) { let h = w(mk(n)); println(h(3)); } fn main() { go(str_len("a")); }
clo_a2|4 5 0|fn go(n) { let g = |k| k + n; println(g(3)); g = |k| k + n + 1; println(g(3)); } fn main() { go(str_len("a")); }
clo_a3|4 0|fn go(n) { let g = |k| k; if n > 0 { g = |k| k + n; 0 } else { 0 }; g(3) } fn main() { println(go(str_len("a"))); }
clo_a6|5 0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); g = mk(g(n)); g(3) } fn main() { println(go(str_len("a"))); }
clo_a11|5 0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); { g = mk(n + 1); 0 }; g(3) } fn main() { println(go(str_len("a"))); }
clo_a12|7 0|fn mk(n) { |k| k + n } fn ap(f) { f(3) } fn go(n) { let g = mk(n); ap(g) + { g = mk(n - 1); ap(g) } } fn main() { println(go(str_len("a"))); }
clo_c13|101 1 0|fn id(f) { f } fn mk(x) { id(|k| { let n = x.k + k; drop(x); n }) } fn main() { let g = mk(File(1)); println(g(0)); }
OWN
# FV-62 to 68: records rule 8 shares, in branches and taken apart; copies of new
# values; a `let` in a `scope`; a place of several types that a `try` puts back.
while IFS='|' read -r name want prog; do own24_freed "own_shared_out_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
branch_a1|1 1 0|type Pt = Pt(s, q); fn g(k, p) { 1 } fn main() { let x1 = Pt(st(3), 1); println(g(0, if len(Nil) > 1 { x1 } else { &x1 })); println(g(0, 2)); }
branch_a2|1 0|type Pt = Pt(s, q); fn g(p) { 1 } fn main() { let x1 = Pt(st(3), 1); println(g(if len(Nil) > 1 { x1 } else { &x1 })); }
branch_a3|1 0|type Pt = Pt(s, q); fn g(p) { 1 } fn main() { let x1 = Pt(st(3), 1); println(g(if len(Nil) > 1 { &x1 } else { x1 })); }
branch_a4|1 s3 0|type Pt = Pt(s, q); fn g(p) { 1 } fn main() { let x1 = Pt(st(3), 1); println(g(if len(Nil) > 1 { x1 } else { &x1 })); println(x1.s); }
branch_a5|1 0|type Pt = Pt(s, q); fn g(p) { 1 } fn main() { let x1 = Pt(st(3), 1); println(g({ let z = 1; x1 })); }
branch_a6|1 s3 0|type Pt = Pt(s, q); fn g(p) { 1 } fn main() { let x1 = Pt(st(3), 1); println(g({ let z = 1; x1 })); println(x1.s); }
branch_a7|1 s3 0|type Pt = Pt(s, q); fn g(p) { 1 } fn main() { let x1 = Pt(st(3), 1); println(g(if len(Nil) > 1 { Pt(st(4), 1) } else { &x1 })); println(x1.s); }
branch_a8|1 s3 0|type Pt = Pt(s, q); fn g(p) { 1 } fn main() { let x1 = Pt(st(3), 1); println(g(if len(Nil) == 0 { Pt(st(4), 1) } else { &x1 })); println(x1.s); }
branch_b1|1 s3 0|type Pt = Pt(s, q); fn g(p) { 1 } fn main() { let x1 = Pt(st(3), 1); println(g(if len(Nil) > 1 { &x1 } else { &x1 })); println(x1.s); }
branch_b2|s3 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), 1); let y = Acct(if len(Nil) > 1 { x1 } else { &x1 }, 1); println(y.name.s); println(x1.s); }
branch_b3|s3 s3 0|type Pt = Pt(s, q); fn id(p) { p } fn main() { let x1 = Pt(st(3), 1); let y = id(if len(Nil) > 1 { Pt(st(4), 1) } else { &x1 }); println(y.s); println(x1.s); }
branch_b4|s3 s3 0|type Pt = Pt(s, q); fn id(p) { p } fn main() { let x1 = Pt(st(3), 1); let y = id({ let z = 1; &x1 }); println(y.s); println(x1.s); }
branch_b5|1 s3 0|type Pt = Pt(s, q); fn g(p) { 1 } fn rf(p) { &p } fn main() { let x1 = Pt(st(3), 1); println(g(if len(Nil) == 1 { Pt(st(4), 1) } else { rf(&x1) })); println(x1.s); }
branch_b6|1 s3 0|type Pt = Pt(s, q); fn g(p) { 1 } fn main() { let x1 = Acct(Pt(st(3), 1), 1); println(g(match &x1 { Acct(a, b) => if len(Nil) == 1 { Pt(st(4), 1) } else { a } })); println(x1.name.s); }
branch_b7|1 s3 0|type Pt = Pt(s, q); fn g(p) { 1 } fn main() { let x1 = Pt(st(3), 1); let r = &x1; println(g(if len(Nil) == 1 { Pt(st(4), 1) } else { r })); println(x1.s); }
branch_b8|1 s3 0|type Pt = Pt(s, q); fn g(p) { 1 } fn main() { let x1 = Pt(st(3), 1); drop(if len(Nil) == 1 { Pt(st(4), 1) } else { &x1 }); println(1); println(x1.s); }
branch_s1|102 1 0|fn main() { scope { spawn { println(1); } let x = File(2); 0 }; }
branch_s2|102 1 0|fn main() { scope { let x = File(2); spawn { println(1); } let y = x; 0 }; }
branch_s3|3 2 102 5 0|fn main() { println(scope { let x = File(2); spawn { println(x.k); } spawn { println(3); } let z = 5; z }); }
taken_a1|5 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), 1); println(match x1 { Pt(a, b) => 5 }); println(x1.s); }
taken_a2|5 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), Nil); println(match x1 { Pt(a, b) => 5 }); println(x1.s); }
taken_a3|5 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), Cons(1, Nil)); println(match x1 { Pt(a, b) => 5 }); println(x1.s); }
taken_a4|5 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), Cons(1, Nil)); println(match x1 { Pt(a, b) => len(b) + 4 }); println(x1.s); }
taken_a5|5 s3 0|type Pt = Pt(s, q); fn sh(p) { p.s } fn main() { let x1 = Pt(st(3), Cons(1, Nil)); println(match x1 { Pt(a, b) => 5 }); println(sh(x1)); }
taken_a6|5 s3 1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), Cons(1, Nil)); println(match x1 { Pt(a, b) => 5 }); println(x1.s); println(len(x1.q)); }
taken_a7|5 1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), Cons(st(1), Nil)); println(match x1 { Pt(a, b) => 5 }); println(len(x1.q)); }
taken_a8|5 1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), Cons(1, Nil)); println(match x1 { Pt(a, _) => 5 }); println(len(x1.q)); }
taken_a9|2 1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), Cons(1, Nil)); let y = match x1 { Pt(a, b) => Pt(a, Cons(2, b)) }; println(len(y.q)); println(len(x1.q)); }
taken_c1|1 2 0|fn main() { let l = Cons(Cons(1, Nil), Nil); println(match l { Nil => 0, Cons(h, t) => len(h) }); println(len(l) + len(l)); }
taken_c2|3 1 0|fn main() { let l = Cons(Cons(1, Nil), Nil); let a = match l { Nil => Nil, Cons(h, t) => Cons(5, Cons(6, h)) }; println(len(a)); println(len(l)); }
taken_c3|1 1 s1 0|type Pt = Pt(s, q); fn main() { let p = Pt(1, Pt(2, Pt(3, Cons(st(1), Nil)))); println(match p { Pt(a, b) => match b { Pt(c, d) => match d { Pt(e, f) => len(f) } } }); println(len(p.q.q.q)); println(p.q.q.q.head); }
taken_c4|s1 s1 0|fn f(a) { match a { Acct(x, n) => x } } fn main() { let a = Acct(Acct(st(1), 1), 2); let x = f(a); println(x.name); println(a.name.name); }
new_c2|1 0|fn main() { println(len(copy(Cons(st(4), Nil)))); }
new_c3|s4 0|fn main() { println(copy(Acct(1, st(4))).n); }
new_c4|1 0|fn main() { println(len(copy(&Cons(st(4), Nil)))); }
new_c5|1 0|fn mk(k) { Cons(st(k), Nil) } fn main() { let x = copy(mk(1)); println(len(x)); }
new_c6|1 0|fn mk(k) { Cons(st(k), Nil) } fn main() { let x = copy(if len(Nil) == 0 { mk(1) } else { mk(2) }); println(len(x)); }
new_c7|2 0|fn main() { let y = Cons(1, Nil); let x = copy(if len(Nil) == 0 { Cons(st(1), Cons(2, Nil)) } else { y }); println(len(x)); }
new_c8|1 0|fn main() { let x = copy({ let z = Cons(st(1), Nil); z }); println(len(x)); }
new_c9|1 0|fn main() { let x = copy(copy(Cons(st(1), Nil))); println(len(x)); }
new_c10|1 0|fn main() { let y = Acct(Cons(st(1), Nil), 1); let x = copy(y.name); println(len(x)); }
new_c11|1 0|fn main() { let x = copy(Acct(Cons(st(1), Nil), 1).name); println(len(x)); }
new_g2|1 0|fn main() { let c = shared(Cons(st(1), Nil)); println(len(get(c))); }
new_g3|1 0|fn main() { let c = shared(Cons(st(1), Nil)); let x = get(c); println(len(x)); }
new_g4|1 0|fn main() { println(len(get(shared(Cons(st(1), Nil))))); }
new_g5|s1 0|fn main() { let c = shared(Acct(1, st(1))); println(get(c).n); }
new_g9|1 0|fn main() { let c = shared(Cons(st(1), Nil)); set(c, Cons(st(2), Nil)); println(len(get(c))); }
new_s1|s2 0|fn main() { let x = st(2); scope { spawn { println((copy(x))); } 0 }; }
new_s2|s2 0|fn main() { let x = st(2); scope { spawn { println(copy(x)); } 0 }; }
new_s3|s2 0|fn main() { let x = st(2); println((copy(x))); }
new_s4|s2 s2 0|fn main() { let x = st(2); println((copy(x))); println(x); }
new_s5|s2 0|fn main() { let x = st(2); let g = |k| println((copy(x))); g(1); }
new_s6|1 s2 0|fn main() { let x = st(2); scope { spawn { println(x); } spawn { println(1); } 0 }; }
new_s7|1 s2 0|fn main() { let x = st(2); scope { spawn { println((copy(x))); } spawn { println(1); } 0 }; }
new_s8|s2 0|fn main() { let x = st(2); scope { spawn { println((copy(x))); } scope { 0 } }; }
new_s9|s2 0 0|fn main() { let x = st(2); scope { spawn { println((copy(x))); 0 } spawn { 0 } scope { 0 } 0 } println(0); }
new_t1|1 0|fn main() { let c = shared(Cons(st(1), Nil)); get(c); println(1); }
new_t2|1 0|fn main() { let c = shared(st(1)); get(c); println(1); }
new_t3|1 0|fn main() { copy(Cons(st(1), Nil)); println(1); }
new_t4|1 0|fn main() { let x = Cons(st(1), Nil); copy(x); copy(&x); println(len(x)); }
new_t5|a a 0|fn main() { println((copy("a"))); println(copy("a")); }
new_t6|1 0|fn main() { let s = st(1); println(if (copy(s)) == (copy(&s)) { 1 } else { 0 }); }
new_t7|s1 s1 0|fn main() { let s = st(1); let y = str_concat((copy(s)), ""); println(y); println(s); }
new_t8|1 1 0|fn main() { let x = Cons(st(1), Nil); let a = Acct(copy(x), 1); println(len(a.name)); println(len(x)); }
new_t9|1 1 0|fn mk(k) { copy(Cons(st(k), Nil)) } fn main() { let x = mk(1); println(len(x)); println(len(if len(x) > 0 { copy(x) } else { copy(mk(2)) })); }
new_u1|101 1 101 0|fn main() { let x = copy(Acct(File(1), 1)); println(x.name.k * 0 + 1); }
new_v1|1 0|fn f(p) { p } fn main() { let x = f(&Cons(st(1), Nil)); println(len(x)); }
new_v2|1 0|fn main() { let x = Acct(&Cons(st(1), Nil), 1); println(len(x.name)); }
new_v3|1 1 0|fn f(p) { p } fn main() { let y = Cons(st(1), Nil); let x = f(&y); println(len(x)); println(len(y)); }
new_v4|1 0|fn mc(k) { shared(Cons(st(k), Nil)) } fn main() { println(len(get(mc(1)))); }
new_v5|1 0|fn main() { let a = Acct(shared(Cons(st(1), Nil)), 2); println(len(get(a.name))); }
new_v6|1 0|fn main() { println(get(shared(1))); }
new_v7|1 0|fn f(p) { p } fn main() { let x = f(&(if len(Nil) == 0 { Cons(st(1), Nil) } else { Nil })); println(len(x)); }
new_v8|s1 0|fn main() { println(get(shared(st(1)))); }
new_w1|s3 0|fn main() { println(&get(shared(st(3)))); }
new_w2|s3 s3 0|fn main() { let c = shared(st(3)); println(&get(c)); println(get(c)); }
new_w3|1 0|fn main() { println(len(&get(shared(Cons(st(1), Nil))))); }
new_w4|1 0|fn main() { println(match &get(shared(Cons(st(1), Nil))) { Nil => 0, Cons(h, t) => 1 }); }
new_w6|101 1 0|fn f(x) { 1 } fn main() { println(f(&(scope { spawn { let z = 1; 0 } File(1) }))); }
new_w7|101 1 0|fn f(x) { 1 } fn main() { println(match &(try { may(0)?; } then { File(1) } else { File(2) }) { q => q.k }); }
new_w8|102 2 0|fn f(x) { 1 } fn main() { println((try { may(0 - 1)?; } then { File(1) } else { File(2) }).k); }
try_a1|1 s2 0|fn putc(c, x) { set(c, x); 1 } fn main() { let y = shared(Nil); let c = shared(st(1)); try { putc(c, st(2)); } println(1); println(get(c)); }
try_a2|1 s2 0|fn putc(c, x) { set(c, x); 1 } fn main() { let y = shared(Nil); let c = shared(st(1)); putc(c, st(2)); println(1); println(get(c)); }
try_a3|1 s2 0|fn putc(c, x) { set(c, x); 1 } fn main() { let c = shared(st(1)); try { putc(c, st(2)); } println(1); println(get(c)); }
try_a4|1 s2 0|fn main() { let y = shared(Nil); let c = shared(st(1)); try { set(c, st(2)); } println(1); println(get(c)); }
try_a5|1 1 0|fn putc(c, x) { set(c, x); 1 } fn main() { let y = shared(st(1)); let c = shared(Nil); try { putc(c, Cons(1, Nil)); } println(1); println(len(get(c))); }
try_a6|1 s1 0|fn putc(c, x) { set(c, x); 1 } fn main() { let y = shared(Nil); let c = shared(st(1)); try { putc(c, st(2)); may(0 - 1)?; } println(1); println(get(c)); }
try_a7|1 s2 1|fn putc(c, x) { set(c, x); 1 } fn main() { let y = shared(Cons(1, Nil)); let c = shared(st(1)); try { putc(c, st(2)); } println(1); println(get(c)); putc(y, Nil) }
try2_k1|1 s2 0|fn main() { let y = shared(Nil); let c = shared(st(1)); set(c, st(2)); println(1); println(get(c)); }
try2_k2|1 s2 0|fn main() { let y = shared(3); let c = shared(st(1)); try { set(c, st(2)); } println(1); println(get(c)); }
try2_k3|1 s2 0|fn main() { let y = shared(st(5)); let c = shared(st(1)); try { set(c, st(2)); } println(1); println(get(c)); }
try2_k4|1 s2 0|fn main() { let y = Acct(Nil, 1); let c = Acct(st(1), 2); try { c.name = st(2); } println(1); println(c.name); }
try2_k5|1 s2 0|fn main() { let y = Acct(Nil, 1); let c = Acct(st(1), 2); c.name = st(2); println(1); println(c.name); }
try2_k6|1 s1 0|fn main() { let y = Acct(Nil, 1); let c = Acct(st(1), 2); try { c.name = st(2); may(0 - 1)?; } println(1); println(c.name); }
cp_m1|s1 s1 0|fn main() { let y = Acct(Nil, 1); let c = Acct(st(1), 2); let z = copy(c.name); println(z); println(c.name); }
cp_m2|s1 s1 0|fn main() { let y = Acct(Nil, 1); let c = Acct(st(1), 2); { let z = copy(c.name); println(z); 0 }; println(c.name); }
cp_m3|s1 0|fn main() { let y = Acct(Nil, 1); let c = Acct(st(1), 2); { let z = copy(c.name); 0 }; println(c.name); }
cp_m4|s2 0|fn main() { let y = Acct(Nil, 1); let c = Acct(st(1), 2); { let z = copy(c.name); c.name = st(2); 0 }; println(c.name); }
cp_m5|s1 0|fn main() { let y = Acct(Nil, 1); let c = Acct(st(1), 2); let d = copy(c); c.name = st(2); println(d.name); }
cp2_n1|s2 0|fn main() { let y = Acct(Nil, 1); let c = Acct(st(1), 2); { let z = copy(c.name); c.name = st(2); drop(z); 0 }; println(c.name); }
cp2_n2|s2 0|fn main() { let y = Acct(Nil, 1); let c = Acct(st(1), 2); { let z = copy(c.name); { c.name = st(2); 0 }; if c.n == 1 { let o = c.name; c.name = z; 0 } else { drop(z); 0 } }; println(c.name); }
bor_r5|3 0|fn main() { let x = 1; let g = |k| { x = 3; 0 }; g(1); println(x); }
bor_r6|101 2 102 0|fn main() { let x = File(1); let g = |k| { x = File(2); 0 }; g(1); println(x.k); }
bor_r7|7 0|fn main() { let a = Acct(st(1), 2); { let y = &mut a; let g = |k| { y.n = 7; 0 }; g(1); 0 }; println(a.n); }
bor_r8|s5 0|fn main() { let a = Acct(st(1), 2); { let y = &mut a; let g = |k| { y.name = st(5); 0 }; g(1); 0 }; println(a.name); }
OWN
# FV-69: a shared record a closure or a task captures, and binds again.
while IFS='|' read -r name want prog; do own24_freed "own_shared_out_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
cap_q3|1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); scope { spawn { let x = if len(Nil) == 0 { x1 } else { x1 }; 0 } 0 }; println(1); }
cap_q4|1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { let x = if k == 1 { x1 } else { x1 }; 0 }; g(1); println(1); }
cap_q5|1 1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { let x = if k == 1 { x1 } else { x1 }; 0 }; g(1); println(1); g(2); println(1); }
cap_q6|s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { let x = if k == 1 { x1 } else { x1 }; 0 }; g(1); println(x1.s); }
cap_q7|1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let x = if len(Nil) == 0 { x1 } else { x1 }; println(1); }
cap_q8|1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { let x = { let z = 1; x1 }; 0 }; g(1); println(1); }
cap_q9|1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { let x = match k { 1 => x1, _ => x1 }; 0 }; g(1); println(1); }
cap_q10|1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { { let x22 = { { println(1); x1 } }; 0 } }; g(1); }
cap_q11|7 s25 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(2), 1); let g = |k| { { let x22 = { { println(7); x1 } }; st(25) } }; println(g(1)); }
cap_q12|s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { if k == 1 { x1 } else { x1 } }; println(g(1).s); }
cap_q15|1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { let x = if k == 1 { x1 } else { Pt(st(1), st(2)) }; 0 }; g(1); println(1); }
cap_q16|1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { let x = x1; 0 }; g(1); println(1); }
cap_q17|1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { let x = x1; let y = x1; 0 }; g(1); println(1); }
cap_q19|1 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { if k == 1 { drop(x1); 0 } else { drop(x1); 0 } }; g(1); println(1); }
cap_r1|1 0|type Pt = Pt(s, q); fn ap(f) { f(1) } fn main() { let x1 = Pt(st(3), st(5)); ap(|k| { let x = { let z = 1; x1 }; 0 }); println(1); }
cap_r2|1 s3 0|type Pt = Pt(s, q); fn ap(f) { f(1) } fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { let x = { let z = 1; x1 }; 0 }; ap(g); ap(g); println(1); println(x1.s); }
cap_r3|1 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); fn g(k) { let x = { let z = 1; x1 }; 0 } g(1); g(2); println(1); println(x1.s); }
cap_r4|1 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = if len(Nil) == 0 { |k| { let x = { let z = 1; x1 }; 0 } } else { |k| k }; g(1); println(1); println(x1.s); }
cap_r5|1 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); (|k| { let x = { let z = 1; x1 }; 0 })(1); println(1); println(x1.s); }
cap_r6|1 s3 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { let h = |j| { let x = { let z = 1; x1 }; println(x.s); 0 }; h(1); 0 }; println(1); g(1); println(x1.s); }
cap_r7|1 s5 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let y1 = Pt(st(4), st(6)); scope { spawn { let x = { let z = 1; x1 }; let y = if len(Nil) == 0 { y1 } else { x1 }; 0 } spawn { let y = { let z = 1; x1 }; 0 } 0 }; println(1); println(x1.q); }
cap_r9|1 1 0|type Pt = Pt(s, q); fn main() { let i = 2; while i > 0 { let x1 = Pt(st(3), st(5)); let g = |k| { let x = { let z = 1; x1 }; 0 }; g(1); println(1); i = i - 1; } }
cap_r10|s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| { if k == 1 { let x = { let z = 1; x1 }; 0 } else { 0 } }; g(2); println(x1.s); }
cap_t1|1 s3 0|type Pt = Pt(s, q); fn ap(f) { f(1) } fn main() { let x1 = Pt(st(3), st(5)); let h = |k| { let x = { let z = 1; x1 }; 0 }; ap(if len(Nil) == 0 { h } else { |k| { let x = { let z = 1; x1 }; 0 } }); h(1); println(1); println(x1.s); }
cap_t2|1 s3 0|type Pt = Pt(s, q); fn ap(f) { f(1) } fn main() { let x1 = Pt(st(3), st(5)); let h = |k| { let x = { let z = 1; x1 }; 0 }; ap(if len(Nil) == 1 { h } else { |k| { let x = { let z = 1; x1 }; 0 } }); h(1); println(1); println(x1.s); }
cap_t3|1 s3 0|type Pt = Pt(s, q); fn ap(f) { f(1) } fn main() { let x1 = Pt(st(3), st(5)); let h = |k| { let x = { let z = 1; x1 }; 0 }; (if len(Nil) == 0 { h } else { |k| { let x = { let z = 1; x1 }; 0 } })(1); h(1); println(1); println(x1.s); }
cap_t4|1 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); (|k| k)(1); (|k| x1.s)(1); println(1); println(x1.s); }
cap_t5|1 0|type Pt = Pt(s, q); fn ap(f, g) { f(1); g(1) } fn main() { let x1 = Pt(st(3), st(5)); let y1 = Pt(st(3), st(5)); ap(|k| { let x = { let z = 1; x1 }; 0 }, |k| { let x = { let z = 1; y1 }; let y = if k == 1 { x1 } else { y1 }; 0 }); println(1); }
cap_t6|1 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let g = |k| k; g = |k| { let x = { let z = 1; x1 }; 0 }; g(1); println(1); println(x1.s); }
cap_e1|4 0|fn main() { let n = str_len("aaa"); println((|k| k + n)(1)); }
cap_e2|4 0|fn main() { let n = str_len("aaa"); println(({ |k| k + n })(1)); }
cap_e3|s3 0|fn main() { let n = st(3); println((|k| n)(1)); }
cap_f1|1 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); let h = |k| { let x = { let z = 1; x1 }; 0 }; (if len(Nil) == 1 { h } else { |k| { let x = { let z = 1; x1 }; 0 } })(1); h(1); println(1); println(x1.s); }
cap_f2|1 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); (if len(Nil) == 1 { |k| 0 } else { |k| { let x = { let z = 1; x1 }; 0 } })(1); println(1); println(x1.s); }
cap_f3|1 s3 0|type Pt = Pt(s, q); fn main() { let x1 = Pt(st(3), st(5)); ({ let w = 2; |k| { let x = { let z = 1; x1 }; w } })(1); println(1); println(x1.s); }
cap_f4|101 1 0|fn main() { let x1 = File(1); println((|k| { let n = x1.k; drop(x1); n })(1)); }
cap_f5|1 101 0|fn main() { let x1 = File(1); println((|k| x1.k)(1)); }
cap_f9|s3s3 0|fn main() { let s = st(3); println((|a, b| str_concat(a, s))(s, 1)); }
OWN
# FV-70: a closure that nothing calls is freed too. FV-71: a variable given
# closures whose captures' types come late was refused ("has no type").
while IFS='|' read -r name want prog; do own24_freed "own_shared_out_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
nev_a1|1 0|fn main() { let b = Cons(1, Nil); let a = Cons(1, Nil); let g = |k| len(a) + k; println(g(0)); g = |k| len(b) + k; 0 }
nev_a2|1 0|fn main() { let a = Cons(1, Nil); let g = |k| len(a) + k; println(g(0)); g = |k| len(a) + k + 1; 0 }
nev_a3|0|fn main() { let a = Cons(1, Nil); let g = |k| len(a) + k; g = |k| len(a) + k + 1; 0 }
nev_a4|2 0|fn main() { let a = Cons(1, Nil); let g = |k| len(a) + k; g = |k| len(a) + k + 1; println(g(0)); 0 }
nev_a6|1 0|fn main() { let a = 1; let g = |k| a + k; println(g(0)); g = |k| a + k + 1; 0 }
nev_b1|3 0|fn ig(f) { 3 } fn main() { let a = Cons(1, Nil); println(ig(|k| len(a) + k)); 0 }
nev_b2|3 0|fn ig(f) { 3 } fn main() { let a = Cons(1, Nil); let g = |k| len(a) + k; println(ig(g)); 0 }
nev_b3|3 0|fn ig(f) { 3 } fn main() { let a = Cons(1, Nil); println(ig(if len(a) > 0 { |k| len(a) + k } else { |k| k + len(a) + 1 })); 0 }
nev_b4|0 0|fn ap(f, c) { if c > 1 { f(1) } else { 0 } } fn main() { let a = Cons(1, Nil); println(ap(|k| len(a) + k, 0)); 0 }
nev_b5|2 0|type H = H(f, n); fn main() { let a = 1; let h = H(|k| a + k, 2); println(h.n); 0 }
nev_b6|2 0|type H = H(f, n); fn main() { let a = Cons(1, Nil); let h = H(|k| len(a) + k, 2); println(h.n); 0 }
nev_b7|3 0|fn mk(n) { |k| k + n } fn ig(f) { 3 } fn main() { println(ig(mk(1))); 0 }
nev_b8|3 0|fn mk(n) { |k| k + n } fn ig(f) { 3 } fn main() { let g = mk(1); println(ig(g)); 0 }
nev_c3|2 101 0|fn main() { let x = File(1); let n = 1; let g = |k| n + k; println(g(1)); g = |k| { drop(x); k + n }; 0 }
nev_c4|2 0|fn main() { let s = st(1); let n = 1; let g = |k| n + k; println(g(1)); g = |k| { let t = s; k }; 0 }
nev_c5|3 1 0|fn main() { let a = Acct(st(1), 2); let c = &a; let n = 1; let g = |k| n + k; println(g(2)); g = |k| { let y = if k > 0 { c } else { c }; k }; println(len(Cons(a, Nil))); 0 }
nev_c6|2 0|fn main() { let n = 1; let g = |k| n + k; println(g(1)); g = if n > 0 { |k| k + n + 1 } else { |k| k - n }; 0 }
nev_c7|2 0|fn mk(n) { |k| k * n } fn main() { let n = 1; let g = |k| n + k; println(g(1)); g = mk(4); 0 }
nev_c8|2 5 0|fn main() { let n = 1; let g = |k| n + k; println(g(1)); g = |k| n; g = |k| n + 1; println(5); 0 }
nev_c9|2 7 0|fn main() { let a = Cons(1, Nil); let r = if len(a) > 5 { |k| k + len(a) } else { |k| len(a) }; println(2); let q = |j| r; println(7); 0 }
nev_d2|2 0|fn main() { let n = 1; let g = |k| { n = k; n }; println(g(2)); 0 }
nev_d3|2 5 0|fn main() { let n = 1; let g = |k| n + k; println(g(1)); let h = |k| { n = k; n }; println(h(5)); 0 }
nev_e1|2 0|fn mk(n) { |k| k * n } fn main() { let n = 1; let g = |k| n + k; println(g(1)); g = mk(4); 0 }
nev_e2|2 8 0|fn mk(n) { |k| k * n } fn main() { let n = 1; let g = |k| n + k; println(g(1)); g = mk(4); println(g(2)); 0 }
nev_e3|2 0|fn main() { let n = 1; let g = |k| n + k; println(g(1)); g = |k| k * n; 0 }
nev_e4|2 0|fn main() { let g = |k| k + 1; println(g(1)); g = |k| k * 2; 0 }
nev_e5|2 0|fn main() { let n = 1; let g = |k| n + k; println(g(1)); g = |k| k * 2; 0 }
nev_e6|2 0|fn main() { let n = 1; let g = |k| n + k; println(g(1)); g = |k| { let t = n; k }; 0 }
nev_e7|2 0|fn main() { let s = st(1); let n = 1; let g = |k| n + k; println(g(1)); g = |k| { let t = s; k }; 0 }
nev_e8|2 0|fn main() { let s = Cons(1, Nil); let n = 1; let g = |k| n + k; println(g(1)); g = |k| { let t = s; k }; 0 }
nev_h1|2 8 0|fn mk(n) { |k| k * n } fn main() { let g = |k| 1 + k; println(g(1)); g = mk(4); println(g(2)); 0 }
nev_h2|2 8 0|fn mk(n) { |k| k * n } fn main() { let g = mk(2); println(g(1)); g = mk(4); println(g(2)); 0 }
nev_h3|2 8 0|fn mk(n) { |k| k * n } fn main() { let n = 1; let g = |k| n + k; println(g(1)); g = mk(n + 3); println(g(2)); 0 }
nev_h4|2 8 0|fn mk(n) { |k| k * n } fn mj(n) { |k| k + n } fn main() { let g = mj(1); println(g(1)); g = mk(4); println(g(2)); 0 }
nev_h5|2 3 0|fn main() { let s = st(1); let n = 1; let g = |k| n + k; println(g(1)); g = |k| { let t = s; k + 1 }; println(g(2)); 0 }
nev_h6|2 3 0|fn main() { let s = "a"; let n = 1; let g = |k| n + k; println(g(1)); g = |k| { let t = s; k + 1 }; println(g(2)); 0 }
nev_h7|2 3 0|fn main() { let s = Cons(1, Nil); let n = 1; let g = |k| n + k; println(g(1)); g = |k| { let t = &s; k + 1 }; println(g(2)); 0 }
nev_i1|2 8 0|fn mk(n) { |k| k * n } fn mj(n) { |k| k + n } fn main() { let g = mk(2); println(g(1)); g = mj(6); println(g(2)); 0 }
nev_i2|2 2 0|fn main() { let n = 1; let g = |k| n + k; println(g(1)); g = |k| k * n; println(g(2)); 0 }
nev_i3|2 4 0|fn main() { let n = 1; let m = st(2); let g = |k| n + k; println(g(1)); g = |k| k * len(Cons(m, Cons(n, Nil))); println(g(2)); 0 }
nev_i4|2 4 0|fn main() { let n = 1; let m = 2; let g = |k| n + k; println(g(1)); g = |k| k * (m + n - 1); println(g(2)); 0 }
nev_i5|2 4 0|fn main() { let n = 1; let m = len(Cons(1, Cons(1, Nil))); let g = |k| n + k; println(g(1)); g = |k| k * m; println(g(2)); 0 }
nev_u1|1 0 1 0|fn main() { let b = Cons(1, Nil); let r = |k| len(b) + k; println(r(0)); { let l = Nil; r = |k| len(l) + k; println(r(0)); r = |k| len(b) + k; 0 }; println(r(0)); }
nev_u2|1 0 0|fn main() { let b = Cons(1, Nil); let r = |k| len(b) + k; println(r(0)); { let l = Nil; r = |k| len(l) + k; println(r(0)); r = |k| len(b) + k; 0 }; }
nev_u3|1 1 0|fn main() { let b = Cons(1, Nil); let r = |k| len(b) + k; println(r(0)); r = |k| len(b) + k + 0; println(r(0)); }
nev_u4|1 0 0|fn main() { let b = Cons(1, Nil); let r = |k| len(b) + k; println(r(0)); let l = Nil; r = |k| len(l) + k; println(r(0)); }
nev_u5|1 1 0|fn main() { let b = Cons(1, Nil); let r = |k| len(b) + k; println(r(0)); { r = |k| len(b) + k; println(r(0)); 0 }; }
nev_u6|1 1 1 0|fn main() { let b = Cons(1, Nil); let r = |k| len(b) + k; println(r(0)); { let l = Cons(1, Nil); r = |k| len(l) + k; println(r(0)); r = |k| len(b) + k; 0 }; println(r(0)); }
OWN
# FV-72: a field moved out on some path, then assigned: its old value is dropped if
# it is still there.
while IFS='|' read -r name want prog; do own24_freed "own_shared_out_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
fld_a1|101 102 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x.r = if c > 0 { File(2) } else { x.r }; 0 } fn main() { go(1); go(0); 0 }
fld_a3|101 102 101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x.r = if c > 0 { eat(x.r); File(2) } else { File(2) }; 0 } fn main() { go(1); go(0); 0 }
fld_a4|101 102 101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x.r = if c > 0 { eat(x.r); File(2) } else { File(2) }; 0 } fn main() { go(1); go(0); 0 }
fld_a5|101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x.r = { let y = x.r; eat(y); File(2) }; 0 } fn main() { go(1); 0 }
fld_a6|101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x.r = x.r; 0 } fn main() { go(1); 0 }
fld_a9|101 102 101 0|type B = B(r, n); fn up(x, c) { x.r = if c > 0 { File(2) } else { x.r }; 0 } fn go(c) { let x = B(File(1), 1); up(&mut x, c); 0 } fn main() { go(1); go(0); 0 }
fld_b1|101 103 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let i = 0; while i < 3 { i = i + 1; x.r = if i > c { File(i) } else { x.r } }; 0 } fn main() { go(2); 0 }
fld_b2|101 102 103 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let i = 0; while i < 3 { i = i + 1; x.r = if i > c { File(i) } else { x.r } }; 0 } fn main() { go(1); 0 }
fld_b3|101 102 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x.r = match c { 0 => x.r, _ => File(2) }; 0 } fn main() { go(1); go(0); 0 }
fld_b5|0|type B = B(r, n); fn go(c) { let x = B(st(1), 1); x.r = if c > 0 { st(2) } else { x.r }; 0 } fn main() { go(1); go(0); 0 }
fld_b6|101 102 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let y = if c > 0 { File(2) } else { x.r }; x.r = y; 0 } fn main() { go(1); go(0); 0 }
fld_b7|101 102 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x.r = if c > 0 { File(2) } else if c < 0 { File(3) } else { x.r }; 0 } fn main() { go(1); go(0); 0 }
fld_b8|101 102 103 0|type B = B(r, n); fn go(c) { let x = B(File(1), File(3)); x.r = if c > 0 { File(2) } else { x.r }; 0 } fn main() { go(1); 0 }
fld_b9|101 104 0|type B = B(r, n); fn id(f) { f } fn go(c) { let x = B(File(1), 1); x.r = if c > 0 { File(4) } else { id(x.r) }; 0 } fn main() { go(1); 0 }
fld_c2|101 102 101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); if c > 0 { eat(x.r) } else { 0 }; x.r = File(2); 0 } fn main() { go(1); go(0); 0 }
fld_c4|101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); eat(x.r); x.r = File(2); 0 } fn main() { go(1); 0 }
fld_c5|101 102 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x.r = { let o = x.r; if c > 0 { eat(o); File(2) } else { o } }; 0 } fn main() { go(1); go(0); 0 }
fld_c6|101 102 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let y = &mut x; y.r = if c > 0 { File(2) } else { y.r }; 0 } fn main() { go(1); go(0); 0 }
fld_c7|101 102 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let g = @@ { x.r = if c > 0 { File(2) } else { x.r }; 0 }; g(); 0 } fn main() { go(1); go(0); 0 }
fld_d1|101 102 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x.r = if c > 0 { File(2) } else { let y = x.r; y }; 0 } fn main() { go(1); go(0); 0 }
fld_d2|101 102 101 0|type B = B(r, n); fn id(f) { f } fn go(c) { let x = B(File(1), 1); x.r = if c > 0 { File(2) } else { id(x.r) }; 0 } fn main() { go(1); go(0); 0 }
fld_d4|101 102 0|type B = B(r, n); fn go(c, d) { let x = B(File(1), 1); let y = if c > 0 { x.r } else { File(3) }; x.r = if d > 0 { File(2) } else { File(4) }; 0 } fn main() { go(1, 1); 0 }
fld_d5|101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x.r = if c > 0 { File(2) } else { x.r }; x.r = if c > 0 { x.r } else { File(3) }; 0 } fn main() { go(1); 0 }
fld_d6|101 102 101 0|type B = B(r, n); fn go(x, c) { x.r = if c > 0 { File(2) } else { x.r }; 0 } fn main() { go(B(File(1), 1), 1); go(B(File(1), 1), 0); 0 }
fld_d7|101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x = B(if c > 0 { File(2) } else { x.r }, 1); 0 } fn main() { go(1); 0 }
fld_f3|101 102 104 103 105 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); eat(x.r); { let x = B(File(2), 1); if c > 0 { eat(x.r) } else { 0 }; x.r = File(4); 0 }; if c > 0 { x.r = File(3) } else { x.r = File(3) }; x.r = File(5); 0 } fn main() { go(0); 0 }
fld_f4|101 103 102 0|type B = B(r, n); fn go(c, x) { eat(x.r); x.r = File(3); 0 } fn main() { go(1, B(File(1), 1)); let y = B(File(2), 1); 0 }
fld_f5|101 107 108 109 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); eat(x.r); let i = 7; while i < c { x.r = File(i); i = i + 1; }; x.r = File(9); 0 } fn main() { go(9); 0 }
fld_f6|101 109 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); eat(x.r); let i = 7; while i < c { x.r = File(i); i = i + 1; }; x.r = File(9); 0 } fn main() { go(len(Cons(1, Nil))); 0 }
fld_f7|true true 0|type B = B(r, n); fn go(c) { let x = B(st(1), 1); let s = st(9); if c > 0 { drop(x.r); 0 } else { 0 }; x.r = s; println(x.r == s); 0 } fn main() { go(1); go(0); 0 }
fld_f8|109 101 102 107 108 104 103 109 101 107 108 104 103 0|type B = B(r, q); fn go(c) { let x = B(File(1), File(3)); let z = B(File(9), File(8)); eat(z.r); x.r = if c > 0 { File(2) } else { x.r }; if c > 0 { x.r = File(4); 0 } else { x.r = File(4); 0 }; z.r = File(7); 0 } fn main() { go(1); go(0); 0 }
fld_f9|101 105 106 0|type B = B(r, n); fn go(c, d) { let x = B(File(1), 1); if c > 0 { eat(x.r); if d > 0 { x.r = File(5); 0 } else { 0 } } else { 0 }; x.r = File(6); 0 } fn main() { go(1, 1); 0 }
fld_h1|101 105 106 101 106 101 106 101 106 0|type B = B(r, n); fn go(c, d) { let x = B(File(1), 1); if c > 0 { eat(x.r); if d > 0 { x.r = File(5); 0 } else { 0 } } else { 0 }; x.r = File(6); 0 } fn main() { go(1, 1); go(1, 0); go(0, 1); go(0, 0); 0 }
fld_h2|102 101 102 101 0|type B = B(r, n); fn go(c) { let x = B(Cons(File(1), Nil), 1); x.r = if c > 0 { Cons(File(2), x.r) } else { Cons(File(2), x.r) }; 0 } fn main() { go(1); go(0); 0 }
fld_h3|101 102 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let g = |c| x.r = if c > 0 { File(2) } else { x.r }; g(c); 0 } fn main() { go(1); go(0); 0 }
fld_h4|101 102 101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let g = |c| if c > 0 { eat(x.r); x.r = File(2); 0 } else { x.r = File(2); 0 }; g(c); 0 } fn main() { go(1); go(0); 0 }
fld_h5|102 103 104 101 0|type B = B(r, n); fn go(c, x) { let y = &mut x; if c > 0 { eat(y.r) } else { 0 }; y.r = File(c + 3); 0 } fn main() { let b = B(File(2), 1); go(0, &mut b); go(1, &mut b); b.r = File(1); 0 }
fld_h7|101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let y = x; if c > 0 { eat(y.r) } else { 0 }; y.r = File(2); 0 } fn main() { go(0); 0 }
fld_h8|101 102 103 101 102 103 0|type B = B(r, n); fn go(c) { let i = 0; while i < 2 { let x = B(File(1), 1); if i > 0 { eat(x.r) } else { 0 }; x.r = File(2); x.r = File(3); i = i + 1; }; 0 } fn main() { go(0); 0 }
fld_h9|101 101 0|type B = B(r, n); fn go(c) { let x = B(Cons(File(1), Nil), 1); x.r = if c > 0 { Nil } else { x.r }; 0 } fn main() { go(1); go(0); 0 }
fld_j5|0|type B = B(r, n); fn go(c) { let x = B(Cons(st(1), Nil), 1); x = B(Cons(st(2), x.r), 2); 0 } fn main() { go(1); 0 }
fld_j6|0|type B = B(r, n); fn go(c) { let x = B(Cons(st(1), Nil), 1); eat(x.r); x = B(Nil, 2); 0 } fn main() { go(1); 0 }
fld_j7|0|type B = B(r, n); fn go(c) { let x = B(Cons(st(1), Nil), 1); if c > 0 { eat(x.r) } else { 0 }; x = B(Nil, 2); 0 } fn main() { go(1); go(0); 0 }
fld_k1|0|type B = B(r, n); fn go(c) { let x = B(st(1), 1); eat(x.r); x = B(st(2), 2); 0 } fn main() { go(1); 0 }
fld_k2|0|fn go(c) { let s = Stack(Nil, 0); let i = 0; while i < c { s = Stack(Cons(i, s.items), s.n + 1); i = i + 1; }; s.n - c } fn main() { go(3) }
fld_i1|101 102 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let g = |c| { x.r = if c > 0 { File(2) } else { x.r } }; g(c); 0 } fn main() { go(1); go(0); 0 }
fld_i2|101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let g = |c| x.r = { eat(x.r); File(2) }; g(c); 0 } fn main() { go(1); 0 }
fld_i3|101 102 101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let y = &mut x; if c > 0 { eat(y.r); 0 } else { 0 }; y.r = File(2); 0 } fn main() { go(1); go(0); 0 }
fld_i4|101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let g = |c| if c > 0 { x.r = { eat(x.r); File(2) } } else { 0 }; g(c); 0 } fn main() { go(1); 0 }
fld_i5|101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let g = |c| (x.r = { eat(x.r); File(2) }) + c; g(c); 0 } fn main() { go(1); 0 }
fld_i6|101 102 101 102 0|type B = B(r, n); fn main() { let c = len(Cons(1, Nil)); let i = 0; while i < 2 { let x = B(File(1), 1); if i < c { eat(x.r) } else { 0 }; x.r = File(2); i = i + 1; }; 0 }
fld_i7|101 102 101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let g = |c| match c { 0 => { eat(x.r); x.r = File(2); 0 }, _ => { x.r = File(2); 0 } }; g(c); 0 } fn main() { go(1); go(0); 0 }
fld_i8|101 102 104 103 0|type B = B(r, q); fn go(c) { let x = B(File(1), File(3)); let y = B(x.r, 0); x.r = { y.r = if c > 0 { File(2) } else { y.r }; File(4) }; 0 } fn main() { go(1); 0 }
fld_l1|101 102 101 0|type B = B(r, n); fn go(c, d) { let x = B(File(1), 1); let q = may(d)?; x.r = if c > 0 { File(2) } else { x.r }; 0 } fn main() { let a = try { go(1, 1)? } then { 1 } else { 2 }; let b = try { go(0, 1)? } then { 1 } else { 2 }; 0 }
fld_l4|101 105 104 0|type B = B(r, n); fn go(c, d) { let x = B(File(1), 1); match d { 0 => eat(x.r), _ => 0 }; match d { 0 => { x.r = File(5); 0 }, _ => { x.r = File(6); 0 } }; x.r = File(4); 0 } fn main() { go(1, 0); 0 }
fld_l5|101 105 104 101 106 104 0|type B = B(r, n); fn go(c, d) { let x = B(File(1), 1); match d { 0 => eat(x.r), _ => 0 }; match d { 0 => { x.r = File(5); 0 }, _ => { x.r = File(6); 0 } }; x.r = File(4); 0 } fn main() { go(1, 0); go(1, 1); 0 }
fld_q1|0|type B = B(r, n); type M = M(k); must M by fin; fn fin(m) { drop(m); 0 } fn go(c) { let x = B(M(1), 1); fin(x.r); x.r = M(2); fin(replace(x.r, M(3))); fin(x.r); x.r = M(4); fin(x.r); x.r = M(5); match x { B(r, n) => fin(r) }; 0 } fn main() { go(1); 0 }
fld_q2|0|type B = B(r, n); type M = M(k); must M by fin; fn fin(m) { drop(m); 0 } fn go(c) { let x = B(M(1), 1); fin(x.r); let i = 0; while i < c { x.r = M(6); fin(x.r); x.r = M(7); fin(x.r); i = i + 1; }; x.r = M(5); match x { B(r, n) => fin(r) }; 0 } fn main() { go(2); 0 }
fld_q3|3 101 102 105 106 107 0|type B = B(r, q); fn go(c) { let x = B(File(1), File(5)); println(3); eat(replace(x.r, File(2))); eat(replace(x.r, File(6))); eat(replace(x.q, File(7))); 0 } fn main() { go(1); 0 }
fld_q4|101 105 106 101 106 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let i = 0; while i < 1 { if c > 0 { eat(x.r); x.r = File(5); 0 } else { 0 }; i = i + 1; }; x.r = File(6); 0 } fn main() { go(1); go(0); 0 }
fld_q5|101 102 103 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let i = 0; while i < c { if i > 0 { eat(x.r); 0 } else { 0 }; x.r = File(i + 2); i = i + 1; }; 0 } fn main() { go(2); go(len(Nil)); 0 }
fld_q6|101 106 107 106 107 105 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); eat(x.r); let i = 0; while i < c { x.r = File(6); eat(x.r); x.r = File(7); eat(x.r); i = i + 1; }; x.r = File(5); 0 } fn main() { go(2); 0 }
fld_q7|101 106 107 106 107 105 101 105 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); eat(x.r); let i = 0; while i < c { x.r = File(6); eat(x.r); x.r = File(7); i = i + 1; }; x.r = File(5); 0 } fn main() { go(2); go(len(Nil)); 0 }
OWN
# FV-73, 74: a variable assigned while a field of it is moved out: what is left of its
# old value is dropped, once, and a field another holder has is counted.
while IFS='|' read -r name want prog; do own24_freed "own_shared_out_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
ren_a1|101 102 0|type B = B(r, n); fn main() { let x = B(File(1), 1); eat(x.r); x = B(File(2), 1); 0 }
ren_a2|101 0|type B = B(r, n); fn main() { let x = B(File(1), 1); x = B(x.r, 2); 0 }
ren_a3|101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); if c > 0 { eat(x.r) } else { 0 }; x = B(File(2), 1); 0 } fn main() { go(1); 0 }
ren_a4|101 102 101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); if c > 0 { eat(x.r) } else { 0 }; x = B(File(2), 1); 0 } fn main() { go(1); go(0); 0 }
ren_a5|103 101 0|type B = B(r, n); fn main() { let x = B(File(1), File(3)); x = B(x.r, 2); 0 }
ren_a6|101 109 102 103 0|type B = B(r, n, z); fn main() { let x = B(File(1), File(2), File(3)); eat(x.r); x.r = File(9); 0 }
ren_a7|101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x = if c > 0 { B(x.r, 2) } else { x }; 0 } fn main() { go(1); 0 }
ren_a8|101 101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x = if c > 0 { B(x.r, 2) } else { B(File(2), 1) }; 0 } fn main() { go(1); go(0); 0 }
ren_a9|101 0|type B = B(r, n); type C = C(b, k); fn main() { let x = C(B(File(1), 1), 1); x = C(x.b, 2); 0 }
ren_b2|0|type B = B(r, n); fn go(c) { let x = B(Cons(1, Nil), st(1)); x = B(x.r, st(2)); eat(x.r); x = B(Nil, st(3)); 0 } fn main() { go(1); go(0); 0 }
ren_b3|101 102 103 109 101 109 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); eat(x.r); let i = 1; while i < c { i = i + 1; x = B(File(i), 1) }; x = B(File(9), 1); 0 } fn main() { go(3); go(0); 0 }
ren_b4|101 102 103 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let i = 1; while i < 3 { i = i + 1; eat(x.r); x = B(File(i), 1) }; 0 } fn main() { go(1); 0 }
ren_b5|101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let i = 1; while i < 9 { i = i + 1; x = B(x.r, i) }; 0 } fn main() { go(1); 0 }
ren_b7|101 102 0|type B = B(r, n); fn go(x) { eat(x.r); x = B(File(2), 1); 0 } fn main() { go(B(File(1), 1)); 0 }
ren_b8|101 102 101 102 0|type B = B(r, n); fn go(x, c) { if c > 0 { eat(x.r) } else { 0 }; x = B(File(2), 1); 0 } fn main() { go(B(File(1), 1), 0); go(B(File(1), 1), 1); 0 }
ren_b9|101 0|type B = B(r, n); fn go(x) { x = B(x.r, 5); x } fn main() { let y = go(B(File(1), 1)); 0 }
ren_c1|101 102 101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let g = |k| { if k > 0 { eat(x.r) } else { 0 }; x = B(File(2), 1); 0 }; g(c); 0 } fn main() { go(1); go(0); 0 }
ren_c5|101 1 102 0|type B = B(r, n); drop B(r, n) { println(n) } fn main() { let x = B(File(1), 1); eat(x.r); x.r = File(2); 0 }
ren_c6|101 102 102 0|type T = E | B(r, n); fn go(c) { let x = if c > 0 { B(File(1), 1) } else { E }; if c > 0 { eat(x.r) } else { 0 }; x = B(File(2), 1); 0 } fn main() { go(1); go(0); 0 }
ren_c7|101 102 103 104 102 0|type T = P(r, n) | B(r, n); fn go(c) { let x = if c > 0 { B(File(1), 1) } else { P(File(3), File(4)) }; eat(x.r); x = B(File(2), 1); 0 } fn main() { go(1); go(0); 0 }
ren_d2|101 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); x = B(x.r, { may(c)?; 2 }); 0 } fn main() { try { go(1)? } else { 0 }; try { go(0 - 1)? } else { 0 }; 0 }
ren_d3|101 102 101 102 101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); if c > 0 { eat(x.r) } else if c < 0 { eat(x) } else { 0 }; x = B(File(2), 1); 0 } fn main() { go(1); go(0); go(0 - 1); 0 }
ren_d4|101 103 102 0|type B = B(r, n); fn main() { let x = B(File(1), 1); let y = x; x = B(File(2), 1); eat(y.r); y = B(File(3), 2); 0 }
ren_d5|101 102 103 104 101 102 103 104 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); if c > 0 { eat(x.r) } else { 0 }; x = B(File(2), 1); if c < 1 { eat(x.r) } else { 0 }; x.r = File(3); if c < 1 { eat(x.r) } else { 0 }; x = B(File(4), 1); 0 } fn main() { go(1); go(0); 0 }
ren_d6|0|type B = B(r, n); type M = M(k); must M by fin; fn fin(m) { drop(m); 0 } fn main() { let x = B(M(1), 1); x = B(x.r, 2); match x { B(r, n) => fin(r) }; 0 }
ren_d8|0|type B = B(r, n); type M = M(k); must M by fin; fn fin(m) { drop(m); 0 } fn main() { let x = B(M(1), M(2)); x = B(x.r, x.n); match x { B(r, n) => { fin(r); fin(n) } }; 0 }
ren_d9|102 101 0|type B = B(r, n); fn main() { let x = B(File(1), File(2)); x = B(x.n, x.r); 0 }
ren_e1|101 102 0|type B = B(r, n); fn main() { let x = B(File(1), 1); let g = || { eat(x.r); x = B(File(2), 1); 0 }; g(); 0 }
ren_e2|101 102 101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); match c { 0 => eat(x.r), _ => 0 }; x = B(File(2), 1); 0 } fn main() { go(1); go(0); 0 }
ren_e3|101 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let y = x; x = y; x = B({ let q = x.r; q }, 1); 0 } fn main() { go(1); go(0); 0 }
ren_e4|101 103 102 0|fn go(k) { let l = Cons(File(1), Cons(File(2), Nil)); l = Cons(File(3), l.tail); l = l.tail; 0 } fn main() { go(1); 0 }
ren_e5|101 102 0|fn go(k) { let l = Cons(File(1), Cons(File(2), Nil)); l = l.tail; 0 } fn main() { go(1); 0 }
ren_e6|101 102 0|fn go(k) { let l = Cons(File(1), Cons(File(2), Nil)); while k > 0 { k = k - 1; l = Cons(l.head, l.tail) }; 0 } fn main() { go(3); 0 }
ren_e7|101 102 101 102 101 0|type B = B(r, n); fn go(c, d) { let x = B(File(1), 1); if c > 0 { if d > 0 { eat(x.r) } else { 0 }; x = B(File(2), 1); 0 } else { 0 }; 0 } fn main() { go(1, 0); go(1, 1); go(0, 1); 0 }
ren_e8|101 121 102 122 103 123 104 124 101 121 122 123 104 124 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let i = 0; while i < 4 { i = i + 1; if i > c { eat(x.r); x.r = File(i) } else { 0 }; if i > 2 { eat(x.r) } else { 0 }; x = B(File(20 + i), i) }; 0 } fn main() { go(1); go(3); 0 }
ren_e9|101 105 101 105 102 108 0|type B = B(r, n); fn up(x, c) { if c > 0 { eat(x.r) } else { 0 }; x = B(File(2), 1); 0 } fn go(c) { let x = B(File(1), 1); let y = &mut x; if c > 0 { eat(y.r) } else { 0 }; y.r = File(5); 0 } fn main() { go(1); go(0); up(B(File(8), 1), 0); 0 }
ren_f1|101 101 104 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let g = |k| x = if k > 0 { B(x.r, 2) } else { B(File(4), 1) }; g(c); 0 } fn main() { go(1); go(0); 0 }
ren_f2|101 101 104 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); match c { 0 => x = if c + 1 > c { B(x.r, 2) } else { B(File(4), 1) }, _ => 0 }; 0 } fn main() { go(0); go(1); println(4 + 100); 0 }
ren_f3|101 102 103 101 102 103 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let i = 1; while i < 3 { i = i + 1; if c > 0 { eat(x.r) } else { 0 }; x = B(File(i), 1) }; 0 } fn main() { go(1); go(0); 0 }
ren_f4|101 102 103 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let i = 1; while i < 3 { i = i + 1; x = if i > c { B(File(i), 1) } else { B(x.r, i) } }; 0 } fn main() { go(1); 0 }
ren_f5|103 104 102 101 0|type B = B(r, s, t, u); fn main() { let x = B(File(1), File(2), File(3), File(4)); x = B(x.s, x.r, 0, 0); 0 }
ren_f7|102 101 103 109 0|type B = B(r, s, t); fn go(c) { let x = B(File(1), File(2), File(3)); if c < 1 { eat(x.s) } else { 0 }; x = B(File(9), 0, 0); 0 } fn main() { go(0); 0 }
ren_f8|101 105 102 0|type B = B(r, n); type C = C(b, k); fn go(c) { let x = C(B(File(1), File(5)), 1); if c > 0 { drop(x.b) } else { 0 }; x = C(B(File(2), 1), 1); 0 } fn main() { go(1); 0 }
ren_f9|101 105 102 101 105 102 0|type B = B(r, n); type C = C(b, k); fn go(c) { let x = C(B(File(1), File(5)), 1); if c > 0 { drop(x.b) } else { 0 }; x = C(B(File(2), 1), 1); 0 } fn main() { go(1); go(0); 0 }
ren_g4|101 102 0|type B = B(r, n); fn main() { let x = B(File(1), st(1)); let s = x.n; eat(x.r); x = B(File(2), s); 0 }
ren_g5|1 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), Cons(2, Nil)); let y = x; let z = x; x = B(x.r, 2); println(len(z.r)); 0 }
ren_g6|101 104 102 0|type B = B(r, n); fn main() { let x = B(File(1), |k| k + 1); eat(x.r); x = B(File(4), |k| k + 2); eat(x.r); x = File(2); 0 }
ren_g7|101 105 105 102 103 0|type B = B(r, n); fn main() { let f = File(3); let x = B(File(1), |k| f.k + k); eat(x.r); x = B(File(5), 0); println(105); eat(x.r); x = File(2); 0 }
ren_h1|1 101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); if c > 0 { eat(x.r) } else { 0 }; x = B(File(2), x.n); 0 } fn main() { println(1); go(1); 0 }
ren_h2|102 101 0|type B = B(r, n); fn sw(a, b) { B(b, a) } fn main() { let x = B(File(1), File(2)); x = sw(x.r, x.n); 0 }
ren_h3|101 0|type B = B(r, n); fn go(b, i) { if i > 5 { b } else { b = B(b.r, i); go(b, i + 1) } } fn main() { let z = go(B(File(1), 0), 0); 0 }
ren_h4|101 102 0|type T = E | B(r, n); fn go(c) { let x = B(File(1), 1); eat(x.r); x = E; x = B(File(2), 1); 0 } fn main() { go(1); 0 }
ren_h5|101 102 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); fn g(k) { eat(x.r); x = B(File(2), 1); 0 } g(1); 0 } fn main() { go(1); 0 }
ren_h6|102 103 101 0|type B = B(r, n); fn go(c) { let x = B(File(1), 1); { let x = B(File(2), 1); eat(x.r); x = B(File(3), 1); 0 }; 0 } fn main() { go(1); 0 }
ren_h7|101 102 101 102 0|type B = B(r, n); fn go(x) { let y = if x > 0 { let z = B(File(1), 1); if x > 1 { eat(z.r) } else { 0 }; z = B(File(2), 2); z } else { B(File(9), 1) }; 0 } fn main() { go(1); go(2); 0 }
ren_h8|102 101 0|type B = B(r, n); type M = M(k); must M by fin; fn fin(m) { drop(m); 0 } fn main() { let x = B(M(1), File(2)); x = B(x.r, File(1)); fin(x.r); x = B(0, x.n); 0 }
ren_g5|1 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), Cons(2, Nil)); let y = x; let z = x; x = B(x.r, 2); println(len(z.r)); 0 }
ren_g5b|1 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), Cons(2, Nil)); let z = x; x = B(x.r, 2); println(len(z.r)); 0 }
ren_g5d|1 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), Cons(2, Nil)); let y = x; let z = x; x = B(Nil, 2); println(len(z.r)); 0 }
ren_g5e|101 103 102 0|type B = B(r, n); fn main() { let x = B(File(1), 1); eat(x); x = { x = B(File(3), 1); B(File(2), 1) }; 0 }
ren_g5f|3 0|fn main() { let x = Cons(1, Nil); let y = x; x = Cons(len(x), x); println(len(x) + len(y)); 0 }
ren_g5g|1 2 0|type B = B(r, n); fn go(c) { let x = B(st(1), 1); let y = if c > 0 { x } else { B(st(3), 1) }; x = B(x.r, x.n + 1); println(y.n); println(x.n); 0 } fn main() { go(1); 0 }
ren_k1|1 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), 7); let z = x; x = B(x.r, 2); println(len(z.r)); 0 }
ren_k3|1 1 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), 7); let z = x; x = B(x.r, 2); println(len(z.r)); println(len(x.r)); 0 }
ren_k4|1 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), 7); let z = x; let q = x.r; x = B(Nil, 2); println(len(z.r)); 0 }
ren_k6|1 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), 7); let w = x.r; x = B(Nil, 2); println(len(w)); 0 }
ren_k8|1 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), 7); let z = x; x = B(x.r, 2); x = B(Nil, 3); println(len(z.r)); 0 }
ren_l2|1 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), 7); let z = x; eat(x.r); x = B(Nil, 2); println(len(z.r)); 0 }
ren_l3|1 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), 7); let z = x; let i = 0; while i < 3 { i = i + 1; x = B(x.r, i) }; println(len(z.r)); 0 }
ren_l4|1 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), 7); let i = 0; while i < 3 { i = i + 1; x = B(x.r, i) }; println(len(x.r)); 0 }
ren_l5|1 1 0|type B = B(r, n); fn go(c) { let x = B(Cons(1, Nil), 7); let z = if c > 0 { x } else { B(Cons(3, Nil), 2) }; x = B(x.r, 2); println(len(z.r)); 0 } fn main() { go(1); go(0); 0 }
ren_l6|1 2 0|type B = B(r, n); fn main() { let x = B(Cons(1, Nil), Cons(1, Nil)); let y = B(Cons(1, Cons(2, Nil)), 0); x = B(x.n, 0); println(len(x.r)); let w = y; y = B(Nil, 1); println(len(w.r)); 0 }
ren_n1|2 1 0|type B = B(r, n); fn go(c) { let x = B(Cons(1, Nil), 7); let z = x; if c > 0 { x = B(x.r, 2); 0 } else { 0 }; println(len(z.r) + len(x.r)); x = B(Nil, 0); println(len(z.r)); 0 } fn main() { go(1); 0 }
ren_n2|1 1 0|type B = B(r, n); fn go(z, c) { let x = B(z.r, 7); z = B(Nil, 1); if c > 0 { eat(x.r) } else { 0 }; x = B(Cons(4, Nil), 1); println(len(x.r)); 0 } fn main() { go(B(Cons(1, Nil), 2), 1); go(B(Cons(1, Nil), 2), 0); 0 }
ren_n3|1 0|type B = B(r, n); fn go(b, i) { if i > 5 { b } else { b = B(b.r, i); go(b, i + 1) } } fn main() { let y = B(Cons(1, Nil), 0); let w = y; let z = go(y, 0); println(len(w.r)); 0 }
ren_n4|1 0|type B = B(r, n); type C = C(b, k); fn main() { let x = C(B(Cons(1, Nil), 1), 2); let y = x; x = C(x.b, 3); x = C(B(Nil, 0), 3); println(len(y.b.r)); 0 }
ren_n5|1 1 0|type B = B(r, n); fn main() { let c = shared(B(Cons(1, Nil), 2)); let x = get(c); let q = x.r; x = B(Nil, 1); set(c, B(Nil, 3)); println(len(q)); let g = |k| { x = B(q, k); 0 }; g(1); println(len(x.r)); 0 }
OWN
# FV-75: `let y = x`, `x` a parameter no call's record is kept through: a string is.
# FV-76: a closure in a closure, given to a call.
# FV-77: a closure assigns a variable outside, in a function called twice (`need_`).
# FV-78: closures of one function that hold different ones, at one call (`s24_one_maker_`, below).
# FV-79: and that keep values with different drops (`own_drop_`).
# FV-80: a closure that keeps a string or a record (`kept_text_`).
# FV-81: a function in a closure has a parameter named as what the closure takes (`own_name_`).
while IFS='|' read -r name want prog; do own24_freed "own_shared_out_$name" "$want" "$OWN24_LEAVE"$'\n'"$prog"; done <<'OWN'
alias_b1|101 0|type O = N | Sm(v); fn f(x, c) { if c > 1 { N } else { let y = x; if c > 0 { N } else { Sm(y) } } } fn main() { let r = f(File(1), 1); let s = f(st(3), len(Nil)); 0 }
alias_b2|101 0|type O = N | Sm(v); fn f(x, c) { let y = x; if c > 0 { N } else { Sm(y) } } fn main() { let r = f(File(1), 1); let s = f(st(3), len(Nil)); 0 }
alias_b6|101 102 0|type O = N | Sm(v); fn f(x, c) { let y = x; if c > 0 { N } else { Sm(y) } } fn main() { let r = f(File(1), 1); let s = f(File(2), len(Nil)); 0 }
alias_b7|101 0|type O = N | Sm(v); fn f(x, c) { let y = x; if c > 0 { 0 } else { drop(y); 0 } } fn main() { let r = f(File(1), 1); let s = f(st(3), len(Nil)); 0 }
alias_b8|101 0|type O = N | Sm(v); fn f(x, c) { let y = x; if c > 0 { N } else { Sm(y) } } fn main() { let r = f(File(1), 1); let s = f(st(3), 0); 0 }
alias_b9|100 101 102 0|type O = N | Sm(v); fn f(x, c) { let y = x; if c > 0 { N } else { Sm(y) } } fn main() { let i = 0; while i < 3 { let r = f(File(i), 1); let s = f(st(3), i); i = i + 1; }; 0 }
alias_c2|101 0|type O = N | Sm(v); fn f(x, c) { let y = x; if c > 0 { N } else { Sm(y) } } fn main() { let r = f(File(1), 1); let s = f(Cons(1, Nil), 0); 0 }
alias_c4|101 0|type O = N | Sm(v); fn g(x) { Sm(x) } fn f(x, c) { let y = x; if c > 0 { N } else { g(y) } } fn main() { let r = f(File(1), 1); let s = f(st(3), 0); 0 }
alias_c6|101 0|type O = N | Sm(v); fn f(x, c) { let y = x; let z = y; if c > 0 { N } else { Sm(z) } } fn main() { let r = f(File(1), 1); let s = f(st(3), 0); 0 }
alias_c8|101 0|type O = N | Sm(v); fn f(x, c) { let y = x; let b = N; if c > 0 { 0 } else { b = Sm(y); 0 }; 0 } fn main() { let r = f(File(1), 1); let s = f(st(3), 0); 0 }
alias_d1|s3 101 s3 0|type O = N | Sm(v); fn f(x, c) { let y = x; if c > 0 { N } else { Sm(y) } } fn main() { let q = st(3); let s = f(q, len(Nil)); match s { N => 0, Sm(v) => { println(v); 0 } }; { let r = f(File(1), 1); 0 }; println(q); 0 }
alias_d4|5 101 0|type O = N | Sm(v); fn f(x, c) { let y = x; if c > 0 { N } else { Sm(y) } } fn main() { let s = f(5, len(Nil)); match s { N => 0, Sm(v) => { println(v); 0 } }; let r = f(File(1), 1); 0 }
alias_d5|s3 101 0|type O = N | Sm(v); fn f(x, c) { let y = x; if c > 0 { Nil } else { Cons(y, Cons(y, Nil)) } } fn main() { let s = f(st(3), len(Nil)); match s { Nil => 0, Cons(v, t) => { println(v); 0 } }; let r = f(File(1), 1); 0 }
alias_e2|101 0|type O = N | Sm(v); type P = P(a, b); fn f(x) { match x { P(a, b) => Sm(a) } } fn main() { let p = P(File(1), 2); let r = f(p); 0 }
alias_e5|101 102 0|type O = N | Sm(v); fn f(x, c) { let y = x; if c > 0 { N } else { Sm(y) } } fn main() { let r = f(File(1), 1); let s = f(File(2), 0); 0 }
alias_e8|s1 101 s1 0|type O = N | Sm(v); fn f(x, c) { let y = x; if c > 0 { 0 } else { println(y); drop(y); 0 } } fn main() { let q = st(1); f(q, len(Nil)); f(File(1), 1); println(q); 0 }
alias_f1|101 0|type O = N | Sm(v); type R = R(k); fn f(x, c) { let y = x; if c > 0 { N } else { Sm(y) } } fn main() { let q = R(5); let s = f(q, 0); let t = f(q, 0); let r = f(File(1), 1); 0 }
alias_f2|s3 s3 101 s3 0|type O = N | Sm(v); fn f(x, c) { let y = x; let t = |k| { if c > 0 { N } else { Sm(y) } }; let a = t(1); let b = t(2); if c > 0 { 0 } else { println(y); println(y); 0 } } fn main() { let q = st(3); f(q, 0); f(File(1), 1); println(q); 0 }
alias_f3|7 101 0|type O = N | Sm(v); fn g(x, c) { let y = x; let z = y; if c > 0 { 0 } else { drop(z); drop(y); 0 } } fn main() { let s = st(3); g(s, 0); g(s, len(Nil)); println(str_len(s) + 5); g(File(1), 1); 0 }
nest_i6|109 103 0|type L = L(f, n); fn ap(f, k) { f(k) } fn wr(x, k) { ap(|j| { x.f = File(j); 0 }, k) } fn main() { let l = L(File(9), 0); wr(l, 3); 0 }
nest_i7|109 25 125 0|fn ap(f, k) { f(k) } fn main() { let l = File(9); ap(|k| { ap(|k| { l = File(k); 0 }, k); 0 }, 25); println(l.k); 0 }
nest_i9|9 9 109 0|fn ap(f, k) { f(k) } fn before(f, a, k) { f(k); println(a.k); 0 } fn main() { let l = File(9); before(|k| { ap(|k| { println(l.k); 0 }, k); 0 }, &l, 25); 0 }
need_a6|103 1 0|fn ap(f) { f(1) } fn main() { let x = Cons(File(3), Nil); println({ let g = |k| { x = Nil; 1 }; ap(g) }); 0 }
need_v1|103 1 0 103 1 0 0|fn go(c) { let x = Cons(File(3), Nil); let g = |k| { x = Nil; 1 }; println(g(1)); println(len(x)); 0 } fn main() { go(1); go(0); 0 }
need_v2|103 1 0 103 1 0 0|fn go(c) { let x = Cons(File(3), Nil); let g = |k| { { let h = |j| { x = Nil; 1 }; h(k) } }; println(g(1)); println(len(x)); 0 } fn main() { go(1); go(0); 0 }
need_v3|103 1 0 103 1 0 0|fn go(x) { let g = |k| { x = Nil; 1 }; println(g(1)); println(len(x)); 0 } fn main() { go(Cons(File(3), Nil)); go(Cons(File(3), Nil)); 0 }
need_v4|103 1 0 103 1 0 0|fn go(c) { let x = Cons(File(3), Nil); fn g(k) { x = Nil; 1 } println(g(1)); println(len(x)); 0 } fn main() { go(1); go(0); 0 }
need_v8|103 1 2 0 103 1 2 0 0|fn go(c) { let x = Cons(File(3), Nil); let g = |k| { x = Nil; 1 }; println(g(1)); let h = |k| { x = Nil; 2 }; println(h(1)); println(len(x)); 0 } fn main() { go(1); go(0); 0 }
need_w2|103 1 0 103 1 0 0|type O = N | Sm(v); fn go(c) { let x = N; if c < 5 { x = Sm(File(3)); 0 } else { 0 }; let g = |k| { x = N; 1 }; println(g(1)); match x { N => 0, Sm(v) => v.k }; println(0); 0 } fn main() { go(1); go(0); 0 }
need_w3|103 1 0 103 1 0 0|fn ap(f) { f(1) } fn go(c) { let x = Cons(File(3), Nil); println(ap(|k| { ap(|j| { x = Nil; 1 }) })); println(len(x)); 0 } fn main() { go(1); go(0); 0 }
need_w4|103 0 104 0 0|fn go(c, y) { let x = y; let g = |k| { if k > 0 { x = Nil; 1 } else { 0 } }; g(1); println(len(x)); 0 } fn main() { go(1, Cons(File(3), Nil)); go(0, Cons(File(4), Nil)); 0 }
own_drop_q1|103 11 104 12 0|type G = G(k); drop G(k) { println(200 + k) } fn kp(a) { |k| { let r = k + a.k; drop(a); r } } fn go(c) { let g = if c > 0 { kp(File(3)) } else { kp(File(4)) }; g(8) } fn main() { println(go(1)); println(go(0)); 0 }
own_drop_q2|103 11 204 7 0|type G = G(k); drop G(k) { println(200 + k) } fn kp(a) { |k| { let r = k + a.k; drop(a); r } } fn go(c) { let g = if c > 0 { kp(File(3)) } else { kp(G(4)) }; g(if c > 0 { 8 } else { 3 }) } fn main() { println(go(1)); println(go(0)); 0 }
own_drop_q3|1 103 2 204 0|type G = G(k); drop G(k) { println(200 + k) } fn kp(a) { |k| { let r = k + a.k; drop(a); r } } fn go(c) { let g = if c > 0 { kp(File(3)) } else { kp(G(4)) }; if c > 5 { g(1) } else { 0 } } fn main() { println(1); go(1); println(2); go(0); 0 }
own_drop_q5|1 103 204 0|type G = G(k); drop G(k) { println(200 + k) } fn kp(a) { |k| { let r = k + a.k; drop(a); r } } fn mk(c) { if c > 0 { kp(File(3)) } else { kp(G(4)) } } fn main() { println(1); { let a = mk(1); 0 }; { let b = mk(0); 0 }; 0 }
own_drop_q6|1 103 204 0|type G = G(k); drop G(k) { println(200 + k) } fn kp(a) { |k| { let r = k + a.k; drop(a); r } } fn mk(c) { if c > 0 { kp(File(3)) } else { kp(G(4)) } } fn main() { println(1); { let a = Cons(mk(1), Nil); 0 }; { let b = Cons(mk(0), Nil); 0 }; 0 }
own_drop_q7|103 11 6 0|type G = G(k); fn kp(a) { |k| { let r = k + a.k; drop(a); r } } fn go(c) { let g = if c > 0 { kp(File(3)) } else { kp(G(4)) }; g(if c > 0 { 8 } else { 2 }) } fn main() { println(go(1)); println(go(0)); 0 }
own_drop_s3|103 11 204 7 0|type G = G(k); drop G(k) { println(200 + k) } fn kp(a) { |k| { let r = k + a.k; drop(a); r } } fn ap(f, k) { f(k) } fn main() { println(ap(kp(File(3)), 8)); println(ap(kp(G(4)), 3)); 0 }
own_drop_s4|103 11 204 7 0|type G = G(k); drop G(k) { println(200 + k) } fn kp(a) { |k| { let r = k + a.k; drop(a); r } } fn main() { let f = kp(File(3)); let g = kp(G(4)); println(f(8)); println(g(3)); 0 }
own_drop_s5|103 11 0|type G = G(k); drop G(k) { println(200 + k) } fn kp(a) { |k| { let r = k + a.k; drop(a); r } } fn go(c) { let g = if c > 0 { kp(File(3)) } else { kp(G(4)) }; g(8) } fn main() { println(go(1)); 0 }
own_drop_s6|204 12 0|type G = G(k); drop G(k) { println(200 + k) } fn kp(a) { |k| { let r = k + a.k; drop(a); r } } fn go(c) { let g = if c > 0 { kp(File(3)) } else { kp(G(4)) }; g(8) } fn main() { println(go(len(Nil))); 0 }
own_drop_s7|103 11 204 12 0|type G = G(k); drop G(k) { println(200 + k) } fn go(c) { let g = if c > 0 { let a = File(3); |k| { let r = k + a.k; drop(a); r } } else { let b = G(4); |k| { let r = k + b.k; drop(b); r } }; g(8) } fn main() { println(go(1)); println(go(len(Nil))); 0 }
kept_text_q9|103 11 5 0|fn kp(a) { |k| { drop(a); k } } fn go(c) { let g = if c > 0 { kp(File(3)) } else { kp(st(4)) }; g(if c > 0 { 11 } else { 5 }) } fn main() { println(go(1)); println(go(0)); 0 }
kept_text_b1|5 5 0|fn kp(a) { |k| { drop(a); k } } fn go(c) { let g = if c > 0 { kp(Cons(1, Nil)) } else { kp(st(4)) }; g(5) } fn main() { println(go(1)); println(go(0)); 0 }
kept_text_b7|7 6 0|fn kp(a) { |k| { drop(a); k } } fn main() { let g = kp(Cons(1, Nil)); let h = kp(st(4)); println(g(7)); println(h(6)); 0 }
kept_text_c1|103 5 5 0|fn kp(a) { |k| { drop(a); k } } fn go(c) { let g = if c > 0 { kp(File(3)) } else { kp(st(4)) }; g(5) } fn main() { println(go(1)); println(go(0)); 0 }
kept_text_c2|103 5 5 0|fn go(c) { let a = if c > 0 { File(3) } else { st(4) }; let g = |k| { drop(a); k }; g(5) } fn main() { println(go(1)); println(go(0)); 0 }
kept_text_d1|103 5 5 0|fn kp(a) { |k| { drop(a); k } } fn go(c) { let g = if c > 0 { kp(File(3)) } else { kp(st(4)) }; g(5) } fn lp(n) { if n < 0 { 0 } else { println(go(n)); lp(n - 1) } } fn main() { lp(1) }
kept_text_d2|2 2 0|fn kp(a) { |k| { drop(a); k } } fn go(c) { let s = st(4); let g = if c > 0 { kp(Cons(1, Nil)) } else { kp(s) }; g(len(Nil) + 2) } fn main() { println(go(1)); println(go(0)); 0 }
kept_text_d7|3 13 0|fn sh(a, c) { let g = |k| { drop(a); k }; if c > 0 { g(3) } else { g(13) } } fn main() { println(sh(Cons(1, Nil), 1)); println(sh(st(3), 0)); 0 }
kept_text_d9|5 5 0|fn kp(a) { |k| { let h = |j| { drop(a); j }; h(k) } } fn go(c) { let g = if c > 0 { kp(Cons(1, Nil)) } else { kp(st(4)) }; g(5) } fn main() { println(go(1)); println(go(0)); 0 }
kept_text_d10|103 5 5 0|fn kp(a) { |k| { let h = |j| { drop(a); j }; h(k) } } fn go(c) { let g = if c > 0 { kp(File(3)) } else { kp(st(4)) }; g(5) } fn main() { println(go(1)); println(go(0)); 0 }
kept_text_d12|103 5 5 0|fn kp(x) { let a = x; |k| { drop(a); k } } fn go(c) { let g = if c > 0 { kp(File(3)) } else { kp(st(4)) }; g(5) } fn main() { println(go(1)); println(go(0)); 0 }
kept_text_e2|4 2 0|fn kp(a) { |k| { let b = Cons(k, a); len(b) } } fn go(c) { let l = Cons(1, Nil); let g = if c > 0 { kp(Cons(2, Cons(3, l))) } else { kp(l) }; g(5) } fn main() { println(go(1)); println(go(0)); 0 }
kept_text_e4|5 6 0|fn kp(a, b) { |k| { drop(a); drop(b); k } } fn go(c) { let g = if c > 0 { kp(Cons(1, Nil), st(1)) } else { kp(st(4), Cons(1, Nil)) }; g(5 + c) } fn main() { println(go(0)); println(go(1)); 0 }
kept_text_e5|103 5 6 0|fn kp(a, b) { |k| { drop(b); drop(a); k } } fn go(c) { let g = if c > 0 { kp(Cons(1, Nil), st(1)) } else { kp(st(4), File(3)) }; g(5 + c) } fn main() { println(go(0)); println(go(1)); 0 }
kept_text_e8|5 5 0|fn kp(a) { |k| { drop(a); k } } fn go(c, b) { let g = if c > 0 { kp(b) } else { kp(st(4)) }; g(5) } fn main() { let l = Cons(1, Nil); println(go(1, l)); println(go(0, l)); 0 }
own_name_f1|103 1 0|fn main() { let a = File(3); let g = |k| { let f = |a| a + 1; drop(a); f(k) }; println(g(0)); 0 }
own_name_f2|4 103 0|fn main() { let a = File(3); let g = |k| { let f = |a| a + 1; f(k) + a.k }; println(g(0)); drop(a); 0 }
own_name_f3|1 1 0|fn kp(a) { |k| { let f = |a| a + 1; drop(a); f(k) } } fn go(c) { let g = if c > 0 { kp(Cons(1, Nil)) } else { kp(st(4)) }; g(0) } fn main() { println(go(1)); println(go(0)); 0 }
OWN
# FV-68: a closure or a task may not assign a borrow a value of its own.
while IFS='|' read -r name want prog; do expect_error "s24_own_shared_out_${name}_bad" "$(printf '#lang own\n%s\n%s\n' "$OWN24_LEAVE" "$prog" | tr '@' '|')" "$want"; done <<'OWN'
ren_b6|is moved out, and the loop's next turn assigns it|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let i = 0; while i < 2 { i = i + 1; x = B(File(i + 1), 1); eat(x.r) }; x = B(File(9), 2); 0 } fn main() { go(1); 0 }
ren_c4|the drop of B would find it gone|type B = B(r, n); drop B(r, n) { println(n) } fn main() { let x = B(File(1), 1); eat(x.r); x = B(File(2), 1); 0 }
ren_m1|which must go to fin (rule 13)|type B = B(r, n); type M = M(k); must M by fin; fn fin(m) { drop(m); 0 } fn go(c) { let x = B(M(1), 1); if c > 0 { fin(x.r) } else { 0 }; x = B(M(2), 2); match x { B(r, n) => fin(r) }; 0 } fn main() { go(1); go(len(Nil)); 0 }
ren_m2|which must go to fin (rule 13)|type B = B(r, n); type M = M(k); must M by fin; fn fin(m) { drop(m); 0 } fn go(c) { let x = B(M(1), M(3)); fin(x.r); x = B(M(2), M(4)); match x { B(r, n) => { fin(r); fin(n) } }; 0 } fn main() { go(1); go(0); 0 }
ren_c2|can't move 'x.r' while 'g' borrows 'x' mutably|type B = B(r, n); fn go(c) { let x = B(File(1), 1); let g = |k| { x = B(File(2), 1); 0 }; eat(x.r); g(c); 0 } fn main() { go(1); 0 }
ren_c3|is moved out and never put back|type B = B(r, n); fn go(c) { let x = B(File(1), 1); eat(x.r); let g = |k| { x = B(File(2), 1); 0 }; g(c); 0 } fn main() { go(1); 0 }
alias_d2|a borrow can't be stored in a new object (rule 3)|type O = N | Sm(v); fn f(x, c) { let y = x; if c > 0 { N } else { Sm(y) } } fn main() { let q = File(4); let y = &q; let z = Sm(y); let s = f(st(1), 0); let r = f(File(1), 1); 0 }
alias_d3|a borrow can't be stored in a new object (rule 3)|type O = N | Sm(v); fn f(x, c, q) { let y = x; if c > 0 { N } else { y = &q; Sm(y) } } fn main() { let q = File(4); let s = f(st(1), 0, q); let r = f(File(1), 1, q); 0 }
alias_e4|a borrow can't be stored in a new object (rule 3)|type O = N | Sm(v); fn f(x) { let y = &x; Sm(y) } fn main() { let r = f(File(1)); 0 }
alias_e7|drop needs an owned value, not a borrow|type O = N | Sm(v); fn f(x, c) { let y = x; let q = File(7); if c > 5 { y = &q; 0 } else { 0 }; if c > 6 { drop(y); 0 } else { 0 }; 0 } fn main() { f(st(1), len(Cons(1, Nil)) + 6); f(File(2), 0); 0 }
alias_a2|can't assign 'l' a value of its own: it borrows 'p'|type O = N | Sm(v); fn f(p) { let l = p; println(l.k); l = File(25); drop(l); 0 } fn main() { f(File(1)); 0 }
nest_h2|this closure changes 'l', and argument|fn ap(f, k) { f(k) } fn before(f, a, k) { f(k); println(a.k); 0 } fn main() { let l = File(9); before(|k| { ap(|k| { l = File(k); 0 }, k); 0 }, &l, 25); 0 }
nest_h3|can't use 'l' while 'g' borrows it mutably|fn ap(f, k) { f(k) } fn before(f, a, k) { f(k); println(a.k); 0 } fn main() { let l = File(9); let g = |k| { ap(|k| { l = File(k); 0 }, k); 0 }; let r = &l; g(25); println(r.k); 0 }
nest_h7|this closure changes 'l', and argument|fn ap(f, k) { f(k) } fn before(f, a, k) { f(k); println(a.k); 0 } fn after(a, f, k) { f(k); println(a.k); 0 } fn main() { let l = File(9); after(&l, |k| { ap(|k| { l = File(k); 0 }, k); 0 }, 25); 0 }
nest_i2|this closure changes 'l', and argument|fn ap(f, k) { f(k) } fn before(f, a, k) { f(k); println(a.k); 0 } fn main() { let l = File(9); before(|k| { ap(|k| { l = File(k); 0 }, k); 0 }, &l, 25); eat(l); 0 }
nest_i3|this closure changes 'l', and argument|type L = L(f, n); fn ap(f, k) { f(k) } fn before(f, a, k) { f(k); println(a.f.k); 0 } fn main() { let l = L(File(9), 0); before(|k| { ap(|k| { l.f = File(k); 0 }, k); 0 }, &l, 25); 0 }
nest_i4|can't lend 'l' mutably while 'r' borrows it|type L = L(f, n); fn ap(f, k) { f(k) } fn wr(x, k) { ap(|j| { x.f = File(j); 0 }, k) } fn main() { let l = L(File(9), 0); let r = &l; wr(&mut l, 3); println(r.f.k); 0 }
nest_i8|can't lend 'l' mutably while 'r' borrows it|fn ap(f, k) { f(k) } fn main() { let l = File(9); let r = &l; ap(|k| { ap(|k| { ap(|k| { l = File(k); 0 }, k); 0 }, k); 0 }, 25); println(r.k); 0 }
fld_must|which must go to fin (rule 13)|type B = B(r, n); type M = M(k); must M by fin; fn fin(m) { drop(m); 0 } fn go(c) { let x = B(M(1), 1); if c > 0 { fin(x.r) } else { 0 }; x.r = M(2); match x { B(r, n) => fin(r) }; 0 } fn main() { go(1); go(0); 0 }
try_b1|a value of its own: it borrows|fn main() { let x = File(1); lock mutex(x) as y { scope { spawn { y = File(2); 0 } 0 } }; }
try_b2|a value of its own: it borrows|fn main() { let x = File(1); lock mutex(x) as y { y = File(2); 0 }; }
try_b3|a value of its own: it borrows|fn main() { let x = File(1); let z = &mut x; scope { spawn { z = File(2); 0 } 0 }; }
try_b4|a value of its own: it borrows|fn main() { lock mutex(File(1)) as y { let g = |k| { y = File(2); 0 }; g(1) }; }
try_b5|a value of its own: it borrows|fn main() { let m = mutex(File(1)); lock m as y { let g = |k| { y = File(2); 0 }; g(1) }; lock m as y { println(y.k); 0 }; }
try_b6|a value of its own: it borrows|fn main() { let x = File(1); { let y = &mut x; let g = |k| { y = File(2); 0 }; g(1); 0 }; println(x.k); }
try_b7|needs an owned value, not a borrow|fn f(y) { let g = |k| { y = File(2); 0 }; g(1); 0 } fn main() { let x = File(1); f(&mut x); println(x.k); }
try_b8|a value of its own: it borrows|fn main() { let x = File(1); { let y = &mut x; y = File(2); 0 }; println(x.k); }
bor_r1|a value of its own: it borrows|fn main() { let x = st(1); { let y = &mut x; let g = |k| { y = st(2); 0 }; g(1); 0 }; println(x); }
bor_r2|a value of its own: it borrows|fn main() { let x = Cons(1, Nil); { let y = &mut x; let g = |k| { let h = |j| { y = Cons(2, y); 0 }; h(1) }; g(1); 0 }; println(len(x)); }
bor_r3|a value of its own: it borrows|fn main() { let x = File(1); { let y = &mut x; fn g(k) { y = File(2); 0 } g(1); 0 }; println(x.k); }
bor_r4|needs an owned value, not a borrow|fn f(p) { let g = |k| { p = File(2); 0 }; g(1); 0 } fn main() { let x = File(1); f(&x); println(x.k); }
bor_r10|a value of its own: it borrows|fn main() { let m = mutex(st(1)); lock m as y { scope { spawn { y = st(7); 0 } 0 } }; lock m as y { println(y); 0 }; }
OWN
# Closures something else may hold: not freed, or not all, and never too soon.
# (`fv86_`: a field named as a captured variable is.)
_own24_held() {
  local bin="$AOT_TMP_DIR/s24_held_$1" got wrong
  printf '#lang own\n%s\n%s\n' "$OWN24_LEAVE" "$3" | tr '@' '|' > "$bin.own"
  "$LANGWB" build "$bin.own" -o "$bin" >/dev/null 2>&1
  got="$(LANGWB_FREE_SCRIBBLE=1 LANGWB_ALLOC_STATS=1 timeout 60 "$bin" 2>&1 | grep -aE '^-?[0-9]+$|freed_twice' | tr '\n' ' ')"
  wrong="$(_own24_wrong "$bin.own" "$2")" || true
  if [[ -z "$wrong" && "$got" == "$2 " ]]; then PASS=$((PASS + 1)); else echo "FAIL [s24_own_held_$1]: expected '$2', got '$got'; $wrong" >&2; FAIL=$((FAIL + 1)); fi
}
while IFS='|' read -r name want prog; do run_test_async _own24_held "$name" "$want" "$prog"; done <<'OWN'
fv86_called|48 0 200 48 1 201 0|type Box = Box(v, w); type File = File(k); drop File(k) { println(200 + k) } fn go(i) { let z = Box(48, 1); let v = File(i); let g = || { println(z.v); println(v.k); drop(v); 0 }; g(); 0 } fn main() { go(0); go(1); 0 }
fv86_renamed|200 48 1 201 0|type Box = Box(v, w); type File = File(k); drop File(k) { println(200 + k) } fn go(i) { let z = Box(48, 1); let v = File(i); let g = || { println(z.v); println(v.k); drop(v); 0 }; let h = g; if i > 0 { h(); 0 } else { 0 } } fn main() { go(0); go(1); 0 }
fv86_set|49 0 200 49 1 201 0|type Box = Box(v, w); type File = File(k); drop File(k) { println(200 + k) } fn go(i) { let z = Box(48, 1); let v = File(i); let g = || { z.v = z.v + 1; println(z.v); println(v.k); drop(v); 0 }; g(); 0 } fn main() { go(0); go(1); 0 }
m1|9 0|fn comp(f, g) { |k| f(g(k)) } fn go(n) { let h = comp(|k| k + n, |k| k + n + 4); println(h(3)); } fn main() { go(str_len("a")); }
m2|9 0|fn comp(f, g) { |k| f(g(k)) } fn mk(n) { let a = |k| k + n; let b = |k| k + n + 4; comp(a, b) } fn go(n) { let h = mk(n); println(h(3)); } fn main() { go(str_len("a")); }
m4|4 4 0|fn go(n) { let f = |k| k + n; let g = |i| f; let h = g(0); println(h(3)); println(f(3)); } fn main() { go(str_len("a")); }
m6|4 0|fn w(f) { |k| f(k) } fn go(n) { let h = w(|k| k + n); println(h(3)); } fn main() { go(str_len("a")); }
m7|4 0|fn w(f) { |k| f(k) } fn go(n) { let h = { let f = |k| k + n; w(f) }; println(h(3)); } fn main() { go(str_len("a")); }
m8|4 0|fn w(b, f) { b.n = |k| f(k); 0 } fn go(n) { let b = Acct(1, |k| k); w(&mut b, |k| k + n); println((b.n)(3)); } fn main() { go(str_len("a")); }
m11|4 0|fn w(f) { let g = |k| f(k); g } fn go(n) { println((w(|k| k + n))(3)); } fn main() { go(str_len("a")); }
k5|5 4 5 0|fn ap(f) { f(3) } fn mk(n) { |k| k + n } fn go(n) { let a = mk(n); let g = mk(n + 1); println(g(3)); println(ap(if n > 0 { a } else { |k| k - n })); println(g(3)); } fn main() { go(str_len("a")); }
k6|4 4 0|fn ap(f) { f(3) } fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); println(ap(if n > 0 { g } else { mk(5) })); println(g(3)); } fn main() { go(str_len("a")); }
k7|4 4 0|fn keep(b, g) { b.n = g; g } fn go(n) { let b = Acct(1, |k| k); let h = keep(&mut b, |k| k + n); println(h(3)); println((b.n)(3)); } fn main() { go(str_len("a")); }
k9|4 4 0|fn mk(n) { |k| k + n } fn get(a) { a.n } fn go(n) { let a = Acct(1, mk(n)); let h = get(&a); println(h(3)); let i = get(&a); println(i(3)); } fn main() { go(str_len("a")); }
k10|4 4 0|fn mk(n) { |k| k + n } fn go(n) { let h = mk(n); let a = Acct(1, h); println((a.n)(3)); println(h(3)); } fn main() { go(str_len("a")); }
k13|4 4 0|fn mk(n) { |k| k + n } fn pick(f, g, c) { if c > 0 { f } else { g } } fn go(n) { let h = pick(mk(n), mk(2), n); println(h(3)); println(h(3)); } fn main() { go(str_len("a")); }
a4|4 4 0|fn go(n) { let f = |k| k + n; let g = |k| k; g = f; println(g(3)); println(f(3)); } fn main() { go(str_len("a")); }
a5|4 5 0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); let h = g; g = mk(n + 1); println(h(3)); println(g(3)); } fn main() { go(str_len("a")); }
a7|4 0|fn mk(n) { |k| k + n } fn id(f) { f } fn go(n) { let g = mk(n); g = id(g); g(3) } fn main() { println(go(str_len("a"))); }
a13|7 0|fn mk(n) { |k| k + n } fn ap2(f, x) { f(3) + x } fn go(n) { let g = mk(n); ap2(g, { g = mk(n - 1); 3 }) } fn main() { println(go(str_len("a"))); }
a14|7 0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); g({ g = mk(9); 6 }) } fn main() { println(go(str_len("a"))); }
b2|4 5 0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); let r = { let z = 1; g }; g = mk(n + 1); println(r(3)); println(g(3)); } fn main() { go(str_len("a")); }
b3|7 0|fn mk(n) { |k| k + n } fn ap2(f, x) { f(3) + x } fn go(n) { let g = mk(n); ap2(if n > 0 { g } else { mk(2) }, { g = mk(n - 1); 3 }) } fn main() { println(go(str_len("a"))); }
b4|7 0|fn mk(n) { |k| k + n } fn ap2(f, x) { f(3) + x } fn go(n) { let g = mk(n); ap2({ let h = g; h }, { g = mk(n - 1); 3 }) } fn main() { println(go(str_len("a"))); }
b5|5 0|fn mk(n) { |k| k + n } fn comp(f, g) { |k| f(g(k)) } fn go(n) { let g = mk(n); let h = comp(g, g); g = mk(n + 5); println(h(3)); } fn main() { go(str_len("a")); }
b6|4 0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); let a = Acct(1, g); g = mk(n + 5); println((a.n)(3)); } fn main() { go(str_len("a")); }
b7|4 0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); let x = match n { 0 => mk(3), _ => g }; g = mk(n + 5); println(x(3)); } fn main() { go(str_len("a")); }
OWN
got="$(python3 -I tests/own_wide_random.py --langwb "$LANGWB" --seed 9 --programs 30 --cases 5 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s24_wide_random]: $got" >&2; FAIL=$((FAIL + 1)); }
got="$(python3 -I tests/own_wide_random.py --langwb "$LANGWB" --nested --seed 600 --programs 15 --cases 5 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s24_wide_nested]: $got" >&2; FAIL=$((FAIL + 1)); }
# The plan to count closures (docs/STEP24_FAILURE.md §15, C0): what each turn of a loop
# leaks today, in bytes. A closure held by another; `mc`, `box`: a variable's box;
# `cyc`: a cycle. C1 made the first six 0, C2 the boxes.
_own24_leaks() {
  local f="$STG/own24_leak_$1" n got=() per twice="" wrong
  for n in 10 110; do
    printf '#lang own\n%s\nfn main() { let i = 0; let s = 0; while i < %s { i = i + 1; s = go(i); } println(s); 0 }\n' "$3" "$n" > "$f$n.own"
    "$LANGWB" build "$f$n.own" -o "$f$n" >/dev/null 2>&1 || true
    LANGWB_FREE_SCRIBBLE=1 LANGWB_ALLOC_STATS=1 "$f$n" > "$f$n.out" 2>&1 || twice=" (it failed)"
    grep -q freed_twice "$f$n.out" && twice=" (freed twice)" || true
    got+=("$(sed -n 's/^alloc bytes=.*not_freed=\([0-9]*\).*/\1/p' "$f$n.out")") || true
  done
  grep -v '^alloc ' "$f"10.out > "$f"10.txt || true
  wrong="$(_own24_wrong "$f"10.own "$(cat "$f"10.txt)")" || true
  per=$(( (${got[1]:-0} - ${got[0]:-0}) / 100 ))
  if [[ -n "${got[0]}" && -n "${got[1]}" && "$per" == "$2" && -z "$twice" && -z "$wrong" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s24_leak_$1]: expected $2 bytes a turn, got $per (${got[*]})$twice; $wrong" >&2; FAIL=$((FAIL + 1)); fi
}
# `br_*`: a variable, or a closure made in the other branch, which may capture nothing (FV-105).
# `fname*`: a variable named as a field is (FV-106).
# `drop*`, `call_*`: `drop` of a closure, and functions that call one and then drop or store it (FV-99).
# (`ring_h6`: a closure nothing calls, in a list. It was 0, as LLVM removed it, until FV-101.)
# `boxed*`: one that closures have (FV-102); the last two may be running when it is, so they leak.
# `turn_*`: a variable given another closure (FV-100). `nth_past*`: one of a list, or one made (FV-101).
while IFS='|' read -r name want prog; do run_test_async _own24_leaks "$name" "$want" "$prog"; done <<'OWN'
br_plain|0|fn go(n) { let f = |k| k + n; let h = if n > 5 { f } else { |k| k * 8 }; h(2) }
br_plain_used|0|fn go(n) { let f = |k| k + n; let h = if n > 5 { f } else { |k| k * 8 }; h(2) + f(1) }
br_plain_made|0|fn mk(n) { |k| k + n } fn go(n) { let f = mk(n); let h = if n > 5 { f } else { |k| k * 8 }; h(2) }
br_plain_three|0|fn go(n) { let f = |k| k + n; let h = if n > 9 { |k| k } else { if n > 5 { f } else { |k| k * 8 } }; h(2) }
br_plain_held|0|fn go(n) { let f = |k| k + n; let h = if n > 5 { f } else { |k| k * 8 }; let c = |k| h(k) + 1; c(2) + f(2) }
br_plain_set|0|fn go(n) { let f = |k| k + n; let h = if n > 5 { f } else { |k| k * 8 }; let s = h(1); h = |k| k - n; s = s + h(2); h = f; s + h(2) }
br_plain_str|0|fn go(n) { let t = str_concat("a", "b"); let f = |k| str_len(t) + k; let h = if n > 5 { f } else { |k| k * 8 }; h(2) }
br_match|0|type O = A | B; fn go(n) { let f = |k| k + n; let o = if n > 5 { A } else { B }; let h = match o { A => f, B => |k| k * n }; h(2) }
br_match_plain|0|type O = A(x) | B; fn go(n) { let f = |k| k + n; let o = if n > 5 { A(3) } else { B }; let h = match o { A(x) => f, B => |k| k * 8 }; h(2) + f(2) }
fname|0|type R = R(f, n); fn go(n) { let f = |k| k + n; let r = R(f, 1); (r.f)(2) }
fname_branch|0|type R = R(f, n); fn go(n) { let f = |k| k + n; let r = R(if n > 5 { f } else { |k| k * 8 }, 1); (r.f)(2) }
fname_other|0|type R = R(f, n); fn go(n) { let f = |k| k + n; let r = R(|k| k * n, 1); (r.f)(2) + f(1) }
fname_set|0|type R = R(f, n); fn go(n) { let f = |k| k + n; let r = R(|k| k * n, 1); r.f = |k| k; (r.f)(2) + f(1) }
drop|0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); let s = g(1); drop(g); s }
drop_made|0|fn mk(n) { |k| k + n } fn eat(f) { let s = f(1); drop(f); s } fn go(n) { eat(mk(n)) + eat(|k| k * n) }
drop_used_after|0|fn mk(n) { |k| k + n } fn eat(f) { let s = f(1); drop(f); s } fn go(n) { let g = mk(n); eat(g) + eat(g) + g(2) }
drop_one_path|0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); let s = g(1); if n > 50 { drop(g); s } else { s + 1 } }
drop_through|0|fn mk(n) { |k| k + n } fn eat(f) { let h = f; let s = h(1); drop(h); s } fn via(f) { eat(f) } fn go(n) { via(mk(n)) }
drop_twice|0|fn mk(n) { |k| k + n } fn eat(f, g) { drop(f); g(2) } fn go(n) { let g = mk(n); eat(g, g) }
drop_holding|0|fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn eat(f) { let s = f(1); drop(f); s } fn go(n) { eat(on(mk(n))) }
drop_field|0|type R = R(f, n); fn mk(n) { |k| k + n } fn eat(f) { let s = f(1); drop(f); s } fn go(n) { let r = R(mk(n), 1); eat(r.f) + (r.f)(2) }
drop_got|0|fn mk(n) { |k| k + n } fn go(n) { let c = shared(mk(n)); let g = get(c); let s = g(1); drop(g); s + get(c)(2) }
drop_given_next|0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); g = mk(n + 1); let s = g(1); drop(g); g = mk(7); s + g(1) }
call_store|0|type R = R(f, n); fn mk(n) { |k| k + n } fn st(f) { let s = f(1); R(f, s) } fn go(n) { let g = mk(n); let r = st(g); let q = st(mk(n)); (r.f)(1) + r.n + q.n + g(5) }
call_set|0|type R = R(f, n); fn mk(n) { |k| k + n } fn st(f, r) { let s = f(1); r.f = f; s } fn go(n) { let r = R(mk(1), 1); st(mk(n), &mut r) + (r.f)(1) }
call_cons|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn put(f, l) { let s = f(0); Cons(f, l) } fn go(n) { let l = put(mk(n), put(mk(5), Nil)); match &l { Nil => 0, Cons(h, t) => h(1) } }
turn_name|0|fn go(n) { let h = |k| k + n; let s = h(1); let g = |k| k * n; h = g; s + h(1) + g(2) }
turn_inner|0|fn go(n) { let h = |k| k + n; { let g = |k| k * n; h = g; g(2) }; h(1) }
turn_let|0|fn go(n) { let g = |k| k + n; let h = g; let s = h(1); h = |k| k * n; s + h(1) + g(1) }
turn_branch|0|fn go(n) { let g = |k| k + n; let h = |k| k * n; h = if n > 1 { g } else { |k| k - n }; h(1) + g(1) }
turn_loop|0|fn go(n) { let g = |k| k + n; let h = |k| k; let i = 0; while i < 5 { h = g; i = i + 1; } h(1) + g(1) }
turn_swap|0|fn go(n) { let g = |k| k + n; let h = |k| k * n; let t = h; h = g; g = t; h(1) + g(1) }
turn_lent|0|type List = Nil | Cons(head, tail); fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn go(n) { let s = Cons(n, Nil); let h = |k| len(s) * k + 3; { let g = |k| len(s) * k + 5; h = g; g(2) }; h(1) }
turn_given|0|fn st(f) { let h = |k| k; h = f; h } fn go(n) { let g = |k| k + n; let j = st(g); j(4) + g(1) }
turn_param|0|fn st(f, g) { f = g; f(1) } fn go(n) { let g = |k| k + n; st(|k| k * n, g) + g(1) }
turn_drop|0|fn go(n) { let g = |k| k + n; let h = |k| k * n; h = g; drop(g); let s = h(1); drop(h); s }
nth_past|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn ap(f) { f(1) } fn go(n) { let l = Cons(mk(n), Nil); ap(nth(&l, 1)) + ap(nth(&l, 0)) }
nth_past_call|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn ap(f) { f(1) } fn go(n) { let l = Cons(mk(n), Nil); let g = nth(&l, 1); g(1) + nth(&l, 1)(2) }
nth_past_given|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn ap(f) { f(1) } fn go(n) { let l = Cons(mk(n), Nil); let g = nth(l, 1); g(1) }
nth_past_stored|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn ap(f) { f(1) } fn go(n) { let l = Cons(mk(n), Nil); let m = Cons(nth(&l, 1), Nil); ap(nth(&m, 0)) }
boxed|0|fn go(n) { let g = |k| k + n; let c = |k| g(k) + 1; let s = c(1); g = |k| k * n; s + c(1) + g(1) }
boxed_name|0|fn go(n) { let g = |k| k + n; let c = |k| g(k) + 1; let h = |k| k * n; g = h; c(1) + g(1) + h(2) }
boxed_loop|0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); let c = |k| g(k) + 1; let i = 0; while i < 3 { g = mk(i); i = i + 1; } c(1) }
boxed_taken|0|fn go(n) { let g = |k| k + n; let c = |k| g(k) + 1; let t = g; g = |k| k * n; c(1) + t(1) }
boxed_second|0|fn go(n) { let g = |k| k + n; let c = |k| { let t = g; t(k) + t(1) }; g = |k| k * n; c(1) + c(2) }
boxed_stored|0|type R = R(f, n); fn go(n) { let g = |k| k + n; let c = |k| { let r = R(g, k); (r.f)(k) }; let q = R(g, 1); g = |k| k * n; c(1) + (q.f)(1) }
boxed_lent|0|fn ap(f, k) { f(k) } fn go(n) { let g = |k| k + n; let c = |k| ap(g, k) + 1; g = |k| k * n; ap(c, 1) + ap(g, 1) }
boxed_two|0|fn go(n) { let g = |k| k + n; let c = |k| g(k) + 1; let h = |k| c(k) * 2; g = |k| k - n; h(1) }
boxed_path|0|fn go(n) { let g = |k| k + n; let c = |k| g(k) + 1; if n > 50 { g = |k| k * n; 0 } else { 0 }; c(1) }
boxed_inside|32|fn run(f, c) { c(1); f(2) } fn go(n) { let g = |k| k + n; let c = |k| { g = |j| j * k; 0 }; run(g, c) + g(3) }
boxed_arg|32|fn go(n) { let g = |k| k + n; let c = |k| g(k); g({ g = |k| k - n; 2 }) + c(1) }
cp|0|fn cp(f, g) { |k| f(g(k)) } fn go(n) { let h = cp(|k| k + n, |k| k * n); h(3) }
tw|0|fn tw(f) { |k| f(f(k)) } fn go(n) { let h = tw(|k| k + n); h(3) }
twname|0|fn tw(f) { |k| f(f(k)) } fn go(n) { let g = |k| k + n; let h = tw(g); h(3) + g(1) }
renew|0|fn go(n) { let g = |k| k + n; let o = g; g = |k| o(k) + 1; g(3) }
cp3|0|fn cp(f, g) { |k| f(g(k)) } fn go(n) { let a = |k| k + n; let h = cp(a, cp(a, a)); h(3) }
mk|0|fn mk(n) { |k| k + n } fn tw(f) { |k| f(f(k)) } fn go(n) { tw(mk(n))(3) }
hold|0|fn go(n) { let a = |k| k + n; let h = |k| a(k) + 1; h(3) }
mc|0|fn mc(n) { let m = n; |k| { m = m + k; m } } fn go(n) { let c = mc(n); c(1) + c(2) }
box|0|fn go(n) { let g = |k| k + n; let m = n; g = |k| { m = k; m }; g(3) + m }
boxhere|0|fn go(n) { let m = n; let g = |k| { m = m + k; m }; g(3) + m }
same|0|fn cp(f, g) { |k| f(g(k)) } fn go(n) { let a = |k| k + n; let h = cp(a, a); h(3) }
mixed|0|fn cp(f, g) { |k| f(g(k)) } fn go(n) { let a = |k| k + n; let h = cp(a, cp(|k| k - n, a)); h(3) }
both_new|0|fn cp(f, g) { |k| f(g(k)) } fn go(n) { let h = cp(|k| k + n, cp(|k| k - n, |k| k * n)); h(3) }
chain|0|fn cp(f, g) { |k| f(g(k)) } fn go(n) { let a = |k| k + n; let i = cp(a, a); let h = cp(a, i); h(3) }
twice|0|fn tw(f) { |k| f(f(k)) } fn go(n) { let h = tw(tw(|k| k + n)); h(3) }
in_body|0|fn mk(n) { |k| k + n } fn cp(f, g) { |k| f(g(k)) } fn go(n) { let h = |j| cp(mk(j), mk(n))(j); h(3) + h(4) }
loop|0|fn cp(f, g) { |k| f(g(k)) } fn go(n) { let g = |k| k + n; let i = 0; while i < 3 { let o = g; g = |k| o(k) + 1; i = i + 1; } g(3) }
branch|0|fn cp(f, g) { |k| f(g(k)) } fn go(n) { let a = |k| k + n; let h = if n > 0 { cp(a, a) } else { |k| a(k) }; h(3) }
body_maker|0|fn tw(f) { |k| f(f(k)) } fn go(n) { let a = |k| k + n; let b = |j| tw(a)(j); b(3) + b(4) }
lends|0|type F = F(n); fn tw(f) { |k| f(f(k)) } fn go(n) { let x = F(n); let a = |k| k + x.n; let h = tw(a); h(3) }
second|0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); let h = g; g = mk(n + 1); h(3) + g(3) }
second_two|0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); let h = g; let i = g; g = mk(n + 1); let j = g; g = mk(4); h(3) + g(3) + i(1) + j(2) }
second_if|0|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); if n > 5 { let h = g; g = mk(n + 1); println(h(3)); } g(3) }
never_called|32|fn mk(n) { |k| k + n } fn cp(f, g) { |k| f(g(k)) } fn go(n) { if n > 5 { let g = cp(mk(n), |k| k + n + 3); n } else { let g = cp(|k| k + n, |k| k + n + 5); g(1) } }
box_param|0|fn mc(n) { |k| { n = n + k; n } } fn go(n) { let c = mc(n); c(1) + c(2) }
box_held|0|fn cp(f, g) { |k| f(g(k)) } fn mk(n) { let m = n; let c = |k| { m = m + k; m }; cp(c, |k| k + 1) } fn go(n) { let h = mk(n); h(3) + h(4) }
box_two_holders|0|fn cp(f, g) { |k| f(g(k)) } fn go(n) { let m = n; let c = |k| { m = m + k; m }; let h = cp(c, c); h(3) + m }
box_inner|0|fn mc(n) { let m = n; |k| |j| { m = m + k + j; m } } fn go(n) { let c = mc(n); let d = c(1); d(2) + d(3) }
box_given|0|fn mc(n) { let m = n; |k| { m = m + k; m } } fn ap(f, k) { f(k) } fn go(n) { ap(mc(n), 1) + mc(2)(n) }
box_turns|0|fn mc(n) { let m = n; |k| { m = m + k; m } } fn go(n) { let c = mc(n); let i = 0; while i < 3 { let o = c; c = mc(o(i)); i = i + 1; } c(1) }
box_branch|0|fn mc(n, c) { let m = n; let f = |k| { m = m + k; m }; if c > 5 { f } else { |k| m + k } } fn go(n) { let c = mc(n, n); c(1) + c(2) }
box_read|0|fn mc(n) { let m = n; let g = |k| m + k; m = m + 1; g } fn go(n) { let c = mc(n); c(1) + c(2) }
made_by_closure|0|fn mk(n) { |k| |j| j + k + n } fn go(n) { let c = mk(n); let d = c(1); let e = c(2); d(1) + e(2) + c(3)(4) }
box_chain|0|fn mc(n) { let m = n; |k| { m = m + k; m } } fn tw(f) { |k| f(f(k)) } fn go(n) { let c = mc(n); let d = tw(c); let e = tw(d); e(1) + c(1) }
box_loop|0|fn mc(n) { let m = n; |k| { m = m + k; m } } fn go(n) { let c = mc(n); let r = 0; let i = 0; while i < 3 { let j = i; let h = |k| { j = j + c(k); j }; r = r + h(1); i = i + 1; } r }
box_assigns_text|0|fn ap(f) { f(1) } fn go(n) { let c = |k| k + n; let x = "a"; let r = ap(|k| { let g = |j| { x = if c(j) > 3 { "b" } else { str_concat("s", int_to_str(n)) }; 1 }; g(1) + str_len(&x) }); r + c(1) + str_len(x) }
box_and_closure|0|fn mc(f, n) { let m = n; |i| |k| { m = f(k) + m; m } } fn go(n) { let c = mc(|k| k * n, n); let d = c(1); d(2) + d(3) + c(2)(1) }
box_two_and_closures|0|fn mc(f, g, n) { let m = n; let q = 0; |i| |k| { q = g(k) + 1; m = f(q) + m; m } } fn go(n) { let c = mc(|k| k * n, |k| k + n, n); let d = c(1); d(2) + d(3) + c(2)(1) }
task_makes|0|fn cp(f, g) { |k| f(g(k)) } fn go(n) { scope { spawn { let h = cp(|k| k + 1, |k| k * n); println(h(1)); } spawn { let h = cp(|k| k - n, |k| k * n); println(h(2)); } }; n }
task_counter|0|fn mc(n) { let m = n; |k| { m = m + k; m } } fn go(n) { scope { spawn { let c = mc(n); println(c(1) + c(2)); } spawn { let d = mc(2); println(d(1)); } }; n }
task_two_hold|0|fn cp(f, g) { |k| f(g(k)) } fn go(n) { let a = |k| k + n; scope { spawn { let h = cp(a, a); println(h(1)); } spawn { let h = cp(a, cp(a, a)); println(h(2)); } }; a(3) }
task_sets|0|fn mc(n) { let m = n; |k| { m = m + k; m } } fn go(n) { let m = n; scope { spawn { m = m + 5; } }; let c = |k| { m = m + k; m }; let d = mc(m); c(1) + d(2) }
task_box|0|fn mk(n) { let m = n; let r = 0; scope { spawn { r = m + 1; } }; |k| { m = m + k + r; m } } fn go(n) { let c = mk(n); c(1) + c(2) }
task_box_only|0|fn mk(n) { let m = n; scope { spawn { m = m + 1; } }; |k| { m = m + k; m } } fn go(n) { let c = mk(n); c(1) + c(2) }
task_chain|0|fn w(f) { |i| f(i) } fn go(n) { let f = |k| k + n; let g = w(f); scope { spawn { println(w(g)(1)); } spawn { println(w(f)(2)); } }; g(3) }
made_in_two|0|fn w(f) { |i| f(i) } fn go(n) { let f = |k| k + n; let t = || { let h = w(f); h(1) }; let u = || { let h = w(f); h(2) }; t() + u() + f(3) }
made_in_two_of_two|0|fn w(f) { |i| f(i) } fn go(n) { let f = |k| k + n; let e = |k| k - n; let t = || { let h = w(f); h(1) }; let u = || { let h = w(e); h(2) }; t() + u() + f(3) + e(1) }
cyc|40|fn go(n) { let g = |k| k; g = |k| if k > 1 { k } else { g(k + n) }; g(0) }
kept_r2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn go(n) { let r = R(mk(n), 1); println((r.f)(r.n)); 0 }
kept_r4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn go(n) { let r = R(mk(n), 1); r.f = mk(n + 3); println((r.f)(r.n)); 0 }
kept_l1|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn go(n) { let l = Cons(mk(n), Nil); println(hd(l, 2)); 0 }
kept_l4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn go(n) { let l = Nil; let i = 0; while i < 3 { l = Cons(mk(i + n), l); i = i + 1; }; println(hd(l, 2)); 0 }
kept_l6|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn go(n) { let g = mk(n); let l = Cons(g, Cons(g, Nil)); println(hd(&l, 2)); println(g(3)); 0 }
kept_t1|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn go(n) { let r = R(mk(n), 1); let o = replace(r.f, mk(5)); println(o(1)); 0 }
kept_t3|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn go(n) { let c = shared(mk(n)); let q = get(c); println(q(1)); set(c, mk(n + 2)); println(get(c)(1)); 0 }
kept_t8|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn w(f) { R(f, 1) } fn go(n) { let r = w(mk(n)); println((r.f)(1)); let g = mk(n); let q = w(g); println(g(4)); println((q.f)(2)); 0 }
kept_u2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn rev(l, a) { match l { Nil => a, Cons(h, t) => rev(t, Cons(h, a)) } } fn go(n) { let l = rev(Cons(mk(n), Cons(mk(9), Nil)), Nil); println(hd(l, 1)); 0 }
kept_u5|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn go(n) { let r = R(|k| k + n, 1); let g = if n > 1 { r.f } else { mk(7) }; println(g(2)); 0 }
kept_u7|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn cnt(n) { let m = n; |k| { m = m + k; m } } fn go(n) { let r = R(cnt(n), 1); println((r.f)(1)); println((r.f)(1)); let g = r.f; println(g(1)); 0 }
kept_v2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn go(n) { let c = shared(mk(n)); println(get(c)(1)); 0 }
kept_v6|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn first(l) { match l { Nil => mk(0), Cons(h, t) => h } } fn go(n) { let l = Cons(mk(n), Cons(mk(4), Nil)); let g = first(&l); println(g(1)); println(first(&l)(1)); 0 }
kept_v8|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn w(f) { R(f, 1) } fn go(n) { let r = w(|k| k * n); println((r.f)(4)); let l = Cons(w(mk(n)), Nil); match &l { Nil => 0, Cons(h, t) => println((h.f)(1)) }; 0 }
kept_w3|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn go(n) { let r = shared(mk(n)); println(get(r)(2)); 0 }
kept_w6|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn id(f) { f } fn go(n) { let h = R(id(mk(n)), 1); println((h.f)(1)); 0 }
kept_e4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn map(l, d) { match l { Nil => Nil, Cons(h, t) => Cons(|x| h(x) + d, map(t, d)) } } fn go(n) { let l1 = Cons(mk(n), Nil); let l3 = map(l1, 3); let l4 = copy(&l3); println(hd(&l4, 1)); 0 }
kept_f1|0|type File = File(k); type R = R(f, n); fn on(f) { |k| f(k) + 1 } fn go(n) { let r3 = R(|k| k + n, 2); let g2 = |k| k * 3 + n; r3.f = on(|k| g2(k) + 1); println((r3.f)(4)); 0 }
kept_f4|0|type File = File(k); type R = R(f, n); fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g } fn on(f) { |k| f(k) + 1 } fn go(n) { let r1 = R(mt(5, 0), 2); let g2 = |k| k * 3 + n; let r3 = copy(&r1); r3.f = on(|k| g2(k) + 1); { let z = r1.f; println(z(4)); } println(g2(2)); 0 }
kept_m2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn ap(f, k) { f(k) } fn wr(f, n) { R(f, n) } fn wl(f, l) { Cons(f, l) } fn gf(r) { r.f } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn rev(l, a) { match l { Nil => a, Cons(h, t) => rev(t, Cons(h, a)) } } fn map(l, d) { match l { Nil => Nil, Cons(h, t) => Cons(|x| h(x) + d, map(t, d)) } } fn chg(r, d) { r.f = mk(d); 0 } fn eat(r) { (r.f)(r.n) } fn go(n) { let l1 = Cons(if n > 1 { mk(n + 2) } else { |k| k * 8 + n }, Cons({ let b2 = |k| k * 9 + n; println(b2(1)); b2 }, Nil)); let l3 = map(l1, 3); let l4 = copy(&l3); 0 } 
kept_m4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn ap(f, k) { f(k) } fn wr(f, n) { R(f, n) } fn wl(f, l) { Cons(f, l) } fn gf(r) { r.f } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn rev(l, a) { match l { Nil => a, Cons(h, t) => rev(t, Cons(h, a)) } } fn map(l, d) { match l { Nil => Nil, Cons(h, t) => Cons(|x| h(x) + d, map(t, d)) } } fn chg(r, d) { r.f = mk(d); 0 } fn eat(r) { (r.f)(r.n) } fn go(n) { let r1 = R(mt(5, 0), 2); let g2 = |k| k * 3 + n; let r3 = copy(&r1); r3.f = on(|k| g2(k) + 1); { let z = r1.f; println(z(4)); } 0 } 
kept_never_called|16|type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn put(l, f) { l.head = f; 0 } fn go(n) { let x = File(n); let l = Cons(|k| k, Nil); put(&mut l, |k| { drop(x); k }); x = File(2); 0 }
kept_t9|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn gf(r) { r.f } fn go(n) { let r = R(mk(n), 1); let g = gf(&r); drop(r); println(g(1)); 0 }
pass_i4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn wr(f, n) { R(f, n) } fn gf(r) { r.f } fn go(n) { let g = mk(n); let h = id(g); println(h(2)); println(g(3)); 0 }
pass_i6|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn wr(f, n) { R(f, n) } fn gf(r) { r.f } fn go(n) { let g = mk(n); let r = R(id(g), 1); println((r.f)(2)); println(g(3)); 0 }
pick_f4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn wr(f, n) { R(f, n) } fn gf(r) { r.f } fn go(n) { let g = mk(n); let q = R(if n > 1 { mk(6) } else { g }, 1); println((q.f)(2)); println(g(1)); 0 }
pick_f5|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn wr(f, n) { R(f, n) } fn gf(r) { r.f } fn go(n) { let g = mk(n); let h = if n > 1 { mk(6) } else { g }; println(h(2)); println(g(1)); 0 }
pick_p1|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let s = Cons(n, Nil); let h = { let g = |k| len(s) * k + 2; println(g(8)); if n > 5 { g } else { |k| k * 5 + len(s) } }; println(aq(h, 2)); println(h(8)); 0 }
pick_p2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let s = Cons(n, Nil); println(aq({ let g = if n > 1 { |k| len(s) * k + 3 } else { |k| k * 9 + len(s) }; println(g(5)); if n > 50 { g } else { |k| k + len(s) } }, 2)); 0 }
pick_p3|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let h = { let g = mk(n); if n > 50 { g } else { mk(2) } }; println(aq(h, 2)); 0 }
pick_p4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let g = mk(n); println(aq(if n > 50 { g } else { mk(2) }, 2)); println(g(1)); 0 }
pick_p6|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let g = mk(n); let r = R({ let q = mk(3); if n > 50 { q } else { g } }, 1); println((r.f)(1)); println(g(1)); 0 }
pick_a6|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let l = Cons(File(n), Nil); let g = |k| len(l) + k; let h = if n > 0 { |k| len(l) * k } else { g }; println(aq(h, 2)); println(aq(g, 3)); 0 }
pick_a9|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let g = mk(n); let i = 0; while i < 3 { let h = if i > 1 { g } else { id(g) }; println(aq(h, i)); i = i + 1; }; println(aq(g, 1)); 0 }
pick_b1|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let g = mk(n); let h = if n > 0 { if n > 1 { g } else { mk(3) } } else { let q = mk(4); println(q(1)); q }; println(aq(h, 2)); println(aq(g, 1)); 0 }
pick_b2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let g = mk(n); let h = if n > 0 { g } else { |k| g(k) + 1 }; println(aq(h, 2)); println(aq(g, 1)); 0 }
pick_b3|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let g = mk(n); let r = R(if n > 0 { g } else { mk(2) }, 1); let h = if n > 1 { r.f } else { g }; r.f = mk(7); println(aq(h, 2)); println(aq(g, 1)); 0 }
pick_b5|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let g = mk(n); let h = id(id(g)); let j = id(h); println(aq(j, 2)); println(aq(h, 2)); println(aq(g, 1)); 0 }
pick_b9|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let g = mk(n); let h = if n > 0 { g } else { mk(2) }; let j = |k| h(k) + g(k); println(aq(j, 2)); println(aq(h, 1)); 0 }
part_given|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn wr(f, n) { R(f, n) } fn gf(r) { r.f } fn go(n) { let r = R(mk(n), 4); let g = gf(&r); println(g(2)); 0 }
part_h1|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn gf(r) { r.f } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn go(n) { let r = R(mk(n), 4); let g = gf(r); println(g(2)); 0 }
part_h3|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn gf(r) { r.f } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn go(n) { println(gf(R(mk(n), 4))(2)); 0 }
part_h5|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn gf(r) { r.f } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn hh(r) { let g = r.f; println(g(1)); g } fn go(n) { let r = R(mk(n), 4); let g = hh(&r); println(g(2)); 0 }
part_h6|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn gf(r) { r.f } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn hh(r) { R(r.f, 2) } fn go(n) { let r = R(mk(n), 4); let g = hh(&r); println((g.f)(2)); 0 }
part_h9|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn gf(r) { r.f } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn hh(r) { if r.n > 3 { r.f } else { mk(1) } } fn go(n) { let r = R(mk(n), 4); let g = hh(&r); println(g(2)); 0 }
part_j1|0|type List = Nil | Cons(head, tail); type R = R(f, n); type D = D(f, k); drop D(f, k) { println(100 + k) } type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn gf(r) { r.f } fn go(n) { let r = D(mk(n), 4); let g = gf(r); println(g(2)); 0 }
part_j4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type D = D(f, k); drop D(f, k) { println(100 + k) } type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn gf(r) { r.f } fn go(n) { let r = R(mk(n), File(3)); let g = gf(r); println(g(2)); 0 }
part_k3|0|type List = Nil | Cons(head, tail); type R = R(f, n); type D = D(f, k); drop D(f, k) { println(100 + k) } type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn gf(r) { r.f } fn hh(r) { r.a.f } type P = P(a, b); fn go(n) { let r = P(R(mk(n), n), 1); let g = hh(&r); println(g(2)); 0 }
part_k7|0|type List = Nil | Cons(head, tail); type R = R(f, n); type D = D(f, k); drop D(f, k) { println(100 + k) } type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn gf(r) { r.f } fn go(n) { let r = R(mk(n), n); let c = shared(gf(&r)); let s = gf(&r); r.f = mk(5); println(s(1)); println(gf(&r)(1)); println(get(c)(1)); 0 }
part_k6|16|type List = Nil | Cons(head, tail); type R = R(f, n); type D = D(f, k); drop D(f, k) { println(100 + k) } type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn gf(r) { r.f } fn go(n) { let r = R(mk(n), n); let h = |x| x.f; let g = h(&r); println(g(3)); 0 }
part_r4|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn rev(l, a) { match l { Nil => a, Cons(h, t) => rev(t, Cons(h, a)) } } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn go(n) { let l = Cons(mk(n), Nil); let m = rev(&l, Nil); println(all(&m, 1)); println(all(&l, 1)); 0 }
part_s2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn own(a) { |k| { let r = k + a.k; drop(a); r } } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn rv(r) { match r { R(f, n) => R(f, n + 1) } } fn ap(f, k) { f(k) } fn go(n) { let r = R(mk(n), 1); let q = rv(r); println((q.f)(1)); 0 }
given_a1|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn go(n) { let g = pk(mk(2), mk(n), n - 1); println(g(7)); 0 }
given_a2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn go(n) { let g = mk(n); let h = pk(g, mk(3), n - 1); println(h(7)); println(g(1)); 0 }
given_a3|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn go(n) { let g = mk(n); let e = mk(3); let h = pk(g, e, n - 1); println(h(7)); println(g(1)); println(e(1)); 0 }
given_a8|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn go(n) { let r = R(pk(mk(2), mk(n), n - 1), 1); println((r.f)(7)); 0 }
given_b1|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn sn(f, g) { g } fn go(n) { let h = sn(mk(1), mk(n)); println(h(7)); 0 }
given_c1|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn w(f) { id(f) } fn go(n) { let h = w(mk(1)); println(h(7)); let g = mk(n); let e = w(g); println(e(1)); println(g(1)); 0 }
given_c2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn w(f, g, c) { pk(g, f, c) } fn go(n) { let h = w(mk(1), mk(n), n - 1); println(h(7)); 0 }
given_c3|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn lp(f, n) { if n > 0 { lp(f, n - 1) } else { f } } fn go(n) { let h = lp(mk(1), 3); println(h(7)); let g = mk(n); let k = lp(g, 2); println(k(1)); println(g(1)); 0 }
given_c4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn kk(f) { println(f(1)); f } fn go(n) { let h = kk(mk(1)); println(h(7)); let g = mk(n); let k = kk(g); println(k(1)); println(g(1)); 0 }
given_c5|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn s2(f, r) { r.f = f; f } fn go(n) { let r = R(mk(2), 1); let h = s2(mk(n), &mut r); println(h(7)); println((r.f)(1)); 0 }
given_d2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn go(n) { let g = mk(n); println(ap(pk(g, g, n), 3)); println(g(1)); 0 } fn ap(f, k) { f(k) }
given_d4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn go(n) { let r = R(mk(n), 1); r.f = pk(r.f, mk(3), n - 1); println((r.f)(2)); r.f = pk(r.f, on(r.f), n - 1); println((r.f)(2)); 0 }
given_d7|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn go(n) { let g = mk(n); let l = Cons(pk(g, id(g), n), Cons(id(id(g)), Nil)); println(len(&l)); match &l { Nil => 0, Cons(h, t) => { println(h(1)); 0 } }; println(g(1)); 0 }
given_d8|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn q3(f, g, h, c) { if c > 1 { f } else { if c > 0 { g } else { println(5); h } } } fn go(n) { let a = q3(mk(1), mk(2), mk(3), n); println(a(1)); 0 }
given_d9|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn mb(f, c) { let y = c + 1; if y > 2 { f } else { mk(y) } } fn go(n) { let a = mb(mk(1), n); println(a(1)); let g = mk(9); let b = mb(g, n); println(b(1)); println(g(1)); 0 }
given_e2|0|type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn pk(f, g, c) { if c > 0 { f } else { g } } fn sn(f, g) { g } fn st(n) { str_concat("s", int_to_str(n)) } fn go(n) { let r = pk(File(1), File(n), n - 1); println(r.k); 0 }
given_e8|0|type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn pk(f, g, c) { if c > 0 { f } else { g } } fn sn(f, g) { g } fn st(n) { str_concat("s", int_to_str(n)) } fn go(n) { let h = sn(mk(1), mk(n)); println(h(7)); let r = sn(File(1), File(n)); println(r.k); println(sn(st(1), st(n))); 0 }
given_e9|0|type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn pk(f, g, c) { if c > 0 { f } else { g } } fn sn(f, g) { g } fn st(n) { str_concat("s", int_to_str(n)) } fn go(n) { let h = sn(mk(1), mk(n)); println(h(7)); let g = mk(n); let k = sn(g, g); println(k(1)); println(g(1)); 0 }
given_dead|0|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn go(n) { let g = pk(mk(2), mk(n), 0 - 1); println(g(7)); let e = mk(3); println(pk(e, mk(4), 0)(1)); println(e(1)); 0 }
given_mixed|32|type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn pk(f, g, c) { if c > 0 { f } else { g } } fn sn(f, g) { g } fn st(n) { str_concat("s", int_to_str(n)) } fn go(n) { let r = pk(R(1, 2), R(3, n), n - 1); println(r.n); let h = pk(mk(1), mk(2), n); println(h(1)); 0 }
given_block|16|type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn go(n) { let g = mk(2); println(({ let b = g; println(b(4)); b })(9)); 0 }
list_a1|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn go(n) { let l = Cons(mk(n), Cons(mk(2), Nil)); println(all(&l, 1)); let g = nth(&l, 1); println(g(2)); 0 }
list_a2|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn go(n) { let l = Cons(mk(n), Cons(mk(2), Nil)); let g = nth(&l, 1); println(g(2)); 0 }
list_a5|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn go(n) { let l = Cons(mk(n), Cons(mk(2), Nil)); println(all(&l, 1)); let s = Cons(n, Nil); println(len(&s)); 0 }
list_a7|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn aq(f, k) { f(k) } fn go(n) { let l = Cons(mk(n), Cons(mk(2), Nil)); println(all(&l, 1)); let s = Cons(n, Nil); println(aq(|k| len(s) * k, 8)); 0 }
list_b1|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn go(n) { let l = Cons(mk(n), Cons(mk(2), Nil)); println(all(&l, 1)); let g = nth(&l, 2); println(g(2)); 0 }
list_c2|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } type R = R(f, n); fn go(n) { let q = R(7, 1); let r = R(mk(n), 1); let g = r.f; drop(r); println(g(1)); println(q.f); 0 }
list_c5|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn go(n) { let l = Cons(1, Cons(mk(n), Cons(2, Cons(mk(3), Nil)))); println(len(&l)); 0 }
list_c7|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn go(n) { let c = shared(1); let d = shared(mk(n)); println(get(c)); println(get(d)(1)); set(d, mk(3)); println(get(d)(1)); 0 }
list_c9|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } type File = File(k); drop File(k) { println(200 + k) } type R = R(f, n); fn go(n) { let r = R(1, 1); let l = R(mk(n), 1); let q = R(File(n), 1); println((l.f)(1)); println(r.f); println(q.f.k); 0 }
list_d1|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } type R = R(f, n); fn go(n) { let r = R(1, 1); let l = R(mk(n), 1); let q = R(int_to_str(n), 1); println((l.f)(1)); println(r.f); println(q.f); 0 }
list_d2|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } type R = R(f, n); fn go(n) { let r = R(1, 1); let g = mk(n); let l = R(|k| g(k) + 1, 1); println((l.f)(1)); println(r.f); println(g(1)); 0 }
list_e5|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn go(n) { let l = Cons(mk(n), Cons(mk(2), Cons(mk(3), Nil))); let i = 0; while i < 4 { let g = nth(&l, i); println(g(1)); i = i + 1; } let m = Cons(nth(&l, 1), Nil); println(all(&m, 2)); println(all(&l, 1)); 0 }
list_f1|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn f(c, n) { let g = mk(n); if c > 1 { g } else { mk(2) } } fn go(n) { let h = f(n, 4); println(h(1)); 0 }
list_f2|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn f(c, n) { let g = mk(n); let e = mk(7); println(e(1)); if c > 1 { g } else { if c > 0 { e } else { mk(2) } } } fn go(n) { let h = f(n, 4); println(h(1)); println(f(n - 1, 3)(2)); 0 }
list_f3|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn f(c, n) { let g = mk(n); let e = g; if c > 1 { e } else { g } } fn go(n) { let h = f(n, 4); println(h(1)); 0 }
list_f4|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } type R = R(f, n); fn f(c, r) { let g = r.f; if c > 1 { g } else { println(g(3)); mk(1) } } fn go(n) { let r = R(mk(n), 1); let h = f(n, &r); println(h(1)); println((r.f)(1)); 0 }
list_f5|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn aq(f, k) { f(k) } fn go(n) { println(aq({ let g = mk(n); if n > 1 { g } else { mk(4) } }, 3)); let x = { let g = mk(n); let h = mk(3); if n > 1 { g } else { h } }; println(x(1)); 0 }
list_f6|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn go(n) { let i = 0; while i < 3 { let x = { let g = mk(i); if i > 1 { println(g(0)); g } else { mk(4) } }; println(x(1)); i = i + 1; } 0 }
list_f7|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn f(c, n) { let g = mk(n); if c > 1 { |k| g(k) + 1 } else { g } } fn go(n) { let h = f(n, 4); println(h(1)); 0 }
list_f8|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn f(c, s) { let g = |k| len(s) + k; if c > 1 { g(1) } else { g(2) } } fn go(n) { let s = Cons(n, Nil); println(f(n, &s)); let y = { let g = |k| len(s) + k; if n > 1 { g } else { |k| len(s) * k } }; println(y(3)); 0 }
list_g1|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } type R = R(f, n); fn f(c, r) { let g = mk(c); if c > 1 { r.f = g; g } else { mk(1) } } fn go(n) { let r = R(mk(n), 1); let h = f(n, &mut r); println(h(1)); println((r.f)(1)); 0 }
list_a4|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn go(n) { let l = Cons(mk(n), Cons(mk(2), Nil)); println(nth(&l, 1)(2)); println(nth(&l, 0)(2)); 0 }
list_c3|16|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn hd(l) { match l { Nil => 0, Cons(h, t) => h } } fn go(n) { let s = Cons(n, Nil); let l = Cons(mk(n), Nil); let g = hd(l); println(g(1)); println(hd(s)); 0 }
list_e1|48|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn last(l, d) { match l { Nil => d, Cons(h, t) => last(t, h) } } fn go(n) { let l = Cons(mk(n), Cons(mk(2), Nil)); let g = last(&l, mk(5)); println(g(2)); println(all(&l, 1)); 0 }
list_e3|0|type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn ev(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { od(t, i - 1) } else { h } } } fn od(l, i) { match l { Nil => mk(1), Cons(h, t) => if i > 0 { ev(t, i - 1) } else { h } } } fn go(n) { let l = Cons(mk(n), Cons(mk(2), Cons(mk(3), Nil))); println(ev(&l, 1)(2)); let g = ev(&l, 2); println(g(1)); println(od(&l, 5)(1)); 0 }
ring_h1|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn go(n) { let l = Cons(mk(n + 5), Cons(|k| k * 6 + n, Nil)); println(all(&l, 1)); let g = nth(&l, 2); println(g(2)); 0 }
ring_h3|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn go(n) { let l = Cons(mk(n + 5), Cons(|k| k * 6 + n, Nil)); println(all(&l, 1)); let g = nth(&l, 1); println(g(2)); 0 }
ring_h5|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn go(n) { let l = Cons(mk(n + 5), Cons(|k| k * 6 + n, Nil)); let g = nth(&l, 2); println(g(2)); 0 }
ring_h6|16|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn go(n) { let l = Cons(|k| k * 6 + n, Nil); let g = nth(&l, 1); println(g(2)); 0 }
ring_h8|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn go(n) { let l = Cons(|k| k * 6 + n, Cons(|k| k * 2 + n, Nil)); let g = nth(&l, 1); println(g(2)); 0 }
ring_i1|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn ev(n, c) { if c > 0 { od(n, c - 1) } else { mk(n) } } fn od(n, c) { if c > 0 { ev(n, c - 1) } else { mk(n + 1) } } fn go(n) { let g = ev(n, 3); println(g(2)); let h = od(n, 2); println(h(1)); 0 }
ring_i3|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn aa(n, c) { if c > 0 { bb(n, c - 1) } else { mk(n) } } fn bb(n, c) { if c > 0 { cc(n, c - 1) } else { mk(n) } } fn cc(n, c) { if c > 0 { aa(n, c - 1) } else { mk(n) } } fn go(n) { let g = aa(n, 5); println(g(2)); println(bb(n, 4)(1)); println(cc(n, 3)(1)); 0 }
ring_i4|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn ev(r, c) { if c > 0 { od(r, c - 1) } else { mk(c) } } fn od(r, c) { if c > 0 { ev(r, c - 1) } else { r.f } } fn go(n) { let r = R(mk(n), 1); let h = ev(&r, 3); println(h(2)); println((r.f)(2)); 0 }
ring_j1|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn pk(r, c) { let g = r.f; if c > 0 { g } else { mk(3) } } fn go(n) { let r = R(mk(n), 1); let h = pk(&r, 1); println(h(2)); println(pk(&r, 0)(1)); println((r.f)(1)); 0 }
ring_j2|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn pk(r, c) { let g = r.f; if c > 0 { r.f = mk(c); g } else { mk(3) } } fn go(n) { let r = R(mk(n), 1); let h = pk(&mut r, n); println(h(2)); println((r.f)(1)); 0 }
ring_j3|0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn ls(l, k) { match l { Nil => k, Cons(h, t) => { let g = h; if k > 3 { g(k) } else { ls(t, g(k)) } } } } fn go(n) { let l = Cons(mk(n), Cons(|k| k * 2 + n, Nil)); println(ls(&l, 1)); println(all(&l, 1)); 0 }
ring_i2|16|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn ev(f, c) { if c > 0 { od(f, c - 1) } else { mk(c) } } fn od(f, c) { if c > 0 { ev(f, c - 1) } else { f } } fn go(n) { let g = mk(n); let h = ev(g, 3); println(h(2)); println(g(2)); let k = od(g, 1); println(k(2)); 0 }
ring_j4|48|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn nx(l, i, d) { match l { Nil => d, Cons(h, t) => if i > 0 { nx(t, i - 1, h) } else { h } } } fn go(n) { let l = Cons(mk(n), Cons(|k| k * 2 + n, Nil)); let d = mk(9); println(nx(&l, n, d)(1)); println(nx(&l, 5, d)(1)); println(all(&l, 1)); println(d(1)); 0 }
cell_ea1|0|fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn go(n) { let c = shared(mk(n)); println(ap(get(c), 3)); 0 }
cell_ea2|0|fn mk(n) { |k| k + n } fn id(f) { f } fn go(n) { let c = shared(mk(n)); let h = id(get(c)); println(h(3)); 0 }
cell_ea3|0|type R = R(f, n); fn mk(n) { |k| k + n } fn pk(f, n) { R(f, n) } fn go(n) { let c = shared(mk(n)); let r = pk(get(c), 3); println((r.f)(3)); 0 }
cell_ea4|0|fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn go(n) { let c = shared(mk(n)); let h = on(get(c)); println(h(3)); 0 }
cell_eb4|0|type R = R(f, n); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn go(n) { let r = R(mk(n), 1); println(ap(copy(&r.f), 3)); 0 }
cell_fa1|0|type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn go(n) { let w = W(shared(mk(n)), 1); println(ap(get(w.c), 3)); println(get(w.c)(1)); 0 }
cell_fa3|0|type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn go(n) { let c = shared(mk(n)); println(tw(get(c), get(c))); println(get(c)(1)); 0 }
cell_fa4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn st(f, c) { set(c, mk(50)); f(1) } fn go(n) { let c = shared(mk(n)); println(st(get(c), c)); println(get(c)(1)); 0 }
cell_fa5|0|type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn go(n) { let c = shared(if n > 0 { mk(n) } else { mm(n) }); println(ap(get(c), 3)); println(ap(get(c), 4)); 0 }
cell_fa6|0|type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn go(n) { let c = shared(mk(n)); let d = shared(get(c)); set(c, get(d)); set(d, on(get(c))); println(ap(get(d), 2)); println(ap(get(c), 2)); 0 }
cell_fa9|0|type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn go(n) { let c = shared(mk(n)); let i = 0; while i < 3 { i = i + 1; println(ap(get(c), i)); set(c, on(get(c))); } println(get(c)(1)); 0 }
cell_fb2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn pick(a, b, n) { if n > 0 { a } else { b } } fn go(n) { let c = shared(mk(n)); let h = pick(get(c), mk(9), n); println(h(3)); let q = pick(get(c), get(c), n); println(q(3)); println(get(c)(1)); 0 }
cell_fb4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn go(n) { let c = shared(mk(n)); scope { spawn { println(ap(get(c), 3)); } } println(ap(get(c), 1)); 0 }
cell_fb5|0|type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn wr(f, c) { set(c, f); 0 } fn go(n) { let c = shared(mk(n)); let d = shared(mk(7)); wr(get(c), d); wr(get(d), d); println(get(d)(1)); println(get(c)(1)); 0 }
cell_fc1|0|type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn nx(c, k) { if k > 0 { ap(get(c), k) + nx(c, k - 1) } else { 0 } } fn go(n) { let c = shared(on(mk(n))); println(nx(c, 4)); println(get(c)(1)); 0 }
cell_fc2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn mb() { let t = 0; |k| { t = t + k; t } } fn go(n) { let c = shared(mb()); println(ap(get(c), 3)); println(ap(get(c), 4)); 0 }
made_ha1|0|type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { println(ap(mr(n).f, 3)); 0 }
made_ha2|0|type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { println(mr(n).f(3)); 0 }
made_ha3|0|type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { let h = mr(n).f; println(h(3)); 0 }
made_ha8|0|type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { println(ap(B(mr(n), 1).r.f, 3)); 0 }
made_hb4|0|type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { let r = mr(7); println(ap((if n > 1 { copy(&r) } else { mr(n) }).f, 3)); println((if n > 1 { copy(&r) } else { mr(n) }).f(3)); 0 }
made_hb6|0|type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { println(B(mr(n), 1).r.f(3)); let h = B(mr(n), 1).r.f; println(h(2)); 0 }
made_hb8|0|type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn mq(n) { R(if n > 0 { mk(n) } else { mm(n) }, 1) } fn go(n) { println(ap(mq(n).f, 3)); let h = mq(n).f; println(h(2)); println(mq(n).f(3)); 0 }
made_hb9|0|type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { let c = shared(mr(n)); println(get(c).f(3)); println(ap(get(c).f, 3)); let h = get(c).f; set(c, mr(9)); println(h(3)); 0 }
made_hc1|0|type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn gf(n) { mr(n).f } fn go(n) { let h = gf(n); println(h(3)); println(gf(n)(1)); let r = R(gf(n), 2); println(r.f(1)); r.f = mr(n + 1).f; println(r.f(1)); 0 }
made_hc2|0|type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { let l = Cons(mr(n).f, Cons(mr(n + 1).f, Nil)); println(match l { Nil => 0, Cons(h, t) => h(1) }); let c = shared(mr(n).f); println(get(c)(1)); 0 }
made_hc3|0|type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn mb(n) { let t = n; R(|k| { t = t + k; t }, 1) } fn go(n) { let h = mb(n).f; println(h(3)); println(h(3)); println(mb(n).f(3)); 0 }
made_hb1|16|type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { println(ap(&mr(n).f, 3)); 0 }
mix_haa1|0|type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn ap(f, n) { f(n) } fn go(n) { let a = P(|k| k * 3 + n, 2).a; println(P(R(mt(4), 3), 1).a.f(2)); 0 }
mix_haa2|0|type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn ap(f, n) { f(n) } fn go(n) { let a = P(|k| k * 3 + n, 2); println((a.a)(1)); let b = P(R(mt(4), 3), 1); println((b.a.f)(2)); 0 }
mix_haa3|0|type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn ap(f, n) { f(n) } fn go(n) { let c = shared(mt(n)); let d = shared(R(mt(4), 8)); println(get(c)(1)); println(get(d).f(2)); 0 }
mix_haa5|0|type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn ap(f, n) { f(n) } fn go(n) { let r = R(mt(n), 2); let a = P(|k| k * 3 + n, r.f).b; println(a(1)); let b = P(mr(r.f, 3), 1).a.f; println(b(1)); 0 }
mix_gia4|0|type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 }  fn mr(f, n) { R(f, n) } fn go(n) { let r = R(mt(n), 2); let a = P(|k| k * 3 + n, r.f).b; println(a(1)); let g = replace(r.f, on(P(mr(r.f, 3), 1).a.f)); println(g(1)); println(r.f(2)); 0 }
mix_gia7|16|type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 }  fn mr(f, n) { R(f, n) } fn go(n) { let r = R(mt(n), 2); let a = P(|k| k * 3 + n, 2).a; r.f = on(P(R(mt(4), 3), 1).a.f); println(r.f(2)); 0 }
mix_gib5|0|type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 }  fn mr(f, n) { R(f, n) } fn go(n) { let a = P(|k| k * 3 + n, 2).a; let g = P(R(mt(4), 3), 1).a.f; println(g(2)); 0 }
mix_hba1|0|type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn go(n) { let p = P(|k| k * 3 + n, mt(n)); println((p.b)(1)); let q = P(R(mt(n), 3), 1); println((q.a.f)(1)); 0 }
mix_hca1|16|type List = Nil | Cons(head, tail); type P = P(a, b); type R = R(f, n); type S = S(g, h); type File = File(k); drop File(k) { println(200 + k) } fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn id(f) { f } fn ap(f, k) { f(k) } fn go(n) { let p = P(|k| k * 3 + n, mt(n)); println((p.b)(1)); let q = P(R(mt(n), 3), S(mt(1), File(n))); println((q.a.f)(1)); 0 }
mix_hca4|32|type List = Nil | Cons(head, tail); type P = P(a, b); type R = R(f, n); type S = S(g, h); type File = File(k); drop File(k) { println(200 + k) } fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn id(f) { f } fn ap(f, k) { f(k) } fn go(n) { let l = Cons(|k| k + n, Nil); let m = Cons(R(mt(n), 1), Cons(R(mt(2), 1), Nil)); println(match m { Nil => 0, Cons(h, t) => (h.f)(3) }); let o = Cons(mt(3), Nil); println(match o { Nil => 0, Cons(h, t) => h(3) }); 0 }
mix_hca6|0|type List = Nil | Cons(head, tail); type P = P(a, b); type R = R(f, n); type S = S(g, h); type File = File(k); drop File(k) { println(200 + k) } fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn id(f) { f } fn ap(f, k) { f(k) } fn go(n) { let c = shared(mt(n)); let d = shared(R(get(c), 8)); println(ap(get(d).f, 2)); let e = shared(R(R(get(c), 1), 2)); println(get(e).f.f(1)); set(d, R(on(get(c)), 2)); println(get(d).f(2)); println(get(c)(5)); 0 }
mix_hda1|56|type P = P(a, b); type R = R(f, n); type S = S(g, h); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn ap(f, k) { f(k) } fn go(n) { let d = shared(R(mt(n), 8)); let e = shared(R(R(mt(n), 1), 2)); println(get(e).f.f(1)); println(get(d).f(2)); 0 }
mix_hda4|0|type P = P(a, b); type R = R(f, n); type S = S(g, h); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn ap(f, k) { f(k) } fn go(n) { let e = R(R(5, 1), 2); let d = copy(&e); println(d.f.f); let g = R(mt(2), 1); let h = copy(&g); println((h.f)(1)); 0 }
mix_hda5|0|type P = P(a, b); type R = R(f, n); type S = S(g, h); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn ap(f, k) { f(k) } fn go(n) { let d = R(mt(n), 8); let f = copy(&d); let e = R(R(mt(n), 1), 2); let g = copy(&e); println((g.f.f)(1)); println((f.f)(2)); 0 }
mix_hda7|40|type P = P(a, b); type R = R(f, n); type S = S(g, h); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn ap(f, k) { f(k) } fn go(n) { let e = R(R(mt(n), 1), 2); println(copy(&e).f.f(1)); 0 }
mix_hda9|16|type P = P(a, b); type R = R(f, n); type S = S(g, h); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn ap(f, k) { f(k) } fn go(n) { let d = P(mt(n), 8); println(copy(&d).a(1)); let e = P(R(mt(n), 1), 2); println(copy(&e).a.f(1)); 0 }
mix_hdb1|0|type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn go(n) { let g = mt(n); let p = P(g, 1); let q = copy(&p); let r = P(R(g, 2), "x"); let s = copy(&r); println((q.a)(1)); println((s.a.f)(1)); println((p.a)(1)); println(g(3)); 0 }
mix_hdb2|0|type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn st(n) { str_concat("s", if n > 0 { "a" } else { "b" }) } fn go(n) { let p = P(mt(n), 1); let q = copy(&p); let r = P(R(mt(2), 2), 1); let s = copy(&r); let t = P(st(n), 1); let u = copy(&t); println(u.a); println((q.a)(1)); println((s.a.f)(1)); 0 }
mix_hdb3|16|type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn go(n) { let p = P(|k| k + n, 1); let q = copy(&p); let r = P(R(mt(2), 2), 1); let s = copy(&r); println((s.a.f)(1)); 0 }
mix_hea2|0|type P = P(a, b); type R = R(f, n); type L = L(x, y); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn go(n) { let p = P(mk(n), mk(n + 1)); let g = copy(&P(R(mk(n), 7), p.a)).a.f; println((p.a)(2)); 0 }
mix_hea5|16|type P = P(a, b); type R = R(f, n); type L = L(x, y); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn go(n) { let p = P(mk(n), 1); let q = L(3, p.a); println((p.a)(2)); let z = P(R(mk(n), 7), 1); println((z.a.f)(2)); println((q.y)(2)); 0 }
mix_hea6|0|type P = P(a, b); type R = R(f, n); type L = L(x, y); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn go(n) { let p = P(mk(n), 1); let h = p.a; println(h(2)); let z = P(R(mk(n), 7), 1); println((z.a.f)(2)); println((p.a)(2)); 0 }
mix_heb1|0|type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mo(n) { let x = File(n); R(|k| { let r = k + x.k; drop(x); r }, 1) } fn go(n) { let g = mo(n).f; println(g(1)); 0 }
mix_heb4|16|type P = P(a, b); type R = R(f, n); fn mk(n) { |k| k + n } fn go(n) { let p = P(R(mk(n), 1), 1); let h = p.a; println((h.f)(2)); println((p.a.f)(2)); let z = P(mk(n), 1); let y = z.a; println(y(1)); println((z.a)(2)); let w = z; println((w.a)(3)); 0 }
mix_hga7|16|type P = P(a, b); type R = R(f, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn go(n) { let p = P(P(R(mk(n), 2), 1).a.f, { let b = copy(&P(R(mm(7), 5), mm(3))).a.f; println(b(1)); b }); 0 }
mix_hha1|0|type P = P(a, b); type R = R(f, n); fn mk(n) { |k| k + n } fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g } fn wr(f, n) { R(f, n) } fn go(n) { let r4 = R(mk(n), 1); let r5 = wr(mk(n + 1), 6); r4.f = P(copy(&P(R(r5.f, 6), r4.f)).a.f, mk(n + 3)).a; println((r5.f)(2)); 0 }
mix_hha5|0|type P = P(a, b); type R = R(f, n); fn mk(n) { |k| k + n } fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g } fn wr(f, n) { R(f, n) } fn go(n) { let r5 = R(mk(n + 1), 6); let r4 = R(mk(n), 1); let g = P(mk(n), r4.f).a; println((r5.f)(2)); let z = copy(&P(R(r5.f, 6), r4.f)).a.f; 0 }
mix_hia1|0|type P = P(a, b); type R = R(f, n); fn mk(n) { |k| k + n } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, n) { f(n) } fn go(n) { let g = pk(mk(n), copy(&P(R(mk(4), 4), mk(3))).a.f, n - 1); 0 }
OWN
# FV-91: a closure that owns what it keeps is moved out of its record, and one that borrows isn't stored.
while IFS='|' read -r name want prog; do expect_error "s24_part_clo_${name}_bad" "$(printf '#lang own\n%s\nfn main() { go(1); 0 }\n' "$prog" | tr '@' '|')" "$want"; done <<'OWN'
s8|needs an owned value, not a borrow|type List = Nil @ Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { @k@ k + n } fn own(a) { @k@ { let r = k + a.k; drop(a); r } } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn rv(r) { match r { R(f, n) => R(f, n + 1) } } fn ap(f, k) { f(k) } fn bb(h, s) { R(h, s) } fn go(n) { let x = File(n); let h = @k@ x.k + k; let q = bb(h, 1); println((q.f)(1)); 0 }
s9|'r.f' is moved out and never put back|type List = Nil @ Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { @k@ k + n } fn own(a) { @k@ { let r = k + a.k; drop(a); r } } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn rv(r) { match r { R(f, n) => R(f, n + 1) } } fn ap(f, k) { f(k) } fn bb(r) { r.f } fn go(n) { let r = R(own(File(n)), 1); let g = bb(&r); println(g(1)); 0 }
k5|a closure that borrows 'r' can't be returned|type List = Nil @ Cons(head, tail); type R = R(f, n); type D = D(f, k); drop D(f, k) { println(100 + k) } type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { @k@ k + n } fn gf(r) { r.f } fn hh(r) { @k@ { let g = r.f; println(g(k)); g } } fn go(n) { let r = R(mk(n), n); let h = hh(r); let q = h(2); println(q(3)); 0 }
OWN
# FV-90: a closure that owns what it keeps isn't copied, by `copy` or `get`.
while IFS='|' read -r name want prog; do expect_error "s24_copy_clo_${name}_bad" "$(printf '#lang own\n%s\n' "$prog" | tr '@' '|')" "$want"; done <<'OWN'
clo|'g' can't be copied: it is, or holds, a closure that owns what it keeps|type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let x = File(n); let g = @k@ { drop(x); k }; let h = copy(&g); println(h(3)); println(g(4)); 0 } fn main() { go(0); go(1); 0 }
rec|'r' can't be copied: it is, or holds, a closure that owns what it keeps|type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let x = File(n); let r = R(@k@ { drop(x); k }, 1); let q = copy(&r); println(match q { R(f, m) => f(3) }); 0 } fn main() { go(0); go(1); 0 }
list|'g' can't be copied: it is, or holds, a closure that owns what it keeps|type List = Nil @ Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn eat(l) { drop(l); 0 } fn go(n) { let l = Cons(n, Nil); let g = @k@ { drop(l); k }; let h = copy(&g); println(h(3)); println(g(4)); 0 } fn main() { go(0); go(1); 0 }
get|what a cell or a mutex holds can't be copied: it is, or holds, a closure that owns what it keeps|type List = Nil @ Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn go(n) { let x = File(n); let c = shared(@k@ { drop(x); k }); println((get(c))(3)); 0 } fn main() { go(0); go(1); 0 }
set|what a cell or a mutex holds can't be copied: it is, or holds, a closure that owns what it keeps|type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let x = File(n); let c = shared(@k@ k); set(c, @k@ { drop(x); k }); println(get(c)(2)); 0 } fn main() { go(0); go(1); 0 }
fn|'v' can't be copied: it is, or holds, a closure that owns what it keeps|type List = Nil @ Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn eat(l) { drop(l); 0 } fn cp(v) { copy(v) } fn go(n) { println(cp(n)); let x = File(n); let g = @k@ { drop(x); k }; let h = cp(&g); println(h(3)); 0 } fn main() { go(0); go(1); 0 }
OWN
# FV-89: a call can't use up a closure a record still has.
while IFS='|' read -r name want prog; do expect_error "s24_field_once_${name}_bad" "$(printf '#lang own\n%s\n' "$prog" | tr '@' '|')" "$want"; done <<'OWN'
fld|in 'r.f', and the record still has it|type List = Nil @ Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let x = File(n); let r = R(@k@ { drop(x); k }, 1); println((r.f)(3)); 0 } fn main() { go(0); go(1); 0 }
blk|in 'r.f', and|type List = Nil @ Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let x = File(n); let r = R(@k@ { drop(x); k }, 1); println(({ r.f })(3)); 0 } fn main() { go(0); go(1); 0 }
if|in 'r.f', and|type List = Nil @ Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let x = File(n); let r = R(@k@ { drop(x); k }, 1); println((if n > 0 { r.f } else { @k@ k })(3)); 0 } fn main() { go(0); go(1); 0 }
param|in 'r.f', and|type List = Nil @ Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn ap(r) { (r.f)(3) } fn go(n) { let x = File(n); println(ap(R(@k@ { drop(x); k }, 1))); 0 } fn main() { go(0); go(1); 0 }
deep|in 'w.r.f', and|type List = Nil @ Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let x = File(n); let w = W(R(@k@ { drop(x); k }, 1), 2); println((w.r.f)(3)); 0 } fn main() { go(0); go(1); 0 }
temp|and the record still has it|type List = Nil @ Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn mr(n) { let x = File(n); R(@k@ { drop(x); k }, 1) } fn go(n) { println((mr(n).f)(3)); 0 } fn main() { go(0); go(1); 0 }
held|in 'r.f', and|type List = Nil @ Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let x = File(n); let r = R(@k@ { drop(x); k }, 1); let g = @k@ (r.f)(k); println(g(3)); 0 } fn main() { go(0); go(1); 0 }
some|in 'r.f', and|type List = Nil @ Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn mk(n) { if n > 0 { @k@ k + n } else { let x = File(n); @k@ { drop(x); k } } } fn go(n) { let r = R(mk(n), 1); println((r.f)(3)); println((r.f)(4)); 0 } fn main() { go(0); go(1); 0 }
OWN
# A closure nothing calls, stored in a field that is read: null is stored (ifa/issues/181).
# `early_*`: a closure that borrows, given out of the block it is made in, was freed there (FV-88).
# `once_*`: calls of a closure that uses up what it holds, allowed (FV-89).
# `copy_*`: copies that are allowed (FV-90); of a value with a `drop`, each is dropped.
# `pick_*`: a new closure or a named one, each with a count (C5).
# `list_*`: closures beside numbers, given by a copy of a function, or from a local on one path (C7).
# `ring_*`: copies of a function that call each other, and ends nothing gets to (C9).
# `cell_*`: a closure read from a cell and given to a call (C10).
# `made_*`: a closure read out of a record made where it is read, which is dropped at once (FV-92).
# `mix_*`: a field that holds a closure in one value and a record in another (FV-93).
# `given_*`: a function that gives one of the closures it is given (C6).
# `part_*`: a closure read out of a record that is only lent, whose `drop` still runs (FV-91).
_own24_unused() {
  local f="$STG/own24_unused_$1" got wrong
  printf '#lang own\n%s\nfn main() { go(0); go(1); println(0); 0 }\n' "$3" > "$f.own"
  got="$("$LANGWB" build "$f.own" -o "$f" 2>&1 >/dev/null | grep fail || true)$(LANGWB_FREE_SCRIBBLE=1 LANGWB_ALLOC_STATS=1 "$f" 2>&1 | grep -v '^alloc [a-eg-z]' | tr '\n' ' ')" || true
  wrong="$(_own24_wrong "$f.own" "$2")" || true
  if [[ -z "$wrong" && "$got" == "$2" && "$got" != *freed_twice* ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s24_unused_$1]: expected '$2', got '$got'; $wrong" >&2; FAIL=$((FAIL + 1)); fi
}
while IFS='|' read -r name want prog; do run_test_async _own24_unused "$name" "$want" "$prog"; done <<'OWN'
g1|0 0 |type File = File(k); type R = R(f, n); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn wr(f, n) { R(f, n) } fn chg(r, d) { r.f = mk(d); 0 } fn go(n) { let r1 = R(if n > 0 { |k| k * 6 + n } else { on(|k| k + n) }, 2); let r2 = wr(r1.f, 9); chg(&mut r2, 8); 0 }
j1|2 7 0 0 |type File = File(k); type R = R(f, n); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn wr(f, n) { R(f, n) } fn chg(r, d) { r.f = mk(d); 0 } fn go(n) { let r1 = R(if n > 0 { |k| k * 6 + n } else { on(|k| k + n) }, 2); let r2 = wr(r1.f, 9); chg(&mut r2, 8); println((r1.f)(1)); 0 }
j4|0 0 |type File = File(k); type R = R(f, n); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn wr(f, n) { R(f, n) } fn chg(r, d) { r.f = mk(d); 0 } fn go(n) { let r1 = R(|k| k * 6 + n, 2); let r2 = wr(r1.f, 9); chg(&mut r2, 8); 0 }
z1|2 2 0 0 |type File = File(k); type R = R(f, n); fn mk(n) { |k| k + n } fn un(n) { |k| k - n } fn on(f) { |k| f(k) + 1 } fn wr(f, n) { R(f, n) } fn chg(r, d) { r.f = un(d); 0 } fn go(n) { let r1 = R(if n > 0 { mk(n) } else { on(mk(n)) }, 2); println((r1.f)(1)); chg(&mut r1, 8); 0 }
z2|2 2 0 0 |type File = File(k); type R = R(f, n); fn mk(n) { |k| k + n } fn un(n) { |k| k - n } fn on(f) { |k| f(k) + 1 } fn wr(f, n) { R(f, n) } fn chg(r, d) { r.f = un(d); 0 } fn go(n) { let r1 = R(if n > 0 { mk(n) } else { on(mk(n)) }, 2); println((r1.f)(1)); chg(&mut r1, 8); let r2 = copy(&r1); 0 }
z5|2 2 0 0 |type File = File(k); type R = R(f, n); fn mk(n) { |k| k + n } fn un(n) { |k| k - n } fn on(f) { |k| f(k) + 1 } fn wr(f, n) { R(f, n) } fn chg(r, d) { r.f = un(d); 0 } fn go(n) { let r1 = R(un(n), 2); let r2 = R(if n > 0 { mk(n) } else { on(mk(n)) }, 2); println((r2.f)(1)); r2.f = r1.f; let r3 = copy(&r2); 0 }
early_c1|1 2 100 1 3 101 0 0 |type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn ap(f, k) { f(k) } fn ap2(f, k) { let z = |j| j + k; let y = z(1); if k > 50 { ap2(f, k - 1) } else { f(k) + y } } fn aq(f, k) { if k > 90 { aq(f, k - 1) } else { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } } fn go(n) { let l = Cons(File(n), Nil); println(aq({ let g = if n > 1 { |k| len(l) + k } else { |k| len(l) * k }; println(g(1)); g }, n)); 0 }
early_c2|1 2 100 1 3 101 0 0 |type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn ap(f, k) { f(k) } fn ap2(f, k) { let z = |j| j + k; let y = z(1); if k > 50 { ap2(f, k - 1) } else { f(k) + y } } fn aq(f, k) { if k > 90 { aq(f, k - 1) } else { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } } fn go(n) { let l = Cons(File(n), Nil); let h = |k| len(l) + 1; { let g = |k| len(l) * k; h = g; println(g(1)); }; println(aq(h, n)); 0 }
early_c3|2 2 100 3 2 101 0 0 |type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn ap(f, k) { f(k) } fn ap2(f, k) { let z = |j| j + k; let y = z(1); if k > 50 { ap2(f, k - 1) } else { f(k) + y } } fn aq(f, k) { if k > 90 { aq(f, k - 1) } else { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } } fn go(n) { let l = Cons(File(n), Nil); let h = { let g = if n > 1 { |k| len(l) + k } else { |k| len(l) * k }; { let q = g; q } }; println(aq(h, n)); println(h(2)); 0 }
early_c4|3 100 4 101 0 0 |type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn ap(f, k) { f(k) } fn ap2(f, k) { let z = |j| j + k; let y = z(1); if k > 50 { ap2(f, k - 1) } else { f(k) + y } } fn aq(f, k) { if k > 90 { aq(f, k - 1) } else { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } } fn go(n) { let l = Cons(File(n), Nil); println(aq({ let g = if n > 0 { |k| len(l) + k } else { |k| len(l) * k }; if n > 1 { g } else { |k| k + len(l) } }, n)); 0 }
once_a2|100 3 101 3 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let x = File(n); let r = R(|k| { drop(x); k }, 1); println(match r { R(f, m) => f(3) }); 0 }
once_a4|100 3 101 3 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let x = File(n); let l = Cons(|k| { drop(x); k }, Nil); println(match l { Nil => 0, Cons(h, t) => h(3) }); 0 }
once_b3|100 3 101 3 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn mk(n) { let x = File(n); |k| { drop(x); k } } fn go(n) { println(mk(n)(3)); 0 }
once_e4|4 100 1 4 101 1 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn mk(n) { let x = File(n); |k| { drop(x); k } } fn go(n) { let r = R(mk(n), 1); let q = R(|k| k, 2); println((q.f)(4)); println(match r { R(f, m) => f(m) }); 0 }
once_f2|103 3 104 4 103 4 104 5 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(r, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let r = R(|k| { let y = File(k); drop(y); k + n }, 1); println((r.f)(3)); println((r.f)(4)); 0 }
copy_a3|0 100 100 1 101 101 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn go(n) { let f = File(n); let g = copy(&f); println(g.k); 0 }
copy_c2|100 101 0 0 |type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let x = File(n); let g = |k| { drop(x); k }; let h = copy(&g); 0 }
copy_c6|3 4 4 5 0 0 |type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn go(n) { let g = |k| k + n; let h = copy(&g); println(h(3)); println(g(4)); 0 }
copy_d3|3 4 100 4 5 101 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn eat(l) { drop(l); 0 } fn go(n) { let x = File(n); let g = |k| x.k + k; let h = copy(&g); println(h(3)); println(g(4)); 0 }
copy_d4|1 2 1 3 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn eat(l) { drop(l); 0 } fn go(n) { let l = Cons(|k| k + n, Nil); let m = copy(&l); println(len(&m)); println(match &m { Nil => 0, Cons(h, t) => h(2) }); 0 }
copy_d6|1 100 1 101 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn eat(l) { drop(l); 0 } fn go(n) { let x = File(n); let m = mutex(R(|k| { drop(x); k }, 1)); lock m as r { println(r.n); 0 }; 0 }
pick_a1|4 10 10 10 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let g = mk(n); let h = if n > 0 { mk(6) } else { g }; g = mk(9); println(aq(h, 2)); println(g(1)); 0 }
pick_a2|4 1 5 2 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let g = mk(n); let h = if n > 0 { mk(6) } else { g }; h = g; println(aq(h, 2)); println(g(1)); 0 }
pick_a4|5 3 4 5 4 5 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let a = mk(n); let b = mk(n + 1); let h = pk(a, b, n); println(aq(h, 2)); println(aq(a, 1)); println(aq(b, 1)); 0 }
pick_b1|5 8 3 7 4 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let g = mk(n); let h = if n > 0 { if n > 1 { g } else { mk(3) } } else { let q = mk(4); println(q(1)); q }; println(aq(h, 2)); println(aq(g, 1)); 0 }
pick_b3|4 3 5 4 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn go(n) { let g = mk(n); let r = R(if n > 0 { g } else { mk(2) }, 1); let h = if n > 1 { r.f } else { g }; r.f = mk(7); println(aq(h, 2)); println(aq(g, 1)); 0 }
pick_b6|6 3 5 4 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type File = File(k); drop File(k) { println(100 + k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn mk(n) { |k| k + n } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, k) { f(k) } fn aq(f, k) { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } fn may(n) { if n < 0 { fail } n } fn f(c, g) { let h = if c > 0 { g } else { mk(2) }; h } fn go(n) { let g = mk(n); let h = f(n, g); println(aq(h, 2)); println(aq(g, 1)); 0 }
part_j1|2 104 3 104 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type D = D(f, k); drop D(f, k) { println(100 + k) } type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn gf(r) { r.f } fn go(n) { let r = D(mk(n), 4); let g = gf(r); println(g(2)); 0 }
part_j2|2 104 3 104 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type D = D(f, k); drop D(f, k) { println(100 + k) } type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn gf(r) { r.f } fn go(n) { let r = D(mk(n), 4); let g = gf(&r); println(g(2)); 0 }
part_j4|2 203 3 203 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type D = D(f, k); drop D(f, k) { println(100 + k) } type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn gf(r) { r.f } fn go(n) { let r = R(mk(n), File(3)); let g = gf(r); println(g(2)); 0 }
part_j5|2 203 3 203 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type D = D(f, k); drop D(f, k) { println(100 + k) } type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn gf(r) { r.f } fn go(n) { let r = R(mk(n), File(3)); let g = gf(&r); println(g(2)); 0 }
part_k7|1 6 1 2 6 2 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type D = D(f, k); drop D(f, k) { println(100 + k) } type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn gf(r) { r.f } fn go(n) { let r = R(mk(n), n); let c = shared(gf(&r)); let s = gf(&r); r.f = mk(5); println(s(1)); println(gf(&r)(1)); println(get(c)(1)); 0 }
given_a3|10 1 4 10 2 4 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn go(n) { let g = mk(n); let e = mk(3); let h = pk(g, e, n - 1); println(h(7)); println(g(1)); println(e(1)); 0 }
given_c9|201 200 7 201 201 8 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } type File = File(k); drop File(k) { println(200 + k) } fn ow(a) { |k| { let r = k + a.k; drop(a); r } } fn go(n) { let h = pk(ow(File(1)), ow(File(n)), n - 1); println(h(7)); 0 }
given_c5|7 1 8 2 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn s2(f, r) { r.f = f; f } fn go(n) { let r = R(mk(2), 1); let h = s2(mk(n), &mut r); println(h(7)); println((r.f)(1)); 0 }
given_c4|2 8 1 1 1 2 8 2 2 2 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn id(f) { f } fn pk(f, g, c) { if c > 0 { f } else { g } } fn aq(f, k) { f(k) } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn wr(f, n) { R(f, n) } fn kk(f) { println(f(1)); f } fn go(n) { let h = kk(mk(1)); println(h(7)); let g = mk(n); let k = kk(g); println(k(1)); println(g(1)); 0 }
given_e4|201 0 3 200 201 1 2 201 0 0 |type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mk(n) { |k| k + n } fn pk(f, g, c) { if c > 0 { f } else { g } } fn sn(f, g) { g } fn st(n) { str_concat("s", int_to_str(n)) } fn go(n) { let r = pk(File(1), File(n), n - 1); println(r.k); let h = pk(mk(1), mk(2), n); println(h(1)); 0 }
list_c2|1 7 2 7 0 0 |type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } type R = R(f, n); fn go(n) { let q = R(7, 1); let r = R(mk(n), 1); let g = r.f; drop(r); println(g(1)); println(q.f); 0 }
list_c9|1 1 0 200 2 1 1 201 0 0 |type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } type File = File(k); drop File(k) { println(200 + k) } type R = R(f, n); fn go(n) { let r = R(1, 1); let l = R(mk(n), 1); let q = R(File(n), 1); println((l.f)(1)); println(r.f); println(q.f.k); 0 }
list_f9|200 207 8 201 207 8 0 0 |type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } type File = File(k); drop File(k) { println(200 + k) } fn ow(a) { |k| { let r = k + a.k; drop(a); r } } fn f(c, n) { let g = ow(File(n)); if c > 1 { g } else { ow(File(7)) } } fn go(n) { let h = f(n, n); println(h(1)); 0 }
list_g1|2 1 2 2 0 0 |type List = Nil | Cons(head, tail); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } type R = R(f, n); fn f(c, r) { let g = mk(c); if c > 1 { r.f = g; g } else { mk(1) } } fn go(n) { let r = R(mk(n), 1); let h = f(n, &mut r); println(h(1)); println((r.f)(1)); 0 }
ring_i2|2 2 2 3 3 2 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn ev(f, c) { if c > 0 { od(f, c - 1) } else { mk(c) } } fn od(f, c) { if c > 0 { ev(f, c - 1) } else { f } } fn go(n) { let g = mk(n); let h = ev(g, 3); println(h(2)); println(g(2)); let k = od(g, 1); println(k(2)); 0 }
ring_i4|2 2 3 3 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn ev(r, c) { if c > 0 { od(r, c - 1) } else { mk(c) } } fn od(r, c) { if c > 0 { ev(r, c - 1) } else { r.f } } fn go(n) { let r = R(mk(n), 1); let h = ev(&r, 3); println(h(2)); println((r.f)(2)); 0 }
ring_j2|5 1 3 2 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn pk(r, c) { let g = r.f; if c > 0 { r.f = mk(c); g } else { mk(3) } } fn go(n) { let r = R(mk(n), 1); let h = pk(&mut r, n); println(h(2)); println((r.f)(1)); 0 }
ring_j4|1 2 2 10 3 3 5 10 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { |k| k + n } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn nx(l, i, d) { match l { Nil => d, Cons(h, t) => if i > 0 { nx(t, i - 1, h) } else { h } } } fn go(n) { let l = Cons(mk(n), Cons(|k| k * 2 + n, Nil)); let d = mk(9); println(nx(&l, n, d)(1)); println(nx(&l, 5, d)(1)); println(all(&l, 1)); println(d(1)); 0 }
cell_ec2|3 5 4 6 0 0 |fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn go(n) { let c = shared(mk(n)); println(ap(get(c), 3)); set(c, mk(n + 2)); println(ap(get(c), 3)); 0 }
cell_fa4|1 51 2 51 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn st(f, c) { set(c, mk(50)); f(1) } fn go(n) { let c = shared(mk(n)); println(st(get(c), c)); println(get(c)(1)); 0 }
cell_fa9|1 3 5 4 2 4 6 5 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn go(n) { let c = shared(mk(n)); let i = 0; while i < 3 { i = i + 1; println(ap(get(c), i)); set(c, on(get(c))); } println(get(c)(1)); 0 }
cell_fb5|1 1 2 2 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type W = W(c, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn id(f) { f } fn on(f) { |k| f(k) + 1 } fn tw(f, g) { f(1) + g(2) } fn wr(f, c) { set(c, f); 0 } fn go(n) { let c = shared(mk(n)); let d = shared(mk(7)); wr(get(c), d); wr(get(d), d); println(get(d)(1)); println(get(c)(1)); 0 }
made_ha2|3 4 0 0 |type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { println(mr(n).f(3)); 0 }
made_ha3|3 4 0 0 |type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { let h = mr(n).f; println(h(3)); 0 }
made_ha4|3 4 0 0 |type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { println(ap(R(mk(n), 1).f, 3)); 0 }
made_ha6|100 3 101 4 0 0 |type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { println(ap(Q(mk(n), File(n)).f, 3)); 0 }
made_ha7|3 4 0 0 |type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { let r = B(mr(n).f, 2); println((r.r)(3)); 0 }
made_ha9|3 4 0 0 |type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { println(ap(copy(&mr(n).f), 3)); 0 }
made_hb1|3 4 0 0 |type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { println(ap(&mr(n).f, 3)); 0 }
made_hb4|3 3 4 4 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { let r = mr(7); println(ap((if n > 1 { copy(&r) } else { mr(n) }).f, 3)); println((if n > 1 { copy(&r) } else { mr(n) }).f(3)); 0 }
made_hb6|3 2 4 3 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { println(B(mr(n), 1).r.f(3)); let h = B(mr(n), 1).r.f; println(h(2)); 0 }
made_hb7|100 3 100 2 101 4 101 3 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { println(Q(mk(n), File(n)).f(3)); let h = Q(mk(n), File(n)).f; println(h(2)); 0 }
made_hb8|0 0 0 4 3 4 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn mq(n) { R(if n > 0 { mk(n) } else { mm(n) }, 1) } fn go(n) { println(ap(mq(n).f, 3)); let h = mq(n).f; println(h(2)); println(mq(n).f(3)); 0 }
made_hb9|3 3 3 4 4 4 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { let c = shared(mr(n)); println(get(c).f(3)); println(ap(get(c).f, 3)); let h = get(c).f; set(c, mr(9)); println(h(3)); 0 }
made_hc1|3 1 1 2 4 2 2 3 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn gf(n) { mr(n).f } fn go(n) { let h = gf(n); println(h(3)); println(gf(n)(1)); let r = R(gf(n), 2); println(r.f(1)); r.f = mr(n + 1).f; println(r.f(1)); 0 }
made_hc2|1 1 2 2 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn go(n) { let l = Cons(mr(n).f, Cons(mr(n + 1).f, Nil)); println(match l { Nil => 0, Cons(h, t) => h(1) }); let c = shared(mr(n).f); println(get(c)(1)); 0 }
made_hc3|3 6 3 4 7 4 0 0 |type List = Nil | Cons(head, tail); type R = R(f, n); type B = B(r, n); type File = File(k); drop File(k) { println(100 + k) } type Q = Q(f, x); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn ap(f, n) { f(n) } fn mr(n) { R(mk(n), 1) } fn id(f) { f } fn mb(n) { let t = n; R(|k| { t = t + k; t }, 1) } fn go(n) { let h = mb(n).f; println(h(3)); println(h(3)); println(mb(n).f(3)); 0 }
mix_haa1|6 6 0 0 |type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn ap(f, n) { f(n) } fn go(n) { let a = P(|k| k * 3 + n, 2).a; println(P(R(mt(4), 3), 1).a.f(2)); 0 }
mix_haa2|3 6 4 6 0 0 |type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn ap(f, n) { f(n) } fn go(n) { let a = P(|k| k * 3 + n, 2); println((a.a)(1)); let b = P(R(mt(4), 3), 1); println((b.a.f)(2)); 0 }
mix_haa3|1 6 2 6 0 0 |type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn ap(f, n) { f(n) } fn go(n) { let c = shared(mt(n)); let d = shared(R(mt(4), 8)); println(get(c)(1)); println(get(d).f(2)); 0 }
mix_haa5|1 1 2 2 0 0 |type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn ap(f, n) { f(n) } fn go(n) { let r = R(mt(n), 2); let a = P(|k| k * 3 + n, r.f).b; println(a(1)); let b = P(mr(r.f, 3), 1).a.f; println(b(1)); 0 }
mix_gia4|1 1 3 2 2 4 0 0 |type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 }  fn mr(f, n) { R(f, n) } fn go(n) { let r = R(mt(n), 2); let a = P(|k| k * 3 + n, r.f).b; println(a(1)); let g = replace(r.f, on(P(mr(r.f, 3), 1).a.f)); println(g(1)); println(r.f(2)); 0 }
mix_gia7|7 7 0 0 |type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 }  fn mr(f, n) { R(f, n) } fn go(n) { let r = R(mt(n), 2); let a = P(|k| k * 3 + n, 2).a; r.f = on(P(R(mt(4), 3), 1).a.f); println(r.f(2)); 0 }
mix_gib5|6 6 0 0 |type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 }  fn mr(f, n) { R(f, n) } fn go(n) { let a = P(|k| k * 3 + n, 2).a; let g = P(R(mt(4), 3), 1).a.f; println(g(2)); 0 }
mix_hba1|1 1 2 2 0 0 |type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn go(n) { let p = P(|k| k * 3 + n, mt(n)); println((p.b)(1)); let q = P(R(mt(n), 3), 1); println((q.a.f)(1)); 0 }
mix_hca1|1 1 200 2 2 201 0 0 |type List = Nil | Cons(head, tail); type P = P(a, b); type R = R(f, n); type S = S(g, h); type File = File(k); drop File(k) { println(200 + k) } fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn id(f) { f } fn ap(f, k) { f(k) } fn go(n) { let p = P(|k| k * 3 + n, mt(n)); println((p.b)(1)); let q = P(R(mt(n), 3), S(mt(1), File(n))); println((q.a.f)(1)); 0 }
mix_hca4|3 6 4 6 0 0 |type List = Nil | Cons(head, tail); type P = P(a, b); type R = R(f, n); type S = S(g, h); type File = File(k); drop File(k) { println(200 + k) } fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn id(f) { f } fn ap(f, k) { f(k) } fn go(n) { let l = Cons(|k| k + n, Nil); let m = Cons(R(mt(n), 1), Cons(R(mt(2), 1), Nil)); println(match m { Nil => 0, Cons(h, t) => (h.f)(3) }); let o = Cons(mt(3), Nil); println(match o { Nil => 0, Cons(h, t) => h(3) }); 0 }
mix_hca6|2 1 3 5 3 2 4 6 0 0 |type List = Nil | Cons(head, tail); type P = P(a, b); type R = R(f, n); type S = S(g, h); type File = File(k); drop File(k) { println(200 + k) } fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn id(f) { f } fn ap(f, k) { f(k) } fn go(n) { let c = shared(mt(n)); let d = shared(R(get(c), 8)); println(ap(get(d).f, 2)); let e = shared(R(R(get(c), 1), 2)); println(get(e).f.f(1)); set(d, R(on(get(c)), 2)); println(get(d).f(2)); println(get(c)(5)); 0 }
mix_hda1|1 2 2 3 0 0 |type P = P(a, b); type R = R(f, n); type S = S(g, h); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn ap(f, k) { f(k) } fn go(n) { let d = shared(R(mt(n), 8)); let e = shared(R(R(mt(n), 1), 2)); println(get(e).f.f(1)); println(get(d).f(2)); 0 }
mix_hda4|5 3 5 3 0 0 |type P = P(a, b); type R = R(f, n); type S = S(g, h); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn ap(f, k) { f(k) } fn go(n) { let e = R(R(5, 1), 2); let d = copy(&e); println(d.f.f); let g = R(mt(2), 1); let h = copy(&g); println((h.f)(1)); 0 }
mix_hda5|1 2 2 3 0 0 |type P = P(a, b); type R = R(f, n); type S = S(g, h); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn ap(f, k) { f(k) } fn go(n) { let d = R(mt(n), 8); let f = copy(&d); let e = R(R(mt(n), 1), 2); let g = copy(&e); println((g.f.f)(1)); println((f.f)(2)); 0 }
mix_hda7|1 2 0 0 |type P = P(a, b); type R = R(f, n); type S = S(g, h); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn ap(f, k) { f(k) } fn go(n) { let e = R(R(mt(n), 1), 2); println(copy(&e).f.f(1)); 0 }
mix_hda9|1 1 2 2 0 0 |type P = P(a, b); type R = R(f, n); type S = S(g, h); fn mt(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn ap(f, k) { f(k) } fn go(n) { let d = P(mt(n), 8); println(copy(&d).a(1)); let e = P(R(mt(n), 1), 2); println(copy(&e).a.f(1)); 0 }
mix_hdb1|1 1 1 3 2 2 2 4 0 0 |type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn go(n) { let g = mt(n); let p = P(g, 1); let q = copy(&p); let r = P(R(g, 2), "x"); let s = copy(&r); println((q.a)(1)); println((s.a.f)(1)); println((p.a)(1)); println(g(3)); 0 }
mix_hdb2|sb 1 3 sa 2 3 0 0 |type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn st(n) { str_concat("s", if n > 0 { "a" } else { "b" }) } fn go(n) { let p = P(mt(n), 1); let q = copy(&p); let r = P(R(mt(2), 2), 1); let s = copy(&r); let t = P(st(n), 1); let u = copy(&t); println(u.a); println((q.a)(1)); println((s.a.f)(1)); 0 }
mix_hdb3|3 3 0 0 |type P = P(a, b); type R = R(f, n); fn mt(n) { |k| k + n } fn go(n) { let p = P(|k| k + n, 1); let q = copy(&p); let r = P(R(mt(2), 2), 1); let s = copy(&r); println((s.a.f)(1)); 0 }
mix_hea2|2 3 0 0 |type P = P(a, b); type R = R(f, n); type L = L(x, y); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn go(n) { let p = P(mk(n), mk(n + 1)); let g = copy(&P(R(mk(n), 7), p.a)).a.f; println((p.a)(2)); 0 }
mix_hea5|2 2 2 3 3 3 0 0 |type P = P(a, b); type R = R(f, n); type L = L(x, y); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn go(n) { let p = P(mk(n), 1); let q = L(3, p.a); println((p.a)(2)); let z = P(R(mk(n), 7), 1); println((z.a.f)(2)); println((q.y)(2)); 0 }
mix_hea6|2 2 2 3 3 3 0 0 |type P = P(a, b); type R = R(f, n); type L = L(x, y); fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn mr(f, n) { R(f, n) } fn go(n) { let p = P(mk(n), 1); let h = p.a; println(h(2)); let z = P(R(mk(n), 7), 1); println((z.a.f)(2)); println((p.a)(2)); 0 }
mix_heb1|200 1 201 2 0 0 |type R = R(f, n); type File = File(k); drop File(k) { println(200 + k) } fn mo(n) { let x = File(n); R(|k| { let r = k + x.k; drop(x); r }, 1) } fn go(n) { let g = mo(n).f; println(g(1)); 0 }
mix_heb4|2 2 1 2 3 3 3 2 3 4 0 0 |type P = P(a, b); type R = R(f, n); fn mk(n) { |k| k + n } fn go(n) { let p = P(R(mk(n), 1), 1); let h = p.a; println((h.f)(2)); println((p.a.f)(2)); let z = P(mk(n), 1); let y = z.a; println(y(1)); println((z.a)(2)); let w = z; println((w.a)(3)); 0 }
mix_hga7|7 7 0 0 |type P = P(a, b); type R = R(f, n); fn mk(n) { |k| k + n } fn mm(n) { |k| k * n } fn go(n) { let p = P(P(R(mk(n), 2), 1).a.f, { let b = copy(&P(R(mm(7), 5), mm(3))).a.f; println(b(1)); b }); 0 }
mix_hha1|3 4 0 0 |type P = P(a, b); type R = R(f, n); fn mk(n) { |k| k + n } fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g } fn wr(f, n) { R(f, n) } fn go(n) { let r4 = R(mk(n), 1); let r5 = wr(mk(n + 1), 6); r4.f = P(copy(&P(R(r5.f, 6), r4.f)).a.f, mk(n + 3)).a; println((r5.f)(2)); 0 }
mix_hha5|3 4 0 0 |type P = P(a, b); type R = R(f, n); fn mk(n) { |k| k + n } fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g } fn wr(f, n) { R(f, n) } fn go(n) { let r5 = R(mk(n + 1), 6); let r4 = R(mk(n), 1); let g = P(mk(n), r4.f).a; println((r5.f)(2)); let z = copy(&P(R(r5.f, 6), r4.f)).a.f; 0 }
mix_hia1|0 0 |type P = P(a, b); type R = R(f, n); fn mk(n) { |k| k + n } fn pk(f, g, c) { if c > 0 { f } else { g } } fn ap(f, n) { f(n) } fn go(n) { let g = pk(mk(n), copy(&P(R(mk(4), 4), mk(3))).a.f, n - 1); 0 }
OWN
# FV-94: a type test is a use of a closure nothing calls, with the frees or without. And
# (`wrapped_*`, FV-95) a closure wrapped in one of the same function, over and over; and
# (`inline_*`, FV-96) a call, inlined, of a closure in a field that holds a record elsewhere.
_own24_nofree() {
  local f="$STG/own24_$1" free got wrong
  printf '#lang own\n%s\n' "$3" | tr '@' '|' > "$f.own"
  wrong="$(_own24_wrong "$f.own" "$2")" || true
  for free in 0 1; do
    got="$(OWN_FREE=$free timeout 60 "$LANGWB" "$f.own" 2>/dev/null | tr '\0\n' '? ')" || true
    if [[ -z "$wrong" && "$got" == "$2 " ]]; then PASS=$((PASS + 1)); else
      echo "FAIL [s24_$1]: OWN_FREE=$free: expected '$2', got '$got'; $wrong" >&2; FAIL=$((FAIL + 1)); fi
  done
}
while IFS='|' read -r name want prog; do run_test_async _own24_nofree "test_$name" "$want" "$prog"; done <<'OWN'
null|3 4 0|type List = Nil | Cons(head, tail); type P = P(a, b); type R = R(f, n); fn mk(n) { @k@ k + n } fn go(n) { let r4 = R(mk(n), 1); let r5 = R(mk(n + 1), 6); r4.f = P(copy(&P(R(r5.f, 6), r4.f)).a.f, mk(n + 3)).a; println((r5.f)(2)); 0 } fn main() { go(0); go(1); 0 }
merged|0 0|type List = Nil | Cons(head, tail); type P = P(a, b); type R = R(f, n); fn mk(n) { @k@ k + n } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn go(n) { let l1 = Cons(@k@ k * 1 + n, Cons(mk(n), Nil)); let l2 = Cons(copy(&P(R(P(nth(&l1, 0), @k@ k * 6 + n).a, 1), mk(n + 1))).a.f, Cons(mk(n), Nil)); 0 } fn main() { go(1); println(0); 0 }
wrapped_loop|14 0 0|type R = R(f, n); type P = P(a, b); fn mk(n) { @k@ k + n } fn on(f) { @k@ f(k) + 1 } fn wr(f, n) { R(f, n) } fn go(n) { let p3 = P(if n > 1 { 1 } else { if n > 0 { 0 } else { 3 } }, mk(n + 8)); let r5 = wr(p3.b, 5); let g6 = replace(r5.f, on(p3.b)); let r7 = R(g6, 9); let i8 = 0; while i8 < 3 { let q9 = r7.f; r7.f = on(q9); i8 = i8 + 1; } println((r7.f)(2)); 0 } fn main() { go(1); println(0); 0 }
wrapped_cell|5 0 0|type List = Nil | Cons(head, tail); type R = R(f, n); fn mk(n) { @k@ k + n } fn on(f) { @k@ f(k) + 1 } fn id(f) { f } fn ap(f, k) { f(k) } fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } } fn go(n) { let c1 = shared(@k@ k * 4 + n); println(ap(id(get(c1)), 1)); let r5 = R(on(mk(n)), 8); let g6 = replace(r5.f, on(r5.f)); let l7 = Cons(g6, Cons(r5.f, Nil)); set(c1, on(id(nth(&l7, 0)))); 0 } fn main() { go(1); println(0); 0 }
inline_mix|8 0 0|type R = R(f, n); type P = P(a, b); fn mk(n) { @k@ k + n } fn go(n) { let c2 = P(R(mk(3), 5), 1).a.f; let p4 = P(mk(n + 5), 1); println((p4.a)(2)); 0 } fn main() { go(1); println(0); 0 }
inline_both|5 8 0 0|type R = R(f, n); type P = P(a, b); fn mk(n) { @k@ k + n } fn go(n) { let p4 = P(mk(n + 5), 1); let q = P(R(mk(3), 5), 1); println((q.a.f)(2)); println((p4.a)(2)); 0 } fn main() { go(1); println(0); 0 }
versions_cm|68 2 88 8 0 0|type List = Nil @ Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { @k@ k + n } fn mm(n) { @k@ k * n } fn tw(f) { @k@ f(k) * 2 } fn cm(f, g) { @k@ f(g(k)) } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn go(n) { let l2 = Cons(P(R(tw(tw(mk(n + 4))), 0), 1).a.f, Cons(tw(tw(P(R(mk(n + 1), 2), 1).a.f)), Nil)); println(all(&l2, 0)); let p3 = P(tw(cm(mm(n + 1), mk(n))), 1); println((p3.a)(1)); 0 } fn main() { go(0); go(1); println(0); 0 }
versions_cell|14 12 16 16 0 0|type R = R(f, n); type P = P(a, b); fn mk(n) { @k@ k + n } fn mm(n) { @k@ k * n } fn tw(f) { @k@ f(k) * 2 } fn ap(f, k) { f(k) } fn go(n) { let r0 = R(mk(n + 4), 0); let p2 = P(tw(P(R(r0.f, 1), 1).a.f), 1); println((p2.a)(3)); println(ap(tw(mm(n + 3)), 2)); 0 } fn main() { go(0); go(1); println(0); 0 }
versions_list|0 12 2 16 0 0|type List = Nil @ Cons(head, tail); type R = R(f, n); type P = P(a, b); fn mk(n) { @k@ k + n } fn tw(f) { @k@ f(k) * 2 } fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } } fn go(n) { let l2 = Cons(P(R(mk(n), 0), 1).a.f, Cons(mk(n), Nil)); println(all(&l2, 0)); let p4 = P(tw(tw(mk(n))), 1); println((p4.a)(3)); 0 } fn main() { go(0); go(1); println(0); 0 }
OWN
# FV-78: two closures of one function, holding different functions, at one call. (What
# they leak is FV-46's.)
_own24_prints() {
  local f="$STG/own24_$1" got plain wrong
  printf '#lang own\n%s\n' "$3" | tr '@' '|' > "$f.own"
  "$LANGWB" build "$f.own" -o "$f" >/dev/null 2>&1 || true
  got="$(LANGWB_FREE_SCRIBBLE=1 "$f" 2>/dev/null | tr '\0\n' '? ')" || true
  plain="$("$LANGWB" "$f.own" 2>/dev/null | tr '\0\n' '? ')" || true
  wrong="$(_own24_wrong "$f.own" "$2")" || true
  if [[ -z "$wrong" && "$got" == "$2 " && "$plain" == "$2 " ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s24_$1]: expected '$2', got '$got' built, '$plain' run; $wrong" >&2; FAIL=$((FAIL + 1)); fi
}
# C1: a closure that gives back the one it holds: that one is not the call's to free.
while IFS='|' read -r name want prog; do run_test_async _own24_prints "held_$name" "$want" "$prog"; done <<'OWN'
given|6 0|fn pick(g) { g(0) } fn go(n) { let f = @k@ k + n; let r = { let h = pick(@i@ f); h(3) }; r + f(1) } fn main() { println(go(str_len("a"))); 0 }
given_if|6 0|fn pick(g) { g(0) } fn go(n) { let f = @k@ k + n; let r = 0; if n > 0 { let h = pick(@i@ f); r = h(3); } r + f(1) } fn main() { println(go(str_len("a"))); 0 }
given_name|6 0|fn w(f) { @i@ f } fn go(n) { let f = @k@ k + n; let g = w(f); let h = g(0); h(3) + f(1) } fn main() { println(go(str_len("a"))); 0 }
given_out|4 0|fn w(f) { @i@ f } fn mk(n) { let f = @k@ k + n; let g = w(f); g(0) } fn go(n) { let h = mk(n); h(3) } fn main() { println(go(str_len("a"))); 0 }
given_let|6 0|fn pick(g) { g(0) } fn go(n) { let f = @k@ k + n; let g = @i@ f; let h = pick(g); h(3) + f(1) } fn main() { println(go(str_len("a"))); 0 }
OWN
# FV-83: a closure that owns nothing, given to a function that uses up another call's.
while IFS='|' read -r name want prog; do run_test_async _own24_prints "used_up_$name" "$want" "$prog"; done <<'OWN'
given_back|6 0|fn pick(g) { g(0) } fn w(f) { @i@ f } fn go(n) { let g = w(@k@ k + n); let h = pick(g); let j = pick(g); h(3) + j(1) } fn main() { println(go(str_len("a"))); 0 }
held|8 0|fn pick(g) { g(0) } fn go(n) { let f = @k@ k + n; let g = @i@ f; let h = pick(g); let j = pick(g); h(3) + j(1) + f(1) } fn main() { println(go(str_len("a"))); 0 }
twice|5 0|type File = File(k); fn pick(g) { g(0) } fn kp(x) { @i@ x } fn go(n) { let a = @i@ i + n; let r = pick(kp(File(n))); let s = pick(a) + pick(a) + a(1); s + r.k } fn main() { println(go(str_len("a"))); 0 }
field|5 0|type File = File(k); type R = R(f, n); fn pick(g) { g(0) } fn kp(x) { @i@ x } fn go(n) { let q = R(@i@ i + n, 1); let r = pick(kp(File(n))); pick(q.f) + pick(q.f) + (q.f)(1) + r.k } fn main() { println(go(str_len("a"))); 0 }
branch|2 0|type File = File(k); fn pick(g) { g(0) } fn kp(x) { @i@ x } fn go(n) { let a = @i@ i + n; let b = @i@ i - n; let r = pick(kp(File(n))); pick(if n > 3 { a } else { b }) + a(1) + b(1) + r.k } fn main() { println(go(str_len("a"))); 0 }
through|6 0|type File = File(k); fn pick(g) { g(0) } fn two(g) { pick(g) + pick(g) } fn kp(x) { @i@ x } fn go(n) { let a = @i@ i + n; let r = pick(kp(File(n))); two(a) + a(2) + r.k } fn main() { println(go(str_len("a"))); 0 }
loop|5 0|type File = File(k); fn pick(g) { g(0) } fn kp(x) { @i@ x } fn go(n) { let r = pick(kp(File(n))); let i = 0; let a = @i@ i + n; let s = 0; while i < 4 { s = s + pick(a); i = i + 1; } s + r.k } fn main() { println(go(str_len("a"))); 0 }
handed_on|5 0|type File = File(k); fn ap(k) { k(0) } fn aq(k) { ap(k) } fn kp(x) { @i@ x } fn go(n) { let a = @i@ i + n; let r = aq(kp(File(n))); aq(a) + aq(a) + a(1) + r.k } fn main() { println(go(str_len("a"))); 0 }
handed_on_name|5 0|type File = File(k); fn ap(k) { k(0) } fn aq(k) { let j = k; ap(j) } fn kp(x) { @i@ x } fn go(n) { let a = @i@ i + n; let r = aq(kp(File(n))); aq(a) + aq(a) + a(1) + r.k } fn main() { println(go(str_len("a"))); 0 }
OWN
# C2: a closure that sets a counted string: its captures don't keep their places, so no box is counted.
while IFS='|' read -r name want prog; do run_test_async _own24_prints "box_$name" "$want" "$prog"; done <<'OWN'
places|13 4 51 23 0|type File = File(k); fn ap(f) { f(1) } fn apk(f, k) { f(k) } fn cp(f, g) { @k@ f(g(k)) } fn go(c) { let r = File(c); let x = st(c); println({ let g = @k@ { cp(@a@ { ap(@b@ { let h = @d@ { let q = @e@ { let y = r; let w = @z@ { x = st(32); 1 }; let n = y.k; n + ap(w) }; let m = q(1); m + str_len(&x) }; h(b) + ap(h) }) }, @k@ k + 2)(k) }; let n = g(1); n + str_len(&x) }); println(r.k + str_len(x)); 0 } fn st(k) { str_concat("s", int_to_str(k)) } fn main() { go(1); go(20); 0 }
places_after|6 4 4 26 4 23 0|type File = File(k); fn ap(f) { f(1) } fn apk(f, k) { f(k) } fn cp(f, g) { @k@ f(g(k)) } fn st(k) { str_concat("s", int_to_str(k)) } fn go(c) { let r = File(c); let x = st(c); let g = @k@ { cp(@a@ { let h = @e@ { r.k + e + str_len(x) }; h(a) }, @k@ k + 2)(k) }; println(g(1)); println(ap(@a@ { let h = @b@ { x = if c == 1 { "a31" } else { st(32) }; 1 }; h(a) + str_len(&x) })); println(r.k + str_len(x)); 0 } fn main() { go(1); go(20); 0 }
OWN
# FV-84: the call of a variable that may be closures of one function holding others of
# different kinds, or a closure of another function.
while IFS='|' read -r name want prog; do run_test_async _own24_prints "call_arms_$name" "$want" "$prog"; done <<'OWN'
box|8 19 0|fn mk(n) { @k@ k + n } fn mc(n) { let m = n; @k@ { m = m + k; m } } fn cp(f, g) { @k@ f(g(k)) } fn id(f) { f } fn ap(f, k) { f(k) } fn go(n, c) { let g1 = mc(5); let g2 = cp(id(g1), @k@ g1(k) + 5); let o4 = g2; g2 = @k@ o4(k) + 1; let i = 3; while i > 0 { i = i - 1; g2 = if c > 0 { cp(mk(n + 3), mc(2)) } else { o4 }; }; let o8 = g2; g2 = @k@ o8(k) + 2; println(ap(o8, 2)); 0 } fn main() { go(1, 1); go(2, 0); 0 }
few|8 12 0|fn mk(n) { @k@ k + n } fn mc(n) { let m = n; @k@ { m = m + k; m } } fn cp(f, g) { @k@ f(g(k)) } fn id(f) { f } fn ap(f, k) { f(k) } fn go(n, c) { let g1 = mc(5); let g2 = cp(g1, mk(5)); let o4 = g2; g2 = @k@ o4(k) + 1; let i = 3; while i > 0 { i = i - 1; g2 = if c > 0 { cp(mk(n + 3), mk(2)) } else { o4 }; }; let o8 = g2; println(o8(2)); 0 } fn main() { go(1, 1); go(2, 0); 0 }
lambda|8 17 0|fn mk(n) { @k@ k + n } fn mc(n) { let m = n; @k@ { m = m + k; m } } fn cp(f, g) { @k@ f(g(k)) } fn id(f) { f } fn ap(f, k) { f(k) } fn go(n, c) { let g1 = mk(5); let g2 = cp(g1, @k@ g1(k) + 5); let o4 = g2; g2 = @k@ o4(k) + 1; let i = 3; while i > 0 { i = i - 1; g2 = if c > 0 { cp(mk(n + 3), mk(2)) } else { o4 }; }; let o8 = g2; println(o8(2)); 0 } fn main() { go(1, 1); go(2, 0); 0 }
OWN
# C3: closures made, held and called by tasks, with threads and without.
got="$(python3 -B -I tests/own_closure_leaks.py --langwb "$LANGWB" --tasks --kinds AB --seed 7 --programs 16 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s24_closure_tasks]: $got" >&2; FAIL=$((FAIL + 1)); }
# C4: closures kept in records, lists and cells, with threads and without.
got="$(python3 -B -I tests/own_stored_random.py --langwb "$LANGWB" --seed 1 --programs 24 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [own_stored_random]: $got" >&2; FAIL=$((FAIL + 1)); }
got="$(python3 -B -I tests/own_stored_random.py --langwb "$LANGWB" --made --seed 81 --programs 16 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [own_stored_random --made]: $got" >&2; FAIL=$((FAIL + 1)); }
got="$(python3 -B -I tests/own_stored_random.py --langwb "$LANGWB" --tasks --seed 5 --programs 12 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [own_stored_tasks]: $got" >&2; FAIL=$((FAIL + 1)); }
# Functions that call a closure, and then drop it or store it (FV-99).
got="$(python3 -B -I tests/own_stored_random.py --langwb "$LANGWB" --used --seed 1 --programs 16 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [own_stored_random --used]: $got" >&2; FAIL=$((FAIL + 1)); }
# And variables given other closures, each closure called: none leaks (FV-100, FV-101).
got="$(python3 -B -I tests/own_stored_random.py --langwb "$LANGWB" --turns --call-all --seed 11 --programs 24 --no-leaks --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [own_stored_random --turns]: $got" >&2; FAIL=$((FAIL + 1)); }
got="$(python3 -B -I tests/own_stored_random.py --langwb "$LANGWB" --turns --call-all --seed 21 --programs 24 --no-leaks --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [own_stored_random --turns 21]: $got" >&2; FAIL=$((FAIL + 1)); }
# FV-103: a variable that is copied, which a task and what may run with it use, one assigning
# it: refused, by whichever way they have it. And programs like those with no race.
_own24_race() {
  local f="$STG/own24_race_$1" out rc=0
  printf '#lang own\n%s\nfn main() { go(1); go(2); 0 }\n' "$3" > "$f.own"
  out="$("$LANGWB" build "$f.own" -o "$f" 2>&1)" || rc=$?
  if [[ "$2" == ok && $rc -eq 0 ]]; then PASS=$((PASS + 1))
  elif [[ "$2" != ok && $rc -ne 0 && "$out" == *"error: "*"$2"* ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [s24_race_$1]: expected $2: rc=$rc ${out:0:300}" >&2; FAIL=$((FAIL + 1)); fi
}
while IFS='|' read -r name want prog; do run_test_async _own24_race "$name" "$want" "$prog"; done <<'OWN'
parent_sets|can't assign to 'g' while the task|fn go(n) { let g = n; scope { spawn { println(g); } g = n * 2; }; 0 }
task_sets|can't use 'g' while the task|fn go(n) { let g = n; scope { spawn { g = n * 2; } println(g); }; 0 }
two_set|can't assign to 'g' while the task|fn go(n) { let g = n; scope { spawn { g = n * 2; } spawn { g = n * 3; } }; println(g); 0 }
task_reads|can't use 'g' while the task|fn go(n) { let g = n; scope { spawn { g = n * 2; } spawn { println(g); } }; 0 }
closure|can't assign to 'g' while the task|fn go(n) { let g = n; let c = |k| g + k; scope { spawn { println(c(1)); } g = n * 2; }; 0 }
record|can't assign to 'g' while the task|type R = R(f, n); fn go(n) { let g = n; let r = R(|k| g + k, 1); scope { spawn { println((r.f)(1)); } g = n * 2; }; 0 }
closure_sets|this may assign to 'g' while the task|fn go(n) { let g = n; let c = |k| { g = k; 0 }; scope { spawn { println(g); } c(3); }; 0 }
lent|can't use 'g' while the task|fn ap(f) { f(1) } fn go(n) { let g = n; let c = |k| { g = k; 0 }; scope { spawn { ap(c); } println(g); }; 0 }
param|can't assign to 'g' while the task|fn st(g) { scope { spawn { println(g); } g = 2; }; 0 } fn go(n) { st(n) }
nested|can't assign to 'g' while the task|fn go(n) { let g = n; scope { spawn { scope { spawn { println(g); } }; } g = 2; }; 0 }
in_closure|can't assign to 'g' while the task|fn go(n) { let g = n; let f = |k| { scope { spawn { println(g); } g = k; }; 0 }; f(3) }
two_closures|can't assign to 'g' while the task|fn go(n) { let g = n; let c = |k| g + k; let d = |k| c(k) * 2; scope { spawn { println(d(1)); } g = n * 2; }; 0 }
local_fn|this may assign to 'g' while the task|fn go(n) { let g = n; fn f(k) { g = k; 0 } scope { spawn { println(g); } f(3); }; 0 }
cell|this may assign to 'g' while the task|fn go(n) { let g = n; let c = |k| { g = k; 0 }; let d = shared(c); scope { spawn { println(g); } let e = get(d); e(1); }; 0 }
loop|can't assign to 'i' while the task|fn go(n) { let i = 0; while i < 2 { scope { spawn { println(i); } i = i + 1; }; } 0 }
list|can't use 'g' while the task|type List = Nil | Cons(head, tail); fn hd(l) { match l { Nil => 0, Cons(h, t) => h(1) } } fn go(n) { let g = n; let l = Cons(|k| { g = k; 0 }, Nil); scope { spawn { hd(&l); } println(g); }; 0 }
fn_closure|this may assign to 'g' while the task|fn go(n) { let g = n; let c = |k| { g = k; 0 }; fn f(k) { c(k) } let d = |k| f(k); scope { spawn { println(g); } d(3); }; 0 }
of_closures|can't assign to 'g' while the task|fn go(n) { let g = |k| k + n; let c = |k| g(k); scope { spawn { println(c(1)); } g = |k| k * n; }; 0 }
string_closure|this may assign to 'g' while the task|fn go(n) { let g = "a"; let c = |k| { g = "b"; 0 }; scope { spawn { println(g); } c(3); }; 0 }
string|can't use 'g' while the task|fn go(n) { let g = "a"; scope { spawn { g = "b"; } println(g); }; 0 }
ok_both_read|ok|fn go(n) { let g = n; g = n + 1; scope { spawn { println(g); } spawn { println(g); } println(g); }; g = 5; println(g); 0 }
ok_two_vars|ok|fn go(n) { let g = n; let h = n; scope { spawn { g = n * 2; } spawn { h = n * 3; } }; println(g + h); 0 }
ok_set_before|ok|fn go(n) { let g = n; scope { g = 2; spawn { println(g); } }; 0 }
ok_task_only|ok|fn go(n) { let g = n; scope { spawn { g = 3; println(g); } println(n); }; println(g); 0 }
ok_own|ok|fn go(n) { scope { spawn { let g = n; g = 2; println(g); } let g = 5; g = 6; println(g); }; 0 }
ok_after|ok|fn go(n) { let g = n; let c = |k| g + k; scope { spawn { println(c(1)); } println(c(2)); }; g = 3; println(c(1)); 0 }
ok_loop|ok|fn go(n) { let i = 0; while i < 3 { scope { spawn { println(i); } }; i = i + 1; } 0 }
ok_field|ok|type R = R(f, n); fn go(n) { let g = n; let r = R(|k| g + k, 1); scope { spawn { println(r.n); } g = n * 2; }; println((r.f)(1)); 0 }
ok_parent_only|ok|fn go(n) { let g = n; let c = |k| { g = k; 0 }; c(2); scope { spawn { println(n); } c(3); println(g); }; 0 }
ok_nested|ok|fn go(n) { let g = n; let h = n; scope { spawn { g = 2; scope { spawn { println(h); } println(g); }; } }; println(g); 0 }
ok_halves|ok|fn sum(a, b, n) { let l = 0; let r = 0; if n > 1 { scope { spawn { l = sum(a, b, n - 1); } r = sum(a, b, n - 2); }; l + r } else { n } } fn go(n) { println(sum(1, 2, n + 3)); 0 }
ok_fn_reads|ok|fn go(n) { let g = n; fn f(k) { g + k } scope { spawn { println(f(1)); } println(f(2)); }; g = 3; println(f(1)); 0 }
OWN
got="$(python3 -B -I tests/own_task_random.py --langwb "$LANGWB" --seed 2 --programs 40 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [own_task_random]: $got" >&2; FAIL=$((FAIL + 1)); }
# FV-104: a variable, or a field, given closures that capture something and ones that capture
# nothing, in either order.
while IFS='|' read -r name want prog; do run_test_async _own24_prints "plain_$name" "$want" "$prog"; done <<'OWN'
box|1 0|fn go(n) { let g = |k| k + n; let c = |k| g(k); g = |k| k; println(c(1)); 0 } fn main() { go(1); 0 }
fnname|1 0|fn id(k) { k } fn go(n) { let g = |k| k + n; let c = |k| g(k); g = id; println(c(1)); 0 } fn main() { go(1); 0 }
both|3 10 3 5 10 5 0|fn go(n) { let g = |k| k + n; let c = |k| g(k); println(c(1)); g = |k| k * 10; println(c(1)); g = |k| k + n; println(c(1)); 0 } fn main() { go(2); go(4); 0 }
both2|10 3 7 0|fn go(n) { let g = |k| k * 10; let c = |k| g(k); println(c(1)); g = |k| k + n; println(c(1)); g = |k| k + 6; println(c(1)); 0 } fn main() { go(2); 0 }
string|ab q 0|fn go(s) { let g = |k| str_concat(s, k); let c = |k| g(k); println(c("b")); g = |k| "q"; println(c("b")); 0 } fn main() { go("a"); 0 }
three|3 9 21 0|fn go(n) { let m = n * 10; let g = |k| k + n; let c = |k| g(k); println(c(1)); g = |k| k * 9; println(c(1)); g = |k| k + m; println(c(1)); 0 } fn main() { go(2); 0 }
swap|7 3 0|fn go(n) { let g = |k| k + n; let h = |k| k * 7; let c = |k| g(k); let d = |k| h(k); let t = g; g = h; h = t; println(c(1)); println(d(1)); 0 } fn main() { go(2); 0 }
setin|3 7 0|fn go(n) { let g = |k| k + n; let c = |u| { g = |k| k * 7; 0 }; println(g(1)); c(0); println(g(1)); 0 } fn main() { go(2); 0 }
cell|3 7 0|type R = R(f); fn go(n) { let c = mutex(R(|k| k + n)); lock c as r { println((r.f)(1)); r.f = |k| k * 7; println((r.f)(1)); }; 0 } fn main() { go(2); 0 }
list|3 7 0|type List = Nil | Cons(h, t); fn pr(l) { match l { Nil => 0, Cons(h, t) => { println(h(1)); pr(t) } } } fn go(n) { pr(&Cons(|k| k + n, Cons(|k| k * 7, Nil))) } fn main() { go(2); 0 }
OWN
got="$(python3 -B -I tests/own_stored_random.py --langwb "$LANGWB" --plain --turns --call-all --seed 31 --programs 50 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [own_stored_random --plain]: $got" >&2; FAIL=$((FAIL + 1)); }
# ... and with variables named as fields are (FV-106): none leaks.
got="$(python3 -B -I tests/own_stored_random.py --langwb "$LANGWB" --turns --call-all --names --seed 11 --programs 24 --no-leaks --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [own_stored_random --names]: $got" >&2; FAIL=$((FAIL + 1)); }
# Variables named as fields are (FV-86).
got="$(python3 -B -I tests/own_names_random.py --langwb "$LANGWB" --seed 1 --programs 24 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [own_names_random]: $got" >&2; FAIL=$((FAIL + 1)); }
# Closures wrapped in closures; what they print is checked against Python (FV-95 to 97).
got="$(python3 -B -I tests/own_wrap_random.py --langwb "$LANGWB" --mixed --seed 1 --programs 16 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [own_wrap_random --mixed]: $got" >&2; FAIL=$((FAIL + 1)); }
got="$(python3 -B -I tests/own_wrap_random.py --langwb "$LANGWB" --small --seed 3 --programs 20 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [own_wrap_random --small]: $got" >&2; FAIL=$((FAIL + 1)); }
got="$(python3 -B -I tests/own_closure_leaks.py --langwb "$LANGWB" --once --seed 7 --programs 20 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s24_closure_once]: $got" >&2; FAIL=$((FAIL + 1)); }
OWN24_ON='type List = Nil @ Cons(head, tail); fn on(f) { @k@ f(k) } fn tw(f) { @k@ f(f(k)) } fn cp(f, g) { @k@ f(g(k)) } type R = R(f, n); fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } } fn mt(n, c) { let g = if c > 0 { @k@ k + n } else { @k@ k - n }; g }'
while IFS='|' read -r name want prog; do run_test_async _own24_prints "one_maker_$name" "$want" "$OWN24_ON"$'\n'"$prog"; done <<'OWN'
if|4 15 0|fn go(n, c) { let g = if c > 0 { on(|k| k + n) } else { on(|k| k * n) }; g(3) } fn main() { println(go(1, 1)); println(go(5, 0)); 0 }
list|16 -2 0|fn go(n, c) { let g = |k| k + n; hd(Cons(tw(g), Nil), 1) + hd(Cons(tw(mt(5, c)), Nil), 3) } fn main() { println(go(1, 1)); println(go(2, 0)); 0 }
record|4 15 0|fn go(n, c) { let r = if c > 0 { R(on(|k| k + n), 1) } else { R(on(|k| k * n), 2) }; (r.f)(3) } fn main() { println(go(1, 1)); println(go(5, 0)); 0 }
three|4 15 2 0|fn go(c, n) { let g = if c > 1 { |k| k - 1 } else { if c > 0 { on(|k| k + n) } else { on(|k| k * n) } }; g(3) } fn main() { println(go(1, 1)); println(go(0, 5)); println(go(2, 5)); 0 }
nested|5 25 0|fn go(n, c) { let g = if c > 0 { on(on(|k| k + n + 1)) } else { on(tw(|k| k * n)) }; g(if c > 0 { 3 } else { 1 }) } fn main() { println(go(1, 1)); println(go(5, 0)); 0 }
box|4 15 0|fn cn(f) { let c = 0; |k| { c = c + 1; f(k) } } fn go(c, n) { let g = if c > 0 { cn(|k| k + n) } else { cn(|k| k * n) }; g(3) } fn main() { println(go(1, 1)); println(go(0, 5)); 0 }
same|4 8 0|fn go(n, c) { let g = if c > 0 { on(mt(n, 1)) } else { on(mt(n, 1)) }; g(3) } fn main() { println(go(1, 1)); println(go(5, 0)); 0 }
OWN
expect_eval s24_one_maker_ml 'let on = fn (f) => fn (k) => f(k) in let pick = fn (c, n) => if c > 0 then on(fn (k) => k + n) else on(fn (k) => k * n) in pick(1, 2)(3) * 100 + pick(0, 5)(3)' 515
got="$(python3 -I tests/own_closure_leaks.py --langwb "$LANGWB" --kinds AB --seed 1 --programs 12 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s24_closure_leaks]: $got" >&2; FAIL=$((FAIL + 1)); }
expect_stdout s24_try_owned "$(cat examples/own/m0_failure/try_owned.own)" $'3\n102\n101\n1\n103\n0\n0\n0'
expect_stdout s24_try_parse "$(cat examples/own/m0_failure/parse_m1.own)" $'5\n5\n-1\n0'
expect_error s24_try_tx_bad "$(cat examples/own/m0_failure/try_tx_bad.own)" "'t' may not be finished: a Tx must go to commit (rule 13)"

# Priority 1 review fixes: bool literal constant/type classification and ScopedView field_const_i64.
expect_eval p1_bool_const_true 'analysis_macro chk => let a = syntax_argument(syntax_form(), 0) in if analysis_is_constant_bool(a) then (if analysis_constant_bool(a) then syntax_int64(11) else syntax_int64(22)) else syntax_int64(99); chk(true)' 11
expect_eval p1_bool_const_false 'analysis_macro chk => let a = syntax_argument(syntax_form(), 0) in if analysis_is_constant_bool(a) then (if analysis_constant_bool(a) then syntax_int64(11) else syntax_int64(22)) else syntax_int64(99); chk(false)' 22
expect_eval p1_bool_not_int64_const 'analysis_macro chk => let a = syntax_argument(syntax_form(), 0) in if analysis_is_constant_int64(a) then syntax_int64(99) else syntax_int64(42); chk(true)' 42
expect_eval p1_bool_has_type 'analysis_macro chk => let a = syntax_argument(syntax_form(), 0) in if analysis_has_type(a, "bool") then (if analysis_has_type(a, "int64") then syntax_int64(99) else syntax_int64(42)) else syntax_int64(88); chk(true)' 42
expect_eval p1_transfer_bool_not_int64 'prim chk_t transfer => if transfer_argument_is_constant_int64(0) then transfer_result_constant_int64(99) else transfer_result_constant_int64(42); chk_t(true)' 42
expect_eval p1_scoped_view_field_const 'analysis_macro pick_k => let a = syntax_argument(syntax_form(), 0) in if analysis_field_is_constant_int64(a, "k") != 0 then syntax_int64(analysis_field_constant_int64(a, "k")) else syntax_int64(0); let f = fn(r) => pick_k(r) + r.v in f({ k: 7, v: 1 }) + f({ k: 7, v: 2, w: 3 })' 17

# Priority 2 review fixes: Seq depth guard, Own and/or, Calc fast_pow, float list, lowercase ctor, INT64_MIN, SQLite authorizer.
expect_error p2_seq_depth_guard 'macro loop_m => syntax_parse("expr", "{ def x = 1; loop_m() }"); loop_m()' 'macro expansion exceeded max depth'
expect_error p2_own_or_nonbool $'#lang own\nfn main() { if false or 5 { 1 } else { 0 } }' 'must be bool'
expect_error p2_own_and_nonbool $'#lang own\nfn main() { if true and "hi" { 1 } else { 0 } }' 'must be bool'
expect_eval p2_own_bool_ok $'#lang own\nfn main() { if (false or true) and (true or false) { 42 } else { 0 } }' 42
expect_eval p2_calc_qty_pow0 $'#lang calc\nimport "examples/calc/std/units.calc";\n((3 m)^0 + (1 m) / (1 m)).v' '2.0'
expect_error p2_calc_qty_pow_neg $'#lang calc\nimport "examples/calc/std/units.calc";\n(2 m)^(0 - 1)' "quantity's exponent"
expect_error p2_float_in_list '[1.5]' 'invalid operand'
expect_error p2_lower_ctor_pat 'type T = A(x); match A(1) { foo(x) => x }' "'foo' is no constructor"
expect_eval p2_comptime_int64_min 'comptime((0 - 9223372036854775807) - 1)' '-9223372036854775808'
p2_db="$AOT_TMP_DIR/p2_ro.db"
"$LANGWB" explore --record "$p2_db" -e "1 + 2" >/dev/null 2>&1 || true
p2_qout="$("$LANGWB" explore --query "PRAGMA query_only=0; ATTACH DATABASE '$AOT_TMP_DIR/p2_evil.db' AS x; CREATE TABLE x.t(a INT);" "$p2_db" 2>&1 || true)"
if [[ "$p2_qout" == *"not authorized"* && ! -e "$AOT_TMP_DIR/p2_evil.db" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [p2_sqlite_ro_authorizer]: got '$p2_qout'" >&2; FAIL=$((FAIL + 1)); fi

# Phase 1 follow-up fixes: corrupt grammar cache recovery, >64KB JIT value output,
# ct_* phase gating, \r string escape, Seq forward alias/boxed def, contour record side effects,
# mlite safe_div range check, calc empty sum_loop, and >64-param mode tracking.
p1f_gdir="$AOT_TMP_DIR/p1f_gcache"
mkdir -p "$p1f_gdir"
LANGWB_GRAMMAR_CACHE="$p1f_gdir" "$LANGWB" -e "1 + 2" >/dev/null 2>&1 || true
python3 - "$p1f_gdir" <<'PY'
import glob, os, struct, sys
for p in glob.glob(os.path.join(sys.argv[1], "*.dpt")):
    with open(p, "rb") as f:
        data = f.read()
    if len(data) >= 8:
        klen = struct.unpack("<Q", data[:8])[0]
        # Keep the exact key prefix so read_cached_tables matches, then corrupt the DParser payload.
        corrupt = data[:8 + klen] + b"\xff" * 64
        with open(p, "wb") as f:
            f.write(corrupt)
PY
p1f_gout="$(LANGWB_GRAMMAR_CACHE="$p1f_gdir" "$LANGWB" -e "1 + 2" 2>&1 || true)"
if [[ "$p1f_gout" == "3" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [phase1_corrupt_grammar_cache]: got '$p1f_gout'" >&2; FAIL=$((FAIL + 1)); fi

p1f_big="$(timeout 15 "$LANGWB" -e 'rec dup = fn(s, n) => if n == 0 then s else dup(string_concat(s, s), n - 1) in dup("x", 17)' 2>&1 || true)"
if [[ "${#p1f_big}" -eq 131074 ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [phase1_large_jit_output]: len=${#p1f_big}" >&2; FAIL=$((FAIL + 1)); fi

expect_error phase1_ct_phase_gated 'compile_time_set("k", 1)' 'compile-time function'
expect_eval phase1_string_cr_escape 'if string_length("\r") == 1 then (if string_equal("\r", "r") then 99 else 42) else 88' 42
expect_eval phase1_seq_def_alias_cap_lambda '{ def a = 40; def g = f; def f = fn(x) => x + a; g(2) }' 42
expect_eval phase1_seq_boxed_def_forward '{ def g = fn() => { x = x + 1; x }; def x = 41; g() }' 42
expect_stdout phase1_contour_record_side_effect $'analysis_macro pick_tag => let a = syntax_argument(syntax_form(), 0) in if analysis_has_field(a, "a") then syntax_int64(10) else syntax_int64(20);\nlet ops = { init: println("SIDE_EFFECT"), f: fn(r) => pick_tag(r) } in ops.f({ a: 1 }) + ops.f({ b: 2 })' $'SIDE_EFFECT\n30'
expect_error phase1_mlite_safe_div_range $'#lang mlite\nimport "examples/mlite/std/result.mlite";\nfun f(x) = let val d = x - x in safe_div(10, d) end;\nf(7)' 'safe_div: divisor is always zero'
expect_stdout phase1_calc_sum_empty_no_eval $'#lang calc\nf(n) = sum(i, 1, n, println("CALLED") + i);\nf(println("GO"))' $'GO\n0'
p1f_66_params="$(python3 - <<'PY'
params = ", ".join(f"a{i}" for i in range(66))
args = ", ".join(["0"] * 65 + ["x"])
print("#lang own")
print("type File = File(k);")
print(f"fn sink({params}) {{ drop(a65); a0 }}")
print(f"fn main() {{ let x = File(1); x.k = 2; sink({args}); x.k }}")
PY
)"
expect_error phase1_param_modes_over_64 "$p1f_66_params" "was moved into 'sink'"

# Phase 2: ScopedEvalSession fixes stale Workbench* captures in comptime and cached #lang snapshots.
expect_eval phase2_comptime_program_macro 'syntax_rule twice($x) => ($x) + ($x); comptime(twice(21))' 42
p2s_dir="$AOT_TMP_DIR/p2_session"
mkdir -p "$p2s_dir"
cat > "$p2s_dir/p2lang.lang" <<'LANG'
macro kind_code =>
  let id = syntax_argument(syntax_form(), 0) in
  if string_equal(syntax_identifier_kind(id), "macro") then syntax_int64(10)
  else if string_equal(syntax_identifier_kind(id), "primitive") then syntax_int64(20)
  else syntax_int64(0);
LANG
printf '#lang p2lang\nsyntax_rule my_m($x) => $x;\nprim my_p pure c_call "llabs";\nkind_code(my_m) + kind_code(my_p)\n' > "$p2s_dir/prog.p2"
p2s_out="$(LANGWB_LANG_PATH="$p2s_dir" "$LANGWB" "$p2s_dir/prog.p2" 2>&1 || true)"
if [[ "$p2s_out" == "30" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [phase2_lang_macro_ident_kind]: got '$p2s_out'" >&2; FAIL=$((FAIL + 1)); fi

# Phase 3: LSP UTF-16 positionEncoding negotiation & non-ASCII column conversion,
# ExploreSite run_page safe JSON splicing, and MLite closure_random fuzzer.
if python3 - "$LANGWB" <<'PYEOF'
import json, subprocess, sys
langwb = sys.argv[1]
def send(p, obj):
    b = json.dumps(obj).encode("utf-8")
    p.stdin.write(f"Content-Length: {len(b)}\r\n\r\n".encode("ascii") + b)
    p.stdin.flush()
def recv(p):
    headers = {}
    while True:
        line = p.stdout.readline().decode("ascii")
        if line in ("\r\n", "\n"): break
        k, v = line.split(":", 1)
        headers[k.strip().lower()] = v.strip()
    return json.loads(p.stdout.read(int(headers["content-length"])).decode("utf-8"))

p = subprocess.Popen([langwb, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
# Omitting positionEncodings must default to utf-16 per LSP 3.17.
send(p, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
init = recv(p)
assert init["result"]["capabilities"]["positionEncoding"] == "utf-16", init
send(p, {"jsonrpc": "2.0", "method": "initialized", "params": {}})
# Line 0 has BMP 2-byte UTF-8 ("é") and supplementary 4-byte UTF-8 ("😀" = 2 UTF-16 units).
doc = 'let s = "café😀" in let v = 42 in v\n'
utf16_v_def = len(doc[:doc.index("v = 42")].encode("utf-16-le")) // 2
utf16_v_use = len(doc[:doc.rindex("v")].encode("utf-16-le")) // 2
send(p, {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": "file:///utf16.ml", "languageId": "minilang", "version": 1, "text": doc}
}})
d = recv(p)
assert d["params"]["diagnostics"] == [], d
send(p, {"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover", "params": {
    "textDocument": {"uri": "file:///utf16.ml"}, "position": {"line": 0, "character": utf16_v_use}
}})
hov = recv(p)
assert hov["result"] is not None and "42" in hov["result"]["contents"]["value"], hov
assert hov["result"]["range"]["start"]["character"] == utf16_v_use, hov
send(p, {"jsonrpc": "2.0", "id": 3, "method": "textDocument/definition", "params": {
    "textDocument": {"uri": "file:///utf16.ml"}, "position": {"line": 0, "character": utf16_v_use}
}})
defn = recv(p)
assert defn["result"] is not None and defn["result"]["range"]["start"]["character"] == utf16_v_def, defn
# Diagnostic column on a non-ASCII line must also be reported in UTF-16 units.
bad = 'let s = "café😀" in nope\n'
utf16_nope = len(bad[:bad.index("nope")].encode("utf-16-le")) // 2
send(p, {"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
    "textDocument": {"uri": "file:///utf16.ml", "version": 2},
    "contentChanges": [{"text": bad}]
}})
d2 = recv(p)
assert len(d2["params"]["diagnostics"]) >= 1, d2
assert d2["params"]["diagnostics"][0]["range"]["start"]["character"] == utf16_nope, d2
send(p, {"jsonrpc": "2.0", "id": 4, "method": "shutdown", "params": None})
recv(p)
send(p, {"jsonrpc": "2.0", "method": "exit", "params": None})
p.wait(timeout=15)
assert p.returncode == 0
PYEOF
then PASS=$((PASS + 1)); else
  echo "FAIL [phase3_lsp_utf16_encoding]: LSP UTF-16 negotiation/offset test failed" >&2; FAIL=$((FAIL + 1)); fi

p3_exp="$AOT_TMP_DIR/p3_explore_export"
"$LANGWB" explore --export "$p3_exp" -e $'# "lines": [1, 2, 3]\n42' >/dev/null 2>&1 || true
if python3 - "$p3_exp/ifa/run-0.html" <<'PYEOF'
import json, re, sys
html = open(sys.argv[1]).read()
m = re.search(r'<script[^>]*id="pyc-compiler-data"[^>]*>(.*?)</script>', html, re.S)
assert m, "pyc-compiler-data payload not found"
data = json.loads(m.group(1))
assert data["phase1_source"]["lines"][0] == '# "lines": [1, 2, 3]', data["phase1_source"]
assert len(data["phase1_source"]["files"]) >= 1
PYEOF
then PASS=$((PASS + 1)); else
  echo "FAIL [phase3_explore_run_page_lines_literal]: ifa/run-0.html JSON corrupted" >&2; FAIL=$((FAIL + 1)); fi

got="$(python3 -I tests/closure_random.py --langwb "$LANGWB" --seed 1 --programs 12 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [phase3_closure_random]: $got" >&2; FAIL=$((FAIL + 1)); }

# Phase 4: Phase-1 metalanguage upgrades (string_index/split, bool_not, ct_string/map/set,
# import_syntax diamond composition, analysis_emit_definition) & uniform runtime drop-fn slot.
expect_stdout phase4_string_index_split_bool_not \
  'let parts = string_split("a::b::c", "::") in let empty = string_split("", ",") in { println(string_index("a::b::c", "::", 0)); println(string_index("a::b::c", "::", 2)); println(string_index("a::b::c", "z", 0)); println(parts); println(list_len(empty)); println(bool_not(true)); println(bool_not(false)); list_len(parts) }' \
  "$(printf '1\n4\n-1\n["a", "b", "c"]\n0\nfalse\ntrue\n3')"

expect_eval phase4_ct_string_map_set \
  'macro p4_ds =>
     let m = compile_time_map_new() in
     let s = compile_time_set_new() in {
       compile_time_set_string("greet", "hi");
       compile_time_map_set(m, "b", 20);
       compile_time_map_set(m, "a", 10);
       compile_time_map_set_string(m, "a", "alpha");
       compile_time_set_add(s, "z");
       compile_time_set_add(s, "a");
       compile_time_set_add(s, "z");
       compile_time_set_remove(s, "z");
       let ok = compile_time_has_string("greet") && string_equal(compile_time_get_string("greet"), "hi")
                && compile_time_map_has(m, "a") && string_equal(compile_time_map_get_string(m, "a"), "alpha")
                && compile_time_map_size(m) == 2 && compile_time_set_size(s) == 1
                && compile_time_set_has(s, "a") && bool_not(compile_time_set_has(s, "z"))
                && string_equal(head_str(compile_time_map_keys(m)), "a")
                && string_equal(head_str(compile_time_set_elements(s)), "a") in
       let sum = compile_time_map_get(m, "a", 0) + compile_time_map_get(m, "b", 0) + compile_time_map_get(m, "missing", 12) in
       syntax_int64(if ok then sum else 0)
     };
   p4_ds()' 42

expect_error phase4_ct_map_phase_gated 'compile_time_map_new()' "is a compile-time function"
expect_error phase4_emit_def_phase_gated 'analysis_has_definition("k")' "is a compile-time function"

p4_syn="$AOT_TMP_DIR/p4_import_syntax"
mkdir -p "$p4_syn"
cat > "$p4_syn/common.lang" <<'LANG'
for_syntax p4_scale => fn(n) => n * 10;
LANG
cat > "$p4_syn/part_a.lang" <<'LANG'
import_syntax "common.lang";
macro ten_x => syntax_int64(p4_scale(string_to_int64(syntax_text(syntax_argument(syntax_form(), 0)))));
LANG
cat > "$p4_syn/part_b.lang" <<'LANG'
import_syntax "common.lang";
macro plus_scale => syntax_int64(p4_scale(string_to_int64(syntax_text(syntax_argument(syntax_form(), 0)))) + 2);
LANG
cat > "$p4_syn/composed.lang" <<'LANG'
import_syntax "part_a.lang";
import_syntax "part_b.lang";
provide ten_x, plus_scale;
LANG
printf '#lang composed\nten_x(3) + plus_scale(1)\n' > "$p4_syn/prog.ml"
p4_syn_out="$(LANGWB_LANG_PATH="$p4_syn" "$LANGWB" "$p4_syn/prog.ml" 2>&1 || true)"
if [[ "$p4_syn_out" == "42" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [phase4_import_syntax_diamond]: got '$p4_syn_out'" >&2; FAIL=$((FAIL + 1)); fi

p4_emit="$AOT_TMP_DIR/p4_emit_def"
mkdir -p "$p4_emit"
cat > "$p4_emit/p4emit.lang" <<'LANG'
analysis_macro emit_twice =>
  let e = syntax_argument(syntax_form(), 0) in {
    if bool_not(analysis_has_definition("twice_h")) then {
      compile_time_set("emit_count", compile_time_get("emit_count") + 1);
      analysis_emit_definition("twice_h", syntax_parse("stmt", "def __h = fn(x) => x + x"))
    } else 0;
    syntax_template("expr", "__h($1)", e)
  };
analysis_macro emit_parity =>
  let e = syntax_argument(syntax_form(), 0) in {
    if bool_not(analysis_has_definition("p4_even")) then {
      analysis_emit_definition("p4_even", syntax_parse("stmt", "def __p4_even = fn(n) => if n == 0 then 1 else __p4_odd(n - 1)"));
      analysis_emit_definition("p4_odd", syntax_parse("stmt", "def __p4_odd = fn(n) => if n == 0 then 0 else __p4_even(n - 1)"))
    } else 0;
    syntax_template("expr", "__p4_even($1)", e)
  };
provide emit_twice, emit_parity;
LANG
printf '#lang p4emit\nlet __h = 999 in emit_twice(10) + emit_twice(11) + emit_parity(6) - emit_parity(5) - 1\n' > "$p4_emit/prog.ml"
p4_emit_out="$(LANGWB_LANG_PATH="$p4_emit" "$LANGWB" "$p4_emit/prog.ml" 2>&1 || true)"
if [[ "$p4_emit_out" == "42" ]]; then PASS=$((PASS + 1)); else
  echo "FAIL [phase4_analysis_emit_def_hygiene_mutual]: got '$p4_emit_out'" >&2; FAIL=$((FAIL + 1)); fi

expect_stdout phase4_drop_fn_slot_jit \
  'type Box = Box(v);
   {
     def drop_a = fn(c) => { println(100 + closure_capture(c, 0).v); 0 };
     def drop_b = fn(c) => { println(200 + closure_capture(c, 0).v + closure_capture(c, 1).v); 0 };
     let x = Box(7) in let y = Box(3) in let z = Box(4) in
     let f1 = object_set_drop_fn(fn(k) => k + x.v, drop_a) in
     let f2 = object_set_drop_fn(fn(k) => k + y.v + z.v, drop_b) in
     let f1_ref = object_retain(f1) in {
       println(f1(1)); println(f2(2));
       println(object_drop(f1_ref)); println(object_drop(f1)); println(object_drop(f2)); 0
     }
   }' "$(printf '8\n9\n0\n107\n1\n207\n1\n0')"

# A closure or record the collector takes back leaves no drop function for the next
# object at its address (Step 25 M0: 44 of 1,000 closures with none ran another's).
# And two functions given to closures of one kind are each their own closure's.
p4_gc="$AOT_TMP_DIR/p4_drop_gc"
mkdir -p "$p4_gc"
cat > "$p4_gc/closures.ml" <<'PROG'
{
  def bad = fn(c) => { println(777); 0 };
  def lose = fn(n) => let f = object_set_drop_fn(fn(k) => k + n, bad) in f(1);
  def plain = fn(n) => let g = fn(k) => k * n in let s = g(2) in { object_drop(g); s };
  let i = 0 in let s = 0 in {
    while i < 3000000 do { s = s + lose(i); i = i + 1 };
    i = 0;
    while i < 1000 do { s = s + plain(i); i = i + 1 };
    println(s)
  }
}
PROG
cat > "$p4_gc/records.ml" <<'PROG'
type Box = Box(v);
{
  def bad = fn(c) => { println(777); 0 };
  def good = fn(c) => { println(5); 0 };
  def lose = fn(n) => let f = object_set_drop_fn(Box(n), bad) in f.v;
  def plain = fn(n) => let g = Box(n) in let s = g.v in { object_drop(g); s };
  def two = fn(n) => object_drop(object_set_drop_fn(fn(k) => k + n, if runtime_val(n) > 1 then bad else good));
  let i = 0 in let s = 0 in {
    while i < 300000 do { s = s + lose(i); i = i + 1 };
    i = 0;
    while i < 1000 do { s = s + plain(i); i = i + 1 };
    println(s); two(0); two(2); two(1);
    object_drop(object_set_drop_fn(Box(1), good))
  }
}
PROG
for p4_case in "closures|4500002499000 0 " "records|45000349500 5 777 5 5 1 "; do
  p4_name="${p4_case%%|*}"
  p4_out="$("$LANGWB" build "$p4_gc/$p4_name.ml" -o "$p4_gc/$p4_name" 2>&1 && "$p4_gc/$p4_name" 2>&1 | tr '\n' ' ' || true)"
  if [[ "$p4_out" == "${p4_case#*|}" ]]; then PASS=$((PASS + 1)); else
    echo "FAIL [step25_drop_fn_collected_$p4_name]: got '$(printf '%s' "$p4_out" | head -c 200)'" >&2; FAIL=$((FAIL + 1)); fi
done

p4_nc="$AOT_TMP_DIR/p4_drop_nc"
mkdir -p "$p4_nc"
printf 'no collector;\n' > "$p4_nc/p4nc.lang"
cat > "$p4_nc/prog.ml" <<'PROG'
#lang p4nc
type Box = Box(v);
type Holder = Holder(f);
{
  def drop_a = fn(c) => let b = closure_capture(c, 0) in { println(100 + b.v); object_drop(b); 0 };
  def drop_b = fn(c) => let b1 = closure_capture(c, 0) in let b2 = closure_capture(c, 1) in { println(200 + b1.v + b2.v); object_drop(b1); object_drop(b2); 0 };
  def make_cb = fn(kind, n) =>
    if kind == 0 then
      let b = Box(n) in object_set_drop_fn(fn(k) => k + b.v, drop_a)
    else
      let b1 = Box(n) in let b2 = Box(n + 1) in object_set_drop_fn(fn(k) => k + b1.v + b2.v, drop_b);
  let h1 = Holder(make_cb(0, 5)) in
  let h2 = Holder(make_cb(1, 10)) in {
    println((h1.f)(1));
    println((h2.f)(2));
    object_drop(h1.f);
    object_drop(h2.f);
    object_drop(h1);
    object_drop(h2);
    0
  }
}
PROG
if LANGWB_LANG_PATH="$p4_nc" "$LANGWB" build "$p4_nc/prog.ml" -o "$p4_nc/prog" >/dev/null 2>&1; then
  p4_nc_out="$(LANGWB_FREE_SCRIBBLE=1 LANGWB_ALLOC_STATS=1 "$p4_nc/prog" 2>&1 || true)"
  p4_nc_nums="$(printf '%s\n' "$p4_nc_out" | grep -E '^-?[0-9]+$' | tr '\n' ' ')"
  if [[ "$p4_nc_nums" == "6 23 105 221 0 " ]] &&
     printf '%s\n' "$p4_nc_out" | grep -q 'alloc record .* not_freed=0' &&
     printf '%s\n' "$p4_nc_out" | grep -q 'alloc partial .* not_freed=0' &&
     ! printf '%s\n' "$p4_nc_out" | grep -q 'freed_twice'; then
    PASS=$((PASS + 1))
  else
    echo "FAIL [phase4_drop_fn_slot_no_collector_aot]: out='$p4_nc_out'" >&2; FAIL=$((FAIL + 1))
  fi
else
  echo "FAIL [phase4_drop_fn_slot_no_collector_aot]: build failed" >&2; FAIL=$((FAIL + 1))
fi

# Step 25 M1: Own's closures by one rule (`OWN_COUNT=1`): the leak table above, and programs
# that assign, hold and share them, with tasks and local functions.
got="$(python3 -B -I tests/own_count.py --langwb "$LANGWB" --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
  echo "FAIL [s25_count]: $got" >&2; FAIL=$((FAIL + 1)); }
# A part lent of what ends with its branch or block (FV-110).
for on in 0 1; do
  got="$(OWN_COUNT=$on python3 -B -I tests/own_wide_random.py --langwb "$LANGWB" --nested --seed 808 --programs 12 --cases 5 --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
    echo "FAIL [s25_lent_part $on]: $got" >&2; FAIL=$((FAIL + 1)); }
done
for args in "own_share_random.py --seed 511 --programs 16" "own_closure_random.py --seed 501 --programs 16"; do
  got="$(OWN_COUNT=1 python3 -B -I tests/$args --langwb "$LANGWB" --jobs "$TEST_JOBS" 2>&1)" && PASS=$((PASS + 1)) || {
    echo "FAIL [s25_count_random ${args%% *}]: $got" >&2; FAIL=$((FAIL + 1)); }
done
# A process that analyzes many programs: ifa's tables by function were kept from one to the next, and
# after enough of them grew until memory ran out.
if OWN_COUNT=1 LANGWB_RECORD_TRACE="$STG/s25.trace" "$LANGWB" examples/own/counter.own 2>&1 | tr '\n' ' ' | grep -q '^1 2 1 0 $'; then
  PASS=$((PASS + 1)); else echo "FAIL [s25_many_analyses]" >&2; FAIL=$((FAIL + 1)); fi

wait_for_tests

rm -rf "$STG"
if [[ "$FAIL" -ne 0 ]]; then
  echo "tests/run_tests.sh: $PASS passed, $FAIL failed" >&2
  exit 1
fi
echo "tests/run_tests.sh: $PASS passed, 0 failed"
