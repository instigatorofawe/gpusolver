#include "app/recent_files.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <nlohmann/json.hpp>
#include <system_error>

#include "app/file_io.hpp"

namespace gs::app {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {
fs::path normal(const fs::path& p) {
  std::error_code ec;
  const fs::path a = fs::absolute(p, ec);
  return (ec ? p : a).lexically_normal();
}
int64_t unix_now() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}
}  // namespace

RecentKind recent_kind_of(const fs::path& p) {
  return p.extension() == ".isol" ? RecentKind::kSolution : RecentKind::kSpot;
}

RecentFiles::RecentFiles(fs::path file, size_t limit) : file_(std::move(file)), limit_(limit ? limit : 1) {}

void RecentFiles::add(const fs::path& p, int64_t now) {
  const fs::path n = normal(p);
  remove(n);
  items_.insert(items_.begin(), RecentFile{n, recent_kind_of(n), now ? now : unix_now()});
  if (items_.size() > limit_) items_.resize(limit_);
}

bool RecentFiles::remove(const fs::path& p) {
  const fs::path n = normal(p);
  const auto it = std::remove_if(items_.begin(), items_.end(), [&](const RecentFile& r) { return r.path == n; });
  const bool found = it != items_.end();
  items_.erase(it, items_.end());
  return found;
}

void RecentFiles::clear() { items_.clear(); }

size_t RecentFiles::prune_missing() {
  const size_t before = items_.size();
  std::erase_if(items_, [](const RecentFile& r) {
    std::error_code ec;
    return !fs::exists(r.path, ec);
  });
  return before - items_.size();
}

std::vector<std::string> RecentFiles::titles() const {
  std::map<std::string, int> count;
  for (const auto& r : items_) ++count[r.path.filename().string()];
  std::vector<std::string> out;
  for (const auto& r : items_) {
    std::string t = r.path.filename().string();
    if (count[t] > 1 && r.path.has_parent_path()) t += " - " + r.path.parent_path().filename().string();
    out.push_back(std::move(t));
  }
  return out;
}

bool RecentFiles::load(std::string* error) {
  items_.clear();
  std::error_code ec;
  if (file_.empty() || !fs::exists(file_, ec)) return true;
  const auto text = read_file(file_, error);
  if (!text) return false;
  const json j = json::parse(*text, nullptr, false);
  if (!j.is_object() || !j.contains("items") || !j["items"].is_array()) {
    if (error) *error = "recent files: not an isolver.recent/1 document";
    return false;
  }
  for (const auto& x : j["items"]) {
    if (!x.is_object() || !x.contains("path") || !x["path"].is_string()) continue;
    RecentFile r;
    r.path = fs::path(x["path"].get<std::string>());
    r.kind = x.value("kind", "") == "solution" ? RecentKind::kSolution : RecentKind::kSpot;
    r.opened_at = x.value("opened_at", int64_t(0));
    if (items_.size() < limit_) items_.push_back(std::move(r));
  }
  return true;
}

bool RecentFiles::save(std::string* error) const {
  if (file_.empty()) return true;
  json items = json::array();
  for (const auto& r : items_)
    items.push_back({{"path", r.path.string()},
                     {"kind", r.kind == RecentKind::kSolution ? "solution" : "spot"},
                     {"opened_at", r.opened_at}});
  const json j = {{"schema", "isolver.recent/1"}, {"items", items}};
  return write_file_atomic(file_, j.dump(2) + "\n", error);
}

}  // namespace gs::app
