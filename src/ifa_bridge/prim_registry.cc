#include "ifa_bridge/prim_registry.h"

#include <cassert>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <vector>

namespace langwb::ifa_bridge {

namespace {

PrimRegistry *g_active_registry = nullptr;

cchar *prim_name_of(PNode *pn) {
  if (!pn || pn->rvals.n < 2 || !pn->rvals.v[1] || !pn->rvals.v[1]->sym) return nullptr;
  cchar *name = pn->rvals.v[1]->sym->name;
  if (!name) name = pn->rvals.v[1]->sym->constant;
  return name;
}

const PrimitiveHandler *lookup_handler(PNode *pn) {
  if (!g_active_registry) return nullptr;
  cchar *name = prim_name_of(pn);
  if (!name) return nullptr;
  return g_active_registry->find(name);
}

#ifdef DEBUG
// Verify that every CreationSet previously in `before` is still covered by
// `after`: present itself or, for a constant, subsumed by its base type's
// CreationSet (IFA widens `{9}` to `{int64}` when a transfer function that
// folded a constant argument later sees a non-constant one).
bool is_monotone_extension(AType *before, AType *after) {
  if (!before || before == fa->type_world.bottom_type) return true;
  if (!after) return false;
  for (int i = 0; i < before->n; ++i) {
    CreationSet *cs = before->v[i];
    if (!cs) continue;  // (An empty slot: a larger set is a hash table.)
    if (after->set_in(cs)) continue;
    bool subsumed = false;
    if (cs && cs->sym && cs->sym->is_constant && cs->sym->type) {
      for (int j = 0; j < after->n; ++j) {
        if (after->v[j] && after->v[j]->sym == cs->sym->type) {
          subsumed = true;
          break;
        }
      }
    }
    if (!subsumed) return false;
  }
  return true;
}
#endif

void trampoline_tfn(PNode *pn, EntrySet *es) {
  const PrimitiveHandler *h = lookup_handler(pn);
  if (!h || !h->transfer) return;

#ifdef DEBUG
  std::vector<AType *> before;
  before.reserve(static_cast<size_t>(pn->lvals.n));
  for (int i = 0; i < pn->lvals.n; ++i) {
    AVar *av = make_AVar(pn->lvals[i], es);
    before.push_back(av ? av->out : nullptr);
  }
#endif

  h->transfer(pn, es);

#ifdef DEBUG
  for (int i = 0; i < pn->lvals.n; ++i) {
    AVar *av = make_AVar(pn->lvals[i], es);
    AType *after = av ? av->out : nullptr;
    if (!is_monotone_extension(before[static_cast<size_t>(i)], after)) {
      std::fprintf(stderr, "langwb: non-monotonic transfer function for primitive '%s'\n",
                   prim_name_of(pn) ? prim_name_of(pn) : "<unknown>");
      assert(!"non-monotonic primitive transfer function");
    }
  }
#endif
}

void trampoline_check(PNode *pn, EntrySet *es) {
  const PrimitiveHandler *h = lookup_handler(pn);
  if (h && h->check) {
    h->check(pn, es);
  }
}

void trampoline_cg(FILE *fp, PNode *pn, Fun *f) {
  const PrimitiveHandler *h = lookup_handler(pn);
  if (h && h->emit_c) {
    h->emit_c(fp, pn, f);
  }
}

void trampoline_llvm_cg(PNode *pn, Fun *f) {
  const PrimitiveHandler *h = lookup_handler(pn);
  if (h && h->emit_llvm) {
    h->emit_llvm(pn, f);
  }
}

}  // namespace

void PrimRegistry::register_prim(std::string name, PrimitiveHandler handler) {
  handlers_[std::move(name)] = std::move(handler);
}

bool PrimRegistry::has(std::string_view name) const { return handlers_.contains(name); }

const PrimitiveHandler *PrimRegistry::find(std::string_view name) const {
  auto it = handlers_.find(name);
  return it != handlers_.end() ? &it->second : nullptr;
}

void PrimRegistry::install_into_if1() {
  set_active(this);
  for (const auto &[name, handler] : handlers_) {
    cchar *interned = if1_cannonicalize_string(if1, name.c_str());
    PrimitiveTransferFunctionPtr tfn = handler.transfer ? &trampoline_tfn : nullptr;
    PrimitiveCGPtr cgfn = handler.emit_c ? &trampoline_cg : nullptr;
    PrimitiveLLVMCGPtr llvm_cgfn = handler.emit_llvm ? &trampoline_llvm_cg : nullptr;
    RegisteredPrim *rp = prim_reg(interned, tfn, cgfn, llvm_cgfn);
    if (handler.check) {
      rp->check_fn = &trampoline_check;
    }
    rp->is_functional = handler.is_functional ? 1 : 0;
    rp->is_visible = handler.is_visible ? 1 : 0;
    rp->reads_fields = handler.reads_fields ? 1 : 0;
    rp->calls_functions = handler.calls_functions ? 1 : 0;
  }
}

PrimRegistry *PrimRegistry::active() { return g_active_registry; }

void PrimRegistry::set_active(PrimRegistry *reg) { g_active_registry = reg; }

AVar *prim_arg_avar(PNode *pn, EntrySet *es, int arg_index) {
  int idx = 2 + arg_index;
  if (!pn || idx < 0 || idx >= pn->rvals.n || !pn->rvals[idx]) return nullptr;
  return make_AVar(pn->rvals[idx], es);
}

AVar *prim_result_avar(PNode *pn, EntrySet *es, int res_index) {
  if (!pn || res_index < 0 || res_index >= pn->lvals.n || !pn->lvals[res_index]) return nullptr;
  return make_AVar(pn->lvals[res_index], es);
}

void prim_uses_closures(PNode *pn, EntrySet *es) {
  for (int i = 2; pn && i < pn->rvals.n; ++i) {
    AVar *av = pn->rvals[i] ? make_AVar(pn->rvals[i], es) : nullptr;
    if (!av || !av->out) continue;
    for (CreationSet *cs : *av->out)
      if (cs && cs->sym == sym_closure) cs->closure_used = 1;
  }
}

void prim_emit_result(PNode *pn, EntrySet *es, AType *t, int res_index) {
  if (!t) return;
  if (AVar *res = prim_result_avar(pn, es, res_index)) {
    update_gen(res, t);
  }
}

bool try_get_const_i64(AVar *av, int64_t *out) {
  if (!av || !av->out || av->out->n != 1 || !out) return false;
  CreationSet *cs = av->out->v[0];
  if (!cs || !cs->sym || !cs->sym->is_constant || cs->sym->type == sym_bool) return false;
  if (cs->sym->imm.const_kind == IF1_NUM_KIND_INT) {
    *out = cs->sym->imm.v_int64;
    return true;
  }
  return false;
}

bool try_get_const_bool(AVar *av, bool *out) {
  if (!av || !av->out || av->out->n != 1 || !out) return false;
  CreationSet *cs = av->out->v[0];
  if (!cs || !cs->sym || !cs->sym->is_constant || cs->sym->type != sym_bool) return false;
  *out = cs->sym->imm.v_bool != 0;
  return true;
}

bool imm_const_f64(Sym *s, double *out) {
  if (!s || !s->is_constant || s->imm.const_kind != IF1_NUM_KIND_FLOAT) return false;
  Sym *t = s->type ? s->type : s;
  if (t->num_index == IF1_FLOAT_TYPE_32) {
    *out = s->imm.v_float32;
  } else if (t->num_index == IF1_FLOAT_TYPE_64) {
    *out = s->imm.v_float64;
  } else {
    return false;
  }
  return true;
}

bool try_get_const_f64(AVar *av, double *out) {
  if (!av || !av->out || av->out->n != 1 || !out) return false;
  CreationSet *cs = av->out->v[0];
  return cs && imm_const_f64(cs->sym, out);
}

std::string f64_text(double value) {
  char buf[64];
  auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), value);
  std::string s(buf, ec == std::errc() ? end : buf);
  if (s.find_first_of(".eEn") == std::string::npos) s += ".0";
  return s;
}

AType *make_const_f64_type(double value) {
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%.17g", value);
  if (!std::strpbrk(buf, ".eEn")) std::strcat(buf, ".0");
  int prev_syms = if1->allsyms.n;
  Sym *c = if1_const(if1, sym_float64, buf);
  // A constant made during the analysis joins the type hierarchy, as IFA's
  // own folded constants do (fa.cc make_constant); otherwise a call that
  // passes it to a function finds no function to dispatch to (FC-2).
  // Skip rebuilding when `if1_const` returned an already-registered constant.
  if (if1->allsyms.n != prev_syms || c->dispatch_types.n == 0) build_type_hierarchy();
  return make_abstract_type(c);
}

AType *make_const_i64_type(int64_t value) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(value));
  int prev_syms = if1->allsyms.n;
  Sym *c = if1_const(if1, sym_int64, buf);
  // A constant made during the analysis joins the type hierarchy, as IFA's
  // own folded constants do (fa.cc make_constant); otherwise a call that
  // passes it to a function finds no function to dispatch to (FC-2).
  // Skip rebuilding when `if1_const` returned an already-registered constant.
  if (if1->allsyms.n != prev_syms || c->dispatch_types.n == 0) build_type_hierarchy();
  return make_abstract_type(c);
}

}  // namespace langwb::ifa_bridge
