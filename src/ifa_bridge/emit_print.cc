#include "ifa_bridge/bridge_internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace langwb::ifa_bridge {


namespace {
// Kind of the root result, recorded by `wb_emit_val`'s emitter from the same
// IFA type `emit_llvm_wb_value` dispatches on (codegen runs in this process,
// before the JIT fork), so callers need not guess the kind from printed text.

EvalValue::Kind classify_wb_type(Sym *ty) {
  using K = EvalValue::Kind;
  if (!ty) return K::Other;
  if (ty->type_kind == Type_SUM) {
    if (ty->has.n == 0) return K::Other;
    for (int i = 0; i < ty->has.n; ++i) {
      Sym *m = ty->has[i];
      if (!m || m->type_kind != Type_RECORD || !m->name || m->has.n == 0) return K::Other;
    }
    return K::Record;  // union of ADT variants / records, printed per variant
  }
  if (ty->is_fun || ty->type_kind == Type_FUN) return K::Function;
  if (ty == sym_string) return K::String;
  if (ty->name && std::strcmp(ty->name, "wb_list") == 0) return K::List;
  if (ty == sym_bool) return K::Bool;
  if (ty == sym_int64 || ty == sym_int || ty->num_kind == IF1_NUM_KIND_INT) return K::Int64;
  if (ty->num_kind == IF1_NUM_KIND_FLOAT) return K::Float64;
  if (ty->type_kind == Type_RECORD) return K::Record;
  return K::Other;
}
}  // namespace

void ensure_wb_result_registered(PrimRegistry *reg) {
  if (!reg->has("wb_result")) {
    reg->register_prim("wb_result", PrimitiveHandler{
                                        .transfer = [](PNode *pn, EntrySet *es) {
                                          prim_emit_result(pn, es, make_abstract_type(sym_void));
                                        },
                                        .is_functional = false,
                                        .is_visible = true,
                                    });
  }
  if (!reg->has("wb_range_probe")) {
    reg->register_prim(
        "wb_range_probe",
        PrimitiveHandler{
            .transfer = [](PNode *pn, EntrySet *es) { prim_emit_result(pn, es, make_abstract_type(sym_void)); },
            .emit_llvm =
                [](PNode *pn, Fun * /*f*/) {
                  if (pn->rvals.n < 4 || !pn->rvals[2] || !pn->rvals[3] || !pn->rvals[3]->sym) return;
                  auto it = ifa_session().probe_ranges.find(const_id(pn->rvals[3]->sym));
                  if (it == ifa_session().probe_ranges.end()) return;
                  IntRange r = it->second;
                  llvm::Value *v = llvm_emit_get_var(pn->rvals[2]);
                  llvm::Type *i64 = llvm::Type::getInt64Ty(*TheContext);
                  if (!v || v->getType() != i64 || r == IntRange::full()) return;
                  llvm::FunctionType *ft = llvm::FunctionType::get(i64, {i64, i64, i64, i64, i64}, false);
                  llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_range_probe", ft);
                  const syntax::SyntaxObj *at = code_node(pn);
                  auto k = [&](int64_t n) { return llvm::ConstantInt::getSigned(i64, n); };
                  Builder->CreateCall(ft, fn.getCallee(), {v, k(r.lo), k(r.hi), k(r.nz), k(at ? at->line * 10000 + at->col : 0)});
                },
            .is_functional = false,
            .is_visible = true,
        });
  }
  // `value_is_string(v)` (FV-4): a value may be a string in one copy of a
  // function and a number or a record in another, so each copy knows. (A
  // value that may be either in one copy is an error elsewhere: 0 here.)
  if (!reg->has("value_is_string")) {
    reg->register_prim("value_is_string",
                       PrimitiveHandler{
                           .transfer =
                               [](PNode *pn, EntrySet *es) {
                                 AType *t = make_abstract_type(sym_bool);
                                 if (pn->rvals.n >= 3 && pn->rvals[2]) {
                                   AVar *av = make_AVar(pn->rvals[2], es);
                                   bool any = false, all = true;
                                   if (av && av->out && av->out->n) {
                                     for (CreationSet *cs : *av->out) {
                                       if (!cs || !cs->sym) continue;
                                       Sym *ty = cs->sym->is_constant && cs->sym->type ? cs->sym->type : cs->sym;
                                       if (ty == sym_string) any = true;
                                       else all = false;
                                     }
                                     if (!any) t = pdb->fa->type_world.false_type;
                                     else if (all) t = pdb->fa->type_world.true_type;
                                   }
                                 }
                                 prim_emit_result(pn, es, t);
                               },
                           .emit_llvm =
                               [](PNode *pn, Fun * /*f*/) {
                                 if (pn->rvals.n < 3 || !pn->rvals[2] || pn->lvals.n < 1) return;
                                 llvm::Type *t = llvm_emit_type(sym_bool);
                                 if (!t) t = llvm::Type::getInt1Ty(*TheContext);
                                 llvm_emit_put_result(pn->lvals[0],
                                                      llvm::ConstantInt::get(t, pn->rvals[2]->type == sym_string ? 1 : 0));
                               },
                           .is_functional = true,
                           .is_visible = true,
                       });
  }
  // FO-40: `closure_is(v, id)`: is `v` a function, or a closure of one,
  // written at node `id` (`analysis_function_id`)? IFA narrows `v` on it
  // (WbCallbacks::narrowing_test), so a branch reads that closure's
  // captures. Its value is known when every value `v` may be agrees.
  if (!reg->has("closure_is")) {
    reg->register_prim(
        "closure_is",
        PrimitiveHandler{
            .transfer =
                [](PNode *pn, EntrySet *es) {
                  AType *t = make_abstract_type(sym_bool);
                  prim_uses_closures(pn, es);
                  if (pn->rvals.n >= 4 && pn->rvals[2] && pn->rvals[3]) {
                    AVar *av = make_AVar(pn->rvals[2], es);
                    int64_t id = const_id(pn->rvals[3]->sym);
                    bool any = false, all = true, seen_any = false;
                    if (av && av->out && av->out->n) {
                      for (CreationSet *cs : *av->out) {
                        if (!cs) continue;
                        seen_any = true;
                        if (closure_test_holds(id, cs)) any = true;
                        else all = false;
                      }
                      if (seen_any) {
                        if (all) t = pdb->fa->type_world.true_type;
                        else if (!any) t = pdb->fa->type_world.false_type;
                      }
                    } else if (av) {
                      // (Not known yet: this runs again once it is. "Either"
                      // would reach a branch where `v` turns out to be none.)
                      return;
                    }
                  }
                  prim_emit_result(pn, es, t);
                },
            .emit_llvm =
                [](PNode *pn, Fun * /*f*/) {
                  if (pn->rvals.n < 4 || !pn->rvals[2] || !pn->rvals[3] || pn->lvals.n < 1) return;
                  Var *v = pn->rvals[2];
                  int64_t id = const_id(pn->rvals[3]->sym);
                  llvm::Type *i1 = llvm::Type::getInt1Ty(*TheContext);
                  llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
                  auto put = [&](llvm::Value *b) {
                    llvm::Type *dst_ty = llvm_emit_type(sym_bool);
                    if (dst_ty && dst_ty != b->getType()) b = Builder->CreateZExt(b, dst_ty, "cis.zext");
                    llvm_emit_put_result(pn->lvals[0], b);
                  };
                  // The functions `v` may be: plain ones (their address) and
                  // closures' (slot 0), and whether it may be nil.
                  std::vector<Sym *> members;
                  if (v->type && v->type->type_kind == Type_SUM)
                    for (Sym *m : v->type->has) members.push_back(m);
                  else if (v->type)
                    members.push_back(v->type);
                  std::vector<std::pair<Fun *, bool>> plains;  // (function, written at id)
                  std::vector<std::pair<Sym *, bool>> closures;  // (closure type, its function is)
                  bool any = false, all = true;
                  for (Sym *m : members) {
                    Fun *g = member_fun(m);
                    if (!g) { all = false; continue; }
                    bool hit = id ? fun_origin_id(g) == id : !m->fun;
                    if (m->fun) plains.push_back({g, hit});
                    else closures.push_back({m, hit});
                    if (hit) any = true;
                    else all = false;
                  }
                  if (!any || all) {
                    put(llvm::ConstantInt::get(i1, all && any ? 1 : 0));
                    return;
                  }
                  llvm::Value *val = llvm_emit_get_var(v);
                  if (!val || !val->getType()->isPointerTy()) {
                    put(llvm::ConstantInt::get(i1, 0));
                    return;
                  }
                  llvm::Function *cur = Builder->GetInsertBlock()->getParent();
                  llvm::BasicBlock *done = llvm::BasicBlock::Create(*TheContext, "cis.done", cur);
                  std::vector<std::pair<llvm::Value *, llvm::BasicBlock *>> in;
                  // A plain function's value is its address; a closure is a
                  // heap struct, never one, so compare those first.
                  for (auto &[g, hit] : plains) {
                    llvm::Function *lf = g->cg_string ? TheModule->getFunction(g->cg_string) : nullptr;
                    if (!lf) continue;
                    llvm::BasicBlock *next = llvm::BasicBlock::Create(*TheContext, "cis.next", cur);
                    Builder->CreateCondBr(Builder->CreateICmpEQ(val, lf), done, next);
                    in.push_back({llvm::ConstantInt::get(i1, hit ? 1 : 0), Builder->GetInsertBlock()});
                    Builder->SetInsertPoint(next);
                  }
                  llvm::Value *r = llvm::ConstantInt::get(i1, 0);
                  if (!closures.empty()) {
                    llvm::BasicBlock *load = llvm::BasicBlock::Create(*TheContext, "cis.clo", cur);
                    Builder->CreateCondBr(Builder->CreateIsNull(val), done, load);
                    in.push_back({llvm::ConstantInt::get(i1, 0), Builder->GetInsertBlock()});
                    Builder->SetInsertPoint(load);
                    llvm::Value *fn = Builder->CreateLoad(ptr_ty, val, "cis.fn");
                    for (auto &[ct, hit] : closures) {
                      if (!hit) continue;
                      if (llvm::Value *id = closure_identity_token(ct)) r = Builder->CreateOr(r, Builder->CreateICmpEQ(fn, id));
                    }
                  }
                  Builder->CreateBr(done);
                  in.push_back({r, Builder->GetInsertBlock()});
                  Builder->SetInsertPoint(done);
                  llvm::PHINode *phi = Builder->CreatePHI(i1, in.size(), "cis");
                  for (auto &[val_i, bb] : in) phi->addIncoming(val_i, bb);
                  put(phi);
                },
            .is_functional = true,
            .is_visible = true,
        });
  }
  if (!reg->has("wb_emit_val")) {
    reg->register_prim(
        "wb_emit_val",
        PrimitiveHandler{
            .transfer =
                [](PNode *pn, EntrySet *es) {
                  prim_emit_result(pn, es, make_abstract_type(sym_void));
                },
            .emit_llvm =
                [](PNode *pn, Fun * /*f*/) {
                  if (pn->rvals.n < 3 || !pn->rvals[2]) return;
                  llvm::Type *void_ty = llvm::Type::getVoidTy(*TheContext);
                  llvm::FunctionType *mft = llvm::FunctionType::get(void_ty, {}, false);
                  llvm::FunctionCallee mfn =
                      TheModule->getOrInsertFunction("_CG_wb_emit_dirty_marker", mft);
                  Builder->CreateCall(mft, mfn.getCallee(), {});
                  Var *arg = pn->rvals[2];
                  llvm::Value *v = llvm_emit_get_var(arg);
                  ifa_session().wb_root_kind = classify_wb_type(arg->type);
                  emit_llvm_wb_value(arg->type, v, /*quote_strings=*/true, 0);
                },
            .is_functional = false,
            .is_visible = true,
            .reads_fields = true,
        });
  }
  if (!reg->has("wb_check_adt")) {
    reg->register_prim(
        "wb_check_adt",
        PrimitiveHandler{
            .transfer =
                [](PNode *pn, EntrySet *es) {
                  prim_emit_result(pn, es, make_abstract_type(sym_void));
                },
            .check =
                [](PNode *pn, EntrySet *es) {
                  if (pn->rvals.n < 4 || !pn->rvals[2] || !pn->rvals[3] || !pn->rvals[3]->sym) {
                    return;
                  }
                  const char *tname = pn->rvals[3]->sym->constant;
                  if (!tname) return;
                  AVar *av = make_AVar(pn->rvals[2], es);
                  if (!av || !av->out || !av->out->n) return;
                  std::string prefix = std::string(tname) + "::";
                  for (CreationSet *cs : *av->out) {
                    if (!cs || !cs->sym || !cs->sym->name) continue;
                    std::string_view sv(cs->sym->name);
                    if (sv.starts_with(prefix)) return;
                  }
                  if (pn->lvals.n > 0) {
                    type_violation(ATypeViolation_kind::PRIMITIVE_ARGUMENT, av, av->out,
                                   make_AVar(pn->lvals[0], es));
                  }
                },
            .emit_llvm = [](PNode * /*pn*/, Fun * /*f*/) {},
            .is_functional = true,
            .is_visible = false,
        });
  }
  if (!reg->has("wb_emit_raw")) {
    reg->register_prim(
        "wb_emit_raw",
        PrimitiveHandler{
            .transfer =
                [](PNode *pn, EntrySet *es) {
                  prim_emit_result(pn, es, make_abstract_type(sym_void));
                },
            .emit_llvm =
                [](PNode *pn, Fun * /*f*/) {
                  if (pn->rvals.n < 3 || !pn->rvals[2]) return;
                  llvm::Value *v = llvm_emit_get_var(pn->rvals[2]);
                  if (!v) return;
                  llvm::Type *void_ty = llvm::Type::getVoidTy(*TheContext);
                  llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
                  llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {ptr_ty}, false);
                  llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_raw", ft);
                  Builder->CreateCall(ft, fn.getCallee(), {v});
                },
            .is_functional = false,
            .is_visible = true,
        });
  }
}



namespace {
bool is_fn_record_field(Sym *rec_ty, int idx) {
  Sym *fsym = (idx >= 0 && idx < rec_ty->has.n) ? rec_ty->has[idx] : nullptr;
  Sym *decl_fty = fsym ? fsym->type : nullptr;
  if ((fsym && (fsym->is_fun || fsym->fun)) ||
      (decl_fty && (decl_fty->is_fun || decl_fty->fun || decl_fty->type_kind == Type_FUN))) {
    return true;
  }
  for (CreationSet *cs : rec_ty->creators) {
    if (!cs || idx < 0 || idx >= cs->vars.n || !cs->vars[idx] || !cs->vars[idx]->out) continue;
    for (CreationSet *fcs : *cs->vars[idx]->out) {
      if (fcs && fcs->sym && (fcs->sym->is_fun || fcs->sym->fun || fcs->sym->type_kind == Type_FUN)) {
        return true;
      }
    }
  }
  return false;
}

void emit_raw(const std::string &str) {
  llvm::Type *void_ty = llvm::Type::getVoidTy(*TheContext);
  llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
  llvm::Value *s = Builder->CreateGlobalString(str);
  llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {ptr_ty}, false);
  llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_raw", ft);
  Builder->CreateCall(ft, fn.getCallee(), {s});
}

// Printer functions already emitted into the current module, by record type.
}  // namespace

// `void _wb_print_<id>(ptr)` for record type `ty`, emitted once per module. It
// asks the runtime whether `obj` is already being printed (`<cycle>`) or the
// nesting is too deep (`...`), then prints `Variant(f1, ...)` for ADT variants
// or `{ a: ..., b: ... }` for plain records.
llvm::Function *get_record_printer(Sym *ty) {
  if (ifa_session().printer_module != TheModule.get()) {
    ifa_session().record_printers.clear();
    ifa_session().printer_module = TheModule.get();
  }
  if (auto it = ifa_session().record_printers.find(ty); it != ifa_session().record_printers.end()) return it->second;

  llvm::Type *void_ty = llvm::Type::getVoidTy(*TheContext);
  llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
  llvm::Type *i32_ty = llvm::Type::getInt32Ty(*TheContext);
  llvm::FunctionType *pft = llvm::FunctionType::get(void_ty, {ptr_ty}, false);
  llvm::Function *pf = llvm::Function::Create(pft, llvm::Function::InternalLinkage,
                                              "_wb_print_" + std::to_string(ty->id), TheModule.get());
  ifa_session().record_printers[ty] = pf;  // before the body: recursive types call themselves

  llvm::BasicBlock *saved_bb = Builder->GetInsertBlock();
  llvm::BasicBlock::iterator saved_pt = Builder->GetInsertPoint();
  llvm::Value *obj = pf->getArg(0);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(*TheContext, "entry", pf);
  llvm::BasicBlock *body = llvm::BasicBlock::Create(*TheContext, "body", pf);
  llvm::BasicBlock *cyc = llvm::BasicBlock::Create(*TheContext, "cycle", pf);
  llvm::BasicBlock *deep = llvm::BasicBlock::Create(*TheContext, "deep", pf);
  Builder->SetInsertPoint(entry);
  llvm::FunctionType *eft = llvm::FunctionType::get(i32_ty, {ptr_ty}, false);
  llvm::FunctionCallee enter = TheModule->getOrInsertFunction("_CG_wb_print_enter", eft);
  llvm::Value *st = Builder->CreateCall(eft, enter.getCallee(), {obj}, "wb_pst");
  llvm::SwitchInst *sw = Builder->CreateSwitch(st, body, 2);
  sw->addCase(llvm::ConstantInt::get(llvm::cast<llvm::IntegerType>(i32_ty), 1), cyc);
  sw->addCase(llvm::ConstantInt::get(llvm::cast<llvm::IntegerType>(i32_ty), 2), deep);
  Builder->SetInsertPoint(cyc);
  emit_raw("<cycle>");
  Builder->CreateRetVoid();
  Builder->SetInsertPoint(deep);
  emit_raw("...");
  Builder->CreateRetVoid();

  Builder->SetInsertPoint(body);
  auto emit_field = [&](int idx) {
    if (is_fn_record_field(ty, idx)) {
      emit_raw("<fn>");
      return;
    }
    Sym *fty = nullptr;
    llvm::Value *fval = llvm_emit_record_field(ty, obj, idx, &fty);
    if (fval) {
      emit_llvm_wb_value(fty, fval, /*quote_strings=*/true, 0);
    } else {
      emit_raw("<uninit>");
    }
  };
  std::string_view tname = ty->name ? std::string_view(ty->name) : std::string_view{};
  // Variant classes are `Type::Variant`, or `module::Type::Variant` when two
  // modules define the same type name; print just the constructor name.
  if (size_t sep = tname.rfind("::"); sep != std::string_view::npos) {
    emit_raw(std::string(tname.substr(sep + 2)));
    std::vector<int> payload;
    for (int i = 0; i < ty->has.n; ++i) {
      if (ty->has[i] && ty->has[i]->name && std::strcmp(ty->has[i]->name, "_tag") == 0) continue;
      payload.push_back(i);
    }
    if (!payload.empty()) {
      emit_raw("(");
      for (size_t k = 0; k < payload.size(); ++k) {
        if (k > 0) emit_raw(", ");
        emit_field(payload[k]);
      }
      emit_raw(")");
    }
  } else {
    emit_raw("{ ");
    for (int i = 0; i < ty->has.n; ++i) {
      if (i > 0) emit_raw(", ");
      const char *fname = (ty->has[i] && ty->has[i]->name) ? ty->has[i]->name : "_";
      emit_raw(std::string(fname) + ": ");
      emit_field(i);
    }
    emit_raw(" }");
  }
  llvm::FunctionType *xft = llvm::FunctionType::get(void_ty, {}, false);
  llvm::FunctionCallee exitf = TheModule->getOrInsertFunction("_CG_wb_print_exit", xft);
  Builder->CreateCall(xft, exitf.getCallee(), {});
  Builder->CreateRetVoid();

  if (saved_bb) Builder->SetInsertPoint(saved_bb, saved_pt);
  return pf;
}

void emit_llvm_wb_value(Sym *ty, llvm::Value *v, bool quote_strings, int depth) {
  llvm::Type *void_ty = llvm::Type::getVoidTy(*TheContext);
  llvm::Type *ptr_ty = llvm::PointerType::getUnqual(*TheContext);
  llvm::Type *i64_ty = llvm::Type::getInt64Ty(*TheContext);
  llvm::Type *i8_ty = llvm::Type::getInt8Ty(*TheContext);

  auto emit_raw_str = [&](const std::string &str) {
    llvm::Value *s = Builder->CreateGlobalString(str);
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {ptr_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_raw", ft);
    Builder->CreateCall(ft, fn.getCallee(), {s});
  };

  if (!v) {
    emit_raw_str("<val>");
    return;
  }

  if (ty && ty->type_kind == Type_SUM) {
    // Dispatch tagged ADT/record unions at runtime by classtag so values like
    // `if c then Some(1) else None` print as `Some(1)` or `None` instead of `<union>`.
    if (v->getType()->isPointerTy() && ty->has.n > 0) {
      std::vector<Sym *> rec_members;
      bool all_tagged_recs = true;
      for (int i = 0; i < ty->has.n; ++i) {
        Sym *m = ty->has[i];
        if (!m || m->type_kind != Type_RECORD || !m->name || m->has.n == 0) {
          all_tagged_recs = false;
          break;
        }
        rec_members.push_back(m);
      }
      // The dispatch tells members apart by classtag. If two members share a
      // tag (clones IFA did not give their own), the first arm would read the
      // other's objects through the wrong field types, so print `<union>`.
      for (size_t i = 0; all_tagged_recs && i < rec_members.size(); ++i) {
        for (size_t j = i + 1; j < rec_members.size(); ++j) {
          if (std::strcmp(cg_tag_name(rec_members[i]), cg_tag_name(rec_members[j])) == 0) {
            all_tagged_recs = false;
            break;
          }
        }
      }
      if (all_tagged_recs && !rec_members.empty()) {
        llvm::Function *cur_fn = Builder->GetInsertBlock()->getParent();
        llvm::BasicBlock *done_bb = llvm::BasicBlock::Create(*TheContext, "wb_sum_done", cur_fn);
        for (size_t i = 0; i < rec_members.size(); ++i) {
          Sym *m = rec_members[i];
          llvm::Value *eq = llvm_emit_classtag_eq(m, v);
          if (!eq) continue;
          llvm::BasicBlock *arm_bb = llvm::BasicBlock::Create(*TheContext, "wb_sum_arm", cur_fn);
          llvm::BasicBlock *next_bb = llvm::BasicBlock::Create(*TheContext, "wb_sum_next", cur_fn);
          Builder->CreateCondBr(eq, arm_bb, next_bb);
          Builder->SetInsertPoint(arm_bb);
          emit_llvm_wb_value(m, v, quote_strings, depth);
          Builder->CreateBr(done_bb);
          Builder->SetInsertPoint(next_bb);
        }
        emit_raw_str("<union>");
        Builder->CreateBr(done_bb);
        Builder->SetInsertPoint(done_bb);
        return;
      }
    }
    emit_raw_str("<union>");
    return;
  }
  if (ty && (ty->is_fun || ty->type_kind == Type_FUN)) {
    emit_raw_str("<fn>");
    return;
  }
  if (ty == sym_string && v->getType()->isPointerTy()) {
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {ptr_ty}, false);
    const char *cname = quote_strings ? "_CG_wb_emit_str" : "_CG_wb_emit_str_unquoted";
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction(cname, ft);
    Builder->CreateCall(ft, fn.getCallee(), {v});
    return;
  }
  if (ty && ty->name && std::strcmp(ty->name, "wb_list") == 0 && v->getType()->isIntegerTy(64)) {
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {i64_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_list", ft);
    Builder->CreateCall(ft, fn.getCallee(), {v});
    return;
  }
  if (ty == sym_bool && v->getType()->isIntegerTy()) {
    llvm::Value *b8 = v->getType()->isIntegerTy(8)
                          ? v
                          : (v->getType()->isIntegerTy(1)
                                 ? Builder->CreateZExt(v, i8_ty)
                                 : Builder->CreateZExt(
                                       Builder->CreateICmpNE(v, llvm::ConstantInt::get(v->getType(), 0)),
                                       i8_ty));
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {i8_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_bool", ft);
    Builder->CreateCall(ft, fn.getCallee(), {b8});
    return;
  }
  if (ty && (ty == sym_int64 || ty == sym_int || ty->num_kind == IF1_NUM_KIND_INT) &&
      v->getType()->isIntegerTy()) {
    llvm::Value *v64 = v->getType()->isIntegerTy(64) ? v : Builder->CreateSExt(v, i64_ty);
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {i64_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_i64", ft);
    Builder->CreateCall(ft, fn.getCallee(), {v64});
    return;
  }
  if (ty && ty->num_kind == IF1_NUM_KIND_FLOAT && v->getType()->isFloatingPointTy()) {
    llvm::Type *f64_ty = llvm::Type::getDoubleTy(*TheContext);
    llvm::Value *d = v->getType()->isDoubleTy() ? v : Builder->CreateFPExt(v, f64_ty);
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {f64_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_f64", ft);
    Builder->CreateCall(ft, fn.getCallee(), {d});
    return;
  }
  if (ty && ty->type_kind == Type_RECORD && v->getType()->isPointerTy()) {
    // One printer function per record type, calling itself (or other types'
    // printers) for nested fields: recursive values print to any depth, and the
    // runtime stack in `_CG_wb_print_enter` turns a cycle into `<cycle>`.
    if (llvm::Function *pf = get_record_printer(ty)) {
      Builder->CreateCall(pf, {v});
    } else {
      emit_raw_str("<val>");
    }
    return;
  }
  if (!ty && v->getType()->isIntegerTy(1)) {
    llvm::Value *b8 = Builder->CreateZExt(v, i8_ty);
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {i8_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_bool", ft);
    Builder->CreateCall(ft, fn.getCallee(), {b8});
    return;
  }
  if (!ty && v->getType()->isIntegerTy(64)) {
    llvm::FunctionType *ft = llvm::FunctionType::get(void_ty, {i64_ty}, false);
    llvm::FunctionCallee fn = TheModule->getOrInsertFunction("_CG_wb_emit_i64", ft);
    Builder->CreateCall(ft, fn.getCallee(), {v});
    return;
  }
  emit_raw_str("<val>");
}

// IFA clones a Sym (a type it splits, a function it specializes) through
// this hook, so the copy must carry the Sym's contents, not just its name.
// A bare `new Sym()` lost `has`: a record class IFA split into two creation
// sets got a clone with unnamed members, and setting a field through it
// (`c.t.h = 5` where `c.t` is a split `Cons`) found no field and emitted
// nothing. Same shape as pyc's PycSymbol::copy.
IFASymbol *WbSymbol::copy() {
  auto *s = new WbSymbol();
  s->filename = filename;
  s->line_no = line_no;
  s->col_no = col_no;
  if (sym) {
    s->sym = sym->copy();
  } else {
    s->sym = new Sym();
    if1_register_sym(if1, s->sym, nullptr);
  }
  s->sym->asymbol = s;
  if (s->sym->type_kind != Type_NONE) s->sym->type = s->sym;
  return s;
}

IFAAST *WbAST::copy_tree(ASTCopyContext *context) { return copy_node(context); }

IFAAST *WbAST::copy_node(ASTCopyContext * /*context*/) {
  auto *a = new WbAST();
  a->filename = filename;
  a->line_no = line_no;
  a->col_no = col_no;
  a->sym_ptr = sym_ptr;
  a->node = node;
  return a;
}

std::string display_names_in(std::string text) {
  if (text.find("__wb_") == std::string::npos) return text;
  auto is_ident = [](unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
  };
  auto is_digit = [](unsigned char c) { return c >= '0' && c <= '9'; };
  std::string out;
  out.reserve(text.size());
  size_t i = 0;
  const size_t n = text.size();
  while (i < n) {
    if (text.compare(i, 11, "__wb_deffn_") == 0 || text.compare(i, 11, "__wb_recfn_") == 0) {
      size_t start = i + 11;
      size_t j = start;
      bool matched = false;
      while (j < n && is_ident(static_cast<unsigned char>(text[j]))) {
        if (text[j] == '_' && j + 1 < n && is_digit(static_cast<unsigned char>(text[j + 1]))) {
          size_t k = j + 1;
          while (k < n && is_digit(static_cast<unsigned char>(text[k]))) ++k;
          out.append(text, start, j - start);
          i = k;
          matched = true;
          break;
        }
        ++j;
      }
      if (matched) continue;
    } else if (text.compare(i, 8, "__wb_fn_") == 0 && i + 8 < n &&
               is_digit(static_cast<unsigned char>(text[i + 8]))) {
      size_t k = i + 8;
      while (k < n && is_digit(static_cast<unsigned char>(text[k]))) ++k;
      out.append("function");
      i = k;
      continue;
    }
    out.push_back(text[i++]);
  }
  return out;
}

std::string display_type_name(const std::string &name) {
  if (name.rfind("__wb_deffn_", 0) == 0 || name.rfind("__wb_recfn_", 0) == 0) {
    return "function '" + display_names_in(name) + "'";
  }
  if (name.rfind("__wb_fn_", 0) == 0) return "function";
  if (name == "wb_list") return "list";
  return display_names_in(name);
}

WbCallbacks::WbCallbacks() {
  ifa_session().value_roles.clear();
  ifa_session().fn_lambda_nodes.clear();
}

Var *WbCallbacks::narrowing_test(PNode *def, Sym **arg) {
  if (!def || !def->prim || def->prim->index != P_prim_primitive || def->rvals.n < 4) return nullptr;
  Sym *name = def->rvals[1] ? def->rvals[1]->sym : nullptr;
  if (!name || !name->name || std::strcmp(name->name, "closure_is") != 0) return nullptr;
  if (!def->rvals[3] || !def->rvals[3]->sym) return nullptr;
  *arg = def->rvals[3]->sym;
  return def->rvals[2];
}
bool WbCallbacks::narrowing_test_holds(Sym *arg, CreationSet *cs) { return closure_test_holds(const_id(arg), cs); }

Sym *WbCallbacks::new_Sym(cchar *name) {
  auto *ws = new WbSymbol();
  Sym *s = new Sym();
  if1_register_sym(if1, s, name);
  s->asymbol = ws;
  ws->sym = s;
  return s;
}

namespace {

// A violation as IFA rendered it, with the guest nodes it involves.
struct PendingViolation {
  ATypeViolation *v = nullptr;
  bool is_error = true;
  diag::SourceRange range;
  std::string text;
  const syntax::SyntaxObj *node = nullptr;
  // "called from" sites, as IFA prints them (to `print_call_depth`): notes.
  std::vector<const syntax::SyntaxObj *> note_sites;
  // Every call site on the violation's call chains (for deduplication).
  std::vector<const syntax::SyntaxObj *> chain_sites;
};

std::vector<PendingViolation> *g_pending_violations = nullptr;

}  // namespace

const syntax::SyntaxObj *ast_node(IFAAST *ast) {
  if (auto *w = dynamic_cast<WbAST *>(ast)) return w->node;
  return nullptr;
}

const syntax::SyntaxObj *code_node(PNode *p) {
  return (p && p->code) ? ast_node(p->code->ast) : nullptr;
}
bool effect_tagged(PNode *pn) {
  const syntax::SyntaxObj *n = code_node(pn);
  if (!n) return false;
  auto it = n->props.find("effect_tag");
  return it != n->props.end() && it->second != 0;
}

namespace {

// The guest node of the location IFA reports a violation at (the same
// candidates, in the same order, as `find_violation_user_loc`).
const syntax::SyntaxObj *violation_node(ATypeViolation *v, int line) {
  const syntax::SyntaxObj *cands[4] = {
      (v->send && v->send->var) ? code_node(v->send->var->def) : nullptr,
      (v->av && v->av->var) ? code_node(v->av->var->def) : nullptr,
      (v->send && v->send->var && v->send->var->sym) ? ast_node(v->send->var->sym->ast) : nullptr,
      (v->av && v->av->var && v->av->var->sym) ? ast_node(v->av->var->sym->ast) : nullptr};
  for (const syntax::SyntaxObj *n : cands) {
    if (n && line > 0 && n->line == line) return n;
  }
  for (const syntax::SyntaxObj *n : cands) {
    if (n) return n;
  }
  return nullptr;
}

std::vector<AEdge *> sorted_edges(EntrySet *es) {
  Vec<AEdge *> edges;
  if (es) {
    for (AEdge *e : es->edges) {
      if (e) edges.add(e);
    }
  }
  qsort(edges.v, edges.n, sizeof(edges[0]), compar_edge_id);
  return std::vector<AEdge *>(edges.begin(), edges.end());
}

// Mirrors `show_call_tree`: the call sites above `p` (depth > 1), up to
// `max_depth`, de-duplicated.
void collect_call_sites(PNode *p, EntrySet *es, int depth, int max_depth,
                        std::vector<const syntax::SyntaxObj *> &out,
                        std::unordered_set<const void *> &seen) {
  depth++;
  if (depth > max_depth || !p || !p->code) return;
  if (!seen.insert(p).second) return;
  if (depth > 1 && p->code->line() > 0) {
    if (const syntax::SyntaxObj *n = code_node(p)) out.push_back(n);
  }
  for (AEdge *e : sorted_edges(es)) collect_call_sites(e->pnode, e->from, depth, max_depth, out, seen);
}

std::vector<const syntax::SyntaxObj *> violation_call_sites(ATypeViolation *v, int max_depth) {
  std::vector<const syntax::SyntaxObj *> out;
  std::unordered_set<const void *> seen;
  if (v->send && v->send->var) {
    collect_call_sites(v->send->var->def, (EntrySet *)v->send->contour, 0, max_depth, out, seen);
  } else if (v->av && v->av->contour_is_entry_set) {
    for (AEdge *e : sorted_edges((EntrySet *)v->av->contour)) {
      collect_call_sites(e->pnode, e->from, 1, max_depth, out, seen);
    }
  } else if (v->av && v->av->contour != GLOBAL_CONTOUR) {
    AVar *d = ((CreationSet *)v->av->contour)->defs.first_in_set();
    if (d && d->var && d->var->def && d->contour_is_entry_set) {
      collect_call_sites(d->var->def, (EntrySet *)d->contour, 1, max_depth, out, seen);
    }
  }
  return out;
}

// A run-time error message the LLVM backend writes (a division by zero)
// names the main program by its file, as compile-time diagnostics do.
cchar *display_path(cchar *pathname) {
  return std::strcmp(pathname, "<input>") == 0 ? diag::main_file_name() : pathname;
}
[[maybe_unused]] const bool g_display_path_set = (llvm_codegen_display_path = display_path, true);

void collect_violation(void *, ATypeViolation *v, cchar *filename, int line, int col,
                       bool is_error, cchar *text) {
  PendingViolation pv;
  pv.v = v;
  pv.is_error = is_error;
  if (filename && line > 0) {
    if (std::strcmp(filename, "<input>") == 0) {
      pv.range = diag::SourceRange{nullptr, line, col};
    } else {
      pv.range = diag::SourceRange{syntax::SyntaxObj::intern_file(filename), line, col};
    }
  }
  pv.text = text ? text : "";
  pv.node = violation_node(v, line);
  if (pv.node && pv.range.line == pv.node->line && pv.range.file == pv.node->file &&
      pv.node->end_line > 0) {
    pv.range.end_line = pv.node->end_line;
    pv.range.end_col = pv.node->end_col;
  }
  pv.note_sites = violation_call_sites(v, fa ? fa->print_call_depth : 2);
  pv.chain_sites = violation_call_sites(v, 64);
  // A violation inside an imported module is usually caused by how the
  // program calls it: note the first call from the program itself too.
  if (pv.range.file && std::none_of(pv.note_sites.begin(), pv.note_sites.end(),
                                    [](const syntax::SyntaxObj *n) { return !n->file; })) {
    for (const syntax::SyntaxObj *site : pv.chain_sites) {
      if (!site->file) {
        pv.note_sites.push_back(site);
        break;
      }
    }
  }
  if (g_pending_violations) g_pending_violations->push_back(std::move(pv));
}

bool before(int l1, int c1, int l2, int c2) { return l1 < l2 || (l1 == l2 && c1 <= c2); }

// Whether `outer`'s source span contains `inner`'s (same file, both spanned).
bool span_contains(const syntax::SyntaxObj *outer, const syntax::SyntaxObj *inner) {
  if (!outer || !inner || outer->file != inner->file || outer->end_line <= 0 ||
      inner->end_line <= 0 || outer->line <= 0 || inner->line <= 0) {
    return false;
  }
  return before(outer->line, outer->col, inner->line, inner->col) &&
         before(inner->end_line, inner->end_col, outer->end_line, outer->end_col);
}

// Same node, same position, or one span inside the other.
bool related_nodes(const syntax::SyntaxObj *a, const syntax::SyntaxObj *b) {
  if (!a || !b) return false;
  if (a == b) return true;
  if (a->file == b->file && a->line > 0 && a->line == b->line && a->col == b->col) return true;
  return span_contains(a, b) || span_contains(b, a);
}

// The analysis variable of `v` in entry set `es`, if the analysis made one
// (the lookup `make_AVar` does, without creating anything).
AVar *existing_avar(Var *v, EntrySet *es) {
  if (!v || !es) return nullptr;
  void *contour = es;
  if (v->sym && v->sym->nesting_depth) {
    if (es->fun && es->fun->sym && v->sym->nesting_depth != es->fun->sym->nesting_depth + 1) {
      contour = es->display[v->sym->nesting_depth - 1];
    }
  } else if (!v->is_internal) {
    contour = GLOBAL_CONTOUR;
  }
  return contour ? v->avars.get(contour) : nullptr;
}

bool untyped(const AVar *av) {
  return av && (!av->out || av->out == fa->type_world.bottom_type || av->out->n == 0);
}

PNode *defining_pnode(const ATypeViolation *v) {
  return (v->av && v->av->var) ? v->av->var->def : nullptr;
}

PNode *violation_pnode(const ATypeViolation *v) {
  if (v->send && v->send->var && v->send->var->def) return v->send->var->def;
  return defining_pnode(v);
}

// B4 (docs/STEP12_DIAGNOSTICS.md §2.2): a "has no type" violation that is a
// consequence of another failure is dropped:
//  1. it is produced by the same IF1 node as another (not "has no type")
//     violation, or its guest node is at, around, or inside that violation's;
//  2. its value is computed from a value that itself has no type (the failure
//     upstream is reported instead; the most-upstream "has no type", whose
//     inputs are all typed, is kept unless 1 or 3 applies);
//  3. it is a call on another violation's call chain (its callee failed to
//     type).
bool is_consequential_notype(const PendingViolation &v, const std::vector<PendingViolation> &all) {
  if (v.v->kind != ATypeViolation_kind::NOTYPE) return false;
  PNode *pn = defining_pnode(v.v);
  if (pn && v.v->av && v.v->av->contour_is_entry_set) {
    auto *es = static_cast<EntrySet *>(v.v->av->contour);
    for (Var *rv : pn->rvals) {
      if (rv && rv != v.v->av->var && untyped(existing_avar(rv, es))) return true;
    }
  }
  for (const PendingViolation &w : all) {
    if (&w == &v || w.v->kind == ATypeViolation_kind::NOTYPE) continue;
    if (pn && pn == violation_pnode(w.v)) return true;
    if (related_nodes(v.node, w.node)) return true;
    for (const syntax::SyntaxObj *site : w.chain_sites) {
      if (related_nodes(v.node, site)) return true;
    }
  }
  return false;
}

// A type as the guest sees it (`display_type_name(const std::string &)`); an
// anonymous function is `function at L:C`.
std::string display_type_name(Sym *t) {
  if (!t) return "?";
  std::string name = t->name ? t->name : (t->type && t->type->name ? t->type->name : "?");
  if (name.rfind("__wb_fn_", 0) == 0) {
    const syntax::SyntaxObj *n = ast_node(t->ast);
    if (n && n->line > 0) {
      std::string where = n->file ? std::filesystem::path(n->file).filename().string() + ":" : "";
      return diag::strf("function at %s%d:%d", where.c_str(), n->line, n->col);
    }
  }
  return ifa_bridge::display_type_name(name);
}

// The offending types of a violation, as `show_illegal_type` prints them.
std::vector<std::string> violation_types(ATypeViolation *v) {
  std::vector<std::string> out;
  if (!v->type) return out;
  AType *t = (v->type->type && v->type->type->sorted.n) ? v->type->type : v->type;
  for (CreationSet *cs : t->sorted) {
    if (!cs || !cs->sym) continue;
    Sym *ty = cs->sym->type ? cs->sym->type : cs->sym;
    std::string name = display_type_name(ty);
    if (std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
  }
  return out;
}

// The binary operator whose operand a violation is about (`+` for
// `send(operator, a, +, b)`; `==` / `!=` for the `wb_eq` / `wb_ne` primitives
// they lower to), or "".
std::string operator_name(const ATypeViolation *v) {
  PNode *pn = (v->send && v->send->var) ? v->send->var->def : nullptr;
  Code *c = pn ? pn->code : nullptr;
  if (!c || c->kind != Code_SEND || c->rvals.n < 3) return {};
  if (c->rvals[0] == sym_operator && c->rvals.n == 4 && c->rvals[2] && c->rvals[2]->name) {
    return c->rvals[2]->name;
  }
  if (c->rvals[0] == sym_primitive && c->rvals[1] && c->rvals[1]->name) {
    if (std::strcmp(c->rvals[1]->name, "wb_eq") == 0) return "==";
    if (std::strcmp(c->rvals[1]->name, "wb_ne") == 0) return "!=";
  }
  return {};
}

// The primitive a violation is about (`str_concat` for
// `send(primitive, str_concat, a, b)`), or "" for an operator's primitive or
// a workbench internal.
std::string primitive_name(const ATypeViolation *v) {
  PNode *pn = (v->send && v->send->var) ? v->send->var->def : nullptr;
  Code *c = pn ? pn->code : nullptr;
  if (!c || c->kind != Code_SEND || c->rvals.n < 2) return {};
  if (c->rvals[0] != sym_primitive || !c->rvals[1] || !c->rvals[1]->name) return {};
  std::string_view name = c->rvals[1]->name;
  if (name.starts_with("wb_") || name.starts_with("__wb_")) return {};
  return std::string(name);
}

// A violation's message in the guest's terms: `<head><sep><types>`, so that
// violations at one place that differ only in the offending type merge.
struct GuestMessage {
  std::string head;
  std::string sep;
  std::vector<std::string> got;
  std::string text() const {
    std::string out = head;
    if (!got.empty()) {
      out += sep;
      for (size_t i = 0; i < got.size(); ++i) out += (i ? " or " : "") + got[i];
    }
    return out;
  }
};

// Messages for the kinds the guest can be told about in its own terms (B1-B3):
// a value with a role (`condition of 'if' must be bool, got int64`), or an
// operand (`invalid operand to '+': string`, or `... in '**'` when a macro
// wrote the operation). Returns false to keep IFA's own wording.
bool guest_message(const ATypeViolation *v, const syntax::SyntaxObj *node, GuestMessage *out) {
  if (v->kind != ATypeViolation_kind::PRIMITIVE_ARGUMENT) return false;
  std::vector<std::string> got = violation_types(const_cast<ATypeViolation *>(v));
  if (got.empty()) got.push_back("no type");
  Sym *sym = (v->av && v->av->var) ? v->av->var->sym : nullptr;
  if (auto it = ifa_session().value_roles.find(sym); sym && it != ifa_session().value_roles.end()) {
    *out = GuestMessage{it->second.desc + " must be " + it->second.expected, ", got ", got};
    return true;
  }
  if (!node) return false;
  // A computed condition (`name_literal_condition` names only literals): the
  // violation is IFA's bool check on the IF itself.
  if (PNode *pn = (v->send && v->send->var) ? v->send->var->def : nullptr;
      pn && pn->code && pn->code->kind == Code_IF) {
    if (node->core.kind == parse::CoreFormKind::BinOp && node->core.op >= 0 &&
        static_cast<size_t>(node->core.op) < node->children.size()) {
      const std::string &op = node->children[static_cast<size_t>(node->core.op)]->text;
      if (op == "&&" || op == "||") {
        *out = GuestMessage{role_desc(node, "operand", "of", "in", op) + " must be bool", ", got ",
                            got};
        return true;
      }
    }
    const char *kw = node->core.kind == parse::CoreFormKind::While ? "while" : "if";
    *out = GuestMessage{role_desc(node, "condition", "of", "in", kw) + " must be bool", ", got ",
                        got};
    return true;
  }
  if (!node->description.empty()) {
    *out = GuestMessage{"invalid " + node->description, ": ", got};
    return true;
  }
  std::string user = syntax::user_construct(node);
  if (!user.empty()) {
    *out = GuestMessage{"invalid operand in '" + user + "'", ": ", got};
    return true;
  }
  std::string op = operator_name(v);
  if (!op.empty()) {
    *out = GuestMessage{"invalid operand to '" + op + "'", ": ", got};
    return true;
  }
  std::string prim = primitive_name(v);
  // In the name the program sees it by (`provide string_concat as
  // str_concat;`).
  if (const PrimRegistry *reg = PrimRegistry::active(); reg && !prim.empty()) {
    if (const ModuleView *view = reg->view_for(node->scopes)) {
      for (const auto &[visible, target] : view->provided) {
        if (reg->canonical(target) == prim) {
          prim = visible;
          break;
        }
      }
    }
  }
  if (!prim.empty()) {
    *out = GuestMessage{"invalid argument to '" + prim + "'", ": ", got};
    return true;
  }
  return false;
}

// The message of a violation as IFA rendered it (`<file>:L:C: error: <message>`,
// then a source caret, `called from` lines, and `note: candidates are:` with one
// candidate per line): the message without its location prefix, keeping any
// continuation lines of the message itself (`  class '...'`). The candidates go
// to `*candidates`; the location, caret, and call chain are structured already.
std::string ifa_violation_message(const std::string &text, std::vector<std::string> *candidates) {
  std::vector<std::string> lines;
  size_t start = 0;
  while (start < text.size()) {
    size_t nl = text.find('\n', start);
    if (nl == std::string::npos) nl = text.size();
    lines.push_back(text.substr(start, nl - start));
    start = nl + 1;
  }
  if (lines.empty()) return {};
  std::string msg = lines[0];
  for (const char *sev : {": error: ", ": warning: "}) {
    size_t p = msg.find(sev);
    if (p != std::string::npos) {
      msg = msg.substr(p + std::strlen(sev));
      break;
    }
  }
  for (const char *sev : {"error: ", "warning: "}) {
    if (msg.rfind(sev, 0) == 0) msg = msg.substr(std::strlen(sev));
  }
  while (!msg.empty() && msg.back() == ' ') msg.pop_back();
  bool in_candidates = false;
  for (size_t i = 1; i < lines.size(); ++i) {
    const std::string &l = lines[i];
    if (l.empty() || l.rfind("    ", 0) == 0) continue;  // source caret
    if (l.find_first_not_of(' ') != 0 && l.find("called from ") != std::string::npos) continue;
    if (l == "note: candidates are:") {
      in_candidates = true;
      continue;
    }
    if (in_candidates && l[0] != ' ') {
      candidates->push_back(l);
      continue;
    }
    msg += "\n" + l;
  }
  return msg;
}

}  // namespace

void WbCallbacks::report_analysis_errors(Vec<ATypeViolation *> &) {
  if (!fa) return;
  fa->show_violation_output = false;
  std::vector<PendingViolation> pending;
  g_pending_violations = &pending;
  show_violations_each(fa, collect_violation, nullptr);
  g_pending_violations = nullptr;
  // One diagnostic per place and message; violations there that differ only
  // in the offending type (several contours of one call) are merged.
  struct Report {
    diag::Diagnostic d;
    GuestMessage msg;
    bool structured = false;
  };
  std::vector<Report> reports;
  for (const PendingViolation &pv : pending) {
    if (is_consequential_notype(pv, pending)) continue;
    GuestMessage gm;
    bool structured = guest_message(pv.v, pv.node, &gm);
    std::vector<std::string> candidates;
    std::string message = structured ? std::string() : display_names_in(ifa_violation_message(pv.text, &candidates));
    auto same_place = [&](const Report &r) {
      return r.d.range.file == pv.range.file && r.d.range.line == pv.range.line &&
             r.d.range.col == pv.range.col && r.structured == structured &&
             (structured ? r.msg.head == gm.head : r.d.message == message);
    };
    if (auto it = std::find_if(reports.begin(), reports.end(), same_place); it != reports.end()) {
      for (const std::string &g : gm.got) {
        if (std::find(it->msg.got.begin(), it->msg.got.end(), g) == it->msg.got.end()) {
          it->msg.got.push_back(g);
        }
      }
      if (pv.is_error) it->d.severity = diag::Severity::Error;
      for (const syntax::SyntaxObj *site : pv.note_sites) {
        diag::SourceRange r = syntax::range_of(site);
        bool have = std::any_of(it->d.notes.begin(), it->d.notes.end(), [&](const diag::Diagnostic &n) {
          return n.range.file == r.file && n.range.line == r.line && n.range.col == r.col;
        });
        if (have) continue;
        diag::Diagnostic n;
        n.severity = diag::Severity::Note;
        n.code = "type";
        n.range = r;
        n.message = "called from here";
        it->d.notes.push_back(std::move(n));
      }
      continue;
    }
    diag::Diagnostic d;
    d.severity = pv.is_error ? diag::Severity::Error : diag::Severity::Warning;
    d.code = "type";
    d.range = pv.range;
    d.node_id = pv.node ? pv.node->node_id : 0;
    d.message = message;
    for (diag::Diagnostic &n : syntax::expansion_notes(pv.node)) d.notes.push_back(std::move(n));
    for (const syntax::SyntaxObj *site : pv.note_sites) {
      diag::Diagnostic n;
      n.severity = diag::Severity::Note;
      n.code = "type";
      n.range = syntax::range_of(site);
      n.message = "called from here";
      d.notes.push_back(std::move(n));
    }
    for (const std::string &c : candidates) {
      diag::Diagnostic n;
      n.severity = diag::Severity::Note;
      n.code = "type";
      n.message = "candidate: " + display_names_in(c);
      d.notes.push_back(std::move(n));
    }
    reports.push_back(Report{std::move(d), gm, structured});
  }
  for (Report &r : reports) {
    if (r.structured) r.d.message = r.msg.text();
    diag::emit(std::move(r.d));
  }
  if (fruntime_errors) {
    char *buf = nullptr;
    size_t size = 0;
    if (FILE *memfp = open_memstream(&buf, &size)) {
      show_numeric_coercions(fa, memfp);
      std::fclose(memfp);
      if (buf && size > 0) diag::emit_message(diag::Severity::Warning, "type", diag::SourceRange{}, buf);
      std::free(buf);
    }
  }
}

Sym *wb_list_type_sym() {
  if (if1 != ifa_session().wb_list_type_if1 || !ifa_session().wb_list_type_sym) {
    ifa_session().wb_list_type_if1 = if1;
    ifa_session().wb_list_type_sym = new_Sym("wb_list");
    ifa_session().wb_list_type_sym->num_kind = IF1_NUM_KIND_INT;
    ifa_session().wb_list_type_sym->num_index = IF1_INT_TYPE_64;
    ifa_session().wb_list_type_sym->type_kind = Type_PRIMITIVE;
    ifa_session().wb_list_type_sym->implements.add(sym_object);
    ifa_session().wb_list_type_sym->specializes.add(sym_object);
    ifa_session().wb_list_type_sym->type = ifa_session().wb_list_type_sym;
  }
  return ifa_session().wb_list_type_sym;
}

}  // namespace langwb::ifa_bridge
