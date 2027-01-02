#include "workbench/explore_site.h"

#include <algorithm>
#include <charconv>
#include <map>
#include <unordered_map>

#include "html.h"

namespace langwb {

namespace {

const char kIndexHtml[] =
#include "explore/site/index.html.inc"
    ;
const char kAppJs[] =
#include "explore/site/app.js.inc"
    ;
const char kAppCss[] =
#include "explore/site/app.css.inc"
    ;
const char kIfaThemeCss[] =
#include "explore/site/ifa-theme.css.inc"
    ;

using explore::json_escape;

std::string quoted(const std::string &s) { return "\"" + json_escape(s) + "\""; }

// "data/module-3.js" -> 3 when `path` is `prefix` + an integer + `suffix`.
std::optional<int64_t> numbered(const std::string &path, const std::string &prefix,
                                const std::string &suffix) {
  if (path.size() <= prefix.size() + suffix.size() || path.compare(0, prefix.size(), prefix) != 0 ||
      path.compare(path.size() - suffix.size(), suffix.size(), suffix) != 0) {
    return std::nullopt;
  }
  std::string_view mid(path.data() + prefix.size(), path.size() - prefix.size() - suffix.size());
  if (mid.empty() || mid.find_first_not_of("0123456789") != std::string_view::npos) {
    return std::nullopt;
  }
  int64_t val = 0;
  auto [ptr, ec] = std::from_chars(mid.data(), mid.data() + mid.size(), val);
  if (ec != std::errc() || ptr != mid.data() + mid.size()) return std::nullopt;
  return val;
}

std::string data_script(const std::string &name, const std::string &json) {
  return "lwData(" + quoted(name) + ", " + json + ");\n";
}

std::vector<std::string> split_lines(const std::string &text) {
  std::vector<std::string> out;
  size_t start = 0;
  while (start <= text.size()) {
    size_t nl = text.find('\n', start);
    if (nl == std::string::npos) {
      if (start < text.size()) out.push_back(text.substr(start));
      break;
    }
    out.push_back(text.substr(start, nl - start));
    start = nl + 1;
  }
  return out;
}

std::string lines_json(const std::vector<std::string> &lines) {
  std::string out;
  for (size_t i = 0; i < lines.size(); ++i) out += (i ? "," : "") + quoted(lines[i]);
  return out;
}

// Finds the insertion offset right after the first `needle` that follows `after`.
std::optional<size_t> find_insert_pos(const std::string &doc, const std::string &after,
                                      const std::string &needle) {
  size_t a = doc.find(after);
  if (a == std::string::npos) return std::nullopt;
  size_t n = doc.find(needle, a);
  if (n == std::string::npos) return std::nullopt;
  return n + needle.size();
}

}  // namespace

std::string ExploreSite::tree_json(int64_t root_occ) {
  struct Node {
    std::string json;
    std::vector<int64_t> kids;
  };
  std::map<int64_t, Node> nodes;
  db_.each_row(
      "WITH RECURSIVE t(o) AS (SELECT ? UNION ALL SELECT n.occ_id FROM node n JOIN t ON n.parent_occ = t.o) "
      "SELECT n.occ_id, n.parent_occ, n.syntax_id, n.kind, n.symbol, n.text, n.file, n.line, n.col, "
      "n.end_line, n.end_col, n.derived_from_occ, n.origin_macro, "
      "(SELECT group_concat(scope_id) FROM node_scope ns WHERE ns.occ_id = n.occ_id) "
      "FROM t JOIN node n ON n.occ_id = t.o ORDER BY n.occ_id",
      {root_occ}, [&](const explore::RecordDb::Row &r) {
        int64_t occ = r.integer(0);
        Node &n = nodes[occ];
        n.json = "\"o\":" + r.json(0) + ",\"s\":" + r.json(2) + ",\"k\":" + r.json(3) + ",\"y\":" +
                 r.json(4) + ",\"t\":" + r.json(5) + ",\"f\":" + r.json(6) + ",\"l\":" + r.json(7) +
                 ",\"c\":" + r.json(8) + ",\"el\":" + r.json(9) + ",\"ec\":" + r.json(10) +
                 ",\"d\":" + r.json(11) + ",\"m\":" + r.json(12) + ",\"sc\":[" +
                 (r.is_null(13) ? "" : r.text(13)) + "]";
        if (occ != root_occ && !r.is_null(1)) {
          nodes[r.integer(1)].kids.push_back(occ);
        }
      });
  if (!nodes.count(root_occ)) return "null";
  // Children were added in occurrence order, which is their order.
  std::function<std::string(int64_t)> emit = [&](int64_t occ) {
    Node &n = nodes[occ];
    std::string out = "{" + n.json + ",\"ch\":[";
    for (size_t i = 0; i < n.kids.size(); ++i) out += (i ? "," : "") + emit(n.kids[i]);
    return out + "]}";
  };
  return emit(root_occ);
}

std::string ExploreSite::meta_json() {
  std::string out = "{";
  out += "\"meta\":" + db_.rows_json("SELECT key, value FROM meta");
  out += ",\"modules\":" +
         db_.rows_json(
             "SELECT m.id, m.path, m.lang, m.scope_id, m.cached, "
             "(SELECT count(*) FROM form f WHERE f.module_id = m.id) AS forms, "
             "(SELECT interface_id FROM module_interface mi WHERE mi.module_id = m.id) AS interface_id "
             "FROM module m ORDER BY m.id");
  out += ",\"imports\":" + db_.rows_json("SELECT importer_id, imported_id, seq FROM module_import");
  out += ",\"diagnostics\":" +
         db_.rows_json("SELECT id, severity, code, file, line, col, message, notes FROM diagnostic ORDER BY id");
  out += ",\"runs\":" +
         db_.rows_json(
             "SELECT id, purpose, outcome, passes, ms, module_id, liveness_computed, "
             "summary_json IS NOT NULL AS has_page, length(codegen) AS codegen_bytes "
             "FROM analysis_run ORDER BY id");
  out += ",\"steps\":" +
         db_.rows_json(
             "SELECT id, phase, kind, macro, outcome, before_occ, after_occ, intro_scope, def_scope, "
             "parent_step, module_id, (SELECT line FROM node WHERE occ_id = before_occ) AS line, "
             "(SELECT col FROM node WHERE occ_id = before_occ) AS col, "
             "(SELECT file FROM node WHERE occ_id = before_occ) AS file FROM expansion_step ORDER BY id");
  out += ",\"scopes\":" + db_.rows_json("SELECT id, kind, step_id FROM scope ORDER BY id");
  out += ",\"clones\":" +
         db_.rows_json(
             "SELECT id, strategy, function, call_sites, groups, redirected, outcome, reason, keys, "
             "clone_names, probe_run_id FROM clone_decision ORDER BY id");
  out += ",\"ambs\":" +
         db_.rows_json(
             "SELECT a.amb_syntax_id, a.tier, a.alt_index, a.outcome, a.reason, a.probe_run_id, "
             "(SELECT min(line) FROM node n WHERE n.syntax_id = a.amb_syntax_id) AS line "
             "FROM amb_resolution a ORDER BY a.amb_syntax_id, a.tier, a.alt_index");
  out += ",\"interfaces\":" +
         db_.rows_json(
             "SELECT i.id, i.language, i.explicit_names, i.explicit_decls, i.allowed_decls, "
             "(SELECT count(*) FROM interface_name n WHERE n.interface_id = i.id AND n.visible IS NOT NULL) AS visible, "
             "(SELECT count(*) FROM interface_name n WHERE n.interface_id = i.id AND n.visible IS NULL) AS hidden "
             "FROM interface i ORDER BY i.id");
  out += ",\"stages\":" +
         db_.rows_json(
             "SELECT stage, count(*) AS nodes FROM node WHERE stage IN ('syntax_stage', 'final') GROUP BY stage");
  return out + "}";
}

std::string ExploreSite::module_json(int64_t id) {
  std::string out = "{\"id\":" + std::to_string(id);
  out += ",\"module\":" +
         db_.rows_json("SELECT id, path, lang, scope_id, cached FROM module WHERE id = ?", {id});
  std::string source;
  db_.each_row("SELECT text FROM source WHERE module_id = ?", {id},
               [&](const explore::RecordDb::Row &r) { source = r.text(0); });
  out += ",\"source\":" + quoted(source);
  out += ",\"forms\":" +
         db_.rows_json(
             "SELECT form_index, kind, line, col, text, parsed_occ, amb_count, imported_id FROM form "
             "WHERE module_id = ? ORDER BY form_index",
             {id});
  out += ",\"choices\":" +
         db_.rows_json(
             "SELECT form_index, kind, kept, kept_rule, dropped, dropped_rule, kept_priority, dropped_priority, "
             "child, line, col, end_line, end_col, text FROM parse_choice WHERE module_id = ? "
             "ORDER BY form_index, line, col, end_line, end_col",
             {id});
  out += ",\"grammar\":" +
         db_.rows_json(
             "SELECT form_index, op, production, rhs FROM grammar_rule WHERE module_id = ? ORDER BY rowid",
             {id});
  // The parsed tree of each statement and expression.
  out += ",\"trees\":{";
  bool first = true;
  std::vector<std::pair<int64_t, int64_t>> roots;
  db_.each_row("SELECT form_index, parsed_occ FROM form WHERE module_id = ? AND parsed_occ IS NOT NULL",
               {id}, [&](const explore::RecordDb::Row &r) { roots.emplace_back(r.integer(0), r.integer(1)); });
  for (auto [form, occ] : roots) {
    out += (first ? "\"" : ",\"") + std::to_string(form) + "\":" + tree_json(occ);
    first = false;
  }
  out += "}";
  // Where else each of its parsed nodes' syntax appears (stage, step, occ).
  out += ",\"history\":{";
  std::map<int64_t, std::string> hist;
  db_.each_row(
      "SELECT DISTINCT p.syntax_id, n.stage, n.step_id, n.occ_id FROM node p "
      "JOIN node n ON n.syntax_id = p.syntax_id AND n.stage != 'parsed' "
      "WHERE p.stage = 'parsed' AND p.module_id = ? ORDER BY p.syntax_id, n.occ_id",
      {id}, [&](const explore::RecordDb::Row &r) {
        std::string &h = hist[r.integer(0)];
        h += (h.empty() ? "[" : ",[") + r.json(1) + "," + r.json(2) + "," + r.json(3) + "]";
      });
  first = true;
  for (auto &[sid, h] : hist) {
    out += (first ? "\"" : ",\"") + std::to_string(sid) + "\":[" + h + "]";
    first = false;
  }
  out += "}";
  // IFA's attributes for them, per run.
  out += ",\"attrs\":" +
         db_.rows_json(
             "SELECT a.syntax_id, a.run_id, a.types, a.constant, a.monomorphic, a.fields, a.contours, a.binder, "
             "a.live, a.targets "
             "FROM attr a WHERE a.syntax_id IN (SELECT syntax_id FROM node WHERE stage = 'parsed' AND module_id = ?) "
             "ORDER BY a.syntax_id, a.run_id",
             {id});
  // Step 17 M2 (W6): the parameter modes of the functions written here.
  out += ",\"param_modes\":" +
         db_.rows_json(
             "SELECT p.syntax_id, p.run_id, p.function, p.contour, p.param, p.name, p.mode, p.returns, "
             "p.reason, p.site_line, p.site_col FROM param_mode p "
             "WHERE p.syntax_id IN (SELECT syntax_id FROM node WHERE stage = 'parsed' AND module_id = ?) "
             "ORDER BY p.run_id, p.syntax_id, p.contour, p.param",
             {id});
  // Step 18 W6: what the nodes written here read and write.
  out += ",\"effects\":" +
         db_.rows_json(
             "SELECT e.syntax_id, e.run_id, e.grp, e.type, e.kind, e.site_line, e.site_col, e.made_line, "
             "e.made_col, e.via_line, e.via_col FROM effect e "
             "WHERE e.syntax_id IN (SELECT syntax_id FROM node WHERE stage = 'parsed' AND module_id = ?) "
             "ORDER BY e.run_id, e.syntax_id, e.grp",
             {id});
  return out + "}";
}

std::string ExploreSite::interface_json(int64_t id) {
  return "{\"id\":" + std::to_string(id) + ",\"names\":" +
         db_.rows_json(
             "SELECT name, visible, canonical, kind, phase, origin FROM interface_name "
             "WHERE interface_id = ? ORDER BY rowid",
             {id}) +
         "}";
}

std::string ExploreSite::step_json(int64_t id) {
  int64_t before = -1, after = -1;
  db_.each_row("SELECT before_occ, coalesce(after_occ, -1) FROM expansion_step WHERE id = ?", {id},
               [&](const explore::RecordDb::Row &r) {
                 before = r.integer(0);
                 after = r.integer(1);
               });
  std::string out = "{\"id\":" + std::to_string(id);
  out += ",\"before\":" + (before >= 0 ? tree_json(before) : std::string("null"));
  out += ",\"after\":" + (after >= 0 ? tree_json(after) : std::string("null"));
  out += ",\"children\":" + db_.rows_json("SELECT id FROM expansion_step WHERE parent_step = ? ORDER BY id", {id});
  return out + "}";
}

std::string ExploreSite::stage_json(const std::string &stage) {
  int64_t root = -1;
  db_.each_row(stage == "syntax_stage"
                   ? "SELECT min(occ_id) FROM node WHERE stage = 'syntax_stage' AND parent_occ IS NULL"
                   : "SELECT min(occ_id) FROM node WHERE stage = 'final' AND parent_occ IS NULL",
               {}, [&](const explore::RecordDb::Row &r) {
                 if (!r.is_null(0)) root = r.integer(0);
               });
  return "{\"stage\":" + quoted(stage) + ",\"tree\":" + (root >= 0 ? tree_json(root) : "null") + "}";
}

// IFA's own explorer page for run `id`: its document with the passes put
// back, and every module's source as the explorer's source files.
std::optional<std::string> ExploreSite::run_page(int64_t id) {
  std::string doc, purpose;
  bool found = false;
  db_.each_row("SELECT summary_json, purpose FROM analysis_run WHERE id = ? AND summary_json IS NOT NULL",
               {id}, [&](const explore::RecordDb::Row &r) {
                 doc = r.text(0);
                 purpose = r.text(1);
                 found = true;
               });
  if (!found) return std::nullopt;
  std::string passes;
  db_.each_row(
      "SELECT pass, summary_only, summary_json, delta_json FROM analysis_pass WHERE run_id = ? ORDER BY pass",
      {id}, [&](const explore::RecordDb::Row &r) {
        if (!passes.empty()) passes += ",\n";
        passes += "      {\"pass\": " + std::to_string(r.integer(0));
        if (r.integer(1) || r.is_null(3)) {
          passes += ", \"summary_only\": true, \"summary\": " + r.text(2) + "}";
        } else {
          passes += ", \"summary_only\": false, \"data\": " + r.text(3) + "}";
        }
      });
  std::string entry_lines, files;
  db_.each_row("SELECT m.id, m.path, s.text FROM module m JOIN source s ON s.module_id = m.id ORDER BY m.id", {},
               [&](const explore::RecordDb::Row &r) {
                 std::vector<std::string> lines = split_lines(r.text(2));
                 if (r.integer(0) == 0) entry_lines = lines_json(lines);
                 files += (files.empty() ? "\n      " : ",\n      ") +
                          std::string("{\"path\": ") + quoted(r.text(1)) + ", \"lines\": [" + lines_json(lines) + "]}";
               });
  // Locate all insertion points in the skeleton `doc` before mutating it, then
  // splice from highest offset to lowest so source text containing `"lines": [`
  // or `"files": [` can never shift or hijack a subsequent insertion.
  struct Splice {
    size_t pos;
    const std::string *text;
  };
  std::vector<Splice> splices;
  if (auto p = find_insert_pos(doc, "\"phase3_ifa\"", "\"passes\": [\n"))
    splices.push_back({*p, &passes});
  if (auto p = find_insert_pos(doc, "\"phase1_source\"", "\"files\": ["))
    splices.push_back({*p, &files});
  if (auto p = find_insert_pos(doc, "\"phase1_source\"", "\"lines\": ["))
    splices.push_back({*p, &entry_lines});
  std::sort(splices.begin(), splices.end(),
            [](const Splice &a, const Splice &b) { return a.pos > b.pos; });
  for (const Splice &sp : splices) doc.insert(sp.pos, *sp.text);
  std::string title = "run " + std::to_string(id) + ": " + purpose;
  IfaExplorerPage look;
  look.brand = "langwb explore";
  look.home_href = "../index.html#runs";
  look.home_label = "\u2190 analysis runs";
  look.theme_css = kIfaThemeCss;
  return ifa_explorer_html(title.c_str(), doc, look);
}

std::optional<explore::SiteFile> ExploreSite::file(const std::string &path) {
  auto js = [&](const std::string &name, const std::string &json) {
    return explore::SiteFile{explore::content_type_for(path), data_script(name, json)};
  };
  if (path == "index.html") return explore::SiteFile{explore::content_type_for(path), kIndexHtml};
  if (path == "app.js") return explore::SiteFile{explore::content_type_for(path), kAppJs};
  if (path == "app.css") return explore::SiteFile{explore::content_type_for(path), kAppCss};
  if (path == "data/meta.js") return js("meta", meta_json());
  if (path == "data/stage-syntax_stage.js") return js("stage-syntax_stage", stage_json("syntax_stage"));
  if (path == "data/stage-final.js") return js("stage-final", stage_json("final"));
  if (auto m = numbered(path, "data/module-", ".js")) {
    return js("module-" + std::to_string(*m), module_json(*m));
  }
  if (auto i = numbered(path, "data/interface-", ".js")) {
    return js("interface-" + std::to_string(*i), interface_json(*i));
  }
  if (auto s = numbered(path, "data/step-", ".js")) {
    return js("step-" + std::to_string(*s), step_json(*s));
  }
  if (auto r = numbered(path, "ifa/run-", ".html")) {
    if (std::optional<std::string> page = run_page(*r)) {
      return explore::SiteFile{explore::content_type_for(path), std::move(*page)};
    }
  }
  return std::nullopt;
}

std::vector<std::string> ExploreSite::paths() {
  std::vector<std::string> out = {"index.html", "app.js", "app.css", "data/meta.js",
                                  "data/stage-syntax_stage.js", "data/stage-final.js"};
  db_.each_row("SELECT id FROM module ORDER BY id", {}, [&](const explore::RecordDb::Row &r) {
    out.push_back("data/module-" + std::to_string(r.integer(0)) + ".js");
  });
  db_.each_row("SELECT id FROM interface ORDER BY id", {}, [&](const explore::RecordDb::Row &r) {
    out.push_back("data/interface-" + std::to_string(r.integer(0)) + ".js");
  });
  db_.each_row("SELECT id FROM expansion_step ORDER BY id", {}, [&](const explore::RecordDb::Row &r) {
    out.push_back("data/step-" + std::to_string(r.integer(0)) + ".js");
  });
  db_.each_row("SELECT id FROM analysis_run WHERE summary_json IS NOT NULL ORDER BY id", {},
               [&](const explore::RecordDb::Row &r) {
                 out.push_back("ifa/run-" + std::to_string(r.integer(0)) + ".html");
               });
  return out;
}

}  // namespace langwb
