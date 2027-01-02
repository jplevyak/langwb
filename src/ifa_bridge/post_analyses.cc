#include "ifa_bridge/bridge_internal.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

namespace langwb::ifa_bridge {


// A function is impure when it
//  1. sends an effectful primitive (IFA's `is_functional`: `print`; a
//     guest `prim` not declared `pure`; a match failure),
//  2. stores into an object (a field or an index) that neither it nor a
//     function it calls created (a store into a record it is building is
//     how a record literal is made: S3),
//  3. assigns a variable of another scope,
//  4. reads state that changes: a variable assigned more than once, or a
//     field of an object some function stores into under rule 2, or
//  5. calls an impure function.
// So a pure call's value depends only on its arguments, and two calls with
// the same arguments can be shared.
// A primitive's call is pure: IFA counts it as functional, and it is not a
// guest `prim` without `pure`.
bool prim_call_is_pure(Code *code) {
  if (!is_functional(if1, code)) return false;
  if (code->prim && code->prim->index == P_prim_primitive && code->rvals.n > 1 && code->rvals[1]->name) {
    PrimRegistry *reg = PrimRegistry::active();
    const PrimitiveHandler *h = reg ? reg->find(code->rvals[1]->name) : nullptr;
    if (h && h->may_have_effects) return false;
  }
  return true;
}

// Step 24: the impure primitives (`println`, a guest `prim` not declared
// `pure`) each contour calls itself, and through what it calls.

static void compute_impure_prims(FA *fa) {
  ifa_session().es_prims_own.clear();
  ifa_session().es_prims.clear();
  for (Fun *f : fa->funs) {
    if (!f) continue;
    std::set<std::string> own;
    for (PNode *pn : f->fa_all_PNodes) {
      if (!pn || !pn->code || pn->code->kind != Code_SEND || !pn->prim) continue;
      if (pn->prim->index != P_prim_primitive || prim_call_is_pure(pn->code)) continue;
      if (pn->code->rvals.n > 1 && pn->code->rvals[1]->name) own.insert(pn->code->rvals[1]->name);
    }
    if (!own.empty())
      for (EntrySet *es : f->ess) if (es) ifa_session().es_prims_own[es] = own;
  }
  ifa_session().es_prims = ifa_session().es_prims_own;
  for (bool grew = true; grew;) {
    grew = false;
    for (Fun *f : fa->funs) {
      if (!f) continue;
      for (EntrySet *es : f->ess) {
        if (!es) continue;
        for (int i = 0; i < es->out_edge_map.n; ++i) {
          Vec<AEdge *> *v = es->out_edge_map.v[i].value;
          if (!es->out_edge_map.v[i].key || !v) continue;
          for (AEdge *e : *v) {
            if (!e || !e->to || e->to == es) continue;
            auto it = ifa_session().es_prims.find(e->to);
            if (it == ifa_session().es_prims.end()) continue;
            const std::set<std::string> from = it->second;
            for (const std::string &p : from) if (ifa_session().es_prims[es].insert(p).second) grew = true;
          }
        }
      }
    }
  }
}

void compute_purity(FA *fa) {
  if (fa) compute_impure_prims(fa);
  ifa_session().impure_funs.clear();
  if (!fa) return;
  const bool debug = std::getenv("LANGWB_DEBUG_PURITY") != nullptr;
  std::unordered_map<Fun *, std::string> reason;
  auto mark = [&](Fun *f, std::string why) {
    if (ifa_session().impure_funs.insert(f).second) reason[f] = std::move(why);
  };
  // What each function reaches through calls (itself included).
  std::unordered_map<Fun *, std::unordered_set<Fun *>> reach;
  auto reach_of = [&](Fun *f) -> const std::unordered_set<Fun *> & {
    auto it = reach.find(f);
    if (it != reach.end()) return it->second;
    std::unordered_set<Fun *> out{f};
    std::vector<Fun *> work{f};
    while (!work.empty()) {
      Fun *g = work.back();
      work.pop_back();
      Vec<Fun *> callees;
      g->calls_funs(callees);
      for (Fun *h : callees) if (h && out.insert(h).second) work.push_back(h);
    }
    return reach.emplace(f, std::move(out)).first->second;
  };
  auto object_avars = [](Fun *f, Var *obj, auto &&each) {
    for (EntrySet *es : f->ess) {
      if (!es) continue;
      AVar *av = make_AVar(obj, es);
      if (!av || !av->out) continue;
      for (CreationSet *cs : *av->out) if (cs) each(cs);
    }
  };
  auto is_store = [](PNode *pn) {
    return pn->prim && (pn->prim->index == P_prim_setter || pn->prim->index == P_prim_set_index_object);
  };
  auto is_read = [](PNode *pn) {
    return pn->prim && (pn->prim->index == P_prim_period || pn->prim->index == P_prim_index_object);
  };
  // Variables assigned more than once.
  std::unordered_map<Sym *, int> moves;
  for (Fun *f : fa->funs) {
    if (!f) continue;
    for (PNode *pn : f->fa_all_PNodes) {
      if (pn && pn->code && pn->code->kind == Code_MOVE && pn->lvals.n && pn->lvals[0]) {
        ++moves[pn->lvals[0]->sym];
      }
    }
  }
  // Rules 1-3, and the objects stored into from outside (rule 4).
  std::unordered_set<CreationSet *> stored_from_outside;
  for (Fun *f : fa->funs) {
    if (!f || !f->sym) continue;
    for (PNode *pn : f->fa_all_PNodes) {
      if (!pn || !pn->code) continue;
      if (pn->code->kind == Code_MOVE) {
        Sym *target = pn->lvals.n && pn->lvals[0] ? pn->lvals[0]->sym : nullptr;
        if (target && target->in && target->in != f->sym && target->in->is_fun) {
          mark(f, std::string("assigns '") + (target->name ? target->name : "?") + "'");
        }
        continue;
      }
      if (pn->code->kind != Code_SEND) continue;
      if (is_store(pn)) {
        if (pn->rvals.n < 2 || !pn->rvals[1]) continue;
        const auto &mine = reach_of(f);
        object_avars(f, pn->rvals[1], [&](CreationSet *cs) {
          bool own = false;
          for (AVar *d : cs->defs) {
            if (!d) continue;
            own = true;
            EntrySet *es = d->contour_is_entry_set ? static_cast<EntrySet *>(d->contour) : nullptr;
            if (!es || !es->fun || !mine.count(es->fun)) {
              own = false;
              break;
            }
          }
          if (!own) {
            stored_from_outside.insert(cs);
            mark(f, "stores into an object it did not create");
          }
        });
        continue;
      }
      // A return (`reply`) is marked non-functional for IFA's own passes.
      if (pn->prim && pn->prim->index == P_prim_reply) continue;
      // A call of a function is rule 5's.
      if (!pn->prim) continue;
      if (!prim_call_is_pure(pn->code)) {
        const char *name = pn->prim && pn->prim->index == P_prim_primitive && pn->code->rvals.n > 1 &&
                                   pn->code->rvals[1]->name
                               ? pn->code->rvals[1]->name
                               : (pn->prim && pn->prim->name ? pn->prim->name : "?");
        mark(f, std::string("calls '") + name + "'");
      }
    }
  }
  // Rule 4: reads of changing state.
  for (Fun *f : fa->funs) {
    if (!f || !f->sym || ifa_session().impure_funs.count(f)) continue;
    for (PNode *pn : f->fa_all_PNodes) {
      if (!pn || !pn->code || ifa_session().impure_funs.count(f)) continue;
      if (pn->code->kind == Code_SEND && is_read(pn) && pn->rvals.n > 1 && pn->rvals[1] &&
          !stored_from_outside.empty()) {
        object_avars(f, pn->rvals[1], [&](CreationSet *cs) {
          if (stored_from_outside.count(cs)) mark(f, "reads a field that is stored into");
        });
      }
      for (Var *v : pn->rvals) {
        Sym *s = v ? v->sym : nullptr;
        if (s && s->in && s->in != f->sym && s->in->is_fun && moves[s] > 1) {
          mark(f, std::string("reads '") + (s->name ? s->name : "?") + "', which is assigned");
          break;
        }
      }
    }
  }
  // Rule 5: callers of impure functions, to a fixed point.
  for (bool grew = true; grew;) {
    grew = false;
    for (Fun *f : fa->funs) {
      if (!f || ifa_session().impure_funs.count(f)) continue;
      Vec<Fun *> callees;
      f->calls_funs(callees);
      for (Fun *g : callees) {
        if (g && ifa_session().impure_funs.count(g)) {
          mark(f, g->sym && g->sym->name ? std::string("calls '") + g->sym->name + "'"
                                         : std::string("calls a function that is not pure"));
          grew = true;
          break;
        }
      }
    }
  }
  if (debug) {
    for (Fun *f : fa->funs) {
      if (!f || !f->sym) continue;
      auto it = reason.find(f);
      std::fprintf(stderr, "purity %s: %s\n", f->sym->name ? f->sym->name : "?",
                   it == reason.end() ? "pure" : it->second.c_str());
    }
  }
}

// Object effects (Step 18 M0, a prototype of W1; docs/STEP18_CONCURRENCY.md).
// For each object group (a CreationSet of a record type): where it is made,
// where it is written after construction, and whether it is unwritten deep
// (neither it nor any group reachable through its fields is written). For
// each contour: the groups it, and every contour it calls, reads and writes.
// A store is construction when its object is the result of a `new` (how a
// constructor call and a record literal lower). Debug output only, under
// LANGWB_DEBUG_EFFECTS.
void compute_effects(FA *fa, const char *label) {
  if (!fa || !std::getenv("LANGWB_DEBUG_EFFECTS")) return;
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  auto is_record = [](CreationSet *cs) { return cs && cs->sym && cs->sym->type_kind == Type_RECORD; };
  auto where = [](const syntax::SyntaxObj *n) {
    return n ? std::to_string(n->line) + ":" + std::to_string(n->col) : std::string("?");
  };
  auto cs_name = [](CreationSet *cs) {
    return std::string(cs->sym && cs->sym->name ? cs->sym->name : "?") + "#" + std::to_string(cs->id);
  };
  auto visible = [](Var *v, EntrySet *es) {
    if (!v || !v->sym) return false;
    const int depth = v->sym->nesting_depth;
    return !(depth && depth != es->fun->sym->nesting_depth + 1 && es->display.n < depth);
  };
  auto objects = [&](Var *v, EntrySet *es, auto &&each) {
    if (!visible(v, es)) return;
    AVar *av = make_AVar(v, es);
    if (!av || !av->out) return;
    for (CreationSet *cs : *av->out) if (is_record(cs)) each(cs);
  };
  auto is_new = [](Var *v) {
    return v && v->def && v->def->prim && v->def->prim->index == P_prim_new;
  };
  struct Eff {
    std::set<CreationSet *> reads, writes;
  };
  std::unordered_map<EntrySet *, Eff> direct, total;
  std::map<CreationSet *, std::vector<std::string>> written_at;
  std::vector<EntrySet *> all;
  for (Fun *f : fa->funs) {
    if (!f) continue;
    for (EntrySet *es : f->ess) {
      if (!es || !es->fun) continue;
      all.push_back(es);
      Eff &e = direct[es];
      for (PNode *pn : f->fa_all_PNodes) {
        if (!pn || !pn->code || pn->code->kind != Code_SEND || !pn->prim) continue;
        const int k = pn->prim->index;
        if ((k == P_prim_setter || k == P_prim_set_index_object) && pn->rvals.n > 1) {
          if (is_new(pn->rvals[1])) continue;
          objects(pn->rvals[1], es, [&](CreationSet *cs) {
            e.writes.insert(cs);
            auto &w = written_at[cs];
            std::string at = where(code_node(pn)) + " in " + (f->sym && f->sym->name ? f->sym->name : "?");
            if (std::find(w.begin(), w.end(), at) == w.end()) w.push_back(at);
          });
        } else if ((k == P_prim_period || k == P_prim_index_object) && pn->rvals.n > 1) {
          objects(pn->rvals[1], es, [&](CreationSet *cs) { e.reads.insert(cs); });
        }
      }
    }
  }
  // Callees: each contour's own outgoing edges (its incoming `edges` can
  // keep edges from a contour IFA has since split).
  std::unordered_map<EntrySet *, std::set<EntrySet *>> callees;
  for (EntrySet *es : all) {
    for (int i = 0; i < es->out_edge_map.n; ++i) {
      Vec<AEdge *> *v = es->out_edge_map.v[i].value;
      if (!es->out_edge_map.v[i].key || !v) continue;
      for (AEdge *e : *v) if (e && e->to) callees[es].insert(e->to);
    }
  }
  for (EntrySet *es : all) total[es] = direct[es];
  for (bool grew = true; grew;) {
    grew = false;
    for (EntrySet *es : all) {
      Eff &t = total[es];
      for (EntrySet *c : callees[es]) {
        Eff &u = total[c];
        size_t n = t.reads.size() + t.writes.size();
        t.reads.insert(u.reads.begin(), u.reads.end());
        t.writes.insert(u.writes.begin(), u.writes.end());
        if (t.reads.size() + t.writes.size() != n) grew = true;
      }
    }
  }
  // Groups, with what their fields may hold.
  std::map<int, CreationSet *> groups;
  for (CreationSet *cs : fa->css) if (is_record(cs)) groups[cs->id] = cs;
  std::map<CreationSet *, std::set<CreationSet *>> holds;
  for (auto &[id, cs] : groups) {
    for (AVar *fv : cs->vars) {
      if (!fv || !fv->out) continue;
      for (CreationSet *x : *fv->out) if (is_record(x)) holds[cs].insert(x);
    }
  }
  std::set<CreationSet *> written_deep;
  for (auto &[cs, w] : written_at) written_deep.insert(cs);
  for (bool grew = true; grew;) {
    grew = false;
    for (auto &[id, cs] : groups) {
      if (written_deep.count(cs)) continue;
      for (CreationSet *x : holds[cs]) {
        if (written_deep.count(x)) {
          written_deep.insert(cs);
          grew = true;
          break;
        }
      }
    }
  }
  clock_gettime(CLOCK_MONOTONIC, &t1);
  std::fprintf(stderr, "effects after %s: %zu groups, %zu contours, %.2f ms\n", label ? label : "?", groups.size(),
               all.size(), (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) * 1e-6);
  for (auto &[id, cs] : groups) {
    std::string made;
    std::set<std::string> seen;
    for (AVar *d : cs->defs) {
      if (!d || !d->var) continue;
      std::string at = where(code_node(d->var->def));
      if (seen.insert(at).second) made += (made.empty() ? "" : " ") + at;
    }
    std::string holds_s;
    for (CreationSet *x : holds[cs]) holds_s += " " + cs_name(x);
    std::fprintf(stderr, "  group %s made at [%s] holds [%s ] %s", cs_name(cs).c_str(), made.c_str(),
                 holds_s.c_str(), written_deep.count(cs) ? "written" : "UNWRITTEN");
    auto it = written_at.find(cs);
    if (it != written_at.end()) {
      std::fprintf(stderr, " at");
      for (auto &w : it->second) std::fprintf(stderr, " [%s]", w.c_str());
    }
    std::fprintf(stderr, "\n");
  }
  for (EntrySet *es : all) {
    const Eff &t = total[es];
    if (t.reads.empty() && t.writes.empty()) continue;
    std::string r, w;
    for (CreationSet *cs : t.reads) r += " " + cs_name(cs);
    for (CreationSet *cs : t.writes) w += " " + cs_name(cs);
    const syntax::SyntaxObj *at = es->fun->sym ? ast_node(es->fun->sym->ast) : nullptr;
    std::string cs_;
    for (EntrySet *c : callees[es]) cs_ += " es" + std::to_string(c->id);
    std::fprintf(stderr, "  contour %s/es%d (%s) reads [%s ] writes [%s ] calls [%s ]\n",
                 es->fun->sym && es->fun->sym->name ? es->fun->sym->name : "?", es->id, where(at).c_str(),
                 r.c_str(), w.c_str(), cs_.c_str());
  }
}

// Unwritten objects (Step 18 W1, rule 8; docs/STEP18_CONCURRENCY.md §4).
// Which object groups (CreationSets of record types) are written after
// construction anywhere in the program, and which reach a written one
// through their fields. A store is construction when its object is the
// result of a `new` (how a constructor call and a record literal lower).
// For each written group, its first write (by function and node order);
// for each group written deep, a written group it reaches (itself if it is
// written). Per contour, the groups it writes directly, so a query can
// name the call that reaches a write.
// Step 18 W1: each contour's reads and writes of record groups, through
// what it calls, with an access each (the first found).
// The field a store writes; "[]" for an element.
std::string written_field(PNode *pn) {
  if (pn->prim->index != P_prim_setter || pn->rvals.n < 5 || !pn->rvals[3] || !pn->rvals[3]->sym) return "[]";
  const char *n = pn->rvals[3]->sym->name;
  return n ? n : "[]";
}

void compute_unwritten(FA *fa) {
  ifa_session().cs_write.clear();
  ifa_session().cs_written_deep.clear();
  ifa_session().es_writes.clear();
  ifa_session().group_holds.clear();
  if (!fa) return;
  for (CreationSet *cs : fa->css) {
    if (!is_record_cs(cs)) continue;
    for (AVar *fv : cs->vars) {
      if (!fv || !fv->out) continue;
      for (CreationSet *x : *fv->out)
        if (is_record_cs(x)) ifa_session().group_holds[cs->id].insert(x->id);
    }
  }
  auto visible = [](Var *v, EntrySet *es) {
    if (!v || !v->sym) return false;
    const int depth = v->sym->nesting_depth;
    return !(depth && depth != es->fun->sym->nesting_depth + 1 && es->display.n < depth);
  };
  auto is_new = [](Var *v) { return v && v->def && v->def->prim && v->def->prim->index == P_prim_new; };
  for (Fun *f : fa->funs) {
    if (!f) continue;
    for (EntrySet *es : f->ess) {
      if (!es || !es->fun) continue;
      for (PNode *pn : f->fa_all_PNodes) {
        if (!pn || !pn->code || pn->code->kind != Code_SEND || !pn->prim) continue;
        const int k = pn->prim->index;
        if ((k != P_prim_setter && k != P_prim_set_index_object) || pn->rvals.n < 2) continue;
        Var *obj = pn->rvals[1];
        if (is_new(obj) || !visible(obj, es)) continue;
        AVar *av = make_AVar(obj, es);
        if (!av || !av->out) continue;
        for (CreationSet *cs : *av->out) {
          if (!is_record_cs(cs)) continue;
          ifa_session().es_writes[es].insert(cs);
          ifa_session().cs_write.emplace(cs, UnwrittenWrite{pn, es});
        }
      }
    }
  }
  // Reads, and each contour's effects through its callees, to a fixed point.
  ifa_session().es_direct.clear();
  ifa_session().es_total.clear();
  for (Fun *f : fa->funs) {
    if (!f) continue;
    for (EntrySet *es : f->ess) {
      if (!es || !es->fun) continue;
      auto &d = ifa_session().es_direct[es];
      for (PNode *pn : f->fa_all_PNodes) {
        if (!pn || !pn->code || pn->code->kind != Code_SEND || !pn->prim || pn->rvals.n < 2) continue;
        const int k = pn->prim->index;
        const bool rd = k == P_prim_period || k == P_prim_index_object;
        const bool wr = (k == P_prim_setter || k == P_prim_set_index_object) && !is_new(pn->rvals[1]);
        if ((!rd && !wr) || !visible(pn->rvals[1], es)) continue;
        AVar *av = make_AVar(pn->rvals[1], es);
        if (!av || !av->out) continue;
        for (CreationSet *cs : *av->out) {
          if (!is_record_cs(cs)) continue;
          EsEffect &e = d[cs];
          if (rd && effect_tagged(pn)) { if (!e.tagged) e.tagged = pn; continue; }
          if (rd && !e.read) e.read = pn;
          if (wr && !e.write) e.write = pn;
          if (wr) e.fields.insert(written_field(pn));
        }
      }
    }
  }
  for (auto &[es, d] : ifa_session().es_direct) ifa_session().es_total[es] = d;
  for (bool grew = true; grew;) {
    grew = false;
    for (auto &[es, t] : ifa_session().es_total) {
      for (int i = 0; i < es->out_edge_map.n; ++i) {
        Vec<AEdge *> *v = es->out_edge_map.v[i].value;
        if (!es->out_edge_map.v[i].key || !v) continue;
        for (AEdge *e : *v) {
          if (!e || !e->to || e->to == es) continue;
          auto it = ifa_session().es_total.find(e->to);
          if (it == ifa_session().es_total.end()) continue;
          for (auto &[cs, ce] : it->second) {
            EsEffect &x = t[cs];
            if (ce.read && !x.read) { x.read = ce.read; grew = true; }
            if (ce.write && !x.write) { x.write = ce.write; grew = true; }
            if (ce.tagged && !x.tagged) { x.tagged = ce.tagged; grew = true; }
            for (const std::string &fl : ce.fields)
              if (x.fields.insert(fl).second) grew = true;
          }
        }
      }
    }
  }
  for (auto &[cs, w] : ifa_session().cs_write) ifa_session().cs_written_deep[cs] = cs;
  // Deep: a group whose fields may hold a group written deep, to a fixed
  // point (fields are the CreationSet's `vars`).
  for (bool grew = true; grew;) {
    grew = false;
    for (CreationSet *cs : fa->css) {
      if (!is_record_cs(cs) || ifa_session().cs_written_deep.count(cs)) continue;
      for (AVar *fv : cs->vars) {
        if (!fv || !fv->out) continue;
        for (CreationSet *x : *fv->out) {
          auto it = ifa_session().cs_written_deep.find(x);
          if (it == ifa_session().cs_written_deep.end()) continue;
          ifa_session().cs_written_deep[cs] = it->second;
          grew = true;
          break;
        }
        if (ifa_session().cs_written_deep.count(cs)) break;
      }
    }
  }
}

// The call in contour `from` through which the program reaches a write
// into `target`: the first edge out of `from` on a shortest path of calls
// to a contour that writes it. Null when `from` writes it itself, or no
// call of `from` reaches a write.
PNode *unwritten_call_from(EntrySet *from, CreationSet *target) {
  if (!from) return nullptr;
  auto writes = [&](EntrySet *es) {
    auto it = ifa_session().es_writes.find(es);
    return it != ifa_session().es_writes.end() && it->second.count(target);
  };
  if (writes(from)) return nullptr;
  std::unordered_map<EntrySet *, PNode *> first;  // contour -> the call out of `from` that reached it
  std::vector<EntrySet *> work;
  auto out = [](EntrySet *es, auto &&each) {
    for (int i = 0; i < es->out_edge_map.n; ++i) {
      Vec<AEdge *> *v = es->out_edge_map.v[i].value;
      if (!es->out_edge_map.v[i].key || !v) continue;
      for (AEdge *e : *v)
        if (e && e->to) each(e);
    }
  };
  out(from, [&](AEdge *e) {
    if (!first.count(e->to)) {
      first[e->to] = e->pnode;
      work.push_back(e->to);
    }
  });
  for (size_t i = 0; i < work.size(); ++i) {
    EntrySet *es = work[i];
    if (writes(es)) return first[es];
    out(es, [&](AEdge *e) {
      if (!first.count(e->to)) {
        first[e->to] = first[es];
        work.push_back(e->to);
      }
    });
  }
  return nullptr;
}

// "Node" for `Node::Node`, "Cons" for `List::Cons`, "record" for a record literal's type.
std::string unwritten_type_shown(CreationSet *cs) {
  std::string n = cs && cs->sym && cs->sym->name ? cs->sym->name : "?";
  if (n.rfind("record", 0) == 0) return "record";
  size_t c = n.rfind("::");
  return c == std::string::npos ? n : n.substr(c + 2);
}

// Parameter modes (Step 17 M0, a prototype of W1; docs/STEP17_OWNERSHIP.md).
// For each contour (EntrySet) of each function, what it does with each
// positional parameter's value, as ownership sees it:
//  - keep (2): the value itself (an alias of the parameter) is stored into
//    an object other than the parameter's own, returned, assigned to a
//    variable of another scope, or passed to a parameter that keeps it;
//  - write (1): an object reachable from the parameter is stored into, or
//    a part of it (a value loaded from its fields) is moved somewhere
//    (stored, returned, kept): a move out of a structure the caller lent;
//  - read (0): otherwise.
// Only values of record types (records and ADT variants) count: numbers,
// strings and functions are copied. `returns` says the parameter's value
// may be in the result, so a caller treats the call's result as derived
// from that argument. Flow-insensitive within a function (as IFA is);
// computed per EntrySet, to a fixed point over the call graph.


// `closure_is(v, id)` (FO-40): a function is identified by the node it is
// written at, which IFA's clones of it share and which stays the same when
// the program is lowered again (`analysis_function_id`). 0: none.
int64_t fun_origin_id(Fun *g) {
  const syntax::SyntaxObj *at = g && g->sym ? ast_node(g->sym->ast) : nullptr;
  return at ? static_cast<int64_t>(at->node_id) : 0;
}
// Whether value `cs` is a function, or a closure of one, written at `id`. (0: any
// closure, and no plain function.)
bool closure_test_holds(int64_t id, CreationSet *cs) {
  if (!cs || !cs->sym) return false;
  if (!id) return cs->sym == sym_closure;
  if (cs->sym->fun) return fun_origin_id(cs->sym->fun) == id;
  if (cs->sym == sym_closure && cs->vars.n > 0 && cs->vars[0] && cs->vars[0]->out) {
    for (CreationSet *f : *cs->vars[0]->out)
      if (f && f->sym && f->sym->fun && fun_origin_id(f->sym->fun) == id) return true;
  }
  return false;
}
// A type member's function (a plain function, or a closure type's), as
// code generation sees the value's type.
Fun *member_fun(Sym *m) {
  if (!m) return nullptr;
  if (m->fun) return m->fun;
  if (m->type_kind == Type_FUN && m->has.n) {
    Sym *h0 = m->has[0];
    if (h0) return h0->fun ? h0->fun : (h0->type ? h0->type->fun : nullptr);
  }
  return nullptr;
}
int64_t const_id(Sym *s) {
  if (!s || !s->is_constant) return 0;
  if (s->imm.const_kind == IF1_NUM_KIND_INT) return s->imm.v_int64;
  return s->constant ? std::strtoll(s->constant, nullptr, 10) : 0;
}
// Step 17 M5: `transfer_result_lends(k, mutable)`: the call's result is
// argument `k`, lent.
void note_result_lends(PNode *pn, int k, int how) {
  if (const syntax::SyntaxObj *n = code_node(pn)) ifa_session().lent_results[n] = {k, how};
}
int lent_result(PNode *pn, int *how) {
  const syntax::SyntaxObj *n = code_node(pn);
  auto it = n ? ifa_session().lent_results.find(n) : ifa_session().lent_results.end();
  if (it == ifa_session().lent_results.end()) return -1;
  *how = it->second.second;
  return it->second.first;
}
void note_result_is_copy(PNode *pn) {
  if (const syntax::SyntaxObj *n = code_node(pn)) ifa_session().copy_results.insert(n);
}
bool result_is_copy(PNode *pn) {
  const syntax::SyntaxObj *n = code_node(pn);
  return n && ifa_session().copy_results.count(n);
}
void clear_result_copies() {
  ifa_session().copy_results.clear();
  ifa_session().kept_args.clear();
  ifa_session().kept_says.clear();
  ifa_session().lent_results.clear();
}
// Step 17 M4: `transfer_keeps(k)`: the primitive call keeps argument `k`.
void note_keeps_argument(PNode *pn, int k) {
  if (const syntax::SyntaxObj *n = code_node(pn)) {
    if (k >= 0 && k < 64) ifa_session().kept_args[n] |= uint64_t{1} << k;
  }
}
void note_keeps_argument_as(PNode *pn, int k, const char *says) {
  note_keeps_argument(pn, k);
  if (const syntax::SyntaxObj *n = code_node(pn); n && says && *says) ifa_session().kept_says[n] = says;
}
// What a reason says of a primitive that keeps (`transfer_keeps_as`), or "".
std::string kept_says(PNode *pn) {
  const syntax::SyntaxObj *n = code_node(pn);
  auto it = n ? ifa_session().kept_says.find(n) : ifa_session().kept_says.end();
  return it != ifa_session().kept_says.end() ? it->second : std::string();
}
uint64_t kept_arguments(PNode *pn) {
  const syntax::SyntaxObj *n = code_node(pn);
  auto it = n ? ifa_session().kept_args.find(n) : ifa_session().kept_args.end();
  return it != ifa_session().kept_args.end() ? it->second : 0;
}
// A function as messages name it: `push`, or for a closure, which has no
// name, "the function at 12:5" (Step 17 M2).
std::string fun_shown(Fun *g, bool quoted) {
  std::string n = g && g->sym && g->sym->name ? display_names_in(g->sym->name) : std::string("function");
  if (n == "function" && g && g->sym) {
    if (const syntax::SyntaxObj *at = ast_node(g->sym->ast); at && at->line > 0) {
      return "the function at " + std::to_string(at->line) + ":" + std::to_string(at->col);
    }
  }
  return quoted ? "'" + n + "'" : n;
}
// ---------------------------------------------------------------------------
// Integer ranges (Step 21; docs/STEP21_INT_RANGES.md): a pass over every
// contour, to a fixed point over calls, results and record fields.
// `LANGWB_DEBUG_RANGES=1` prints each division's divisor (`=2`: every
// variable too; `=3`: every `+ - *`, and whether it may wrap) and the time; `LANGWB_CHECK_RANGES=1` tests the ranges as
// the program runs (`wb_range_probe`).

// `a <op> b` holds: what `a` may be.
IntRange range_where(int op, IntRange a, IntRange b) {
  if (a.empty() || b.empty()) return IntRange{};
  switch (op) {
    case P_prim_equal: return a.meet(b);
    case P_prim_notequal:
      if (b.lo != b.hi) return a;
      if (b.lo == 0) a.nz = true;
      if (a.lo == b.lo && a.lo == a.hi) return IntRange{};
      if (a.lo == b.lo) ++a.lo;
      else if (a.hi == b.lo) --a.hi;
      return a.norm();
    case P_prim_less: return b.hi == INT64_MIN ? IntRange{} : a.meet({INT64_MIN, b.hi - 1, false});
    case P_prim_lessorequal: return a.meet({INT64_MIN, b.hi, false});
    case P_prim_greater: return b.lo == INT64_MAX ? IntRange{} : a.meet({b.lo + 1, INT64_MAX, false});
    case P_prim_greaterorequal: return a.meet({b.lo, INT64_MAX, false});
  }
  return a;
}
int range_op_not(int op) {
  switch (op) {
    case P_prim_equal: return P_prim_notequal;
    case P_prim_notequal: return P_prim_equal;
    case P_prim_less: return P_prim_greaterorequal;
    case P_prim_lessorequal: return P_prim_greater;
    case P_prim_greater: return P_prim_lessorequal;
    case P_prim_greaterorequal: return P_prim_less;
  }
  return -1;
}
int range_op_swap(int op) {
  switch (op) {
    case P_prim_less: return P_prim_greater;
    case P_prim_lessorequal: return P_prim_greaterorequal;
    case P_prim_greater: return P_prim_less;
    case P_prim_greaterorequal: return P_prim_lessorequal;
  }
  return op;
}
// `*wraps`: the result may leave int64 (and is then the full range).
IntRange range_arith(int op, IntRange a, IntRange b, bool *wraps) {
  if (a.empty() || b.empty()) return IntRange{};
  __int128 c[4];
  int n = 0;
  switch (op) {
    case P_prim_add: c[n++] = (__int128)a.lo + b.lo; c[n++] = (__int128)a.hi + b.hi; break;
    case P_prim_subtract: c[n++] = (__int128)a.lo - b.hi; c[n++] = (__int128)a.hi - b.lo; break;
    case P_prim_mult:
      for (int64_t x : {a.lo, a.hi}) for (int64_t y : {b.lo, b.hi}) c[n++] = (__int128)x * y;
      break;
    case P_prim_div: {
      // The divisor's parts on each side of 0 (0 stops the program).
      IntRange out;
      for (IntRange d : {b.meet({1, INT64_MAX, true}), b.meet({INT64_MIN, -1, true})}) {
        if (d.empty()) continue;
        __int128 lo = 0, hi = 0;
        bool first = true;
        for (int64_t x : {a.lo, a.hi}) for (int64_t y : {d.lo, d.hi}) {
          __int128 q = (__int128)x / y;
          if (first || q < lo) lo = q;
          if (first || q > hi) hi = q;
          first = false;
        }
        if (hi > INT64_MAX) { *wraps = true; return IntRange::full(); }
        out = out.join(IntRange::of((int64_t)lo, (int64_t)hi));
      }
      return out;
    }
    case P_prim_mod: {
      // The sign of the dividend, and smaller than the divisor.
      if (b.lo == 0 && b.hi == 0) return IntRange{};
      __int128 m = std::max(b.hi < 0 ? -(__int128)b.hi : (__int128)b.hi, b.lo < 0 ? -(__int128)b.lo : (__int128)b.lo) - 1;
      int64_t k = m > INT64_MAX ? INT64_MAX : (int64_t)m;
      return IntRange::of(a.lo >= 0 ? 0 : std::max(-k, a.lo), a.hi <= 0 ? 0 : std::min(k, a.hi));
    }
    default: return IntRange::full();
  }
  __int128 lo = *std::min_element(c, c + n), hi = *std::max_element(c, c + n);
  if (lo < INT64_MIN || hi > INT64_MAX) { *wraps = true; return IntRange::full(); }
  return IntRange::of((int64_t)lo, (int64_t)hi, op == P_prim_mult && a.nz && b.nz);
}

struct RangePass;
// What the contours share.
struct RangeWorld {
  std::map<int, RangePass *> passes;  // by EntrySet id: a stable order
  std::unordered_map<EntrySet *, RangePass *> of;
  std::map<std::pair<int, std::string>, IntRange> fields;  // by object group
  std::map<std::pair<int, std::string>, int> field_visits;
  std::set<int> untracked;        // groups something else may write
  std::unordered_set<Fun *> external;  // C may call it
  std::vector<int64_t> steps;     // the constants widening stops at
  bool widen = true, grew = false;
  // What call `e` returns given `in`, when only that call counts (set by
  // `RangeAnalysis`); false: use what every call of it returns.
  std::function<bool(AEdge *, const std::unordered_map<Var *, IntRange> &, int, std::vector<IntRange> *)> results_in;
  IntRange toward(IntRange cur, IntRange r) const;
  bool merge(IntRange &cur, IntRange r, int &visits);
};
IntRange RangeWorld::toward(IntRange cur, IntRange r) const {
  if (r.lo < cur.lo) {
    auto it = std::upper_bound(steps.begin(), steps.end(), r.lo);
    r.lo = it == steps.begin() ? INT64_MIN : *std::prev(it);
  }
  if (r.hi > cur.hi) {
    auto it = std::lower_bound(steps.begin(), steps.end(), r.hi);
    r.hi = it == steps.end() ? INT64_MAX : *it;
  }
  return r.norm();
}
// Up: joins `r` into `cur`, widening after a few visits. Down: `r` is all of
// it, and may only shrink `cur`.
bool RangeWorld::merge(IntRange &cur, IntRange r, int &visits) {
  if (widen) {
    r = cur.join(r);
    if (r == cur) return false;
    if (++visits > 3 && !cur.empty()) {
      if (visits > 16) {
        if (r.lo < cur.lo) r.lo = INT64_MIN;
        if (r.hi > cur.hi) r.hi = INT64_MAX;
        r = r.norm();
      } else {
        r = toward(cur, r);
      }
    }
  } else {
    r = r.meet(cur);
    if (r == cur) return false;
  }
  cur = r;
  return grew = true;
}

struct RangePass {
  RangeWorld *w = nullptr;
  Fun *f;
  EntrySet *es;
  std::unordered_map<Var *, IntRange> params;  // the positional formals
  std::unordered_map<Var *, int> param_visits;
  std::vector<IntRange> rets;
  std::vector<int> ret_visits;
  bool called = false;
  int within = 0;  // as one call gives its formals: how many calls deep may follow
  bool stale = true;  // (up) an input changed since it was computed
  std::set<std::pair<int, std::string>> reads;  // the fields it read
  std::vector<PNode *> order;
  std::unordered_map<Var *, IntRange> val;
  std::unordered_map<Var *, int> visits;
  std::unordered_map<Var *, PNode *> def;  // the node (a phi or phy has its own)
  std::unordered_map<Var *, PNode *> host;
  std::unordered_set<PNode *> reached;
  bool grew = false;
  int rounds = 0;

  // What IFA knows: the hull of the constants, when it is only constants.
  IntRange known(Var *v) {
    if (!v) return IntRange::full();
    if (v->sym == sym_true) return IntRange::of(1, 1);
    if (v->sym == sym_false) return IntRange::of(0, 0);
    if (v->sym && v->sym->is_constant && v->sym->imm.const_kind == IF1_NUM_KIND_INT)
      return IntRange::of(v->sym->imm.v_int64, v->sym->imm.v_int64);
    return known(make_AVar(v, es));
  }
  static IntRange known(AVar *av) {
    if (!av || !av->out || !av->out->n) return IntRange::full();
    IntRange r;
    bool nz = true;
    for (CreationSet *cs : *av->out) {
      if (!cs) continue;
      Sym *s = cs->sym;
      if (s && s->is_constant && s->imm.const_kind == IF1_NUM_KIND_INT) {
        r = r.join(IntRange::of(s->imm.v_int64, s->imm.v_int64));
        nz = nz && s->imm.v_int64 != 0;
      } else return IntRange::full();
    }
    if (r.empty()) return IntRange::full();
    r.nz = nz;
    return r.norm();
  }
  IntRange get(Var *v) {
    if (!v) return IntRange::full();
    if (!def.count(v)) {
      auto pit = params.find(v);
      return pit == params.end() ? known(v) : pit->second.meet(known(v));
    }
    auto it = val.find(v);
    return it == val.end() ? IntRange{} : it->second;
  }
  bool is_int(Var *v) {
    AVar *av = v ? make_AVar(v, es) : nullptr;
    if (!av || !av->out || !av->out->n) return false;
    for (CreationSet *cs : *av->out) {
      if (!cs) continue;
      Sym *t = cs->sym && cs->sym->is_constant ? cs->sym->type : cs->sym;
      if (t != sym_int64) return false;
    }
    return true;
  }
  // `true` and `false` are 1 and 0, so a flag decides a branch it is
  // passed to, as a number does.
  bool is_bool(Var *v) {
    if (v && (v->sym == sym_true || v->sym == sym_false)) return true;
    AVar *av = v ? make_AVar(v, es) : nullptr;
    if (!av || !av->out || !av->out->n) return false;
    for (CreationSet *cs : *av->out)
      if (cs && cs->sym != sym_bool && cs->sym != sym_true && cs->sym != sym_false &&
          !(cs->sym && cs->sym->is_constant && cs->sym->type == sym_bool)) return false;
    return true;
  }
  // What flows out of this contour: to a call, a result or a field.
  IntRange out_of(Var *v) { return is_int(v) || is_bool(v) ? get(v) : IntRange::full(); }
  void put(Var *v, IntRange r, bool merge) {
    if (!v) return;
    r = r.meet(known(v));
    IntRange &cur = val[v];
    if (w->widen) {
      r = cur.join(r);
      if (r == cur) return;
      if (merge && ++visits[v] > 3 && !cur.empty()) {
        if (visits[v] > 16) {
          if (r.lo < cur.lo) r.lo = INT64_MIN;
          if (r.hi > cur.hi) r.hi = INT64_MAX;
          r = r.norm();
        } else {
          r = w->toward(cur, r);
        }
      }
    } else {
      r = r.meet(cur);
      if (r == cur) return;
    }
    cur = r;
    grew = true;
  }
  static int succ_index(PNode *pn, PNode *s) {
    for (int i = 0; i < pn->cfg_succ.n; ++i) if (pn->cfg_succ[i] == s) return i;
    return -1;
  }
  // The operands of a comparison or an operator, and its primitive.
  static int op_of(PNode *pn, Var **a, Var **b) {
    if (!pn || !pn->code || pn->code->kind != Code_SEND) return -1;
    if (pn->rvals.n >= 4 && pn->rvals[1] && pn->rvals[1]->sym && pn->rvals[1]->sym->name &&
        pn->rvals[0] && pn->rvals[0]->sym == sym_primitive) {
      const char *n = pn->rvals[1]->sym->name;
      *a = pn->rvals[2];
      *b = pn->rvals[3];
      if (!strcmp(n, "wb_eq")) return P_prim_equal;
      if (!strcmp(n, "wb_ne")) return P_prim_notequal;
      return -1;
    }
    if (!pn->prim || pn->rvals.n != 4) return -1;
    *a = pn->rvals[1];
    *b = pn->rvals[3];
    return pn->prim->index;
  }
  // Can the edge `pn` -> successor `i` be taken?
  bool edge(PNode *pn, int i) {
    if (!reached.count(pn)) return false;
    if (!pn->code || pn->code->kind != Code_IF || pn->cfg_succ.n != 2 || !pn->rvals.n) return true;
    IntRange c = get(pn->rvals[0]);
    if (c.empty()) return false;
    return i == 0 ? !(c.lo == 0 && c.hi == 0) : !c.nz;
  }
  // What `v`, now `r`, may be when `cond` is `truth`.
  IntRange where(Var *cond, bool truth, Var *v, IntRange r, int depth) {
    if (depth > 12 || r.empty() || !cond) return r;
    IntRange c = get(cond);
    if (def.count(cond) && c.empty()) return IntRange{};
    if (truth ? (c.lo == 0 && c.hi == 0) : (!c.empty() && c.nz)) return IntRange{};
    auto it = def.find(cond);
    if (it == def.end()) return r;
    PNode *d = it->second, *h = host[cond];
    if (d != h) {
      if (d->rvals.n == 1) return where(d->rvals[0], truth, v, r, depth + 1);  // a phy: the same value
      // A phi: through each way in that can give `truth`, with the branches
      // on that way (`and` and `or` are nested ifs).
      PNode *vp = nullptr;
      if (auto vi = def.find(v); vi != def.end() && vi->second != h && host[v] == h && vi->second->rvals.n > 1) vp = vi->second;
      IntRange out;
      for (int i = 0; i < d->rvals.n && i < h->cfg_pred.n; ++i) {
        PNode *p = h->cfg_pred[i];
        if (!edge(p, succ_index(p, h))) continue;
        int k = slot(h, p);
        if (k < 0 || k >= d->rvals.n) return r;
        Var *vi = vp && k < vp->rvals.n ? vp->rvals[k] : v;
        IntRange x = vp ? get(vi).meet(r) : r;
        x = where(d->rvals[k], truth, vi, x, depth + 1);
        out = out.join(way_in(p, h, vi, x, depth + 1));
      }
      return out;
    }
    if (!d->code) return r;
    if (d->code->kind == Code_MOVE) {
      for (int i = 0; i < d->lvals.n && i < d->rvals.n; ++i)
        if (d->lvals[i] == cond) return where(d->rvals[i], truth, v, r, depth + 1);
      return r;
    }
    if (d->code->kind == Code_SEND && d->prim && (d->prim->index == P_prim_lnot || d->prim->index == P_prim_not))
      return where(d->rvals[d->rvals.n - 1], !truth, v, r, depth + 1);
    Var *a = nullptr, *b = nullptr;
    int op = op_of(d, &a, &b);
    if (op < 0) return r;
    if (!truth) op = range_op_not(op);
    if (op < 0 || !is_int(a) || !is_int(b)) return r;
    if (same(a, v)) r = range_where(op, r, get(b));
    if (same(b, v)) r = range_where(range_op_swap(op), r, get(a));
    return r;
  }
  // The value a phi at `h` takes on the way in from `p` (in a function IFA
  // copied, `h` still names its ways in by the original's nodes), or -1.
  int slot(PNode *h, PNode *p) {
    PNode *was = nullptr;
    if (auto it = node_was.find(p); it != node_was.end()) was = it->second;
    for (int i = 0; i < h->cfg_pred_index.n; ++i) {
      PNode *k = h->cfg_pred_index.v[i].key;
      if (k && (k == p || k == was)) return h->cfg_pred_index.v[i].value;
    }
    return -1;
  }
  // One value under two names: SSU's splits and moves copy it.
  Var *root(Var *v) {
    for (int n = 0; n < 32; ++n) {
      auto it = def.find(v);
      if (it == def.end()) return v;
      PNode *d = it->second;
      if (d != host[v]) { if (d->rvals.n != 1) return v; v = d->rvals[0]; continue; }
      if (!d->code || d->code->kind != Code_MOVE) return v;
      int i = 0;
      while (i < d->lvals.n && d->lvals[i] != v) ++i;
      if (i >= d->rvals.n) return v;
      v = d->rvals[i];
    }
    return v;
  }
  bool same(Var *a, Var *b) { return a == b || root(a) == root(b); }
  // The branches passed on the only way back from `p` (which goes to `to`).
  IntRange way_in(PNode *p, PNode *to, Var *v, IntRange r, int depth) {
    Var *rv = root(v);
    for (int n = 0; n < 64 && p && !r.empty(); ++n) {
      if (p->code && p->code->kind == Code_IF && p->cfg_succ.n == 2 && p->rvals.n)
        r = where(p->rvals[0], succ_index(p, to) == 0, v, r, depth + 1);
      if (auto h = host.find(rv); h != host.end() && h->second == p) break;
      if (p->cfg_pred.n != 1) break;
      to = p;
      p = p->cfg_pred[0];
    }
    return r;
  }

  void node(PNode *pn) {
    if (pn == f->entry) reached.insert(pn);
    for (PNode *p : pn->cfg_pred) if (p && edge(p, succ_index(p, pn)) && reached.insert(pn).second) grew = true;
    if (!reached.count(pn)) return;
    for (PNode *m : pn->phi) {
      if (!m || !m->lvals.n) continue;
      IntRange r;
      for (PNode *p : pn->cfg_pred) {
        if (!p || !edge(p, succ_index(p, pn))) continue;
        int i = slot(pn, p);
        r = r.join(i >= 0 && i < m->rvals.n ? get(m->rvals[i]) : IntRange::full());
      }
      put(m->lvals[0], r, true);
    }
    if (pn->code && pn->code->kind == Code_MOVE) {
      for (int i = 0; i < pn->lvals.n; ++i) put(pn->lvals[i], i < pn->rvals.n ? get(pn->rvals[i]) : IntRange::full(), false);
    } else if (pn->code && pn->code->kind == Code_SEND) {
      Var *a = nullptr, *b = nullptr;
      int op = op_of(pn, &a, &b);
      IntRange r = IntRange::full();
      bool wraps = false;
      if (op >= 0 && a && b && is_int(a) && is_int(b)) {
        IntRange x = get(a), y = get(b);
        if (range_op_not(op) >= 0) {
          bool may = !range_where(op, x, y).empty(), may_not = !range_where(range_op_not(op), x, y).empty();
          if (op == P_prim_equal && x.nz && y.lo == 0 && y.hi == 0) may = false;
          r = may ? IntRange::of(may_not ? 0 : 1, 1) : may_not ? IntRange::of(0, 0) : IntRange{};
        } else r = range_arith(op, x, y, &wraps);
        if (op == P_prim_mult && !wraps && same(a, b)) r = r.meet({0, INT64_MAX, false});  // a square
      } else if (pn->prim && pn->prim->index == P_prim_period) {
        r = field_read(pn);
      } else if (pn->prim && pn->prim->index == P_prim_setter) {
        if (pn->rvals.n >= 5) field_store(pn);
      }
      // A call: what each function it may reach returns.
      if (!pn->prim || pn->prim->index == P_prim_apply) {
        if (Vec<AEdge *> *edges = edges_at(pn)) {
          bool any = false;
          std::vector<IntRange> got(static_cast<size_t>(pn->lvals.n));
          for (AEdge *e : *edges) {
            if (!e || !e->to) continue;
            auto to = w->of.find(e->to);
            std::vector<IntRange> here;
            const bool only = within > 0 && to != w->of.end() && w->results_in(e, given(e), within - 1, &here);
            for (size_t i = 0; i < got.size(); ++i) {
              IntRange all = to == w->of.end() ? IntRange::full()
                             : i < to->second->rets.size() ? to->second->rets[i] : IntRange{};
              got[i] = got[i].join(!only ? all : i < here.size() ? here[i].meet(all) : IntRange{});
            }
            any = true;
          }
          if (any) {
            for (int i = 0; i < pn->lvals.n; ++i) put(pn->lvals[i], got[static_cast<size_t>(i)], false);
            goto done;
          }
        }
      }
      for (Var *v : pn->lvals) put(v, r, false);
    done:;
    } else {
      for (Var *v : pn->lvals) put(v, IntRange::full(), false);
    }
    for (PNode *m : pn->phy) {
      if (!m || !m->rvals.n) continue;
      IntRange r = get(m->rvals[0]);
      const bool test = pn->code && pn->code->kind == Code_IF && pn->cfg_succ.n == 2 && pn->rvals.n;
      for (int i = 0; i < m->lvals.n; ++i) {
        IntRange x = !edge(pn, i) ? IntRange{} : test ? where(pn->rvals[0], i == 0, m->rvals[0], r, 0) : r;
        put(m->lvals[i], x, false);
      }
    }
  }
  // A function IFA copied: its contours' call edges are keyed by the
  // original's nodes, and hold the original's variables.
  std::unordered_map<PNode *, PNode *> node_was;
  std::unordered_map<Var *, Var *> var_now;
  Vec<AEdge *> *edges_at(PNode *pn) {
    if (Vec<AEdge *> *e = es->out_edge_map.get(pn)) return e;
    auto it = node_was.find(pn);
    return it == node_was.end() ? nullptr : es->out_edge_map.get(it->second);
  }
  static const char *field_name(PNode *pn) {
    return pn->rvals.n > 3 && pn->rvals[3] && pn->rvals[3]->sym ? pn->rvals[3]->sym->name : nullptr;
  }
  IntRange field_read(PNode *pn) {
    const char *name = field_name(pn);
    AVar *o = pn->rvals.n > 1 && pn->rvals[1] ? make_AVar(pn->rvals[1], es) : nullptr;
    if (!name || !o || !o->out || !o->out->n) return IntRange::full();
    IntRange r;
    for (CreationSet *cs : *o->out) {
      if (!cs) continue;
      if (w->untracked.count(cs->id)) return IntRange::full();
      reads.insert({cs->id, name});
      if (auto it = w->fields.find({cs->id, name}); it != w->fields.end()) r = r.join(it->second);
    }
    return r;
  }
  void field_store(PNode *pn) {
    const char *name = field_name(pn);
    AVar *o = make_AVar(pn->rvals[1], es);
    if (!name || !o || !o->out) return;
    Var *x = pn->rvals[pn->rvals.n - 1];
    IntRange r = out_of(x);
    for (CreationSet *cs : *o->out) if (cs) stores.emplace_back(std::make_pair(cs->id, std::string(name)), r);
  }
  std::vector<std::pair<std::pair<int, std::string>, IntRange>> stores;

  void setup() {
    if (f->nmap)
      for (int i = 0; i < f->nmap->n; ++i)
        if (f->nmap->v[i].key && f->nmap->v[i].value) node_was[f->nmap->v[i].value] = f->nmap->v[i].key;
    if (f->vmap)
      for (int i = 0; i < f->vmap->n; ++i)
        if (f->vmap->v[i].key && f->vmap->v[i].value) var_now[f->vmap->v[i].key] = f->vmap->v[i].value;
    for (int i = 0; i < f->positional_arg_positions.n; ++i)
      if (Var *v = f->args.get(f->positional_arg_positions[i])) params[v] = IntRange{};
    std::unordered_set<PNode *> seen;
    std::vector<std::pair<PNode *, int>> st;
    if (f->entry) { st.push_back({f->entry, 0}); seen.insert(f->entry); }
    while (!st.empty()) {
      PNode *p = st.back().first;
      if (st.back().second < p->cfg_succ.n) {
        PNode *s = p->cfg_succ[st.back().second++];
        if (s && seen.insert(s).second) st.push_back({s, 0});
      } else { order.push_back(p); st.pop_back(); }
    }
    std::reverse(order.begin(), order.end());
    for (PNode *p : order) {
      auto note = [&](PNode *m) { for (Var *v : m->lvals) if (v) { def[v] = m; host[v] = p; } };
      for (PNode *m : p->phi) if (m) note(m);
      note(p);
      for (PNode *m : p->phy) if (m) note(m);
      for (Var *v : p->rvals)
        if (v && v->sym && v->sym->is_constant && v->sym->imm.const_kind == IF1_NUM_KIND_INT) {
          int64_t k = v->sym->imm.v_int64;
          w->steps.push_back(k);
          if (k > INT64_MIN) w->steps.push_back(k - 1);
          if (k < INT64_MAX) w->steps.push_back(k + 1);
        }
    }
  }
  void all_params_full() { for (auto &[v, r] : params) r = IntRange::full(); }
  void sweep() { stores.clear(); for (PNode *p : order) node(p); }
  // Up, to this contour's own fixed point.
  void up() { do { grew = false; ++rounds; sweep(); } while (grew); }
  std::vector<IntRange> returned() {
    std::vector<IntRange> out;
    for (PNode *pn : order) {
      if (!reached.count(pn) || !pn->code || pn->code->kind != Code_SEND || !pn->prim || pn->prim->index != P_prim_reply) continue;
      for (int i = 3; i < pn->rvals.n; ++i) {
        if (out.size() <= static_cast<size_t>(i - 3)) out.resize(static_cast<size_t>(i - 2));
        out[static_cast<size_t>(i - 3)] = out[static_cast<size_t>(i - 3)].join(out_of(pn->rvals[i]));
      }
    }
    return out;
  }
  // The callee's formals as call `e` (from this contour) gives them.
  std::unordered_map<Var *, IntRange> given(AEdge *e) {
    std::unordered_map<Var *, IntRange> out;
    Fun *g = e->to->fun;
    for (int i = 0; i < g->positional_arg_positions.n; ++i) {
      MPosition *at = g->positional_arg_positions[i];
      Var *v = g->args.get(at);
      if (!v) continue;
      AVar *a = e->args.get(at);
      Var *x = a && a->contour_is_entry_set && a->contour == es ? a->var : nullptr;
      if (auto it = var_now.find(x); x && it != var_now.end()) x = it->second;
      out[v] = !a ? IntRange::full() : x ? out_of(x) : known(a);
    }
    return out;
  }
  template <class F> void each_call(F &&fn) {
    for (PNode *pn : order) {
      if (!reached.count(pn)) continue;
      if (Vec<AEdge *> *edges = edges_at(pn))
        for (AEdge *e : *edges) if (e && e->to) fn(pn, e);
    }
  }
};

bool new_made(CreationSet *cs) {
  bool any = false;
  for (AVar *d : cs->defs) {
    if (!d) continue;
    any = true;
    if (!d->var || !d->var->def || !d->var->def->prim || d->var->def->prim->index != P_prim_new) return false;
  }
  return any;
}

struct RangeAnalysis {
  RangeWorld w;
  std::vector<std::unique_ptr<RangePass>> own;
  int rounds = 0;
  double ms = 0;
  std::map<std::string, std::vector<IntRange>> answered;  // `results_in`, by contour and arguments
  int answers = 0;

  explicit RangeAnalysis(FA *fa) {
    auto t0 = std::chrono::steady_clock::now();
    for (CreationSet *cs : fa->css) if (cs && !new_made(cs)) w.untracked.insert(cs->id);
    for (Fun *f : fa->funs) {
      if (!f || !f->entry) continue;
      for (EntrySet *es : f->ess) {
        if (!es) continue;
        own.push_back(std::make_unique<RangePass>());
        RangePass *p = own.back().get();
        p->w = &w;
        p->f = f;
        p->es = es;
        w.passes[es->id] = p;
        w.of[es] = p;
        p->setup();
        for (PNode *pn : p->order) outside(pn, es);
      }
    }
    std::sort(w.steps.begin(), w.steps.end());
    w.steps.erase(std::unique(w.steps.begin(), w.steps.end()), w.steps.end());
    Fun *top = if1->top ? if1->top->fun : nullptr;
    for (auto &[id, p] : w.passes)
      if (p->f == top || w.external.count(p->f)) { p->called = true; p->all_params_full(); }
    do { w.grew = false; ++rounds; round(); } while (w.grew);
    w.results_in = [this](AEdge *e, const std::unordered_map<Var *, IntRange> &in, int deep, std::vector<IntRange> *out) {
      RangePass *p = w.of[e->to];
      if (answers > 2000) return false;  // enough: what every call returns is sound too
      std::string key = std::to_string(p->es->id) + "/" + std::to_string(deep);
      for (int i = 0; i < p->f->positional_arg_positions.n; ++i) {
        Var *v = p->f->args.get(p->f->positional_arg_positions[i]);
        auto it = in.find(v);
        key += it == in.end() ? " ?" : " " + it->second.text();
      }
      auto it = answered.find(key);
      if (it == answered.end()) {
        ++answers;
        it = answered.emplace(key, as_called(p, in, deep)->returned()).first;
      }
      *out = it->second;
      return true;
    };
    // Down again, from a sound answer: any number of sweeps is safe.
    w.widen = false;
    for (int i = 0; i < 2; ++i) round();
    ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  }
  // What a node lets code the analysis doesn't see do: call a function it is
  // given, write an object by a computed index.
  void outside(PNode *pn, EntrySet *es) {
    if (!pn->code || pn->code->kind != Code_SEND) return;
    if (pn->prim && pn->prim->index == P_prim_set_index_object && pn->rvals.n > 1) {
      AVar *o = make_AVar(pn->rvals[1], es);
      if (o && o->out) for (CreationSet *cs : *o->out) if (cs) w.untracked.insert(cs->id);
    }
    if (!pn->rvals.n || !pn->rvals[0] || pn->rvals[0]->sym != sym_primitive) return;
    if (pn->prim && (pn->prim->index == P_prim_reply || pn->prim->index == P_prim_new)) return;
    for (int i = 2; i < pn->rvals.n; ++i) {
      AVar *a = pn->rvals[i] ? make_AVar(pn->rvals[i], es) : nullptr;
      if (a && a->out) for (CreationSet *cs : *a->out) function_in(cs, 0);
    }
  }
  void function_in(CreationSet *cs, int depth) {
    if (!cs || depth > 2) return;
    if (cs->sym && cs->sym->is_fun && cs->sym->fun) w.external.insert(cs->sym->fun);
    if (cs->sym == sym_closure || (cs->sym && cs->sym->type == sym_closure))
      for (AVar *v : cs->vars) if (v && v->out) for (CreationSet *x : *v->out) function_in(x, depth + 1);
  }
  void round() {
    std::map<std::pair<int, std::string>, IntRange> stored;
    std::map<RangePass *, std::unordered_map<Var *, IntRange>> passed;
    for (auto &[id, p] : w.passes) {
      // (Up, what an unchanged contour gives was joined in already.)
      if (!p->called || (w.widen && !p->stale)) continue;
      p->stale = false;
      if (w.widen) p->up(); else p->sweep();
      for (auto &[k, r] : p->stores) stored[k] = stored[k].join(r);
      auto ret = p->returned();
      if (p->rets.size() < ret.size()) { p->rets.resize(ret.size()); p->ret_visits.resize(ret.size()); }
      for (size_t i = 0; i < ret.size(); ++i)
        if (w.merge(p->rets[i], ret[i], p->ret_visits[i]))
          for (AEdge *e : p->es->edges)
            if (e) if (auto c = w.of.find(e->from); c != w.of.end()) c->second->stale = true;
      p->each_call([&](PNode *, AEdge *e) {
        auto to = w.of.find(e->to);
        if (to == w.of.end()) return;
        auto &in = passed[to->second];
        for (auto &[v, r] : p->given(e)) in[v] = in[v].join(r);
        if (!to->second->called) to->second->called = w.grew = true;
      });
    }
    for (auto &[k, r] : stored)
      if (w.merge(w.fields[k], r, w.field_visits[k]))
        for (auto &[id, p] : w.passes) if (p->reads.count(k)) p->stale = true;
    for (auto &[q, in] : passed) {
      if (w.external.count(q->f)) continue;
      for (auto &[v, r] : in) if (auto it = q->params.find(v); it != q->params.end() && w.merge(it->second, r, q->param_visits[v])) q->stale = true;
    }
  }
  // A call in which `y`, the divisor at `pn` in contour `p`, is always zero.
  // (`calls_into`: found once, at the first question.)
  struct CallIn { RangePass *from; PNode *at; AEdge *e; };
  std::unordered_map<EntrySet *, std::vector<CallIn>> into;
  bool have_into = false;
  const std::vector<CallIn> &calls_into(RangePass *p) {
    if (!have_into) {
      have_into = true;
      for (auto &[id, c] : w.passes)
        if (c->called) c->each_call([&, c = c](PNode *at, AEdge *e) { into[e->to].push_back({c, at, e}); });
    }
    return into[p->es];
  }
  static bool only_zero(const IntRange &r) { return !r.empty() && r.lo == 0 && r.hi == 0; }
  template <class F> void zero_in_calls(RangePass *p, const std::vector<PNode *> &divisions, F &&found) {
    if (divisions.empty()) return;
    auto look = [&](const std::unordered_map<Var *, IntRange> &in, PNode *at) {
      auto q = as_called(p, in);
      for (PNode *pn : divisions) {
        Var *x = nullptr, *y = nullptr;
        RangePass::op_of(pn, &x, &y);
        if (q->reached.count(pn) && only_zero(q->get(y))) found(pn, at);
      }
    };
    // (The program itself, and what C may call: no call to name.)
    if (p->f == (if1->top ? if1->top->fun : nullptr) || w.external.count(p->f)) look(p->params, nullptr);
    for (const CallIn &c : calls_into(p)) look(c.from->given(c.e), c.at);
  }
  // Contour `p` as one call gives its formals: what is so in that call only,
  // with what the calls in it return then (`deep` calls down): a test may be
  // a function of its own (`if positive(n) { a / n }`).
  std::unique_ptr<RangePass> as_called(RangePass *p, const std::unordered_map<Var *, IntRange> &params, int deep = 3) {
    const bool was_widen = w.widen, was_grew = w.grew;
    auto q = std::make_unique<RangePass>(*p);
    q->within = deep;
    q->val.clear();
    q->visits.clear();
    q->reached.clear();
    q->called = true;
    for (auto &[v, r] : params) if (auto it = q->params.find(v); it != q->params.end()) it->second = r.meet(it->second);
    w.widen = true;
    q->up();
    w.widen = false;
    for (int i = 0; i < 2; ++i) q->sweep();
    w.widen = was_widen;
    w.grew = was_grew;
    return q;
  }
};

// `LANGWB_CHECK_RANGES=1`: `wb_range_probe(v, id)`, written by the lowering at
// operands, results and arguments, tests `v` against its range over every
// contour (`ifa_session().probe_ranges`) as the program runs.
void note_probe_ranges() {
  ifa_session().probe_ranges.clear();
  if (!g_range_probes) return;
  RangeAnalysis a(pdb->fa);
  for (auto &[id, p] : a.w.passes)
    for (PNode *pn : p->order) {
      if (!pn->code || pn->code->kind != Code_SEND || pn->rvals.n < 4 || !pn->rvals[1] || !pn->rvals[1]->sym ||
          !pn->rvals[1]->sym->name || strcmp(pn->rvals[1]->sym->name, "wb_range_probe")) continue;
      IntRange &r = ifa_session().probe_ranges[std::strtoll(pn->rvals[3]->sym->constant, nullptr, 10)];
      if (p->called && p->reached.count(pn)) r = r.join(p->is_int(pn->rvals[2]) ? p->get(pn->rvals[2]) : IntRange::full());
    }
}

void debug_ranges(FA *fa) {
  const char *want = std::getenv("LANGWB_DEBUG_RANGES");
  if (!fa || !want) return;
  RangeAnalysis a(fa);
  int most = 0, sums = 0, kept = 0;
  std::string out;
  auto verdict = [](IntRange r) { return r.empty() ? "" : r.nz ? ": never zero" : r.lo == 0 && r.hi == 0 ? ": ALWAYS ZERO" : ": may be zero"; };
  auto place = [](const syntax::SyntaxObj *at) { return at ? std::to_string(at->line) + ":" + std::to_string(at->col) : std::string("?"); };
  for (auto &[id, p] : a.w.passes) {
    most = std::max(most, p->rounds);
    std::vector<PNode *> open;
    for (PNode *pn : p->order) {
      Var *x = nullptr, *y = nullptr;
      int op = RangePass::op_of(pn, &x, &y);
      if (*want == '2') for (Var *v : pn->lvals) if (v && p->is_int(v)) out += "    " + std::string(v->sym && v->sym->name ? v->sym->name : "_") + " " + p->get(v).text() + "\n";
      if (op < 0 || !x || !y || !p->is_int(x) || !p->is_int(y)) continue;
      const syntax::SyntaxObj *at = code_node(pn);
      if (!at || at->line <= 0) continue;
      const bool on = p->called && p->reached.count(pn);
      if (on && (op == P_prim_add || op == P_prim_subtract || op == P_prim_mult)) {
        bool wraps = false;
        range_arith(op, p->get(x), p->get(y), &wraps);
        ++sums;
        kept += !wraps;
        if (*want == '3')
          out += std::string("  sum ") + (at->file ? at->file : "?") + ":" + place(at) + " " + (op == P_prim_add ? "+" : op == P_prim_subtract ? "-" : "*") +
                 (wraps ? " may wrap: " : " fits: ") + p->get(x).text() + " and " + p->get(y).text() + "\n";
      }
      if (op != P_prim_div && op != P_prim_mod) continue;
      IntRange r = on ? p->get(y) : IntRange{};
      out += "  " + place(at) + " in " + fun_shown(p->f, false) + ": divisor " + r.text() + verdict(r) + "\n";
      if (!r.empty() && !r.nz && !(r.lo == 0 && r.hi == 0)) open.push_back(pn);
    }
    // Where it may be zero: is it always, in some call?
    a.zero_in_calls(p, open, [&, p = p](PNode *pn, PNode *from) {
      out += "  " + place(code_node(pn)) + " in " + fun_shown(p->f, false) + ": ALWAYS ZERO in the call at " + place(code_node(from)) + "\n";
    });
  }
  std::fprintf(stderr, "ranges: %zu contours, at most %d rounds in one, %d over calls, %d of %d + - * can't wrap, %.2f ms\n%s",
               a.w.passes.size(), most, a.rounds, kept, sums, a.ms, out.c_str());
}

// The ranges compile-time code may ask for (`analysis_int_zero`), at the nodes
// of operators' operands and results and calls' arguments and results: where
// a variable is used, since a test before it narrows it. They are the
// places `LANGWB_CHECK_RANGES` tests.
void set_int_attrs(FA *fa, const NodeSymMap &node_syms, const CallSymMap &call_syms, AnalysisAttrs *out) {
  if (!fa || !ifa_session().int_ranges) return;
  RangeAnalysis a(fa);
  struct Found { IntRange r; const syntax::SyntaxObj *node = nullptr, *call = nullptr; };
  std::map<uint64_t, Found> found;
  auto add = [&](uint64_t id, const syntax::SyntaxObj *n, RangePass *p, Var *v) {
    Found &f = found[id];
    if (n) f.node = n;
    f.r = f.r.join(p->is_int(v) ? p->get(v) : IntRange::full());
  };
  std::unordered_set<uint64_t> not_int;
  for (auto &[id, p] : a.w.passes) {
    if (!p->called) continue;
    for (PNode *pn : p->order) {
      if (!p->reached.count(pn) || !pn->code || pn->code->kind != Code_SEND) continue;
      Var *x = nullptr, *y = nullptr;
      if (RangePass::op_of(pn, &x, &y) >= 0 && x && y) {
        auto it = ifa_session().range_operators.find(code_node(pn));
        if (it == ifa_session().range_operators.end()) continue;
        for (auto [n, v] : {std::pair{it->second.lhs, x}, std::pair{it->second.rhs, y},
                            std::pair{it->second.whole, pn->lvals.n ? pn->lvals[0] : nullptr}}) {
          if (!v) continue;
          if (p->is_int(v)) add(n->node_id, n, p, v); else not_int.insert(n->node_id);
        }
        continue;
      }
      if (!pn->lvals.n || !pn->lvals[0]) continue;
      auto it = call_syms.find(pn->lvals[0]->sym);
      if (it == call_syms.end()) continue;
      auto give = [&](uint64_t nid, Var *v) {
        if (p->is_int(v)) add(nid, nullptr, p, v); else not_int.insert(nid);
      };
      give(it->second.call_node_id, pn->lvals[0]);
      for (uint64_t nid : it->second.arg_node_ids) {
        auto s = node_syms.find(nid);
        if (s == node_syms.end()) continue;
        for (Var *v : pn->rvals) if (v && v->sym == s->second) { give(nid, v); break; }
      }
    }
  }
  // A divisor that is zero: always, in some contours, or in some calls of
  // one. Each must be so, and reached, in a call taken by itself: what every
  // call gives, joined, may take a branch no call does.
  std::unordered_set<uint64_t> divisors, confirmed;
  for (auto &[id, p] : a.w.passes) {
    if (!p->called) continue;
    std::vector<PNode *> open;
    for (PNode *pn : p->order) {
      Var *x = nullptr, *y = nullptr;
      int op = RangePass::op_of(pn, &x, &y);
      if ((op != P_prim_div && op != P_prim_mod) || !p->reached.count(pn) || !y || !p->is_int(y)) continue;
      auto it = ifa_session().range_operators.find(code_node(pn));
      if (it == ifa_session().range_operators.end()) continue;
      Found &f = found[it->second.rhs->node_id];
      divisors.insert(it->second.rhs->node_id);
      const IntRange r = p->get(y);
      if (!f.r.nz && !r.nz) open.push_back(pn);
    }
    a.zero_in_calls(p, open, [&](PNode *pn, PNode *from) {
      const uint64_t rhs = ifa_session().range_operators[code_node(pn)].rhs->node_id;
      confirmed.insert(rhs);
      if (Found &f = found[rhs]; from && !f.call && !RangeAnalysis::only_zero(f.r)) f.call = code_node(from);
    });
  }
  for (auto &[id, f] : found) {
    if (f.r.empty() || not_int.count(id)) continue;
    auto set = [&](uint64_t nid) {
      const NodeAttr *have = out->get(nid);
      NodeAttr attr = have ? *have : NodeAttr{};
      attr.int_known = true;
      attr.int_lo = f.r.lo;
      attr.int_hi = f.r.hi;
      attr.int_zero = f.r.nz ? 0 : RangeAnalysis::only_zero(f.r) && (!divisors.count(id) || confirmed.count(id)) ? 1 : 2;
      attr.int_zero_call = f.call;
      out->set(nid, std::move(attr));
    };
    set(id);
    // `(n)` and `n` are one value: hover is on the inner one.
    for (const syntax::SyntaxObj *n = f.node; n && !n->is_terminal;) {
      if (n->children.size() == 1) n = n->children[0];
      else if (n->core.kind == parse::CoreFormKind::Paren && n->core.inner >= 0 &&
               static_cast<size_t>(n->core.inner) < n->children.size()) n = n->children[static_cast<size_t>(n->core.inner)];
      else break;
      if (n && !found.count(n->node_id)) set(n->node_id);
    }
  }
}


// `live_only`: what a value with no type gives (code the contour never runs) is
// not followed.
void compute_param_modes_in(FA *fa, bool live_only) {
  ifa_session().param_modes.clear();
  if (!fa) return;
  const bool debug = std::getenv("LANGWB_DEBUG_MODES") != nullptr;
  std::vector<EntrySet *> all;
  for (Fun *f : fa->funs) {
    if (!f) continue;
    for (EntrySet *es : f->ess) {
      if (!es || !es->fun) continue;
      all.push_back(es);
      ifa_session().param_modes[es].resize(static_cast<size_t>(es->fun->positional_arg_positions.n));
    }
  }
  // A value of a record type in this contour (one that ownership moves).
  auto owned = [](Var *v, EntrySet *es) {
    if (!v || !v->sym || v->sym->is_constant) return false;
    // make_AVar finds a variable of an enclosing function through the
    // contour's display; one this contour can't see (a node list can hold
    // another nesting level's variables) is not counted.
    const int depth = v->sym->nesting_depth;
    if (depth && depth != es->fun->sym->nesting_depth + 1 && es->display.n < depth) return false;
    AVar *av = make_AVar(v, es);
    if (!av || !av->out) return false;
    for (CreationSet *cs : *av->out) {
      if (cs && cs->sym && cs->sym->type_kind == Type_RECORD) return true;
      // A closure that captures (a partial application) holds its
      // captures: storing it keeps them (Step 17 M3).
      if (cs && cs->sym == sym_closure) return true;
    }
    return false;
  };
  // Whether all a variable may hold is closures that own nothing: no record in
  // what they captured. Such a closure is counted, as a string is, so taking
  // it out by `r.f` is a copy, not a move (FV-91). (By `match`, it moves.)
  std::function<bool(AType *, std::set<CreationSet *> &)> owns_none = [&](AType *t, std::set<CreationSet *> &seen) {
    for (CreationSet *cs : *t) {
      if (!cs) continue;
      if (!cs->sym) return false;
      if (cs->sym->type_kind == Type_RECORD) return false;
      if (cs->sym != sym_closure || !seen.insert(cs).second) continue;
      for (int i = 1; i < cs->vars.n; ++i)
        if (cs->vars[i] && cs->vars[i]->out && !owns_none(cs->vars[i]->out, seen)) return false;
    }
    return true;
  };
  auto counted_closure = [&](Var *v, EntrySet *es) {
    if (!owned(v, es)) return false;
    AVar *av = make_AVar(v, es);
    std::set<CreationSet *> seen;
    return owns_none(av->out, seen);
  };
  // Which parameters a variable's value may be (`whole`), may be a part of
  // (`part`), and whether it may be an object this contour made (`fresh`);
  // for a fresh object, which parameters (or their parts) it may hold
  // (`cwhole`, `cpart`), so a value stored into it and the object sunk later
  // count as that value sunk.
  // Arbitrary-width parameter bitset with zero heap allocation for < 64 params.
  struct ParamMask {
    uint64_t lo = 0;
    std::vector<uint64_t> hi;

    void trim() {
      while (!hi.empty() && hi.back() == 0) hi.pop_back();
    }
    static ParamMask bit(int i) {
      ParamMask m;
      if (i < 0) return m;
      if (i < 64) {
        m.lo = uint64_t{1} << i;
      } else {
        size_t w = static_cast<size_t>(i - 64) / 64;
        m.hi.resize(w + 1, 0);
        m.hi[w] = uint64_t{1} << (static_cast<size_t>(i - 64) % 64);
      }
      return m;
    }
    bool any() const { return lo != 0 || !hi.empty(); }
    explicit operator bool() const { return any(); }
    bool test(int i) const {
      if (i < 0) return false;
      if (i < 64) return (lo & (uint64_t{1} << i)) != 0;
      size_t w = static_cast<size_t>(i - 64) / 64;
      return w < hi.size() && (hi[w] & (uint64_t{1} << (static_cast<size_t>(i - 64) % 64))) != 0;
    }
    ParamMask operator|(const ParamMask &o) const {
      ParamMask r;
      r.lo = lo | o.lo;
      size_t n = std::max(hi.size(), o.hi.size());
      if (n > 0) {
        r.hi.resize(n, 0);
        for (size_t i = 0; i < hi.size(); ++i) r.hi[i] |= hi[i];
        for (size_t i = 0; i < o.hi.size(); ++i) r.hi[i] |= o.hi[i];
      }
      return r;
    }
    ParamMask &operator|=(const ParamMask &o) {
      lo |= o.lo;
      if (o.hi.size() > hi.size()) hi.resize(o.hi.size(), 0);
      for (size_t i = 0; i < o.hi.size(); ++i) hi[i] |= o.hi[i];
      return *this;
    }
    ParamMask operator&(const ParamMask &o) const {
      ParamMask r;
      r.lo = lo & o.lo;
      size_t n = std::min(hi.size(), o.hi.size());
      if (n > 0) {
        r.hi.resize(n, 0);
        for (size_t i = 0; i < n; ++i) r.hi[i] = hi[i] & o.hi[i];
        r.trim();
      }
      return r;
    }
    ParamMask &operator&=(const ParamMask &o) {
      lo &= o.lo;
      if (hi.size() > o.hi.size()) hi.resize(o.hi.size());
      for (size_t i = 0; i < hi.size(); ++i) hi[i] &= o.hi[i];
      trim();
      return *this;
    }
    ParamMask and_not(const ParamMask &o) const {
      ParamMask r;
      r.lo = lo & ~o.lo;
      if (!hi.empty()) {
        r.hi = hi;
        size_t n = std::min(r.hi.size(), o.hi.size());
        for (size_t i = 0; i < n; ++i) r.hi[i] &= ~o.hi[i];
        r.trim();
      }
      return r;
    }
    bool operator==(const ParamMask &o) const { return lo == o.lo && hi == o.hi; }
    bool operator!=(const ParamMask &o) const { return !(*this == o); }
  };
  struct Deriv {
    ParamMask whole{}, part{};
    bool fresh = false;
    ParamMask cwhole{}, cpart{};
    // For a part: the parameter and its field it came out of.
    std::set<std::pair<int, std::string>> origin;
    // Step 17 M5 (W8 a): a borrow of it (`transfer_result_lends`): 1
    // shared, 2 mutable. Returning a borrow is not keeping it.
    int lent = 0;
    // The parts of `part` not read by `r.f`: a `match` took them.
    ParamMask taken{};
  };
  auto bit = [](int i) { return ParamMask::bit(i); };
  auto name_of = [](Sym *s) { return s && s->name ? std::string(s->name) : std::string("?"); };

  auto analyze = [&](EntrySet *es) {
    Fun *f = es->fun;
    auto &modes = ifa_session().param_modes[es];
    bool changed_modes = false;
    // The node being looked at, for a raised mode's site.
    PNode *at = nullptr;
    auto raise = [&](int i, int m, std::string why, int rank = 0) {
      if (i < 0 || static_cast<size_t>(i) >= modes.size()) return;
      if (modes[i].mode > m) return;
      if (modes[i].mode == m) {
        // FO-33: a nearer reason replaces one found first (the mode is the
        // same, so the analysis needn't run again for it).
        if (rank < modes[i].reason_rank) {
          modes[i].reason = std::move(why);
          modes[i].reason_rank = rank;
          modes[i].site = code_node(at);
        }
        return;
      }
      modes[i].mode = m;
      modes[i].reason = std::move(why);
      modes[i].reason_rank = rank;
      modes[i].site = code_node(at);
      changed_modes = true;
    };
    // `held`: the result is a new object that holds it, not it.
    auto set_returns = [&](int i, bool held = false) {
      if (i < 0 || static_cast<size_t>(i) >= modes.size()) return;
      auto &m = modes[i];
      if (!m.returns) {
        m.returns = true;
        m.returns_held = held;
        changed_modes = true;
      } else if (m.returns_held && !held) {
        m.returns_held = false;
        changed_modes = true;
      }
    };
    // An IFA clone's PNodes are copies; its contour's call edges stay keyed
    // by the original's PNodes (`nmap`: original to clone).
    std::unordered_map<PNode *, PNode *> orig_of;
    if (f->nmap) {
      for (int i = 0; i < f->nmap->n; ++i) {
        if (f->nmap->v[i].key && f->nmap->v[i].value) orig_of[f->nmap->v[i].value] = f->nmap->v[i].key;
      }
    }
    auto edges_at = [&](PNode *pn) -> Vec<AEdge *> * {
      if (Vec<AEdge *> *e = es->out_edge_map.get(pn)) return e;
      auto it = orig_of.find(pn);
      return it == orig_of.end() ? nullptr : es->out_edge_map.get(it->second);
    };
    std::unordered_map<Var *, Deriv> d;
    for (int i = 0; i < f->positional_arg_positions.n; ++i) {
      Var *fv = f->args.get(f->positional_arg_positions[i]);
      if (!fv) continue;
      d[fv].whole |= bit(i);
      if (static_cast<size_t>(i) < modes.size()) modes[static_cast<size_t>(i)].owned = owned(fv, es);
    }
    auto get = [&](Var *v) {
      if (live_only && v && v->sym && !v->sym->is_constant) {
        const int depth = v->sym->nesting_depth;
        if (!depth || depth == es->fun->sym->nesting_depth + 1 || es->display.n >= depth) {
          AVar *av = make_AVar(v, es);
          if (av && av->out && !av->out->n) return Deriv{};
        }
      }
      auto it = d.find(v);
      return it == d.end() ? Deriv{} : it->second;
    };
    // What `v` is where it is kept: a counted closure read by `r.f` is no part of a
    // parameter.
    auto got = [&](Var *v) {
      Deriv x = get(v);
      if (x.part.and_not(x.taken) && !x.lent && counted_closure(v, es)) {
        x.part &= x.taken;
        if (!(x.part | x.cpart)) x.origin.clear();
      }
      return x;
    };
    bool grew = false;
    auto add = [&](Var *v, Deriv x) {
      if (!v) return;
      Deriv &cur = d[v];
      Deriv nx{cur.whole | x.whole, cur.part | x.part, cur.fresh || x.fresh, cur.cwhole | x.cwhole,
               cur.cpart | x.cpart, cur.origin};
      nx.origin.insert(x.origin.begin(), x.origin.end());
      nx.lent = cur.lent | x.lent;
      nx.taken = cur.taken | x.taken;
      if (nx.whole != cur.whole || nx.part != cur.part || nx.fresh != cur.fresh || nx.cwhole != cur.cwhole ||
          nx.cpart != cur.cpart || nx.origin.size() != cur.origin.size() || nx.lent != cur.lent ||
          nx.taken != cur.taken) {
        cur = nx;
        grew = true;
      }
    };
    auto join = [](Deriv a, const Deriv &b) {
      Deriv r{a.whole | b.whole, a.part | b.part, a.fresh || b.fresh, a.cwhole | b.cwhole, a.cpart | b.cpart, a.origin};
      r.origin.insert(b.origin.begin(), b.origin.end());
      r.lent = a.lent | b.lent;
      r.taken = a.taken | b.taken;
      return r;
    };
    // Parts moved out (by parameter and field, with why) and fields stored
    // into, to tell a move out that puts a value back (write) from one that
    // doesn't (keep: the function takes the parameter apart).
    std::map<std::pair<int, std::string>, std::pair<std::string, PNode *>> moved_out;
    std::set<std::pair<int, std::string>> stored;
    auto note_moved = [&](const Deriv &x, const std::string &why) {
      for (const auto &o : x.origin) moved_out.emplace(o, std::make_pair(why, at));
    };
    // What sinking a value sinks: the value, and what a fresh one holds.
    auto sunk_whole = [](const Deriv &x) { return x.whole | x.cwhole; };
    auto sunk_part = [](const Deriv &x) { return x.part | x.cpart; };
    auto each_bit = [](const ParamMask &m, auto &&fn) {
      for (uint64_t w = m.lo; w; w &= w - 1) fn(__builtin_ctzll(w));
      for (size_t wi = 0; wi < m.hi.size(); ++wi) {
        for (uint64_t w = m.hi[wi]; w; w &= w - 1) {
          fn(64 + static_cast<int>(wi * 64) + __builtin_ctzll(w));
        }
      }
    };
    auto is_local = [&](Var *v) { return v && v->sym && (!v->sym->in || v->sym->in == f->sym); };
    // One pass over the function: propagate derivations; when `sinks`, also
    // raise modes at the places a value goes.
    auto pass = [&](bool sinks) {
      // SSU merges (phi: every rval into the lval) and splits (phy: the rval
      // into every lval) at branches, hung off each node (a clone copies
      // them there, but not into `fa_phi_PNodes` / `fa_phy_PNodes`).
      for (PNode *p0 : f->fa_all_PNodes) {
        if (!p0) continue;
        for (PNode *pn : p0->phi) {
          if (!pn || !pn->lvals.n) continue;
          for (Var *rv : pn->rvals) if (rv) add(pn->lvals[0], get(rv));
        }
        for (PNode *pn : p0->phy) {
          if (!pn || !pn->rvals.n || !pn->rvals[0]) continue;
          Deriv r = get(pn->rvals[0]);
          for (Var *lv : pn->lvals) if (lv) add(lv, r);
        }
      }
      for (PNode *pn : f->fa_all_PNodes) {
        if (!pn) continue;
        at = pn;
        const bool is_move = !pn->code || pn->code->kind == Code_MOVE;
        if (is_move) {
          // A MOVE pairs lvals with rvals; a phi merges every rval into its lval.
          const bool merge = pn->lvals.n == 1 && pn->rvals.n > 1;
          for (int i = 0; i < pn->rvals.n && (merge || i < pn->lvals.n); ++i) {
            Var *lv = pn->lvals[merge ? 0 : i], *rv = pn->rvals[i];
            if (!lv || !rv) continue;
            Deriv r = get(rv);
            if (sinks && !is_local(lv) && owned(rv, es)) {
              const Deriv r = got(rv);
              each_bit(sunk_whole(r), [&](int k) { raise(k, PM_Keep, "assigns it to '" + name_of(lv->sym) + "'"); });
              each_bit(sunk_part(r), [&](int k) { raise(k, PM_Write, "assigns a part of it to '" + name_of(lv->sym) + "'"); });
              note_moved(r, "assigns its field '%s' to '" + name_of(lv->sym) + "'");
            }
            add(lv, r);
          }
          continue;
        }
        if (pn->code->kind != Code_SEND) continue;
        if (pn->prim) {
          const int idx = pn->prim->index;
          if (idx == P_prim_new || idx == P_prim_make) {
            if (pn->lvals.n && pn->lvals[0]) add(pn->lvals[0], Deriv{{}, {}, true, {}, {}, {}});
            continue;
          }
          if (idx == P_prim_period || idx == P_prim_index_object) {
            if (pn->rvals.n > 1 && pn->lvals.n && pn->lvals[0]) {
              Deriv s = get(pn->rvals[1]);
              // A part of a parameter's object, or what a fresh object holds.
              Deriv ld{s.cwhole, s.whole | s.part | s.cpart, s.fresh && !s.cwhole && !s.cpart, {}, {}, s.origin};
              ld.lent = s.lent;  // a part of a borrow is borrowed
              const syntax::SyntaxObj *n = code_node(pn);
              // (A `match` reads by a call, `variant_field(..)`; `r.f` is at its name.)
              if (!n || n->core.kind == parse::CoreFormKind::App) ld.taken = ld.part;
              if (pn->rvals.n >= 4 && pn->rvals[3] && pn->rvals[3]->sym) {
                each_bit(s.whole, [&](int k) { ld.origin.emplace(k, name_of(pn->rvals[3]->sym)); });
              }
              add(pn->lvals[0], ld);
            }
            continue;
          }
          if (idx == P_prim_setter || idx == P_prim_set_index_object) {
            if (pn->rvals.n < 3) continue;
            Var *self = pn->rvals[1];
            Var *val = pn->rvals[pn->rvals.n - 1];
            std::string fld = pn->rvals.n >= 5 ? name_of(pn->rvals[3]->sym) : std::string("a field");
            Deriv s = get(self), v = got(val);
            const ParamMask s_params = s.whole | s.part;
            const bool fresh_only = s.fresh && !s_params;
            if (fresh_only) {
              {
                Deriv held{{}, {}, true, {}, {}, {}};
                if (owned(val, es)) held = Deriv{{}, {}, true, sunk_whole(v), sunk_part(v), v.origin};
                add(self, held);  // the new object holds the value
              }
              // A parameter's value stored into any object, a new one too, is
              // owned by that object from then on (a part is checked where the
              // object goes).
              if (sinks && owned(val, es)) {
                each_bit(v.whole, [&](int k) { raise(k, PM_Keep, "stores it into field '" + fld + "' of a new object"); });
              }
              continue;
            }
            if (!sinks) continue;
            each_bit(s_params, [&](int k) { raise(k, PM_Write, "stores into its field '" + fld + "'"); });
            each_bit(s.whole, [&](int k) { stored.emplace(k, fld); });
            if (owned(val, es)) {
              each_bit(sunk_whole(v), [&](int k) {
                if (s_params.test(k)) raise(k, PM_Write, "stores it into its own field '" + fld + "'");
                else raise(k, PM_Keep, "stores it into field '" + fld + "' of another object");
              });
              each_bit(sunk_part(v), [&](int k) { raise(k, PM_Write, "moves a part of it into field '" + fld + "'"); });
              note_moved(v, "stores its field '%s' into field '" + fld + "'");
            }
            continue;
          }
          if (idx == P_prim_reply) {
            if (!sinks || pn->rvals.n < 1) continue;
            Var *rv = pn->rvals[pn->rvals.n - 1];
            if (!owned(rv, es)) continue;
            Deriv r = got(rv);
            // A borrow of a parameter (or of a part of it) returned: the
            // caller's argument is lent for as long as the result is used.
            if (r.lent) {
              each_bit(r.whole | r.part, [&](int k) {
                if (k < 0 || static_cast<size_t>(k) >= modes.size()) return;
                if ((modes[k].returns_borrow | r.lent) != modes[k].returns_borrow) {
                  modes[k].returns_borrow |= r.lent;
                  changed_modes = true;
                }
                if (r.lent & 2) raise(k, PM_Write, "returns a mutable borrow of it");
              });
              continue;
            }
            each_bit(r.whole, [&](int k) { raise(k, PM_Keep, "returns it"); set_returns(k); });
            each_bit(r.cwhole.and_not(r.whole), [&](int k) {
              raise(k, PM_Keep, "returns a new object that holds it", 1);
              set_returns(k, true);
            });
            each_bit(sunk_part(r), [&](int k) { raise(k, PM_Write, "returns a part of it"); });
            note_moved(r, "returns its field '%s'");
            continue;
          }
          // A primitive that keeps an argument (`transfer_keeps`): the
          // argument is the primitive's (Own's `drop`).
          if (uint64_t kept = kept_arguments(pn); kept && sinks) {
            std::string pname = pn->prim->index == P_prim_primitive && pn->rvals.n > 1 && pn->rvals[1] &&
                                        pn->rvals[1]->sym && pn->rvals[1]->sym->name
                                    ? std::string(pn->rvals[1]->sym->name)
                                    : std::string("a primitive");
            for (int a = 0; a < 64 && 2 + a < pn->rvals.n; ++a) {
              if (!(kept & (uint64_t{1} << a)) || !pn->rvals[2 + a] || !owned(pn->rvals[2 + a], es)) continue;
              Deriv v = got(pn->rvals[2 + a]);
              const std::string says = kept_says(pn);
              each_bit(sunk_whole(v), [&](int k) {
                raise(k, PM_Keep, says.empty() ? "passes it to '" + pname + "', which keeps it" : says);
              });
              // (Its field, moved: the function has the rest to drop.)
              const bool it = says.size() > 3 && says.ends_with(" it");
              note_moved(v, it ? says.substr(0, says.size() - 2) + "its field '%s'"
                               : "passes its field '%s' to '" + pname + "', which keeps it");
              each_bit(sunk_part(v), [&](int k) { raise(k, PM_Write, "moves a part of it into '" + pname + "'"); });
            }
          }
          // A lend (`transfer_result_lends`): its argument, borrowed.
          if (int how = 0, k = lent_result(pn, &how); k >= 0) {
            if (pn->lvals.n && pn->lvals[0] && 2 + k < pn->rvals.n && pn->rvals[2 + k]) {
              Deriv u = get(pn->rvals[2 + k]);
              u.lent |= how;
              add(pn->lvals[0], u);
            }
            continue;
          }
          // A copy (`transfer_result_copy`) is a new value.
          if (result_is_copy(pn)) {
            if (pn->lvals.n && pn->lvals[0]) add(pn->lvals[0], Deriv{{}, {}, true, {}, {}, {}});
            continue;
          }
          // Any other primitive (`own_ref`, `own_mut`, arithmetic, ...): its
          // result may be any of its arguments.
          if (pn->lvals.n && pn->lvals[0]) {
            Deriv u;
            for (Var *rv : pn->rvals) if (rv) u = join(u, get(rv));
            add(pn->lvals[0], u);
          }
          continue;
        }
        // A call of a function: each callee contour's modes, by position.
        Var *res = pn->lvals.n ? pn->lvals[0] : nullptr;
        if (res) add(res, Deriv{{}, {}, true, {}, {}, {}});  // a result is the caller's to own
        // FO-40: a closure made here holds its captures, as a new object
        // holds its fields: returning or storing it keeps them. Only the
        // lowering of a capturing lambda marks a send Partial_OK (the
        // bridge's default is Partial_NEVER).
        if (res && pn->code->partial == Partial_OK && pn->rvals.n > 1) {
          AVar *rav = make_AVar(res, es);
          bool made_here = false;
          if (rav && rav->out)
            for (CreationSet *cs : *rav->out)
              if (cs && cs->sym == sym_closure) made_here = true;
          // The captures it holds are those its function keeps; one it
          // reads or writes is borrowed (the checker's rule 3 keeps such a
          // closure from being stored or returned).
          Fun *cf = pn->rvals[0] && pn->rvals[0]->sym ? pn->rvals[0]->sym->fun : nullptr;
          auto capture_is = [&](int i, int mode) {
            if (!cf) return mode == PM_Keep;
            for (Fun *h : pdb->fa->funs) {
              if (!h || (h != cf && h->sym != cf->sym && !(h->sym && cf->sym && h->sym->ast && h->sym->ast == cf->sym->ast)))
                continue;
              for (EntrySet *hes : h->ess) {
                auto mit = ifa_session().param_modes.find(hes);
                if (mit != ifa_session().param_modes.end() && static_cast<size_t>(i) < mit->second.size() &&
                    mit->second[static_cast<size_t>(i)].mode == mode)
                  return true;
              }
            }
            return false;
          };
          if (made_here) {
            Deriv held{{}, {}, true, {}, {}, {}};
            for (int i = 1; i < pn->rvals.n; ++i) {
              if (!pn->rvals[i] || !owned(pn->rvals[i], es)) continue;
              Deriv c = got(pn->rvals[i]);
              if (!capture_is(i, PM_Keep)) {
                // One it writes is written wherever the closure is called:
                // by a function it is given to, which has no edge from here
                // (FV-76).
                if (sinks && capture_is(i, PM_Write))
                  each_bit(c.whole | c.part, [&](int k) { raise(k, PM_Write, "makes a closure that writes it", 1); });
                continue;
              }
              held = join(held, Deriv{{}, {}, true, sunk_whole(c), sunk_part(c), c.origin});
            }
            add(res, held);
          }
        }
        Vec<AEdge *> *edges = edges_at(pn);
        if (!edges) continue;
        for (AEdge *e : *edges) {
          if (!e || !e->to || !e->to->fun) continue;
          Fun *g = e->to->fun;
          auto mit = ifa_session().param_modes.find(e->to);
          for (int i = 0; i < g->positional_arg_positions.n; ++i) {
            AVar *a = e->args.get(g->positional_arg_positions[i]);
            if (!a || !a->var) continue;
            Deriv av = get(a->var);
            const ParamModeInfo *pm = mit != ifa_session().param_modes.end() && static_cast<size_t>(i) < mit->second.size()
                                          ? &mit->second[static_cast<size_t>(i)]
                                          : nullptr;
            if (pm && pm->returns_borrow && res) {
              Deriv lent = av;
              lent.lent |= pm->returns_borrow;
              add(res, lent);
            }
            if (pm && pm->returns && res) {
              if (pm->returns_held) add(res, Deriv{{}, {}, true, sunk_whole(av), sunk_part(av), av.origin});
              else add(res, av);
            }
            if (!sinks || !pm || !owned(a->var, es)) continue;
            const std::string callee = fun_shown(g, true);
            if (pm->mode == PM_Keep) {
              const Deriv av = got(a->var);
              each_bit(sunk_whole(av), [&](int k) { raise(k, PM_Keep, "passes it to " + callee + ", which keeps it"); });
              note_moved(av, "passes its field '%s' to " + callee + ", which keeps it");
              each_bit(sunk_part(av), [&](int k) { raise(k, PM_Write, "passes a part of it to " + callee + ", which keeps it"); });
            } else if (pm->mode == PM_Write) {
              each_bit(av.whole | av.part, [&](int k) { raise(k, PM_Write, "passes it to " + callee + ", which writes it"); });
            }
          }
          // Step 17 (FO-40): calling a closure whose function keeps one of
          // its captures uses the closure up (Rust's FnOnce): the closure
          // is kept. Its captures are the callee's first parameters, before
          // the call's arguments.
          if (sinks && mit != ifa_session().param_modes.end() && pn->rvals.n > 0 && pn->rvals[0] &&
              owned(pn->rvals[0], es)) {
            const int ncap = g->positional_arg_positions.n - pn->rvals.n;
            for (int c = 1; c <= ncap && static_cast<size_t>(c) < mit->second.size(); ++c) {
              if (mit->second[static_cast<size_t>(c)].mode != PM_Keep) continue;
              Var *cv = g->args.get(g->positional_arg_positions[c]);
              std::string cap = cv && cv->sym && cv->sym->name ? display_names_in(cv->sym->name) : "a capture";
              Deriv fv = get(pn->rvals[0]);
              each_bit(sunk_whole(fv), [&](int k) { raise(k, PM_Keep, "calls it, which uses it up: it keeps '" + cap + "'"); });
              note_moved(fv, "calls its field '%s', which uses it up");
              break;
            }
          }
        }
      }
    };
    const int max_local_iters = std::max(32, f->fa_all_PNodes.n + 16);
    for (int iter = 0; iter < max_local_iters; ++iter) {
      grew = false;
      pass(false);
      if (!grew) break;
    }
    pass(true);
    // A part moved out of a field the function never stores into: the
    // parameter is taken apart, which only its owner may do.
    for (const auto &[o, why_at] : moved_out) {
      if (stored.count(o)) continue;
      std::string w = why_at.first;
      at = why_at.second;
      if (auto at = w.find("%s"); at != std::string::npos) w.replace(at, 2, o.second);
      raise(o.first, PM_Keep, w + " and puts nothing back");
      if (o.first >= 0 && static_cast<size_t>(o.first) < modes.size()) modes[o.first].apart = true;
    }
    return changed_modes;
  };
  const auto started = std::chrono::steady_clock::now();
  int rounds = 0;
  // The contours of one function have one body. Where it takes a parameter
  // apart, or keeps it at a call another contour never reaches (its test is
  // a constant there), the body drops what is left for them all: kept in
  // one, it is kept in each that is passed a record, or its caller would
  // drop it again (Step 22 M3). But a call both reach, of a function each
  // was passed (`apply(f, x)`), keeps `x` in one and may only read it in
  // the other.
  std::map<const syntax::SyntaxObj *, std::vector<EntrySet *>> families;
  for (EntrySet *es : all) {
    const syntax::SyntaxObj *n = es->fun->sym ? ast_node(es->fun->sym->ast) : nullptr;
    if (n) families[n].push_back(es);
  }
  auto takes_record = [&](EntrySet *es, size_t i) {
    Fun *f = es->fun;
    if (i >= static_cast<size_t>(f->positional_arg_positions.n)) return false;
    return owned(f->args.get(f->positional_arg_positions[static_cast<int>(i)]), es);
  };
  auto calls_at = [&](EntrySet *es, const syntax::SyntaxObj *site) {
    if (!site) return false;
    for (AEdge *e : es->out_edges) if (e && e->pnode && e->to && code_node(e->pnode) == site) return true;
    return false;
  };
  auto join_family = [&](const std::vector<EntrySet *> &family) {
    bool changed = false;
    if (family.size() < 2) return changed;
    size_t n = 0;
    for (EntrySet *es : family) n = std::max(n, ifa_session().param_modes[es].size());
    for (size_t i = 1; i < n; ++i) {
      for (EntrySet *from : family) {
        const auto &fm = ifa_session().param_modes[from];
        if (i >= fm.size() || fm[i].mode != PM_Keep || !takes_record(from, i)) continue;
        const ParamModeInfo top = fm[i];
        for (EntrySet *es : family) {
          auto &modes = ifa_session().param_modes[es];
          if (i >= modes.size() || modes[i].mode == PM_Keep || !takes_record(es, i)) continue;
          if (!top.apart && (!calls_at(from, top.site) || calls_at(es, top.site))) continue;
          modes[i].mode = top.mode;
          modes[i].reason = top.reason;
          modes[i].site = top.site;
          modes[i].apart = top.apart;
          changed = true;
        }
      }
    }
    return changed;
  };
  const int max_rounds = std::max<int>(64, static_cast<int>(all.size()) * 2 + 32);
  for (bool changed = true; changed && rounds < max_rounds; ++rounds) {
    changed = false;
    for (EntrySet *es : all) changed = analyze(es) || changed;
    for (const auto &[n, family] : families) changed = join_family(family) || changed;
  }
  if (debug) {
    for (EntrySet *es : all) {
      Fun *f = es->fun;
      std::fprintf(stderr, "modes %s es%d:", name_of(f->sym).c_str(), es->id);
      const auto &modes = ifa_session().param_modes[es];
      for (size_t i = 0; i < modes.size(); ++i) {
        Var *fv = f->args.get(f->positional_arg_positions[static_cast<int>(i)]);
        static const char *names[] = {"read", "write", "keep"};
        std::fprintf(stderr, " %s=%s%s%s%s", fv ? name_of(fv->sym).c_str() : "?", names[modes[i].mode],
                     modes[i].returns ? "+returns" : "", modes[i].reason.empty() ? "" : " (",
                     modes[i].reason.empty() ? "" : (modes[i].reason + ")").c_str());
      }
      std::fprintf(stderr, "\n");
    }
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    std::fprintf(stderr, "modes: %d rounds, %zu contours, %.2f ms\n", rounds, all.size(), ms);
  }
}

// FV-17: a parameter kept only by code that never runs (`if c > 1 { x } else
// { F(7) }`, `c` always 1) has no type there, so the checker sees no move of
// it: the function wouldn't drop it, and nor would its caller, which gave it
// away. If no contour of the function keeps it where it has a type, it has
// the mode of the code that runs.
void compute_param_modes(FA *fa) {
  compute_param_modes_in(fa, true);
  auto live = std::move(ifa_session().param_modes);
  compute_param_modes_in(fa, false);
  std::map<const syntax::SyntaxObj *, std::vector<EntrySet *>> families;
  for (auto &[es, modes] : ifa_session().param_modes) {
    const syntax::SyntaxObj *n = es->fun->sym ? ast_node(es->fun->sym->ast) : nullptr;
    if (n) families[n].push_back(es);
  }
  for (auto &[n, family] : families) {
    size_t most = 0;
    for (EntrySet *es : family) most = std::max(most, ifa_session().param_modes[es].size());
    for (size_t i = 0; i < most; ++i) {
      bool kept = false, live_kept = false;
      for (EntrySet *es : family) {
        const auto &all = ifa_session().param_modes[es], &ran = live[es];
        kept = kept || (i < all.size() && all[i].mode == PM_Keep);
        live_kept = live_kept || (i < ran.size() && ran[i].mode == PM_Keep);
      }
      if (!kept || live_kept) continue;
      for (EntrySet *es : family)
        if (i < ifa_session().param_modes[es].size() && i < live[es].size()) ifa_session().param_modes[es][i] = live[es][i];
    }
  }
}


}  // namespace langwb::ifa_bridge
