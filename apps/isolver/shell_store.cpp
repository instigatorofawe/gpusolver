#include "shell_store.hpp"

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string_view>
#include <system_error>

namespace isolver {

namespace fs = std::filesystem;

fs::path effective_source_dir(const fs::path& compiled_source_dir) {
  const char* no_fallback = std::getenv("ISOLVER_NO_SOURCE_FALLBACK");
  if (no_fallback && *no_fallback && std::string_view(no_fallback) != "0") return {};
  return compiled_source_dir;
}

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

namespace {

fs::path first_existing_file(const std::vector<fs::path>& candidates) {
  std::error_code ec;
  for (const auto& p : candidates)
    if (fs::is_regular_file(p, ec)) {
      const fs::path c = fs::weakly_canonical(p, ec);
      return ec ? p : c;
    }
  return {};
}

}  // namespace

fs::path notices_file(const fs::path& executable, const fs::path& source_dir) {
  const fs::path exe_dir = executable.parent_path();
  std::vector<fs::path> candidates = {
      exe_dir / ".." / "Resources" / "THIRD_PARTY_NOTICES.txt",               // macOS .app bundle
      exe_dir / ".." / "share" / "doc" / "isolver" / "THIRD_PARTY_NOTICES.txt",  // Linux tarball
      exe_dir / ".." / "THIRD_PARTY_NOTICES.txt",                             // package top-level
  };
  if (!source_dir.empty()) candidates.push_back(source_dir / "packaging" / "THIRD_PARTY_NOTICES.txt");
  return first_existing_file(candidates);
}

fs::path rust_notices_file(const fs::path& executable, const fs::path& source_dir) {
  const fs::path exe_dir = executable.parent_path();
  std::vector<fs::path> candidates = {
      exe_dir / ".." / "Resources" / "THIRD_PARTY_NOTICES_RUST.txt",
      exe_dir / ".." / "share" / "doc" / "isolver" / "THIRD_PARTY_NOTICES_RUST.txt",
      exe_dir / ".." / "THIRD_PARTY_NOTICES_RUST.txt",
      exe_dir / "THIRD_PARTY_NOTICES_RUST.txt",  // build dir (Linux)
      exe_dir / ".." / ".." / ".." / "THIRD_PARTY_NOTICES_RUST.txt",  // build dir (macOS .app/Contents/MacOS)
  };
  if (!source_dir.empty()) candidates.push_back(source_dir / "packaging" / "THIRD_PARTY_NOTICES_RUST.txt");
  return first_existing_file(candidates);
}

std::string load_full_notices(const fs::path& executable, const fs::path& source_dir, fs::path* notices_path,
                              fs::path* rust_notices_path) {
  const fs::path nf = notices_file(executable, source_dir);
  const fs::path rf = rust_notices_file(executable, source_dir);
  if (notices_path) *notices_path = nf;
  if (rust_notices_path) *rust_notices_path = rf;
  if (nf.empty()) return {};
  std::ifstream in(nf, std::ios::binary);
  if (!in) return {};
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (!rf.empty()) {
    text += "\nAdditional Rust crate notices file: " + rf.string() + "\n";
  }
  return text;
}

}  // namespace isolver
