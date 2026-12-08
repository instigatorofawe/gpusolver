#include "app/library.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <nlohmann/json.hpp>
#include <system_error>

#include "app/file_io.hpp"
#include "app/paths.hpp"
#include "app/spot_document.hpp"

namespace gs::app {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {
std::string lower(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}
bool hidden(const fs::path& p) {
  const std::string n = p.filename().string();
  return n.empty() || n[0] == '.';
}

void scan(const fs::path& dir, int depth, std::vector<RangeEntry>& out) {
  if (depth > 8) return;
  std::error_code ec;
  std::vector<RangeEntry> folders, files;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const fs::path p = it->path();
    if (hidden(p)) continue;
    std::error_code e2;
    if (it->is_directory(e2)) {
      RangeEntry f{p.filename().string(), p, true, {}};
      scan(p, depth + 1, f.children);
      folders.push_back(std::move(f));
    } else if (lower(p.extension().string()) == ".txt") {
      files.push_back({p.stem().string(), p, false, {}});
    }
  }
  auto by_title = [](const RangeEntry& a, const RangeEntry& b) { return lower(a.title) < lower(b.title); };
  std::sort(folders.begin(), folders.end(), by_title);
  std::sort(files.begin(), files.end(), by_title);
  out = std::move(folders);
  out.insert(out.end(), std::make_move_iterator(files.begin()), std::make_move_iterator(files.end()));
}

void add_templates(const fs::path& dir, bool builtin, std::vector<SpotTemplate>& out) {
  std::error_code ec;
  std::vector<SpotTemplate> found;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const fs::path p = it->path();
    if (hidden(p) || p.extension() != ".ispot") continue;
    const auto d = load_spot_document(p);
    if (!d) continue;
    found.push_back({p.stem().string(), d->name.empty() ? p.stem().string() : d->name, p, builtin});
  }
  std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.path < b.path; });
  out.insert(out.end(), found.begin(), found.end());
}
}  // namespace

bool ensure_library(const fs::path& root, std::string* error) {
  std::error_code ec;
  for (const auto f : {LibraryFolder::kTrees, LibraryFolder::kRanges, LibraryFolder::kSolutions}) {
    fs::create_directories(library_folder(root, f), ec);
    if (ec) {
      if (error) *error = "cannot create " + library_folder(root, f).string() + ": " + ec.message();
      return false;
    }
  }
  return true;
}

std::vector<RangeEntry> list_ranges(const fs::path& root) {
  std::vector<RangeEntry> out;
  scan(library_folder(root, LibraryFolder::kRanges), 0, out);
  return out;
}

std::optional<std::string> load_range_file(const fs::path& file, std::string* error) {
  const auto text = read_file(file, error);
  if (!text) return std::nullopt;
  std::string out;
  for (const char c : *text) {
    if (c == '\r' || c == '\n') continue;
    out += c;
  }
  const auto b = out.find_first_not_of(" \t");
  if (b == std::string::npos) return std::string();
  const auto e = out.find_last_not_of(" \t");
  return out.substr(b, e - b + 1);
}

std::optional<fs::path> save_range_file(const fs::path& root, const std::string& relative, const std::string& text,
                                        std::string* error) {
  const auto p = range_file_path(root, relative, error);
  if (!p || !write_file_atomic(*p, text + "\n", error)) return std::nullopt;
  return p;
}

std::optional<fs::path> range_file_path(const fs::path& root, const std::string& relative, std::string* error) {
  fs::path p = library_folder(root, LibraryFolder::kRanges);
  // Each '/'-separated component is sanitized, so a name cannot leave the Ranges folder.
  std::string part;
  std::vector<std::string> parts;
  for (const char c : relative + "/") {
    if (c == '/' || c == '\\') {
      if (!part.empty() && part != "." && part != "..") parts.push_back(sanitize_file_name(part));
      part.clear();
    } else {
      part += c;
    }
  }
  if (parts.empty()) {
    if (error) *error = "empty range name";
    return std::nullopt;
  }
  std::string name = parts.back();
  parts.pop_back();
  for (const auto& d : parts) p /= d;
  if (lower(fs::path(name).extension().string()) != ".txt") name += ".txt";
  p /= name;
  return p;
}

std::vector<SpotTemplate> list_templates(const fs::path& builtin_dir, const fs::path& library_root) {
  std::vector<SpotTemplate> out;
  if (!builtin_dir.empty()) add_templates(builtin_dir, true, out);
  if (!library_root.empty()) add_templates(library_folder(library_root, LibraryFolder::kTrees), false, out);
  return out;
}

fs::path proposed_solution_path(const fs::path& library_root, const std::string& name) {
  return unique_path(library_folder(library_root, LibraryFolder::kSolutions), sanitize_file_name(name), ".isol");
}

fs::path proposed_spot_path(const fs::path& library_root, const std::string& name) {
  return unique_path(library_folder(library_root, LibraryFolder::kTrees), sanitize_file_name(name), ".ispot");
}

// ---------------------------------------------------------------------------------------------------------
// Favorites
// ---------------------------------------------------------------------------------------------------------

Favorites::Favorites(fs::path file) : file_(std::move(file)) {}

bool Favorites::add(Favorite f) {
  if (f.solution_id.empty()) return false;
  if (f.path.empty()) f.path = "-";
  if (f.created == 0)
    f.created =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  for (auto& x : items_)
    if (x.solution_id == f.solution_id && x.path == f.path) {
      x = std::move(f);
      return true;
    }
  items_.push_back(std::move(f));
  return true;
}

bool Favorites::remove(const std::string& solution_id, const std::string& path) {
  return std::erase_if(items_, [&](const Favorite& f) { return f.solution_id == solution_id && f.path == path; }) > 0;
}

bool Favorites::remove_at(size_t index) {
  if (index >= items_.size()) return false;
  items_.erase(items_.begin() + ptrdiff_t(index));
  return true;
}

bool Favorites::rename_at(size_t index, std::string title) {
  if (index >= items_.size()) return false;
  if (title.empty()) return false;
  items_[index].title = std::move(title);
  return true;
}

bool Favorites::contains(const std::string& solution_id, const std::string& path) const {
  return std::any_of(items_.begin(), items_.end(),
                     [&](const Favorite& f) { return f.solution_id == solution_id && f.path == path; });
}

std::vector<Favorite> Favorites::for_solution(const std::string& solution_id) const {
  std::vector<Favorite> out;
  for (const auto& f : items_)
    if (f.solution_id == solution_id) out.push_back(f);
  return out;
}

bool Favorites::load(std::string* error) {
  items_.clear();
  std::error_code ec;
  if (file_.empty() || !fs::exists(file_, ec)) return true;
  const auto text = read_file(file_, error);
  if (!text) return false;
  const json j = json::parse(*text, nullptr, false);
  if (!j.is_object() || !j.contains("favorites") || !j["favorites"].is_array()) {
    if (error) *error = "favorites: not an isolver.favorites/1 document";
    return false;
  }
  for (const auto& x : j["favorites"]) {
    if (!x.is_object()) continue;
    Favorite f;
    f.solution_id = x.value("solution_id", "");
    f.file = x.value("file", "");
    f.path = x.value("path", "-");
    f.view = x.value("view", "");
    f.title = x.value("title", "");
    f.created = x.value("created", int64_t(0));
    if (!f.solution_id.empty()) items_.push_back(std::move(f));
  }
  return true;
}

bool Favorites::save(std::string* error) const {
  if (file_.empty()) return true;
  json arr = json::array();
  for (const auto& f : items_)
    arr.push_back({{"solution_id", f.solution_id},
                   {"file", f.file},
                   {"path", f.path},
                   {"view", f.view},
                   {"title", f.title},
                   {"created", f.created}});
  return write_file_atomic(file_, json{{"schema", "isolver.favorites/1"}, {"favorites", arr}}.dump(2) + "\n", error);
}

}  // namespace gs::app
