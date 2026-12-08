#include "app/paths.hpp"

#include <cstdlib>
#include <system_error>

namespace gs::app {

namespace fs = std::filesystem;

namespace {
std::optional<fs::path> env_path(const char* name) {
  const char* v = std::getenv(name);
  if (!v || !*v) return std::nullopt;
  return fs::path(v);
}
}  // namespace

std::optional<fs::path> home_dir() {
#ifdef _WIN32
  if (auto p = env_path("USERPROFILE")) return p;
#endif
  return env_path("HOME");
}

fs::path default_library_root() {
  const auto home = home_dir();
  if (!home) {
    std::error_code ec;
    return fs::temp_directory_path(ec) / "iSolver";
  }
  return *home / "Documents" / "iSolver";
}

fs::path settings_dir() {
#if defined(__APPLE__)
  if (const auto home = home_dir()) return *home / "Library" / "Application Support" / "iSolver";
#elif defined(_WIN32)
  if (const auto app = env_path("APPDATA")) return *app / "iSolver";
#else
  if (const auto xdg = env_path("XDG_CONFIG_HOME"); xdg && xdg->is_absolute()) return *xdg / "isolver";
  if (const auto home = home_dir()) return *home / ".config" / "isolver";
#endif
  std::error_code ec;
  return fs::temp_directory_path(ec) / "isolver-settings";
}

fs::path settings_file() { return settings_dir() / "settings.json"; }

fs::path library_folder(const fs::path& root, LibraryFolder f) {
  switch (f) {
    case LibraryFolder::kTrees:
      return root / "Trees";
    case LibraryFolder::kRanges:
      return root / "Ranges";
    case LibraryFolder::kSolutions:
      return root / "Solutions";
    case LibraryFolder::kPreflopOrders:
      return root / "PreflopOrders";
  }
  return root;
}

}  // namespace gs::app
