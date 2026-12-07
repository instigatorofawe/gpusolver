// C3' settings: JSON round trip, lenient reading, atomic save, paths.
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "app/file_io.hpp"
#include "app/paths.hpp"
#include "app/settings.hpp"
#include "test_framework.hpp"

using namespace gs::app;

TEST(app_settings_round_trip) {
  Settings s;
  // UX-2a: Light theme; Classic actions and Standard heat until the layout packages switch the chrome.
  CHECK(s.appearance.theme == UiTheme::kLight);
  CHECK(s.appearance.palette == PalettePreset::kClassic);
  CHECK(s.appearance.heat_palette == HeatScale::Palette::kStandard);
  s.appearance.theme = UiTheme::kDark;
  s.appearance.palette = PalettePreset::kColourBlind;
  s.appearance.shading = SizeShading::kRelative;
  s.appearance.palette_overrides["bet:75%"] = *Rgb::from_hex("#112233");
  s.data.units = Units::kBigBlinds;
  s.solver.backend = "cpu";
  s.solver.perf = gs::api::Performance::kBackground;
  s.solver.threads = 6;
  s.files.library_root = "/tmp/lib";
  s.shortcuts.vertical_browsing_ctrl = true;
  std::string err;
  const Settings t = Settings::from_json(s.to_json(), &err);
  CHECK(err.empty());
  CHECK(t == s);
  // Unknown theme falls back to the Light default.
  const Settings bad_theme = Settings::from_json(R"({"appearance":{"theme":"neon","palette":"classic"}})");
  CHECK(bad_theme.appearance.theme == UiTheme::kLight);
  CHECK(bad_theme.appearance.palette == PalettePreset::kClassic);
  // Persisted names carry no product name: "light" / "dark", "warm", "red-green".
  Settings w;
  w.appearance.theme = UiTheme::kDark;
  w.appearance.palette = PalettePreset::kWarm;
  w.appearance.heat_palette = HeatScale::Palette::kRedGreen;
  const std::string wj = w.to_json();
  CHECK(wj.find("\"theme\": \"dark\"") != std::string::npos);
  CHECK(wj.find("\"palette\": \"warm\"") != std::string::npos);
  CHECK(wj.find("\"heat_palette\": \"red-green\"") != std::string::npos);
  CHECK(Settings::from_json(wj) == w);
  CHECK(Settings::from_json(R"({"appearance":{"theme":"light"}})").appearance.theme == UiTheme::kLight);
  // An S2 file (no theme key, heat palette written as "pio") still loads: the old name is an alias.
  const Settings s2 = Settings::from_json(
      R"({"schema":"isolver.settings/2","appearance":{"palette":"colour_blind","heat_palette":"pio"}})");
  CHECK(s2.appearance.theme == UiTheme::kLight);
  CHECK(s2.appearance.palette == PalettePreset::kColourBlind);
  CHECK(s2.appearance.heat_palette == HeatScale::Palette::kRedGreen);
  CHECK(s2.to_json().find("\"heat_palette\": \"red-green\"") != std::string::npos);
}

TEST(app_settings_lenient) {
  std::string err;
  CHECK(Settings::from_json("{not json", &err) == Settings{});
  CHECK(!err.empty());
  const Settings t = Settings::from_json(
      R"({"solver":{"threads":"eight","accuracy_pct":-1,"backend":"cpu","future":1},"data":{"units":"parsecs"},"zzz":{}})");
  CHECK_EQ(t.solver.threads, 0);
  CHECK_NEAR(t.solver.accuracy_pct, 0.3, 1e-12);
  CHECK(t.solver.backend == "cpu");
  CHECK(t.data.units == Units::kChips);
}

TEST(app_settings_engine_options) {
  Settings s;
  s.solver.backend = "cpu";
  s.solver.isomorphism = false;
  const auto o = s.engine_options();
  CHECK(o.engine_json == R"({"backend":"cpu","isomorphism":false})");
  CHECK_NEAR(s.targets().target_metric, 0.3, 1e-12);
}

TEST(app_settings_save_load) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("gs_app_settings_" + std::to_string(::time(nullptr)));
  const fs::path file = dir / "sub" / "settings.json";
  Settings s;
  s.solver.max_iterations = 77;
  std::string err;
  CHECK(save_settings(s, file, &err));
  CHECK(load_settings(file, &err) == s);
  CHECK(load_settings(dir / "missing.json") == Settings{});
  fs::remove_all(dir);
}

TEST(app_paths) {
  CHECK(settings_file().filename() == "settings.json");
  CHECK(library_folder("/x", LibraryFolder::kSolutions) == std::filesystem::path("/x/Solutions"));
  CHECK(default_library_root().filename() == "iSolver");
}

TEST(app_settings_schema_versions) {
  CHECK_EQ(settings_schema_version(""), 1);
  CHECK_EQ(settings_schema_version("isolver.settings/1"), 1);
  CHECK_EQ(settings_schema_version("isolver.settings/2"), 2);
  CHECK_EQ(settings_schema_version("isolver.settings/x"), 0);
  CHECK_EQ(settings_schema_version("other/1"), 0);
  // v1 -> v2: memory_warning given as a percentage becomes a fraction; new keys take their defaults.
  const std::string v1 = R"({"schema":"isolver.settings/1","solver":{"memory_warning":80,"max_iterations":5}})";
  CHECK(migrate_settings_json(v1).find("isolver.settings/2") != std::string::npos);
  Settings::LoadInfo info;
  std::string err;
  const Settings s = Settings::from_json(v1, &err, &info);
  CHECK(err.empty());
  CHECK_EQ(info.version, 1);
  CHECK(info.migrated && !info.newer);
  CHECK_NEAR(s.solver.memory_warning, 0.80, 1e-12);
  CHECK_EQ(s.solver.max_iterations, uint32_t(5));
  CHECK(s.files.autosave_documents);
  CHECK(!s.files.autosave_solution);  // D25: off
  // A newer file loads what this build knows.
  const Settings n = Settings::from_json(R"({"schema":"isolver.settings/9","data":{"units":"bb"},"future":{"x":1}})",
                                         &err, &info);
  CHECK(info.newer);
  CHECK(n.data.units == Units::kBigBlinds);
  // Out-of-range values fall back to their defaults.
  const Settings bad = Settings::from_json(
      R"({"schema":"isolver.settings/2","solver":{"threads":-3,"accuracy_pct":-1,"memory_warning":7},"files":{"autosave_interval_s":1,"default_save_mode":"full"},"appearance":{"four_colour_deck":"yes"}})");
  CHECK_EQ(bad.solver.threads, 0);
  CHECK_NEAR(bad.solver.accuracy_pct, 0.3, 1e-12);
  CHECK_NEAR(bad.solver.memory_warning, 0.7, 1e-12);
  CHECK_EQ(bad.files.autosave_interval_s, 30);
  CHECK(bad.files.default_save_mode == gs::api::SaveMode::kStandard);  // v0.1: Standard only
  CHECK(!bad.appearance.four_colour_deck);
  // v2 keys round-trip.
  Settings v2;
  v2.appearance.four_colour_deck = true;
  v2.appearance.heat_palette = HeatScale::Palette::kRedGreen;
  v2.files.autosave_solution = true;
  v2.files.autosave_interval_s = 120;
  CHECK(Settings::from_json(v2.to_json()) == v2);
}

TEST(app_settings_store_listeners_and_newer_files) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("gs_app_store_" + std::to_string(::time(nullptr)));
  const fs::path file = dir / "settings.json";
  {
    SettingsStore store(file);
    CHECK(store.load());  // missing: defaults
    CHECK(store.current() == Settings{});
    int calls = 0;
    Units seen = Units::kChips;
    const int token = store.subscribe([&](const Settings& before, const Settings& now) {
      ++calls;
      CHECK(!(before == now));
      seen = now.data.units;
    });
    Settings s = store.current();
    store.update(s);  // no change: no notification (U1-8)
    CHECK_EQ(calls, 0);
    s.data.units = Units::kPotPercent;
    store.update(s);
    CHECK_EQ(calls, 1);
    CHECK(seen == Units::kPotPercent);
    CHECK(fs::exists(file));  // auto_save
    store.unsubscribe(token);
    s.data.units = Units::kBigBlinds;
    store.update(s);
    CHECK_EQ(calls, 1);
  }
  // A newer build's file keeps its unknown keys and version when this build saves it.
  CHECK(write_file_atomic(file, R"({"schema":"isolver.settings/7","future":{"k":42},"data":{"units":"pct"}})"));
  SettingsStore store(file);
  CHECK(store.load());
  CHECK(store.load_info().newer);
  CHECK(store.current().data.units == Units::kPotPercent);
  Settings s = store.current();
  s.solver.max_iterations = 33;
  store.update(s);
  std::string text;
  {
    std::ifstream in(file);
    std::ostringstream ss;
    ss << in.rdbuf();
    text = ss.str();
  }
  CHECK(text.find("\"future\"") != std::string::npos);
  CHECK(text.find("isolver.settings/7") != std::string::npos);
  CHECK(text.find("33") != std::string::npos);
  fs::remove_all(dir);
}
