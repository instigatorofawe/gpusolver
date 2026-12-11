// PL4v V9 (docs/design/pl4v.md §4): the clairvoyance fixture through the API engine hu_postflop_omaha. The spot
// JSON lists the fixture's hands explicitly; the job's exploitability equals OmahaSolver's on the fixture's own hand
// sets bit for bit, and the closed-form game value lies inside the job's best-response bracket.

#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>

#include "../plo_validation.hpp"
#include "../test_framework.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "nlohmann/json.hpp"
#include "spot/spot.hpp"

using json = nlohmann::json;
using namespace gs::api;

namespace {

struct JobHolder {
  Job* p = nullptr;
  ~JobHolder() {
    if (p) gs_api_job_release(p);
  }
};

std::string hands_text(const gs::HandSet& h) {
  std::string s;
  for (const gs::HoleCards& c : h.cards) {
    if (!s.empty()) s += ",";
    for (gs::Card x : c.cards()) s += gs::card_string(x);
  }
  return s;
}

Progress wait_state(Job& j, std::initializer_list<JobState> states, double sec = 120) {
  Progress p;
  const auto t0 = std::chrono::steady_clock::now();
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < sec) {
    p = j.progress(UINT64_MAX);
    for (JobState s : states)
      if (p.state == s) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return p;
}

const Metric* find(const MetricVec& m, const char* id) {
  for (const Metric& x : m)
    if (x.id == id) return &x;
  return nullptr;
}

}  // namespace

TEST(api_pl4v_clairvoyance_through_api) {
  using namespace gs::plo_valid;
  // v = 1/2 with every weight 1 (15 nut and 15 air hands), so the spot needs no range weights.
  const Clairvoyance g = make_clairvoyance(gs::Variant::kPlo4, 0, 100, 0.5);
  CHECK(std::fabs(g.v - 0.5) <= 1e-12);
  for (const auto& h : g.hands)
    for (float w : h.weights) CHECK(w == 1.0f);
  json s = json::parse(
      R"({"schema":"gs.spot/2","game":{"bb":2,"chip_unit":1,"variant":"plo4"},)"
      R"("start":{"pot":100,"street":"river","board":"AhKd8c5s2h"},)"
      R"("seats":[{"id":"BB","stack":1000},{"id":"BTN","stack":1000}],)"
      R"("tree":{"kind":"sizes","syntax":"pio","add_allin_spr":0,"force_allin_spr":0,"merging":0,)"
      R"("raise_cap":[1,1,1],"cap_mode":"limit",)"
      R"("sizes":{"river":[{"seat":"BB","bet":"pot","raise":""},{"seat":"BTN","bet":"","raise":""}]}}})");
  s["seats"][0]["range"] = hands_text(g.hands[0]);
  s["seats"][1]["range"] = hands_text(g.hands[1]);

  const gs::spot::CheckResult cr = gs::spot::check(s.dump());
  CHECK(cr.hu.has_value());
  if (!cr.hu) return;
  const std::array<gs::HandSet, 2> api_hands = gs::spot::omaha_hand_sets(*cr.hu);
  for (int p = 0; p < 2; ++p) CHECK(api_hands[size_t(p)].ids == g.hands[size_t(p)].ids);

  Status st;
  JobHolder job{job_create(gs::spot::kOmahaEngineId, st)};
  CHECK(job.p != nullptr);
  if (!job.p) return;
  EngineOptions o;
  o.engine_id = gs::spot::kOmahaEngineId;
  o.threads = 2;
  CHECK(job.p->build(s.dump(), o).ok());
  Progress pr = wait_state(*job.p, {JobState::kReady, JobState::kFailed});
  CHECK(pr.state == JobState::kReady);
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 4000;
  CHECK(job.p->go(t).ok());
  pr = wait_state(*job.p, {JobState::kFinished, JobState::kFailed, JobState::kStopped});
  CHECK(pr.state == JobState::kFinished);
  const Metric* pct = find(pr.metrics, "exploitability_pct");
  const Metric* mes0 = find(pr.metrics, "mes_seat0");
  const Metric* mes1 = find(pr.metrics, "mes_seat1");
  CHECK(pct && mes0 && mes1);
  if (!pct || !mes0 || !mes1) return;

  // The fixture's own solver, the same iteration count.
  const gs::ActionTree tree(cr.hu->tree);
  gs::OmahaSolverOptions so;
  so.num_threads = 1;
  gs::OmahaSolver direct(tree, g.board, g.hands, gs::Variant::kPlo4, so);
  direct.iterate(int(pct->at_iteration));
  const double want = direct.exploitability_pct();
  const double P = 100;
  std::printf("  API clairvoyance: %u iterations, exploitability %.8f%% pot (direct %.8f); closed-form value %.6f in "
              "[%.6f, %.6f]\n",
              pct->at_iteration, pct->value, want, g.value_bettor, P - mes1->value, mes0->value);
  CHECK(std::bit_cast<uint64_t>(pct->value) == std::bit_cast<uint64_t>(want));
  CHECK(pct->value <= 0.02);
  CHECK(g.value_bettor <= mes0->value + 1e-6 * P);
  CHECK(g.value_bettor >= P - mes1->value - 1e-6 * P);
  if (const Metric* ev0 = find(pr.metrics, "ev_seat0")) CHECK(std::fabs(ev0->value - g.value_bettor) <= 1e-4 * P);
}
