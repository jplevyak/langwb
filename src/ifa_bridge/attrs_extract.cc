#include "ifa_bridge/bridge_internal.h"

#include <algorithm>
#include <cstring>
#include <set>

namespace langwb::ifa_bridge {

// Step 17 M2 (W6): the parameter modes of the function written at node
// `fn_at`, each contour's (IFA's clones of a function are Funs of their
// own, written at the same node: they are its contours too).
void add_function_param_modes(NodeAttr &attr, const syntax::SyntaxObj *fn_at) {
  std::vector<EntrySet *> family;
  for (Fun *h : pdb->fa->funs) {
    if (h && h->sym && ast_node(h->sym->ast) == fn_at) {
      for (EntrySet *es : h->ess) if (es) family.push_back(es);
    }
  }
  int ci = 0;
  for (EntrySet *es : family) {
    Fun *g = es->fun;
    auto mit = ifa_session().param_modes.find(es);
    if (mit == ifa_session().param_modes.end()) continue;
    // Position 0 is the function itself; the parameters follow.
    for (size_t i = 1; i < mit->second.size(); ++i) {
      const ParamModeInfo &pm = mit->second[i];
      ParamModeAttr pa;
      pa.contour = ci;
      pa.param = static_cast<int>(i) - 1;
      Var *fv = g->args.get(g->positional_arg_positions[static_cast<int>(i)]);
      pa.name = fv && fv->sym && fv->sym->name ? display_names_in(fv->sym->name) : "?";
      pa.mode = pm.mode;
      pa.returns = pm.returns;
      pa.reason = display_names_in(pm.reason);
      // Step 17 M5: a read parameter whose borrow is the result.
      if (pa.reason.empty() && pm.returns_borrow)
        pa.reason = pm.returns_borrow & 2 ? "returns a mutable borrow of it" : "returns a borrow of it";
      pa.site = pm.site;
      pa.owned = pm.owned;
      attr.param_modes.push_back(std::move(pa));
    }
    ++ci;
  }
  if (ci > 0) attr.fn_reached = true;
}


SymIndex build_sym_index(FA *fa) {
  SymIndex idx;
  if (!fa) return idx;
  for (Fun *f : fa->funs) {
    if (!f) continue;
    for (PNode *pn : f->fa_all_PNodes) {
      if (!pn) continue;
      for (int i = 0; i < pn->lvals.n; ++i) {
        if (pn->lvals[i] && pn->lvals[i]->sym) {
          idx[pn->lvals[i]->sym].push_back({pn->lvals[i], pn, f, true});
        }
      }
      for (int i = 0; i < pn->rvals.n; ++i) {
        if (pn->rvals[i] && pn->rvals[i]->sym) {
          idx[pn->rvals[i]->sym].push_back({pn->rvals[i], pn, f, false});
        }
      }
    }
  }
  return idx;
}

NodeAttr extract_sym_attr(Sym *s, Fun *top, const RecordFieldMap *record_fields,
                          const SymIndex *sym_idx) {
  NodeAttr attr;
  if (!s) return attr;
  attr.analyzed = true;

  if (s->is_constant && s->imm.const_kind == IF1_NUM_KIND_INT) {
    bool is_bool = (s->type == sym_bool);
    int64_t val = is_bool ? (s->imm.v_bool ? 1 : 0) : s->imm.v_int64;
    std::string tname = is_bool ? "bool" : "int64";
    attr.is_monomorphic = true;
    attr.has_const_i64 = true;
    attr.const_i64 = val;
    attr.type_names.push_back(tname);
    attr.contour_count = 1;
    ContourAttr ca;
    ca.is_monomorphic = true;
    ca.has_const_i64 = true;
    ca.const_i64 = val;
    ca.type_names.push_back(std::move(tname));
    attr.contours.push_back(std::move(ca));
    return attr;
  }
  if (double f = 0; imm_const_f64(s, &f)) {
    attr.is_monomorphic = true;
    attr.has_const_f64 = true;
    attr.const_f64 = f;
    attr.type_names.push_back("float64");
    attr.contour_count = 1;
    ContourAttr ca;
    ca.is_monomorphic = true;
    ca.has_const_f64 = true;
    ca.const_f64 = f;
    ca.type_names.push_back("float64");
    attr.contours.push_back(std::move(ca));
    return attr;
  }

  if (!top) return attr;

  std::set<std::string> types;
  std::map<std::string, int> type_arity;  // Step 17 M1: a record type's field count
  std::vector<std::string> fields;
  std::set<std::string> seen_fields;
  std::map<std::string, std::pair<bool, int64_t>> field_consts;  // name -> (constant?, value)
  bool saw_any_value = false;
  bool all_same_const = true;
  int64_t common_const = 0;
  // float64 constants, the same way (Step 16, M0): 0 none seen, 1 one
  // value, 2 different values or a non-constant.
  int fstate = 0;
  double common_f = 0.0;
  auto note_f = [](int &state, double &val, bool is_const, double f) {
    if (state == 2) return;
    if (!is_const) state = 2;
    else if (state == 0) { state = 1; val = f; }
    else if (val != f) state = 2;
  };

  // Deduplicate repeated Var* / (Fun*, EntrySet*) observations across PNodes.
  std::set<Var *> seen_vars;
  std::vector<std::pair<EntrySet *, CreationSet *>> record_vals;  // Step 18 W1: the records it may be, by contour
  std::unordered_map<EntrySet *, size_t> es_slot;
  std::set<std::string> targets;  // Step 14 A1
  bool any_pure_call = false, any_impure_call = false;  // Step 14 A4
  struct ContourAccum {
    const void *id = nullptr;
    bool impure_call = false;
    std::vector<int> arg_modes;  // Step 17 M0
    std::vector<std::string> arg_mode_reasons;
    std::vector<const syntax::SyntaxObj *> arg_mode_sites;
    std::vector<int> arg_result_borrows;
    bool live = false;
    std::set<std::string> targets;
    bool saw_value = false;
    bool has_const = false;
    bool all_same_const = true;
    int64_t const_val = 0;
    int fstate = 0;
    double fval = 0.0;
    std::set<std::string> types;
    std::vector<std::string> fields;
    std::set<std::string> seen_fields;
  };
  std::vector<ContourAccum> contour_accums;
  std::set<Fun *> fn_vals;  // the functions the node's value may be
  int fn_captures = -1;      // a closure's captured values (FO-29)
  std::set<std::string> closure_types;  // `closure:<function>` (FO-40)

  auto collect_record_fields_into = [&](Sym *ty, std::vector<std::string> &dst,
                                        std::set<std::string> &seen) {
    if (!ty || ty->type_kind != Type_RECORD) return;
    size_t before = dst.size();
    for (int i = 0; i < ty->has.n; ++i) {
      if (ty->has[i] && ty->has[i]->name && seen.insert(ty->has[i]->name).second) {
        dst.emplace_back(ty->has[i]->name);
      }
    }
    // Cloned records may have unread fields pruned from `ty->has`; fall back
    // to the original lowered record field list recorded during lowering.
    if (dst.size() == before && ty->name && record_fields) {
      if (auto it = record_fields->find(ty->name); it != record_fields->end()) {
        for (const auto &fn : it->second) {
          if (seen.insert(fn).second) dst.push_back(fn);
        }
      }
    }
  };

  auto inspect_var = [&](Var *v, Fun *owner_fun) {
    if (!v || !seen_vars.insert(v).second) return;
    if (v->type) {
      if (v->type->name) types.insert(v->type->name);
      collect_record_fields_into(v->type, fields, seen_fields);
    }
    bool saw_av = false;
    for (EntrySet *es : owner_fun->ess) {
      size_t slot = 0;
      if (es) {
        auto [it, inserted] = es_slot.emplace(es, contour_accums.size());
        if (inserted) contour_accums.emplace_back();
        slot = it->second;
        contour_accums[slot].id = es;
      } else {
        slot = contour_accums.size();
        contour_accums.emplace_back();
        continue;
      }
      AVar *av = make_AVar(v, es);
      if (!av) continue;
      // What the value may be: its type, and the closures made here that
      // nothing called (IFA removes them from the program; a query still
      // sees them: `analysis_type_name` is "closure", and which function).
      std::vector<CreationSet *> vals;
      if (av->out)
        for (CreationSet *cs : *av->out) vals.push_back(cs);
      if (av->unused_closures)
        for (CreationSet *cs : *av->unused_closures) vals.push_back(cs);
      if (vals.empty()) continue;
      saw_av = true;
      saw_any_value = true;
      for (CreationSet *cs : vals)
        if (is_record_cs(cs)) record_vals.push_back({es, cs});  // Step 18 W1
      for (CreationSet *cs : vals) {
        if (cs && cs->sym && cs->sym->fun) {
          fn_vals.insert(cs->sym->fun);  // Step 17 M2 (W6)
          fn_captures = std::max(fn_captures, 0);
        }
        // A closure that captures is a partial application: its first slot
        // is the function (Step 17 M3).
        if (cs && cs->sym == sym_closure && cs->vars.n > 0 && cs->vars[0] && cs->vars[0]->out) {
          fn_captures = std::max(fn_captures, cs->vars.n - 1);
          bool named = false;
          for (CreationSet *f : *cs->vars[0]->out) {
            if (f && f->sym && f->sym->fun) fn_vals.insert(f->sym->fun);
            if (!named && f && f->sym && f->sym->fun) {
              named = true;
              closure_types.insert(std::string("closure:") +
                                   (f->sym->fun->sym && f->sym->fun->sym->name ? f->sym->fun->sym->name : "?"));
            }
          }
        }
      }
      auto &ca = contour_accums[slot];
      // IFA's `live` is "needed at run time": a value folded to a constant,
      // or a function value (a known closure), is not, even when it is
      // used. Liveness can't tell those from unused ones, so they count
      // as live, conservatively (Step 14 A2).
      attr.live_known = true;
      CreationSet *only = vals.size() == 1 ? vals[0] : nullptr;
      bool folded = only && only->sym && (only->sym->is_constant || only->sym->is_fun);
      if (av->live || folded) {
        attr.live = true;
        ca.live = true;
      }
      // A call's result: the functions this contour's call reaches. By
      // Sym: an IFA clone's edges may keep the original's PNode (and Var).
      // Only for a value a (non-primitive) send defines.
      const bool is_call = v->def && v->def->code && v->def->code->kind == Code_SEND && !v->def->prim;
      // Purity (Step 14 A4): a call is pure in this contour when every
      // function it reaches is; a primitive's call when it is functional.
      const bool is_prim_call = v->def && v->def->code && v->def->code->kind == Code_SEND &&
                                v->def->prim && v->def->prim->index == P_prim_primitive;
      if (is_prim_call) {
        if (prim_call_is_pure(v->def->code)) any_pure_call = true;
        else {
          any_impure_call = true;
          ca.impure_call = true;
        }
      }
      if (is_call) for (AEdge *e : es->out_edges) {
        if (!e || !e->pnode || e->pnode->lvals.n == 0 || !e->pnode->lvals[0] ||
            e->pnode->lvals[0]->sym != v->sym) {
          continue;
        }
        if (!e->to || !e->to->fun || !e->to->fun->sym || !e->to->fun->sym->name) continue;
        ca.targets.insert(e->to->fun->sym->name);
        targets.insert(e->to->fun->sym->name);
        // Step 17 M0: the callee contour's parameter modes, by the call's
        // argument index (the call's rvals are the function, then the args).
        if (auto mit = ifa_session().param_modes.find(e->to); mit != ifa_session().param_modes.end()) {
          Fun *g = e->to->fun;
          for (int i = 0; i < g->positional_arg_positions.n && static_cast<size_t>(i) < mit->second.size(); ++i) {
            AVar *a = e->args.get(g->positional_arg_positions[i]);
            if (!a || !a->var) continue;
            // By Var; in an IFA clone the edge keeps the original's PNode
            // while the AVar names the clone's Var, so then by position
            // (the call's operands line up with the callee's positions).
            int j = -1;
            for (int r = 1; r < e->pnode->rvals.n; ++r) if (e->pnode->rvals[r] == a->var) j = r;
            if (j < 0 && i > 0 && e->pnode->rvals.n == g->positional_arg_positions.n) j = i;
            if (j > 0) {
              const auto &pm = mit->second[static_cast<size_t>(i)];
              auto note = [&](std::vector<int> &modes, std::vector<std::string> &why,
                              std::vector<const syntax::SyntaxObj *> &sites) {
                const size_t k = static_cast<size_t>(j - 1);
                if (modes.size() <= k) {
                  modes.resize(k + 1, -1);
                  why.resize(k + 1);
                  sites.resize(k + 1, nullptr);
                }
                if (pm.mode > modes[k]) {
                  modes[k] = pm.mode;
                  why[k] = pm.reason.empty() ? std::string() : display_names_in(fun_shown(g, false) + " " + pm.reason);
                  sites[k] = pm.site;
                }
              };
              note(ca.arg_modes, ca.arg_mode_reasons, ca.arg_mode_sites);
              note(attr.arg_modes, attr.arg_mode_reasons, attr.arg_mode_sites);
              auto note_borrow = [&](std::vector<int> &rb) {
                const size_t k = static_cast<size_t>(j - 1);
                if (rb.size() <= k) rb.resize(k + 1, 0);
                rb[k] |= pm.returns_borrow;
              };
              note_borrow(ca.arg_result_borrows);
              note_borrow(attr.arg_result_borrows);
            }
          }
        }
        if (ifa_session().impure_funs.count(e->to->fun)) {
          ca.impure_call = true;
          any_impure_call = true;
        } else {
          any_pure_call = true;
        }
      }
      if (!ca.saw_value) {
        ca.saw_value = true;
        attr.contour_count++;
      }
      {
        double f = 0;
        bool fc = try_get_const_f64(av, &f);
        note_f(ca.fstate, ca.fval, fc, f);
        note_f(fstate, common_f, fc, f);
      }
      int64_t c = 0;
      bool bval = false;
      bool has_int_or_bool = try_get_const_i64(av, &c);
      if (!has_int_or_bool && try_get_const_bool(av, &bval)) {
        c = bval ? 1 : 0;
        has_int_or_bool = true;
      }
      if (has_int_or_bool) {
        if (!ca.has_const) {
          ca.const_val = c;
          ca.has_const = true;
        } else if (ca.const_val != c) {
          ca.all_same_const = false;
        }
        if (!attr.has_const_i64) {
          common_const = c;
          attr.has_const_i64 = true;
        } else if (common_const != c) {
          all_same_const = false;
        }
      } else {
        ca.all_same_const = false;
        all_same_const = false;
      }
      for (CreationSet *cs : vals) {
        // Field constants (Step 16 M3): one constant per field name, across
        // every record this value may be.
        if (cs) {
          for (int k = 0; k < cs->vars.n; ++k) {
            AVar *fv = cs->vars[k];
            if (!fv || !fv->var || !fv->var->sym || !fv->var->sym->name) continue;
            std::string fname = fv->var->sym->name;
            int64_t fc = 0;
            bool is_c = try_get_const_i64(fv, &fc);
            auto it = field_consts.find(fname);
            if (it == field_consts.end()) {
              field_consts.emplace(fname, std::make_pair(is_c, fc));
            } else if (!is_c || it->second.second != fc) {
              it->second.first = false;
            }
          }
        }
        if (cs && cs->sym) {
          collect_record_fields_into(cs->sym, fields, seen_fields);
          collect_record_fields_into(cs->sym->type, fields, seen_fields);
          collect_record_fields_into(cs->sym, ca.fields, ca.seen_fields);
          collect_record_fields_into(cs->sym->type, ca.fields, ca.seen_fields);
          Sym *ts = (cs->sym->type && cs->sym->type->name) ? cs->sym->type : cs->sym;
          if (ts->name) {
            types.insert(ts->name);
            ca.types.insert(ts->name);
            if (ts->type_kind == Type_RECORD && !type_arity.count(ts->name)) {
              int n = 0;
              for (int k = 0; k < ts->has.n; ++k) {
                if (ts->has[k] && !(ts->has[k]->name && std::string_view(ts->has[k]->name) == "_tag")) ++n;
              }
              type_arity[ts->name] = n;
            }
          }
        }
      }
    }
    if (!saw_av && v->type) {
      saw_any_value = true;
      {
        double f = 0;
        bool fc = imm_const_f64(v->type, &f);
        note_f(fstate, common_f, fc, f);
      }
      if (v->type->is_constant && v->type->imm.const_kind == IF1_NUM_KIND_INT) {
        if (!attr.has_const_i64) {
          common_const = v->type->imm.v_int64;
          attr.has_const_i64 = true;
        } else if (common_const != v->type->imm.v_int64) {
          all_same_const = false;
        }
      } else {
        all_same_const = false;
      }
    }
  };

  // Search across all Funs (so attributes inside closures are also captured).
  std::vector<std::pair<PNode *, Fun *>> def_pnodes;  // Step 18 W1
  if (sym_idx) {
    if (auto it = sym_idx->find(s); it != sym_idx->end()) {
      for (const SymOccurrence &occ : it->second) {
        inspect_var(occ.var, occ.fun);
        if (occ.is_def) def_pnodes.push_back({occ.pn, occ.fun});
      }
    }
  } else {
    for (Fun *f : pdb->fa->funs) {
      if (!f) continue;
      for (PNode *pn : f->fa_all_PNodes) {
        if (!pn) continue;
        for (int i = 0; i < pn->lvals.n; ++i) {
          if (pn->lvals[i] && pn->lvals[i]->sym == s) {
            inspect_var(pn->lvals[i], f);
            def_pnodes.push_back({pn, f});
          }
        }
        for (int i = 0; i < pn->rvals.n; ++i) {
          if (pn->rvals[i] && pn->rvals[i]->sym == s) inspect_var(pn->rvals[i], f);
        }
      }
    }
  }

  // Step 17 M2 (W6): a function's parameter modes, each contour's, for
  // hover and the explorer. Only for a node that is one function.
  // IFA's clones of a function are Funs of their own, written at the same
  // node: they are its contours too.
  // (A name of a function is that function's own symbol. Where only closures
  // call it, no value above says so: FV-85.)
  if (fn_vals.empty() && s->is_fun && s->fun && s->fun->ess.n) {
    fn_vals.insert(s->fun);
    fn_captures = std::max(fn_captures, 0);
  }
  const syntax::SyntaxObj *fn_at = nullptr;
  bool one_fn = !fn_vals.empty();
  for (Fun *g : fn_vals) {
    const syntax::SyntaxObj *at = g->sym ? ast_node(g->sym->ast) : nullptr;
    if (!at || (fn_at && at != fn_at)) one_fn = false;
    fn_at = at;
  }
  if (one_fn) {
    Fun *g = *fn_vals.begin();
    attr.fn_name = fun_shown(g, false);
    attr.fn_captures = fn_captures;
    attr.fn_id = fun_origin_id(g);
    add_function_param_modes(attr, fn_at);
    // Step 18 W6: what calling a task (a root) reads and writes, over its
    // contours.
    std::map<CreationSet *, EsEffect> fx;
    if (is_analysis_root(fn_at))
    for (Fun *h : fn_vals)
      for (EntrySet *es : h->ess) {
        auto it = ifa_session().es_total.find(es);
        if (it == ifa_session().es_total.end()) continue;
        for (auto &[cs, ce] : it->second) {
          EsEffect &x = fx[cs];
          if (ce.read && !x.read) x.read = ce.read;
          else if (ce.tagged && !x.read) x.read = ce.tagged;
          if (ce.write && !x.write) x.write = ce.write;
          x.fields.insert(ce.fields.begin(), ce.fields.end());
        }
      }
    for (auto &[cs, x] : fx) {
      NodeAttr::Effect ef;
      ef.group = cs->id;
      ef.type = cs->sym && cs->sym->name ? cs->sym->name : "?";
      ef.writes = x.write != nullptr;
      for (const std::string &fl : x.fields) ef.fields += (ef.fields.empty() ? "" : " ") + fl;
      ef.site = code_node(x.write ? x.write : x.read);
      for (AVar *d : cs->defs)
        if (d && d->var && d->var->def) { ef.made = code_node(d->var->def); if (ef.made) break; }
      attr.fn_effects.push_back(std::move(ef));
    }
    std::sort(attr.fn_effects.begin(), attr.fn_effects.end(),
              [](const NodeAttr::Effect &a, const NodeAttr::Effect &b) { return a.group < b.group; });
  } else if (fn_vals.size() > 1) {
    // FO-40: a value that may be one of several functions (closures held
    // in one field): their modes, joined (a query takes a parameter's
    // highest), so a call of it is checked as the worst of them.
    std::set<const syntax::SyntaxObj *> ats;
    bool all_at = true;
    for (Fun *g : fn_vals) {
      const syntax::SyntaxObj *at = g->sym ? ast_node(g->sym->ast) : nullptr;
      if (!at) all_at = false;
      else ats.insert(at);
    }
    if (all_at) {
      attr.fn_captures = fn_captures;
      for (const syntax::SyntaxObj *at : ats) add_function_param_modes(attr, at);
    }
  }
  // FO-40: every closure type the value may be, space-separated (one field
  // may hold closures of several functions).
  for (const std::string &ct : closure_types) {
    if (!attr.closure_type.empty()) attr.closure_type += ' ';
    attr.closure_type += ct;
  }
  // Step 18 W1: the node's effects: a call's (each target contour's, with
  // what it calls), or a field read's or write's own.
  {
    using Key = std::pair<CreationSet *, bool>;  // the group, and whether tagged
    std::map<Key, EsEffect> eff;
    std::map<Key, std::set<EntrySet *>> eff_es;  // the contours with it
    std::map<Sym *, std::set<EntrySet *>> fun_es;  // by function (clones joined)
    EntrySet *cur_es = nullptr;
    std::set<std::string> prims_own, prims_all;  // Step 24
    auto add = [&](CreationSet *cs, bool tagged, PNode *rd, PNode *wr, const std::set<std::string> &fields) {
      if (!rd && !wr) return;
      eff_es[{cs, tagged}].insert(cur_es);
      EsEffect &x = eff[{cs, tagged}];
      if (rd && !x.read) x.read = rd;
      if (wr && !x.write) x.write = wr;
      x.fields.insert(fields.begin(), fields.end());
    };
    for (auto &[pn, f] : def_pnodes) {
      for (EntrySet *es : f->ess) {
        if (!es) continue;
        cur_es = es;
        fun_es[f->sym].insert(es);
        // (The node may be a call of an impure primitive itself.)
        if (pn->code && pn->code->kind == Code_SEND && pn->prim && pn->prim->index == P_prim_primitive &&
            !prim_call_is_pure(pn->code) && pn->code->rvals.n > 1 && pn->code->rvals[1]->name) {
          prims_own.insert(pn->code->rvals[1]->name);
          prims_all.insert(pn->code->rvals[1]->name);
        }
        if (Vec<AEdge *> *edges = es->out_edge_map.get(pn)) {
          for (AEdge *e : *edges) {
            if (!e || !e->to) continue;
            if (auto p = ifa_session().es_prims_own.find(e->to); p != ifa_session().es_prims_own.end())
              prims_own.insert(p->second.begin(), p->second.end());
            if (auto p = ifa_session().es_prims.find(e->to); p != ifa_session().es_prims.end())
              prims_all.insert(p->second.begin(), p->second.end());
            auto it = ifa_session().es_total.find(e->to);
            if (it != ifa_session().es_total.end())
              for (auto &[cs, ce] : it->second) {
                add(cs, false, ce.read, ce.write, ce.fields);
                add(cs, true, ce.tagged, nullptr, {});
              }
          }
        }
        if (!pn->code || pn->code->kind != Code_SEND || !pn->prim || pn->rvals.n < 2) continue;
        const int k = pn->prim->index;
        const bool rd = k == P_prim_period || k == P_prim_index_object;
        const bool wr = (k == P_prim_setter || k == P_prim_set_index_object) && pn->rvals[1] &&
                        !(pn->rvals[1]->def && pn->rvals[1]->def->prim && pn->rvals[1]->def->prim->index == P_prim_new);
        if (!rd && !wr) continue;
        AVar *av = make_AVar(pn->rvals[1], es);
        if (!av || !av->out) continue;
        for (CreationSet *cs : *av->out)
          if (is_record_cs(cs)) add(cs, rd && effect_tagged(pn), rd ? pn : nullptr, wr ? pn : nullptr,
                                   wr ? std::set<std::string>{written_field(pn)} : std::set<std::string>{});
      }
    }
    for (const std::string &p : prims_own) attr.call_prims_own += (attr.call_prims_own.empty() ? "" : " ") + p;
    for (const std::string &p : prims_all) attr.call_prims += (attr.call_prims.empty() ? "" : " ") + p;
    std::vector<Key> order;
    for (auto &[key, x] : eff) order.push_back(key);
    std::sort(order.begin(), order.end(), [](const Key &a, const Key &b) {
      return a.first->id != b.first->id ? a.first->id < b.first->id : a.second < b.second;
    });
    for (const Key &key : order) {
      CreationSet *cs = key.first;
      const EsEffect &x = eff[key];
      NodeAttr::Effect ef;
      ef.tagged = key.second;
      ef.group = cs->id;
      ef.type = cs->sym && cs->sym->name ? cs->sym->name : "?";
      ef.writes = x.write != nullptr;
      for (const std::string &fl : x.fields) ef.fields += (ef.fields.empty() ? "" : " ") + fl;
      ef.site = code_node(x.write ? x.write : x.read);
      for (AVar *d : cs->defs)
        if (d && d->var && d->var->def) { ef.made = code_node(d->var->def); if (ef.made) break; }
      // Per contour (M4): when only some of the function's contours have
      // the effect, the call from outside the function (through its own
      // recursive calls) that reaches one of them.
      const std::set<EntrySet *> &with = eff_es[key];
      ef.contours.assign(with.begin(), with.end());
      std::sort(ef.contours.begin(), ef.contours.end(), std::less<const void *>());
      EntrySet *e0 = with.empty() ? nullptr : *with.begin();
      if (e0 && e0->fun && with.size() < fun_es[e0->fun->sym].size()) {
        std::vector<EntrySet *> climb{e0};
        std::set<EntrySet *> seen{e0};
        for (size_t at = 0; at < climb.size() && at < 256 && !ef.via; ++at) {
          for (AEdge *e : climb[at]->edges) {
            if (!e || !e->from || !e->pnode) continue;
            if (!e->from->fun || e->from->fun->sym != e0->fun->sym) { ef.via = code_node(e->pnode); if (ef.via) break; }
            else if (seen.insert(e->from).second) climb.push_back(e->from);
          }
        }
      }
      attr.effects.push_back(std::move(ef));
    }
  }
  // Step 18 W1 (rule 8): unwritten when no record it may be is written
  // deep. Otherwise the write that stops it, for the record of lowest id
  // (a stable choice), and the call that reaches it from the node's contour.
  attr.unwritten_shown = ifa_session().separate_written;
  {
    std::map<int, std::string> vg;
    for (auto &[es, cs] : record_vals) vg[cs->id] = cs->sym && cs->sym->name ? cs->sym->name : "?";
    for (auto &[id, t] : vg) attr.value_groups.push_back({id, t});
  }
  if (!record_vals.empty()) {
    attr.unwritten_known = true;
    attr.unwritten = true;
    std::sort(record_vals.begin(), record_vals.end(), [](const auto &a, const auto &b) {
      return a.second->id != b.second->id ? a.second->id < b.second->id : a.first->id < b.first->id;
    });
    for (auto &[es, cs] : record_vals) {
      auto it = ifa_session().cs_written_deep.find(cs);
      if (it == ifa_session().cs_written_deep.end()) continue;
      attr.unwritten = false;
      CreationSet *target = it->second;
      auto w = ifa_session().cs_write.find(target);
      if (w != ifa_session().cs_write.end()) attr.unwritten_site = code_node(w->second.pn);
      if (PNode *call = unwritten_call_from(es, target)) attr.unwritten_call = code_node(call);
      attr.unwritten_reason = "a " + unwritten_type_shown(target) +
                              (target == cs ? " it may be is written here" : " it reaches is written here");
      break;
    }
  }
  attr.call_targets.assign(targets.begin(), targets.end());
  attr.pure_known = any_pure_call || any_impure_call;
  attr.pure = attr.pure_known && !any_impure_call;
  attr.contours.reserve(contour_accums.size());
  for (auto &ca : contour_accums) {
    ContourAttr out_ca;
    out_ca.id = ca.id;
    out_ca.type_names.assign(ca.types.begin(), ca.types.end());
    out_ca.field_names = std::move(ca.fields);
    out_ca.is_monomorphic = (out_ca.type_names.size() == 1);
    out_ca.live = ca.live;
    out_ca.impure_call = ca.impure_call;
    out_ca.arg_modes = ca.arg_modes;
    out_ca.arg_mode_reasons = ca.arg_mode_reasons;
    out_ca.arg_mode_sites = ca.arg_mode_sites;
    out_ca.arg_result_borrows = ca.arg_result_borrows;
    out_ca.call_targets.assign(ca.targets.begin(), ca.targets.end());
    if (ca.saw_value && ca.has_const && ca.all_same_const) {
      out_ca.has_const_i64 = true;
      out_ca.const_i64 = ca.const_val;
    }
    if (ca.saw_value && ca.fstate == 1) {
      out_ca.has_const_f64 = true;
      out_ca.const_f64 = ca.fval;
    }
    attr.contours.push_back(std::move(out_ca));
  }

  for (const auto &t : types) {
    attr.type_names.push_back(t);
    auto it = type_arity.find(t);
    attr.type_field_counts.push_back(it == type_arity.end() ? -1 : it->second);
  }
  attr.field_names = std::move(fields);
  for (const auto &[fname, st] : field_consts) {
    if (st.first) attr.field_const_i64.emplace_back(fname, st.second);
  }
  attr.is_monomorphic = (attr.type_names.size() == 1);
  if (!saw_any_value || !all_same_const) {
    attr.has_const_i64 = false;
  } else if (attr.has_const_i64) {
    attr.const_i64 = common_const;
  }
  if (saw_any_value && fstate == 1) {
    attr.has_const_f64 = true;
    attr.const_f64 = common_f;
  }
  return attr;
}

void capture_root_const_info(Sym *val_sym, CompileInfo *out_info) {
  if (!val_sym || !out_info || !pdb || !pdb->fa) return;
  Fun *top = if1->top ? if1->top->fun : nullptr;
  NodeAttr attr = extract_sym_attr(val_sym, top);
  out_info->has_inferred_const_i64 = attr.has_const_i64;
  out_info->inferred_const_i64 = attr.const_i64;
}


}  // namespace langwb::ifa_bridge
