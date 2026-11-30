# Step 7 Showcase: Declarative Static Semantics (`check`) & Higher-Order Contour Cloning
#
# 1. `check binop` enforces a compile-time division-by-zero lint over IFA's
#    constant-propagation lattice (`analysis_is_constant_int64` / `analysis_constant_int64`).
# 2. `check norm2` enforces a domain-specific record contract (`analysis_has_field`).
# 3. Record-stored functions (`ops.total`) and `def`-block functions (`total`)
#    are both contour-specialized per concrete record shape!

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

check norm2 =>
  let arg = syntax_argument(syntax_form(), 0) in
  if analysis_has_field(arg, "x") == false
  then syntax_error(arg, "norm2 requires a record with field 'x'")
  else if analysis_has_field(arg, "y") == false
  then syntax_error(arg, "norm2 requires a record with field 'y'")
  else 0;

{
  def norm2 = fn(v) => v.x * v.x + v.y * v.y;
  def total_def = fn(p) => sum_fields(p);
  let d = 10 / 2 in
  let n = norm2({ x: 3, y: 4 }) in
  let ops = { total: fn(p) => sum_fields(p) } in
  let s1 = ops.total({ a: 2, b: 3 }) + ops.total({ z: 4 }) in
  let s2 = total_def({ u: 1, v: 2 }) in
  d + n + s1 + s2
}
