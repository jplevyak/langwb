#include "parse/disk_cache.h"

#include <chrono>
#include <filesystem>
#include <mutex>
#include <set>
#include <fcntl.h>
#include <sys/stat.h>
#include <system_error>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace langwb::disk_cache {

const std::string &binary_identity() {
  static const std::string id = [] {
#ifdef __APPLE__
    char exe[4096];
    uint32_t exe_size = sizeof(exe);
    if (_NSGetExecutablePath(exe, &exe_size) != 0) return std::string();
#else
    const char *exe = "/proc/self/exe";
#endif
    struct stat st{};
    if (::stat(exe, &st) != 0) return std::string();
#ifdef __APPLE__
    const struct timespec &mtime = st.st_mtimespec;
#else
    const struct timespec &mtime = st.st_mtim;
#endif
    return std::to_string(st.st_size) + ":" + std::to_string(mtime.tv_sec) + "." +
           std::to_string(mtime.tv_nsec) + ":" + std::to_string(st.st_ino);
  }();
  return id;
}

void touch(const std::string &path) {
  // UTIME_NOW for the modification time, the access time left alone.
  struct timespec times[2];
  times[0].tv_nsec = UTIME_OMIT;
  times[1].tv_nsec = UTIME_NOW;
  (void)::utimensat(AT_FDCWD, path.c_str(), times, 0);
}

void prune_once(const std::string &dir) {
  if (dir.empty()) return;
  static std::mutex mu;
  static std::set<std::string> done;
  {
    std::lock_guard<std::mutex> lock(mu);
    if (!done.insert(dir).second) return;
  }
  namespace fs = std::filesystem;
  const auto now = fs::file_time_type::clock::now();
  const auto max_age = std::chrono::hours(24 * kMaxAgeDays);
  const auto tmp_age = std::chrono::hours(24);
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code fec;
    if (!it->is_regular_file(fec) || fec) continue;
    auto mtime = it->last_write_time(fec);
    if (fec) continue;
    const bool tmp = it->path().filename().string().find(".tmp.") != std::string::npos;
    if (now - mtime > (tmp ? tmp_age : max_age)) fs::remove(it->path(), fec);
  }
}

}  // namespace langwb::disk_cache
