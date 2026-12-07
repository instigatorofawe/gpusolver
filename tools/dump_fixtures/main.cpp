// dump_fixtures: runs a spot through gs::api and writes the C7 fixtures (tests/fixtures/api) as JSON, with
// the v0.2 seeds of W1 (category_defs.json, v02_*.json; gui_contracts.md §4.8).
//   dump_fixtures [--composed] <out_dir> [engine_id]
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

#include "api_json.hpp"
#include "compose_v02.hpp"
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
}  // namespace

int main(int argc, char** argv) {
  bool composed = false;
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--composed") composed = true;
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
    std::fprintf(stderr, "dump_fixtures: missed the running snapshot (iteration %u, want %u); rerun\n",
                 running.iteration, kRunningAt);
    return 1;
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
