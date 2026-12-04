# Step 17 M0: Own's core primitives, by hand in minilang.
# `own_ref(x)` / `own_mut(x)` lend x; `own_move(x)` moves it. To IFA each is
# its argument (a type-only prim); the analysis stage erases them.
prim own_ref transfer => transfer_result_argument(0);
prim own_mut transfer => transfer_result_argument(0);
prim own_move transfer => transfer_result_argument(0);
analysis_macro own_ref => syntax_argument(syntax_form(), 0);
analysis_macro own_mut => syntax_argument(syntax_form(), 0);
analysis_macro own_move => syntax_argument(syntax_form(), 0);
