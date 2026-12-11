// MC12b through gs::api (docs/design/mc12b.md §4): Solution::head_to_head between live jobs and opened files (the
// gs.h2h/1 report, the same bits twice, A = A within the error, live and opened within the error), between a
// pushfold_exact solution and an nlhe_mccfr one of the same spot, and its refusals (another game, another kind of
// solution, bad queries).
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#include <nlohmann/json.hpp>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
using nlohmann::json;
using namespace gs::api;

namespace {

const fs::path kTables = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";

template <class T, void (*Release)(T*)>
struct Ref {
  T* p = nullptr;
  explicit Ref(T* x = nullptr) : p(x) {}
  Ref(const Ref&) = delete;
  ~Ref() {
    if (p) Release(p);
  }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};
using JobRef = Ref<Job, gs_api_job_release>;
using SolRef = Ref<Solution, gs_api_solution_release>;

Progress wait_for(Job& j, JobState s, double seconds = 300) {
  const auto t0 = std::chrono::steady_clock::now();
  Progress p;
  for (;;) {
    p = j.progress(0);
    if (p.state == s || p.state == JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > seconds) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

bool run_job(JobRef& job, const std::string& engine, const std::string& spot, const std::string& opts,
             uint32_t iterations) {
  Status cs;
  job.p = job_create(engine, cs);
  if (!job) return false;
  EngineOptions eo{engine, 2, Performance::kBalanced, opts};
  if (!job->build(spot, eo).ok()) return false;
  if (wait_for(*job.p, JobState::kReady).state != JobState::kReady) return false;
  Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  job->go(t);
  return wait_for(*job.p, JobState::kFinished).state == JobState::kFinished;
}

// MC11's tiny blueprint: heads-up 20 bb, the HU example's preflop rules, one bet size a street.
std::string tiny_spot(int stack_bb = 20) {
  std::ifstream f(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "hu_100bb_blueprint.ispot");
  json s = json::parse(f)["spot"];
  for (json& seat : s["seats"]) seat["stack"] = stack_bb * 100;
  json& e = s["tree"]["postflop"][0]["tree"];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : e["sizes"][st]) {
      r["bet"] = std::string(st) == "flop" ? "50" : "75";
      r["raise"] = "3x";
    }
  e["raise_cap"] = {1, 1, 1};
  return s.dump();
}
std::string opts(int seed, int buckets) {
  const std::string b = std::to_string(buckets);
  return R"({"mode":"deterministic","traversals_per_iteration":2048,"batch":128,"seed":)" + std::to_string(seed) +
         R"(,"abstraction":{"fingerprint":"synthetic:mod:)" + b + "," + b + "," + b + R"("},"buckets":{"flop":)" + b +
         R"(,"turn":)" + b + R"(,"river":)" + b + R"(},"value_deals":2048,"metric_deals":2048,"showdown":"dealt"})";
}

std::string pushfold_spot(int seats, double bb) {
  const std::vector<double> st(size_t(seats), bb);
  return gs::pushfold::pushfold_spot_json(gs::pushfold::pushfold_spot(seats, st, 0.0));
}

fs::path scratch(const std::string& name) {
  const fs::path d = fs::temp_directory_path() / "gpusolver_mc12b_tests";
  fs::create_directories(d);
  return d / name;
}

}  // namespace

// Two tiny blueprints (4 rounds over 8/8/8 buckets against 1 round over 4/4/4): live and opened, the report's shape,
// the same bits twice, A against itself within its error, live and opened within their errors, the refusals.
TEST(mc12b_api_head_to_head) {
  JobRef a, b;
  CHECK(run_job(a, "nlhe_mccfr", tiny_spot(), opts(5, 8), 4));
  CHECK(run_job(b, "nlhe_mccfr", tiny_spot(), opts(9, 4), 1));
  if (!a || !b) return;
  SolRef la(a->solution()), lb(b->solution());
  CHECK(bool(la) && bool(lb));
  if (!la || !lb) return;
  H2hQuery q;
  q.deals = 3000;
  q.threads = 3;
  const H2hReport r = la->head_to_head(*lb.p, q);
  CHECK(r.status.ok());
  if (!r.status.ok()) {
    std::fprintf(stderr, "  live head-to-head: %s\n", r.status.message.c_str());
    return;
  }
  const json j = json::parse(r.report_json);
  CHECK(j["schema"] == "gs.h2h/1" && j["a"]["engine"] == "nlhe_mccfr" && j["a"]["iteration"] == 4 &&
        j["b"]["iteration"] == 1);
  CHECK(j["a"]["abstraction"] == "synthetic:mod:8,8,8" && j["b"]["abstraction"] == "synthetic:mod:4,4,4");
  CHECK(j["seats"].size() == 2 && j["seats"][0]["seat"] == "BB" && j["seats"][1]["seat"] == "SB");
  CHECK_EQ(r.deals, int64_t(3000));
  CHECK_NEAR(j["value_mbb"].get<double>(), r.value_mbb, 1e-9);
  CHECK(std::abs(j["diff_z"].get<double>()) <= 4);
  CHECK(r.variance_factor > 1);
  std::printf("  live: A vs B %+.0f +- %.0f mbb (plain %+.0f +- %.0f), factor %.2f, diff z %+.2f, %.2f s\n", r.value_mbb,
              r.se_mbb, r.plain_mbb, r.plain_se_mbb, r.variance_factor, j["diff_z"].get<double>(), r.seconds);
  const H2hReport self = la->head_to_head(*la.p, q);
  CHECK(self.status.ok() && std::abs(self.value_mbb) <= 4 * self.se_mbb);
  std::printf("  live: A vs A %+.0f +- %.0f mbb\n", self.value_mbb, self.se_mbb);
  // Hero seats by id: A only as the big blind.
  H2hQuery h = q;
  h.hero_seats = "BB";
  const H2hReport hb = la->head_to_head(*lb.p, h);
  CHECK(hb.status.ok() && json::parse(hb.report_json)["seats"].size() == 1);
  CHECK_NEAR(json::parse(hb.report_json)["seats"][0]["value_mbb"].get<double>(), j["seats"][0]["value_mbb"].get<double>(),
             1e-9);  // the same rotation, the same streams
  h.hero_seats = "UTG";
  CHECK(la->head_to_head(*lb.p, h).status.code == Code::kInvalidArgument);
  H2hQuery bad = q;
  bad.deals = 0;
  CHECK(la->head_to_head(*lb.p, bad).status.code == Code::kInvalidArgument);
  bad = q;
  bad.preflop_boards = 4097;  // capped: each worker keeps that many boards
  CHECK(la->head_to_head(*lb.p, bad).status.code == Code::kInvalidArgument);

  // Opened files: the same bits twice, within the errors of the live result.
  const fs::path fa = scratch("a.gsol"), fb = scratch("b.gsol");
  CHECK(a->save(fa.string(), SaveMode::kStandard).status.ok());
  CHECK(b->save(fb.string(), SaveMode::kStandard).status.ok());
  Status st;
  SolRef oa(solution_open(fa.string(), kLoadBrowseOnly, st)), ob(solution_open(fb.string(), kLoadBrowseOnly, st));
  CHECK(bool(oa) && bool(ob));
  if (!oa || !ob) return;
  const H2hReport f1 = oa->head_to_head(*ob.p, q), f2 = oa->head_to_head(*ob.p, q);
  CHECK(f1.status.ok() && f2.status.ok());
  CHECK(f1.value_mbb == f2.value_mbb && f1.se_mbb == f2.se_mbb && f1.plain_mbb == f2.plain_mbb);
  CHECK(std::abs(f1.value_mbb - r.value_mbb) <= 3 * std::hypot(f1.se_mbb, r.se_mbb));
  std::printf("  opened: A vs B %+.0f +- %.0f mbb\n", f1.value_mbb, f1.se_mbb);
  // A live job against an opened file.
  CHECK(la->head_to_head(*ob.p, q).status.ok());

  // Another game: other stacks (kUnsupported, the difference named), another seat count.
  JobRef c;
  CHECK(run_job(c, "nlhe_mccfr", tiny_spot(25), opts(5, 8), 1));
  if (!c) return;
  SolRef lc(c->solution());
  const H2hReport x = la->head_to_head(*lc.p, q);
  CHECK(x.status.code == Code::kUnsupported);
  std::printf("  refused: %s\n", x.status.message.c_str());
}

// pushfold_exact against nlhe_mccfr on the same push/fold spot, live and opened; 3 seats work too.
TEST(mc12b_api_head_to_head_pushfold) {
  JobRef ex, es;
  CHECK(run_job(ex, "pushfold_exact", pushfold_spot(2, 10), R"({"tables_dir":")" + kTables.string() + "\"}", 200));
  CHECK(run_job(es, "nlhe_mccfr", pushfold_spot(2, 10),
                R"({"mode":"deterministic","traversals_per_iteration":256,"batch":64,"showdown":"dealt"})", 2));
  if (!ex || !es) return;
  SolRef a(ex->solution()), b(es->solution());
  H2hQuery q;
  q.deals = 20000;
  q.threads = 3;
  const H2hReport r = a->head_to_head(*b.p, q);
  CHECK(r.status.ok());
  if (!r.status.ok()) {
    std::fprintf(stderr, "  pushfold head-to-head: %s\n", r.status.message.c_str());
    return;
  }
  const json j = json::parse(r.report_json);
  CHECK(j["a"]["engine"] == "pushfold_exact" && j["b"]["engine"] == "nlhe_mccfr");
  CHECK(std::abs(j["diff_z"].get<double>()) <= 4);
  std::printf("  exact vs 2 ES iterations: %+.1f +- %.1f mbb (plain %+.1f +- %.1f), factor %.1f\n", r.value_mbb, r.se_mbb,
              r.plain_mbb, r.plain_se_mbb, r.variance_factor);
  CHECK(r.variance_factor >= 5);
  // An equilibrium loses nothing on average against anything (up to its NashConv and the error).
  CHECK(r.value_mbb >= -4 * r.se_mbb - 1);

  JobRef t3a, t3b;
  const std::string o3 = R"({"mode":"deterministic","traversals_per_iteration":256,"batch":64,"showdown":"dealt","seed":)";
  CHECK(run_job(t3a, "nlhe_mccfr", pushfold_spot(3, 10), o3 + "1}", 3));
  CHECK(run_job(t3b, "nlhe_mccfr", pushfold_spot(3, 10), o3 + "2}", 1));
  if (!t3a || !t3b) return;
  SolRef c(t3a->solution()), d(t3b->solution());
  q.deals = 3000;
  const H2hReport r3 = c->head_to_head(*d.p, q);
  CHECK(r3.status.ok() && json::parse(r3.report_json)["seats"].size() == 3);
  std::printf("  3 seats: %+.1f +- %.1f mbb, factor %.1f\n", r3.value_mbb, r3.se_mbb, r3.variance_factor);
  CHECK(a->head_to_head(*c.p, q).status.code == Code::kUnsupported);  // 2 and 3 seats
}
