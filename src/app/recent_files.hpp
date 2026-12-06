// C3' app core: File ▸ Open Recent (gui.md §3.8 "recents (v0.1: system Open Recent)"). Slint has no
// system recents, so the app keeps its own list in settings_dir() / "recent.json". UI thread only.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace gs::app {

enum class RecentKind : uint8_t { kSpot, kSolution };  // .ispot / .json spots; .isol solutions

struct RecentFile {
  std::filesystem::path path;
  RecentKind kind = RecentKind::kSpot;
  int64_t opened_at = 0;  // seconds since the epoch
  bool operator==(const RecentFile&) const = default;
};

RecentKind recent_kind_of(const std::filesystem::path& p);  // by extension: ".isol" = solution

class RecentFiles {
 public:
  explicit RecentFiles(std::filesystem::path file = {}, size_t limit = 10);

  // Most recent first.
  const std::vector<RecentFile>& items() const { return items_; }
  // Moves `p` to the front (adds it if new; paths compare after normalisation) and trims to the limit.
  void add(const std::filesystem::path& p, int64_t now = 0);  // now = 0: the current time
  bool remove(const std::filesystem::path& p);
  void clear();
  // Drops entries whose file no longer exists; returns how many.
  size_t prune_missing();
  // Menu titles: the file names, with the parent folder added where two names collide.
  std::vector<std::string> titles() const;

  bool load(std::string* error = nullptr);  // missing file = empty list
  bool save(std::string* error = nullptr) const;
  const std::filesystem::path& file() const { return file_; }

 private:
  std::filesystem::path file_;
  size_t limit_;
  std::vector<RecentFile> items_;
};

}  // namespace gs::app
