#include "shell_store.hpp"

#include <system_error>

namespace isolver {

namespace fs = std::filesystem;

std::vector<fs::path> template_dirs(const fs::path& executable, const fs::path& source_dir) {
  std::vector<fs::path> dirs;
  const fs::path exe_dir = executable.parent_path();
  dirs.push_back(exe_dir / ".." / "Resources" / "Templates");        // macOS bundle
  dirs.push_back(exe_dir / ".." / "share" / "isolver" / "templates");  // Linux relocatable tarball
  dirs.push_back(exe_dir / "templates");                               // Linux build tree
  if (!source_dir.empty()) dirs.push_back(source_dir / "schemas" / "examples");
  return dirs;
}

fs::path builtin_templates_dir(const fs::path& executable, const fs::path& source_dir) {
  std::error_code ec;
  for (const auto& d : template_dirs(executable, source_dir))
    if (fs::is_directory(d, ec)) {
      const fs::path c = fs::weakly_canonical(d, ec);
      return ec ? d : c;
    }
  return {};
}

}  // namespace isolver
