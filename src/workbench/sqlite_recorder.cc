#include "workbench/sqlite_recorder.h"

#include <ctime>

namespace langwb {

namespace {

const char *kLangwbSchema = R"SQL(
CREATE TABLE form (module_id INTEGER, form_index INTEGER, kind TEXT, line INTEGER,
                   col INTEGER, text TEXT, parsed_occ INTEGER, amb_count INTEGER,
                   imported_id INTEGER);
CREATE TABLE grammar_rule (module_id INTEGER, form_index INTEGER, op TEXT, production TEXT,
                           rhs TEXT);
CREATE TABLE node (occ_id INTEGER PRIMARY KEY, syntax_id INTEGER, stage TEXT,
                   step_id INTEGER, module_id INTEGER, kind TEXT, symbol TEXT, text TEXT,
                   file TEXT, line INTEGER, col INTEGER, end_line INTEGER, end_col INTEGER,
                   parent_occ INTEGER, child_index INTEGER, derived_from_occ INTEGER,
                   origin_macro TEXT);
CREATE TABLE node_scope (occ_id INTEGER, scope_id INTEGER);
CREATE TABLE scope (id INTEGER PRIMARY KEY, kind TEXT, step_id INTEGER);
CREATE TABLE expansion_step (id INTEGER PRIMARY KEY, phase INTEGER, kind TEXT, macro TEXT,
                             outcome TEXT, before_occ INTEGER, after_occ INTEGER,
                             intro_scope INTEGER, def_scope INTEGER, parent_step INTEGER,
                             module_id INTEGER);
CREATE TABLE amb_resolution (amb_syntax_id INTEGER, tier INTEGER, alt_index INTEGER,
                             outcome TEXT, reason TEXT, probe_run_id INTEGER);
)SQL";

// Indexes for the queries the explorer and tests make, built once the rows
// are in.
const char *kLangwbIndexes = R"SQL(
CREATE INDEX node_syntax ON node (syntax_id);
CREATE INDEX node_parent ON node (parent_occ);
CREATE INDEX node_stage ON node (stage, step_id);
CREATE INDEX node_scope_occ ON node_scope (occ_id);
CREATE INDEX node_scope_scope ON node_scope (scope_id);
)SQL";

const char *form_kind(CompiledForm::Kind k) {
  switch (k) {
    case CompiledForm::Kind::Import: return "import";
    case CompiledForm::Kind::Decl: return "decl";
    case CompiledForm::Kind::Stmt: return "stmt";
    case CompiledForm::Kind::Expr: return "expr";
    case CompiledForm::Kind::Lang: return "lang";
  }
  return "?";
}

const char *severity(diag::Severity s) {
  switch (s) {
    case diag::Severity::Error: return "error";
    case diag::Severity::Warning: return "warning";
    case diag::Severity::Note: return "note";
  }
  return "?";
}

const char *outcome_name(syntax::ExpansionObserver::Outcome o) {
  switch (o) {
    case syntax::ExpansionObserver::Outcome::Rewrote: return "rewrote";
    case syntax::ExpansionObserver::Outcome::Declined: return "declined";
    case syntax::ExpansionObserver::Outcome::Failed: return "failed";
  }
  return "?";
}

std::string json_escape(std::string_view s) {
  std::string out;
  for (char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", c);
          out += buf;
        } else {
          out += c;
        }
    }
  }
  return out;
}

size_t count_amb(const syntax::SyntaxObj *n) {
  if (!n) return 0;
  size_t c = n->core.kind == parse::CoreFormKind::Amb ? 1 : 0;
  for (const syntax::SyntaxObj *k : n->children) c += count_amb(k);
  return c;
}

void collect_ids(const syntax::SyntaxObj *n, std::unordered_set<uint64_t> &out) {
  if (!n) return;
  out.insert(n->node_id);
  for (const syntax::SyntaxObj *k : n->children) collect_ids(k, out);
}

// Marks the nodes of a step's result that the step introduced (those whose
// syntax is not in the call), so later copies of them carry the step.
void mark_introduced(syntax::SyntaxObj *n, const std::unordered_set<uint64_t> &call_ids,
                     uint32_t step) {
  if (!n) return;
  if (!call_ids.count(n->node_id)) n->derived_step = step;
  for (syntax::SyntaxObj *k : n->children) mark_introduced(k, call_ids, step);
}

}  // namespace

SqliteRecorder::SqliteRecorder(explore::RecordDb &db, std::string argv)
    : db_(db), argv_(std::move(argv)) {
  db_.exec(kLangwbSchema);
  form_ = db_.prepare(
      "INSERT INTO form (module_id, form_index, kind, line, col, text, parsed_occ, amb_count, "
      "imported_id) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)");
  node_ = db_.prepare(
      "INSERT INTO node (occ_id, syntax_id, stage, step_id, module_id, kind, symbol, text, file, "
      "line, col, end_line, end_col, parent_occ, child_index, derived_from_occ, origin_macro) "
      "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
  node_scope_ = db_.prepare("INSERT INTO node_scope (occ_id, scope_id) VALUES (?, ?)");
  step_ = db_.prepare(
      "INSERT INTO expansion_step (id, phase, kind, macro, outcome, before_occ, after_occ, "
      "intro_scope, def_scope, parent_step, module_id) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
  grammar_ = db_.prepare(
      "INSERT INTO grammar_rule (module_id, form_index, op, production, rhs) VALUES (?, ?, ?, ?, ?)");
  amb_ = db_.prepare(
      "INSERT INTO amb_resolution (amb_syntax_id, tier, alt_index, outcome) VALUES (?, ?, ?, ?)");
}

void SqliteRecorder::compilation_begin(const Compilation &) {
  db_.set_meta("argv", argv_);
  char buf[32];
  std::time_t t = std::time(nullptr);
  std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&t));
  db_.set_meta("started", buf);
}

void SqliteRecorder::module_begin(const Compilation &c, int id) {
  const CompiledModule &m = c.module(id);
  db_.add_module(id, m.path, m.lang, m.scope == 0 ? -1 : static_cast<int64_t>(m.scope), m.cached);
  if (!m.cached) db_.add_source(id, m.source);
  modules_.push_back(id);
}

void SqliteRecorder::form(const Compilation &c, int id, const CompiledForm &f) {
  int64_t parsed_occ = f.parsed ? insert_tree("parsed", -1, id, f.parsed) : -1;
  int64_t index = static_cast<int64_t>(c.module(id).forms.size()) - 1;
  form_.bind(1, static_cast<int64_t>(id)).bind(2, index).bind(3, form_kind(f.kind));
  form_.bind(4, static_cast<int64_t>(f.line)).bind(5, static_cast<int64_t>(f.col)).bind(6, f.text);
  form_.bind_id(7, parsed_occ);
  if (f.parsed) form_.bind(8, static_cast<int64_t>(count_amb(f.parsed))); else form_.bind_null(8);
  form_.bind_id(9, f.imported);
  form_.run();
  if (f.kind == CompiledForm::Kind::Import && f.imported >= 0) {
    db_.add_module_import(id, f.imported, index);
  }
  for (const CompiledForm::GrammarChange &g : f.grammar) {
    grammar_.bind(1, static_cast<int64_t>(id)).bind(2, index).bind(3, g.op);
    grammar_.bind(4, g.production).bind(5, g.rhs).run();
  }
}

void SqliteRecorder::module_end(const Compilation &, int id) {
  if (!modules_.empty() && modules_.back() == id) modules_.pop_back();
}

void SqliteRecorder::diagnostic(const Compilation &, const diag::Diagnostic &d) {
  std::string notes;
  if (!d.notes.empty()) {
    notes = "[";
    for (size_t i = 0; i < d.notes.size(); ++i) {
      const diag::Diagnostic &n = d.notes[i];
      if (i) notes += ",";
      notes += "{\"message\":\"" + json_escape(n.message) + "\",\"file\":";
      notes += n.range.file ? "\"" + json_escape(n.range.file) + "\"" : std::string("null");
      notes += ",\"line\":" + std::to_string(n.range.line) +
               ",\"col\":" + std::to_string(n.range.col) + "}";
    }
    notes += "]";
  }
  db_.add_diagnostic(severity(d.severity), d.code, d.range.file ? d.range.file : "", d.range.line,
                     d.range.col, d.range.end_line, d.range.end_col, d.message, notes);
}

void SqliteRecorder::stage0_program(const Compilation &c) {
  if (c.stage0_program) insert_tree("stage0", -1, -1, c.stage0_program);
}

void SqliteRecorder::final_program(const Compilation &c) {
  if (c.final_program) insert_tree("final", -1, -1, c.final_program);
}

void SqliteRecorder::compilation_end(const Compilation &c) {
  auto scope_stmt = db_.prepare("INSERT INTO scope (id, kind, step_id) VALUES (?, ?, ?)");
  for (syntax::ScopeId id : scope_order_) {
    const Scope &s = scopes_[id];
    scope_stmt.bind(1, static_cast<int64_t>(id)).bind(2, syntax::scope_kind_name(s.kind));
    scope_stmt.bind_id(3, s.step).run();
  }
  db_.exec(kLangwbIndexes);
  db_.set_meta("result", c.ok ? "ok" : "failed");
}

void SqliteRecorder::scope_allocated(syntax::ScopeId id, syntax::ScopeKind kind) {
  int64_t step = open_steps_.empty() ? int64_t{-1} : int64_t{open_steps_.back()};
  if (scopes_.emplace(id, Scope{kind, step}).second) {
    scope_order_.push_back(id);
  }
}

uint32_t SqliteRecorder::step_begin(int phase, const char *kind, std::string_view name,
                                    const syntax::SyntaxObj *call, syntax::ScopeId intro) {
  steps_.push_back(Step{});
  uint32_t id = static_cast<uint32_t>(steps_.size());
  Step &s = steps_.back();
  s.phase = phase;
  s.kind = kind;
  s.name = std::string(name);
  s.intro = intro;
  s.parent = open_steps_.empty() ? int64_t{-1} : int64_t{open_steps_.back()};
  s.module = current_module();
  collect_ids(call, s.call_ids);
  // The intro scope was allocated just before the step began: it belongs to it.
  if (auto it = scopes_.find(intro); it != scopes_.end()) it->second.step = id;
  open_steps_.push_back(id);
  s.before_occ = insert_tree("step", id, s.module, call);
  return id;
}

void SqliteRecorder::step_def_scope(syntax::ScopeId def_scope) {
  if (!open_steps_.empty()) steps_[open_steps_.back() - 1].def_scope = def_scope;
}

void SqliteRecorder::step_end(uint32_t id, Outcome outcome, syntax::SyntaxObj *result) {
  if (id == 0 || id > steps_.size()) return;
  if (!open_steps_.empty() && open_steps_.back() == id) open_steps_.pop_back();
  Step &s = steps_[id - 1];
  int64_t after_occ = -1;
  if (outcome == Outcome::Rewrote && result) {
    mark_introduced(result, s.call_ids, id);
    after_occ = insert_tree("step", id, s.module, result);
  }
  s.call_ids.clear();
  step_.bind(1, static_cast<int64_t>(id)).bind(2, static_cast<int64_t>(s.phase)).bind(3, s.kind);
  step_.bind(4, s.name).bind(5, outcome_name(outcome)).bind_id(6, s.before_occ);
  step_.bind_id(7, after_occ);
  if (s.intro) step_.bind(8, static_cast<int64_t>(s.intro)); else step_.bind_null(8);
  if (s.def_scope) step_.bind(9, static_cast<int64_t>(s.def_scope)); else step_.bind_null(9);
  step_.bind_id(10, s.parent).bind_id(11, s.module);
  step_.run();
}

void SqliteRecorder::amb_alternative(const syntax::SyntaxObj *amb, size_t alt,
                                     const char *outcome) {
  amb_.bind(1, static_cast<int64_t>(amb->node_id)).bind(2, int64_t{2});
  amb_.bind(3, static_cast<int64_t>(alt)).bind(4, outcome).run();
}

int64_t SqliteRecorder::insert_tree(const char *stage, int64_t step_id, int64_t module_id,
                                    const syntax::SyntaxObj *root) {
  if (!root) return -1;
  return insert_node(stage, step_id, module_id, root, -1, 0);
}

int64_t SqliteRecorder::insert_node(const char *stage, int64_t step_id, int64_t module_id,
                                    const syntax::SyntaxObj *n, int64_t parent, int child_index) {
  int64_t occ = next_occ_++;
  node_.bind(1, occ).bind(2, static_cast<int64_t>(n->node_id)).bind(3, stage);
  node_.bind_id(4, step_id).bind_id(5, module_id);
  node_.bind(6, n->is_terminal ? "terminal" : parse::core_form_name(n->core.kind));
  node_.bind(7, n->symbol);
  if (n->is_terminal) node_.bind(8, n->text); else node_.bind_null(8);
  if (n->file) node_.bind(9, n->file); else node_.bind_null(9);
  node_.bind(10, static_cast<int64_t>(n->line)).bind(11, static_cast<int64_t>(n->col));
  node_.bind(12, static_cast<int64_t>(n->end_line)).bind(13, static_cast<int64_t>(n->end_col));
  node_.bind_id(14, parent);
  if (parent >= 0) node_.bind(15, static_cast<int64_t>(child_index)); else node_.bind_null(15);
  if (n->derived_step && n->derived_step <= steps_.size()) {
    node_.bind_id(16, steps_[n->derived_step - 1].before_occ);
  } else {
    node_.bind_null(16);
  }
  if (n->origin_macro.empty()) node_.bind_null(17); else node_.bind(17, n->origin_macro);
  node_.run();
  for (syntax::ScopeId sc : n->scopes.raw()) {
    node_scope_.bind(1, occ).bind(2, static_cast<int64_t>(sc)).run();
  }
  for (size_t i = 0; i < n->children.size(); ++i) {
    if (n->children[i]) insert_node(stage, step_id, module_id, n->children[i], occ, static_cast<int>(i));
  }
  return occ;
}

}  // namespace langwb
