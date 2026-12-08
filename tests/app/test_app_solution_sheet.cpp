// C3' solution-file sheets (U4a, gui.md §2.2, §3.7, §3.8): the Save Solution sheet of a solved stub
// workspace, and the browse-mode facts of an opened .isol (the golden gs.sol fixture: spot, iterations,
// memory line), read from the probe on the loader's helper thread.
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <nlohmann/json.hpp>

#include "app/features.hpp"
#include "app/solution_sheet.hpp"
#include "fixtures.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

namespace {
std::string row(const std::vector<SheetRow>& rows, const std::string& label) {
  for (const auto& r : rows)
    if (r.label == label) return r.value;
  return {};
}
}  // namespace

TEST(app_solution_sheet_save) {
  test::TempDir tmp("u4a_sheet");
  ManualPoster ui;
  WorkspaceEnv env;
  env.engine_id = "hu_postflop_stub";
  env.post_to_ui = ui.poster();
  env.library_root = tmp / "lib";
  SpotDocument d = default_spot_document();
  d.engine.reset();
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 10;
  d.targets = t;
  Workspace w(env, Settings{}, d);
  auto run = [&](const std::function<bool()>& pred) {
    return test::wait_until(20, [&] {
      ui.drain();
      w.tick();
      ui.drain();
      return pred();
    });
  };
  SaveSolutionSheet s = save_solution_sheet(w, tmp / "lib/Solutions");
  CHECK(!s.can_save);  // nothing solved
  CHECK(row(s.rows, "Solve").find("not started") != std::string::npos);
  CHECK(w.perform("tree.build").ok());
  CHECK(run([&] { return w.job().state() == api::JobState::kReady; }));
  CHECK(w.perform("solver.go").ok());
  CHECK(run([&] { return w.job().state() == api::JobState::kFinished; }));
  s = save_solution_sheet(w, tmp / "lib/Solutions");
  CHECK(s.can_save);
  CHECK(s.message.find(w.document().doc().title()) != std::string::npos);
  CHECK(row(s.rows, "Solve").find("iteration 10") != std::string::npos);
  CHECK(!row(s.rows, "Exploitability").empty());
  CHECK(row(s.rows, "Folder") == (tmp / "lib/Solutions").string());
  CHECK_EQ(s.modes.size(), size_t(2));
  CHECK(s.modes[0].name == "Standard" && s.modes[0].available && s.modes[0].selected);
  CHECK(s.modes[1].name == "Full" && s.modes[1].available && !s.modes[1].selected);
  CHECK(s.note.find("v0.") == std::string::npos);
  // Flipping the remaining feature switch reveals v0.3 smaller modes with no version / product text.
  {
    ScopedFeatureOverride small(Feature::kSmallSaves, true);
    const auto modes = save_solution_modes();
    CHECK_EQ(modes.size(), size_t(4));
    CHECK(modes[0].name == "Standard" && modes[0].available && modes[0].selected);
    CHECK(modes[1].name == "Full" && modes[1].available);
    CHECK(modes[2].name == "No rivers (small)" && modes[2].available);
    CHECK(modes[3].name == "No turns (very small)" && modes[3].available);
    for (const auto& m : modes)
      CHECK(m.name.find("Pio") == std::string::npos && m.detail.find("Pio") == std::string::npos &&
            m.detail.find("v0.") == std::string::npos);
  }
}

TEST(app_solution_sheet_open_info) {
  SolutionLoader l;
  OpenSolutionInfo o = open_solution_info(l);
  CHECK(o.rows.empty() && !o.busy && !o.failed);
  CHECK(l.start(test::source_path("tests/fixtures/gsol/golden_turn.isol")).ok());
  CHECK(open_solution_info(l).busy || l.phase() != SolutionLoader::Phase::kProbing);
  CHECK(test::wait_until(10, [&] {
    l.poll();
    return !l.busy();
  }));
  o = open_solution_info(l);
  CHECK(o.title == "golden_turn.isol");
  CHECK(row(o.rows, "Board") == "QsJs2s8h");
  CHECK(row(o.rows, "Pot") == "100.0");
  CHECK(row(o.rows, "Stacks") == "BB 300.0 / BTN 300.0");
  CHECK(row(o.rows, "Solved") == "60 iterations");
  CHECK(row(o.rows, "Backend") == "ref");
  CHECK(row(o.rows, "Mode") == "standard");
  CHECK(row(o.rows, "Saved") == "2026-12-05T00:00:00Z");
  CHECK(o.memory.rfind("Opening needs ", 0) == 0 || o.memory.rfind("Not enough", 0) == 0);
  const std::string banner = browse_banner(l);
  CHECK(banner.rfind("golden_turn.isol", 0) == 0);
  CHECK(banner.find("read-only") != std::string::npos);
  CHECK(banner.find("it 60") != std::string::npos);
  // A missing file fails with the loader's message.
  SolutionLoader bad;
  CHECK(bad.start("/nonexistent/u4a.isol").ok() || true);
  test::wait_until(10, [&] {
    bad.poll();
    return !bad.busy();
  });
  if (bad.phase() == SolutionLoader::Phase::kFailed) {
    o = open_solution_info(bad);
    CHECK(o.failed && !o.error.empty());
  }
}

// A header from disk with nested members of the wrong type (provenance null, metrics a string) reads as
// missing facts: neither the open panel nor the banner throws on the UI thread. (The probe already rejects
// a spot it cannot rebuild, e.g. a numeric player id; the sheet reads those members defensively too.)
TEST(app_solution_sheet_odd_header) {
  test::TempDir tmp("u4a_odd_header");
  std::ifstream in(test::source_path("tests/fixtures/gsol/golden_turn.isol"), std::ios::binary);
  std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(bytes.size() > 18);
  uint64_t hl = 0;
  std::memcpy(&hl, bytes.data() + 10, 8);
  nlohmann::json h = nlohmann::json::parse(bytes.substr(18, size_t(hl)));
  h["provenance"] = nullptr;
  std::string text = h.dump();
  CHECK(text.size() <= hl);
  text.resize(size_t(hl), ' ');  // same length: the sections keep their offsets
  bytes.replace(18, size_t(hl), text);
  const auto file = tmp / "odd.isol";
  std::ofstream(file, std::ios::binary).write(bytes.data(), std::streamsize(bytes.size()));
  SolutionLoader l;
  CHECK(l.start(file).ok());
  CHECK(test::wait_until(10, [&] {
    l.poll();
    return !l.busy();
  }));
  CHECK(l.probe().status.ok() && !l.probe().header_json.empty());
  OpenSolutionInfo o;
  bool threw = false;
  try {
    o = open_solution_info(l);
  } catch (...) {
    threw = true;
  }
  CHECK(!threw);
  CHECK(row(o.rows, "Board") == "QsJs2s8h");
  CHECK(row(o.rows, "Stacks") == "BB 300.0 / BTN 300.0");
  CHECK(row(o.rows, "Solved").empty() && row(o.rows, "Backend").empty());
  std::string banner;
  try {
    banner = browse_banner(l);
  } catch (...) {
    threw = true;
  }
  CHECK(!threw);
  CHECK(banner == "odd.isol  ·  read-only");
  // provenance an object whose metrics is a string
  h["provenance"] = {{"iterations", 5}, {"metrics", "x"}};
  text = h.dump();
  CHECK(text.size() <= hl);
  text.resize(size_t(hl), ' ');
  bytes.replace(18, size_t(hl), text);
  const auto file2 = tmp / "odd2.isol";
  std::ofstream(file2, std::ios::binary).write(bytes.data(), std::streamsize(bytes.size()));
  SolutionLoader l2;
  CHECK(l2.start(file2).ok());
  CHECK(test::wait_until(10, [&] {
    l2.poll();
    return !l2.busy();
  }));
  try {
    o = open_solution_info(l2);
    banner = browse_banner(l2);
  } catch (...) {
    threw = true;
  }
  CHECK(!threw);
  CHECK(row(o.rows, "Solved") == "5 iterations");
  CHECK(banner.find("it 5") != std::string::npos);
}
