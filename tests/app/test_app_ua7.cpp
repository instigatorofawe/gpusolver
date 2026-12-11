// UA7 (docs/design/ua7.md §6): the app core of the card-abstraction library and in-app builds.
//  * build_progress: the overall fraction from the model's phase weights, the ETA (model, then the measured pace).
//  * AbstractionBuilds: one task at a time, progress that never goes back, cancel, ended tasks by id, imports.
//  * AbstractionLibrary: the presets, the cache's files, records (names, settings), rename, delete, forget, damaged
//    files, an unreadable abstractions.json kept aside.
//  * AbstractionSheetModel: the fields, the spec, the estimates, start from a preset, build, the strip, delete.
//  * PreflopTabModel: the library's entries in the picker, Custom..., the Build state, the pending build.
//  * AppModel: abstractions.json, poll_abstractions records what ended.
//  * E6 (opt-in, GPUSOLVER_ABS_FULL_TESTS=1): a real bring-up build through AbstractionBuilds, the UI thread's poll
//    work (snapshot, strip, rows, library refresh, the estimates with the store row) < 50 ms, the phases in order.
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "app/abstraction_builds.hpp"
#include "app/abstraction_library.hpp"
#include "app/abstraction_sheet.hpp"
#include "app/app_model.hpp"
#include "app/file_io.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/settings.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/abstractions.hpp"
#include "gpusolver/api/engine.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

class ScopedAbsDir {
 public:
  explicit ScopedAbsDir(const fs::path& dir) {
    if (const char* v = std::getenv("GPUSOLVER_ABS_DIR")) old_ = v;
    ::setenv("GPUSOLVER_ABS_DIR", dir.c_str(), 1);
  }
  ~ScopedAbsDir() {
    if (old_)
      ::setenv("GPUSOLVER_ABS_DIR", old_->c_str(), 1);
    else
      ::unsetenv("GPUSOLVER_ABS_DIR");
  }

 private:
  std::optional<std::string> old_;
};

struct Harness {
  ManualPoster ui;
  WorkspaceEnv env(const fs::path& root) {
    WorkspaceEnv e;
    e.engine_id = "hu_postflop_stub";
    e.force_engine_id = true;
    e.post_to_ui = ui.poster();
    e.library_root = root;
    return e;
  }
};

size_t preset_index(const std::string& id) {
  const auto p = api::abstraction_presets();
  for (size_t i = 0; i < p.size(); ++i)
    if (p[i].id == id) return i;
  return 0;
}

api::AbstractionBuildSpec spec_of(uint32_t f, uint32_t t, uint32_t r, uint64_t seed = 7) {
  api::AbstractionBuildSpec s;
  s.buckets = {f, t, r};
  s.lloyd_updates = 20;
  s.seed = seed;
  s.threads = 2;
  return s;
}

// A test-tables build into the cache of the moment (seconds; no clustering).
api::AbstractionFileInfo test_build(const api::AbstractionBuildSpec& s0) {
  api::AbstractionBuildSpec s = s0;
  s.test_tables = true;
  api::AbstractionBuildControl c;
  api::AbstractionFileInfo info;
  const api::Status st = api::build_abstraction(s, c, info);
  CHECK(st.ok());
  return info;
}

bool wait_until(const std::function<bool()>& f, double seconds = 20) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
  while (!f()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return true;
}

}  // namespace

TEST(app_ua7_build_progress) {
  const std::vector<double> w = {10, 30, 60};
  BuildProgress p = build_progress(w, -1, 0, 0);
  CHECK(p.fraction == 0 && p.eta_s == 100);
  p = build_progress(w, 1, 0.5, 5);
  CHECK(std::abs(p.fraction - 0.25) < 1e-12 && std::abs(p.eta_s - 75) < 1e-9);  // the model's, early on
  // After 10 s and 2%: the model's remainder at the measured pace (25 model-s took 50 s: twice as slow).
  p = build_progress(w, 1, 0.5, 50);
  CHECK(std::abs(p.eta_s - 150) < 1e-9);
  p = build_progress(w, 2, 1.0, 80);
  CHECK(p.fraction == 1 && p.eta_s == 0);
  p = build_progress(w, 2, 7.0, 80);  // a fraction out of range is clamped
  CHECK(p.fraction == 1);
  CHECK(build_progress({}, 0, 0, 0).fraction == 0);
}

TEST(app_ua7_builds_one_at_a_time_and_cancel) {
  AbstractionBuilds b;
  std::atomic<bool> release{false};
  std::atomic<int> runs{0};
  b.set_runner([&](const api::AbstractionBuildSpec& s, api::AbstractionBuildControl& c, api::AbstractionFileInfo& o) {
    ++runs;
    const int n = int(api::abstraction_build_phases().size());
    for (int ph = 0; ph < n; ++ph) {
      c.phase = ph;
      for (int k = 0; k <= 4; ++k) {
        c.fraction = k / 4.0;
        if (c.cancel) return api::Status{api::Code::kCancelled, "cancelled", ""};
        if (ph == 3 && k == 2)
          while (!release && !c.cancel) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    o.fingerprint = "sha256:" + std::string(64, 'a');
    o.buckets = s.buckets;
    return api::Status();
  });
  CHECK(!b.busy() && b.snapshot().id == 0 && b.snapshot().state == AbstractionTaskState::kNone);
  // A refused spec.
  std::string err;
  api::AbstractionBuildSpec bad = spec_of(1, 100, 100);
  CHECK(b.start(bad, "x", &err) == 0 && err.find("buckets") != std::string::npos);
  const uint64_t rev0 = b.revision();
  const uint64_t id = b.start(spec_of(100, 100, 100), "First", &err);
  CHECK(id != 0 && b.busy() && b.revision() > rev0);
  // One at a time: a second build and an import are refused while it runs.
  err.clear();
  CHECK(b.start(spec_of(200, 200, 200), "Second", &err) == 0 && !err.empty());
  err.clear();
  CHECK(b.import_file("/nowhere.gsabs", "", &err) == 0 && !err.empty());
  CHECK(wait_until([&] { return b.snapshot().phase == 3; }));
  AbstractionTaskSnapshot s = b.snapshot();
  CHECK(s.running() && s.name == "First" && s.phase_name == api::abstraction_build_phases()[3]);
  CHECK(s.fraction > 0 && s.fraction < 1 && s.eta_s >= 0 && s.estimate_s > 0);
  CHECK(!b.finished(id));
  release = true;
  b.wait();
  s = b.snapshot();
  CHECK(s.state == AbstractionTaskState::kDone && s.fraction == 1 && s.result.fingerprint.size() == 71);
  CHECK(b.finished(id) && b.finished(id)->state == AbstractionTaskState::kDone);
  CHECK(b.finished_since(0).size() == 1 && b.finished_since(id).empty());
  CHECK(!b.cancel());  // nothing runs

  // Cancel: kCancelling at once, kCancelled when the runner returns; the fraction never went back.
  release = false;
  const uint64_t id2 = b.start(spec_of(100, 100, 100), "Second");
  CHECK(id2 > id);
  double last = 0;
  bool monotone = true;
  CHECK(wait_until([&] {
    const auto x = b.snapshot();
    monotone = monotone && x.fraction >= last;
    last = x.fraction;
    return x.phase == 3;
  }));
  CHECK(monotone);
  CHECK(b.cancel() && b.snapshot().state == AbstractionTaskState::kCancelling);
  b.wait();
  CHECK(b.snapshot().state == AbstractionTaskState::kCancelled && b.finished(id2));
  CHECK(runs == 2);

  // The GUI gate's switch: every build uses test tables.
  b.set_test_tables(true);
  bool saw_test = false;
  b.set_runner([&](const api::AbstractionBuildSpec& s, api::AbstractionBuildControl&, api::AbstractionFileInfo&) {
    saw_test = s.test_tables;
    return api::Status{api::Code::kInternal, "boom", ""};
  });
  CHECK(b.start(spec_of(100, 100, 100), "T") != 0);
  b.wait();
  CHECK(saw_test && b.snapshot().state == AbstractionTaskState::kFailed && b.snapshot().status.message == "boom");

  // Imports through the injected importer (a failure is kFailed).
  b.set_importer([](const std::string& p, const std::string&, api::AbstractionFileInfo& o) {
    if (p == "bad") return api::Status{api::Code::kFormat, "not a gs.abs/1 file", ""};
    o.fingerprint = "sha256:" + std::string(64, 'b');
    return api::Status();
  });
  const uint64_t i1 = b.import_file("good", "");
  b.wait();
  CHECK(b.finished(i1)->state == AbstractionTaskState::kDone && b.snapshot().kind == AbstractionTaskKind::kImport);
  CHECK(!b.cancel());  // imports are not cancelled
  const uint64_t i2 = b.import_file("bad", "");
  b.wait();
  CHECK(b.finished(i2)->state == AbstractionTaskState::kFailed);
}

// The overall fraction shown never goes back even when the reported progress does (a late fraction from a pool
// thread after the next phase began, or phases out of order): snapshot() clamps it. `phase` is reported as is, so a
// test of the pipeline's order reads that (app_ua7_real_build_e6, the gate's ua7-build).
TEST(app_ua7_progress_clamp) {
  AbstractionBuilds b;
  std::atomic<int> step{0};
  b.set_runner([&](const api::AbstractionBuildSpec&, api::AbstractionBuildControl& c, api::AbstractionFileInfo&) {
    c.phase = 5;
    c.fraction = 0.5;
    step = 1;
    while (step.load() != 2) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    c.phase = 3;  // back
    c.fraction = 0.1;
    step = 3;
    while (step.load() != 4) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return api::Status{api::Code::kCancelled, "cancelled", ""};
  });
  CHECK(b.start(spec_of(100, 100, 100), "x") != 0);
  CHECK(wait_until([&] { return step.load() == 1; }));
  const AbstractionTaskSnapshot a = b.snapshot();
  step = 2;
  CHECK(wait_until([&] { return step.load() == 3; }));
  const AbstractionTaskSnapshot c = b.snapshot();
  step = 4;
  b.wait();
  CHECK(a.phase == 5 && c.phase == 3 && a.fraction > 0 && c.fraction == a.fraction);
}

TEST(app_ua7_builds_destructor_cancels) {
  // A build still running when the app quits: the destructor cancels and joins (no thread left behind).
  std::atomic<bool> cancelled{false};
  {
    AbstractionBuilds b;
    b.set_runner([&](const api::AbstractionBuildSpec&, api::AbstractionBuildControl& c, api::AbstractionFileInfo&) {
      while (!c.cancel) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      cancelled = true;
      return api::Status{api::Code::kCancelled, "cancelled", ""};
    });
    CHECK(b.start(spec_of(100, 100, 100), "x") != 0);
  }
  CHECK(cancelled);
}

TEST(app_ua7_library) {
  test::TempDir tmp("ua7lib");
  const fs::path cache = tmp / "abs";
  fs::create_directories(cache);
  ScopedAbsDir env(cache);
  const fs::path file = tmp / "cfg" / "abstractions.json";
  AbstractionLibrary lib(file);
  std::string err;
  CHECK(lib.load(&err) && err.empty());
  lib.refresh();
  // The presets, none built.
  const auto presets = api::abstraction_presets();
  CHECK(lib.entries().size() == presets.size());
  for (size_t i = 0; i < presets.size(); ++i) {
    const AbstractionEntry& e = lib.entries()[i];
    CHECK(e.preset == int(i) && e.state == AbstractionEntryState::kNotBuilt && e.spec && e.usable());
    CHECK(e.name == abstraction_preset_title(presets[i]));
  }
  // A preset's marker: Building.
  std::ofstream(cache / "b500.gsabs-building") << "x";
  lib.refresh();
  CHECK(lib.entries()[preset_index("b500")].state == AbstractionEntryState::kBuilding);
  fs::remove(cache / "b500.gsabs-building");

  // A file in the cache: listed with a default name and the settings from its header.
  const api::AbstractionFileInfo a = test_build(spec_of(100, 100, 300));
  const uint64_t rev = lib.revision();
  lib.refresh();
  CHECK(lib.revision() > rev);
  const AbstractionEntry* e = lib.find(a.fingerprint);
  CHECK(e && e->state == AbstractionEntryState::kBuilt && e->name == "Custom 100 / 100 / 300" && !e->recorded);
  CHECK(e->spec && e->spec->buckets == (std::array<uint32_t, 3>{100, 100, 300}) && e->spec->seed == 7);
  CHECK(e->file && !e->file->full_size && e->buckets() == (std::array<uint32_t, 3>{100, 100, 300}));
  CHECK(lib.find(a.fingerprint.substr(7)) == e);  // bare hex too
  CHECK(lib.find_spec(spec_of(100, 100, 300)) == e && !lib.find_spec(spec_of(100, 100, 301)));
  lib.refresh();  // nothing changed: the revision stays
  const uint64_t rev2 = lib.revision();
  lib.refresh();
  CHECK(lib.revision() == rev2);

  // Rename: unique ignoring case; saved.
  CHECK(lib.rename(a.fingerprint, "  ") == "A name is needed.");
  CHECK(lib.rename(a.fingerprint, "default: 1,000 buckets a street").find("Another abstraction") != std::string::npos);
  CHECK(lib.rename(a.fingerprint, "Small river").empty() && lib.find(a.fingerprint)->name == "Small river");
  CHECK(fs::exists(file));
  // Record a build (a name taken gets "(2)"): settings without dir / threads / test tables.
  const api::AbstractionFileInfo b = test_build(spec_of(200, 200, 200));
  api::AbstractionBuildSpec sb = spec_of(200, 200, 200);
  sb.dir = cache.string();
  lib.record(b, sb, "small RIVER", 12.5);
  const AbstractionEntry* eb = lib.find(b.fingerprint);
  CHECK(eb && eb->name == "small RIVER (2)" && eb->recorded && eb->build_seconds == 12.5 && !eb->built.empty());
  CHECK(eb->spec && eb->spec->dir.empty() && eb->spec->threads == 0 && !eb->spec->test_tables);
  // Sorted: presets first, then the others by name.
  CHECK(lib.index_of(a.fingerprint) == int(presets.size()) && lib.index_of(b.fingerprint) == int(presets.size()) + 1);

  // Reload from the file: the names and settings come back.
  {
    AbstractionLibrary again(file);
    CHECK(again.load(&err) && err.empty());
    again.refresh();
    CHECK(again.find(a.fingerprint)->name == "Small river" && again.find(b.fingerprint)->name == "small RIVER (2)");
    CHECK(again.find(b.fingerprint)->build_seconds == 12.5);
  }

  // Delete the file: the record stays Not built with its settings; forget removes it; a preset cannot be forgotten.
  fs::remove(eb->file->path);
  lib.refresh();
  eb = lib.find(b.fingerprint);
  CHECK(eb && eb->state == AbstractionEntryState::kNotBuilt && eb->spec && eb->name == "small RIVER (2)");
  CHECK(lib.forget(presets[0].fingerprint) == "Presets stay in the library.");
  CHECK(lib.forget(a.fingerprint) == "Delete its file first.");
  CHECK(lib.forget(b.fingerprint).empty() && !lib.find(b.fingerprint));

  // A damaged file is listed (its error) and not usable.
  std::ofstream(cache / "junk.gsabs") << "not an abstraction";
  lib.refresh();
  bool damaged = false;
  for (const AbstractionEntry& x : lib.entries())
    if (x.state == AbstractionEntryState::kDamaged) damaged = !x.usable() && x.file && !x.file->error.empty();
  CHECK(damaged);

  // An unreadable abstractions.json: refused, the cache still listed, kept aside by the next save.
  fs::remove(cache / "junk.gsabs");
  std::ofstream(file, std::ios::trunc) << "{ broken";
  AbstractionLibrary bad(file);
  CHECK(!bad.load(&err) && !err.empty());
  bad.refresh();
  CHECK(bad.find(a.fingerprint) && bad.find(a.fingerprint)->name == "Custom 100 / 100 / 300");
  CHECK(bad.rename(a.fingerprint, "Again").empty());
  CHECK(fs::exists(tmp / "cfg" / "abstractions.unreadable.json"));
  // with_abstraction: the fingerprint, its file name, the buckets.
  const json o = json::parse(with_abstraction(R"({"threads":3})", a.fingerprint, {100, 100, 300}));
  CHECK(o["threads"] == 3 && o["abstraction"]["fingerprint"] == a.fingerprint);
  CHECK(o["abstraction"]["file_hint"] == a.fingerprint.substr(7) + ".gsabs" && o["buckets"]["river"] == 300);
  CHECK(with_abstraction("{}", "sha256:zz", {1, 1, 1}) == "{}");
  CHECK(abstraction_buckets_text({1000, 1000, 1000}) == "1,000 a street");
  CHECK(default_abstraction_name({1000, 1000, 3000}) == "Custom 1,000 / 1,000 / 3,000");
}

TEST(app_ua7_sheet) {
  test::TempDir tmp("ua7sheet");
  const fs::path cache = tmp / "abs";
  fs::create_directories(cache);
  ScopedAbsDir env(cache);
  AbstractionLibrary lib(tmp / "abstractions.json");
  lib.load();
  AbstractionBuilds builds;
  builds.set_test_tables(true);
  AbstractionSheetModel m(lib, builds);
  using M = AbstractionSheetModel;
  m.open(M::Page::kNew, true);
  CHECK(m.is_open() && m.page() == M::Page::kNew && m.offer_use());
  // Opens on Default's settings: the start choice is Default, the name's placeholder its title.
  CHECK(m.texts()[M::kFlop] == "1,000" && m.texts()[M::kUpdates] == "100" && m.texts()[M::kSeed] == "20261207");
  CHECK(m.start_items().size() == api::abstraction_presets().size() + 1 && m.start_items().back() == "Custom");
  CHECK(m.start_choice() == int(preset_index("default")));
  CHECK(m.placeholder(M::kName).starts_with("Default"));
  CHECK(m.spec_note().find("preset default") != std::string::npos);
  // Estimates: time, memory, file.
  auto rows = m.estimate_rows();
  CHECK(rows.size() >= 3 && rows[0].label == "Build time" && rows[1].label == "Peak memory" && rows[2].label == "File");
  CHECK(rows[0].value.starts_with("about "));
  // Field checks: ranges and the message; the spec is refused while one is wrong.
  m.edit_field(M::kRiver, "1");
  CHECK(m.field_messages()[M::kRiver] == "A whole number from 2 to 65,535." && !m.spec() && !m.can_build());
  CHECK(m.estimate_rows()[0].warn);
  m.edit_field(M::kRiver, "65,536");
  CHECK(!m.field_messages()[M::kRiver].empty());
  m.edit_field(M::kRiver, "3,000");
  m.edit_field(M::kUpdates, "1001");
  CHECK(m.field_messages()[M::kUpdates] == "A whole number from 1 to 1,000.");
  m.edit_field(M::kUpdates, "25");
  m.edit_field(M::kSeed, "-3");
  CHECK(!m.field_messages()[M::kSeed].empty());
  m.edit_field(M::kSeed, "11");
  m.edit_field(M::kThreads, "0");
  CHECK(!m.field_messages()[M::kThreads].empty());
  m.edit_field(M::kThreads, "");
  CHECK(m.field_messages()[M::kThreads].empty());
  auto s = m.spec();
  CHECK(s && s->buckets == (std::array<uint32_t, 3>{1000, 1000, 3000}) && s->lloyd_updates == 25 && s->seed == 11);
  CHECK(s->threads == m.default_threads());
  CHECK(m.start_choice() == int(api::abstraction_presets().size()));  // Custom
  CHECK(m.placeholder(M::kName) == "Custom 1,000 / 1,000 / 3,000");
  // The store size for the document's spot, when the window has one.
  std::array<uint32_t, 3> asked{};
  m.set_store_estimator([&](const std::array<uint32_t, 3>& b) -> std::optional<StoreEstimate> {
    asked = b;
    return StoreEstimate{3ull << 30, 5ull << 30};
  });
  rows = m.estimate_rows();
  CHECK(rows.back().label == "Blueprint store" && asked[2] == 3000 && rows.back().value.find("GB") != std::string::npos);
  // Beyond the ladder: a warning row.
  m.edit_field(M::kRiver, "40000");
  bool note = false;
  for (const auto& r : m.estimate_rows()) note = note || (r.label == "Note" && r.warn);
  CHECK(note);
  m.edit_field(M::kRiver, "300");
  m.edit_field(M::kFlop, "100");
  m.edit_field(M::kTurn, "100");
  // Start from a preset: its settings; the name stays.
  m.edit_field(M::kName, "Mine");
  const int rev = m.text_rev();
  m.start_from(int(preset_index("bringup")));
  CHECK(m.text_rev() > rev && m.texts()[M::kFlop] == "200" && m.texts()[M::kName] == "Mine");
  CHECK(m.start_choice() == int(preset_index("bringup")));
  m.edit_field(M::kRiver, "300");

  // Build (test tables): the strip runs then says Built; the library records it under the name.
  CHECK(m.can_build() && m.build_blocked().empty());
  const uint64_t id = m.build();
  CHECK(id != 0);
  CHECK(!m.can_build() && m.build_blocked().find("one at a time") != std::string::npos);
  M::Strip st = m.strip();
  CHECK(st.shown && (st.running || builds.snapshot().ended()));
  builds.wait();
  st = m.strip();
  CHECK(st.shown && !st.running && st.title.starts_with("Built Mine") && st.percent == "100%");
  const AbstractionTaskSnapshot done = *builds.finished(id);
  lib.record(done.result, done.spec, done.name, done.elapsed_s);
  CHECK(lib.find(done.result.fingerprint)->name == "Mine");
  // The same settings again: Already built (the note says where).
  CHECK(m.build_blocked() == "Already built." && m.spec_note().find("\"Mine\"") != std::string::npos);

  // Library page: rows, the selection follows its entry, details, rename, use, delete.
  m.set_page(M::Page::kLibrary);
  const int idx = lib.index_of(done.result.fingerprint);
  CHECK(idx >= 0 && m.rows()[size_t(idx)].title == "Mine" && m.rows()[size_t(idx)].state == "Test tables");
  m.select(idx);
  CHECK(m.selected() == idx && m.selected_entry()->fingerprint == done.result.fingerprint);
  bool fp_row = false, file_row = false;
  for (const auto& d : m.details()) {
    fp_row = fp_row || (d.label == "Fingerprint" && d.value == short_fingerprint(done.result.fingerprint));
    file_row = file_row || (d.label == "File" && d.value == done.result.path);
  }
  CHECK(fp_row && file_row && m.can_use() && m.can_reveal() && m.reveal_path() == done.result.path);
  // Test tables are offered for Use only while the app builds test tables (the gate): an engine cannot load them.
  builds.set_test_tables(false);
  CHECK(!m.can_use() && m.use_blocked().starts_with("Test tables"));
  builds.set_test_tables(true);
  CHECK(!m.can_rename());
  m.edit_name("Zeta");
  CHECK(m.can_rename() && m.rename() && lib.find(done.result.fingerprint)->name == "Zeta");
  CHECK(m.selected() == lib.index_of(done.result.fingerprint));  // moved in the sorted list; still selected
  CHECK(m.delete_label() == "Delete File" && m.delete_question().find("built again") != std::string::npos);
  CHECK(m.delete_selected() && !fs::exists(done.result.path));
  CHECK(m.selected_entry() && m.selected_entry()->state == AbstractionEntryState::kNotBuilt);
  CHECK(m.delete_label() == "Remove" && m.can_build_selected());
  // Build it again from the library (same settings: the same file).
  const uint64_t id2 = m.build_selected();
  CHECK(id2 != 0);
  builds.wait();
  CHECK(builds.finished(id2)->result.fingerprint == done.result.fingerprint && fs::exists(done.result.path));
  lib.refresh();
  CHECK(m.selected_entry()->state == AbstractionEntryState::kBuilt);
  // Presets cannot be removed when not built; a preset row is a preset.
  m.select(int(preset_index("b20000")));
  CHECK(!m.can_delete() && m.rows()[preset_index("b20000")].preset && m.can_build_selected());
  // A preset that gsabs builds in a terminal now (its fresh marker): not built here too, from either page (review
  // of UA7: two builds of one preset, and the app's would remove the terminal build's marker).
  std::ofstream(cache / "b20000.gsabs-building") << "gsabs build --preset b20000\n";
  lib.refresh();
  CHECK(m.selected_entry()->state == AbstractionEntryState::kBuilding && !m.can_build_selected());
  bool gsabs_state = false;
  for (const auto& d : m.details()) gsabs_state = gsabs_state || (d.label == "State" && d.value == "A gsabs build is writing it");
  CHECK(gsabs_state);
  m.set_page(M::Page::kNew);
  m.start_from(int(preset_index("b20000")));
  CHECK(!m.can_build() && m.build_blocked() == "gsabs is building it in another process.");
  fs::remove(cache / "b20000.gsabs-building");
  lib.refresh();
  CHECK(m.can_build());
  m.set_page(M::Page::kLibrary);
  m.select(-1);
  CHECK(!m.selected_entry() && m.use_blocked() == "Choose an abstraction." && m.reveal_path() == cache.string());
  CHECK(short_fingerprint("sha256:" + std::string(60, '1') + "abcd") == "11111111…abcd");
}

TEST(app_ua7_preflop_picker) {
  test::TempDir tmp("ua7pf");
  const fs::path cache = tmp / "abs";
  fs::create_directories(cache);
  ScopedAbsDir env(cache);
  AbstractionLibrary lib(tmp / "abstractions.json");
  lib.load();
  AbstractionBuilds builds;
  builds.set_test_tables(true);
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, preflop_document(find_preflop_preset("6max_100bb")->setup));
  PreflopTabModel m(w);
  m.set_abstraction_sources(&lib, &builds);
  m.set_flag("pf.postflop", true);
  const size_t np = api::abstraction_presets().size();
  // The presets, then Custom...
  auto items = m.choice_items("pf.abstraction");
  CHECK(items.size() == np + 1 && items.back() == "Custom..." && m.abstraction_editor_item() == int(np));
  // The blueprint store of this spot for given bucket counts (the engine's static count; the stub falls back to it).
  const auto store = blueprint_store_estimate(w.document().doc().spot_json, w.build_options(), {100, 100, 300});
  const auto store2 = blueprint_store_estimate(w.document().doc().spot_json, w.build_options(), {200, 200, 600});
  CHECK(store && store->store_bytes > 0 && store->job_bytes >= store->store_bytes);
  CHECK(store2 && store2->store_bytes > store->store_bytes);
  // Default is missing: Build is offered with its settings and an estimate.
  auto st = m.abstraction_state();
  CHECK(st.label == "Missing" && st.can_build && st.spec && st.spec->buckets[0] == 1000);
  CHECK(st.detail.starts_with("Build it here (about "));
  // A custom abstraction in the library: listed after the presets; choosing it writes its fingerprint (one step).
  const api::AbstractionFileInfo a = test_build(spec_of(100, 100, 300));
  lib.record(a, spec_of(100, 100, 300), "Small river", 3);
  items = m.choice_items("pf.abstraction");
  CHECK(items.size() == np + 2 && items[np] == "Small river: 100 / 100 / 300" && items.back() == "Custom...");
  // Its file is test tables: listed only while the app builds test tables (the gate), else an engine could not load
  // what the picker offers.
  builds.set_test_tables(false);
  CHECK(m.choice_items("pf.abstraction").size() == np + 1);
  builds.set_test_tables(true);
  m.set_choice("pf.abstraction", int(np));
  json o = json::parse(w.document().doc().engine->options_json);
  CHECK(o["abstraction"]["fingerprint"] == a.fingerprint && o["buckets"]["river"] == 300);
  CHECK(w.document().undo_stack().undo_title() == "Undo Change Card Abstraction" && m.choice("pf.abstraction") == int(np));
  st = m.abstraction_state();
  CHECK(st.label == "Cached" && !st.can_build);
  // Choosing Custom... writes nothing (the controller opens the sheet).
  const std::string before = w.document().doc().engine->options_json;
  m.set_choice("pf.abstraction", m.abstraction_editor_item());
  CHECK(w.document().doc().engine->options_json == before);
  // apply_abstraction: the sheet's Use; the same again is no change.
  CHECK(m.apply_abstraction(api::abstraction_presets()[0].fingerprint, {200, 200, 200}));
  CHECK(m.choice("pf.abstraction") == 0 && !m.apply_abstraction(api::abstraction_presets()[0].fingerprint, {200, 200, 200}));
  // Its file deleted: the record stays, Missing, Build offered from the library's settings.
  CHECK(m.apply_abstraction(a.fingerprint, {100, 100, 300}));
  fs::remove(a.path);
  lib.refresh();
  st = m.abstraction_state();
  CHECK(st.label == "Missing" && st.can_build && st.spec && st.spec->buckets[2] == 300);
  CHECK(st.detail.find("Build makes it from its settings") != std::string::npos);
  // The app's build of its settings: Building with the percentage; Build is off.
  std::atomic<bool> go{false};
  builds.set_runner([&](const api::AbstractionBuildSpec&, api::AbstractionBuildControl& c, api::AbstractionFileInfo&) {
    c.phase = 2;
    c.fraction = 0.5;
    while (!go && !c.cancel) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return api::Status{api::Code::kCancelled, "cancelled", ""};
  });
  const uint64_t id = builds.start(*st.spec, "Small river");
  CHECK(id != 0);
  CHECK(wait_until([&] { return builds.snapshot().phase == 2; }));
  st = m.abstraction_state();
  CHECK(st.label == "Building" && st.app_build && !st.can_build && st.detail.find("%") != std::string::npos);
  // A pending build (a custom one whose fingerprint is not known yet) shows Building with its name.
  m.set_pending_build(id);
  st = m.abstraction_state();
  CHECK(st.label == "Building" && st.detail.starts_with("Small river: "));
  // Another abstraction chosen while it builds supersedes it (review of UA7): no longer pending, the document's own
  // choice shows (Default, Missing; Build off while the build runs). The same choice again changes nothing.
  CHECK(m.apply_abstraction(api::abstraction_presets()[1].fingerprint, {1000, 1000, 1000}));
  CHECK(m.pending_build() == 0);
  st = m.abstraction_state();
  CHECK(st.label == "Missing" && !st.can_build && !st.app_build);
  m.set_pending_build(id);
  CHECK(!m.apply_abstraction(api::abstraction_presets()[1].fingerprint, {1000, 1000, 1000}) && m.pending_build() == id);
  // The picker's choice is a manual choice too.
  m.set_choice("pf.abstraction", 0);
  CHECK(m.pending_build() == 0 && m.choice("pf.abstraction") == 0);
  go = true;
  builds.wait();
  CHECK(m.abstraction_state().label == "Missing");  // Bring-up, not in this cache
  // Browse mode / postflop off: nothing.
  m.set_flag("pf.postflop", false);
  CHECK(m.abstraction_state().label.empty());
}

TEST(app_ua7_app_model) {
  test::TempDir tmp("ua7app");
  const fs::path cache = tmp / "abs";
  fs::create_directories(cache);
  ScopedAbsDir env(cache);
  const AppPaths p = AppPaths::under(tmp / "cfg");
  CHECK(p.abstraction_file == tmp / "cfg" / "abstractions.json");
  Settings stt;
  stt.files.library_root = (tmp / "lib").string();
  fs::create_directories(tmp / "cfg");
  CHECK(write_file_atomic(p.settings_file, stt.to_json()));
  std::string fp;
  {
    ManualPoster ui;
    AppModel app(p, ui.poster(), "hu_postflop_stub");
    app.load();
    CHECK(app.load_errors().empty() && app.abstraction_library().file() == p.abstraction_file);
    app.abstraction_builds().set_test_tables(true);
    const uint64_t id = app.abstraction_builds().start(spec_of(100, 200, 300), "Named");
    CHECK(id != 0);
    app.abstraction_builds().wait();
    const auto ended = app.poll_abstractions();
    CHECK(ended.size() == 1 && ended[0].id == id && ended[0].state == AbstractionTaskState::kDone);
    CHECK(app.poll_abstractions().empty());  // recorded once
    fp = ended[0].result.fingerprint;
    const AbstractionEntry* e = app.abstraction_library().find(fp);
    CHECK(e && e->name == "Named" && e->recorded && e->build_seconds > 0);
    // A build still running when the app closes is cancelled (the destructor).
    app.abstraction_builds().set_test_tables(false);
    app.abstraction_builds().set_runner(
        [](const api::AbstractionBuildSpec&, api::AbstractionBuildControl& c, api::AbstractionFileInfo&) {
          while (!c.cancel) std::this_thread::sleep_for(std::chrono::milliseconds(1));
          return api::Status{api::Code::kCancelled, "cancelled", ""};
        });
    CHECK(app.abstraction_builds().start(spec_of(100, 100, 100), "Long") != 0);
  }
  ManualPoster ui;
  AppModel app(p, ui.poster(), "hu_postflop_stub");
  app.load();
  app.abstraction_library().refresh();
  CHECK(app.abstraction_library().find(fp) && app.abstraction_library().find(fp)->name == "Named");
}

// E6 (ua7.md §5): a real bring-up build through the app's builds while a UI thread polls it every 16 ms and does
// what a window's timer does while a build runs: snapshot() and the sheet's strip and rows every poll, a library
// refresh once a second, and the New page's estimates after an edit (the blueprint store of the 6-max spot with
// postflop on). Each poll's UI work stays under 50 ms. E3 on the same run: the bring-up fingerprint, the phases
// reported in the pipeline's order (bring-up samples no flop, so no flop assignment), done at 1. Opt-in: 25-60 s.
TEST(app_ua7_real_build_e6) {
  const char* full = std::getenv("GPUSOLVER_ABS_FULL_TESTS");
  if (!full || std::string(full) != "1") return;
  test::TempDir tmp("ua7e6");
  ScopedAbsDir env(tmp / "abs");
  AbstractionLibrary lib(tmp / "abstractions.json");
  lib.load();
  AbstractionBuilds b;
  AbstractionSheetModel sheet(lib, b);
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, preflop_document(find_preflop_preset("6max_100bb")->setup));
  PreflopTabModel pm(w);
  pm.set_flag("pf.postflop", true);
  const std::string spot = w.document().doc().spot_json;
  const api::EngineOptions opts = w.build_options();
  sheet.set_store_estimator([&](const std::array<uint32_t, 3>& bk) { return blueprint_store_estimate(spot, opts, bk); });
  sheet.open(AbstractionSheetModel::Page::kNew, true);
  api::AbstractionBuildSpec s;
  CHECK(api::abstraction_spec_of_preset("bringup", s));
  s.threads = std::max(1, api::abstraction_build_threads(0) - 1);
  const uint64_t id = b.start(s, "Bring-up");
  CHECK(id != 0);
  double worst_snapshot = 0, worst_ui = 0, last = 0;
  int polls = 0, edits = 0;
  std::vector<int32_t> phases;
  bool monotone = true, ordered = true, store_row = false;
  auto last_refresh = std::chrono::steady_clock::now();
  while (b.busy()) {
    const auto t0 = std::chrono::steady_clock::now();
    const AbstractionTaskSnapshot x = b.snapshot();
    const auto t1 = std::chrono::steady_clock::now();
    worst_snapshot = std::max(worst_snapshot, std::chrono::duration<double>(t1 - t0).count());
    if (t1 - last_refresh > std::chrono::seconds(1)) {
      last_refresh = t1;
      lib.refresh();
      // A keystroke in the river field: new estimates (the store row included).
      sheet.edit_field(AbstractionSheetModel::kRiver, std::to_string(300 + 10 * (++edits % 7)));
      for (const auto& r : sheet.estimate_rows()) store_row = store_row || r.label == "Blueprint store";
    }
    (void)sheet.rows();
    (void)sheet.strip();
    worst_ui = std::max(worst_ui, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    monotone = monotone && x.fraction >= last;
    last = x.fraction;
    if (phases.empty() || phases.back() != x.phase) {
      ordered = ordered && (phases.empty() || x.phase > phases.back());
      phases.push_back(x.phase);
    }
    ++polls;
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }
  b.wait();
  const AbstractionTaskSnapshot r = b.snapshot();
  std::string seen;
  for (int32_t p : phases) seen += std::to_string(p) + " ";
  std::printf("[e6] bringup in %.1f s (estimate %.1f s), %d polls, worst snapshot %.3f ms, worst UI poll %.3f ms "
              "(%d estimate edits), phases seen %s, %s\n",
              r.elapsed_s, r.estimate_s, polls, worst_snapshot * 1e3, worst_ui * 1e3, edits, seen.c_str(),
              r.result.fingerprint.c_str());
  CHECK(r.state == AbstractionTaskState::kDone && r.result.fingerprint == api::abstraction_presets()[0].fingerprint);
  CHECK(r.fraction == 1 && monotone);
  CHECK(worst_snapshot < 0.05 && worst_ui < 0.05 && edits > 0 && store_row);
  // The phases in order: raw (not clamped), each seen once, increasing; no flop assignment; most of them seen.
  const int32_t flop_assign = 14;
  bool no_flop_assign = true;
  for (int32_t p : phases) no_flop_assign = no_flop_assign && p != flop_assign;
  CHECK(ordered && no_flop_assign && phases.size() >= 10 && phases.back() >= 13);
}
