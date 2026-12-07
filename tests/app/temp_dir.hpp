// A scratch directory for one test, removed on destruction.
#pragma once

#include "../temp_dir.hpp"

namespace gs::app::test {

class TempDir {
 public:
  explicit TempDir(const std::string& tag) : dir_("gs_app_" + tag) {}
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  const std::filesystem::path& path() const { return dir_.path(); }
  std::filesystem::path operator/(const std::string& rel) const { return dir_ / rel; }

 private:
  gs::test::ScopedTempDir dir_;
};

}  // namespace gs::app::test
