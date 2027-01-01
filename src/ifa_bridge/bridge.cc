#include "ifa_bridge/bridge_internal.h"
#include "parse/disk_cache.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "html.h"
#include "inline.h"

namespace {

// Output fd shared across fork() by llvm_jit_execute, or direct in-process
// result slot used by Phase-1 macros.
int g_jit_result_fd = -1;
bool g_in_process_mode = false;
bool g_in_process_has_result = false;
int64_t g_in_process_result = 0;

}  // namespace

extern "C" void _CG_wb_set_emit_sink(void (*fn)(const char *, size_t));
extern "C" int _CG_wb_no_collector;
extern "C" void (*_CG_wb_fail_hook)(const char *msg);

namespace {

// The compile-time run under way, for a failure in it (`head([])`, a `match`
// no arm takes) to come back to: only the macro's own code and the runtime's
// C lie between.
std::jmp_buf *g_compile_time_jb = nullptr;
void compile_time_failed(const char *msg) {
  langwb::ifa_bridge::report_compile_time_failure(msg);
  std::longjmp(*g_compile_time_jb, 1);
}

// Runs `call`, compile-time code, in this process; 1 if it failed.
template <class F>
int run_compile_time(F &&call) {
  std::jmp_buf jb;
  std::jmp_buf *const saved_jb = g_compile_time_jb;
  auto *const saved_hook = _CG_wb_fail_hook;
  g_compile_time_jb = &jb;
  _CG_wb_fail_hook = compile_time_failed;
  volatile int status = 1;
  if (setjmp(jb) == 0) status = call();
  g_compile_time_jb = saved_jb;
  _CG_wb_fail_hook = saved_hook;
  return status;
}

struct ProgramMemory {
  int saved;
  void (*saved_hook)(const char *) = std::exchange(_CG_wb_fail_hook, nullptr);
  explicit ProgramMemory(const langwb::ifa_bridge::PrimRegistry *prims) : saved(_CG_wb_no_collector) {
    _CG_wb_no_collector = prims && prims->no_collector() ? 1 : 0;
  }
  ~ProgramMemory() {
    _CG_wb_no_collector = saved;
    _CG_wb_fail_hook = saved_hook;
  }
};

bool write_all_fd(int fd, const void *data, size_t len) {
  const char *p = static_cast<const char *>(data);
  size_t left = len;
  while (left > 0) {
    ssize_t n = ::write(fd, p, left);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    p += n;
    left -= static_cast<size_t>(n);
  }
  return true;
}

bool read_exact_fd(int fd, void *data, size_t len) {
  char *p = static_cast<char *>(data);
  size_t left = len;
  while (left > 0) {
    ssize_t n = ::read(fd, p, left);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    p += n;
    left -= static_cast<size_t>(n);
  }
  return true;
}

// Unlinked temporary file for forked JIT output: unlike a pipe, writes of
// arbitrary size never block while the parent waits for child exit.
int make_unlinked_temp_fd() {
  const char *dir = std::getenv("TMPDIR");
  if (!dir || !*dir) dir = "/tmp";
  std::string tmpl = std::string(dir) + "/langwb_jit_XXXXXX";
  int fd = ::mkstemp(tmpl.data());
  if (fd >= 0) ::unlink(tmpl.c_str());
  return fd;
}

void report_program_end(int status) {
  if (status > 128) {
    int sig = status - 128;
    const char *name = ::strsignal(sig);
    langwb::diag::emitf(langwb::diag::Severity::Error, "run", langwb::diag::SourceRange{},
                        "the program was killed by signal %d (%s)\n", sig,
                        name ? name : "unknown");
  } else if (status != 0) {
    langwb::diag::emitf(langwb::diag::Severity::Error, "run", langwb::diag::SourceRange{},
                        "the program exited with status %d\n", status);
  }
}

void jit_emit_sink(const char *data, size_t len) {
  if (g_jit_result_fd >= 0 && data && len > 0) {
    (void)write_all_fd(g_jit_result_fd, data, len);
  }
}

}  // namespace

extern "C" void _CG_wb_result(int64_t value) {
  if (g_in_process_mode) {
    g_in_process_result = value;
    g_in_process_has_result = true;
    return;
  }
  if (g_jit_result_fd >= 0) {
    (void)write_all_fd(g_jit_result_fd, &value, sizeof(value));
  }
}

namespace langwb::ifa_bridge {

bool g_last_no_collector = false;

namespace {

IfaBridgeSession *g_active_session = nullptr;
AnalysisRunObserver *g_run_observer = nullptr;
bool g_run_capture = false;
std::vector<std::pair<std::string, std::optional<std::string>>> g_purposes;

std::string default_purpose(const char *label) {
  std::string l = label;
  if (l == "<langwb-syntax-stage>") return "syntax_stage";
  if (l == "<langwb-persistent>") return "macro-jit";
  if (l == "<langwb-aot>") return "aot";
  return "final";
}

std::vector<std::string> split_lines(const char *buf, size_t n) {
  std::vector<std::string> out;
  size_t start = 0;
  for (size_t i = 0; i < n; ++i) {
    if (buf[i] == '\n') {
      out.emplace_back(buf + start, i - start);
      start = i + 1;
    }
  }
  if (start < n) out.emplace_back(buf + start, n - start);
  return out;
}

void assign_nesting_depths() {
  for (Sym *f : if1->allclosures) {
    if (f && f->nesting_depth == LOCALLY_NESTED && f->in != sym___main__) f->nesting_depth = 0;
  }
  for (Sym *s : if1->allsyms) {
    if (s && s->nesting_depth == LOCALLY_NESTED && s->in == sym___main__) s->nesting_depth = 1;
  }
}

// Where generated LLVM IR goes: nowhere, or (while capturing) a buffer that
// ScopedIfaRun attaches to the run on teardown.
struct IrSink {
  FILE *fp = nullptr;
  char *buf = nullptr;
  size_t size = 0;
  bool capturing = false;
  IrSink() {
    capturing = ifa_session().pending.active && g_run_capture;
    fp = capturing ? open_memstream(&buf, &size) : std::fopen("/dev/null", "w");
  }
  FILE *get() { return fp ? fp : stderr; }
  ~IrSink() {
    if (fp) std::fclose(fp);
    if (capturing && buf) ifa_session().pending.run.codegen_lines = split_lines(buf, size);
    std::free(buf);
  }
};

enum class ProgramSink { WbResult, WbEmitVal, WbEmitValNewline };

// Shared lowering pipeline used by every IFA driver entry point.
Sym *lower_program_to_if1(const syntax::SyntaxObj *root, PrimRegistry *prims, LowerCtx &lctx,
                          ProgramSink sink) {
  Code *code = nullptr;
  Env env;
  init_adt_types(lctx, prims);
  Sym *val = lower_expr(root, &code, env, lctx);
  code = with_nullary_init(code);
  if (!val) return nullptr;

  if (sink == ProgramSink::WbResult) {
    Sym *prim_name = if1_make_symbol(if1, "wb_result");
    Sym *discard = new_Sym();
    if1_send(if1, &code, 3, 1, sym_primitive, prim_name, val, discard);
  } else {
    Sym *emit_val_sym = if1_make_symbol(if1, "wb_emit_val");
    Sym *d = new_Sym();
    if1_send(if1, &code, 3, 1, sym_primitive, emit_val_sym, val, d);
    if (sink == ProgramSink::WbEmitValNewline) {
      Sym *emit_raw_sym = if1_make_symbol(if1, "wb_emit_raw");
      Sym *nl = if1_const(if1, sym_string, "\n", nullptr, nullptr, 1);
      Sym *d2 = new_Sym();
      if1_send(if1, &code, 3, 1, sym_primitive, emit_raw_sym, nl, d2);
    }
  }

  Sym *fn = sym___main__;
  fn->cont = new_Sym();
  fn->cont->var = new Var(fn->cont);
  fn->ret = sym_nil;
  if1_send(if1, &code, 4, 0, sym_primitive, sym_reply, fn->cont, fn->ret);
  if1_closure(if1, fn, code, 1, &fn);
  if1->top = fn;

  finalize_types(if1);
  build_type_hierarchy();
  return val;
}

}  // namespace

IfaBridgeSession &ifa_session() {
  static IfaBridgeSession fallback;
  return g_active_session ? *g_active_session : fallback;
}

ScopedIfaRun::ScopedIfaRun(PrimRegistry *reg) : prev_session_(g_active_session) {
  g_active_session = &session_;
  auto *cb = new WbCallbacks();
  ifa_init(cb);
  if1->partial_default = Partial_NEVER;
  init_default_builtin_types();
  (void)wb_list_type_sym();
  new_builtin_global_variable(sym___main__, "__main__");
  reg->install_into_if1();
}

ScopedIfaRun::~ScopedIfaRun() {
  if (session_.pending.active) {
    session_.pending.active = false;
    AnalysisRun run = std::move(session_.pending.run);
    if (g_run_capture && ifa_explorer_recording && pdb) {
      IfaExplorerData d = ifa_explorer_data(pdb->fa, {}, "LLVM", run.codegen_lines);
      run.captured = true;
      run.liveness_computed = d.liveness_computed;
      run.explorer_json = std::move(d.document_json);
      for (IfaExplorerPass &p : d.passes) {
        run.explorer_passes.push_back(AnalysisPass{p.pass, p.summary_only, p.keyframe,
                                                   std::move(p.summary_json),
                                                   std::move(p.data_json)});
      }
    }
    if (g_run_observer) g_run_observer->analysis_run(std::move(run));
  }
  ifa_explorer_enable(false);
  PrimRegistry::set_active(nullptr);
  g_active_session = prev_session_;
  ifa_reset();
}

std::optional<std::string> current_defining_module() {
  return g_purposes.empty() ? std::nullopt : g_purposes.back().second;
}

int run_ifa_analyze(const char *label) {
  static const bool report = [] {
    const char *e = std::getenv("LANGWB_IFA_RUNS");
    return e && *e && std::strcmp(e, "0") != 0;
  }();
  static const char *json_dir = [] {
    const char *e = std::getenv("LANGWB_IFA_RUNS_JSON");
    return e && *e ? e : nullptr;
  }();
  static int run_no = 0;
  if (json_dir) {
    ifa_dump_json = 1;
    fa_events_enable();
    inline_events_enable();
  }
  ifa_explorer_enable(g_run_observer && g_run_capture && !json_dir);
  ++run_no;
  struct timespec t0, t1, t2;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  clear_result_copies();
  assign_nesting_depths();
  auto &sess = ifa_session();
  if (!sess.site_types.empty()) {
    std::vector<Sym *> roots;
    for (auto &[fn, node] : sess.fn_lambda_nodes)
      if (is_analysis_root(node)) roots.push_back(fn);
    std::sort(roots.begin(), roots.end(), [](Sym *a, Sym *b) { return a->id < b->id; });
    for (Sym *t : sess.site_types)
      for (Sym *r : roots) ifa_demand_root_separation(t, r);
  }
  const int r = ifa_analyze(label);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  if (r >= 0 && pdb) compute_effects(pdb->fa, label);
  const int passes = analysis_pass;
  auto ms = [](const timespec &a, const timespec &b) {
    return (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) * 1e-6;
  };
  long long json_bytes = -1;
  if (json_dir) {
    char base[4096];
    std::snprintf(base, sizeof base, "%s/run-%03d", json_dir, run_no);
    dump_html(pdb->fa, base, base);
    std::error_code ec;
    const auto sz = std::filesystem::file_size(std::string(base) + ".json", ec);
    if (!ec) json_bytes = static_cast<long long>(sz);
  }
  clock_gettime(CLOCK_MONOTONIC, &t2);
  if (report || json_dir) {
    std::fprintf(stderr, "ifa-run %d %s %s passes=%d ms=%.1f", run_no, label,
                 r < 0 ? "failed" : "ok", passes, ms(t0, t1));
    if (json_dir) std::fprintf(stderr, " json_bytes=%lld json_ms=%.1f", json_bytes, ms(t1, t2));
    std::fputc('\n', stderr);
  }
  if (g_run_observer) {
    sess.pending.active = true;
    sess.pending.run = AnalysisRun{};
    sess.pending.run.purpose = g_purposes.empty() ? default_purpose(label) : g_purposes.back().first;
    if (!g_purposes.empty()) sess.pending.run.defining_module = g_purposes.back().second;
    sess.pending.run.ok = r >= 0;
    sess.pending.run.passes = passes;
    sess.pending.run.pass_limit_hit = pdb && pdb->fa && pdb->fa->pass_limit_hit;
    sess.pending.run.ms = ms(t0, t1);
  }
  return r;
}

ScopedAnalysisRunObserver::ScopedAnalysisRunObserver(AnalysisRunObserver *obs, bool capture)
    : prev_(g_run_observer), prev_capture_(g_run_capture) {
  g_run_observer = obs;
  g_run_capture = obs && capture;
}

ScopedAnalysisRunObserver::~ScopedAnalysisRunObserver() {
  g_run_observer = prev_;
  g_run_capture = prev_capture_;
}

ScopedAnalysisPurpose::ScopedAnalysisPurpose(std::string purpose,
                                             std::optional<std::string> defining_module) {
  g_purposes.emplace_back(std::move(purpose), std::move(defining_module));
}

ScopedAnalysisPurpose::~ScopedAnalysisPurpose() { g_purposes.pop_back(); }

ScopedLowerPhase::ScopedLowerPhase(LowerPhase phase) : prev_(g_lower_phase) {
  g_lower_phase = phase;
}
ScopedLowerPhase::~ScopedLowerPhase() { g_lower_phase = prev_; }

void set_range_probes(bool on) { g_range_probes = on; }

bool analyze_syntax(const syntax::SyntaxObj *root, PrimRegistry *prims, AnalysisAttrs *out_attrs) {
  if (!root || !out_attrs) return false;

  PrimRegistry local_prims;
  PrimRegistry *reg = prims ? prims : &local_prims;
  ensure_wb_result_registered(reg);

  ResolutionInfo resolved;
  ResolveEnv renv;
  if (!resolve_node(root, renv, reg, resolved)) return false;

  ScopedIfaRun run(reg);
  NodeSymMap node_syms;
  RecordFieldMap record_fields;
  FnSymMap fn_syms;
  CallSymMap call_syms;
  LowerCtx lctx{.enclosing_fn = sym___main__,
                .node_syms = &node_syms,
                .record_fields = &record_fields,
                .fn_syms = &fn_syms,
                .call_syms = &call_syms,
                .resolved = &resolved};
  if (!lower_program_to_if1(root, prims, lctx, ProgramSink::WbResult)) return false;
  if (run_ifa_analyze("<langwb-syntax-stage>") < 0) return false;

  auto &sess = run.session();
  compute_purity(pdb->fa);
  compute_param_modes(pdb->fa);
  compute_unwritten(pdb->fa);
  out_attrs->set_group_holds(sess.group_holds);
  debug_ranges(pdb->fa);

  for (const auto &[binder_node, depth] : resolved.binder_depth) {
    (void)depth;
    if (binder_node) out_attrs->add_binder(binder_node->node_id);
  }
  for (const auto &[ref_id, binder_node] : resolved.ref_to_binder) {
    if (binder_node) out_attrs->set_ref_binder(ref_id, binder_node->node_id);
  }

  Fun *top = if1->top ? if1->top->fun : nullptr;
  SymIndex sym_idx = top ? build_sym_index(pdb->fa) : SymIndex{};
  for (const auto &[node_id, sym] : node_syms) {
    out_attrs->set(node_id, extract_sym_attr(sym, top, &record_fields, &sym_idx));
  }
  set_int_attrs(pdb->fa, node_syms, call_syms, out_attrs);
  {
    std::set<const syntax::SyntaxObj *> done;
    for (Fun *g : pdb->fa->funs) {
      if (!g || !g->sym) continue;
      const syntax::SyntaxObj *fn_at = ast_node(g->sym->ast);
      auto lit = sess.fn_lambda_nodes.find(g->sym);
      const syntax::SyntaxObj *lam = lit != sess.fn_lambda_nodes.end() ? lit->second : nullptr;
      if (!fn_at || !lam || !g->ess.n || !done.insert(lam).second) continue;
      const NodeAttr *have = out_attrs->get(lam);
      if (have && !have->param_modes.empty()) continue;
      NodeAttr attr = have ? *have : NodeAttr{};
      attr.fn_name = fun_shown(g, false);
      attr.fn_reached = true;
      attr.fn_id = fun_origin_id(g);
      add_function_param_modes(attr, fn_at);
      out_attrs->set(lam->node_id, std::move(attr));
    }
    std::set<std::tuple<std::string, int, int>> reached_at;
    for (const syntax::SyntaxObj *lam : done)
      if (lam->line > 0) reached_at.emplace(lam->file ? lam->file : "", lam->line, lam->col);
    for (const auto &[sym, lam] : sess.fn_lambda_nodes) {
      if (!lam || done.count(lam) || lam->line <= 0) continue;
      if (!reached_at.count({lam->file ? lam->file : "", lam->line, lam->col})) continue;
      const NodeAttr *have = out_attrs->get(lam);
      NodeAttr attr = have ? *have : NodeAttr{};
      attr.fn_reached = true;
      out_attrs->set(lam->node_id, std::move(attr));
    }
  }

  // Step 17 M1: what each record type's fields may hold, by type name.
  {
    auto type_of = [](CreationSet *cs) -> Sym * {
      if (!cs || !cs->sym) return nullptr;
      return (cs->sym->type && cs->sym->type->name) ? cs->sym->type : cs->sym;
    };
    auto closure_fun = [](CreationSet *cs) -> Fun * {
      if (!cs || cs->sym != sym_closure || cs->vars.n < 1 || !cs->vars[0] || !cs->vars[0]->out)
        return nullptr;
      for (CreationSet *f : *cs->vars[0]->out)
        if (f && f->sym && f->sym->fun) return f->sym->fun;
      return nullptr;
    };
    auto closure_name = [](Fun *g) {
      return std::string("closure:") + (g->sym && g->sym->name ? g->sym->name : "?");
    };
    auto value_type_name = [&](CreationSet *cs) -> std::string {
      if (Fun *g = closure_fun(cs)) return closure_name(g);
      Sym *t = type_of(cs);
      return t && t->name ? std::string(t->name) : std::string();
    };
    std::map<std::string, std::vector<std::set<std::string>>> table;
    std::map<std::string, std::vector<std::set<std::string>>> closures;
    std::map<std::string, std::vector<std::string>> names;
    std::map<std::string, Fun *> closure_funs;
    for (CreationSet *cs : pdb->fa->css) {
      if (Fun *g = closure_fun(cs)) {
        std::string name = closure_name(g);
        closure_funs[name] = g;
        auto &row = closures[name];
        if (row.size() + 1 < static_cast<size_t>(cs->vars.n))
          row.resize(static_cast<size_t>(cs->vars.n) - 1);
        for (int k = 1; k < cs->vars.n; ++k) {
          AVar *cv = cs->vars[k];
          if (!cv || !cv->out) continue;
          for (int j = 0; j < cv->out->n; ++j) {
            if (!cv->out->v[j]) continue;
            std::string n = value_type_name(cv->out->v[j]);
            if (!n.empty()) row[static_cast<size_t>(k - 1)].insert(n);
          }
        }
        continue;
      }
      if (cs->sym && cs->sym->fun) {
        std::string name = value_type_name(cs);
        if (!name.empty()) {
          closures[name];
          closure_funs[name] = cs->sym->fun;
        }
        continue;
      }
      Sym *t = type_of(cs);
      if (!t || !t->name || t->type_kind != Type_RECORD) continue;
      std::vector<Sym *> fields;
      for (int k = 0; k < t->has.n; ++k) {
        Sym *f = t->has[k];
        if (f && !(f->name && std::string_view(f->name) == "_tag")) fields.push_back(f);
      }
      auto &row = table[t->name];
      if (row.size() < fields.size()) row.resize(fields.size());
      if (names[t->name].size() < fields.size()) {
        std::vector<std::string> ns;
        for (Sym *f : fields) ns.push_back(f->name ? f->name : "");
        names[t->name] = std::move(ns);
      }
      for (size_t k = 0; k < fields.size(); ++k) {
        AVar *fv = fields[k]->name ? cs->var_map.get(fields[k]->name) : nullptr;
        if (!fv && static_cast<int>(k) < cs->vars.n) fv = cs->vars[static_cast<int>(k)];
        if (!fv || !fv->out) continue;
        for (int j = 0; j < fv->out->n; ++j) {
          if (!fv->out->v[j]) continue;
          std::string n = value_type_name(fv->out->v[j]);
          if (!n.empty()) row[k].insert(n);
          if (sess.cs_written_deep.count(fv->out->v[j]))
            out_attrs->add_record_field_written(t->name, k);
        }
      }
    }
    for (auto &[name, row] : table) {
      std::vector<std::vector<std::string>> out;
      for (auto &set : row) out.emplace_back(set.begin(), set.end());
      out_attrs->set_record_field_types(name, std::move(out));
    }
    for (auto &[name, ns] : names) out_attrs->set_record_field_names(name, std::move(ns));
    for (auto &[name, row] : closures) {
      AnalysisAttrs::ClosureCaptures cc;
      for (auto &set : row) cc.types.emplace_back(set.begin(), set.end());
      cc.modes.assign(row.size(), -1);
      Fun *g = closure_funs[name];
      cc.fn_id = fun_origin_id(g);
      for (auto &[es, pms] : sess.param_modes) {
        if (!es || !es->fun || es->fun->sym != g->sym) continue;
        for (size_t k = 0; k < row.size() && k + 1 < pms.size(); ++k)
          cc.modes[k] = std::max(cc.modes[k], pms[k + 1].mode);
      }
      out_attrs->set_closure_captures(name, std::move(cc));
    }
  }

  std::unordered_map<uint64_t, std::set<const void *>> call_targets;
  for (Fun *f : pdb->fa->funs) {
    if (!f) continue;
    const void *target_key =
        (f->sym && f->sym->name) ? static_cast<const void *>(f->sym->name)
                                 : static_cast<const void *>(f);
    for (EntrySet *es : f->ess) {
      if (!es) continue;
      for (AEdge *e : es->edges) {
        if (!e || !e->pnode || e->pnode->lvals.n == 0 || !e->pnode->lvals[0]) continue;
        Sym *res_sym = e->pnode->lvals[0]->sym;
        if (auto cit = call_syms.find(res_sym); cit != call_syms.end()) {
          call_targets[cit->second.call_node_id].insert(target_key);
        }
      }
    }
  }
  for (const auto &[cid, targets] : call_targets) {
    out_attrs->set_call_target_count(cid, static_cast<int>(targets.size()));
  }

  auto contours_of = [&](Sym *fn, std::vector<EntrySet *> &out) {
    for (Fun *f : pdb->fa->funs)
      if (f && f->sym && (f->sym == fn || (fn->name && f->sym->name == fn->name)))
        for (EntrySet *es : f->ess) if (es) out.push_back(es);
  };
  auto made_by = [&](EntrySet *es, const std::vector<EntrySet *> &nested) {
    std::set<const void *> made{es};
    for (bool more = true; more;) {
      more = false;
      for (EntrySet *n : nested) {
        if (made.count(n)) continue;
        for (AEdge *e : n->edges) {
          if (!e) continue;
          AVar *def = e->closure && e->closure->defs.n == 1 ? e->closure->defs[0] : nullptr;
          const void *by = def && def->contour_is_entry_set ? def->contour : e->from;
          if (!made.count(by)) continue;
          made.insert(n);
          more = true;
          break;
        }
      }
    }
    return made;
  };
  for (const auto &[fn_node_id, fn_rec] : fn_syms) {
    if (!fn_rec.fn_sym) continue;
    FnContourInfo info;
    std::vector<EntrySet *> own, nested;
    contours_of(fn_rec.fn_sym, own);
    if (auto it = sess.fn_lambda_nodes.find(fn_rec.fn_sym);
        own.size() > 1 && it != sess.fn_lambda_nodes.end()) {
      auto walk = [&](auto &&self, const syntax::SyntaxObj *n) -> void {
        if (!n) return;
        if (n->node_id != fn_node_id)
          if (auto in = fn_syms.find(n->node_id);
              in != fn_syms.end() && in->second.fn_sym && in->second.fn_sym != fn_rec.fn_sym)
            contours_of(in->second.fn_sym, nested);
        for (const syntax::SyntaxObj *c : n->children) self(self, c);
      };
      walk(walk, it->second);
    }
    info.fn_node_id = fn_node_id;
    info.param_node_ids = fn_rec.param_node_ids;
    std::set<std::pair<uint64_t, int>> seen_calls;
    int contour_idx = 0;
    for (Fun *f : pdb->fa->funs) {
      if (!f || !f->sym) continue;
      bool same_fn = (f->sym == fn_rec.fn_sym) ||
                     (fn_rec.fn_sym->name && f->sym->name == fn_rec.fn_sym->name);
      if (!same_fn) continue;
      for (int ci = 0; ci < f->ess.n; ++ci) {
        EntrySet *es = f->ess[ci];
        if (!es) continue;
        info.made.push_back(made_by(es, nested));
        for (AEdge *e : es->edges) {
          if (!e || !e->pnode || e->pnode->lvals.n == 0 || !e->pnode->lvals[0]) continue;
          Sym *res_sym = e->pnode->lvals[0]->sym;
          auto cit = call_syms.find(res_sym);
          if (cit == call_syms.end()) continue;
          if (seen_calls.insert({cit->second.call_node_id, contour_idx}).second) {
            info.call_sites.push_back(FnContourInfo::CallSite{
                .call_node_id = cit->second.call_node_id,
                .contour_idx = contour_idx,
                .arg_node_ids = cit->second.arg_node_ids,
            });
          }
        }
        ++contour_idx;
      }
    }
    info.contour_count = contour_idx;
    if (info.contour_count > 0) {
      out_attrs->set_fn_info(fn_node_id, std::move(info));
    }
  }
  return true;
}

static bool compile_and_jit_impl(const syntax::SyntaxObj *root, int64_t *out_result,
                                 PrimRegistry *prims, CompileInfo *out_info, bool in_process) {
  if (!root || !out_result) return false;
  if (out_info) *out_info = CompileInfo{};

  PrimRegistry local_prims;
  PrimRegistry *reg = prims ? prims : &local_prims;
  ensure_wb_result_registered(reg);

  ResolutionInfo resolved;
  ResolveEnv renv;
  if (!resolve_node(root, renv, reg, resolved)) return false;

  ScopedIfaRun run(reg);
  LowerCtx lctx{.enclosing_fn = sym___main__, .node_syms = nullptr, .resolved = &resolved};
  Sym *val = lower_program_to_if1(root, prims, lctx, ProgramSink::WbResult);
  if (!val) return false;
  if (std::getenv("LANGWB_DUMP_IF1")) {
    ifa_verbose = 3;
    if1_write(stderr, if1);
  }
  if (run_ifa_analyze("<langwb>") < 0) return false;
  note_probe_ranges();
  capture_root_const_info(val, out_info);
  ifa_optimize();

  {
    IrSink ir;
    llvm_codegen_print_ir(ir.get(), pdb->fa, if1->top->fun, "<langwb>");
  }

  char arg0[] = "langwb";
  char *argv[] = {arg0, nullptr};
  int64_t result = 0;
  bool ok = false;

  if (in_process) {
    LLVMJitModule *mod = llvm_jit_compile_persistent();
    bool saved_mode = g_in_process_mode;
    bool saved_has = g_in_process_has_result;
    int64_t saved_res = g_in_process_result;
    g_in_process_mode = true;
    g_in_process_has_result = false;
    g_in_process_result = 0;
    int status = mod ? run_compile_time([&] { return llvm_jit_call_persistent(mod, 1, argv); }) : 1;
    if (mod) llvm_jit_free_persistent(mod);
    ok = (status == 0 && g_in_process_has_result);
    result = g_in_process_result;
    g_in_process_mode = saved_mode;
    g_in_process_has_result = saved_has;
    g_in_process_result = saved_res;
  } else {
    int fds[2];
    if (::pipe(fds) != 0) return false;
    g_jit_result_fd = fds[1];
    ProgramMemory memory(PrimRegistry::active());
    int status = llvm_jit_execute(1, argv);
    g_jit_result_fd = -1;
    ::close(fds[1]);
    bool got = read_exact_fd(fds[0], &result, sizeof(result));
    ::close(fds[0]);
    ok = (status == 0 && got);
    report_program_end(status);
  }

  if (!ok) return false;
  *out_result = result;
  return true;
}

bool compile_and_jit_i64(const syntax::SyntaxObj *root, int64_t *out_result, PrimRegistry *prims,
                         CompileInfo *out_info) {
  return compile_and_jit_impl(root, out_result, prims, out_info, false);
}

bool compile_and_jit_value(const syntax::SyntaxObj *root, EvalValue *out_value,
                           PrimRegistry *prims, CompileInfo *out_info) {
  if (!root || !out_value) return false;
  if (out_info) *out_info = CompileInfo{};

  PrimRegistry local_prims;
  PrimRegistry *reg = prims ? prims : &local_prims;
  ensure_wb_result_registered(reg);

  ResolutionInfo resolved;
  ResolveEnv renv;
  if (!resolve_node(root, renv, reg, resolved)) return false;

  EvalValue::Kind root_kind = EvalValue::Kind::Other;
  int status = 1;
  std::string out_str;
  {
    ScopedIfaRun run(reg);
    LowerCtx lctx{.enclosing_fn = sym___main__, .node_syms = nullptr, .resolved = &resolved};
    Sym *val = lower_program_to_if1(root, prims, lctx, ProgramSink::WbEmitVal);
    if (!val) return false;
    if (run_ifa_analyze("<langwb>") < 0) return false;
    note_probe_ranges();
    capture_root_const_info(val, out_info);
    ifa_optimize();

    run.session().wb_root_kind = EvalValue::Kind::Other;
    {
      IrSink ir;
      llvm_codegen_print_ir(ir.get(), pdb->fa, if1->top->fun, "<langwb>");
    }
    root_kind = run.session().wb_root_kind;

    char arg0[] = "langwb";
    char *argv[] = {arg0, nullptr};
    int out_fd = make_unlinked_temp_fd();
    if (out_fd < 0) return false;
    g_jit_result_fd = out_fd;
    _CG_wb_set_emit_sink(jit_emit_sink);
    ProgramMemory memory(PrimRegistry::active());
    status = llvm_jit_execute(1, argv);
    _CG_wb_set_emit_sink(nullptr);
    g_jit_result_fd = -1;

    if (::lseek(out_fd, 0, SEEK_SET) == 0) {
      char buf[4096];
      for (;;) {
        ssize_t n = ::read(out_fd, buf, sizeof(buf));
        if (n < 0) {
          if (errno == EINTR) continue;
          break;
        }
        if (n == 0) break;
        out_str.append(buf, static_cast<size_t>(n));
      }
    }
    ::close(out_fd);
  }

  out_value->exit_status = status;
  report_program_end(status);
  if (status != 0 || out_str.empty()) return false;
  out_value->stdout_dirty = false;
  if (out_str.front() == '\x01') {
    out_value->stdout_dirty = true;
    out_str.erase(out_str.begin());
  }
  if (out_str.empty()) return false;
  out_value->str = out_str;
  out_value->kind = root_kind;
  if (root_kind == EvalValue::Kind::Bool) {
    out_value->b = (out_str == "true");
  } else if (root_kind == EvalValue::Kind::Int64) {
    char *endp = nullptr;
    long long parsed = std::strtoll(out_str.c_str(), &endp, 10);
    if (endp && *endp == '\0') {
      out_value->i64 = static_cast<int64_t>(parsed);
    } else {
      out_value->kind = EvalValue::Kind::Other;
    }
  } else if (root_kind == EvalValue::Kind::Float64) {
    out_value->f64 = std::strtod(out_str.c_str(), nullptr);
  }
  return true;
}

bool compile_to_llvm_ir(const syntax::SyntaxObj *root, const std::string &out_ll_path,
                        PrimRegistry *prims) {
  if (!root || out_ll_path.empty()) return false;

  PrimRegistry local_prims;
  PrimRegistry *reg = prims ? prims : &local_prims;
  ensure_wb_result_registered(reg);

  ResolutionInfo resolved;
  ResolveEnv renv;
  if (!resolve_node(root, renv, reg, resolved)) return false;

  ScopedIfaRun run(reg);
  LowerCtx lctx{.enclosing_fn = sym___main__, .node_syms = nullptr, .resolved = &resolved};
  if (!lower_program_to_if1(root, prims, lctx, ProgramSink::WbEmitValNewline)) return false;
  if (run_ifa_analyze("<langwb-aot>") < 0) return false;
  note_probe_ranges();
  ifa_optimize();

  FILE *ll_fp = std::fopen(out_ll_path.c_str(), "w");
  if (!ll_fp) {
    diag::emitf(diag::Severity::Error, "lower", diag::SourceRange{},
                "cannot open '%s' for writing\n", out_ll_path.c_str());
    return false;
  }
  g_last_no_collector = prims && prims->no_collector();
  llvm_codegen_print_ir(ll_fp, pdb->fa, if1->top->fun, "<langwb-aot>");
  std::fclose(ll_fp);

  if (run.session().pending.active && g_run_capture) {
    if (FILE *r = std::fopen(out_ll_path.c_str(), "r")) {
      std::string text;
      char buf[4096];
      size_t n;
      while ((n = std::fread(buf, 1, sizeof buf, r)) > 0) text.append(buf, n);
      std::fclose(r);
      run.session().pending.run.codegen_lines = split_lines(text.data(), text.size());
    }
  }
  return true;
}

bool compile_and_run_in_process_i64(const syntax::SyntaxObj *root, int64_t *out_result,
                                    PrimRegistry *prims, CompileInfo *out_info) {
  return compile_and_jit_impl(root, out_result, prims, out_info, true);
}

// Persistent compiled Phase-1 meta-module disk cache.
namespace {
struct KeyHash {
  uint64_t a = 1469598103934665603ull, b = 0x9e3779b97f4a7c15ull;
  void add(std::string_view s) {
    for (unsigned char c : s) {
      a = (a ^ c) * 1099511628211ull;
      b = (b ^ c) * 0x100000001b3ull + 0x632be59bd9b4e019ull;
      b ^= b >> 29;
    }
    a = (a ^ 0xff) * 1099511628211ull;
    b = (b ^ 0xff) * 0x100000001b3ull;
  }
  void add(int64_t v) {
    const uint64_t w = static_cast<uint64_t>(v);
    a = (a ^ w) * 0x9fb21c651e98df25ull;
    a ^= a >> 32;
    b = (b ^ (w + 0x632be59bd9b4e019ull)) * 0xd6e8feb86659fd93ull;
    b ^= b >> 29;
  }
  std::string hex() const {
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx", (unsigned long long)a, (unsigned long long)b);
    return buf;
  }
};

void hash_syntax(const syntax::SyntaxObj *n, KeyHash &h,
                 std::unordered_map<uint32_t, int64_t> &scope_ids, std::set<std::string> &idents) {
  if (!n) {
    h.add("~");
    return;
  }
  h.add(n->is_terminal ? "T" : "N");
  h.add(std::string_view(n->symbol));
  h.add(std::string_view(n->text));
  if (n->is_terminal) idents.insert(std::string(n->text));
  h.add(n->rule_index);
  const auto &c = n->core;
  h.add(static_cast<int64_t>(c.kind));
  for (int8_t slot : {c.bind, c.rhs, c.body, c.test, c.then_b, c.else_b, c.fn, c.args, c.lhs, c.op,
                      c.inner, c.fields, c.obj, c.field})
    h.add(slot);
  h.add(c.is_const ? 1 : 0);
  h.add(c.exclusive ? 1 : 0);
  h.add(n->file ? n->file : "");
  h.add(n->line);
  h.add(n->col);
  h.add(std::string_view(n->description));
  std::string sc;
  for (uint32_t s : n->scopes.raw()) {
    auto it = scope_ids.emplace(s, static_cast<int64_t>(scope_ids.size())).first;
    sc += std::to_string(it->second) + ",";
  }
  h.add(sc);
  for (const auto &[k, v] : n->props) {
    h.add(std::string_view(k));
    h.add(v);
  }
  h.add(static_cast<int64_t>(n->children.size()));
  for (const syntax::SyntaxObj *ch : n->children) hash_syntax(ch, h, scope_ids, idents);
}

void hash_view(const ModuleView *v, KeyHash &h) {
  if (!v) {
    h.add("noview");
    return;
  }
  h.add(v->language);
  h.add((v->restrict ? 1 : 0) | (v->allows_grammar ? 2 : 0));
  std::vector<std::string> items;
  for (const auto &[k, t] : v->provided) items.push_back("p" + k + "=" + t);
  for (const std::string &n : v->language_names) items.push_back("l" + n);
  for (const std::string &n : v->withheld) items.push_back("w" + n);
  std::sort(items.begin(), items.end());
  for (const std::string &i : items) h.add(i);
}

const std::string &build_identity() { return disk_cache::binary_identity(); }

const std::string &meta_cache_dir() {
  static const std::string dir = [] {
    std::string d;
    if (const char *e = std::getenv("LANGWB_META_CACHE")) {
      if (std::strcmp(e, "off") == 0 || !*e) return std::string();
      d = e;
    } else if (const char *x = std::getenv("XDG_CACHE_HOME"); x && *x) {
      d = std::string(x) + "/langwb/meta";
    } else if (const char *home = std::getenv("HOME"); home && *home) {
      d = std::string(home) + "/.cache/langwb/meta";
    } else {
      return std::string();
    }
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    return ec ? std::string() : d;
  }();
  return dir;
}

struct MetaCacheEntry {
  std::string path, header;
};

MetaCacheEntry meta_cache_entry(const syntax::SyntaxObj *root, const PrimRegistry *reg) {
  if (g_run_observer && g_run_capture) return {};
  const std::string &dir = meta_cache_dir();
  if (dir.empty()) return {};
  const std::string &id = build_identity();
  if (id.empty()) return {};
  KeyHash h;
  h.add("langwb-meta-v4");
  h.add(static_cast<int64_t>(g_lower_phase));
  h.add(g_for_syntax_depth);
  h.add(g_helper_api);
  if (auto mod = current_defining_module()) h.add(*mod);
  else h.add("~nomod");
  h.add((reg->assume_loops_terminate() ? 1 : 0) | (reg->no_collector() ? 2 : 0) |
        (g_range_probes ? 4 : 0));
  std::unordered_map<uint32_t, int64_t> scope_ids;
  std::set<std::string> idents;
  hash_syntax(root, h, scope_ids, idents);
  std::vector<std::pair<int64_t, uint32_t>> scopes;
  for (const auto &[s, idx] : scope_ids) scopes.emplace_back(idx, s);
  std::sort(scopes.begin(), scopes.end());
  const auto &lang_scopes = reg->language_scopes();
  for (const auto &[idx, s] : scopes) {
    if (std::find(lang_scopes.begin(), lang_scopes.end(), s) != lang_scopes.end())
      h.add("L" + std::to_string(idx));
    if (auto it = reg->module_views().find(s); it != reg->module_views().end()) {
      h.add("V" + std::to_string(idx));
      hash_view(it->second.get(), h);
    }
  }
  h.add("default-view");
  hash_view(reg->default_view(), h);
  std::vector<std::string> names = reg->names();
  std::sort(names.begin(), names.end());
  for (const std::string &name : names) {
    h.add(name);
    h.add(reg->canonical(name));
    if (const PrimitiveHandler *p = reg->find(name)) {
      h.add(p->arity);
      h.add(static_cast<int64_t>(p->phase));
      h.add((p->is_functional ? 1 : 0) | (p->is_visible ? 2 : 0) | (p->reads_fields ? 4 : 0) |
            (p->may_have_effects ? 8 : 0) | (p->transfer ? 16 : 0) | (p->check ? 32 : 0) |
            (p->emit_llvm ? 64 : 0));
    }
  }
  std::vector<std::pair<std::string, std::string>> aliases(reg->language_aliases().begin(),
                                                           reg->language_aliases().end());
  std::sort(aliases.begin(), aliases.end());
  for (const auto &[al, t] : aliases) {
    h.add(al);
    h.add(t);
  }
  for (const std::string &pf : reg->language_prefixes()) h.add(pf);
  for (const AdtDef &adt : reg->adts()) {
    bool named = idents.count(adt.name) || idents.count(adt.unqualified_name());
    for (const AdtVariant &v : adt.variants)
      named = named || idents.count(v.name) || idents.count(v.qualified_name());
    if (!named) continue;
    h.add(adt.name);
    h.add(adt.origin_module);
    h.add(adt.declared_name);
    for (const AdtVariant &v : adt.variants) {
      h.add(v.name);
      h.add(v.export_name);
      for (const std::string &f : v.fields) h.add(f);
    }
  }
  KeyHash full = h;
  full.add(id);
  return {dir + "/" + h.hex() + ".o", "langwb-meta 2 " + full.hex() + "\n"};
}
}  // namespace

std::shared_ptr<LLVMJitModule> compile_persistent_i64(const syntax::SyntaxObj *root,
                                                      PrimRegistry *prims) {
  if (!root) return nullptr;

  PrimRegistry local_prims;
  PrimRegistry *reg = prims ? prims : &local_prims;
  ensure_wb_result_registered(reg);

  const MetaCacheEntry cache = meta_cache_entry(root, reg);
  if (!cache.path.empty()) {
    if (LLVMJitModule *hit =
            llvm_jit_load_persistent_object(cache.path.c_str(), cache.header.c_str())) {
      disk_cache::touch(cache.path);
      return std::shared_ptr<LLVMJitModule>(hit, &llvm_jit_free_persistent);
    }
  }
  const size_t errors_before = diag::error_count();

  ResolutionInfo resolved;
  ResolveEnv renv;
  if (!resolve_node(root, renv, reg, resolved)) return nullptr;

  LLVMJitModule *raw = nullptr;
  bool write = false;
  {
    ScopedIfaRun run(reg);
    LowerCtx lctx{.enclosing_fn = sym___main__, .node_syms = nullptr, .resolved = &resolved};
    if (!lower_program_to_if1(root, prims, lctx, ProgramSink::WbResult)) return nullptr;
    if (run_ifa_analyze("<langwb-persistent>") < 0) return nullptr;
    ifa_optimize();
    {
      IrSink ir;
      llvm_codegen_print_ir(ir.get(), pdb->fa, if1->top->fun, "<langwb-persistent>");
    }
    write = !cache.path.empty() && diag::error_count() == errors_before;
    if (write) llvm_jit_set_persistent_object_out(cache.path.c_str(), cache.header.c_str());
    raw = llvm_jit_compile_persistent();
  }
  if (write) disk_cache::prune_once(meta_cache_dir());
  return std::shared_ptr<LLVMJitModule>(raw, &llvm_jit_free_persistent);
}

bool run_persistent_i64(const std::shared_ptr<LLVMJitModule> &mod, int64_t *out_result) {
  if (!mod) return false;
  char arg0[] = "langwb";
  char *argv[] = {arg0, nullptr};
  bool saved_mode = g_in_process_mode;
  bool saved_has = g_in_process_has_result;
  int64_t saved_res = g_in_process_result;
  g_in_process_mode = true;
  g_in_process_has_result = false;
  g_in_process_result = 0;
  int status = run_compile_time([&] { return llvm_jit_call_persistent(mod.get(), 1, argv); });
  bool ok = (status == 0 && g_in_process_has_result);
  int64_t res = g_in_process_result;
  g_in_process_mode = saved_mode;
  g_in_process_has_result = saved_has;
  g_in_process_result = saved_res;
  if (ok && out_result) *out_result = res;
  return ok;
}

bool compile_and_jit_i64(const parse::CstNode *root, int64_t *out_result, PrimRegistry *prims,
                         CompileInfo *out_info) {
  return compile_and_jit_i64(syntax::SyntaxObj::from_cst(root), out_result, prims, out_info);
}

bool compile_staged_i64(syntax::SyntaxObj *root, const parse::DynamicGrammar &gram,
                        syntax::ScopeAllocator &scopes, const macro::MacroExpander &syntax_macros,
                        const macro::MacroExpander &analysis_macros, PrimRegistry *prims,
                        int64_t *out_result, CompileInfo *out_info) {
  if (!root || !out_result) return false;
  syntax::SyntaxObj *stx0 = syntax_macros.expand(root, gram, scopes);
  if (!stx0) return false;
  AnalysisAttrs attrs;
  if (!analyze_syntax(stx0, prims, &attrs)) return false;
  syntax::SyntaxObj *stx1 = analysis_macros.expand(stx0, gram, scopes, &attrs);
  if (!stx1) return false;
  return compile_and_jit_i64(stx1, out_result, prims, out_info);
}

bool last_program_no_collector() { return g_last_no_collector; }

}  // namespace langwb::ifa_bridge
