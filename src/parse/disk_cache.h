#pragma once
// The workbench's on-disk caches (grammar tables, compiled meta modules):
// each entry is named by its content, so a rebuilt langwb overwrites its
// entries rather than adding to them, and an entry no run has used for a
// while is removed.
#include <string>

namespace langwb::disk_cache {

// How long an entry may go unused before a prune removes it.
inline constexpr int kMaxAgeDays = 30;

// Identity of the running `langwb` binary (size, modification time, inode),
// shared by on-disk caches to invalidate entries when `langwb` is rebuilt.
const std::string &binary_identity();

// Marks the entry at `path` used now (its modification time), so a prune
// keeps it. Best effort.
void touch(const std::string &path);

// Removes the entries of `dir` no run has used for kMaxAgeDays, and
// temporaries a crashed writer left (`*.tmp.<pid>`) older than a day; once
// per process and directory. Best effort: a reader that loses an entry to
// it compiles again.
void prune_once(const std::string &dir);

}  // namespace langwb::disk_cache
