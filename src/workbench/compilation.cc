#include "workbench/compilation.h"

#include <filesystem>
#include <string_view>

namespace langwb {

int Compilation::add_module(std::string path, std::string lang, syntax::ScopeId scope) {
  CompiledModule m;
  m.id = static_cast<int>(modules.size());
  m.path = std::move(path);
  m.lang = std::move(lang);
  m.scope = scope;
  modules.push_back(std::move(m));
  return modules.back().id;
}

CompiledForm &Compilation::add_form(int id, CompiledForm::Kind kind, int line, int col,
                                    std::string_view text, const parse::CstNode *cst,
                                    syntax::SyntaxObj *parsed) {
  CompiledForm f;
  f.kind = kind;
  f.line = line;
  f.col = col;
  if (recording()) {
    f.text = std::string(text);
    f.cst = cst;
    f.parsed = parsed;
  }
  auto &forms = module(id).forms;
  forms.push_back(std::move(f));
  return forms.back();
}

syntax::ExpansionObserver *Compilation::expansion_observer() const {
  return recorder ? recorder->expansion_observer() : nullptr;
}

RecordingSink::RecordingSink(const Compilation &comp)
    : comp_(comp), outer_(&diag::current_sink()), scoped_(*this) {}

RecordingSink::~RecordingSink() = default;

void RecordingSink::emit(diag::Diagnostic d) {
  if (comp_.recorder) comp_.recorder->diagnostic(comp_, d);
  outer_->emit(std::move(d));
}

namespace {

const char *kind_name(CompiledForm::Kind k) {
  switch (k) {
    case CompiledForm::Kind::Import: return "import";
    case CompiledForm::Kind::Decl: return "decl";
    case CompiledForm::Kind::Stmt: return "stmt";
    case CompiledForm::Kind::Expr: return "expr";
    case CompiledForm::Kind::Lang: return "lang";
  }
  return "?";
}

const char *severity_name(diag::Severity s) {
  switch (s) {
    case diag::Severity::Error: return "error";
    case diag::Severity::Warning: return "warning";
    case diag::Severity::Note: return "note";
  }
  return "?";
}

// A path relative to the working directory when it is under it, so traces
// do not depend on where the checkout is.
std::string shown_path(const std::string &p) {
  if (p.empty()) return "<input>";
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path abs = fs::weakly_canonical(fs::path(p), ec);
  if (ec) return p;
  fs::path rel = abs.lexically_relative(fs::current_path(ec));
  if (ec || rel.empty() || *rel.begin() == "..") return p;
  return rel.string();
}

size_t count_nodes(const syntax::SyntaxObj *n) {
  if (!n) return 0;
  size_t c = 1;
  for (const syntax::SyntaxObj *k : n->children) c += count_nodes(k);
  return c;
}

size_t count_cst(const parse::CstNode *n) {
  if (!n) return 0;
  size_t c = 1;
  for (const parse::CstNode *k : n->children) c += count_cst(k);
  return c;
}

std::string first_line(std::string_view s, size_t max) {
  size_t nl = s.find('\n');
  std::string out(s.substr(0, nl));
  if (out.size() > max) out = out.substr(0, max) + "...";
  else if (nl != std::string_view::npos) out += " ...";
  return out;
}

}  // namespace

void TraceRecorder::compilation_begin(const Compilation &) { std::fprintf(fp_, "begin\n"); }

void TraceRecorder::module_begin(const Compilation &c, int id) {
  const CompiledModule &m = c.module(id);
  std::fprintf(fp_, "module %d %s lang=%s scope=%u source_bytes=%zu%s\n", id,
               shown_path(m.path).c_str(), m.lang.empty() ? "-" : m.lang.c_str(), m.scope,
               m.source.size(), m.cached ? " cached" : "");
}

void TraceRecorder::form(const Compilation &, int id, const CompiledForm &f) {
  std::fprintf(fp_, "  form %d %s %d:%d", id, kind_name(f.kind), f.line, f.col);
  if (f.kind == CompiledForm::Kind::Import || f.kind == CompiledForm::Kind::Lang) {
    std::fprintf(fp_, " -> module %d", f.imported);
  }
  if (!f.grammar.empty()) std::fprintf(fp_, " grammar=%zu", f.grammar.size());
  if (!f.choices.empty()) std::fprintf(fp_, " parser-choices=%zu", f.choices.size());
  if (f.cst) std::fprintf(fp_, " cst=%s/%zu", f.cst->symbol.c_str(), count_cst(f.cst));
  if (f.syntax_stage) std::fprintf(fp_, " syntax_stage=%s/%zu", f.syntax_stage->symbol.c_str(), count_nodes(f.syntax_stage));
  std::fprintf(fp_, " \"%s\"\n", first_line(f.text, 40).c_str());
}

void TraceRecorder::module_end(const Compilation &c, int id) {
  std::fprintf(fp_, "end module %d %s forms=%zu\n", id, c.module(id).ok ? "ok" : "failed",
               c.module(id).forms.size());
}

void TraceRecorder::diagnostic(const Compilation &, const diag::Diagnostic &d) {
  std::fprintf(fp_, "diagnostic %s %s %s:%d:%d %s\n", severity_name(d.severity), d.code.c_str(),
               d.range.file ? shown_path(d.range.file).c_str() : "-", d.range.line, d.range.col,
               first_line(d.message, 60).c_str());
}

void TraceRecorder::syntax_stage_program(const Compilation &c) {
  std::fprintf(fp_, "syntax_stage %s/%zu\n", c.syntax_stage_program ? c.syntax_stage_program->symbol.c_str() : "-",
               count_nodes(c.syntax_stage_program));
}

void TraceRecorder::final_program(const Compilation &c) {
  std::fprintf(fp_, "final %s/%zu\n", c.final_program ? c.final_program->symbol.c_str() : "-",
               count_nodes(c.final_program));
}

// Times are left out: traces are goldens.
void TraceRecorder::analysis_run(const Compilation &c, int id, const ifa_bridge::AnalysisRun &run) {
  std::fprintf(fp_, "run %d %s %s passes=%d%s\n", id, run.purpose.c_str(), run.ok ? "ok" : "failed",
               run.passes, c.runs[static_cast<size_t>(id)].pass_limit_hit ? " pass-cap" : "");
}

void TraceRecorder::clone_decision(const Compilation &, const CloneDecision &d) {
  std::fprintf(fp_, "clone %s %s %s call_sites=%d groups=%d redirected=%d run=%d%s%s\n",
               d.strategy.c_str(), d.function.c_str(), d.cloned ? "cloned" : "declined",
               d.call_sites, d.groups, d.redirected, d.run, d.reason.empty() ? "" : " reason=",
               d.reason.c_str());
}

void TraceRecorder::amb_probe(const Compilation &, uint64_t, size_t alt, const char *outcome,
                              const std::string &, int run) {
  std::fprintf(fp_, "amb-probe alt=%zu %s run=%d\n", alt, outcome, run);
}

void TraceRecorder::compilation_end(const Compilation &c) {
  std::fprintf(fp_, "end %s modules=%zu\n", c.ok ? "ok" : "failed", c.modules.size());
  std::fflush(fp_);
}

}  // namespace langwb
