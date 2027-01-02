#include "ifa_bridge/bridge_internal.h"

#include <cstdlib>
#include <cstring>
#include <functional>

namespace langwb::ifa_bridge {

static Sym *nullary_global(Sym *v_type, const std::string &name) {
  auto it = ifa_session().nullary_globals.find(v_type);
  if (it != ifa_session().nullary_globals.end()) return it->second;
  Sym *g = new_Sym(("__nullary_" + name).c_str());
  if1_send(if1, &ifa_session().nullary_init, 3, 1, sym_primitive, sym_new, v_type, g);
  Sym *sres = new_Sym();
  if1_send(if1, &ifa_session().nullary_init, 5, 1, sym_operator, g, sym_setter, if1_make_symbol(if1, "_tag"),
           if1_const(if1, sym_int64, "0"), sres);
  ifa_session().nullary_globals[v_type] = g;
  return g;
}
// The program's code, after the nullary variants are made.
Code *with_nullary_init(Code *code) {
  if (!ifa_session().nullary_init) return code;
  Code *all = ifa_session().nullary_init;
  ifa_session().nullary_init = nullptr;
  if1_gen(if1, &all, code);
  return all;
}
// Whether the language shares unwritten values (`separate written objects;`):
// hover shows sharing then (W6).
// Step 21: compile-time code asks for integer ranges; and each operator's
// (its token's) node and operands, whose ranges it may ask for.
// Whether a lambda node (or the node it is wrapped in) is marked
// `analysis_root` (a language's task).
bool is_analysis_root(const syntax::SyntaxObj *n) {
  for (int depth = 0; n && depth < 4; ++depth) {
    auto it = n->props.find("analysis_root");
    if (it != n->props.end() && it->second != 0) return true;
    n = n->children.size() == 1 ? n->children[0] : nullptr;
  }
  return false;
}

void init_adt_types(LowerCtx &lctx, const PrimRegistry *prims) {
  lctx.prims = prims;
  ifa_session().site_types.clear();
  ifa_session().nullary_globals.clear();
  ifa_session().nullary_init = nullptr;
  ifa_session().separate_written = prims && prims->separate_written();
  ifa_session().int_ranges = prims && prims->int_ranges();
  ifa_session().range_operators.clear();
  // FT-38: set for every program (one process compiles many).
  fassume_loops_terminate = prims && prims->assume_loops_terminate();
  fint_wraps = true;  // as the manual says (§3)
  // Step 19: generated code allocates through the runtime, which counts by
  // kind and uses the collector or calloc by the program's mode.
  ifa_cg_set_allocator("_CG_wb_alloc", true);
  if (!prims) return;
  for (const AdtDef &adt : prims->adts()) {
    for (const AdtVariant &v : adt.variants) {
      Sym *v_type = new_Sym(v.qualified_name().c_str());
      v_type->type_kind = Type_RECORD;
      v_type->implements.add(sym_object);
      v_type->specializes.add(sym_object);
      make_meta_type(v_type);
      if (v.fields.empty()) {
        Sym *fsym = new_Sym("_tag");
        fsym->in = v_type;
        v_type->has.add(fsym);
      } else {
        for (const std::string &fn : v.fields) {
          Sym *fsym = new_Sym(fn.c_str());
          fsym->in = v_type;
          v_type->has.add(fsym);
        }
      }
      lctx.adt_variant_syms[v.name] = v_type;
      // Step 18 W2: a language that declares `separate written objects;`
      // has IFA keep each variant's written and unwritten objects apart.
      if (prims->separate_written()) ifa_demand_store_separation(v_type);
      // Step 22: `analysis_separate_contents("T")` (Own's `must T`).
      if (separate_contents(v.name)) ifa_demand_content_separation(v_type);
      // Step 18 M3: `separate objects of T by site;` (T a type or a variant).
      if (prims->separate_sites(v.name) || prims->separate_sites(adt.name)) {
        ifa_demand_site_separation(v_type);
        ifa_session().site_types.push_back(v_type);
      }
    }
  }
}


// Records the Sym a binder identifier binds, so hover on the binder shows its
// value's type (B8). Boxed (assigned, captured) variables are skipped: their
// Sym is the box.
void note_binder(LowerCtx &lctx, const syntax::SyntaxObj *binder, Sym *sym) {
  if (!binder || !sym || !lctx.node_syms || binder->node_id == 0) return;
  if (lctx.boxed_syms.count(sym)) return;
  (*lctx.node_syms)[binder->node_id] = sym;
}

Sym *new_local(const LowerCtx &lctx, cchar *name = nullptr) {
  Sym *s = new_Sym(name);
  s->is_local = 1;
  s->nesting_depth = LOCALLY_NESTED;
  s->in = lctx.enclosing_fn;
  return s;
}

// The role a value plays in the user's program, for type errors about it
// (`<desc> must be <expected>, got <type>`), by the Sym the value is moved into.

// How a diagnostic names the value `construct` imposes a requirement on: the
// node's own description (`stx_describe`), else `<what> <prep> '<construct the
// user wrote>'` (`<user_prep>`) for a template's node, else `<what> <prep>
// '<keyword>'`.
std::string role_desc(const syntax::SyntaxObj *construct, const std::string &what,
                      const char *prep, const char *user_prep, const std::string &keyword) {
  if (construct && !construct->description.empty()) return construct->description;
  std::string user = syntax::user_construct(construct);
  if (!user.empty()) return what + " " + user_prep + " '" + user + "'";
  return what + " " + prep + " '" + keyword + "'";
}

// A literal `if`/`while` condition has no name, so IFA's non-bool check would
// say `expression illegal: int64`. Move it into a local with a role, so the
// message reads `condition of 'while' must be bool, got int64`.
// Only literals are renamed: a computed condition may be an `isinstance` result
// whose branch narrowing depends on the IF testing it directly.
Sym *name_literal_condition(Sym *cond, Code **cond_code, const syntax::SyntaxObj *test_node,
                            const syntax::SyntaxObj *construct_node, const char *construct,
                            LowerCtx &lctx, const char *what = "condition") {
  if (!cond || !cond->is_constant || cond->type == sym_bool) return cond;
  std::string label = role_desc(construct_node, what, "of", "in", construct);
  Sym *named = new_local(lctx, if1_cannonicalize_string(if1, label.c_str()));
  ifa_session().value_roles[named] = ValueRole{label, "bool"};
  attach_loc(named, test_node);
  Code *mv = if1_move(if1, cond_code, cond, named);
  attach_loc(mv, test_node, named);
  return named;
}

// `LANGWB_CHECK_RANGES`: tests `v`'s range here as the program runs.
bool g_range_probes = false;
void probe_range(Sym *v, const syntax::SyntaxObj *at, Code **code, LowerCtx &lctx) {
  static int64_t ids = 0;
  if (!g_range_probes || !v || v->is_fun) return;
  Sym *id = if1_const(if1, sym_int64, std::to_string(++ids).c_str());
  Sym *d = new_local(lctx);
  attach_loc(d, at);
  Code *c = if1_send(if1, code, 4, 1, sym_primitive, if1_make_symbol(if1, "wb_range_probe"), v, id, d);
  attach_loc(c, at, d);
}

Sym *make_box(Sym *init_val, const syntax::SyntaxObj *loc_node, Code **code, LowerCtx &lctx) {
  Sym *box_type = new_Sym("record { _val }");
  attach_loc(box_type, loc_node);
  box_type->type_kind = Type_RECORD;
  box_type->implements.add(sym_object);
  box_type->specializes.add(sym_object);
  Sym *fsym = new_Sym("_val");
  attach_loc(fsym, loc_node);
  fsym->in = box_type;
  box_type->has.add(fsym);

  Sym *box = new_local(lctx);
  attach_loc(box, loc_node);
  Code *mk = if1_send(if1, code, 3, 1, sym_primitive, sym_new, box_type, box);
  attach_loc(mk, loc_node, box);
  Sym *sres = new_local(lctx);
  Code *st = if1_send(if1, code, 5, 1, sym_operator, box, sym_setter,
                      if1_make_symbol(if1, "_val"), init_val, sres);
  attach_loc(st, loc_node, sres);
  lctx.boxed_syms.insert(box);
  return box;
}

Sym *unbox_read(Sym *box, const syntax::SyntaxObj *loc_node, Code **code, LowerCtx &lctx) {
  Sym *val = new_local(lctx);
  attach_loc(val, loc_node);
  Code *rd = if1_send(if1, code, 4, 1, sym_operator, box, sym_period,
                      if1_make_symbol(if1, "_val"), val);
  attach_loc(rd, loc_node, val);
  return val;
}

void box_write(Sym *box, Sym *rhs, const syntax::SyntaxObj *loc_node, Code **code, LowerCtx &lctx) {
  Sym *sres = new_local(lctx);
  attach_loc(sres, loc_node);
  Code *st = if1_send(if1, code, 5, 1, sym_operator, box, sym_setter,
                      if1_make_symbol(if1, "_val"), rhs, sres);
  attach_loc(st, loc_node, sres);
}

Sym *lower_expr(const syntax::SyntaxObj *node, Code **code, const Env &env, LowerCtx &lctx);

void collect_local_binder_ids(const syntax::SyntaxObj *node,
                              std::unordered_set<uint64_t> &local_binders) {
  if (!node || node->is_terminal) return;
  using parse::CoreFormKind;
  if ((node->core.kind == CoreFormKind::Let || node->core.kind == CoreFormKind::LetRec ||
       node->core.kind == CoreFormKind::Define) &&
      node->core.bind >= 0 && static_cast<size_t>(node->core.bind) < node->children.size()) {
    if (const syntax::SyntaxObj *b =
            unwrap_ident_node(node->children[static_cast<size_t>(node->core.bind)])) {
      local_binders.insert(b->node_id);
    }
  } else if (node->core.kind == CoreFormKind::Lambda && node->core.bind >= 0 &&
             static_cast<size_t>(node->core.bind) < node->children.size()) {
    std::vector<const syntax::SyntaxObj *> params;
    collect_params(node->children[static_cast<size_t>(node->core.bind)], params);
    for (const syntax::SyntaxObj *p : params) local_binders.insert(p->node_id);
  }
  for (const syntax::SyntaxObj *c : node->children) {
    collect_local_binder_ids(c, local_binders);
  }
}

bool collect_free_captures(const syntax::SyntaxObj *node, const Env &outer_env,
                           const LowerCtx &lctx,
                           const std::unordered_set<uint64_t> &local_binders,
                           std::vector<CapturedVar> &out, std::unordered_set<Sym *> &seen_syms,
                           const std::unordered_map<Sym *, size_t> *sibling_defs = nullptr,
                           std::unordered_set<size_t> *out_sibling_calls = nullptr) {
  if (!node || !lctx.resolved) return true;
  if (auto it = lctx.resolved->ref_to_binder.find(node->node_id);
      it != lctx.resolved->ref_to_binder.end()) {
    const syntax::SyntaxObj *binder = it->second;
    if (binder && !local_binders.count(binder->node_id)) {
      if (auto bound = outer_env.resolve(binder->text, binder->scopes)) {
        Sym *outer_sym = *bound;
        if (outer_sym && !outer_sym->is_fun && seen_syms.insert(outer_sym).second) {
          out.push_back(CapturedVar{
              .name = binder->text, .binder_scopes = binder->scopes, .outer_sym = outer_sym});
        } else if (outer_sym && outer_sym->is_fun) {
          if (sibling_defs && out_sibling_calls) {
            if (auto sit = sibling_defs->find(outer_sym); sit != sibling_defs->end()) {
              out_sibling_calls->insert(sit->second);
            }
          }
          // If calling a recursive/mutually-recursive function that expects hidden
          // capture parameters, transitively capture those outer variables here too.
          if (auto rit = lctx.rec_self_caps.find(outer_sym); rit != lctx.rec_self_caps.end()) {
            for (const auto &rcap : rit->second) {
              if (auto rb = outer_env.resolve(rcap.name, rcap.binder_scopes)) {
                Sym *rsym = *rb;
                if (rsym && !rsym->is_fun && seen_syms.insert(rsym).second) {
                  out.push_back(CapturedVar{.name = rcap.name,
                                            .binder_scopes = rcap.binder_scopes,
                                            .outer_sym = rsym});
                }
              } else {
                diag::emitf(diag::Severity::Error, "lower", syntax::range_of(node),
                             "internal error: missing captured variable '%s' for "
                             "recursive callee '%s'\n", rcap.name.c_str(),
                             outer_sym->name ? outer_sym->name : "<fn>");
                return false;
              }
            }
          }
        }
      }
    }
    return true;
  }
  for (const syntax::SyntaxObj *c : node->children) {
    if (!collect_free_captures(c, outer_env, lctx, local_binders, out, seen_syms, sibling_defs,
                               out_sibling_calls)) {
      return false;
    }
  }
  return true;
}

Sym *lower_lambda(const syntax::SyntaxObj *node, Code **enclosing_code, const Env &env,
                  LowerCtx &lctx, Sym *prealloc_fn = nullptr,
                  const syntax::SyntaxObj *rec_binder = nullptr,
                  const std::vector<CapturedVar> *forced_captures = nullptr) {
  std::vector<const syntax::SyntaxObj *> param_nodes;
  collect_params(node->children[static_cast<size_t>(node->core.bind)], param_nodes);

  const syntax::SyntaxObj *body_node = node->children[static_cast<size_t>(node->core.body)];

  // Identify free variables captured from enclosing lexical scopes.
  std::vector<CapturedVar> captures;
  if (forced_captures) {
    captures = *forced_captures;
  } else {
    std::unordered_set<uint64_t> local_binders;
    for (const syntax::SyntaxObj *pn : param_nodes) local_binders.insert(pn->node_id);
    if (rec_binder) local_binders.insert(rec_binder->node_id);
    collect_local_binder_ids(body_node, local_binders);

    std::unordered_set<Sym *> seen_syms;
    if (!collect_free_captures(body_node, env, lctx, local_binders, captures, seen_syms)) {
      return nullptr;
    }
  }

  Sym *fn = prealloc_fn;
  if (!fn) {
    std::string fn_name = "__wb_fn_" + std::to_string(++lctx.anon_counter);
    fn = new_Sym(fn_name.c_str());
  }
  attach_loc(fn, node);
  ifa_session().fn_lambda_nodes[fn] = node;
  fn->in = lctx.enclosing_fn;
  fn->nesting_depth = LOCALLY_NESTED;
  fn->cont = new_Sym();
  fn->cont->nesting_depth = LOCALLY_NESTED;
  fn->ret = new_Sym();
  fn->ret->is_local = 1;
  fn->ret->nesting_depth = LOCALLY_NESTED;
  fn->ret->in = fn;

  Env inner(&env);
  std::vector<Sym *> closure_args;
  closure_args.reserve(1 + captures.size() + param_nodes.size());
  closure_args.push_back(fn);

  // Leading hidden parameters for captured free variables.
  for (const auto &cap : captures) {
    Sym *cs = new_Sym(cap.name.c_str());
    cs->is_local = 1;
    cs->nesting_depth = LOCALLY_NESTED;
    cs->in = fn;
    closure_args.push_back(cs);
    if (lctx.boxed_syms.count(cap.outer_sym)) {
      lctx.boxed_syms.insert(cs);
    }
    inner.bind(cap.name, cap.binder_scopes, cs);
  }

  Code *fn_code = nullptr;
  Sym *saved_enclosing = lctx.enclosing_fn;
  lctx.enclosing_fn = fn;

  for (const syntax::SyntaxObj *pn : param_nodes) {
    Sym *ps = new_Sym(pn->text.c_str());
    attach_loc(ps, pn);
    ps->is_local = 1;
    ps->nesting_depth = LOCALLY_NESTED;
    ps->in = fn;
    closure_args.push_back(ps);
    if (lctx.resolved && lctx.resolved->is_boxed(pn)) {
      Sym *box = make_box(ps, pn, &fn_code, lctx);
      inner.bind(pn->text, pn->scopes, box);
    } else {
      inner.bind(pn->text, pn->scopes, ps);
    }
    note_binder(lctx, pn, ps);
  }

  // If this is a recursive lambda that captures outer variables, record `captures`
  // so direct self-calls (including from nested lambdas) resolve and pass them explicitly.
  bool added_rec_caps = false;
  if (rec_binder && !captures.empty() && !forced_captures) {
    lctx.rec_self_caps[fn] = captures;
    added_rec_caps = true;
  }

  lctx.fn_arity[fn] = param_nodes.size();
  Sym *body_sym = lower_expr(body_node, &fn_code, inner, lctx);
  if (added_rec_caps) lctx.rec_self_caps.erase(fn);
  lctx.enclosing_fn = saved_enclosing;
  if (!body_sym) return nullptr;

  if1_move(if1, &fn_code, body_sym, fn->ret);
  if1_send(if1, &fn_code, 4, 0, sym_primitive, sym_reply, fn->cont, fn->ret);
  if1_closure(if1, fn, fn_code, static_cast<int>(closure_args.size()), closure_args.data());
  if (lctx.fn_syms && node->node_id != 0) {
    FnLowerInfo info;
    info.fn_sym = fn;
    for (const syntax::SyntaxObj *pn : param_nodes) {
      info.param_node_ids.push_back(pn->node_id);
    }
    (*lctx.fn_syms)[node->node_id] = std::move(info);
  }

  if (captures.empty()) {
    return fn;
  }

  // Emit an IF1 partial-application closure capturing the outer free variables.
  Sym *cls = new_local(lctx);
  attach_loc(cls, node);
  lctx.fn_arity[cls] = param_nodes.size();
  Code *psend = if1_send1(if1, enclosing_code);
  attach_loc(psend, node, cls);
  psend->partial = Partial_OK;
  if1_add_send_arg(if1, psend, fn);
  for (const auto &cap : captures) {
    if1_add_send_arg(if1, psend, cap.outer_sym);
  }
  if1_add_send_result(if1, psend, cls);
  return cls;
}

Sym *lower_expr(const syntax::SyntaxObj *node, Code **code, const Env &env, LowerCtx &lctx) {
  if (!node) return nullptr;

  auto record = [&](Sym *s) -> Sym * {
    if (s && lctx.node_syms && node->node_id != 0) {
      (*lctx.node_syms)[node->node_id] = s;
    }
    return s;
  };

  using parse::CoreFormKind;

  switch (node->core.kind) {
    case CoreFormKind::PassThrough:
      if (node->children.size() == 1) {
        return record(lower_expr(node->children[0], code, env, lctx));
      }
      break;

    case CoreFormKind::Paren:
      return record(
          lower_expr(node->children[static_cast<size_t>(node->core.inner)], code, env, lctx));

    case CoreFormKind::Datum: {
      const syntax::SyntaxObj *t =
          (!node->is_terminal && node->children.size() == 1) ? node->children[0] : node;
      if (datum_is_float(t->text)) return record(if1_const(if1, sym_float64, t->text.c_str()));
      return record(if1_const(if1, sym_int64, t->text.c_str()));
    }

    case CoreFormKind::String: {
      const syntax::SyntaxObj *t =
          (!node->is_terminal && node->children.size() == 1) ? node->children[0] : node;
      std::string unquoted;
      if (t->text.size() >= 2 && t->text.front() == '"' && t->text.back() == '"') {
        std::string_view inner(t->text.data() + 1, t->text.size() - 2);
        unquoted.reserve(inner.size());
        for (size_t i = 0; i < inner.size(); ++i) {
          if (inner[i] == '\\' && i + 1 < inner.size()) {
            char next = inner[++i];
            if (next == 'n') unquoted.push_back('\n');
            else if (next == 't') unquoted.push_back('\t');
            else if (next == 'r') unquoted.push_back('\r');
            else unquoted.push_back(next);
          } else {
            unquoted.push_back(inner[i]);
          }
        }
      } else {
        unquoted = t->text;
      }
      return record(if1_const(if1, sym_string, unquoted.c_str(), nullptr, nullptr,
                              static_cast<int>(unquoted.size())));
    }

    case CoreFormKind::Ident: {
      const syntax::SyntaxObj *id = unwrap_ident_node(node);
      if (!id) return nullptr;
      if (auto bound = env.resolve(id->text, id->scopes)) {
        if (lctx.boxed_syms.count(*bound)) {
          return record(unbox_read(*bound, node, code, lctx));
        }
        if (lctx.resolved && (lctx.resolved->copied_reads.count(node->node_id) ||
                              lctx.resolved->copied_reads.count(id->node_id))) {
          Sym *now = new_local(lctx, (*bound)->name);
          attach_loc(now, node);
          attach_loc(if1_move(if1, code, *bound, now), node, now);
          if (auto ait = lctx.fn_arity.find(*bound); ait != lctx.fn_arity.end()) {
            lctx.fn_arity[now] = ait->second;
          }
          return record(now);
        }
        return record(*bound);
      }
      const std::string name = fallback_name(lctx.prims, id);
      if (name == "true") return record(sym_true);
      if (name == "false") return record(sym_false);
      if (lctx.prims) {
        if (const AdtVariant *v = lctx.prims->find_variant(name);
            v && v->fields.empty() && v->visible_to(id->scopes)) {
          auto vit = lctx.adt_variant_syms.find(v->name);
          if (vit != lctx.adt_variant_syms.end()) {
            // The variant's one object, read into a local (Step 19 W3).
            Sym *obj = new_local(lctx);
            attach_loc(obj, node);
            Code *mv = if1_move(if1, code, nullary_global(vit->second, v->name), obj);
            attach_loc(mv, node, obj);
            return record(obj);
          }
        }
      }
      {
        diag::Builder b(diag::Severity::Error, "resolve", syntax::range_of(id));
        b.printf("unbound identifier '%s'",
                   id->text.c_str());
        print_origin_suffix(b, id);
      }
      return nullptr;
    }

    case CoreFormKind::Record: {
      std::vector<std::pair<std::string, const syntax::SyntaxObj *>> fields;
      collect_fields(node->children[static_cast<size_t>(node->core.fields)], fields);

      std::string rec_name = "record { ";
      for (size_t i = 0; i < fields.size(); ++i) {
        if (i > 0) rec_name += ", ";
        rec_name += fields[i].first;
      }
      rec_name += " }";
      Sym *rec_type = new_Sym(rec_name.c_str());
      attach_loc(rec_type, node);
      rec_type->type_kind = Type_RECORD;
      // No CreationSet per contour (Step 16's W11 is gone): Calc's
      // `same_constant` violation on a field undoes IFA's parent-first join
      // of split contours' records (Step 18 FT-5). And, as for variants, a
      // language with `separate written objects;` has the written records
      // kept apart.
      if (lctx.prims && lctx.prims->separate_written()) ifa_demand_store_separation(rec_type);
      rec_type->implements.add(sym_object);
      rec_type->specializes.add(sym_object);

      std::vector<Sym *> field_vals;
      field_vals.reserve(fields.size());
      std::vector<std::string> field_names_copy;
      field_names_copy.reserve(fields.size());
      for (const auto &[fname, fexpr] : fields) {
        Sym *fsym = new_Sym(fname.c_str());
        attach_loc(fsym, fexpr);
        fsym->in = rec_type;
        rec_type->has.add(fsym);
        field_names_copy.push_back(fname);

        Sym *val = lower_expr(fexpr, code, env, lctx);
        if (!val) return nullptr;
        field_vals.push_back(val);
      }
      if (lctx.record_fields) {
        (*lctx.record_fields)[rec_name] = std::move(field_names_copy);
      }

      Sym *obj = new_local(lctx);
      attach_loc(obj, node);
      Code *new_send = if1_send(if1, code, 3, 1, sym_primitive, sym_new, rec_type, obj);
      attach_loc(new_send, node, obj);
      for (size_t i = 0; i < fields.size(); ++i) {
        Sym *setter_res = new_local(lctx);
        Code *set_send = if1_send(if1, code, 5, 1, sym_operator, obj, sym_setter,
                                  if1_make_symbol(if1, fields[i].first.c_str()), field_vals[i],
                                  setter_res);
        attach_loc(set_send, fields[i].second, setter_res);
      }
      return record(obj);
    }

    case CoreFormKind::Field: {
      Sym *obj = lower_expr(node->children[static_cast<size_t>(node->core.obj)], code, env, lctx);
      if (!obj) return nullptr;
      const syntax::SyntaxObj *fld =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.field)]);
      if (!fld) return nullptr;
      Sym *res = new_local(lctx);
      attach_loc(res, fld);
      Code *fld_send = if1_send(if1, code, 4, 1, sym_operator, obj, sym_period,
                                if1_make_symbol(if1, fld->text.c_str()), res);
      attach_loc(fld_send, fld, res);
      return record(res);
    }

    case CoreFormKind::BinOp: {
      // `a && b` and `a || b` (FO-5) evaluate `b` only when `a` doesn't
      // decide: `if a then (if b then true else false) else false`, so
      // both are conditions (bool) and so is the result.
      if (const syntax::SyntaxObj *opn = node->children[static_cast<size_t>(node->core.op)];
          opn->text == "&&" || opn->text == "||") {
        const bool is_and = opn->text == "&&";
        const syntax::SyntaxObj *lhs_node = node->children[static_cast<size_t>(node->core.lhs)];
        const syntax::SyntaxObj *rhs_node = node->children[static_cast<size_t>(node->core.rhs)];
        auto cond = [&](const syntax::SyntaxObj *n, Code **c, const char *what) {
          return name_literal_condition(lower_expr(n, c, env, lctx), c, n, node,
                                        opn->text.c_str(), lctx, what);
        };
        Code *rhs_code = nullptr;
        Sym *rhs = cond(rhs_node, &rhs_code, "right operand");
        if (!rhs) return nullptr;
        Sym *rhs_bool = new_local(lctx);
        attach_loc(rhs_bool, node);
        Code *inner = if1_if(if1, &rhs_code, nullptr, rhs, nullptr, sym_true, nullptr, sym_false,
                             rhs_bool);
        attach_loc(inner, node, rhs_bool);
        Code *lhs_code = nullptr;
        Sym *lhs = cond(lhs_node, &lhs_code, "left operand");
        if (!lhs) return nullptr;
        Sym *res = new_local(lctx);
        attach_loc(res, node);
        Code *outer = is_and ? if1_if(if1, code, lhs_code, lhs, rhs_code, rhs_bool, nullptr,
                                      sym_false, res)
                             : if1_if(if1, code, lhs_code, lhs, nullptr, sym_true, rhs_code,
                                      rhs_bool, res);
        attach_loc(outer, node, res);
        return record(res);
      }
      Sym *lhs = lower_expr(node->children[static_cast<size_t>(node->core.lhs)], code, env, lctx);
      Sym *rhs = lower_expr(node->children[static_cast<size_t>(node->core.rhs)], code, env, lctx);
      if (!lhs || !rhs) return nullptr;
      const syntax::SyntaxObj *op_node = node->children[static_cast<size_t>(node->core.op)];
      if (ifa_session().int_ranges)
        ifa_session().range_operators[op_node] = {node, node->children[static_cast<size_t>(node->core.lhs)],
                                      node->children[static_cast<size_t>(node->core.rhs)]};
      probe_range(lhs, op_node, code, lctx);
      probe_range(rhs, op_node, code, lctx);
      Sym *res = new_local(lctx);
      attach_loc(res, op_node);
      if ((op_node->text == "==" || op_node->text == "!=") && PrimRegistry::active() &&
          PrimRegistry::active()->has("wb_eq")) {
        const char *pname = (op_node->text == "==") ? "wb_eq" : "wb_ne";
        Code *eq_send = if1_send(if1, code, 4, 1, sym_primitive, if1_make_symbol(if1, pname),
                                 lhs, rhs, res);
        attach_loc(eq_send, op_node, res);
        return record(res);
      }
      Sym *op = if1_make_symbol(if1, op_node->text.c_str());
      Code *bin_send = if1_send(if1, code, 4, 1, sym_operator, lhs, op, rhs, res);
      attach_loc(bin_send, op_node, res);
      probe_range(res, op_node, code, lctx);
      return record(res);
    }

    case CoreFormKind::App: {
      std::vector<const syntax::SyntaxObj *> arg_nodes;
      if (node->core.args >= 0 && static_cast<size_t>(node->core.args) < node->children.size()) {
        collect_call_args(node->children[static_cast<size_t>(node->core.args)], arg_nodes);
      }

      // Built-in ADT helpers (`__wb_is_variant`, `__wb_variant_field`) and ADT constructors.
      if (const syntax::SyntaxObj *fn_id =
              unwrap_ident_node(node->children[static_cast<size_t>(node->core.fn)]);
          fn_id && !env.resolve(fn_id->text, fn_id->scopes)) {
        const std::string fn_name = fallback_name(PrimRegistry::active(), fn_id);
        if (fn_name == "__wb_is_variant" && arg_nodes.size() >= 2 && arg_nodes.size() <= 4) {
          Sym *scrut = lower_expr(arg_nodes[0], code, env, lctx);
          if (!scrut) return nullptr;
          std::string vname;
          const syntax::SyntaxObj *vn = arg_nodes[1];
          while (vn && !vn->is_terminal && vn->children.size() == 1) vn = vn->children[0];
          if (vn && vn->text.size() >= 2 && vn->text.front() == '"' && vn->text.back() == '"') {
            vname = vn->text.substr(1, vn->text.size() - 2);
          }
          auto vit = lctx.adt_variant_syms.find(vname);
          if (vit == lctx.adt_variant_syms.end()) {
            diag::emitf(diag::Severity::Error, "adt", syntax::range_of(node), "unknown constructor '%s' in pattern\n", vname.c_str());
            return nullptr;
          }
          // (Step 22: with no arity it asks, of a value of any type: a
          // number is no variant, and is not an error.)
          if (arg_nodes.size() > 2 && lctx.prims && lctx.adt_checked_scruts.insert(scrut).second) {
            if (const AdtVariant *v = lctx.prims->find_variant(vname)) {
              // Report a non-ADT scrutinee once, at the matching form itself (the
              // call site of `match` or of any guest macro lowering to
              // `__wb_is_variant`), under a readable name instead of `__m__`.
              const syntax::SyntaxObj *src = find_located_node(node);
              bool at_match = src && !src->origin_macro.empty() && src->origin_line > 0;
              auto match_ast = [&](Sym *sym) {
                WbAST *ast = make_wb_ast(node, sym);
                if (at_match) {
                  ast->filename = src->file ? src->file : "<input>";
                  ast->line_no = src->origin_line;
                  ast->col_no = src->origin_col;
                }
                return ast;
              };
              std::string label = role_desc(node, "value matched", "by", "by", "match");
              Sym *named = new_local(lctx, if1_cannonicalize_string(if1, label.c_str()));
              ifa_session().value_roles[named] = ValueRole{label, v->type_name};
              named->ast = match_ast(named);
              Code *mv = if1_move(if1, code, scrut, named);
              mv->ast = match_ast(named);
              Sym *tname_sym = if1_const(if1, sym_string, v->type_name.c_str(), nullptr, nullptr,
                                         static_cast<int>(v->type_name.size()));
              Sym *chk_res = new_local(lctx);
              Code *chk_send = if1_send(if1, code, 4, 1, sym_primitive,
                                        if1_make_symbol(if1, "wb_check_adt"), named, tname_sym,
                                        chk_res);
              chk_send->ast = match_ast(chk_res);
            }
          }
          Sym *res = new_local(lctx);
          attach_loc(res, node);
          Code *is_send = if1_send(if1, code, 4, 1, sym_primitive,
                                   if1_make_symbol(if1, "isinstance"), scrut, vit->second, res);
          attach_loc(is_send, node, res);
          return record(res);
        }
        // Step 17 (FO-40): `closure_capture(c, k)`, a closure's k-th
        // captured value (its slot k + 1; slot 0 is its function). `k` is
        // a literal; a drop written for a closure reads what it keeps.
        if (fn_name == "__wb_closure_capture" && arg_nodes.size() == 2) {
          Sym *clo = lower_expr(arg_nodes[0], code, env, lctx);
          if (!clo) return nullptr;
          const syntax::SyntaxObj *in = arg_nodes[1];
          while (in && !in->is_terminal && in->children.size() == 1) in = in->children[0];
          long k = in ? std::strtol(in->text.c_str(), nullptr, 10) : 0;
          Sym *res = new_local(lctx);
          attach_loc(res, node);
          Code *send = if1_send(if1, code, 4, 1, sym_primitive, if1_make_symbol(if1, "index_object"), clo,
                                if1_const(if1, sym_int64, std::to_string(k + 1).c_str()), res);
          attach_loc(send, node, res);
          return record(res);
        }
        // `variable_box(x)`: the box that holds variable `x` (`make_box`), for
        // a language that frees memory to free it; 0 if it has none.
        if (fn_name == "__wb_variable_box" && arg_nodes.size() == 1) {
          const syntax::SyntaxObj *var = unwrap_ident_node(arg_nodes[0]);
          auto bound = var ? env.resolve(var->text, var->scopes) : std::nullopt;
          if (!var || !bound) {
            diag::emitf(diag::Severity::Error, "lower", syntax::range_of(node), "variable_box takes a local variable\n");
            return nullptr;
          }
          if (lctx.boxed_syms.count(*bound)) return record(*bound);
          return record(if1_const(if1, sym_int64, "0"));
        }
        if (fn_name == "__wb_variant_field" && arg_nodes.size() == 3) {
          Sym *scrut = lower_expr(arg_nodes[0], code, env, lctx);
          if (!scrut) return nullptr;
          std::string vname;
          const syntax::SyntaxObj *vn = arg_nodes[1];
          while (vn && !vn->is_terminal && vn->children.size() == 1) vn = vn->children[0];
          if (vn && vn->text.size() >= 2 && vn->text.front() == '"' && vn->text.back() == '"') {
            vname = vn->text.substr(1, vn->text.size() - 2);
          }
          const syntax::SyntaxObj *in = arg_nodes[2];
          while (in && !in->is_terminal && in->children.size() == 1) in = in->children[0];
          size_t fidx = in ? static_cast<size_t>(std::strtoull(in->text.c_str(), nullptr, 10)) : 0;
          const AdtVariant *v = lctx.prims ? lctx.prims->find_variant(vname) : nullptr;
          if (!v || fidx >= v->fields.size()) {
            diag::emitf(diag::Severity::Error, "adt", syntax::range_of(node), "invalid field index %zu for constructor '%s'\n", fidx, vname.c_str());
            return nullptr;
          }
          Sym *res = new_local(lctx);
          attach_loc(res, node);
          Code *fld_send = if1_send(if1, code, 4, 1, sym_operator, scrut, sym_period,
                                    if1_make_symbol(if1, v->fields[fidx].c_str()), res);
          attach_loc(fld_send, node, res);
          return record(res);
        }
        if (fn_name == "object_set_drop_fn" && arg_nodes.size() == 2) {
          Sym *obj = lower_expr(arg_nodes[0], code, env, lctx);
          Sym *drop_fn = lower_expr(arg_nodes[1], code, env, lctx);
          if (!obj || !drop_fn) return nullptr;
          // Attach `drop_fn` to `obj`'s runtime block; `_CG_wb_set_drop_fn`
          // returns an opaque non-constant int64 (always 0 at run time) so IFA
          // analyzes `drop_fn(obj)` with `obj`'s exact concrete type and emits
          // `drop_fn` with the right signature without invoking it here.
          Sym *flag = new_local(lctx);
          Code *set_send = if1_send(if1, code, 4, 1, sym_primitive,
                                    if1_make_symbol(if1, "__wb_set_drop_fn"), obj, drop_fn, flag);
          attach_loc(set_send, node, flag);
          Code *cond_code = nullptr;
          Sym *cond = new_local(lctx);
          Sym *zero = if1_const(if1, sym_int64, "0");
          if1_send(if1, &cond_code, 4, 1, sym_primitive, if1_make_symbol(if1, "wb_ne"), flag, zero,
                   cond);
          Code *then_code = nullptr;
          Sym *then_res = new_local(lctx);
          Code *call = if1_send1(if1, &then_code);
          attach_loc(call, node, then_res);
          if1_add_send_arg(if1, call, drop_fn);
          if1_add_send_arg(if1, call, obj);
          if1_add_send_result(if1, call, then_res);
          Sym *if_res = new_local(lctx);
          Code *if_node =
              if1_if(if1, code, cond_code, cond, then_code, then_res, nullptr, zero, if_res);
          attach_loc(if_node, node, if_res);
          return record(obj);
        }
        if (!env.resolve(fn_id->text, fn_id->scopes) && lctx.prims) {
          if (const AdtVariant *v = lctx.prims->find_variant(fn_name);
              v && v->visible_to(fn_id->scopes)) {
            auto vit = lctx.adt_variant_syms.find(v->name);
            if (vit != lctx.adt_variant_syms.end()) {
              std::vector<Sym *> arg_syms;
              arg_syms.reserve(arg_nodes.size());
              for (const syntax::SyntaxObj *an : arg_nodes) {
                Sym *as = lower_expr(an, code, env, lctx);
                if (!as) return nullptr;
                arg_syms.push_back(as);
              }
              Sym *obj = new_local(lctx);
              attach_loc(obj, node);
              if (v->fields.empty()) {
                // `Leaf()`: the variant's one object, as `Leaf` (W3).
                Code *mv = if1_move(if1, code, nullary_global(vit->second, v->name), obj);
                attach_loc(mv, node, obj);
                return record(obj);
              }
              Code *new_send = if1_send(if1, code, 3, 1, sym_primitive, sym_new, vit->second, obj);
              attach_loc(new_send, node, obj);
              {
                for (size_t i = 0; i < v->fields.size(); ++i) {
                  Sym *sres = new_local(lctx);
                  Code *set_send = if1_send(if1, code, 5, 1, sym_operator, obj, sym_setter,
                                            if1_make_symbol(if1, v->fields[i].c_str()), arg_syms[i],
                                            sres);
                  attach_loc(set_send, arg_nodes[i], sres);
                }
              }
              return record(obj);
            }
          }
        }
      }

      auto pit = lctx.resolved ? lctx.resolved->prim_calls.find(node->node_id)
                               : std::unordered_map<uint64_t, std::string>::const_iterator{};
      bool is_prim = (lctx.resolved && pit != lctx.resolved->prim_calls.end());
      if (is_prim && lctx.prims) {
        const PrimitiveHandler *h = lctx.prims->find(pit->second);
        if (h && h->arity >= 0 && arg_nodes.size() != static_cast<size_t>(h->arity)) {
          const syntax::SyntaxObj *fn_id =
              unwrap_ident_node(node->children[static_cast<size_t>(node->core.fn)]);
          diag::emitf(diag::Severity::Error, "lower", syntax::range_of(node),
                      "wrong number of arguments to '%s': expected %d, got %zu\n",
                      fn_id ? fn_id->text.c_str() : pit->second.c_str(), h->arity, arg_nodes.size());
          return nullptr;
        }
      }
      Sym *callee_sym = nullptr;
      if (!is_prim) {
        callee_sym =
            lower_expr(node->children[static_cast<size_t>(node->core.fn)], code, env, lctx);
        if (!callee_sym) return nullptr;
        if (auto ait = lctx.fn_arity.find(callee_sym);
            ait != lctx.fn_arity.end() && arg_nodes.size() != ait->second) {
          const syntax::SyntaxObj *fn_node = node->children[static_cast<size_t>(node->core.fn)];
          const syntax::SyntaxObj *fn_id = unwrap_ident_node(fn_node);
          std::string label = fn_id ? fn_id->text : "<fn>";
          diag::emitf(diag::Severity::Error, "lower", syntax::range_of(node),
                       "wrong number of arguments to '%s': expected %zu, "
                       "got %zu\n", label.c_str(), ait->second, arg_nodes.size());
          return nullptr;
        }
      }

      std::vector<Sym *> arg_syms;
      arg_syms.reserve(arg_nodes.size());
      for (const syntax::SyntaxObj *an : arg_nodes) {
        Sym *as = lower_expr(an, code, env, lctx);
        if (!as) return nullptr;
        probe_range(as, an, code, lctx);
        arg_syms.push_back(as);
      }

      Sym *res = new_local(lctx);
      attach_loc(res, node);
      Code *send = if1_send1(if1, code);
      attach_loc(send, node, res);
      if (is_prim) {
        Sym *prim_sym = if1_make_symbol(if1, pit->second.c_str());
        if1_add_send_arg(if1, send, sym_primitive);
        if1_add_send_arg(if1, send, prim_sym);
      } else {
        if1_add_send_arg(if1, send, callee_sym);
        if (auto rit = lctx.rec_self_caps.find(callee_sym); rit != lctx.rec_self_caps.end()) {
          for (const auto &rcap : rit->second) {
            if (auto rb = env.resolve(rcap.name, rcap.binder_scopes)) {
              if1_add_send_arg(if1, send, *rb);
            } else {
              diag::emitf(diag::Severity::Error, "lower", syntax::range_of(node),
                           "internal error: missing captured variable '%s' for "
                           "recursive call to '%s'\n", rcap.name.c_str(),
                           callee_sym->name ? callee_sym->name : "<fn>");
              return nullptr;
            }
          }
        }
      }
      for (Sym *as : arg_syms) {
        if1_add_send_arg(if1, send, as);
      }
      if1_add_send_result(if1, send, res);
      if (lctx.call_syms && !is_prim && node->node_id != 0) {
        CallLowerInfo cinfo;
        cinfo.call_node_id = node->node_id;
        for (const syntax::SyntaxObj *an : arg_nodes) {
          cinfo.arg_node_ids.push_back(an->node_id);
        }
        (*lctx.call_syms)[res] = std::move(cinfo);
      }
      return record(res);
    }

    case CoreFormKind::Lambda:
      return record(lower_lambda(node, code, env, lctx));

    case CoreFormKind::If: {
      Code *cond_code = nullptr;
      Code *then_code = nullptr;
      Code *else_code = nullptr;
      Sym *cond_sym =
          lower_expr(node->children[static_cast<size_t>(node->core.test)], &cond_code, env, lctx);
      cond_sym = name_literal_condition(
          cond_sym, &cond_code, node->children[static_cast<size_t>(node->core.test)], node, "if",
          lctx);
      Sym *then_sym =
          lower_expr(node->children[static_cast<size_t>(node->core.then_b)], &then_code, env, lctx);
      Sym *else_sym =
          lower_expr(node->children[static_cast<size_t>(node->core.else_b)], &else_code, env, lctx);
      if (!cond_sym || !then_sym || !else_sym) return nullptr;

      Sym *res = new_local(lctx);
      attach_loc(res, node);
      Code *if_c =
          if1_if(if1, code, cond_code, cond_sym, then_code, then_sym, else_code, else_sym, res);
      attach_loc(if_c, node, res);
      return record(res);
    }

    case CoreFormKind::Let: {
      const syntax::SyntaxObj *binder =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.bind)]);
      if (!binder) return nullptr;
      Sym *rhs = lower_expr(node->children[static_cast<size_t>(node->core.rhs)], code, env, lctx);
      if (!rhs) return nullptr;
      Sym *bound = rhs;
      if (lctx.resolved && lctx.resolved->is_boxed(binder)) {
        bound = make_box(rhs, binder, code, lctx);
      } else if (!rhs->is_fun ||
                 (lctx.resolved && lctx.resolved->assigned_binders.count(binder))) {
        bound = new_local(lctx, binder->text.c_str());
        attach_loc(bound, binder);
        Code *mv = if1_move(if1, code, rhs, bound);
        attach_loc(mv, binder, bound);
        if (auto ait = lctx.fn_arity.find(rhs); ait != lctx.fn_arity.end()) {
          lctx.fn_arity[bound] = ait->second;
        }
      }
      Env inner(&env);
      inner.bind(binder->text, binder->scopes, bound);
      note_binder(lctx, binder, bound);
      return record(
          lower_expr(node->children[static_cast<size_t>(node->core.body)], code, inner, lctx));
    }

    case CoreFormKind::LetRec: {
      const syntax::SyntaxObj *binder =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.bind)]);
      if (!binder) return nullptr;
      const syntax::SyntaxObj *rhs_node = node->children[static_cast<size_t>(node->core.rhs)];
      const syntax::SyntaxObj *lam_node = unwrap_lambda_node(rhs_node);
      Env inner(&env);
      if (lam_node) {
        std::string fn_name =
            "__wb_recfn_" + binder->text + "_" + std::to_string(++lctx.anon_counter);
        Sym *fn = new_Sym(fn_name.c_str());
        fn->is_fun = 1;
        inner.bind(binder->text, binder->scopes, fn);
        Sym *lam_val = lower_lambda(lam_node, code, inner, lctx, fn, binder);
        if (!lam_val) return nullptr;
        if (lam_val != fn) {
          inner.bind(binder->text, binder->scopes, lam_val);
        }
        note_binder(lctx, binder, lam_val);
      } else {
        Sym *bound = new_local(lctx, binder->text.c_str());
        attach_loc(bound, binder);
        const bool boxed = lctx.resolved && lctx.resolved->is_boxed(binder);
        if (boxed) lctx.boxed_syms.insert(bound);
        inner.bind(binder->text, binder->scopes, bound);
        note_binder(lctx, binder, bound);
        Sym *rhs = lower_expr(rhs_node, code, inner, lctx);
        if (!rhs) return nullptr;
        if (boxed) {
          Sym *box = make_box(rhs, binder, code, lctx);
          Code *mv = if1_move(if1, code, box, bound);
          attach_loc(mv, binder, bound);
        } else {
          Code *mv = if1_move(if1, code, rhs, bound);
          attach_loc(mv, binder, bound);
          if (auto ait = lctx.fn_arity.find(rhs); ait != lctx.fn_arity.end()) {
            lctx.fn_arity[bound] = ait->second;
          }
        }
      }
      return record(
          lower_expr(node->children[static_cast<size_t>(node->core.body)], code, inner, lctx));
    }

    case CoreFormKind::Seq: {
      std::vector<const syntax::SyntaxObj *> stmts;
      if (node->core.inner >= 0 && static_cast<size_t>(node->core.inner) < node->children.size()) {
        std::function<void(const syntax::SyntaxObj *)> gather = [&](const syntax::SyntaxObj *n) {
          if (!n || n->is_terminal) return;
          if (n->core.kind != CoreFormKind::None) {
            stmts.push_back(n);
            return;
          }
          for (const syntax::SyntaxObj *c : n->children) {
            if (c && c->is_terminal && c->text == ";") continue;
            gather(c);
          }
        };
        gather(node->children[static_cast<size_t>(node->core.inner)]);
      } else {
        for (const syntax::SyntaxObj *c : node->children) {
          if (c) stmts.push_back(c);
        }
      }

      // Pass 1: pre-allocate all `Define` symbols (functions and locals) so
      // mutual recursion and forward references resolve cleanly.
      Env inner(&env);
      struct DefSlot {
        const syntax::SyntaxObj *def_node = nullptr;
        const syntax::SyntaxObj *lam_node = nullptr;
        Sym *sym = nullptr;
      };
      std::vector<DefSlot> defs;
      for (const syntax::SyntaxObj *s : stmts) {
        const syntax::SyntaxObj *u = s;
        while (u && u->core.kind == CoreFormKind::PassThrough && u->children.size() == 1) {
          u = u->children[0];
        }
        if (u && u->core.kind == CoreFormKind::Define && u->core.bind >= 0 && u->core.rhs >= 0) {
          const syntax::SyntaxObj *binder =
              unwrap_ident_node(u->children[static_cast<size_t>(u->core.bind)]);
          if (!binder) return nullptr;
          const syntax::SyntaxObj *rhs_node = u->children[static_cast<size_t>(u->core.rhs)];
          const syntax::SyntaxObj *lam_node = unwrap_lambda_node(rhs_node);
          Sym *sym = nullptr;
          if (lam_node) {
            std::string fn_name =
                "__wb_deffn_" + binder->text + "_" + std::to_string(++lctx.anon_counter);
            sym = new_Sym(fn_name.c_str());
            sym->is_fun = 1;
          } else {
            sym = new_local(lctx, binder->text.c_str());
            if (lctx.resolved && lctx.resolved->is_boxed(binder)) {
              lctx.boxed_syms.insert(sym);
            }
          }
          attach_loc(sym, binder);
          inner.bind(binder->text, binder->scopes, sym);
          note_binder(lctx, binder, sym);
          defs.push_back(DefSlot{.def_node = u, .lam_node = lam_node, .sym = sym});
        }
      }

      // Compute per-`def` capture sets via a call-graph fixpoint within this Seq
      // block so capture-free siblings remain plain functions while mutually
      // recursive siblings that transitively reach a capture agree on hidden args.
      std::unordered_map<Sym *, size_t> sibling_defs;
      for (size_t di = 0; di < defs.size(); ++di) {
        if (defs[di].lam_node) sibling_defs[defs[di].sym] = di;
      }
      std::vector<std::vector<CapturedVar>> per_def_caps(defs.size());
      std::vector<std::unordered_set<Sym *>> per_def_seen(defs.size());
      std::vector<std::unordered_set<size_t>> per_def_calls(defs.size());
      for (size_t di = 0; di < defs.size(); ++di) {
        const DefSlot &slot = defs[di];
        if (!slot.lam_node) continue;
        std::vector<const syntax::SyntaxObj *> pnodes;
        collect_params(slot.lam_node->children[static_cast<size_t>(slot.lam_node->core.bind)],
                       pnodes);
        const syntax::SyntaxObj *bnode =
            slot.lam_node->children[static_cast<size_t>(slot.lam_node->core.body)];
        std::unordered_set<uint64_t> local_b;
        for (const syntax::SyntaxObj *pn : pnodes) local_b.insert(pn->node_id);
        collect_local_binder_ids(bnode, local_b);
        if (!collect_free_captures(bnode, inner, lctx, local_b, per_def_caps[di], per_def_seen[di],
                                   &sibling_defs, &per_def_calls[di])) {
          return nullptr;
        }
      }
      bool changed = true;
      while (changed) {
        changed = false;
        for (size_t di = 0; di < defs.size(); ++di) {
          if (!defs[di].lam_node) continue;
          for (size_t dj : per_def_calls[di]) {
            for (const auto &cap : per_def_caps[dj]) {
              if (per_def_seen[di].insert(cap.outer_sym).second) {
                per_def_caps[di].push_back(cap);
                changed = true;
              }
            }
          }
        }
      }
      for (size_t di = 0; di < defs.size(); ++di) {
        if (defs[di].lam_node && !per_def_caps[di].empty()) {
          lctx.rec_self_caps[defs[di].sym] = per_def_caps[di];
        }
      }

      // Pass 2a: lower all non-lambda `def` initializers first so closures in
      // Pass 2b capture already-initialized locals (e.g. `def secret = 1;`).
      // `import_alias` bindings are lowered here too, in statement order (an
      // imported module's statements precede its importer's), so an importer's
      // `def v = imported_f(1);` sees the alias initialized -- except an alias
      // of a capturing lambda, which must copy the closure lowered in Pass 2b.
      std::vector<Sym *> lowered_lam_vals(defs.size(), nullptr);
      std::unordered_map<Sym *, Sym *> raw_to_lowered_lam;
      auto lower_def_lambda = [&](size_t di) -> bool {
        const DefSlot &slot = defs[di];
        const syntax::SyntaxObj *binder = unwrap_ident_node(
            slot.def_node->children[static_cast<size_t>(slot.def_node->core.bind)]);
        Sym *lam_val = lower_lambda(slot.lam_node, code, inner, lctx, slot.sym, binder,
                                    per_def_caps[di].empty() ? nullptr : &per_def_caps[di]);
        if (!lam_val) {
          for (const DefSlot &ds : defs) {
            if (ds.lam_node) lctx.rec_self_caps.erase(ds.sym);
          }
          return false;
        }
        lowered_lam_vals[di] = lam_val;
        raw_to_lowered_lam[slot.sym] = lam_val;
        return true;
      };
      std::unordered_map<Sym *, size_t> def_index;
      for (size_t di = 0; di < defs.size(); ++di) def_index[defs[di].sym] = di;
      std::vector<bool> alias_lowered_early(defs.size(), false);
      std::vector<bool> deferred_val_def(defs.size(), false);
      for (size_t di = 0; di < defs.size(); ++di) {
        const DefSlot &slot = defs[di];
        if (slot.lam_node) continue;
        if (slot.def_node->symbol == "import_alias") {
          const syntax::SyntaxObj *target_id = unwrap_ident_node(
              slot.def_node->children[static_cast<size_t>(slot.def_node->core.rhs)]);
          auto target = target_id ? inner.resolve(target_id->text, target_id->scopes)
                                  : std::nullopt;
          if (!target) continue;  // reported when lowered in Pass 2b
          std::optional<size_t> arity;
          if (auto ti = def_index.find(*target); ti != def_index.end()) {
            const DefSlot &tslot = defs[ti->second];
            if (tslot.lam_node) {
              if (!per_def_caps[ti->second].empty() && !lowered_lam_vals[ti->second]) {
                // A capturing lambda can be lowered here, ahead of Pass 2b,
                // only if every def it captures is already initialized.
                bool caps_ready = true;
                for (const auto &cap : per_def_caps[ti->second]) {
                  auto ci = def_index.find(cap.outer_sym);
                  if (ci == def_index.end()) continue;  // bound outside this block
                  const DefSlot &cslot = defs[ci->second];
                  if (ci->second >= di || cslot.lam_node ||
                      (cslot.def_node->symbol == "import_alias" &&
                       !alias_lowered_early[ci->second])) {
                    caps_ready = false;
                    break;
                  }
                }
                if (!caps_ready) continue;
                if (!lower_def_lambda(ti->second)) return nullptr;
              }
              std::vector<const syntax::SyntaxObj *> pnodes;
              collect_params(
                  tslot.lam_node->children[static_cast<size_t>(tslot.lam_node->core.bind)],
                  pnodes);
              arity = pnodes.size();
            } else if (tslot.def_node->symbol == "import_alias" &&
                       !alias_lowered_early[ti->second]) {
              continue;
            }
          }
          Sym *rhs_val = lower_expr(
              slot.def_node->children[static_cast<size_t>(slot.def_node->core.rhs)], code, inner,
              lctx);
          if (!rhs_val) return nullptr;
          if (auto lit = raw_to_lowered_lam.find(rhs_val); lit != raw_to_lowered_lam.end()) {
            rhs_val = lit->second;
          }
          Code *mv = if1_move(if1, code, rhs_val, slot.sym);
          attach_loc(mv, slot.def_node, slot.sym);
          if (arity) {
            lctx.fn_arity[slot.sym] = *arity;
          } else if (auto ait = lctx.fn_arity.find(*target); ait != lctx.fn_arity.end()) {
            lctx.fn_arity[slot.sym] = ait->second;
          }
          alias_lowered_early[di] = true;
          continue;
        }
        // Defer a bare-ident `def g = f` whose target is a capturing sibling
        // lambda not yet lowered in Pass 2b, so `g` receives `f`'s closure
        // rather than `f`'s raw un-closed function symbol.
        if (const syntax::SyntaxObj *rhs_id = unwrap_ident_node(
                slot.def_node->children[static_cast<size_t>(slot.def_node->core.rhs)])) {
          if (auto target = inner.resolve(rhs_id->text, rhs_id->scopes)) {
            if (auto ti = def_index.find(*target);
                ti != def_index.end() && defs[ti->second].lam_node &&
                !per_def_caps[ti->second].empty() && !lowered_lam_vals[ti->second]) {
              deferred_val_def[di] = true;
              continue;
            }
          }
        }
        const syntax::SyntaxObj *binder =
            unwrap_ident_node(slot.def_node->children[static_cast<size_t>(slot.def_node->core.bind)]);
        Sym *rhs_val = lower_expr(
            slot.def_node->children[static_cast<size_t>(slot.def_node->core.rhs)], code, inner,
            lctx);
        if (!rhs_val) return nullptr;
        if (auto lit = raw_to_lowered_lam.find(rhs_val); lit != raw_to_lowered_lam.end()) {
          rhs_val = lit->second;
        }
        if (lctx.resolved && lctx.resolved->is_boxed(binder)) {
          Sym *box = make_box(rhs_val, slot.def_node, code, lctx);
          Code *mv = if1_move(if1, code, box, slot.sym);
          attach_loc(mv, slot.def_node, slot.sym);
          lctx.boxed_syms.insert(slot.sym);
        } else {
          Code *mv = if1_move(if1, code, rhs_val, slot.sym);
          attach_loc(mv, slot.def_node, slot.sym);
          if (auto ait = lctx.fn_arity.find(rhs_val); ait != lctx.fn_arity.end()) {
            lctx.fn_arity[slot.sym] = ait->second;
          }
        }
      }

      // Pass 2b: lower all `def` lambda bodies and `import_alias` bindings in order
      // (imported modules precede their importers, so exported closures are lowered
      // before an importer's `import_alias` copies them into the importer's scope).
      for (size_t di = 0; di < defs.size(); ++di) {
        const DefSlot &slot = defs[di];
        if (slot.lam_node) {
          if (!lowered_lam_vals[di] && !lower_def_lambda(di)) return nullptr;
        } else if (slot.def_node->symbol == "import_alias" && !alias_lowered_early[di]) {
          Sym *rhs_val = lower_expr(
              slot.def_node->children[static_cast<size_t>(slot.def_node->core.rhs)], code, inner,
              lctx);
          if (!rhs_val) return nullptr;
          if (auto lit = raw_to_lowered_lam.find(rhs_val); lit != raw_to_lowered_lam.end()) {
            rhs_val = lit->second;
          }
          Code *mv = if1_move(if1, code, rhs_val, slot.sym);
          attach_loc(mv, slot.def_node, slot.sym);
          if (auto ait = lctx.fn_arity.find(rhs_val); ait != lctx.fn_arity.end()) {
            lctx.fn_arity[slot.sym] = ait->second;
          }
        }
      }
      for (size_t di = 0; di < defs.size(); ++di) {
        if (!deferred_val_def[di]) continue;
        const DefSlot &slot = defs[di];
        const syntax::SyntaxObj *binder =
            unwrap_ident_node(slot.def_node->children[static_cast<size_t>(slot.def_node->core.bind)]);
        Sym *rhs_val = lower_expr(
            slot.def_node->children[static_cast<size_t>(slot.def_node->core.rhs)], code, inner,
            lctx);
        if (!rhs_val) return nullptr;
        if (auto lit = raw_to_lowered_lam.find(rhs_val); lit != raw_to_lowered_lam.end()) {
          rhs_val = lit->second;
        }
        if (lctx.resolved && lctx.resolved->is_boxed(binder)) {
          Sym *box = make_box(rhs_val, slot.def_node, code, lctx);
          Code *mv = if1_move(if1, code, box, slot.sym);
          attach_loc(mv, slot.def_node, slot.sym);
        } else {
          Code *mv = if1_move(if1, code, rhs_val, slot.sym);
          attach_loc(mv, slot.def_node, slot.sym);
          if (auto ait = lctx.fn_arity.find(rhs_val); ait != lctx.fn_arity.end()) {
            lctx.fn_arity[slot.sym] = ait->second;
          }
        }
      }
      for (const DefSlot &slot : defs) {
        if (slot.lam_node) lctx.rec_self_caps.erase(slot.sym);
      }
      for (size_t di = 0; di < defs.size(); ++di) {
        const DefSlot &slot = defs[di];
        if (!slot.lam_node || !lowered_lam_vals[di] || lowered_lam_vals[di] == slot.sym) continue;
        const syntax::SyntaxObj *binder =
            unwrap_ident_node(slot.def_node->children[static_cast<size_t>(slot.def_node->core.bind)]);
        if (binder) inner.bind(binder->text, binder->scopes, lowered_lam_vals[di]);
        note_binder(lctx, binder, lowered_lam_vals[di]);
      }

      // Pass 2c: lower remaining expression statements in order.
      size_t def_idx = 0;
      Sym *last_val = nullptr;
      for (const syntax::SyntaxObj *s : stmts) {
        const syntax::SyntaxObj *u = s;
        while (u && u->core.kind == CoreFormKind::PassThrough && u->children.size() == 1) {
          u = u->children[0];
        }
        if (u && u->core.kind == CoreFormKind::Define) {
          size_t cur_idx = def_idx++;
          const DefSlot &slot = defs[cur_idx];
          last_val = slot.lam_node ? lowered_lam_vals[cur_idx] : slot.sym;
        } else {
          last_val = lower_expr(u, code, inner, lctx);
          if (!last_val) return nullptr;
        }
      }
      return record(last_val ? last_val : if1_const(if1, sym_int64, "0"));
    }

    case CoreFormKind::Assign: {
      const syntax::SyntaxObj *id =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.lhs)]);
      if (!id) return nullptr;
      auto bound = env.resolve(id->text, id->scopes);
      if (!bound) {
        {
          diag::Builder b(diag::Severity::Error, "resolve", syntax::range_of(id));
          b.printf("unbound identifier '%s'",
                     id->text.c_str());
          print_origin_suffix(b, id);
        }
        return nullptr;
      }
      Sym *rhs = lower_expr(node->children[static_cast<size_t>(node->core.rhs)], code, env, lctx);
      if (!rhs) return nullptr;
      if (lctx.boxed_syms.count(*bound)) {
        box_write(*bound, rhs, node, code, lctx);
      } else if (rhs != *bound) {  // `x = x` moves nothing
        Code *mv = if1_move(if1, code, rhs, *bound);
        attach_loc(mv, node, *bound);
      }
      return record(rhs);
    }

    case CoreFormKind::SetField: {
      Sym *obj = lower_expr(node->children[static_cast<size_t>(node->core.obj)], code, env, lctx);
      if (!obj) return nullptr;
      const syntax::SyntaxObj *fld =
          unwrap_ident_node(node->children[static_cast<size_t>(node->core.field)]);
      if (!fld) return nullptr;
      Sym *val = lower_expr(node->children[static_cast<size_t>(node->core.rhs)], code, env, lctx);
      if (!val) return nullptr;
      Sym *res = new_local(lctx);
      attach_loc(res, fld);
      Code *set_send = if1_send(if1, code, 5, 1, sym_operator, obj, sym_setter,
                                if1_make_symbol(if1, fld->text.c_str()), val, res);
      attach_loc(set_send, fld, res);
      // Step 18 W1: the field's name node is the store (its effects: a
      // write); the form's value is the value stored.
      if (lctx.node_syms && fld->node_id != 0) (*lctx.node_syms)[fld->node_id] = res;
      return record(val);
    }

    case CoreFormKind::While: {
      Label *cont = if1_alloc_label(if1);
      Label *brk = if1_alloc_label(if1);
      Code *cond_code = nullptr;
      Sym *cond_sym =
          lower_expr(node->children[static_cast<size_t>(node->core.test)], &cond_code, env, lctx);
      cond_sym = name_literal_condition(
          cond_sym, &cond_code, node->children[static_cast<size_t>(node->core.test)], node,
          "while", lctx);
      if (!cond_sym) return nullptr;
      Code *body_code = nullptr;
      Sym *body_sym =
          lower_expr(node->children[static_cast<size_t>(node->core.body)], &body_code, env, lctx);
      if (!body_sym) return nullptr;
      Code *lp = if1_loop(if1, code, cont, brk, cond_sym, nullptr, cond_code, nullptr, body_code);
      attach_loc(lp, node);
      return record(if1_const(if1, sym_int64, "0"));
    }

    case CoreFormKind::Define:
    case CoreFormKind::UsingSyntax:
    case CoreFormKind::Amb:
      return nullptr;

    case CoreFormKind::None:
      break;
  }

  // Fallback for direct terminal nodes (e.g. unhygienic_ident spliced into templates).
  if (node->is_terminal) {
    const auto &tok = node->text;
    if (tok.size() >= 2 && tok.front() == '"' && tok.back() == '"') {
      std::string unquoted(tok.substr(1, tok.size() - 2));
      return record(if1_const(if1, sym_string, unquoted.c_str(), nullptr, nullptr,
                              static_cast<int>(unquoted.size())));
    }
    if (!tok.empty() && tok[0] >= '0' && tok[0] <= '9') {
      return record(if1_const(if1, sym_int64, tok.c_str()));
    }
    if (auto bound = env.resolve(tok, node->scopes)) {
      if (lctx.boxed_syms.count(*bound)) {
        return record(unbox_read(*bound, node, code, lctx));
      }
      return record(*bound);
    }
    {
      diag::Builder b(diag::Severity::Error, "resolve", syntax::range_of(node));
      b.printf("unbound identifier '%s'",
                 tok.c_str());
      print_origin_suffix(b, node);
    }
    return nullptr;
  }

  // Unwrap untagged single-child non-terminal (e.g. `program -> expr`).
  if (node->children.size() == 1 && !node->children[0]->is_terminal) {
    return record(lower_expr(node->children[0], code, env, lctx));
  }

  {
    diag::Builder b(diag::Severity::Error, "lower", syntax::range_of(node));
    b.printf("unsupported SyntaxObj '%s' with %zu children", node->symbol.c_str(), node->children.size());
    print_origin_suffix(b, node);
  }
  return nullptr;
}


}  // namespace langwb::ifa_bridge
