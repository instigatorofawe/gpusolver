#include "app/settings.hpp"

#include <array>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <system_error>

namespace gs::app {

using nlohmann::json;

namespace {

template <class E, size_t N>
const char* enum_name(E v, const std::array<const char*, N>& names) {
  return size_t(v) < N ? names[size_t(v)] : names[0];
}
template <class E, size_t N>
void read_enum(const json& j, const char* key, E& out, const std::array<const char*, N>& names) {
  const auto it = j.find(key);
  if (it == j.end() || !it->is_string()) return;
  for (size_t i = 0; i < N; ++i)
    if (*it == names[i]) out = E(i);
}
template <class T>
void read(const json& j, const char* key, T& out) {
  const auto it = j.find(key);
  if (it == j.end()) return;
  try {
    out = it->get<T>();
  } catch (const json::exception&) {
  }
}
const json& section(const json& j, const char* key) {
  static const json empty = json::object();
  const auto it = j.find(key);
  return it != j.end() && it->is_object() ? *it : empty;
}

constexpr std::array<const char*, 2> kPresets = {"classic", "colour_blind"};
constexpr std::array<const char*, 2> kShading = {"absolute", "relative"};
constexpr std::array<const char*, 2> kBandOrder = {"aggressive_first", "engine"};
constexpr std::array<const char*, 3> kUnits = {"chips", "pct", "bb"};
constexpr std::array<const char*, 2> kNodeId = {"pio", "canonical"};
constexpr std::array<const char*, 3> kPerf = {"background", "balanced", "max"};

}  // namespace

std::string Settings::to_json() const {
  json overrides = json::object();
  for (const auto& [k, v] : appearance.palette_overrides) overrides[k] = v.hex();
  json j = {
      {"schema", "isolver.settings/1"},
      {"appearance",
       {{"palette", enum_name(appearance.palette, kPresets)},
        {"shading", enum_name(appearance.shading, kShading)},
        {"band_order", enum_name(appearance.band_order, kBandOrder)},
        {"fill_by_weight", appearance.fill_by_weight},
        {"palette_overrides", overrides}}},
      {"data",
       {{"units", enum_name(data.units, kUnits)},
        {"node_id", enum_name(data.node_id, kNodeId)},
        {"refresh_on_hover", data.refresh_on_hover},
        {"show_folded_hands", data.show_folded_hands}}},
      {"solver",
       {{"backend", solver.backend},
        {"perf", enum_name(solver.perf, kPerf)},
        {"threads", solver.threads},
        {"accuracy_pct", solver.accuracy_pct},
        {"max_iterations", solver.max_iterations},
        {"isomorphism", solver.isomorphism},
        {"memory_warning", solver.memory_warning}}},
      {"files", {{"library_root", files.library_root}}},
      {"shortcuts",
       {{"vertical_browsing_ctrl", shortcuts.vertical_browsing_ctrl},
        {"number_keys_take_actions", shortcuts.number_keys_take_actions}}},
  };
  return j.dump(2) + "\n";
}

Settings Settings::from_json(const std::string& text, std::string* error) {
  Settings s;
  json j;
  try {
    j = json::parse(text);
  } catch (const json::exception& e) {
    if (error) *error = e.what();
    return s;
  }
  if (!j.is_object()) {
    if (error) *error = "settings: not a JSON object";
    return s;
  }
  const json& a = section(j, "appearance");
  read_enum(a, "palette", s.appearance.palette, kPresets);
  read_enum(a, "shading", s.appearance.shading, kShading);
  read_enum(a, "band_order", s.appearance.band_order, kBandOrder);
  read(a, "fill_by_weight", s.appearance.fill_by_weight);
  for (const auto& [k, v] : section(a, "palette_overrides").items())
    if (v.is_string())
      if (const auto c = Rgb::from_hex(v.get<std::string>())) s.appearance.palette_overrides[k] = *c;
  const json& d = section(j, "data");
  read_enum(d, "units", s.data.units, kUnits);
  read_enum(d, "node_id", s.data.node_id, kNodeId);
  read(d, "refresh_on_hover", s.data.refresh_on_hover);
  read(d, "show_folded_hands", s.data.show_folded_hands);
  const json& v = section(j, "solver");
  read(v, "backend", s.solver.backend);
  read_enum(v, "perf", s.solver.perf, kPerf);
  read(v, "threads", s.solver.threads);
  read(v, "accuracy_pct", s.solver.accuracy_pct);
  read(v, "max_iterations", s.solver.max_iterations);
  read(v, "isomorphism", s.solver.isomorphism);
  read(v, "memory_warning", s.solver.memory_warning);
  read(section(j, "files"), "library_root", s.files.library_root);
  const json& k = section(j, "shortcuts");
  read(k, "vertical_browsing_ctrl", s.shortcuts.vertical_browsing_ctrl);
  read(k, "number_keys_take_actions", s.shortcuts.number_keys_take_actions);
  if (s.solver.threads < 0) s.solver.threads = 0;
  if (!(s.solver.accuracy_pct > 0)) s.solver.accuracy_pct = Settings{}.solver.accuracy_pct;
  return s;
}

ActionPalette Settings::action_palette() const {
  ActionPalette p;
  p.preset = appearance.palette;
  p.shading = appearance.shading;
  p.overrides = appearance.palette_overrides;
  return p;
}

gs::api::EngineOptions Settings::engine_options() const {
  gs::api::EngineOptions o;
  o.threads = solver.threads;
  o.perf = solver.perf;
  o.engine_json = json{{"backend", solver.backend}, {"isomorphism", solver.isomorphism}}.dump();
  return o;
}

gs::api::Targets Settings::targets() const {
  gs::api::Targets t;
  t.target_metric = solver.accuracy_pct;
  t.max_iterations = solver.max_iterations;
  return t;
}

Settings load_settings(const std::filesystem::path& file, std::string* error) {
  std::ifstream in(file, std::ios::binary);
  if (!in) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return Settings::from_json(ss.str(), error);
}

bool save_settings(const Settings& s, const std::filesystem::path& file, std::string* error) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
  const fs::path tmp = fs::path(file).concat(".tmp");
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out << s.to_json();
    if (!out) {
      if (error) *error = "cannot write " + tmp.string();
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

}  // namespace gs::app
