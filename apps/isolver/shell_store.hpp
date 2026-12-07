// Shell-side file locations (no Slint). Everything else the shell once kept here (spot documents, recent
// files, window state, templates, atomic writes) is the app core's since the S1 integration: SpotDocument /
// DocumentModel, RecentFiles, UiStateStore, list_templates and file_io in src/app
// (docs/design/gui_s1_integration.md).
#pragma once

#include <filesystem>
#include <vector>

namespace isolver {

// Returns `compiled_source_dir` unless ISOLVER_NO_SOURCE_FALLBACK is set to a non-empty value other than "0"
// (used by packaged smoke tests so a broken bundled share/isolver/templates lookup cannot silently fall back).
std::filesystem::path effective_source_dir(const std::filesystem::path& compiled_source_dir);

// Where the built-in templates may be: next to the executable (Linux: <exe dir>/templates; macOS bundle:
// Contents/Resources/Templates), then the source tree's schemas/examples (development builds).
std::vector<std::filesystem::path> template_dirs(const std::filesystem::path& executable,
                                                 const std::filesystem::path& source_dir);
// The first of template_dirs() that exists ("" when none does): AppPaths::templates_dir.
std::filesystem::path builtin_templates_dir(const std::filesystem::path& executable,
                                            const std::filesystem::path& source_dir);

// Where THIRD_PARTY_NOTICES.txt / THIRD_PARTY_NOTICES_RUST.txt live: macOS Contents/Resources, Linux
// ../share/doc/isolver or package root, or the source/build tree in development builds.
std::filesystem::path notices_file(const std::filesystem::path& executable,
                                   const std::filesystem::path& source_dir);
std::filesystem::path rust_notices_file(const std::filesystem::path& executable,
                                        const std::filesystem::path& source_dir);
// Reads THIRD_PARTY_NOTICES.txt (empty if not found), recording the resolved notice paths if requested.
std::string load_full_notices(const std::filesystem::path& executable,
                              const std::filesystem::path& source_dir,
                              std::filesystem::path* notices_path = nullptr,
                              std::filesystem::path* rust_notices_path = nullptr);

}  // namespace isolver
