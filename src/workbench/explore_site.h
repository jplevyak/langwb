#pragma once

// langwb's explorer pages over a compilation record (Step 13 M4): the app
// (index.html, app.js, app.css), its data as script files (data/*.js, each
// `lwData("<name>", <json>)`, so the pages work from file:// as well as from
// the server), and one IFA explorer page per analysis run (ifa/run-<n>.html).

#include <optional>
#include <string>
#include <vector>

#include "explore/explore_server.h"
#include "explore/record_db.h"

namespace langwb {

class ExploreSite {
 public:
  explicit ExploreSite(explore::RecordDb &db) : db_(db) {}
  // The file at `path`, or nothing.
  std::optional<explore::SiteFile> file(const std::string &path);
  // Every path the site has, for --export.
  std::vector<std::string> paths();

 private:
  std::string meta_json();
  std::string module_json(int64_t id);
  std::string step_json(int64_t id);
  std::string interface_json(int64_t id);
  std::string stage_json(const std::string &stage);
  std::string tree_json(int64_t root_occ);
  std::optional<std::string> run_page(int64_t id);

  explore::RecordDb &db_;
};

}  // namespace langwb
