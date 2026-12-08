// C3' settings: JSON round trip, lenient reading, atomic save, paths.
#include <filesystem>
#include <fstream>
#include <sstream>

#include "app/file_io.hpp"
#include "app/paths.hpp"
#include "app/settings.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;

TEST(app_settings_round_trip) {
  Settings s;
  // No theme picked: the default, Light since the L2 + L4 integration (Dark while the screens were being
  // migrated), not stored. Warm actions, Red–green heat and the four-colour deck since L2 (settings schema 4).
  CHECK(!s.appearance.theme.has_value());
  CHECK(s.appearance.ui_theme() == kDefaultUiTheme);
  CHECK(kDefaultUiTheme == UiTheme::kLight);
  CHECK(s.to_json().find("\"theme\"") == std::string::npos);
  CHECK(s.appearance.palette == PalettePreset::kWarm);
  CHECK(s.appearance.heat_palette == HeatScale::Palette::kRedGreen);
  CHECK(s.appearance.four_colour_deck);
  s.appearance.theme = UiTheme::kLight;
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
  CHECK(t.appearance.ui_theme() == UiTheme::kLight);
  // An unknown theme counts as not picked.
  const Settings bad_theme = Settings::from_json(R"({"appearance":{"theme":"neon","palette":"colour_blind"}})");
  CHECK(!bad_theme.appearance.theme.has_value());
  CHECK(bad_theme.appearance.palette == PalettePreset::kColourBlind);
  // Persisted names carry no product name: "light" / "dark", "warm", "red-green". A picked theme is stored
  // even when it equals the default, so a later change of the default leaves that user's choice alone.
  Settings w;
  w.appearance.theme = UiTheme::kDark;
  w.appearance.palette = PalettePreset::kWarm;
  w.appearance.heat_palette = HeatScale::Palette::kRedGreen;
  const std::string wj = w.to_json();
  CHECK(wj.find("\"theme\": \"dark\"") != std::string::npos);
  CHECK(wj.find("\"palette\": \"warm\"") != std::string::npos);
  CHECK(wj.find("\"heat_palette\": \"red-green\"") != std::string::npos);
  CHECK(Settings::from_json(wj) == w);
  CHECK(Settings::from_json(R"({"schema":"isolver.settings/3","appearance":{"theme":"light"}})").appearance.theme ==
        UiTheme::kLight);
  // An S2 file (heat palette written as "pio") still loads: the old name is an alias.
  const Settings s2 = Settings::from_json(
      R"({"schema":"isolver.settings/2","appearance":{"palette":"colour_blind","heat_palette":"pio"}})");
  CHECK(!s2.appearance.theme.has_value());
  CHECK(s2.appearance.palette == PalettePreset::kColourBlind);
  CHECK(s2.appearance.heat_palette == HeatScale::Palette::kRedGreen);
  CHECK(s2.to_json().find("\"heat_palette\": \"red-green\"") != std::string::npos);
  // v2 builds wrote the theme on every save without a way to pick it: a v2 value is not a choice (v2 -> v3).
  for (const char* v2 : {R"({"schema":"isolver.settings/2","appearance":{"theme":"light","palette":"warm"}})",
                         R"({"schema":"isolver.settings/2","appearance":{"theme":"dark"}})"}) {
    const Settings m = Settings::from_json(v2);
    CHECK(!m.appearance.theme.has_value());
    CHECK(m.appearance.ui_theme() == kDefaultUiTheme);
  }
  CHECK(Settings::from_json(R"({"schema":"isolver.settings/2","appearance":{"palette":"warm"}})").appearance.palette ==
        PalettePreset::kWarm);
  // v3 -> v4 (L2): v3 builds stored the old data-colour defaults on every save, so a stored Classic / Standard /
  // two-colour deck takes the new default; every other value was a choice and stays.
  const Settings old = Settings::from_json(
      R"({"schema":"isolver.settings/3","appearance":{"palette":"classic","heat_palette":"standard","four_colour_deck":false}})");
  CHECK(old.appearance.palette == PalettePreset::kWarm);
  CHECK(old.appearance.heat_palette == HeatScale::Palette::kRedGreen);
  CHECK(old.appearance.four_colour_deck);
  const Settings chosen = Settings::from_json(
      R"({"schema":"isolver.settings/3","appearance":{"palette":"colour_blind","heat_palette":"red-green","four_colour_deck":true}})");
  CHECK(chosen.appearance.palette == PalettePreset::kColourBlind);
  CHECK(chosen.appearance.heat_palette == HeatScale::Palette::kRedGreen);
  CHECK(chosen.appearance.four_colour_deck);
  // A v4 file is read as written: Classic, Standard and the two-colour deck stay selectable.
  Settings classic;
  classic.appearance.palette = PalettePreset::kClassic;
  classic.appearance.heat_palette = HeatScale::Palette::kStandard;
  classic.appearance.four_colour_deck = false;
  CHECK(Settings::from_json(classic.to_json()) == classic);
  CHECK(migrate_settings_json(R"({"schema":"isolver.settings/3","appearance":{"palette":"classic"}})")
            .find("isolver.settings/5") != std::string::npos);
}

// The default theme's flip to Light (L2 + L4 integration): files of every schema keep an explicit choice and
// give everyone else the new default. v3 and v4 store the theme only once picked, so a stored value is a
// choice (also "dark", the old default); v2 wrote it on every save, so a v2 value is not (2 -> 3 drops it).
TEST(app_settings_theme_default_flip_keeps_a_choice) {
  for (const char* picked_dark : {R"({"schema":"isolver.settings/3","appearance":{"theme":"dark"}})",
                                  R"({"schema":"isolver.settings/4","appearance":{"theme":"dark"}})"}) {
    const Settings m = Settings::from_json(picked_dark);
    CHECK(m.appearance.theme == UiTheme::kDark && m.appearance.ui_theme() == UiTheme::kDark);
    CHECK(m.to_json().find("\"theme\": \"dark\"") != std::string::npos);  // saved back as a choice
  }
  CHECK(Settings::from_json(R"({"schema":"isolver.settings/4","appearance":{"theme":"light"}})").appearance.theme ==
        UiTheme::kLight);
  for (const char* unpicked : {R"({"schema":"isolver.settings/4","appearance":{"palette":"warm"}})",
                               R"({"schema":"isolver.settings/3","appearance":{}})",
                               R"({"schema":"isolver.settings/2","appearance":{"theme":"dark"}})", "{}"}) {
    const Settings m = Settings::from_json(unpicked);
    CHECK(!m.appearance.theme.has_value());
    CHECK(m.appearance.ui_theme() == UiTheme::kLight);
    CHECK(m.to_json().find("\"theme\"") == std::string::npos);  // still not stored: it follows the default
  }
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
  const gs::app::test::TempDir tmp("settings");
  const fs::path file = tmp / "sub" / "settings.json";
  Settings s;
  s.solver.max_iterations = 77;
  std::string err;
  CHECK(save_settings(s, file, &err));
  CHECK(load_settings(file, &err) == s);
  CHECK(load_settings(tmp / "missing.json") == Settings{});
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
  // v1 -> v5: memory_warning given as a percentage becomes a fraction; new keys take their defaults.
  const std::string v1 = R"({"schema":"isolver.settings/1","solver":{"memory_warning":80,"max_iterations":5}})";
  CHECK(migrate_settings_json(v1).find("isolver.settings/5") != std::string::npos);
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
  // Out-of-range values fall back to their defaults; SaveMode::kFull is supported since U5 (unbuilt smaller modes clamp).
  const Settings bad = Settings::from_json(
      R"({"schema":"isolver.settings/2","solver":{"threads":-3,"accuracy_pct":-1,"memory_warning":7},"files":{"autosave_interval_s":1,"default_save_mode":"no_rivers"},"appearance":{"four_colour_deck":"yes"}})");
  CHECK_EQ(bad.solver.threads, 0);
  CHECK_NEAR(bad.solver.accuracy_pct, 0.3, 1e-12);
  CHECK_NEAR(bad.solver.memory_warning, 0.7, 1e-12);
  CHECK_EQ(bad.files.autosave_interval_s, 30);
  CHECK(bad.files.default_save_mode == gs::api::SaveMode::kStandard);  // unbuilt mode clamps to Standard
  CHECK(bad.appearance.four_colour_deck);  // not a bool: the default (four colours since L2)
  // v2 keys round-trip (including U5 default_save_mode = full).
  Settings v2;
  v2.appearance.four_colour_deck = false;
  v2.appearance.heat_palette = HeatScale::Palette::kRedGreen;
  v2.files.autosave_solution = true;
  v2.files.autosave_interval_s = 120;
  v2.files.default_save_mode = gs::api::SaveMode::kFull;
  CHECK(Settings::from_json(v2.to_json()) == v2);
}

TEST(app_settings_store_listeners_and_newer_files) {
  namespace fs = std::filesystem;
  const gs::app::test::TempDir tmp("store");
  const fs::path file = tmp / "settings.json";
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
}

// U7 (schema 5): the Range Explorer and graph settings round-trip; a v4 file takes their defaults; malformed
// edges keep the defaults.
TEST(app_settings_v5_explorer) {
  Settings s;
  s.data.explorer.show_ev = false;
  s.data.explorer.eq_edges = {33, 66};
  s.data.explorer.custom = {{"TRASH", "(nothing) && (no_draw)"}};
  s.data.explorer.full_bars = true;
  s.data.explorer.percent = true;
  s.data.graph.hidden_seats = {0};
  s.data.graph.ev = true;
  CHECK(Settings::from_json(s.to_json()) == s);
  const std::string v4 = R"({"schema":"isolver.settings/4","data":{"units":"chips"}})";
  const auto m = Settings::from_json(migrate_settings_json(v4));
  CHECK(m.data.explorer == ExplorerSettings{});
  CHECK(m.data.graph == GraphSettings{});
  const auto bad = Settings::from_json(
      R"({"schema":"isolver.settings/5","data":{"explorer":{"eq_edges":[10,"x"],"ev_edges":[50,10]}}})");
  CHECK(bad.data.explorer.eq_edges == std::vector<double>({25, 50, 75}));
  CHECK(bad.data.explorer.ev_edges == std::vector<double>({10, 50}));
}
