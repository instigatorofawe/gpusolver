// PL6w latency (docs/design/pl6.md §10.4 W6): Solution::query_hands end to end on a solved full-range PLO4
// river (Th8h4s3c2h, 178,365 hands per seat; pot 100, stacks 300, bets 50% / pot, raise pot): the first query
// at a node (node data: reach, strategy, matchups, equity and EVs) and warm queries of the PL6 shapes, on the
// live job and on the same solution saved Standard and opened (values from the transient river solver).
//
//   plo_query_e2e [--iterations N] [--threads T] [--reps R] [--smoke]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/api/engine.hpp"

using namespace gs::api;

namespace {

double now_ms() {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

Progress wait_for(Job& j, std::initializer_list<JobState> states) {
  Progress p;
  for (;;) {
    p = j.progress(UINT64_MAX);
    for (JobState s : states)
      if (p.state == s) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

std::string spot(const char* r) {
  const std::string sz =
      R"({"seat":"BB","bet":"50,pot","raise":"pot"},{"seat":"BTN","bet":"50,pot","raise":"pot"})";
  return std::string(R"({"schema":"gs.spot/2","game":{"variant":"plo4","bb":2,"chip_unit":1},)") +
         R"("start":{"pot":100,"street":"river","board":"Th8h4s3c2h"},)" +
         R"("seats":[{"id":"BB","stack":300,"range":")" + r + R"("},{"id":"BTN","stack":300,"range":")" + r +
         R"("}],"tree":{"kind":"sizes","syntax":"pio","add_allin_spr":0,"force_allin_spr":0,"merging":0,)" +
         R"("raise_cap":[1,1,1],"cap_mode":"limit","sizes":{"river":[)" + sz + "]}}}";
}

constexpr uint32_t kAll = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv) |
                          uint32_t(HandTableField::kActionEv) | uint32_t(HandTableField::kEquity) |
                          uint32_t(HandTableField::kEqr);

HandTableQuery q(const std::string& path, StringVec g, const char* sort = "reach",
                 const std::string& within = "") {
  HandTableQuery x;
  x.path = path;
  x.group_by = std::move(g);
  x.sort_key = sort;
  x.within = within;
  x.fields = kAll;
  return x;
}

// First call, then the median of `reps` warm calls.
void run(Solution& s, const char* label, const HandTableQuery& x, int reps) {
  double t0 = now_ms();
  const HandTablePage p = s.query_hands(x);
  const double first = now_ms() - t0;
  std::vector<double> t;
  for (int r = 0; r < reps; ++r) {
    t0 = now_ms();
    (void)s.query_hands(x);
    t.push_back(now_ms() - t0);
  }
  std::sort(t.begin(), t.end());
  std::printf("  %-44s %9.2f %9.2f  rows %llu  %s\n", label, first, t[t.size() / 2],
              (unsigned long long)p.total_rows, p.status.ok() ? "" : p.status.message.c_str());
}

void suite(Solution& s, const char* name, const std::string& child, int reps) {
  std::printf("%s (ms: first, warm median)\n", name);
  run(s, "root: made, all fields (cold node data)", q("-", {"made"}), reps);
  const HandTablePage top = s.query_hands(q("-", {"made"}));
  run(s, "root: iso, top 200 by reach", q("-", {"iso"}), reps);
  run(s, "root: hand, top 200 by EV", q("-", {"hand"}, "ev"), reps);
  if (!top.rows.empty())
    run(s, "root: draw within the largest made row", q("-", {"draw"}, "reach", top.rows[0].key), reps);
  run(s, "root: iso_board by EV", q("-", {"iso_board"}, "ev"), reps);
  run(s, ("child " + child + ": made, all fields (cold)").c_str(), q(child, {"made"}), reps);
  std::printf("  memory_bytes %.1f MB\n", double(s.memory_bytes()) / 1e6);
}

}  // namespace

int main(int argc, char** argv) {
  int iterations = 50, threads = 8, reps = 5;
  bool smoke = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--iterations" && i + 1 < argc)
      iterations = std::atoi(argv[++i]);
    else if (a == "--threads" && i + 1 < argc)
      threads = std::atoi(argv[++i]);
    else if (a == "--reps" && i + 1 < argc)
      reps = std::max(1, std::atoi(argv[++i]));
    else if (a == "--smoke")
      smoke = true;
    else {
      std::fprintf(stderr, "usage: plo_query_e2e [--iterations N] [--threads T] [--reps R] [--smoke]\n");
      return 2;
    }
  }
  if (smoke) iterations = 5, reps = 1, threads = 2;
  Status st;
  Job* job = job_create("hu_postflop_omaha", st);
  if (!job) return 1;
  EngineOptions o;
  o.engine_id = "hu_postflop_omaha";
  o.threads = threads;
  double t0 = now_ms();
  job->build(spot(smoke ? "AA**,KK**" : "****"), o);
  if (wait_for(*job, {JobState::kReady, JobState::kFailed}).state != JobState::kReady) {
    std::fprintf(stderr, "build failed: %s\n", job->progress(0).error.message.c_str());
    return 1;
  }
  Targets t;
  t.target_metric = 0;
  t.max_iterations = uint32_t(iterations);
  job->go(t);
  const Progress p = wait_for(*job, {JobState::kFinished, JobState::kFailed, JobState::kStopped});
  std::printf("solved %u iterations in %.1f s (%d threads)\n", p.iteration, (now_ms() - t0) / 1e3, threads);
  Solution* live = job->solution();
  NodeQuery nq;
  nq.path = "-";
  nq.fields = kStrategy;
  const std::string child = live->node(nq).header.actions.at(0).token;
  suite(*live, "live job", child, reps);
  // A name of this run's own: concurrent runs (ctest -j, other worktrees on a shared machine) share the temp
  // directory.
  const std::string file =
      (std::filesystem::temp_directory_path() /
       ("plo_query_e2e_" + std::to_string(std::random_device{}()) + "_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".isol"))
          .string();
  if (!job->save(file, SaveMode::kStandard).status.ok()) return 1;
  Solution* opened = solution_open(file, kLoadDefault, st);
  if (!opened) return 1;
  suite(*opened, "opened Standard file (transient river solver)", child, reps);
  gs_api_solution_release(opened);
  gs_api_solution_release(live);
  gs_api_job_release(job);
  std::filesystem::remove(file);
  return 0;
}
