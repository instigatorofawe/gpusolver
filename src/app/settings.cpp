#include "app/settings.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <type_traits>
#include <nlohmann/json.hpp>
#include <system_error>

#include "app/features.hpp"
#include "app/file_io.hpp"
#include "app/paths.hpp"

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
    if constexpr (std::is_same_v<T, bool>) {
      if (it->is_boolean()) out = it->get<bool>();
    } else if constexpr (std::is_arithmetic_v<T>) {
      if (!it->is_number()) return;
      const double v = it->get<double>();
      if (!std::isfinite(v)) return;
      if constexpr (std::is_integral_v<T>) {
        if (v < double(std::numeric_limits<T>::min()) || v > double(std::numeric_limits<T>::max())) return;
      }
      out = it->get<T>();
    } else {
      out = it->get<T>();
    }
  } catch (const json::exception&) {
  }
}
const json& section(const json& j, const char* key) {
  static const json empty = json::object();
  const auto it = j.find(key);
  return it != j.end() && it->is_object() ? *it : empty;
}

constexpr std::array<const char*, 2> kThemes = {"light", "dark"};
constexpr std::array<const char*, 3> kBrowserLayouts = {"auto", "large", "small"};
constexpr std::array<const char*, 3> kPresets = {"classic", "colour_blind", "warm"};
constexpr std::array<const char*, 2> kShading = {"absolute", "relative"};
constexpr std::array<const char*, 2> kBandOrder = {"aggressive_first", "engine"};
constexpr std::array<const char*, 5> kCellFills = {"range_height", "full", "opacity", "square_size", "bar_width"};
constexpr std::array<const char*, 2> kFrequencies = {"combo", "real"};
constexpr std::array<const char*, 3> kUnits = {"chips", "pct", "bb"};
constexpr std::array<const char*, 2> kNodeId = {"pio", "canonical"};
constexpr std::array<const char*, 3> kPerf = {"background", "balanced", "max"};
constexpr std::array<const char*, 2> kHeat = {"standard", "red-green"};
// Read-only aliases: S1/S2 wrote the red–green heat palette as "pio".
constexpr std::array<const char*, 2> kHeatAliases = {"standard", "pio"};
constexpr std::array<const char*, 4> kSaveModes = {"full", "standard", "no_rivers", "no_turns"};

constexpr const char* kSchemaPrefix = "isolver.settings/";

// Merges `ours` into `base` (objects recursively); `ours` wins on every key it has.
void merge_into(json& base, const json& ours) {
  if (!base.is_object() || !ours.is_object()) {
    base = ours;
    return;
  }
  for (const auto& [k, v] : ours.items()) {
    auto it = base.find(k);
    if (it != base.end() && it->is_object() && v.is_object())
      merge_into(*it, v);
    else
      base[k] = v;
  }
}

json explorer_json(const ExplorerSettings& e) {
  json custom = json::array();
  for (const auto& g : e.custom) custom.push_back({{"name", g.name}, {"expression", g.expression}});
  json plo_custom = json::array();
  for (const auto& g : e.plo_custom) plo_custom.push_back({{"name", g.name}, {"expression", g.expression}});
  return {{"show_eq", e.show_eq},     {"eq_edges", e.eq_edges}, {"show_ev", e.show_ev},     {"ev_edges", e.ev_edges},
          {"custom", custom},         {"plo_custom", plo_custom}, {"full_bars", e.full_bars}, {"percent", e.percent}};
}

void read_explorer(const json& j, ExplorerSettings& e) {
  read(j, "show_eq", e.show_eq);
  read(j, "show_ev", e.show_ev);
  read(j, "full_bars", e.full_bars);
  read(j, "percent", e.percent);
  auto edges = [&](const char* key, std::vector<double>& out) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_array()) return;
    std::vector<double> v;
    for (const auto& x : *it) {
      if (!x.is_number() || !(x.get<double>() >= 0 && x.get<double>() <= 1000)) return;  // malformed: keep the default
      v.push_back(x.get<double>());
    }
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    out = std::move(v);
  };
  edges("eq_edges", e.eq_edges);
  edges("ev_edges", e.ev_edges);
  if (const auto it = j.find("custom"); it != j.end() && it->is_array()) {
    e.custom.clear();
    for (const auto& g : *it)
      if (g.is_object() && g.contains("name") && g["name"].is_string() && g.contains("expression") &&
          g["expression"].is_string())
        e.custom.push_back({g["name"].get<std::string>(), g["expression"].get<std::string>()});
  }
  if (const auto it = j.find("plo_custom"); it != j.end() && it->is_array()) {
    e.plo_custom.clear();
    for (const auto& g : *it)
      if (g.is_object() && g.contains("name") && g["name"].is_string() && g.contains("expression") &&
          g["expression"].is_string())
        e.plo_custom.push_back({g["name"].get<std::string>(), g["expression"].get<std::string>()});
  }
}

}  // namespace

int settings_schema_version(const std::string& schema) {
  if (schema.empty()) return 1;
  if (schema.rfind(kSchemaPrefix, 0) != 0) return 0;
  const std::string n = schema.substr(std::string(kSchemaPrefix).size());
  if (n.empty() || n.size() > 6 || n.find_first_not_of("0123456789") != std::string::npos) return 0;
  return std::stoi(n);
}

std::string migrate_settings_json(const std::string& text) {
  json j = json::parse(text, nullptr, false);
  if (!j.is_object()) return text;
  const std::string schema = j.contains("schema") && j["schema"].is_string() ? j["schema"].get<std::string>() : "";
  int v = settings_schema_version(schema);
  if (v <= 0 || v >= kSettingsVersion) return text;
  // One step per version. 1 -> 2: S0's files had no Files ▸ save / autosave keys and stored
  // "solver.memory_warning" as a fraction or, from the SwiftUI app's habit, as a percentage; v2 keeps the
  // fraction and clamps it here.
  if (v == 1) {
    if (auto s = j.find("solver"); s != j.end() && s->is_object())
      if (auto m = s->find("memory_warning"); m != s->end() && m->is_number()) {
        double f = m->get<double>();
        if (f > 1.0 && f <= 100.0) f /= 100.0;  // "70" meant 70 %
        *m = std::clamp(f, 0.05, 1.0);
      }
    v = 2;
  }
  // 2 -> 3: v2 builds wrote "appearance.theme" on every save although no screen let the user pick it (the
  // value was always the default); v3 stores it only once picked, so a v2 value is not a choice: drop it.
  if (v == 2) {
    if (auto a = j.find("appearance"); a != j.end() && a->is_object()) a->erase("theme");
    v = 3;
  }
  // 3 -> 4: L2 flips the data-colour defaults (Classic -> Warm actions, Standard -> Red–green heat, two- ->
  // four-colour deck; ux_tokens.md "Defaults until the layout packages"). v3 builds wrote all three on every
  // save, so a stored old default cannot be told apart from a value nobody chose: drop it and take the new
  // default. Any other value (Colour-blind, Warm, Red–green, the four-colour deck) was a choice and stays.
  if (v == 3) {
    if (auto a = j.find("appearance"); a != j.end() && a->is_object()) {
      if (auto p = a->find("palette"); p != a->end() && *p == "classic") a->erase(p);
      if (auto h = a->find("heat_palette"); h != a->end() && *h == "standard") a->erase(h);
      if (auto d = a->find("four_colour_deck"); d != a->end() && *d == false) a->erase(d);
    }
    v = 4;
  }
  // 4 -> 5: U7 adds data.explorer and data.graph; their defaults apply.
  if (v == 4) v = 5;
  // 5 -> 6: U8 adds appearance.browser_layout (default auto); U15 adds appearance.cell_fill / normalize_weights
  // and data.frequency_mode / line_memory / auto_refresh_values / bucket_edges (fill_by_weight=false maps to
  // cell_fill=full).
  if (v == 5) v = 6;
  j["schema"] = kSchemaPrefix + std::to_string(v);
  return j.dump();
}

std::string Settings::to_json() const {
  json overrides = json::object();
  for (const auto& [k, v] : appearance.palette_overrides) overrides[k] = v.hex();
  json j = {
      {"schema", kSchemaPrefix + std::to_string(kSettingsVersion)},
      {"appearance",
       {{"browser_layout", enum_name(appearance.browser_layout, kBrowserLayouts)},
        {"palette", enum_name(appearance.palette, kPresets)},
        {"shading", enum_name(appearance.shading, kShading)},
        {"band_order", enum_name(appearance.band_order, kBandOrder)},
        {"fill_by_weight", appearance.fill_by_weight},
        {"cell_fill", enum_name(appearance.cell_fill, kCellFills)},
        {"normalize_weights", appearance.normalize_weights},
        {"palette_overrides", overrides},
        {"heat_palette", enum_name(appearance.heat_palette, kHeat)},
        {"four_colour_deck", appearance.four_colour_deck},
        {"action_numbers", appearance.action_numbers}}},
      {"data",
       {{"units", enum_name(data.units, kUnits)},
        {"node_id", enum_name(data.node_id, kNodeId)},
        {"refresh_on_hover", data.refresh_on_hover},
        {"show_folded_hands", data.show_folded_hands},
        {"explorer", explorer_json(data.explorer)},
        {"graph", {{"hidden_seats", data.graph.hidden_seats}, {"equity", data.graph.equity}, {"ev", data.graph.ev}}},
        {"frequency_mode", enum_name(data.frequency_mode, kFrequencies)},
        {"line_memory", data.line_memory},
        {"auto_refresh_values", data.auto_refresh_values},
        {"bucket_edges", data.bucket_edges}}},
      {"solver",
       {{"backend", solver.backend},
        {"perf", enum_name(solver.perf, kPerf)},
        {"threads", solver.threads},
        {"accuracy_pct", solver.accuracy_pct},
        {"max_iterations", solver.max_iterations},
        {"isomorphism", solver.isomorphism},
        {"memory_warning", solver.memory_warning}}},
      {"files",
       {{"library_root", files.library_root},
        {"default_save_mode", enum_name(files.default_save_mode, kSaveModes)},
        {"autosave_documents", files.autosave_documents},
        {"autosave_interval_s", files.autosave_interval_s},
        {"autosave_solution", files.autosave_solution},
        {"reopen_documents", files.reopen_documents},
        {"show_game_chooser", files.show_game_chooser}}},
      {"shortcuts",
       {{"vertical_browsing_ctrl", shortcuts.vertical_browsing_ctrl},
        {"number_keys_take_actions", shortcuts.number_keys_take_actions}}},
  };
  if (appearance.theme) j["appearance"]["theme"] = enum_name(*appearance.theme, kThemes);
  return j.dump(2) + "\n";
}

Settings Settings::from_json(const std::string& text, std::string* error) { return from_json(text, error, nullptr); }

Settings Settings::from_json(const std::string& text, std::string* error, LoadInfo* info) {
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
  const std::string schema = j.contains("schema") && j["schema"].is_string() ? j["schema"].get<std::string>() : "";
  const int version = settings_schema_version(schema);
  if (info) *info = {version, version > 0 && version < kSettingsVersion, version > kSettingsVersion};
  if (version > 0 && version < kSettingsVersion) j = json::parse(migrate_settings_json(j.dump()));

  const json& a = section(j, "appearance");
  if (const auto it = a.find("theme"); it != a.end() && it->is_string())  // absent or unknown: not picked
    for (size_t i = 0; i < kThemes.size(); ++i)
      if (*it == kThemes[i]) s.appearance.theme = UiTheme(i);
  read_enum(a, "browser_layout", s.appearance.browser_layout, kBrowserLayouts);
  read_enum(a, "palette", s.appearance.palette, kPresets);
  read_enum(a, "shading", s.appearance.shading, kShading);
  read_enum(a, "band_order", s.appearance.band_order, kBandOrder);
  read(a, "fill_by_weight", s.appearance.fill_by_weight);
  if (a.contains("cell_fill")) {
    read_enum(a, "cell_fill", s.appearance.cell_fill, kCellFills);
    s.appearance.fill_by_weight = s.appearance.cell_fill != CellFill::kFull;
  } else {
    s.appearance.cell_fill = s.appearance.fill_by_weight ? CellFill::kRangeHeight : CellFill::kFull;
  }
  read(a, "normalize_weights", s.appearance.normalize_weights);
  for (const auto& [k, v] : section(a, "palette_overrides").items())
    if (v.is_string())
      if (const auto c = Rgb::from_hex(v.get<std::string>())) s.appearance.palette_overrides[k] = *c;
  read_enum(a, "heat_palette", s.appearance.heat_palette, kHeatAliases);
  read_enum(a, "heat_palette", s.appearance.heat_palette, kHeat);
  read(a, "four_colour_deck", s.appearance.four_colour_deck);
  read(a, "action_numbers", s.appearance.action_numbers);
  const json& d = section(j, "data");
  read_enum(d, "units", s.data.units, kUnits);
  read_enum(d, "node_id", s.data.node_id, kNodeId);
  read(d, "refresh_on_hover", s.data.refresh_on_hover);
  read(d, "show_folded_hands", s.data.show_folded_hands);
  read_explorer(section(d, "explorer"), s.data.explorer);
  {
    const json& gr = section(d, "graph");
    read(gr, "equity", s.data.graph.equity);
    read(gr, "ev", s.data.graph.ev);
    if (const auto it = gr.find("hidden_seats"); it != gr.end() && it->is_array()) {
      s.data.graph.hidden_seats.clear();
      for (const auto& v : *it)
        if (v.is_number_integer() && v.get<int>() >= 0 && v.get<int>() < 64) s.data.graph.hidden_seats.push_back(v.get<int>());
    }
  }
  read_enum(d, "frequency_mode", s.data.frequency_mode, kFrequencies);
  read(d, "line_memory", s.data.line_memory);
  read(d, "auto_refresh_values", s.data.auto_refresh_values);
  if (const auto it = d.find("bucket_edges"); it != d.end() && it->is_array() && it->size() == 3) {
    std::vector<double> edges;
    bool ok = true;
    for (const auto& x : *it) {
      if (!x.is_number()) {
        ok = false;
        break;
      }
      const double ev = x.get<double>();
      if (!(ev > 0.0 && ev < 10.0) || (!edges.empty() && ev <= edges.back())) {
        ok = false;
        break;
      }
      edges.push_back(ev);
    }
    if (ok && edges.size() == 3) s.data.bucket_edges = std::move(edges);
  }
  const json& v = section(j, "solver");
  read(v, "backend", s.solver.backend);
  read_enum(v, "perf", s.solver.perf, kPerf);
  read(v, "threads", s.solver.threads);
  read(v, "accuracy_pct", s.solver.accuracy_pct);
  read(v, "max_iterations", s.solver.max_iterations);
  read(v, "isomorphism", s.solver.isomorphism);
  read(v, "memory_warning", s.solver.memory_warning);
  const json& f = section(j, "files");
  read(f, "library_root", s.files.library_root);
  read_enum(f, "default_save_mode", s.files.default_save_mode, kSaveModes);
  read(f, "autosave_documents", s.files.autosave_documents);
  read(f, "autosave_interval_s", s.files.autosave_interval_s);
  read(f, "autosave_solution", s.files.autosave_solution);
  read(f, "reopen_documents", s.files.reopen_documents);
  read(f, "show_game_chooser", s.files.show_game_chooser);
  const json& k = section(j, "shortcuts");
  read(k, "vertical_browsing_ctrl", s.shortcuts.vertical_browsing_ctrl);
  read(k, "number_keys_take_actions", s.shortcuts.number_keys_take_actions);

  // Range checks: a bad value falls back to its default.
  const Settings def;
  if (s.solver.threads < 0) s.solver.threads = 0;
  if (!(s.solver.accuracy_pct > 0)) s.solver.accuracy_pct = def.solver.accuracy_pct;
  if (!(s.solver.memory_warning > 0 && s.solver.memory_warning <= 1)) s.solver.memory_warning = def.solver.memory_warning;
  if (s.solver.backend.empty()) s.solver.backend = def.solver.backend;
  if (s.files.autosave_interval_s < 5) s.files.autosave_interval_s = def.files.autosave_interval_s;
  const bool full_ok = feature_available(Feature::kSaveFull) && s.files.default_save_mode == gs::api::SaveMode::kFull;
  if (s.files.default_save_mode != gs::api::SaveMode::kStandard && !full_ok)
    s.files.default_save_mode = gs::api::SaveMode::kStandard;
  return s;
}

ActionPalette Settings::action_palette() const {
  ActionPalette p;
  p.preset = appearance.palette;
  p.shading = appearance.shading;
  p.overrides = appearance.palette_overrides;
  p.heat = appearance.heat_palette;  // S2 (U4b): value heat maps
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

std::filesystem::path Settings::library_root_path() const {
  return files.library_root.empty() ? default_library_root() : std::filesystem::path(files.library_root);
}

Settings load_settings(const std::filesystem::path& file, std::string* error) {
  std::string err;
  const auto text = read_file(file, &err);
  if (!text) return {};
  return Settings::from_json(*text, error);
}

bool save_settings(const Settings& s, const std::filesystem::path& file, std::string* error) {
  return write_file_atomic(file, s.to_json(), error);
}

// ---------------------------------------------------------------------------------------------------------
// SettingsStore
// ---------------------------------------------------------------------------------------------------------

SettingsStore::SettingsStore(std::filesystem::path file) : file_(std::move(file)) {}

bool SettingsStore::load(std::string* error) {
  const Settings before = current_;
  std::error_code ec;
  raw_.clear();
  info_ = {};
  bool ok = true;
  if (!file_.empty() && std::filesystem::exists(file_, ec)) {
    std::string err;
    if (const auto text = read_file(file_, &err)) {
      raw_ = *text;
      current_ = Settings::from_json(*text, &err, &info_);
      if (!err.empty()) ok = false;
    } else {
      ok = false;
    }
    if (!ok) {
      error_ = err;
      if (error) *error = err;
    }
  } else {
    current_ = Settings{};
  }
  if (!(before == current_)) notify(before);
  return ok;
}

bool SettingsStore::save(std::string* error) {
  json out = json::parse(current_.to_json());
  if (info_.newer) {
    // A newer build wrote this file: keep its keys (and its schema version), override ours.
    json base = json::parse(raw_, nullptr, false);
    if (base.is_object()) {
      const json schema = base["schema"];
      merge_into(base, out);
      base["schema"] = schema;
      out = std::move(base);
    }
  }
  std::string err;
  if (!write_file_atomic(file_, out.dump(2) + "\n", &err)) {
    error_ = err;
    if (error) *error = err;
    return false;
  }
  raw_ = out.dump(2) + "\n";
  return true;
}

void SettingsStore::update(const Settings& s) {
  if (s == current_) return;
  const Settings before = current_;
  current_ = s;
  if (auto_save && !file_.empty()) save();
  notify(before);
}

int SettingsStore::subscribe(Listener l) {
  listeners_.emplace_back(next_token_, std::move(l));
  return next_token_++;
}

void SettingsStore::unsubscribe(int token) {
  std::erase_if(listeners_, [&](const auto& p) { return p.first == token; });
}

void SettingsStore::notify(const Settings& before) {
  const auto copy = listeners_;  // a listener may unsubscribe
  for (const auto& [t, l] : copy)
    if (l) l(before, current_);
}

}  // namespace gs::app
