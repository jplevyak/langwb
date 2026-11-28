#pragma once

// Serving and exporting a compilation record's pages (Step 13 M4): the
// language-neutral part. A front end supplies the site as a function from a
// path to a file; the server answers GET requests with it on localhost, and
// the exporter writes every file the front end lists, so the two always show
// the same pages.

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace langwb::explore {

struct SiteFile {
  std::string content_type;
  std::string body;
};
// `path` has no leading '/' ("index.html", "data/meta.js").
using Site = std::function<std::optional<SiteFile>(const std::string &path)>;

// Serves `site` on 127.0.0.1:`port` (0: any free port) until killed. Prints
// the URL to stdout once listening. Returns false if it cannot listen.
bool serve_site(const Site &site, int port, std::string *err);

// Writes each of `paths` (as `site` returns it) under `dir`, creating
// directories as needed.
bool export_site(const Site &site, const std::vector<std::string> &paths, const std::string &dir,
                 std::string *err);

// The content type for a file name, by extension.
std::string content_type_for(const std::string &path);

}  // namespace langwb::explore
