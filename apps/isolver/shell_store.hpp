// Shell-side file locations (no Slint). Everything else the shell once kept here (spot documents, recent
// files, window state, templates, atomic writes) is the app core's since the S1 integration: SpotDocument /
// DocumentModel, RecentFiles, UiStateStore, list_templates and file_io in src/app
// (docs/design/gui_s1_integration.md).
#pragma once

#include <filesystem>
#include <vector>

namespace isolver {

// Where the built-in templates may be: next to the executable (Linux: <exe dir>/templates; macOS bundle:
// Contents/Resources/Templates), then the source tree's schemas/examples (development builds).
std::vector<std::filesystem::path> template_dirs(const std::filesystem::path& executable,
                                                 const std::filesystem::path& source_dir);
// The first of template_dirs() that exists ("" when none does): AppPaths::templates_dir.
std::filesystem::path builtin_templates_dir(const std::filesystem::path& executable,
                                            const std::filesystem::path& source_dir);

}  // namespace isolver
