// S3a error-path tests (docs/design/gui_s3a.md, gui.md §3.7, §6.2 I1):
//   1a. No GPU / hybrid unavailable -> fallback to cpu, reported in estimate, log and status line.
//   1b. Out of memory -> > 70% confirmation, > 95% refusal, host-side bytes, iso hint, and Build bad_alloc.
//   1c. Invalid ranges / spot fields -> Build refused with the field's message (typing, paste, file-open, non-JSON).
//   1d. Corrupt / truncated .isol and unsupported versions -> open fails with a message, app stays usable.
#include <cstring>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "app/app_model.hpp"
#include "app/file_io.hpp"
#include "app/solution_sheet.hpp"
#include "app/spot_estimate.hpp"
#include "app/tree_tab_model.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/poker.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

const fs::path kGsolDir = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "fixtures" / "gsol";

std::string read_bytes(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

bool write_bytes(const fs::path& p, const std::string& data) {
  std::ofstream f(p, std::ios::binary);
  f.write(data.data(), std::streamsize(data.size()));
  return bool(f);
}

bool run_until(Workspace& w, ManualPoster& ui, double seconds,
               const std::function<bool(const Workspace::Tick&)>& pred) {
  return test::wait_until(seconds, [&] {
    ui.drain();
    const auto t = w.tick();
    ui.drain();
    return pred(t);
  });
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// 1a. No GPU device / hybrid unavailable -> falls back to cpu; estimate, log and status line say so.
// ---------------------------------------------------------------------------------------------------------
TEST(app_error_hybrid_fallback_to_cpu) {
  // Estimate presentation: no GPU device -> backend row "cpu", GPU buffer row explains why.
  {
    api::Estimate e;
    e.bytes = 100'000'000;
    e.bytes_available = 16'000'000'000;
    e.fits_ram = true;
    e.warnings = {"hybrid unavailable: no GPU device (the cpu backend will be used)"};
    e.details_json =
        R"({"backend":"hybrid","gpu_device":"","gpu_resident":false,"gpu_max_buffer":0,"fits_gpu":false,"gpu_used":false,"gpu":null})";
    const EstimateView v = present_estimate(e, 0.70);
    auto find_row = [&](const std::string& label) -> const EstimateRow* {
      for (const auto& r : v.rows)
        if (r.label == label) return &r;
      return nullptr;
    };
    CHECK(find_row("GPU buffer") && find_row("GPU buffer")->value == "no GPU (runs on the CPU)");
    CHECK(find_row("backend") && find_row("backend")->value == "cpu");
    CHECK(!v.warnings.empty() && v.warnings[0].find("no GPU device") != std::string::npos);
  }

  // Real hu_postflop build with test-induced hybrid failure -> falls back to cpu, logs reason, sets status line.
  test::TempDir tmp("err_hybrid");
  ManualPoster ui;
  const auto spot_text = read_file(kGsolDir / "golden_river.spot.json");
  CHECK(spot_text.has_value());
  SpotDocument doc;
  doc.name = "River fallback";
  doc.spot_json = *spot_text;
  api::Targets targets;
  targets.target_metric = 0;
  targets.max_iterations = 10;
  doc.targets = targets;

  WorkspaceEnv env;
  env.engine_id = "hu_postflop";
  env.force_engine_id = true;
  env.post_to_ui = ui.poster();
  env.library_root = tmp / "lib";
  env.adjust_options = [](api::EngineOptions& o) {
    o.threads = 2;
    o.engine_json = R"({"backend":"hybrid","isomorphism":true,"_test_fail_hybrid":true})";
  };

  Workspace ws(env, Settings{}, doc);
  const Outcome bo = ws.perform("tree.build");
  CHECK(bo.ok());
  CHECK(run_until(ws, ui, 15, [&](const auto&) {
    return ws.job().state() == api::JobState::kReady || ws.job().state() == api::JobState::kFailed;
  }));
  CHECK(ws.job().state() == api::JobState::kReady);
  CHECK(ws.job().progress().backend == "cpu");

  // Log records the hybrid -> cpu fallback.
  bool logged_fallback = false;
  for (const auto& line : ws.job().log())
    logged_fallback |= line.find("hybrid unavailable") != std::string::npos &&
                       line.find("using cpu") != std::string::npos;
  CHECK(logged_fallback);

  // Status line reports the fallback to the user.
  CHECK(ws.status_message().find("Hybrid unavailable") != std::string::npos);
  CHECK(ws.status_message().find("using cpu") != std::string::npos);

  // Solve runs to completion on cpu.
  CHECK(ws.perform("solver.go").ok());
  CHECK(run_until(ws, ui, 15, [&](const auto&) { return ws.job().state() == api::JobState::kFinished; }));
  CHECK(ws.job().progress().backend == "cpu");
}

// ---------------------------------------------------------------------------------------------------------
// 1b. Out of memory: estimate > 70% warns & confirms, > 95% refuses, host bytes included, iso hint only when
//     iso is off; failed estimate warns without refusing (gpu_fraction, _test_*); Build bad_alloc not fatal.
// ---------------------------------------------------------------------------------------------------------
TEST(app_error_memory_preflight_warn_and_refuse) {
  // Threshold helper (gui.md §3.7: <= 70% ok, (70%, 95%] warn, > 95% refuse).
  CHECK(check_memory(690, 1000, 0.70) == MemoryCheck::kOk);
  CHECK(check_memory(700, 1000, 0.70) == MemoryCheck::kOk);
  CHECK(check_memory(701, 1000, 0.70) == MemoryCheck::kWarn);
  CHECK(check_memory(950, 1000, 0.70) == MemoryCheck::kWarn);
  CHECK(check_memory(951, 1000, 0.70) == MemoryCheck::kExceeds);
  CHECK(check_memory(1001, 1000, 0.70) == MemoryCheck::kExceeds);
  CHECK(check_memory(500, 0, 0.70) == MemoryCheck::kOk);

  // Host-side byte accounting: gpu.host_bytes (CUDA pinned staging), tree_bytes, value_bytes.
  {
    api::Estimate e;
    e.bytes = 6'000'000'000;
    e.bytes_available = 10'000'000'000;
    CHECK_EQ(estimate_host_bytes(e), uint64_t(6'000'000'000));
    e.details_json = R"({"gpu":{"host_bytes":9600000000,"host_pinned_bytes":3600000000}})";
    CHECK_EQ(estimate_host_bytes(e), uint64_t(9'600'000'000));
    // 96% total host bytes exceeds 95% limit even though arena alone is 60%.
    const EstimateView v = present_estimate(e, 0.70);
    CHECK(v.red());
    CHECK(v.headline.find("exceeds 95%") != std::string::npos);

    api::Estimate e2;
    e2.bytes = 5'000'000'000;
    e2.details_json = R"({"tree_bytes":200000000,"value_bytes":300000000})";
    CHECK_EQ(estimate_host_bytes(e2), uint64_t(5'500'000'000));
  }

  // EstimateView distinguishes (70%, 95%] warning vs (95%, 100%] exceeds 95% vs > 100% exceeds RAM.
  {
    api::Estimate e;
    e.bytes = 7'500'000'000;
    e.bytes_available = 10'000'000'000;  // 75%
    const EstimateView w = present_estimate(e, 0.70);
    CHECK(w.red());
    CHECK(w.headline.find("too large") != std::string::npos);

    e.bytes = 9'600'000'000;  // 96% (> 95%, <= 100%)
    const EstimateView x96 = present_estimate(e, 0.70);
    CHECK(x96.red());
    CHECK(x96.headline.find("exceeds 95%") != std::string::npos);

    e.bytes = 12'500'000'000;  // 125% (> 100%)
    const EstimateView x = present_estimate(e, 0.70);
    CHECK(x.red());
    CHECK(x.headline.find("exceeds available memory") != std::string::npos);
    bool avail_exceeds = false;
    for (const auto& r : x.rows)
      avail_exceeds |= r.label == "available" && r.warn && r.value.find("exceeds RAM") != std::string::npos;
    CHECK(avail_exceeds);
  }

  test::TempDir tmp("err_mem");
  ManualPoster ui;
  uint64_t mock_bytes = 8'000'000'000;  // 80% of 10 GB
  std::string mock_details;
  const uint64_t mock_avail = 10'000'000'000;

  WorkspaceEnv env;
  env.engine_id = "hu_postflop_stub";
  env.post_to_ui = ui.poster();
  env.library_root = tmp / "lib";
  env.preflight_estimate = [&](const std::string&, const api::EngineOptions&) {
    api::Estimate e;
    e.bytes = mock_bytes;
    e.bytes_available = mock_avail;
    e.details_json = mock_details;
    e.fits_ram = mock_bytes <= uint64_t(0.7 * double(mock_avail));
    return e;
  };

  SpotDocument doc = default_spot_document();
  doc.engine.reset();
  api::Targets tg;
  tg.target_metric = 0;
  tg.max_iterations = 10;
  doc.targets = tg;

  Workspace ws(env, Settings{}, doc);

  // 80% (> 70%, <= 95%): confirmation prompt; isomorphism is ON by default so no "enable isomorphism" hint.
  Outcome o = ws.perform("tree.build");
  CHECK(o.kind == Outcome::Kind::kPrompt);
  CHECK(o.prompt.kind == Prompt::Kind::kBuildLargeMemory);
  CHECK(o.prompt.title.find("80%") != std::string::npos);
  CHECK(o.prompt.message.find("available memory") != std::string::npos);
  CHECK(o.prompt.message.find("enable isomorphism") == std::string::npos);
  CHECK(o.prompt.buttons.size() == 2 && o.prompt.buttons[0] == Answer::kCancel &&
        o.prompt.buttons[1] == Answer::kBuildAnyway);

  // Cancel leaves job untouched.
  CHECK(ws.answer(Answer::kCancel).ok());
  CHECK(ws.job().state() == api::JobState::kEmpty);

  // Build Anyway proceeds to Ready.
  o = ws.perform("tree.build");
  CHECK(o.kind == Outcome::Kind::kPrompt && o.prompt.kind == Prompt::Kind::kBuildLargeMemory);
  CHECK(ws.answer(Answer::kBuildAnyway).ok());
  CHECK(run_until(ws, ui, 10, [&](const auto&) { return ws.job().state() == api::JobState::kReady; }));

  // Solve briefly so there is an unsaved solve, then verify > 95% is refused after unsaved prompt.
  CHECK(ws.perform("solver.go").ok());
  CHECK(run_until(ws, ui, 10, [&](const auto&) { return ws.job().state() == api::JobState::kFinished; }));

  // 96% (> 95%): refused with kOutOfMemory and hints (no "enable isomorphism" while iso is on).
  mock_bytes = 9'600'000'000;
  o = ws.perform("tree.build");
  CHECK(o.kind == Outcome::Kind::kPrompt && o.prompt.kind == Prompt::Kind::kRebuildUnsaved);
  o = ws.answer(Answer::kDiscard);
  CHECK(o.kind == Outcome::Kind::kDone);
  CHECK(o.status.code == api::Code::kOutOfMemory);
  CHECK(ws.status_message().find("95%") != std::string::npos);
  CHECK(ws.status_message().find("available memory") != std::string::npos);
  CHECK(ws.status_message().find("fewer bet sizes") != std::string::npos);
  CHECK(ws.status_message().find("enable isomorphism") == std::string::npos);
  // Previous finished solve was NOT wiped when Build was refused.
  CHECK(ws.job().state() == api::JobState::kFinished);

  // Host-side bytes (gpu.host_bytes): arena alone is 60% (would be OK), but gpu.host_bytes is 96% -> refused!
  mock_bytes = 6'000'000'000;
  mock_details = R"({"isomorphism":false,"gpu":{"host_bytes":9600000000,"host_pinned_bytes":3600000000}})";
  o = ws.perform("tree.build");
  CHECK(o.kind == Outcome::Kind::kPrompt && o.prompt.kind == Prompt::Kind::kRebuildUnsaved);
  o = ws.answer(Answer::kDiscard);
  CHECK(o.kind == Outcome::Kind::kDone);
  CHECK(o.status.code == api::Code::kOutOfMemory);
  // With isomorphism off, the hint DOES recommend enabling isomorphism.
  CHECK(ws.status_message().find("enable isomorphism") != std::string::npos);
  CHECK(ws.job().state() == api::JobState::kFinished);
  mock_details.clear();

  // 80% again over unsaved solve: first kRebuildUnsaved, then kBuildLargeMemory, then builds.
  mock_bytes = 8'000'000'000;
  o = ws.perform("tree.build");
  CHECK(o.kind == Outcome::Kind::kPrompt && o.prompt.kind == Prompt::Kind::kRebuildUnsaved);
  o = ws.answer(Answer::kDiscard);
  CHECK(o.kind == Outcome::Kind::kPrompt && o.prompt.kind == Prompt::Kind::kBuildLargeMemory);
  CHECK(ws.answer(Answer::kBuildAnyway).ok());
  CHECK(run_until(ws, ui, 10, [&](const auto&) { return ws.job().state() == api::JobState::kReady; }));
}

// Preflight estimate failure (e.g. engine options spot::estimate does not recognize such as gpu_fraction
// or _test_* keys) warns instead of refusing Build, on both uncached and TreeTabModel-cached paths.
TEST(app_error_preflight_estimate_failure_warns_not_refuses) {
  test::TempDir tmp("err_est_warn");
  const auto spot_text = read_file(kGsolDir / "golden_river.spot.json");
  CHECK(spot_text.has_value());

  // 1) gpu_fraction in .ispot engine.options (real hu_postflop engine): both uncached and TreeTabModel-cached.
  for (bool prime_cache : {false, true}) {
    ManualPoster ui;
    SpotDocument doc;
    doc.name = "River gpu_fraction";
    doc.spot_json = *spot_text;
    SpotDocument::Engine eng;
    eng.engine_id = "hu_postflop";
    eng.threads = 2;
    eng.options_json = R"({"backend":"cpu","isomorphism":true,"gpu_fraction":0.5})";
    doc.engine = eng;
    api::Targets tg;
    tg.target_metric = 0;
    tg.max_iterations = 5;
    doc.targets = tg;

    WorkspaceEnv env;
    env.engine_id = "hu_postflop";
    env.force_engine_id = true;
    env.post_to_ui = ui.poster();
    env.library_root = tmp / (prime_cache ? "lib_gf_cached" : "lib_gf_uncached");

    Workspace ws(env, Settings{}, doc);
    if (prime_cache) {
      TreeTabModel tab(ws, Settings{}, ui.poster());
      CHECK(test::wait_until(10, [&] {
        ui.drain();
        tab.tick(TreeTabModel::Clock::now() + std::chrono::seconds(1));
        ui.drain();
        return tab.estimator().answered() >= 1;
      }));
      CHECK(tab.estimate().state == EstimateView::State::kError);
      CHECK(ws.has_cached_estimate(doc.spot_json, ws.build_options()));
    }

    const Outcome bo = ws.perform("tree.build");
    CHECK(bo.ok());
    CHECK(ws.status_message().find("gpu_fraction") != std::string::npos);
    CHECK(run_until(ws, ui, 15, [&](const auto&) {
      return ws.job().state() == api::JobState::kReady || ws.job().state() == api::JobState::kFailed;
    }));
    CHECK(ws.job().state() == api::JobState::kReady);
  }

  // 2) _test_* key on TreeTabModel-cached path (previously unstripped and refused).
  {
    ManualPoster ui;
    SpotDocument doc;
    doc.name = "River _test key";
    doc.spot_json = *spot_text;
    SpotDocument::Engine eng;
    eng.engine_id = "hu_postflop";
    eng.threads = 2;
    eng.options_json = R"({"backend":"cpu","isomorphism":true,"_test_custom":true})";
    doc.engine = eng;

    WorkspaceEnv env;
    env.engine_id = "hu_postflop";
    env.force_engine_id = true;
    env.post_to_ui = ui.poster();
    env.library_root = tmp / "lib_test_key";

    Workspace ws(env, Settings{}, doc);
    TreeTabModel tab(ws, Settings{}, ui.poster());
    CHECK(test::wait_until(10, [&] {
      ui.drain();
      tab.tick(TreeTabModel::Clock::now() + std::chrono::seconds(1));
      ui.drain();
      return tab.estimator().answered() >= 1;
    }));
    CHECK(ws.has_cached_estimate(doc.spot_json, ws.build_options()));

    const Outcome bo = ws.perform("tree.build");
    CHECK(bo.ok());
    CHECK(ws.status_message().find("_test_custom") != std::string::npos);
    CHECK(run_until(ws, ui, 15, [&](const auto&) {
      return ws.job().state() == api::JobState::kReady || ws.job().state() == api::JobState::kFailed;
    }));
    CHECK(ws.job().state() == api::JobState::kReady);
  }
}

TEST(app_error_build_oom_not_fatal) {
  test::TempDir tmp("err_oom");
  ManualPoster ui;
  bool fail_oom = true;

  WorkspaceEnv env;
  env.engine_id = "hu_postflop_stub";
  env.post_to_ui = ui.poster();
  env.library_root = tmp / "lib";
  env.adjust_options = [&](api::EngineOptions& o) {
    if (fail_oom) o.engine_json = R"({"backend":"cpu","_test_fail_oom":true})";
  };

  SpotDocument doc = default_spot_document();
  doc.engine.reset();
  Workspace ws(env, Settings{}, doc);

  CHECK(ws.perform("tree.build").ok());
  CHECK(run_until(ws, ui, 10, [&](const auto&) { return ws.job().state() == api::JobState::kFailed; }));
  CHECK(ws.job().progress().error.code == api::Code::kOutOfMemory);
  CHECK(ws.job().status_line().find("out of memory") != std::string::npos);
  CHECK(ws.status_message().find("out of memory") != std::string::npos);
  bool logged_oom = false;
  for (const auto& line : ws.job().log()) logged_oom |= line.find("out of memory") != std::string::npos;
  CHECK(logged_oom);

  // App stays usable: Build is still enabled and a subsequent Build succeeds.
  CHECK(ws.can("tree.build"));
  fail_oom = false;
  CHECK(ws.perform("tree.build").ok());
  CHECK(run_until(ws, ui, 10, [&](const auto&) { return ws.job().state() == api::JobState::kReady; }));
}

// ---------------------------------------------------------------------------------------------------------
// 1c. Invalid ranges / spot fields: typing, paste config, file-open (.ispot with invalid range, non-JSON).
// ---------------------------------------------------------------------------------------------------------
TEST(app_error_invalid_ranges_and_spot_fields) {
  test::TempDir tmp("err_invalid");
  ManualPoster ui;
  Settings seed;
  seed.files.library_root = (tmp / "lib").string();
  CHECK(save_settings(seed, tmp / "cfg/settings.json"));
  AppModel app(AppPaths::under(tmp / "cfg"), ui.poster(), "hu_postflop_stub");
  app.load();

  // 1) Typing invalid range / board / bet size blocks Build with the field's message.
  Workspace* w = app.new_window();
  TreeTabModel tab(*w, app.settings().current(), ui.poster());
  CHECK(tab.can_build());
  CHECK(!tab.edit("range.oop", "AA,KQx"));
  CHECK(!tab.can_build());
  const std::string reason = tab.build_block_reason();
  CHECK(reason.find("OOP Range") != std::string::npos);
  CHECK(reason.find("KQx") != std::string::npos);

  // Restore valid range (returns false when text matches the document's value, but clears the error).
  tab.edit("range.oop", tab.field("range.oop").value);
  CHECK(tab.can_build());

  // 2) Paste Config: non-JSON garbage, wrong schema, JSON with invalid range, Pio text with invalid range.
  const std::string before_spot = w->document().doc().spot_json;
  std::string msg;
  std::vector<std::string> log;

  CHECK(!tab.paste_config("this is not json or pio config", &msg, &log));
  CHECK(!msg.empty());
  CHECK(w->document().doc().spot_json == before_spot);

  CHECK(!tab.paste_config(R"({"schema":"unknown/1"})", &msg, &log));
  CHECK(msg.find("gs.spot/2") != std::string::npos);
  CHECK(w->document().doc().spot_json == before_spot);

  json bad_range_spot = json::parse(before_spot);
  bad_range_spot["seats"][0]["range"] = "AA,KQx";
  CHECK(!tab.paste_config(bad_range_spot.dump(), &msg, &log));
  CHECK(msg.find("OOP Range") != std::string::npos);
  CHECK(msg.find("KQx") != std::string::npos);
  CHECK(w->document().doc().spot_json == before_spot);

  json bad_board_doc = {{"schema", "gs.spotdoc/2"}, {"spot", json::parse(before_spot)}};
  bad_board_doc["spot"]["start"]["board"] = "QsQs2h";
  CHECK(!tab.paste_config(bad_board_doc.dump(), &msg, &log));
  CHECK(msg.find("Board") != std::string::npos);
  CHECK(w->document().doc().spot_json == before_spot);

  // 3) File-open: non-JSON file fails with a clear message and does not crash or corrupt open windows.
  const fs::path not_json = tmp / "garbage.ispot";
  CHECK(write_file_atomic(not_json, "<<< not json at all >>>\n"));
  api::Status st;
  CHECK(app.open(not_json, &st) == nullptr);
  CHECK(st.code == api::Code::kParseError);
  CHECK(st.message.find("JSON") != std::string::npos);
  CHECK_EQ(app.windows().size(), size_t(1));  // existing window unaffected

  // 4) File-open: an .ispot containing an invalid range opens for editing, marks the field red,
  //    and refuses Build with the field's message (both in TreeTabModel and in Workspace::perform).
  SpotDocument bad_doc = default_spot_document();
  bad_doc.spot_json = bad_range_spot.dump();
  const fs::path bad_ispot = tmp / "bad_range.ispot";
  CHECK(save_spot_document(bad_doc, bad_ispot).ok());

  Workspace* w2 = app.open(bad_ispot, &st);
  CHECK(w2 != nullptr);
  TreeTabModel tab2(*w2, app.settings().current(), ui.poster());
  CHECK(tab2.field("range.oop").check.state == FieldState::kError);
  CHECK(tab2.field("range.oop").check.message.find("KQx") != std::string::npos);
  CHECK(!tab2.can_build());
  CHECK(tab2.build_block_reason().find("OOP Range") != std::string::npos);
  CHECK(tab2.build_block_reason().find("KQx") != std::string::npos);

  const Outcome bo = w2->perform("tree.build");
  CHECK(bo.kind == Outcome::Kind::kDone);
  CHECK(bo.status.code == api::Code::kInvalidArgument);
  CHECK(bo.status.message.find("KQx") != std::string::npos);
  CHECK(w2->status_message().find("KQx") != std::string::npos);
  CHECK(w2->job().state() == api::JobState::kEmpty);

  // Fixing the range in the opened file re-enables Build.
  CHECK(tab2.edit("range.oop", "AA,KK"));
  CHECK(tab2.can_build());
  CHECK(w2->perform("tree.build").ok());
  CHECK(run_until(*w2, ui, 10, [&](const auto&) { return w2->job().state() == api::JobState::kReady; }));
}

// ---------------------------------------------------------------------------------------------------------
// 1d. Corrupt / truncated .isol and unsupported versions: open fails with a message, app stays usable.
// ---------------------------------------------------------------------------------------------------------
TEST(app_error_corrupt_and_unsupported_isol) {
  test::TempDir tmp("err_isol");
  ManualPoster ui;
  Settings seed;
  seed.files.library_root = (tmp / "lib").string();
  CHECK(save_settings(seed, tmp / "cfg/settings.json"));
  AppModel app(AppPaths::under(tmp / "cfg"), ui.poster(), "hu_postflop_stub");
  app.load();

  const fs::path valid_src = kGsolDir / "golden_turn.isol";
  const std::string valid_bytes = read_bytes(valid_src);
  CHECK(valid_bytes.size() > 1024);

  auto open_and_expect_failure = [&](const fs::path& file, const std::string& expect_substr) {
    api::Status st;
    Workspace* w = app.open(file, &st);
    CHECK(w != nullptr);
    CHECK(w->browse_mode());
    CHECK(w->tab() == Tab::kBrowser);
    CHECK(run_until(*w, ui, 10, [&](const auto&) {
      return w->loader().phase() == SolutionLoader::Phase::kFailed ||
             w->loader().phase() == SolutionLoader::Phase::kOpen;
    }));
    CHECK(w->loader().phase() == SolutionLoader::Phase::kFailed);
    CHECK(!w->loader().error().ok());
    CHECK(w->status_message().find("Cannot open") != std::string::npos);
    CHECK(w->status_message().find(expect_substr) != std::string::npos);
    const OpenSolutionInfo info = open_solution_info(w->loader());
    CHECK(info.failed);
    CHECK(info.error.find(expect_substr) != std::string::npos);
    CHECK(!w->can("file.edit_as_new"));
    // Failed browse window closes cleanly without prompting.
    CHECK(!w->close_prompt().has_value());
    CHECK(w->perform("file.close").kind == Outcome::Kind::kClose);
    app.close_window(w);
  };

  // 1) Wrong magic.
  {
    const fs::path f = tmp / "wrong_magic.isol";
    CHECK(write_bytes(f, std::string("NOTSOL\0\x01\0\0\0\x10\0\0\0\0\0\0\0", 19) + "garbage payload"));
    open_and_expect_failure(f, "not a gs.sol file");
  }

  // 2a) Truncated inside header.
  {
    const fs::path f = tmp / "trunc_header.isol";
    CHECK(write_bytes(f, valid_bytes.substr(0, 24)));
    open_and_expect_failure(f, "truncated header");
  }

  // 2b) Truncated inside body (header intact, sections cut off).
  {
    const fs::path f = tmp / "trunc_body.isol";
    CHECK(write_bytes(f, valid_bytes.substr(0, valid_bytes.size() / 2)));
    open_and_expect_failure(f, "lies outside the file");
  }

  // 3a) Corrupted zstd strategy section (probe succeeds, solution_open fails decompression).
  {
    uint64_t hl = 0;
    std::memcpy(&hl, valid_bytes.data() + 10, 8);
    const uint64_t data_start = (18 + hl + 63) / 64 * 64;
    const json hdr = json::parse(valid_bytes.substr(18, size_t(hl)));
    std::string corrupt = valid_bytes;
    bool corrupted_strategy = false;
    for (const auto& sec : hdr["sections"]) {
      const std::string name = sec["name"];
      if (name.starts_with("strategy/")) {
        const uint64_t off = data_start + sec["offset"].get<uint64_t>();
        const uint64_t len = sec["length"].get<uint64_t>();
        // Pick a section whose first chunk is zstd-compressed (chunk entry byte 28 == 1).
        if (len > 64 && uint8_t(corrupt[size_t(off) + 16 + 28]) == 1) {
          for (size_t i = size_t(len - 32); i < size_t(len); ++i) corrupt[size_t(off) + i] ^= char(0xA5);
          corrupted_strategy = true;
          break;
        }
      }
    }
    CHECK(corrupted_strategy);
    const fs::path f = tmp / "bad_zstd.isol";
    CHECK(write_bytes(f, corrupt));
    open_and_expect_failure(f, "zstd");
  }

  // 3b) Corrupted tree section (fingerprint mismatch).
  {
    uint64_t hl = 0;
    std::memcpy(&hl, valid_bytes.data() + 10, 8);
    const uint64_t data_start = (18 + hl + 63) / 64 * 64;
    const json hdr = json::parse(valid_bytes.substr(18, size_t(hl)));
    std::string corrupt = valid_bytes;
    for (const auto& sec : hdr["sections"]) {
      if (sec["name"] == "tree") {
        const uint64_t off = data_start + sec["offset"].get<uint64_t>();
        // Flip the trailing reserved byte of record 0 (passes structural check, fails fingerprint).
        corrupt[size_t(off) + 4 + 28] ^= char(0xFF);
        break;
      }
    }
    const fs::path f = tmp / "bad_tree_fp.isol";
    CHECK(write_bytes(f, corrupt));
    open_and_expect_failure(f, "fingerprint");
  }

  // 4) Future version (v99).
  {
    std::string future = valid_bytes;
    const uint32_t v99 = 99;
    std::memcpy(future.data() + 6, &v99, 4);
    const fs::path f = tmp / "future_v99.isol";
    CHECK(write_bytes(f, future));
    open_and_expect_failure(f, "unsupported gs.sol version 99");
  }

  // App stays completely usable afterwards: open the valid .isol and browse its root.
  api::Status st;
  Workspace* ok = app.open(valid_src, &st);
  CHECK(ok != nullptr);
  CHECK(run_until(*ok, ui, 15, [&](const auto&) {
    return ok->loader().phase() == SolutionLoader::Phase::kOpen && ok->browser().snapshot() &&
           !ok->browser().loading();
  }));
  CHECK(ok->loader().phase() == SolutionLoader::Phase::kOpen);
  CHECK(ok->can("file.edit_as_new"));
  CHECK(ok->browser().snapshot() != nullptr);
  app.close_window(ok);
}
