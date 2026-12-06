#include "shell_store.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace isolver {

using nlohmann::json;

namespace {

std::string ext_lower(const fs::path& p) {
  std::string e = p.extension().string();
  for (auto& c : e) c = char(std::tolower(static_cast<unsigned char>(c)));
  return e;
}

}  // namespace

FileKind file_kind(const fs::path& p) {
  const std::string e = ext_lower(p);
  if (e == ".ispot" || e == ".json") return FileKind::kSpot;
  if (e == ".isol") return FileKind::kSolution;
  return FileKind::kUnknown;
}

std::string read_text(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  if (!in) throw std::runtime_error("cannot read " + file.string());
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void write_text_atomic(const fs::path& file, const std::string& text) {
  std::error_code ec;
  if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
  fs::path tmp = file;
  tmp += ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write " + tmp.string());
    out << text;
    out.flush();
    if (!out) throw std::runtime_error("cannot write " + tmp.string());
  }
  fs::rename(tmp, file, ec);
  if (ec) {
    fs::remove(tmp, ec);
    throw std::runtime_error("cannot replace " + file.string());
  }
}

// ---- SpotDocument

SpotDocument SpotDocument::parse(const std::string& text) {
  json j;
  try {
    j = json::parse(text);
  } catch (const json::exception& e) {
    throw std::runtime_error(std::string("not JSON: ") + e.what());
  }
  if (!j.is_object()) throw std::runtime_error("not a gs.spotdoc/1 or gs.spot/1 document");
  const std::string schema = j.value("schema", "");
  SpotDocument d;
  if (schema == "gs.spotdoc/1") {
    if (!j.contains("spot") || !j["spot"].is_object()) throw std::runtime_error("gs.spotdoc/1 without a spot");
    d.doc = std::move(j);
  } else if (schema == "gs.spot/1") {
    d.doc = {{"schema", "gs.spotdoc/1"}, {"spot", std::move(j)}};
  } else {
    throw std::runtime_error("unknown schema '" + schema + "' (expected gs.spotdoc/1 or gs.spot/1)");
  }
  return d;
}

SpotDocument SpotDocument::load(const fs::path& file) {
  try {
    return parse(read_text(file));
  } catch (const std::exception& e) {
    throw std::runtime_error(file.filename().string() + ": " + e.what());
  }
}

SpotDocument SpotDocument::from_spot_json(const std::string& spot_json, const std::string& name) {
  SpotDocument d = parse(spot_json);
  if (!name.empty()) d.set_name(name);
  return d;
}

std::string SpotDocument::text() const { return doc.dump(2) + "\n"; }
void SpotDocument::save(const fs::path& file) const { write_text_atomic(file, text()); }

std::string SpotDocument::name() const { return doc.value("name", ""); }
void SpotDocument::set_name(const std::string& n) { doc["name"] = n; }

std::string SpotDocument::spot_json() const {
  const auto it = doc.find("spot");
  return it == doc.end() ? std::string("{}") : it->dump();
}

std::string SpotDocument::board() const {
  try {
    return doc.at("spot").at("start").value("board", "");
  } catch (const json::exception&) {
    return "";
  }
}

gs::api::EngineOptions SpotDocument::engine_options(const gs::app::Settings& s) const {
  gs::api::EngineOptions o = s.engine_options();
  const auto e = doc.find("engine");
  if (e == doc.end() || !e->is_object()) return o;
  o.engine_id = e->value("engine_id", o.engine_id);
  if (e->contains("threads") && (*e)["threads"].is_number_integer() && (*e)["threads"].get<int>() > 0)
    o.threads = (*e)["threads"].get<int>();
  if (const auto p = e->find("perf"); p != e->end() && p->is_string()) {
    const std::string perf = *p;
    o.perf = perf == "max"          ? gs::api::Performance::kMax
             : perf == "background" ? gs::api::Performance::kBackground
                                    : gs::api::Performance::kBalanced;
  }
  if (const auto opt = e->find("options"); opt != e->end() && opt->is_object()) {
    json merged = o.engine_json.empty() ? json::object() : json::parse(o.engine_json, nullptr, false);
    if (!merged.is_object()) merged = json::object();
    for (auto it = opt->begin(); it != opt->end(); ++it) merged[it.key()] = it.value();
    o.engine_json = merged.dump();
  }
  return o;
}

gs::api::Targets SpotDocument::targets(const gs::app::Settings& s) const {
  gs::api::Targets t = s.targets();
  const auto it = doc.find("targets");
  if (it == doc.end() || !it->is_object()) return t;
  t.target_metric = it->value("target_metric", t.target_metric);
  t.max_iterations = it->value("max_iterations", t.max_iterations);
  t.max_seconds = it->value("max_seconds", t.max_seconds);
  return t;
}

void SpotDocument::add_solution(const std::string& file, const std::string& solution_id, double metric) {
  json entry = {{"file", file}, {"solution_id", solution_id}, {"mode", "standard"}};
  if (metric >= 0) entry["metric"] = metric;
  doc["solutions"].push_back(std::move(entry));
}

// ---- Templates

std::vector<fs::path> template_dirs(const fs::path& executable, const fs::path& source_dir) {
  std::vector<fs::path> dirs;
  const fs::path exe_dir = executable.parent_path();
  dirs.push_back(exe_dir / ".." / "Resources" / "Templates");  // macOS bundle
  dirs.push_back(exe_dir / "templates");                       // Linux build / install
  if (!source_dir.empty()) dirs.push_back(source_dir / "schemas" / "examples");
  return dirs;
}

std::vector<Template> list_templates(const std::vector<fs::path>& dirs) {
  std::vector<Template> out;
  for (const auto& dir : dirs) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) continue;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
      if (!e.is_regular_file() || ext_lower(e.path()) != ".ispot") continue;
      Template t;
      t.file = fs::weakly_canonical(e.path(), ec);
      if (ec) t.file = e.path();
      try {
        t.title = SpotDocument::load(e.path()).name();
      } catch (const std::exception&) {
        continue;
      }
      if (t.title.empty()) t.title = e.path().stem().string();
      out.push_back(std::move(t));
    }
    if (!out.empty()) break;
  }
  std::sort(out.begin(), out.end(),
            [](const Template& a, const Template& b) { return a.file.filename() < b.file.filename(); });
  return out;
}

// ---- RecentFiles

void RecentFiles::load() {
  items_.clear();
  try {
    const json j = json::parse(read_text(file_));
    for (const auto& v : j.value("files", json::array()))
      if (v.is_string()) items_.push_back(v.get<std::string>());
  } catch (const std::exception&) {
  }
  if (items_.size() > kMax) items_.resize(kMax);
}

void RecentFiles::save() const {
  try {
    write_text_atomic(file_, json{{"schema", "isolver.recent/1"}, {"files", items_}}.dump(2) + "\n");
  } catch (const std::exception&) {
  }
}

void RecentFiles::add(const fs::path& p) {
  std::error_code ec;
  fs::path abs = fs::absolute(p, ec);
  const std::string s = (ec ? p : abs.lexically_normal()).string();
  std::erase(items_, s);
  items_.insert(items_.begin(), s);
  if (items_.size() > kMax) items_.resize(kMax);
}

void RecentFiles::clear() { items_.clear(); }

std::vector<fs::path> RecentFiles::list() const {
  std::vector<fs::path> out;
  for (const auto& s : items_) {
    std::error_code ec;
    if (fs::exists(s, ec)) out.emplace_back(s);
  }
  return out;
}

// ---- WindowStateStore

std::string WindowStateStore::key_for(const fs::path& document) {
  if (document.empty()) return "untitled";
  std::error_code ec;
  const fs::path abs = fs::absolute(document, ec);
  return (ec ? document : abs.lexically_normal()).string();
}

void WindowStateStore::load() {
  states_.clear();
  clock_ = 0;
  try {
    const json j = json::parse(read_text(file_));
    const json windows = j.value("windows", json::object());
    for (const auto& [k, v] : windows.items()) {
      if (!v.is_object()) continue;
      WindowState s;
      s.x = v.value("x", 0.0);
      s.y = v.value("y", 0.0);
      s.width = v.value("width", 0.0);
      s.height = v.value("height", 0.0);
      s.has_position = v.value("has_position", false);
      s.maximized = v.value("maximized", false);
      s.tab = v.value("tab", "");
      s.view = v.value("view", "");
      s.path = v.value("path", "");
      s.show_log = v.value("show_log", true);
      const uint64_t used = v.value("used", uint64_t(0));
      states_[k] = Entry{s, used};
      clock_ = std::max(clock_, used);
    }
  } catch (const std::exception&) {
  }
}

void WindowStateStore::save() const {
  json w = json::object();
  for (const auto& [k, e] : states_) {
    const WindowState& s = e.state;
    w[k] = {{"x", s.x},         {"y", s.y},     {"width", s.width},       {"height", s.height},
            {"has_position", s.has_position}, {"maximized", s.maximized}, {"tab", s.tab},
            {"view", s.view},   {"path", s.path}, {"show_log", s.show_log}, {"used", e.used}};
  }
  try {
    write_text_atomic(file_, json{{"schema", "isolver.windows/1"}, {"windows", w}}.dump(2) + "\n");
  } catch (const std::exception&) {
  }
}

std::optional<WindowState> WindowStateStore::get(const std::string& key) const {
  const auto it = states_.find(key);
  if (it == states_.end()) return std::nullopt;
  return it->second.state;
}

void WindowStateStore::put(const std::string& key, const WindowState& s) {
  states_[key] = Entry{s, ++clock_};
  while (states_.size() > kMax) {  // bounded file: drop the least recently used entry
    auto victim = states_.end();
    for (auto it = states_.begin(); it != states_.end(); ++it) {
      if (it->first == key || it->first == "untitled") continue;
      if (victim == states_.end() || it->second.used < victim->second.used) victim = it;
    }
    if (victim == states_.end()) break;
    states_.erase(victim);
  }
}

}  // namespace isolver
