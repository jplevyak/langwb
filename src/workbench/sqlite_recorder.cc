#include "workbench/sqlite_recorder.h"

#include <algorithm>
#include <ctime>
#include <functional>

namespace langwb {

namespace {

const char *kLangwbSchema = R"SQL(
CREATE TABLE form (module_id INTEGER, form_index INTEGER, kind TEXT, line INTEGER,
                   col INTEGER, text TEXT, parsed_occ INTEGER, amb_count INTEGER,
                   imported_id INTEGER);
CREATE TABLE parse_choice (module_id INTEGER, form_index INTEGER, kind TEXT, kept TEXT,
                           kept_rule TEXT, kept_index INTEGER, dropped TEXT, dropped_rule TEXT,
                           dropped_index INTEGER, kept_priority INTEGER, dropped_priority INTEGER,
                           child TEXT, line INTEGER, col INTEGER, end_line INTEGER, end_col INTEGER,
                           text TEXT);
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
CREATE TABLE analysis_run (id INTEGER PRIMARY KEY, purpose TEXT, outcome TEXT, passes INTEGER,
                           ms REAL, module_id INTEGER, liveness_computed INTEGER,
                           summary_json TEXT, codegen TEXT);
CREATE TABLE analysis_pass (run_id INTEGER, pass INTEGER, summary_only INTEGER,
                            keyframe INTEGER, summary_json TEXT, delta_json TEXT);
CREATE TABLE attr (run_id INTEGER, syntax_id INTEGER, types TEXT, constant,
                   monomorphic INTEGER, fields TEXT, contours INTEGER, binder INTEGER,
                   live INTEGER, targets TEXT);
CREATE TABLE param_mode (run_id INTEGER, syntax_id INTEGER, function TEXT, contour INTEGER,
                         param INTEGER, name TEXT, mode TEXT, returns INTEGER, reason TEXT,
                         site_syntax_id INTEGER, site_line INTEGER, site_col INTEGER);
CREATE TABLE effect (run_id INTEGER, syntax_id INTEGER, grp INTEGER, type TEXT, kind TEXT,
                     site_syntax_id INTEGER, site_line INTEGER, site_col INTEGER,
                     made_line INTEGER, made_col INTEGER, via_line INTEGER, via_col INTEGER);
CREATE TABLE clone_decision (id INTEGER PRIMARY KEY, strategy TEXT, function TEXT,
                             call_sites INTEGER, groups INTEGER, redirected INTEGER,
                             outcome TEXT, reason TEXT, keys TEXT, clone_names TEXT,
                             probe_run_id INTEGER);
CREATE TABLE interface (id INTEGER PRIMARY KEY, language TEXT, explicit_names INTEGER,
                        explicit_decls INTEGER, allowed_decls TEXT);
CREATE TABLE interface_name (interface_id INTEGER, name TEXT, visible TEXT, canonical TEXT,
                             kind TEXT, phase TEXT, origin TEXT);
CREATE TABLE module_interface (module_id INTEGER PRIMARY KEY, interface_id INTEGER);
)SQL";

// Indexes for the queries the explorer and tests make, built once the rows
// are in.
const char *kLangwbIndexes = R"SQL(
CREATE INDEX node_syntax ON node (syntax_id);
CREATE INDEX node_parent ON node (parent_occ);
CREATE INDEX node_stage ON node (stage, step_id);
CREATE INDEX node_stage_module ON node (stage, module_id);
CREATE INDEX node_scope_occ ON node_scope (occ_id);
CREATE INDEX node_scope_scope ON node_scope (scope_id);
CREATE INDEX attr_syntax ON attr (syntax_id, run_id);
CREATE INDEX pass_run ON analysis_pass (run_id, pass);
CREATE INDEX form_module ON form (module_id);
CREATE INDEX parse_choice_module ON parse_choice (module_id);
CREATE INDEX grammar_rule_module ON grammar_rule (module_id);
CREATE INDEX param_mode_syntax ON param_mode (syntax_id);
CREATE INDEX effect_syntax ON effect (syntax_id);
CREATE INDEX expansion_step_parent ON expansion_step (parent_step);
CREATE INDEX interface_name_iface ON interface_name (interface_id);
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

using explore::json_escape;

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
  choice_ = db_.prepare(
      "INSERT INTO parse_choice (module_id, form_index, kind, kept, kept_rule, kept_index, dropped, "
      "dropped_rule, dropped_index, kept_priority, dropped_priority, child, line, col, end_line, end_col, "
      "text) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
  grammar_ = db_.prepare(
      "INSERT INTO grammar_rule (module_id, form_index, op, production, rhs) VALUES (?, ?, ?, ?, ?)");
  run_ = db_.prepare(
      "INSERT INTO analysis_run (id, purpose, outcome, passes, ms, module_id, liveness_computed, "
      "summary_json, codegen) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)");
  pass_ = db_.prepare(
      "INSERT INTO analysis_pass (run_id, pass, summary_only, keyframe, summary_json, delta_json) "
      "VALUES (?, ?, ?, ?, ?, ?)");
  attr_ = db_.prepare(
      "INSERT INTO attr (run_id, syntax_id, types, constant, monomorphic, fields, contours, binder, "
      "live, targets) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
  param_mode_ = db_.prepare(
      "INSERT INTO param_mode (run_id, syntax_id, function, contour, param, name, mode, returns, reason, "
      "site_syntax_id, site_line, site_col) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
  effect_ = db_.prepare(
      "INSERT INTO effect (run_id, syntax_id, grp, type, kind, site_syntax_id, site_line, site_col, "
      "made_line, made_col, via_line, via_col) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
  clone_ = db_.prepare(
      "INSERT INTO clone_decision (id, strategy, function, call_sites, groups, redirected, outcome, "
      "reason, keys, clone_names, probe_run_id) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
  probe_ = db_.prepare(
      "INSERT INTO amb_resolution (amb_syntax_id, tier, alt_index, outcome, reason, probe_run_id) "
      "VALUES (?, 3, ?, ?, ?, ?)");
  amb_ = db_.prepare(
      "INSERT INTO amb_resolution (amb_syntax_id, tier, alt_index, outcome, reason) VALUES (?, ?, ?, ?, ?)");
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

// Modules in the same language share one interface's rows.
void SqliteRecorder::module_interface(const Compilation &, int id, const CompiledInterface &iface) {
  std::string allowed = "[";
  for (size_t i = 0; i < iface.allowed_decls.size(); ++i) {
    allowed += (i ? ",\"" : "\"") + explore::json_escape(iface.allowed_decls[i]) + "\"";
  }
  allowed += "]";
  std::string key = iface.language + '\n' + std::to_string(iface.restrict) +
                    std::to_string(iface.restrict_decls) + allowed;
  for (const CompiledInterface::Name &n : iface.names) {
    key += '\n' + n.name + '\t' + n.visible + '\t' + n.canonical + '\t' + n.kind + '\t' + n.phase +
           '\t' + n.origin;
  }
  auto [it, fresh] = interfaces_.try_emplace(std::move(key), static_cast<int64_t>(interfaces_.size()) + 1);
  int64_t iface_id = it->second;
  if (fresh) {
    db_.prepare(
           "INSERT INTO interface (id, language, explicit_names, explicit_decls, allowed_decls) "
           "VALUES (?, ?, ?, ?, ?)")
        .bind(1, iface_id)
        .bind(2, std::string_view(iface.language))
        .bind(3, static_cast<int64_t>(iface.restrict))
        .bind(4, static_cast<int64_t>(iface.restrict_decls))
        .bind(5, std::string_view(allowed))
        .run();
    auto opt = [](explore::RecordDb::Stmt &st, int i, const std::string &v) -> explore::RecordDb::Stmt & {
      return v.empty() ? st.bind_null(i) : st.bind(i, std::string_view(v));
    };
    auto name = db_.prepare(
        "INSERT INTO interface_name (interface_id, name, visible, canonical, kind, phase, origin) "
        "VALUES (?, ?, ?, ?, ?, ?, ?)");
    for (const CompiledInterface::Name &n : iface.names) {
      name.bind(1, iface_id).bind(2, std::string_view(n.name));
      opt(name, 3, n.visible);
      opt(name, 4, n.canonical);
      name.bind(5, std::string_view(n.kind));
      opt(name, 6, n.phase);
      opt(name, 7, n.origin);
      name.run();
    }
  }
  db_.prepare("INSERT OR REPLACE INTO module_interface (module_id, interface_id) VALUES (?, ?)")
      .bind(1, static_cast<int64_t>(id))
      .bind(2, iface_id)
      .run();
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
  for (const parse::ParseChoice &ch : f.choices) {
    choice_.bind(1, static_cast<int64_t>(id)).bind(2, index).bind(3, ch.kind);
    if (ch.kept.empty()) choice_.bind_null(4).bind_null(5).bind_null(6);
    else choice_.bind(4, ch.kept).bind(5, ch.kept_rule).bind(6, static_cast<int64_t>(ch.kept_index));
    choice_.bind(7, ch.dropped).bind(8, ch.dropped_rule).bind(9, static_cast<int64_t>(ch.dropped_index));
    choice_.bind(10, static_cast<int64_t>(ch.kept_priority)).bind(11, static_cast<int64_t>(ch.dropped_priority));
    if (ch.child.empty()) choice_.bind_null(12); else choice_.bind(12, ch.child);
    choice_.bind(13, static_cast<int64_t>(ch.line)).bind(14, static_cast<int64_t>(ch.col));
    choice_.bind(15, static_cast<int64_t>(ch.end_line)).bind(16, static_cast<int64_t>(ch.end_col));
    choice_.bind(17, ch.text).run();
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

void SqliteRecorder::syntax_stage_program(const Compilation &c) {
  if (c.syntax_stage_program) insert_tree("syntax_stage", -1, -1, c.syntax_stage_program);
}

void SqliteRecorder::final_program(const Compilation &c) {
  if (c.final_program) insert_tree("final", -1, -1, c.final_program);
}

namespace {

uint64_t fnv1a(std::string_view s, uint64_t h = 1469598103934665603ULL) {
  for (unsigned char ch : s) {
    h ^= ch;
    h *= 1099511628211ULL;
  }
  return h;
}

}  // namespace

// Each module's cache key (§0 decision 2): a hash of its text, its
// language's key and its imports' keys, in order. Recorded, not used. A
// module whose text the record lacks (a cached language), or that depends on
// one, has none.
void SqliteRecorder::write_cache_keys(const Compilation &c) {
  std::vector<int> state(c.modules.size(), 0);  // 0 new, 1 visiting, 2 done
  std::vector<std::string> key(c.modules.size());
  std::function<const std::string &(int)> visit = [&](int id) -> const std::string & {
    size_t i = static_cast<size_t>(id);
    if (state[i]) return key[i];  // done, or a cycle (no key)
    state[i] = 1;
    const CompiledModule &m = c.modules[i];
    if (m.cached) {
      state[i] = 2;
      return key[i];
    }
    uint64_t h = fnv1a(m.source);
    bool known = true;
    for (const CompiledForm &f : m.forms) {
      if ((f.kind != CompiledForm::Kind::Import && f.kind != CompiledForm::Kind::Lang) || f.imported < 0) continue;
      const std::string &dep = visit(f.imported);
      if (dep.empty()) known = false;
      h = fnv1a(f.kind == CompiledForm::Kind::Lang ? "lang:" : "import:", h);
      h = fnv1a(dep, h);
    }
    if (known) {
      char buf[17];
      std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
      key[i] = buf;
    }
    state[i] = 2;
    return key[i];
  };
  auto stmt = db_.prepare("UPDATE module SET cache_key = ? WHERE id = ?");
  for (size_t i = 0; i < c.modules.size(); ++i) {
    const std::string &k = visit(static_cast<int>(i));
    if (k.empty()) stmt.bind_null(1); else stmt.bind(1, k);
    stmt.bind(2, static_cast<int64_t>(i)).run();
  }
}

void SqliteRecorder::compilation_end(const Compilation &c) {
  write_cache_keys(c);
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
                                     const char *outcome, const char *reason) {
  amb_.bind(1, static_cast<int64_t>(amb->node_id)).bind(2, int64_t{2});
  amb_.bind(3, static_cast<int64_t>(alt)).bind(4, outcome);
  if (reason && *reason) amb_.bind(5, std::string_view(reason)); else amb_.bind_null(5);
  amb_.run();
}

namespace {

std::string json_list(const std::vector<std::string> &v) {
  std::string out = "[";
  for (size_t i = 0; i < v.size(); ++i) out += (i ? ",\"" : "\"") + json_escape(v[i]) + "\"";
  return out + "]";
}

std::string joined_lines(const std::vector<std::string> &lines) {
  std::string out;
  for (const std::string &l : lines) out += l + "\n";
  return out;
}

}  // namespace

void SqliteRecorder::analysis_run(const Compilation &c, int id, const ifa_bridge::AnalysisRun &run) {
  const CompiledRun &r = c.runs[static_cast<size_t>(id)];
  run_.bind(1, static_cast<int64_t>(id)).bind(2, run.purpose);
  run_.bind(3, !run.ok ? "failed" : r.pass_limit_hit ? "pass-cap" : "ok");
  run_.bind(4, static_cast<int64_t>(run.passes));
  run_.bind_real(5, run.ms).bind_id(6, r.module_id);
  if (run.captured) {
    run_.bind(7, int64_t{run.liveness_computed ? 1 : 0}).bind(8, run.explorer_json);
    if (run.codegen_lines.empty()) run_.bind_null(9); else run_.bind(9, joined_lines(run.codegen_lines));
  } else {
    run_.bind_null(7).bind_null(8).bind_null(9);
  }
  run_.run();
  for (const ifa_bridge::AnalysisPass &p : run.explorer_passes) {
    pass_.bind(1, static_cast<int64_t>(id)).bind(2, static_cast<int64_t>(p.pass));
    pass_.bind(3, int64_t{p.summary_only}).bind(4, int64_t{p.keyframe}).bind(5, p.summary_json);
    if (p.data_json.empty()) pass_.bind_null(6); else pass_.bind(6, p.data_json);
    pass_.run();
  }
}

void SqliteRecorder::analysis_attrs(const Compilation &, int id,
                                    const ifa_bridge::AnalysisAttrs &attrs) {
  const auto &binders = attrs.all_ref_binders();
  std::unordered_set<uint64_t> written;
  for (const auto &[syntax_id, a] : attrs.all()) {
    if (!a.analyzed && a.type_names.empty() && !a.has_const_i64 && !a.has_const_f64) continue;
    written.insert(syntax_id);
    attr_.bind_id(1, id).bind(2, static_cast<int64_t>(syntax_id)).bind(3, json_list(a.type_names));
    if (a.has_const_i64) {
      attr_.bind(4, a.const_i64);
    } else if (a.has_const_f64) {
      attr_.bind_real(4, a.const_f64);
    } else {
      attr_.bind_null(4);
    }
    attr_.bind(5, int64_t{a.is_monomorphic ? 1 : 0});
    if (a.field_names.empty()) attr_.bind_null(6); else attr_.bind(6, json_list(a.field_names));
    attr_.bind(7, static_cast<int64_t>(a.contour_count));
    auto b = binders.find(syntax_id);
    if (b != binders.end()) attr_.bind(8, static_cast<int64_t>(b->second)); else attr_.bind_null(8);
    // Step 14: liveness (NULL: not a value IFA tracked) and call targets.
    if (a.live_known) attr_.bind(9, int64_t{a.live ? 1 : 0}); else attr_.bind_null(9);
    if (a.call_targets.empty()) attr_.bind_null(10); else attr_.bind(10, json_list(a.call_targets));
    attr_.run();
    // Step 18 W6: what evaluating the node reads and writes (W1), with the
    // call that reaches the contour when only some contours do.
    for (const ifa_bridge::NodeAttr::Effect &e : a.effects) {
      effect_.bind_id(1, id).bind(2, static_cast<int64_t>(syntax_id)).bind(3, static_cast<int64_t>(e.group));
      effect_.bind(4, e.type).bind(5, e.writes ? "write" : "read");
      auto at = [&](int col, const syntax::SyntaxObj *n, bool with_id) {
        if (with_id) {
          if (n) effect_.bind(col++, static_cast<int64_t>(n->node_id)); else effect_.bind_null(col++);
        }
        if (n && n->line > 0) effect_.bind(col, static_cast<int64_t>(n->line)).bind(col + 1, static_cast<int64_t>(n->col));
        else effect_.bind_null(col).bind_null(col + 1);
      };
      at(6, e.site, true);
      at(9, e.made, false);
      at(11, e.via, false);
      effect_.run();
    }
    // Step 17 M2 (W6): a function's parameter modes, per contour, where it
    // is written (not at each reference to it).
    const bool any_owned = std::any_of(a.param_modes.begin(), a.param_modes.end(),
                                       [](const ifa_bridge::ParamModeAttr &pm) { return pm.owned; });
    if (b == binders.end() && any_owned) {
      static const char *names[] = {"read", "write", "keep"};
      for (const ifa_bridge::ParamModeAttr &pm : a.param_modes) {
        param_mode_.bind_id(1, id).bind(2, static_cast<int64_t>(syntax_id)).bind(3, a.fn_name);
        param_mode_.bind(4, static_cast<int64_t>(pm.contour)).bind(5, static_cast<int64_t>(pm.param));
        param_mode_.bind(6, pm.name);
        if (!pm.owned) param_mode_.bind_null(7);
        else param_mode_.bind(7, pm.mode >= 0 && pm.mode <= 2 ? names[pm.mode] : "?");
        param_mode_.bind(8, int64_t{pm.returns ? 1 : 0});
        if (pm.reason.empty()) param_mode_.bind_null(9); else param_mode_.bind(9, pm.reason);
        if (pm.site) {
          param_mode_.bind(10, static_cast<int64_t>(pm.site->node_id)).bind(11, static_cast<int64_t>(pm.site->line));
          param_mode_.bind(12, static_cast<int64_t>(pm.site->col));
        } else {
          param_mode_.bind_null(10).bind_null(11).bind_null(12);
        }
        param_mode_.run();
      }
    }
  }
  // References IFA has no attributes for (in dead code, or a run that
  // failed) still have their binders, which lowering resolved.
  for (const auto &[ref, binder] : binders) {
    if (written.count(ref)) continue;
    attr_.bind_id(1, id).bind(2, static_cast<int64_t>(ref)).bind(3, std::string_view("[]")).bind_null(4);
    attr_.bind(5, int64_t{0}).bind_null(6).bind(7, int64_t{0}).bind(8, static_cast<int64_t>(binder));
    attr_.bind_null(9).bind_null(10);
    attr_.run();
  }
}

void SqliteRecorder::clone_decision(const Compilation &, const CloneDecision &d) {
  clone_.bind(1, next_clone_++).bind(2, d.strategy).bind(3, d.function);
  clone_.bind(4, static_cast<int64_t>(d.call_sites)).bind(5, static_cast<int64_t>(d.groups));
  clone_.bind(6, static_cast<int64_t>(d.redirected)).bind(7, d.cloned ? "cloned" : "declined");
  if (d.reason.empty()) clone_.bind_null(8); else clone_.bind(8, d.reason);
  clone_.bind(9, json_list(d.keys)).bind(10, json_list(d.clone_names)).bind_id(11, d.run);
  clone_.run();
}

void SqliteRecorder::amb_probe(const Compilation &, uint64_t amb_syntax_id, size_t alt,
                               const char *outcome, const std::string &reason, int run) {
  probe_.bind(1, static_cast<int64_t>(amb_syntax_id)).bind(2, static_cast<int64_t>(alt));
  probe_.bind(3, outcome);
  if (reason.empty()) probe_.bind_null(4); else probe_.bind(4, reason);
  probe_.bind_id(5, run).run();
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
