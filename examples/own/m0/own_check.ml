# Step 17 M0: a move checker in guest code (docs/STEP17_OWNERSHIP.md §4),
# for straight-line code, `if` and `match`, with parameter modes at calls.
# `moved` is a list of pairs: an identifier node, then its move site, or -1
# for a local bound to a borrow (`own_ref` / `own_mut`), which never moves.

# Is `n` (under single-child wrappers) an identifier; which one.
for_syntax own_is_ident => fn(n) =>
  if syntax_is_identifier(n) then true
  else if syntax_child_count(n) == 1 then own_is_ident(syntax_child(n, 0))
  else false;
for_syntax own_ident => fn(n) =>
  if syntax_is_identifier(n) then n else own_ident(syntax_child(n, 0));

# Is `n` a call of `name` (`own_ref`, `own_mut`, `own_move`); the call node.
for_syntax own_call_of => fn(n, name) =>
  if syntax_core_form_is(n, "app") then syntax_text_is(syntax_child(n, 0), name)
  else if syntax_child_count(n) == 1 then own_call_of(syntax_child(n, 0), name)
  else false;
for_syntax own_call_node => fn(n) =>
  if syntax_core_form_is(n, "app") then n else own_call_node(syntax_child(n, 0));

# A value ownership moves: of a record type (records and variants).
for_syntax own_owned => fn(e) => analysis_field_count(e) > 0;

for_syntax own_find => fn(l, id) =>
  if is_nil(l) != 0 then 0
  else if syntax_free_identifiers_equal(head(l), id) then head(tail(l))
  else own_find(tail(tail(l)), id);
for_syntax own_remove => fn(l, id) =>
  if is_nil(l) != 0 then l
  else if syntax_free_identifiers_equal(head(l), id) then own_remove(tail(tail(l)), id)
  else cons(head(l), cons(head(tail(l)), own_remove(tail(tail(l)), id)));
for_syntax own_append => fn(a, b) =>
  if is_nil(a) != 0 then b else cons(head(a), own_append(tail(a), b));

# A use of identifier `id`: an error if it was moved.
for_syntax own_use => fn(id, moved) =>
  let site = own_find(moved, id) in
  if (if site == 0 then true else site == 0 - 1) then moved
  else {
    syntax_error(id, string_concat(string_concat("'", syntax_text(id)), "' is used after it was moved"));
    syntax_error(site, string_concat(string_concat("'", syntax_text(id)), "' was moved here"));
    own_remove(moved, id)
  };

# A move of the identifier expression `e` (at `site`).
for_syntax own_move_ident => fn(e, site, moved) =>
  let id = own_ident(e) in
  let m = own_use(id, moved) in
  cons(id, cons(site, m));

# A value in a moving position (bound, stored, returned into a call that
# keeps it): an owned identifier moves; anything else is walked.
for_syntax own_is_borrow => fn(e) =>
  if own_call_of(e, "own_ref") then true else own_call_of(e, "own_mut");

# Binder `id` gets the value of `rhs`: a borrow, or an owner (unmoved).
for_syntax own_bind => fn(id, rhs, moved) =>
  if own_is_borrow(rhs) then cons(id, cons(0 - 1, moved)) else moved;

for_syntax own_consume => fn(e, moved) =>
  if own_is_ident(e) then
    (if own_find(moved, own_ident(e)) == 0 - 1 then moved
     else if own_owned(e) then own_move_ident(e, e, moved)
     else own_use(own_ident(e), moved))
  else if syntax_core_form_is(e, "if") then
    let m = own_walk(syntax_child(e, 1), moved) in
    own_append(own_consume(syntax_child(e, 3), m), own_consume(syntax_child(e, 5), m))
  else if syntax_core_form_is(e, "let") then
    own_consume(syntax_child(e, 5),
                own_bind(syntax_child(e, 1), syntax_child(e, 3), own_consume(syntax_child(e, 3), moved)))
  else if syntax_child_count(e) == 1 then own_consume(syntax_child(e, 0), moved)
  else own_walk(e, moved);

for_syntax own_walk_children => fn(n, i, moved) =>
  if i >= syntax_child_count(n) then moved
  else own_walk_children(n, i + 1, own_walk(syntax_child(n, i), moved));

for_syntax own_walk_args => fn(call, i, moved) =>
  if i >= syntax_argument_count(call) then moved
  else own_walk_args(call, i + 1, own_arg(call, i, syntax_argument(call, i), moved));

# Argument `i` of `call`, against its parameter's mode: a borrow can't go
# to a parameter that keeps it, nor a shared one to a parameter it writes.
for_syntax own_mode_error => fn(call, i, a, what) =>
  syntax_error(a, string_concat(string_concat(what, ": "), analysis_param_mode_reason(call, i)));

for_syntax own_arg => fn(call, i, a, moved) =>
  let mode = analysis_param_mode(call, i) in
  let shared = own_call_of(a, "own_ref") in
  if (if shared then true else own_call_of(a, "own_mut")) then {
    if mode == 2 then own_mode_error(call, i, a, "needs an owned value, not a borrow")
    else if (if mode == 1 then shared else false) then own_mode_error(call, i, a, "needs own_mut, not own_ref")
    else 0;
    own_walk(syntax_argument(own_call_node(a), 0), moved)
  }
  else if mode >= 0 then own_consume(a, moved)
  else own_walk(a, moved);

for_syntax own_walk => fn(n, moved) =>
  if syntax_is_identifier(n) then own_use(n, moved)
  else if syntax_core_form_is(n, "lambda") then moved
  else if syntax_core_form_is(n, "app") then
    (if syntax_text_is(syntax_child(n, 0), "own_move") then own_consume(syntax_argument(n, 0), moved)
     else own_walk(syntax_child(n, 0), own_walk_args(n, 0, moved)))
  else if syntax_core_form_is(n, "if") then
    let m = own_walk(syntax_child(n, 1), moved) in
    own_append(own_walk(syntax_child(n, 3), m), own_walk(syntax_child(n, 5), m))
  else if syntax_core_form_is(n, "let") then
    own_walk(syntax_child(n, 5),
             own_bind(syntax_child(n, 1), syntax_child(n, 3), own_consume(syntax_child(n, 3), moved)))
  else if syntax_core_form_is(n, "field") then own_walk(syntax_child(n, 0), moved)
  else if syntax_core_form_is(n, "set_field") then
    own_walk(syntax_child(n, 0), own_consume(syntax_child(n, syntax_child_count(n) - 1), moved))
  else if syntax_core_form_is(n, "assign") then
    let rhs = syntax_child(n, syntax_child_count(n) - 1) in
    let id = own_ident(syntax_child(n, 0)) in
    let borrow = own_find(moved, id) == 0 - 1 in
    let m = own_remove(own_consume(rhs, moved), id) in
    if borrow then cons(id, cons(0 - 1, m)) else own_bind(id, rhs, m)
  else own_walk_children(n, 0, moved);

check core lambda =>
  let n = syntax_form() in
  own_walk(syntax_child(n, syntax_child_count(n) - 1), []);
