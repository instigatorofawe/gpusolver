// dump_fixtures: runs a spot through gs::api and writes the C7 fixtures (tests/fixtures/api) as JSON, with
// the v0.2 seeds of W1 (category_defs.json, v02_*.json; gui_contracts.md §4.8).
//   dump_fixtures [--composed] <out_dir> [engine_id]
//   dump_fixtures --mccfr <out_dir>      MC0: the nlhe_mccfr_stub seeds (tests/fixtures/mccfr/api, mccfr.md §9)
//   dump_fixtures --plo <out_dir>        PL6w: the PLO4 hand tables (tests/fixtures/plo/api, pl6.md §10)
// W0 runs it against the synthetic stub backend (src/api/stub); E5 runs it against the real engine and
// commits the output in place of the seeds. File list and JSON form: tests/fixtures/api/README.md.
// Reproducible: the default engine id "hu_postflop_fixtures" is the stub with fixed 10-iteration batches and
// simulated time (src/api/registry.cpp), so two runs write identical bytes; the running snapshot is taken at
// exactly iteration 40 (the tool fails rather than write another iteration).
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "api/stub/mccfr_stub.hpp"  // the stub's EngineInfo (not listed by engines() before MC6)
#include "api_json.hpp"
#include "compose_v02.hpp"
#include "plo_fixtures.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"

using namespace gs::api;

namespace {
void write(const std::string& dir, const std::string& name, const std::string& json) {
  std::ofstream f(dir + "/" + name, std::ios::binary);
  f << json << "\n";
  std::printf("wrote %s/%s (%zu bytes)\n", dir.c_str(), name.c_str(), json.size() + 1);
}
Progress wait_for(Job& j, JobState s) {
  for (int i = 0; i < 20000; ++i) {
    Progress p = j.progress(0);
    if (p.state == s) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return j.progress(0);
}

// MC0: the N-seat preflop seeds on the 6-max 100bb default spot of nlhe_mccfr_fixtures (seats SB BB UTG HJ CO BTN;
// UTG acts first; bb = 100 chips). Same reproducibility rules as the HU dump (fixed batches, simulated time).
// The running snapshot polls for iteration 40 of a stub that sleeps ~2 ms per iteration; a loaded machine (CI's
// macOS runners under ctest -j) can oversleep past it. main() then reruns the whole dump.
constexpr int kMissedSnapshot = 3;
constexpr int kSnapshotAttempts = 5;

int dump_mccfr(const std::string& dir) {
  Status st;
  Job* job = job_create("nlhe_mccfr_fixtures", st);
  if (!job) {
    std::fprintf(stderr, "job_create: %s\n", st.message.c_str());
    return 1;
  }
  write(dir, "engines.json", json::to_json(gs::api::stub::mccfr_stub_engine_info()));
  job->build("", {"nlhe_mccfr_fixtures", 0, Performance::kBalanced, R"({"mode":"deterministic","seed":1})"});
  Progress ready = wait_for(*job, JobState::kReady);
  if (ready.state != JobState::kReady) {
    std::fprintf(stderr, "dump_fixtures: build failed: %s\n", ready.error.message.c_str());
    return 1;
  }
  write(dir, "progress_ready.json", json::to_json(ready));
  Solution* sol = job->solution();
  Targets t;
  t.target_metric = 0;  // the stub's primary metric never reaches 0: stop on max_iterations
  t.max_iterations = 200;
  job->go(t);
  constexpr uint32_t kRunningAt = 40;
  Progress running = job->progress(0);
  for (int i = 0; i < 200000 && running.iteration < kRunningAt; ++i) {
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    running = job->progress(0);
  }
  if (running.iteration != kRunningAt || running.state != JobState::kRunning) {
    std::fprintf(stderr, "dump_fixtures: missed the running snapshot (iteration %u, want %u)\n",
                 running.iteration, kRunningAt);
    job->stop();
    gs_api_job_release(job);
    return kMissedSnapshot;
  }
  write(dir, "progress_running.json", json::to_json(running));
  write(dir, "progress_finished.json", json::to_json(wait_for(*job, JobState::kFinished)));
  NodeQuery q;
  q.fields = kStrategy | kReach | kValues | kActionValues | kEquity;
  q.path = "-";  // UTG opens or folds
  write(dir, "nav_root.json", json::to_json(sol->navigate(q)));
  q.fields = kStrategy | kReach;
  q.path = "F/F/F/R250";  // SB facing the BTN open: fold, call, 3-bet 4x, all-in
  write(dir, "nav_F_F_F_R250.json", json::to_json(sol->navigate(q)));
  q.path = "F/F/F/F/C";  // BB facing the SB limp: check or raise 4x
  write(dir, "nav_F_F_F_F_C.json", json::to_json(sol->navigate(q)));
  write(dir, "chance_F_F_F_R250_F_C.json", json::to_json(sol->chance("F/F/F/R250/F/C")));  // the SRP flop root
  write(dir, "line_F_F_F_R250_F_R1000_C.json", json::to_json(sol->line("F/F/F/R250/F/R1000/C")));
  q.path = "F/F/F/R250/F/C/DQsJh2h";  // past the flop root: postflop is not part of a preflop solution
  write(dir, "nav_error_postflop.json", json::to_json(sol->navigate(q)));
  // UA1 (gui_contracts.md §4.15): the heads-up flop root's node flags (no postflop in this solution; live seats).
  q.path = "F/F/F/R250/F/C";
  write(dir, "nav_F_F_F_R250_F_C.json", json::to_json(sol->navigate(q)));
  gs_api_solution_release(sol);
  gs_api_job_release(job);
  // UA1: a three-way flop root (the default spot with max_postflop_players 3): it ends at equity.
  std::string spot3 = gs::api::stub::default_mc_spot_json();
  const std::string cap2 = "\"max_postflop_players\":2";
  spot3.replace(spot3.find(cap2), cap2.size(), "\"max_postflop_players\":3");
  Job* job3 = job_create("nlhe_mccfr_fixtures", st);
  if (!job3) return 1;
  job3->build(spot3, {"nlhe_mccfr_fixtures", 0, Performance::kBalanced, R"({"mode":"deterministic","seed":1})"});
  if (wait_for(*job3, JobState::kReady).state != JobState::kReady) {
    std::fprintf(stderr, "dump_fixtures: the three-way build failed\n");
    return 1;
  }
  Solution* sol3 = job3->solution();
  q.path = "F/F/F/R250/C/C";  // BTN opens, SB and BB call
  write(dir, "nav_3way_F_F_F_R250_C_C.json", json::to_json(sol3->navigate(q)));
  write(dir, "chance_3way_F_F_F_R250_C_C.json", json::to_json(sol3->chance(q.path)));
  gs_api_solution_release(sol3);
  gs_api_job_release(job3);
  return 0;
}
// PL6w / PL6x: the PLO4 query_hands fixtures (real engine; checked within a tolerance by api_pl6w_fixtures),
// plus PL6x category_defs_plo1.json, capabilities_omaha.json, and query_hands_plo4_blueprint.json, and PL7e's
// runouts_plo4.json.
int dump_plo(const std::string& dir) {
  std::string error;
  const auto pages = gs::api::plo_fixtures::make(error);
  if (pages.empty()) {
    std::fprintf(stderr, "dump_fixtures --plo: %s\n", error.c_str());
    return 1;
  }
  for (const auto& p : pages) write(dir, p.file, json::to_json(p.page));
  // PL7e: the hand-space runout report of the turn spot (real engine; checked within a tolerance by
  // api_pl7e_runouts_fixture).
  const auto rep = gs::api::plo_fixtures::make_runouts(error);
  if (!rep.report.status.ok()) {
    std::fprintf(stderr, "dump_fixtures --plo: %s\n", error.c_str());
    return 1;
  }
  write(dir, rep.file, json::to_json(rep.report));
  write(dir, "category_defs_plo1.json", json::to_json(category_defs("plo/1")));
  for (const EngineInfo& e : engines()) {
    if (e.id == "hu_postflop_omaha") {
      write(dir, "capabilities_omaha.json", json::to_json(e.caps));
      break;
    }
  }
  // Blueprint stub fixture with buckets + leaf feature fields.
  Status st;
  Job* bjob = job_create("hu_postflop_omaha_stub_blueprint", st);
  if (bjob) {
    const std::string bspot =
        R"({"schema":"gs.spot/2","game":{"variant":"plo4","bb":2,"chip_unit":1},)"
        R"("start":{"pot":100,"street":"turn","board":"Kh7d2c9s"},)"
        R"("seats":[{"id":"BB","stack":300,"range":"AA**,KK**,JT98"},{"id":"BTN","stack":300,"range":"AA**,QQ**,QJT9"}],)"
        R"("tree":{"kind":"sizes","syntax":"pio","add_allin_spr":0,"force_allin_spr":0,"merging":0,)"
        R"("raise_cap":[1,1,1],"cap_mode":"limit","sizes":{"turn":[{"seat":"BB","bet":"75,pot","raise":"pot"},{"seat":"BTN","bet":"75,pot","raise":"pot"}],)"
        R"("river":[{"seat":"BB","bet":"75,pot","raise":"pot"},{"seat":"BTN","bet":"75,pot","raise":"pot"}]}}})";
    EngineOptions bo;
    bo.engine_id = "hu_postflop_omaha_stub_blueprint";
    bjob->build(bspot, bo);
    if (wait_for(*bjob, JobState::kReady).state == JobState::kReady) {
      Solution* bsol = bjob->solution();
      HandTableQuery bq;
      bq.path = "-";
      bq.group_by = {"bucket"};
      bq.limit = 20;
      bq.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv) |
                  uint32_t(HandTableField::kEquity) | uint32_t(HandTableField::kBucket);
      write(dir, "query_hands_plo4_blueprint.json", json::to_json(bsol->query_hands(bq)));
      gs_api_solution_release(bsol);
    }
    gs_api_job_release(bjob);
  }
  return 0;
}
}  // namespace

int run(int argc, char** argv) {
  bool composed = false;
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--composed") composed = true;
    else if (std::string(argv[i]) == "--mccfr" && i + 1 < argc) return dump_mccfr(argv[i + 1]);
    else if (std::string(argv[i]) == "--plo" && i + 1 < argc) return dump_plo(argv[i + 1]);
    else args.emplace_back(argv[i]);
  }
  if (args.empty()) {
    std::fprintf(stderr, "usage: dump_fixtures [--composed] <out_dir> [engine_id]\n");
    return 2;
  }
  const std::string dir = args[0];
  const std::string engine = args.size() > 1 ? args[1] : "hu_postflop_fixtures";
  Status st;
  Job* job = job_create(engine, st);
  if (!job) {
    std::fprintf(stderr, "job_create: %s\n", st.message.c_str());
    return 1;
  }
  write(dir, "engines.json", json::to_json(engines()[0]));
  job->build("", {});
  Progress ready = wait_for(*job, JobState::kReady);
  write(dir, "progress_ready.json", json::to_json(ready));
  Solution* sol = job->solution();
  NodeQuery q;
  q.path = "-";
  q.fields = kStrategy | kReach;
  write(dir, "nav_root_ready.json", json::to_json(sol->navigate(q)));

  Targets t;
  t.target_metric = 0.3;
  t.max_iterations = 1000;
  job->go(t);
  constexpr uint32_t kRunningAt = 40;
  Progress running = job->progress(0);
  for (int i = 0; i < 200000 && running.iteration < kRunningAt; ++i) {
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    running = job->progress(0);
  }
  if (running.iteration != kRunningAt || running.state != JobState::kRunning) {
    std::fprintf(stderr, "dump_fixtures: missed the running snapshot (iteration %u, want %u)\n",
                 running.iteration, kRunningAt);
    job->stop();
    gs_api_job_release(job);
    return kMissedSnapshot;
  }
  write(dir, "progress_running.json", json::to_json(running));
  Progress fin = wait_for(*job, JobState::kFinished);
  write(dir, "progress_finished.json", json::to_json(fin));

  q.fields = kStrategy | kReach | kValues | kActionValues | kEquity;
  q.path = "-";
  write(dir, "nav_root.json", json::to_json(sol->navigate(q)));
  q.path = "X/B18";
  write(dir, "nav_X_B18.json", json::to_json(sol->navigate(q)));
  q.path = "X/B18/C/D8d";
  write(dir, "nav_X_B18_C_D8d.json", json::to_json(sol->navigate(q)));
  write(dir, "chance_X_B18_C.json", json::to_json(sol->chance("X/B18/C")));
  write(dir, "line_X_B18_C_D8d_X.json", json::to_json(sol->line("X/B18/C/D8d/X")));
  q.path = "X/B99";
  write(dir, "nav_error_not_found.json", json::to_json(sol->navigate(q)));
  // v0.2 (E6): kCategories at a turn node reached through an isomorphic card (categories in display suits).
  NodeQuery cq;
  cq.path = "X/B18/C/D8d";
  cq.fields = kStrategy | kReach | kCategories;
  write(dir, "v02_nav_categories_X_B18_C_D8d.json", json::to_json(sol->navigate(cq)));

  // v0.2 (gui_contracts.md §4.8): the category table, and E9's runouts / outline / kLineFreq answers. W1
  // composed these seeds from v0.1 queries (compose_v02.hpp, still E9's oracle in tests/api/test_api_e9.cpp);
  // E9's answers reproduce them byte for byte on this engine. --composed writes the compositions instead.
  write(dir, "category_defs.json", json::to_json(category_defs()));
  NodeQuery lq;
  lq.path = "X/B18/C/D8d/X";
  lq.fields = kStrategy | kReach | kLineFreq;
  if (composed) {
    write(dir, "v02_runouts_X_B18_C_Dstar_X.json",
          json::to_json(compose::runouts(*sol, "X/B18/C/D*/X", kStrategy | kValues | kEquity)));
    write(dir, "v02_outline_root_d3.json", json::to_json(compose::outline(*sol, "-", 3)));
    write(dir, "v02_nav_line_freq_X_B18_C_D8d_X.json", json::to_json(compose::navigate_with_line_freq(*sol, lq)));
  } else {
    write(dir, "v02_runouts_X_B18_C_Dstar_X.json",
          json::to_json(sol->runouts("X/B18/C/D*/X", kStrategy | kValues | kEquity)));
    write(dir, "v02_outline_root_d3.json", json::to_json(sol->outline("-", 3)));
    write(dir, "v02_nav_line_freq_X_B18_C_D8d_X.json", json::to_json(sol->navigate(lq)));
  }
  gs_api_solution_release(sol);
  gs_api_job_release(job);
  return 0;
}

int main(int argc, char** argv) {
  for (int attempt = 1;; ++attempt) {
    const int rc = run(argc, argv);
    if (rc != kMissedSnapshot) return rc;
    if (attempt == kSnapshotAttempts) return 1;
    std::fprintf(stderr, "dump_fixtures: rerunning (attempt %d of %d)\n", attempt + 1, kSnapshotAttempts);
  }
}
