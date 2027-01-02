#include "explore/record_db.h"

#include <charconv>
#include <cmath>
#include <sqlite3.h>

#include <filesystem>

namespace langwb::explore {

namespace {

const char *kNeutralSchema = R"SQL(
CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT);
CREATE TABLE module (id INTEGER PRIMARY KEY, path TEXT, lang TEXT, scope_id INTEGER,
                     cached INTEGER, cache_key TEXT);
CREATE TABLE module_import (importer_id INTEGER, imported_id INTEGER, seq INTEGER);
CREATE TABLE source (module_id INTEGER PRIMARY KEY, text TEXT);
CREATE TABLE diagnostic (id INTEGER PRIMARY KEY, severity TEXT, code TEXT, file TEXT,
                         line INTEGER, col INTEGER, end_line INTEGER, end_col INTEGER,
                         message TEXT, notes TEXT);
)SQL";

}  // namespace

RecordDb::~RecordDb() {
  meta_ = Stmt();
  module_ = Stmt();
  module_import_ = Stmt();
  source_ = Stmt();
  diagnostic_ = Stmt();
  if (db_) sqlite3_close(db_);
}

bool RecordDb::fail(std::string *err, const char *what) {
  if (err) *err = std::string(what) + ": " + (db_ ? sqlite3_errmsg(db_) : "no database");
  return false;
}

bool RecordDb::create(const std::string &path, std::string *err) {
  std::error_code ec;
  std::filesystem::remove(path, ec);
  if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) !=
      SQLITE_OK) {
    return fail(err, "cannot create record");
  }
  // One process writes the record once: no journal, no syncs.
  if (!exec("PRAGMA journal_mode=OFF; PRAGMA synchronous=OFF;", err)) return false;
  if (!exec(kNeutralSchema, err)) return false;
  if (!exec("BEGIN", err)) return false;
  meta_ = prepare("INSERT OR REPLACE INTO meta (key, value) VALUES (?, ?)");
  module_ = prepare("INSERT INTO module (id, path, lang, scope_id, cached) VALUES (?, ?, ?, ?, ?)");
  module_import_ =
      prepare("INSERT INTO module_import (importer_id, imported_id, seq) VALUES (?, ?, ?)");
  source_ = prepare("INSERT INTO source (module_id, text) VALUES (?, ?)");
  diagnostic_ = prepare(
      "INSERT INTO diagnostic (severity, code, file, line, col, end_line, end_col, message, "
      "notes) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)");
  set_meta("schema_version", std::to_string(kSchemaVersion));
  return true;
}

bool RecordDb::finish(std::string *err) { return exec("COMMIT", err); }

bool RecordDb::open_read_only(const std::string &path, std::string *err) {
  if (db_) {
    sqlite3_close(db_);
    db_ = nullptr;
  }
  if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    bool ok = fail(err, "cannot open record");
    if (db_) {
      sqlite3_close(db_);
      db_ = nullptr;
    }
    return ok;
  }
  // sqlite3_open_v2 opens lazily: read the schema so a file that is not a
  // database fails here ("file is not a database"), not on the first page.
  if (!exec("PRAGMA query_only=1; SELECT count(*) FROM sqlite_master;", err)) {
    if (err) *err = "cannot open record '" + path + "': " + *err;
    return false;
  }
  // Lock `PRAGMA query_only=1` via an authorizer so `--query` cannot flip
  // `PRAGMA query_only=0` or `ATTACH` a new file to create/write databases,
  // while still allowing read-only `ATTACH` of an existing record (e.g. to
  // diff two compilation records) and letting `query_only=1` reject writes
  // with SQLite's standard readonly error.
#ifdef SQLITE_DBCONFIG_DEFENSIVE
  sqlite3_db_config(db_, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
#endif
  sqlite3_set_authorizer(
      db_,
      [](void *, int action, const char *arg1, const char *, const char *, const char *) -> int {
        if (action == SQLITE_PRAGMA) return SQLITE_DENY;
        if (action == SQLITE_ATTACH) {
          if (!arg1 || !*arg1) return SQLITE_DENY;
          std::error_code ec;
          return std::filesystem::is_regular_file(arg1, ec) && !ec ? SQLITE_OK : SQLITE_DENY;
        }
        return SQLITE_OK;
      },
      nullptr);
  return true;
}

bool RecordDb::exec(const char *sql, std::string *err) {
  char *msg = nullptr;
  if (sqlite3_exec(db_, sql, nullptr, nullptr, &msg) != SQLITE_OK) {
    if (err) *err = msg ? msg : "error";
    sqlite3_free(msg);
    return false;
  }
  return true;
}

RecordDb::Stmt &RecordDb::Stmt::operator=(Stmt &&o) noexcept {
  if (this != &o) {
    if (st_) sqlite3_finalize(st_);
    st_ = o.st_;
    o.st_ = nullptr;
  }
  return *this;
}

RecordDb::Stmt::~Stmt() {
  if (st_) sqlite3_finalize(st_);
}

RecordDb::Stmt &RecordDb::Stmt::bind(int i, int64_t v) {
  sqlite3_bind_int64(st_, i, v);
  return *this;
}

RecordDb::Stmt &RecordDb::Stmt::bind(int i, std::string_view v) {
  sqlite3_bind_text(st_, i, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
  return *this;
}

RecordDb::Stmt &RecordDb::Stmt::bind_real(int i, double v) {
  sqlite3_bind_double(st_, i, v);
  return *this;
}

RecordDb::Stmt &RecordDb::Stmt::bind_null(int i) {
  sqlite3_bind_null(st_, i);
  return *this;
}

RecordDb::Stmt &RecordDb::Stmt::bind_id(int i, int64_t v) {
  return v < 0 ? bind_null(i) : bind(i, v);
}

bool RecordDb::Stmt::run() {
  if (!st_) return false;
  int rc = sqlite3_step(st_);
  sqlite3_reset(st_);
  sqlite3_clear_bindings(st_);
  return rc == SQLITE_DONE || rc == SQLITE_ROW;
}

RecordDb::Stmt RecordDb::prepare(const char *sql) {
  Stmt s;
  if (sqlite3_prepare_v2(db_, sql, -1, &s.st_, nullptr) != SQLITE_OK) {
    std::fprintf(stderr, "langwb: record: %s\n  in: %s\n", sqlite3_errmsg(db_), sql);
  }
  return s;
}

void RecordDb::set_meta(std::string_view key, std::string_view value) {
  meta_.bind(1, key).bind(2, value).run();
}

void RecordDb::add_module(int64_t id, std::string_view path, std::string_view lang,
                          int64_t scope_id, bool cached) {
  module_.bind(1, id).bind(2, path).bind(3, lang).bind_id(4, scope_id);
  module_.bind(5, int64_t{cached ? 1 : 0}).run();
}

void RecordDb::add_module_import(int64_t importer, int64_t imported, int64_t seq) {
  module_import_.bind(1, importer).bind(2, imported).bind(3, seq).run();
}

void RecordDb::add_source(int64_t module_id, std::string_view text) {
  source_.bind(1, module_id).bind(2, text).run();
}

void RecordDb::add_diagnostic(std::string_view severity, std::string_view code,
                              std::string_view file, int line, int col, int end_line, int end_col,
                              std::string_view message, std::string_view notes_json) {
  diagnostic_.bind(1, severity).bind(2, code);
  if (file.empty()) diagnostic_.bind_null(3); else diagnostic_.bind(3, file);
  diagnostic_.bind(4, line).bind(5, col).bind(6, end_line).bind(7, end_col).bind(8, message);
  if (notes_json.empty()) diagnostic_.bind_null(9); else diagnostic_.bind(9, notes_json);
  diagnostic_.run();
}

bool RecordDb::query(const std::string &sql, FILE *out, std::string *err) {
  const char *tail = sql.c_str();
  while (tail && *tail) {
    sqlite3_stmt *st = nullptr;
    const char *next = nullptr;
    if (sqlite3_prepare_v2(db_, tail, -1, &st, &next) != SQLITE_OK) {
      return fail(err, "query");
    }
    tail = next;
    if (!st) continue;  // whitespace or a comment
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      int n = sqlite3_column_count(st);
      for (int i = 0; i < n; ++i) {
        if (i) std::fputc('|', out);
        if (sqlite3_column_type(st, i) != SQLITE_NULL) {
          std::fputs(reinterpret_cast<const char *>(sqlite3_column_text(st, i)), out);
        }
      }
      std::fputc('\n', out);
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return fail(err, "query");
  }
  return true;
}

std::string json_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      case '<': out += "\\u003c"; break;  // safe inside <script>
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", c);
          out += buf;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  return out;
}

int RecordDb::Row::columns() const { return sqlite3_column_count(st_); }
bool RecordDb::Row::is_null(int i) const { return sqlite3_column_type(st_, i) == SQLITE_NULL; }
int64_t RecordDb::Row::integer(int i) const { return sqlite3_column_int64(st_, i); }
double RecordDb::Row::real(int i) const { return sqlite3_column_double(st_, i); }
std::string RecordDb::Row::text(int i) const {
  const unsigned char *t = sqlite3_column_text(st_, i);
  return t ? std::string(reinterpret_cast<const char *>(t),
                         static_cast<size_t>(sqlite3_column_bytes(st_, i)))
           : std::string();
}
std::string RecordDb::Row::name(int i) const { return sqlite3_column_name(st_, i); }
std::string RecordDb::Row::json(int i) const {
  switch (sqlite3_column_type(st_, i)) {
    case SQLITE_NULL: return "null";
    case SQLITE_INTEGER: return std::to_string(integer(i));
    case SQLITE_FLOAT: {
      // The shortest text that reads back as the same double: a float64
      // constant (`attr.constant`) keeps every digit (Step 16, M0).
      double v = real(i);
      if (!std::isfinite(v)) return "null";
      char buf[32];
      auto [end, ec] = std::to_chars(buf, buf + sizeof buf, v);
      return ec == std::errc() ? std::string(buf, end) : std::string("null");
    }
    default: return "\"" + json_escape(text(i)) + "\"";
  }
}

sqlite3_stmt *RecordDb::begin_rows(const char *sql, std::initializer_list<int64_t> params) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
    std::fprintf(stderr, "langwb: record: %s\n  in: %s\n", sqlite3_errmsg(db_), sql);
    return nullptr;
  }
  int i = 1;
  for (int64_t p : params) sqlite3_bind_int64(st, i++, p);
  return st;
}

bool RecordDb::step_row(sqlite3_stmt *st) { return sqlite3_step(st) == SQLITE_ROW; }

bool RecordDb::end_rows(sqlite3_stmt *st) {
  sqlite3_finalize(st);
  return true;
}

std::string RecordDb::rows_json(const char *sql, std::initializer_list<int64_t> params) {
  std::string out = "[";
  bool first = true;
  each_row(sql, params, [&](const Row &r) {
    out += first ? "{" : ",{";
    first = false;
    for (int i = 0; i < r.columns(); ++i) {
      if (i) out += ",";
      out += "\"" + json_escape(r.name(i)) + "\":" + r.json(i);
    }
    out += "}";
  });
  return out + "]";
}

}  // namespace langwb::explore
