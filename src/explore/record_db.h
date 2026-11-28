#pragma once

// A compilation record in SQLite (Step 13, docs/STEP13_EXPLORER.md §3): the
// language-neutral part. It knows nothing about langwb's syntax, so that it
// can move to `ifa/common/` when pyc records too (§5.1). A front end adds its
// own tables with `exec`, and fills them with `prepare`d statements.

#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <string_view>

struct sqlite3;
struct sqlite3_stmt;

namespace langwb::explore {

inline constexpr int kSchemaVersion = 0;

// `s` as the inside of a JSON string literal.
std::string json_escape(std::string_view s);

class RecordDb {
 public:
  RecordDb() = default;
  ~RecordDb();
  RecordDb(const RecordDb &) = delete;
  RecordDb &operator=(const RecordDb &) = delete;

  // Creates `path` afresh (an existing record there is replaced) with the
  // neutral tables, and begins the one transaction a recording writes in.
  bool create(const std::string &path, std::string *err);
  // Commits the recording.
  bool finish(std::string *err);
  // Opens an existing record for reading only.
  bool open_read_only(const std::string &path, std::string *err);

  bool exec(const char *sql, std::string *err = nullptr);

  // A prepared statement: bind 1-based parameters, then `run` (which resets
  // it for the next use). Binding text copies it.
  class Stmt {
   public:
    Stmt() = default;
    Stmt(Stmt &&o) noexcept : st_(o.st_) { o.st_ = nullptr; }
    Stmt &operator=(Stmt &&o) noexcept;
    ~Stmt();
    Stmt &bind(int i, int64_t v);
    Stmt &bind(int i, std::string_view v);
    Stmt &bind_real(int i, double v);
    Stmt &bind_null(int i);
    // Binds `v`, or NULL when `v` is negative (an absent id).
    Stmt &bind_id(int i, int64_t v);
    bool run();

   private:
    friend class RecordDb;
    sqlite3_stmt *st_ = nullptr;
  };
  Stmt prepare(const char *sql);
  int64_t last_insert_id() const;

  // Neutral rows.
  void set_meta(std::string_view key, std::string_view value);
  // `cached`: the front end reused what an earlier compilation read (no source).
  void add_module(int64_t id, std::string_view path, std::string_view lang, int64_t scope_id,
                  bool cached = false);
  void add_module_import(int64_t importer, int64_t imported, int64_t seq);
  void add_source(int64_t module_id, std::string_view text);
  void add_diagnostic(std::string_view severity, std::string_view code, std::string_view file,
                      int line, int col, int end_line, int end_col, std::string_view message,
                      std::string_view notes_json);

  // One result row: columns by index; a NULL reads as 0 / "" (`is_null` tells).
  class Row {
   public:
    int columns() const;
    bool is_null(int i) const;
    int64_t integer(int i) const;
    double real(int i) const;
    std::string text(int i) const;
    // The column as JSON: a number, a string, or null.
    std::string json(int i) const;
    std::string name(int i) const;

   private:
    friend class RecordDb;
    explicit Row(sqlite3_stmt *st) : st_(st) {}
    sqlite3_stmt *st_;
  };
  // Runs one statement with integer parameters, calling `fn` for each row.
  template <class F>
  bool each_row(const char *sql, std::initializer_list<int64_t> params, F &&fn) {
    sqlite3_stmt *st = begin_rows(sql, params);
    if (!st) return false;
    while (step_row(st)) fn(Row(st));
    return end_rows(st);
  }
  // The rows as a JSON array of objects keyed by column name.
  std::string rows_json(const char *sql, std::initializer_list<int64_t> params = {});

  // Runs `sql` (one or more statements) and prints each result row with its
  // columns separated by '|' and NULL as empty, as the sqlite3 shell does.
  bool query(const std::string &sql, FILE *out, std::string *err);

 private:
  sqlite3_stmt *begin_rows(const char *sql, std::initializer_list<int64_t> params);
  static bool step_row(sqlite3_stmt *st);
  bool end_rows(sqlite3_stmt *st);
  bool fail(std::string *err, const char *what);
  sqlite3 *db_ = nullptr;
  Stmt meta_, module_, module_import_, source_, diagnostic_;
};

}  // namespace langwb::explore
