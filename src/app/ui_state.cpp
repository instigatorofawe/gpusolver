#include "app/ui_state.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <nlohmann/json.hpp>
#include <system_error>

#include "app/file_io.hpp"

namespace gs::app {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {
std::string key_of(const fs::path& p) {
  std::error_code ec;
  const fs::path a = fs::absolute(p, ec);
  return (ec ? p : a).lexically_normal().generic_string();
}
int64_t overlap(const WindowFrame& f, const ScreenRect& s) {
  const int64_t w = std::max<int64_t>(0, std::min<int64_t>(f.x + f.width, s.x + s.width) - std::max(f.x, s.x));
  const int64_t h = std::max<int64_t>(0, std::min<int64_t>(f.y + f.height, s.y + s.height) - std::max(f.y, s.y));
  return w * h;
}
int64_t unix_now() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}
}  // namespace

WindowFrame fit_to_screens(const WindowFrame& f, const std::vector<ScreenRect>& screens, const WindowFrame& fallback) {
  if (screens.empty()) return f.valid() ? f : fallback;
  WindowFrame out = f;
  size_t best = 0;
  if (!f.valid()) {
    out = fallback;
    const ScreenRect& s = screens[0];
    out.width = std::min(out.width, s.width);
    out.height = std::min(out.height, s.height);
    out.x = s.x + (s.width - out.width) / 2;
    out.y = s.y + (s.height - out.height) / 2;
    return out;
  }
  int64_t most = -1;
  for (size_t i = 0; i < screens.size(); ++i)
    if (const int64_t o = overlap(f, screens[i]); o > most) most = o, best = i;
  const ScreenRect& s = screens[most > 0 ? best : 0];
  out.width = std::min(out.width, s.width);
  out.height = std::min(out.height, s.height);
  out.x = std::clamp(out.x, s.x, s.x + s.width - out.width);
  out.y = std::clamp(out.y, s.y, s.y + s.height - out.height);
  return out;
}

WindowFrame cascade(const WindowFrame& f, int n) {
  WindowFrame out = f;
  out.x += 24 * n;
  out.y += 24 * n;
  return out;
}

UiStateStore::UiStateStore(fs::path file) : file_(std::move(file)) {}

std::optional<WindowFrame> UiStateStore::frame(const std::string& kind) const {
  const auto it = frames_.find(kind);
  if (it == frames_.end()) return std::nullopt;
  return it->second;
}
void UiStateStore::set_frame(const std::string& kind, const WindowFrame& f) {
  auto& cur = frames_[kind];
  if (cur == f) return;
  cur = f;
  dirty_ = true;
}

double UiStateStore::split(const std::string& name, double fallback) const {
  const auto it = splits_.find(name);
  return it == splits_.end() ? fallback : it->second;
}
void UiStateStore::set_split(const std::string& name, double fraction) {
  if (!std::isfinite(fraction)) return;
  fraction = std::clamp(fraction, 0.0, 1.0);
  auto [it, added] = splits_.try_emplace(name, fraction);
  if (!added && it->second == fraction) return;
  it->second = fraction;
  dirty_ = true;
}

std::optional<DocumentUiState> UiStateStore::document(const fs::path& p) const {
  const auto it = docs_.find(key_of(p));
  if (it == docs_.end()) return std::nullopt;
  return it->second;
}
void UiStateStore::set_document(const fs::path& p, DocumentUiState s) {
  if (s.at == 0) s.at = unix_now();
  docs_[key_of(p)] = std::move(s);
  while (docs_.size() > kMaxDocuments) {
    auto oldest = std::min_element(docs_.begin(), docs_.end(),
                                   [](const auto& a, const auto& b) { return a.second.at < b.second.at; });
    docs_.erase(oldest);
  }
  dirty_ = true;
}

bool UiStateStore::load(std::string* error) {
  frames_.clear();
  splits_.clear();
  docs_.clear();
  open_.clear();
  last_new_game_.clear();
  dirty_ = false;
  std::error_code ec;
  if (file_.empty() || !fs::exists(file_, ec)) return true;
  const auto text = read_file(file_, error);
  if (!text) return false;
  const json j = json::parse(*text, nullptr, false);
  if (!j.is_object()) {
    if (error) *error = "ui state: not a JSON object";
    return false;
  }
  try {
    if (const auto w = j.find("windows"); w != j.end() && w->is_object())
      for (const auto& [k, v] : w->items()) {
        if (!v.is_object()) continue;
        WindowFrame f;
        f.x = v.value("x", 0);
        f.y = v.value("y", 0);
        f.width = v.value("width", 0);
        f.height = v.value("height", 0);
        f.maximized = v.value("maximized", false);
        f.full_screen = v.value("full_screen", false);
        frames_[k] = f;
      }
    if (const auto s = j.find("splits"); s != j.end() && s->is_object())
      for (const auto& [k, v] : s->items())
        if (v.is_number()) splits_[k] = std::clamp(v.get<double>(), 0.0, 1.0);
    if (const auto d = j.find("documents"); d != j.end() && d->is_object())
      for (const auto& [k, v] : d->items())
        if (v.is_object())
          docs_[k] = {v.value("last_path", ""),      v.value("view", ""),
                      v.value("at", int64_t(0)),     v.value("panels", ""),
                      v.value("small_panels", ""),   v.value("small_tab", 0),
                      v.value("large_dock_tab", 0),  v.value("small_dock_tab", 0)};
    if (const auto o = j.find("open"); o != j.end() && o->is_array())
      for (const auto& v : *o)
        if (v.is_string()) open_.emplace_back(v.get<std::string>());
    if (const auto f = j.find("files"); f != j.end() && f->is_object())
      if (const auto g = f->find("last_new_game"); g != f->end() && g->is_string()) last_new_game_ = g->get<std::string>();
  } catch (const json::exception& e) {
    if (error) *error = std::string("ui state: ") + e.what();
    return false;
  }
  return true;
}

bool UiStateStore::save(std::string* error) const {
  if (file_.empty()) return true;
  json windows = json::object(), splits = json::object(), docs = json::object(), open = json::array();
  for (const auto& [k, f] : frames_)
    windows[k] = {{"x", f.x},
                  {"y", f.y},
                  {"width", f.width},
                  {"height", f.height},
                  {"maximized", f.maximized},
                  {"full_screen", f.full_screen}};
  for (const auto& [k, v] : splits_) splits[k] = v;
  for (const auto& [k, d] : docs_) {
    docs[k] = {{"last_path", d.last_path}, {"view", d.view}, {"at", d.at}};
    if (!d.panels.empty()) docs[k]["panels"] = d.panels;
    if (!d.small_panels.empty()) docs[k]["small_panels"] = d.small_panels;
    if (d.small_tab != 0) docs[k]["small_tab"] = d.small_tab;
    if (d.large_dock_tab != 0) docs[k]["large_dock_tab"] = d.large_dock_tab;
    if (d.small_dock_tab != 0) docs[k]["small_dock_tab"] = d.small_dock_tab;
  }
  for (const auto& p : open_) open.push_back(p.string());
  json j = {{"schema", "isolver.state/1"},
            {"windows", windows},
            {"splits", splits},
            {"documents", docs},
            {"open", open}};
  // UA3: a new key of the same schema (an older build ignores it; load() reads it when present).
  if (!last_new_game_.empty()) j["files"] = {{"last_new_game", last_new_game_}};
  if (!write_file_atomic(file_, j.dump(2) + "\n", error)) return false;
  dirty_ = false;
  return true;
}

}  // namespace gs::app
