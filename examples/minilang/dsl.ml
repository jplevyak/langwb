# dsl.ml — Zero-C++ language extension + hygienic & IFA-driven macros in minilang!
#
# 1. Extend the grammar in-memory with a brand-new `when ... do ... otherwise ...` form.
grammar expr += when_expr;
grammar when_expr : 'when' expr 'do' expr 'otherwise' expr right(0);

# 2. Define a hygienic form macro for `when_expr` purely in minilang.
form_macro when_expr =>
  let f = syntax_form() in
  let t = syntax_parse("expr", "if __c__ then __a__ else __b__") in
  let t1 = syntax_replace(t, "__c__", syntax_child(f, 1)) in
  let t2 = syntax_replace(t1, "__a__", syntax_child(f, 3)) in
  syntax_replace(t2, "__b__", syntax_child(f, 5));

# 3. Define a hygienic call macro `triple` purely in minilang (introduces `tmp`).
macro triple =>
  let a = syntax_argument(syntax_form(), 0) in
  let t = syntax_parse("expr", "let tmp = __x__ in tmp + tmp + tmp") in
  syntax_replace(t, "__x__", a);

# 4. Define an IFA-attribute-driven analysis macro purely in minilang.
analysis_macro pick_const =>
  let c = syntax_form() in
  if analysis_is_constant_int64(syntax_argument(c, 0))
  then syntax_argument(c, 1)
  else syntax_argument(c, 2);

# 5. Use all three together: outer `tmp = 10` is NOT captured by `triple`'s `tmp`,
#    IFA proves `tmp + 1 == 11` (constant), so `pick_const` chooses `triple(tmp + 4)` = 42.
let tmp = 10 in
when 5 > 2 do pick_const(tmp + 1, triple(tmp + 4), 0) otherwise 999
