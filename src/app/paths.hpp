// C3' app core: where the app keeps things (gui.md D21, §3.8). Pure std::filesystem + environment, so it
// builds on macOS, Linux and (later, P5) Windows.
//
//   library root   ~/Documents/iSolver (D21; Settings ▸ Files can move it) with Trees/, Ranges/, Solutions/
//   settings dir   macOS ~/Library/Application Support/iSolver; Linux $XDG_CONFIG_HOME/isolver
//                  (~/.config/isolver); Windows %APPDATA%\iSolver
#pragma once

#include <filesystem>
#include <optional>

namespace gs::app {

std::optional<std::filesystem::path> home_dir();
std::filesystem::path default_library_root();  // falls back to the temp directory without a home
std::filesystem::path settings_dir();
std::filesystem::path settings_file();  // settings_dir() / "settings.json"

enum class LibraryFolder { kTrees, kRanges, kSolutions, kPreflopOrders };
std::filesystem::path library_folder(const std::filesystem::path& root, LibraryFolder f);

}  // namespace gs::app
