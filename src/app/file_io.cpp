#include "app/file_io.hpp"

#include <atomic>
#include <fstream>
#include <sstream>
#include <system_error>

namespace gs::app {

namespace fs = std::filesystem;

std::optional<std::string> read_file(const fs::path& file, std::string* error) {
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    if (error) *error = "cannot read " + file.string();
    return std::nullopt;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

bool write_file_atomic(const fs::path& file, const std::string& text, std::string* error) {
  std::error_code ec;
  if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
  // A per-write temporary name, so two models saving the same file at once cannot interleave.
  static std::atomic<uint64_t> counter{0};
  const fs::path tmp = fs::path(file).concat(".tmp" + std::to_string(++counter));
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out << text;
    out.flush();
    if (!out) {
      if (error) *error = "cannot write " + tmp.string();
      out.close();
      fs::remove(tmp, ec);
      return false;
    }
  }
  fs::rename(tmp, file, ec);
  if (ec) {
    if (error) *error = "cannot replace " + file.string() + ": " + ec.message();
    fs::remove(tmp, ec);
    return false;
  }
  return true;
}

std::string sanitize_file_name(const std::string& name) {
  std::string s;
  for (const char c : name) {
    const bool bad = c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
                     c == '>' || c == '|' || (static_cast<unsigned char>(c) < 0x20);
    s += bad ? '-' : c;
  }
  while (!s.empty() && (s.front() == '.' || s.front() == ' ')) s.erase(s.begin());
  while (!s.empty() && (s.back() == '.' || s.back() == ' ')) s.pop_back();
  return s.empty() ? "untitled" : s;
}

fs::path unique_path(const fs::path& dir, const std::string& stem, const std::string& ext) {
  std::error_code ec;
  fs::path p = dir / (stem + ext);
  for (int i = 2; fs::exists(p, ec) && i < 10000; ++i) p = dir / (stem + "-" + std::to_string(i) + ext);
  return p;
}

}  // namespace gs::app
