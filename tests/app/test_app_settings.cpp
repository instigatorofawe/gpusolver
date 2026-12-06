// C3' settings: JSON round trip, lenient reading, atomic save, paths.
#include <ctime>
#include <filesystem>

#include "app/paths.hpp"
#include "app/settings.hpp"
#include "test_framework.hpp"

using namespace gs::app;

TEST(app_settings_round_trip) {
  Settings s;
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
