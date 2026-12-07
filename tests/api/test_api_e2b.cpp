// E2b (gui.md §4, §3.6; gui_contracts.md §4.10):
//   - kMatchups and "real" action frequency vs an independent brute-force reach x matchups computation on S1/S2
//     (and through isomorphic cards, Navigator fallback without EvaluatorValueSource, and StubBackend);
//   - EQR fields (NodeView::eqr, NodeView::seat_eqr) finite, NaN-free, consistent with seat_eqr and pot
//     conservation, gated cleanly on kValues | kEquity;
//   - automatic in-run value refresh bounded under a fake clock, respecting max_time_share, JobCore's
//     measure_budget, G-QoS deferral rules, and CheckSchedule's predicted check crossing on S1.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/combos.hpp"
#include "nav/navigator.hpp"
#include "session/hu_backend.hpp"
#include "session/job_core.hpp"
#include "session/value_refresh.hpp"

using namespace gs;

namespace {

// S1 (river, pfs-ref S1: SRP ranges on QsJh2h8d3c, 33% / 75% pot bets, 3x raises).
const char* kS1Spot =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":900},{"id":"BTN","role":"IP","stack":900}],)"
    R"("start":{"street":"river","board":"QsJh2h8d3c","pot":200},)"
    R"("ranges":{"BB":"99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s",)"
    R"("BTN":"22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s"},)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"river":[{"seat":"BB","bet":"33,75","raise":"3x"},)"
    R"({"seat":"BTN","bet":"33,75","raise":"3x"}]}}})";

// S2 (turn, QsJh2h8d, pot 120, stacks 940; 75% / 3x on turn, 75% on river).
const char* kS2Spot =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":940},{"id":"BTN","role":"IP","stack":940}],)"
    R"("start":{"street":"turn","board":"QsJh2h8d","pot":120},)"
    R"("ranges":{"BB":"99-22,AJs-A2s,KJs-K9s,QJs-Q9s,J9s+,T8s+,97s+,86s+,75s+,64s+,54s,AJo,KJo,QJo",)"
    R"("BTN":"AA-22,AKs-A2s,KQs-KTs,QJs-QTs,JTs,T9s,98s,87s,76s,65s,AKo-ATo,KQo,KJo,QJo"},)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"turn":[{"seat":"BB","bet":"75","raise":"3x"},)"
    R"({"seat":"BTN","bet":"75","raise":"3x"}],"river":[{"seat":"BB","bet":"75","raise":""},)"
    R"({"seat":"BTN","bet":"75","raise":""}]}}})";

// Small two-tone flop spot with clubs/diamonds isomorphism (8c <-> 8d).
const char* kIsoFlopSpot =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":80},{"id":"BTN","role":"IP","stack":80}],)"
    R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
    R"("ranges":{"BB":"AA,KK,KQs,JTs,T9s,A5s","BTN":"QQ,JJ,AKs,98s,KJs,AK"},)"
    R"("tree":{"kind":"sizes","sizes":{"flop":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}],)"
    R"("turn":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}],)"
    R"("river":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}]}}})";

// S1's exploitability (% pot) after 1..80 iterations (same trajectory as test_session.cpp).
constexpr double kS1Exploit[81] = {0,
    76.9587, 91.4656, 54.0509, 42.6531, 43.2673, 12.9061, 11.6185, 9.1817, 12.6764, 13.7022,
    6.9611, 6.3436, 5.2730, 7.7171, 5.9121, 5.3598, 5.5974, 4.7630, 5.3358, 7.3511,
    6.3139, 5.5403, 4.9763, 4.6974, 6.2761, 4.5471, 3.1271, 3.1881, 3.1803, 2.7260,
    3.0307, 2.5984, 2.2951, 2.0416, 1.8308, 1.3265, 1.3226, 1.3360, 1.3159, 1.3065,
    1.1577, 1.0042, 0.9269, 0.9375, 0.9720, 0.9731, 0.8805, 0.7811, 0.7375, 0.7189,
    0.7041, 0.6398, 0.6909, 0.7000, 0.5947, 0.5473, 0.5237, 0.5494, 0.5095, 0.5845,
    0.5807, 0.5262, 0.4516, 0.4306, 3.6940, 4.7540, 2.7904, 1.8329, 1.5092, 1.2181,
    0.7145, 0.6966, 0.8522, 0.6914, 0.5624, 0.6321, 0.6023, 0.4569, 0.4111, 0.3587};

std::unique_ptr<session::HuBackend> build_hu(const char* spot_json, int iterations, bool iso = true) {
  auto b = std::make_unique<session::HuBackend>();
  session::BuildRequest req;
  req.spot_json = spot_json;
  req.options.threads = 2;
  req.options.engine_json = std::string(R"({"backend":"cpu","isomorphism":)") + (iso ? "true}" : "false}");
  b->build(req, [](const std::string&) {}, [](const std::string&) {});
  if (iterations > 0) b->iterate(uint32_t(iterations));
  return b;
}

// Independent O(N^2) brute-force reach x matchups computation directly over card-disjoint 1326 combo pairs.
struct BruteForceMatchups {
  std::array<std::vector<double>, 2> matchups;
  std::vector<double> action_freq_real;
  double joint_mass = 0;
};

BruteForceMatchups brute_force_real_freq(const api::NodeView& v) {
  BruteForceMatchups out;
  constexpr size_t C = size_t(api::kNumCombos);
  CardMask bm = 0;
  for (int32_t c : v.header.board) bm |= card_bit(Card(c));

  std::array<std::vector<int>, 2> active;
  for (int s = 0; s < 2; ++s) {
    out.matchups[size_t(s)].assign(C, 0.0);
    for (size_t c = 0; c < C; ++c) {
      if (overlaps(combo_mask(int(c)), bm)) continue;
      if (v.reach[size_t(s) * C + c] > 0.f) active[size_t(s)].push_back(int(c));
    }
  }
  for (int s = 0; s < 2; ++s) {
    const int o = 1 - s;
    for (size_t c = 0; c < C; ++c) {
      const CardMask cm = combo_mask(int(c));
      if (overlaps(cm, bm)) continue;
      double sum = 0;
      for (int d : active[size_t(o)])
        if (!overlaps(cm, combo_mask(d))) sum += double(v.reach[size_t(o) * C + size_t(d)]);
      out.matchups[size_t(s)][c] = sum;
    }
  }

  if (v.header.kind == api::NodeKind::kDecision) {
    const int actor = v.header.actor;
    const size_t A = v.header.actions.size();
    std::vector<double> num(A, 0.0);
    double den = 0;
    for (int c : active[size_t(actor)]) {
      const double rc = double(v.reach[size_t(actor) * C + size_t(c)]);
      const CardMask cm = combo_mask(c);
      for (int d : active[size_t(1 - actor)]) {
        if (overlaps(cm, combo_mask(d))) continue;
        const double pair_w = rc * double(v.reach[size_t(1 - actor) * C + size_t(d)]);
        den += pair_w;
        for (size_t a = 0; a < A; ++a) num[a] += pair_w * double(v.strategy[a * C + size_t(c)]);
      }
    }
    out.joint_mass = den;
    out.action_freq_real.resize(A, 0.0);
    for (size_t a = 0; a < A; ++a) out.action_freq_real[a] = den > 0 ? num[a] / den : 0.0;
  }
  return out;
}

void verify_real_freq_node(session::HuBackend& b, const std::string& path, bool& saw_diff_from_combo,
                           double match_tol = 1e-4, double freq_tol = 1e-6) {
  api::NodeQuery q;
  q.path = path;
  q.fields = api::kStrategy | api::kReach | api::kValues | api::kActionValues | api::kEquity | api::kMatchups;
  const api::NodeView v = b.node(q);
  CHECK(v.status.ok());
  if (!v.status.ok()) return;

  constexpr size_t C = size_t(api::kNumCombos);
  CHECK_EQ(v.matchups.size(), 2 * C);
  const BruteForceMatchups bf = brute_force_real_freq(v);

  CardMask bm = 0;
  for (int32_t c : v.header.board) bm |= card_bit(Card(c));
  for (int s = 0; s < 2; ++s) {
    for (size_t c = 0; c < C; ++c) {
      const size_t idx = size_t(s) * C + c;
      if (overlaps(combo_mask(int(c)), bm)) {
        CHECK_EQ(v.matchups[idx], 0.f);
        continue;
      }
      if (v.present[idx]) CHECK_NEAR(v.matchups[idx], bf.matchups[size_t(s)][c], match_tol);
    }
  }

  if (v.header.kind == api::NodeKind::kDecision) {
    const size_t A = v.header.actions.size();
    CHECK_EQ(v.action_freq_real.size(), A);
    double rsum = 0, ev_recomb = 0;
    for (size_t a = 0; a < A; ++a) {
      CHECK_NEAR(v.action_freq_real[a], bf.action_freq_real[a], freq_tol);
      rsum += v.action_freq_real[a];
      if (!v.action_ev_avg.empty()) ev_recomb += v.action_freq_real[a] * v.action_ev_avg[a];
      if (std::fabs(v.action_freq_real[a] - v.action_freq[a]) > 1e-4) saw_diff_from_combo = true;
    }
    if (bf.joint_mass > 0) {
      CHECK_NEAR(rsum, 1.0, 1e-6);
      if (!v.seat_ev.empty() && !v.action_ev_avg.empty())
        CHECK_NEAR(ev_recomb, v.seat_ev[size_t(v.header.actor)], 1e-3 * double(v.header.pot));
    }
  }

  // Omitting kMatchups leaves v.matchups empty while action_freq_real stays populated at decisions.
  api::NodeQuery q_no_m = q;
  q_no_m.fields = api::kStrategy | api::kReach;
  const api::NodeView v2 = b.node(q_no_m);
  CHECK(v2.status.ok());
  CHECK(v2.matchups.empty());
  CHECK(v2.action_freq_real == v.action_freq_real);
}

void verify_eqr_node(const api::NodeView& v, double combo_tol = 1e-4, double seat_tol = 1e-3) {
  constexpr size_t C = size_t(api::kNumCombos);
  const double pot = double(v.header.pot);
  CHECK(pot > 0);
  CHECK_EQ(v.ev.size(), 2 * C);
  CHECK_EQ(v.equity.size(), 2 * C);
  CHECK_EQ(v.eqr.size(), 2 * C);
  CHECK_EQ(v.seat_ev.size(), size_t(2));
  CHECK_EQ(v.seat_equity.size(), size_t(2));
  CHECK_EQ(v.seat_eqr.size(), size_t(2));

  for (size_t i = 0; i < 2 * C; ++i) {
    CHECK(std::isfinite(v.eqr[i]));
    if (v.equity[i] > 0.f) {
      const double want = double(v.ev[i]) / (double(v.equity[i]) * pot);
      // Float division on tiny equities magnifies rounding proportionally to 1 / equity.
      const double tol = std::max(combo_tol, 1e-5 * std::fabs(want));
      CHECK_NEAR(v.eqr[i], want, tol);
    } else {
      CHECK_EQ(v.eqr[i], 0.f);
    }
  }

  for (int s = 0; s < 2; ++s) {
    CHECK(std::isfinite(v.seat_eqr[size_t(s)]));
    const double want =
        v.seat_equity[size_t(s)] > 0 ? v.seat_ev[size_t(s)] / (v.seat_equity[size_t(s)] * pot) : 0.0;
    CHECK_NEAR(v.seat_eqr[size_t(s)], want, 1e-9);
    // Consistency between per-combo eqr and seat_eqr: reconstructing EV from eqr * equity * pot (plus any
    // zero-equity bluff combos whose eqr is 0 by definition) over reach * matchups reproduces seat_eqr.
    if (v.reach.size() == 2 * C && v.matchups.size() == 2 * C) {
      double w_eq = 0, w_ev = 0;
      for (size_t c = 0; c < C; ++c) {
        const size_t i = size_t(s) * C + c;
        if (!v.present[i]) continue;
        const double w = double(v.reach[i]) * double(v.matchups[i]);
        if (w <= 0) continue;
        w_eq += w * double(v.equity[i]);
        w_ev += w * (v.equity[i] > 0.f ? double(v.eqr[i]) * double(v.equity[i]) * pot : double(v.ev[i]));
      }
      if (w_eq > 0) CHECK_NEAR(w_ev / (w_eq * pot), v.seat_eqr[size_t(s)], seat_tol);
    }
  }
  // Zero-rake pot conservation in EQR form: sum_s seat_equity[s] * seat_eqr[s] == 1.
  if (v.seat_ev[0] + v.seat_ev[1] > 0) {
    const double eqr_sum = v.seat_equity[0] * v.seat_eqr[0] + v.seat_equity[1] * v.seat_eqr[1];
    CHECK_NEAR(eqr_sum, 1.0, 1e-3);
  }
}

// Deterministic fake-clock backend for testing JobCore automatic value refresh without sleeping.
struct FakeClock {
  std::atomic<double> now{0.0};
  double read() const { return now.load(std::memory_order_acquire); }
  void advance(double dt) {
    double cur = now.load(std::memory_order_relaxed);
    while (!now.compare_exchange_weak(cur, cur + dt, std::memory_order_acq_rel)) {}
  }
};

struct PassRecord {
  uint32_t iteration = 0;
  double time_s = 0;
  bool same_iter_as_measure = false;
};

struct FakeStats {
  std::vector<PassRecord> passes;
  uint32_t measures = 0;
  double total_iter_s = 0;
  double total_measure_s = 0;
  double total_pass_s = 0;
};

class FakeClockBackend final : public session::SolveBackend {
 public:
  FakeClockBackend(FakeClock& clk, FakeStats& stats, double iter_s, double br_s, double pass_s,
                   const double* trajectory = nullptr, uint32_t traj_len = 0)
      : clk_(clk),
        stats_(stats),
        iter_s_(iter_s),
        br_s_(br_s),
        pass_s_(pass_s),
        traj_(trajectory),
        traj_len_(traj_len) {}

  void build(const session::BuildRequest&, const PhaseFn&, const LogFn&) override {}
  std::string backend_name() const override { return "fake"; }
  uint64_t memory_bytes() const override { return 0; }
  api::Capabilities capabilities() const override { return {}; }
  std::string spot_json() const override { return "{}"; }
  std::string provenance_json() const override { return "{}"; }
  void set_performance(api::Performance, int32_t) override {}
  int32_t threads() const override { return 1; }
  void iterate(uint32_t n) override {
    const double dt = double(n) * iter_s_;
    clk_.advance(dt);
    stats_.total_iter_s += dt;
    it_ += n;
  }
  uint32_t iteration() const override { return it_; }
  api::MetricVec measure() override {
    clk_.advance(br_s_);
    stats_.total_measure_s += br_s_;
    ++stats_.measures;
    last_measure_it_ = it_;
    double val = 25.0 * std::pow(double(it_) + 1.0, -0.5);
    if (traj_ && it_ < traj_len_) val = traj_[it_];
    return {{"exploitability_pct", val, it_}};
  }
  std::string primary_metric() const override { return "exploitability_pct"; }
  void value_pass() override {
    clk_.advance(pass_s_);
    stats_.total_pass_s += pass_s_;
    vit_ = it_;
    stats_.passes.push_back({it_, clk_.read(), it_ == last_measure_it_});
  }
  uint32_t values_iteration() const override { return vit_; }
  session::PathResolution resolve(const std::string&) override { return {}; }
  api::NavResult navigate(const api::NodeQuery&) override { return {}; }
  api::LineResult line(const std::string&) override { return {}; }
  api::NodeView node(const api::NodeQuery&) override { return {}; }
  api::ChanceView chance(const std::string&) override { return {}; }
  std::string canonical_path(const std::string&, api::Status&) override { return {}; }
  api::SaveResult save(const std::string&, api::SaveMode, const session::SaveContext&) override { return {}; }

 private:
  FakeClock& clk_;
  FakeStats& stats_;
  double iter_s_, br_s_, pass_s_;
  const double* traj_;
  uint32_t traj_len_;
  uint32_t it_ = 0, vit_ = 0, last_measure_it_ = UINT32_MAX;
};

bool wait_core_state(session::JobCore& core, api::JobState want, int timeout_ms = 5000) {
  for (int i = 0; i < timeout_ms; ++i) {
    const auto s = core.progress(UINT64_MAX).state;
    if (s == want || s == api::JobState::kFailed) return s == want;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return core.progress(UINT64_MAX).state == want;
}

template <class T, void (*Release)(T*)>
struct ApiRef {
  T* p = nullptr;
  explicit ApiRef(T* x = nullptr) : p(x) {}
  ApiRef(const ApiRef&) = delete;
  ~ApiRef() {
    if (p) Release(p);
  }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};
using JobRef = ApiRef<api::Job, gs_api_job_release>;
using SolRef = ApiRef<api::Solution, gs_api_solution_release>;

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// 1. Real frequency (kMatchups / action_freq_real) vs brute-force reach x matchups on S1 and S2
// ---------------------------------------------------------------------------------------------------------
TEST(api_e2b_real_freq_s1_brute_force) {
  auto b = build_hu(kS1Spot, 25, true);
  // kMatchups works even before any value pass has run (matchups depend only on reach).
  {
    api::NodeQuery q;
    q.path = "-";
    q.fields = api::kStrategy | api::kReach | api::kMatchups;
    const api::NodeView pre = b->node(q);
    CHECK(pre.status.ok());
    CHECK_EQ(pre.matchups.size(), size_t(2 * api::kNumCombos));
    CHECK(pre.ev.empty());
    CHECK(!pre.action_freq_real.empty());
  }
  b->value_pass();

  // Check root and multiple inner decision nodes on S1 (facing bet, check-bet, raise).
  const api::NodeView root = b->node({"-", api::kStrategy | api::kReach});
  CHECK(root.status.ok() && root.header.actions.size() >= 2);
  const std::string bet = root.header.actions[1].token;  // B66 (33% of 200)
  bool saw_diff = false;
  for (const std::string& p : {std::string("-"), std::string("X"), bet, "X/" + bet}) {
    verify_real_freq_node(*b, p, saw_diff);
  }
  CHECK(saw_diff);  // card removal makes real frequency genuinely differ from combo frequency on S1
}

TEST(api_e2b_real_freq_s2_brute_force) {
  auto b = build_hu(kS2Spot, 12, true);
  b->value_pass();
  const api::NodeView root = b->node({"-", api::kStrategy | api::kReach});
  CHECK(root.status.ok() && root.header.actions.size() >= 2);
  const std::string bet = root.header.actions[1].token;  // B90 (75% of 120)
  bool saw_diff = false;
  for (const std::string& p :
       {std::string("-"), std::string("X"), bet, std::string("X/X/D3c"), std::string("X/X/DAs"),
        std::string("X/X/D3c/X"), bet + "/C/D9c"}) {
    verify_real_freq_node(*b, p, saw_diff);
  }
  CHECK(saw_diff);

  // Isomorphic card path on two-tone flop (8c <-> 8d): real frequency & matchups agree with brute force.
  auto iso = build_hu(kIsoFlopSpot, 15, true);
  iso->value_pass();
  const std::string solved = iso->solver().find("X/X/D8c") ? "X/X/D8c" : "X/X/D8d";
  const std::string other = solved == "X/X/D8c" ? "X/X/D8d" : "X/X/D8c";
  bool iso_diff = false;
  // On the isomorphic card, display reach vs solved-instance matchups agree within float symmetry drift (~5e-3).
  verify_real_freq_node(*iso, solved, iso_diff, 1e-4, 1e-6);
  verify_real_freq_node(*iso, other, iso_diff, 5e-3, 1e-6);

  // Navigator fallback path (RootValueSource and no ValueSource): kMatchups still fills v.matchups identically.
  {
    nav::SpotMeta meta;
    meta.seats[0] = {"BB", "OOP", 900, 100};
    meta.seats[1] = {"BTN", "IP", 900, 100};
    nav::Navigator nav(b->solver(), b->spot().board, true, meta);
    api::NodeQuery q;
    q.path = "-";
    q.fields = api::kStrategy | api::kReach | api::kMatchups;
    const api::NodeView no_src = nav.node(q, b->iteration());
    const api::NodeView hu = b->node(q);
    CHECK(no_src.status.ok() && hu.status.ok());
    CHECK_EQ(no_src.matchups.size(), size_t(2 * api::kNumCombos));
    for (size_t i = 0; i < no_src.matchups.size(); ++i) CHECK_NEAR(no_src.matchups[i], hu.matchups[i], 1e-4);
    for (size_t a = 0; a < hu.action_freq_real.size(); ++a)
      CHECK_NEAR(no_src.action_freq_real[a], hu.action_freq_real[a], 1e-9);
  }

  // StubBackend honors kMatchups too (used by MockEngine / UI tests).
  {
    api::Status st;
    JobRef job(api::job_create("hu_postflop_stub", st));
    CHECK(st.ok() && bool(job));
    CHECK(job->build("", {}).ok());
    for (int i = 0; i < 5000 && job->progress(UINT64_MAX).state != api::JobState::kReady; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    SolRef sol(job->solution());
    CHECK(bool(sol));
    api::NodeQuery q;
    q.path = "-";
    q.fields = api::kStrategy | api::kReach | api::kMatchups;
    const api::NodeView v = sol->node(q);
    CHECK(v.status.ok());
    CHECK_EQ(v.matchups.size(), size_t(2 * api::kNumCombos));
    const BruteForceMatchups bf = brute_force_real_freq(v);
    for (int s = 0; s < 2; ++s)
      for (size_t c = 0; c < size_t(api::kNumCombos); ++c) {
        const size_t i = size_t(s) * size_t(api::kNumCombos) + c;
        if (v.present[i]) CHECK_NEAR(v.matchups[i], bf.matchups[size_t(s)][c], 1e-4);
      }
    for (size_t a = 0; a < v.action_freq_real.size(); ++a)
      CHECK_NEAR(v.action_freq_real[a], bf.action_freq_real[a], 1e-6);
    job->close();
  }
}

// ---------------------------------------------------------------------------------------------------------
// 2. EQR fields (NodeView::eqr, NodeView::seat_eqr) consistency and gating
// ---------------------------------------------------------------------------------------------------------
TEST(api_e2b_eqr_fields_and_consistency) {
  // S1 river: includes zero-equity river combos (must give eqr == 0, never NaN/Inf).
  auto s1 = build_hu(kS1Spot, 25, true);
  // Before value pass: kValues | kEquity leaves eqr and seat_eqr empty while filling equity.
  {
    api::NodeQuery q;
    q.path = "-";
    q.fields = api::kValues | api::kEquity | api::kReach | api::kMatchups;
    q.allow_stale_values = true;
    const api::NodeView pre = s1->node(q);
    CHECK(pre.status.ok());
    CHECK(pre.ev.empty() && pre.eqr.empty() && pre.seat_ev.empty() && pre.seat_eqr.empty());
    CHECK_EQ(pre.equity.size(), size_t(2 * api::kNumCombos));
    CHECK_EQ(pre.seat_equity.size(), size_t(2));
  }
  s1->value_pass();
  for (const char* p : {"-", "X", "B66", "X/B66", "X/B66/F"}) {
    api::NodeQuery q;
    q.path = p;
    q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity | api::kMatchups;
    const api::NodeView v = s1->node(q);
    CHECK(v.status.ok());
    verify_eqr_node(v);
    if (v.header.kind != api::NodeKind::kDecision) CHECK(v.action_freq_real.empty());
  }

  // Zero-equity river combo (4c5c vs AA on QsJh2h8d3c has 0% showdown equity, can still bluff for EV > 0):
  // eqr must be cleanly 0 (NaN/Inf-free) while seat_eqr stays exact.
  {
    const char* kZeroEqRiver =
        R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
        R"("players":[{"id":"BB","role":"OOP","stack":100},{"id":"BTN","role":"IP","stack":100}],)"
        R"("start":{"street":"river","board":"QsJh2h8d3c","pot":100},)"
        R"("ranges":{"BB":"5c4c,AcAs","BTN":"KcKs,AdAh"},)"
        R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"river":[{"seat":"BB","bet":"75","raise":""},)"
        R"({"seat":"BTN","bet":"75","raise":""}]}}})";
    auto z = build_hu(kZeroEqRiver, 20, true);
    z->value_pass();
    api::NodeQuery q;
    q.path = "-";
    q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity | api::kMatchups;
    const api::NodeView v = z->node(q);
    CHECK(v.status.ok());
    verify_eqr_node(v);
    bool saw_zero_eq_present = false;
    for (size_t i = 0; i < v.eqr.size(); ++i)
      if (v.present[i] && v.equity[i] == 0.f) {
        saw_zero_eq_present = true;
        CHECK_EQ(v.eqr[i], 0.f);
      }
    CHECK(saw_zero_eq_present);
  }

  // S2 turn (turn decisions, chance node, and river nodes).
  auto s2 = build_hu(kS2Spot, 12, true);
  s2->value_pass();
  for (const char* p : {"-", "X", "B90", "X/X", "X/X/D3c", "X/X/DAs/X"}) {
    api::NodeQuery q;
    q.path = p;
    q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity | api::kMatchups;
    const api::NodeView v = s2->node(q);
    CHECK(v.status.ok());
    verify_eqr_node(v);
    if (v.header.kind != api::NodeKind::kDecision) CHECK(v.action_freq_real.empty());
  }

  // Isomorphic flop/turn path: EQR and seat_eqr agree across the suit swap.
  auto iso = build_hu(kIsoFlopSpot, 15, true);
  iso->value_pass();
  const std::string solved = iso->solver().find("X/X/D8c") ? "X/X/D8c" : "X/X/D8d";
  const std::string other = solved == "X/X/D8c" ? "X/X/D8d" : "X/X/D8c";
  {
    api::NodeQuery q;
    q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity | api::kMatchups;
    q.path = solved;
    const api::NodeView vs = iso->node(q);
    q.path = other;
    const api::NodeView vo = iso->node(q);
    CHECK(vs.status.ok() && vo.status.ok());
    verify_eqr_node(vs, 1e-4, 2e-3);
    verify_eqr_node(vo, 1e-4, 5e-3);
    for (int s = 0; s < 2; ++s) CHECK_NEAR(vs.seat_eqr[size_t(s)], vo.seat_eqr[size_t(s)], 1e-9);
  }

  // Navigator + RootValueSource: EQR gated strictly on BOTH kValues and kEquity (consistent with HuBackend).
  {
    nav::SpotMeta meta;
    meta.seats[0] = {"BB", "OOP", 900, 100};
    meta.seats[1] = {"BTN", "IP", 900, 100};
    nav::Navigator nav(s1->solver(), s1->spot().board, true, meta);
    nav::RootValueSource rvs(s1->solver());
    rvs.refresh();
    nav.set_value_source(&rvs);

    api::NodeQuery q;
    q.path = "-";
    q.fields = api::kReach | api::kValues | api::kEquity | api::kMatchups;
    const api::NodeView both = nav.node(q, s1->iteration());
    CHECK(both.status.ok());
    verify_eqr_node(both);

    q.fields = api::kValues;  // without kEquity -> eqr and seat_eqr must stay empty
    const api::NodeView val_only = nav.node(q, s1->iteration());
    CHECK(val_only.status.ok());
    CHECK(!val_only.ev.empty() && !val_only.seat_ev.empty());
    CHECK(val_only.equity.empty() && val_only.seat_equity.empty());
    CHECK(val_only.eqr.empty() && val_only.seat_eqr.empty());
  }
}

// ---------------------------------------------------------------------------------------------------------
// 3. ValueRefreshSchedule pure unit tests (time trigger, iteration trigger, budget, measure_budget, guards)
// ---------------------------------------------------------------------------------------------------------
TEST(api_e2b_value_refresh_schedule_unit) {
  // Option validation.
  CHECK(session::validate_value_refresh({}).ok());
  {
    api::ValueRefreshOptions bad;
    bad.min_interval_s = -1.0;
    CHECK(session::validate_value_refresh(bad).code == api::Code::kInvalidArgument);
    bad = {};
    bad.min_iteration_fraction = std::numeric_limits<double>::quiet_NaN();
    CHECK(session::validate_value_refresh(bad).code == api::Code::kInvalidArgument);
    bad = {};
    bad.max_time_share = 1.5;
    CHECK(session::validate_value_refresh(bad).code == api::Code::kInvalidArgument);
    bad = {};
    bad.max_time_share = -0.01;
    CHECK(session::validate_value_refresh(bad).code == api::Code::kInvalidArgument);
  }

  // Disabled never triggers.
  {
    session::ValueRefreshSchedule sch;
    sch.record_solve(100.0);
    CHECK(!sch.should_refresh(100, 0, 100.0, 0.10, false, false, false));
  }

  // Pure time trigger (min_interval_s = 10, iteration trigger off) with 10% budget.
  {
    session::ValueRefreshSchedule sch;
    api::ValueRefreshOptions o;
    o.enabled = true;
    o.min_interval_s = 10.0;
    o.min_iteration_fraction = 0.0;
    o.max_time_share = 0.10;
    sch.set_options(o);
    for (uint32_t it = 1; it <= 99; ++it) {
      sch.record_solve(0.1);  // 9.9 s total
      CHECK(!sch.should_refresh(it, 0, 100.0, 0.10, false, false, false));
    }
    sch.record_solve(0.1);  // 10.0 s total
    CHECK(sch.should_refresh(100, 0, 100.0, 0.10, false, false, false));
    // Guards suppress refresh when deferring for measure, stopping, or near a predicted check.
    CHECK(!sch.should_refresh(100, 0, 100.0, 0.10, true, false, false));
    CHECK(!sch.should_refresh(100, 0, 100.0, 0.10, false, true, false));
    CHECK(!sch.should_refresh(100, 0, 100.0, 0.10, false, false, true));
    sch.record_auto_pass(100, 0.1);
    CHECK(!sch.should_refresh(100, 100, 100.0, 0.10, false, false, false));
  }

  // Budget caps heavy value passes (pass == 5x iteration cost) and respects stricter measure_budget.
  {
    session::ValueRefreshSchedule sch;
    api::ValueRefreshOptions o;
    o.enabled = true;
    o.min_interval_s = 0.5;
    o.min_iteration_fraction = 0.01;
    o.max_time_share = 0.20;
    sch.set_options(o);
    CHECK_NEAR(sch.effective_budget(0.05), 0.05, 1e-12);
    CHECK_NEAR(sch.effective_budget(0.0), 0.0, 1e-12);
    CHECK_NEAR(sch.effective_budget(-1.0), 0.20, 1e-12);
    uint32_t vit = 0;
    for (uint32_t it = 1; it <= 2000; ++it) {
      sch.record_solve(0.1);
      if (sch.should_refresh(it, vit, 100.0, 0.05, false, false, false)) {
        vit = it;
        sch.record_auto_pass(vit, 0.5);
      }
    }
    const auto& st = sch.state();
    CHECK(st.auto_passes >= 10);
    const double share = st.refresh_s / (st.solve_s + st.refresh_s);
    CHECK(share <= 0.05 + 1e-6);
  }

  // External pass resets staleness without charging automatic refresh time.
  {
    session::ValueRefreshSchedule sch;
    api::ValueRefreshOptions o;
    o.enabled = true;
    o.min_interval_s = 10.0;
    o.min_iteration_fraction = 0.10;
    o.max_time_share = 0.10;
    sch.set_options(o);
    sch.record_solve(20.0);
    CHECK(sch.should_refresh(100, 0, 200.0, 0.10, false, false, false));
    sch.observe_external_pass(100);
    CHECK_EQ(sch.state().refresh_s, 0.0);
    sch.record_solve(1.0);
    CHECK(!sch.should_refresh(105, 100, 200.0, 0.10, false, false, false));
  }
}

// ---------------------------------------------------------------------------------------------------------
// 4. JobCore automatic in-run value refresh under a fake clock (rate & budget bounds + CheckSchedule)
// ---------------------------------------------------------------------------------------------------------
TEST(api_e2b_job_core_auto_refresh_fake_clock) {
  auto run_case = [](double iter_s, double br_s, double pass_s, uint32_t max_iters, double target_metric,
                     double measure_budget, api::ValueRefreshOptions vopts, const double* traj = nullptr,
                     uint32_t traj_len = 0, double batch_ms = 120.0) {
    FakeClock clk;
    FakeStats stats;
    session::JobCoreOptions o;
    o.batch_ms = batch_ms;
    o.measure_budget = measure_budget;
    o.clock_seconds = [&clk] { return clk.read(); };
    api::Status st;
    auto core = session::JobCore::create(
        "fake",
        [&](const std::string&, api::Status&) {
          return std::make_unique<FakeClockBackend>(clk, stats, iter_s, br_s, pass_s, traj, traj_len);
        },
        st, o);
    CHECK(st.ok());
    CHECK(core->set_value_refresh(vopts).ok());
    CHECK(core->build("{}", {}).ok());
    CHECK(wait_core_state(*core, api::JobState::kReady));
    api::Targets t;
    t.target_metric = target_metric;
    t.max_iterations = max_iters;
    CHECK(core->go(t).ok());
    CHECK(wait_core_state(*core, api::JobState::kFinished));
    const api::Progress fin = core->progress(UINT64_MAX);
    core->close();
    return std::make_pair(stats, fin);
  };

  // Case A: disabled by default -> 0 automatic passes during Running (only the final Finish pass).
  {
    api::ValueRefreshOptions off;
    off.enabled = false;
    auto [st, fin] = run_case(0.25, 0.09, 0.25, 500, 0.0, 0.10, off);
    CHECK_EQ(fin.iteration, 500u);
    CHECK_EQ(st.passes.size(), size_t(1));  // finish_stop only
    CHECK_EQ(st.passes[0].iteration, 500u);
  }

  // Case B: S4-like spot (250 ms/it, 90 ms/BR, 250 ms/pass, 2000 iters = 500 s of solve time).
  // Refresh happens periodically, never stacks on a measurement batch (k = 1 < check_every), and stays <= 10%.
  {
    api::ValueRefreshOptions on;
    on.enabled = true;
    auto [st, fin] = run_case(0.25, 0.09, 0.25, 2000, 0.0, 0.10, on);
    CHECK_EQ(fin.iteration, 2000u);
    CHECK(st.passes.size() > 1);
    const size_t auto_n = st.passes.size() - 1;  // exclude final finish_stop pass
    const double auto_pass_s = double(auto_n) * 0.25;
    const double share = auto_pass_s / (st.total_iter_s + auto_pass_s);
    std::printf("  S4 fake clock (500 s solve): %zu auto passes, share %.2f%%\n", auto_n, 100.0 * share);
    // At least ~45 refreshes over 500 s (10 s interval) and strictly bounded by budget (<= 10%).
    CHECK(auto_n >= 40 && auto_n <= 200);
    CHECK(share <= 0.10 + 1e-6);
    for (size_t i = 0; i < auto_n; ++i) CHECK(!st.passes[i].same_iter_as_measure);
  }

  // Case C: expensive value pass (5x iteration cost: 100 ms/it, 500 ms/pass, 1000 iters = 100 s solve).
  // Budget throttles refresh rate so cumulative auto-pass share stays <= 10%.
  {
    api::ValueRefreshOptions on;
    on.enabled = true;
    on.min_interval_s = 1.0;
    on.min_iteration_fraction = 0.02;
    on.max_time_share = 0.10;
    auto [st, fin] = run_case(0.10, 0.05, 0.50, 1000, 0.0, 0.10, on);
    CHECK_EQ(fin.iteration, 1000u);
    const size_t auto_n = st.passes.size() - 1;
    const double auto_pass_s = double(auto_n) * 0.50;
    const double share = auto_pass_s / (st.total_iter_s + auto_pass_s);
    std::printf("  5x-slow pass fake clock (100 s solve): %zu auto passes, share %.2f%%\n", auto_n, 100.0 * share);
    CHECK(auto_n >= 10 && auto_n <= 23);  // 10% of 100 s / 0.5 s <= 22 passes
    CHECK(share <= 0.10 + 1e-6);
  }

  // Case D: fast S1-like spot (1 ms/it, 1 ms/pass, batch_ms = 120 -> k = 120 >= check_every).
  // Must NOT be starved by per-batch measure(), and share stays <= 10%.
  {
    api::ValueRefreshOptions on;
    on.enabled = true;
    auto [st, fin] = run_case(0.001, 0.001, 0.001, 20000, 0.0, 0.10, on);
    CHECK_EQ(fin.iteration, 20000u);
    const size_t auto_n = st.passes.size() - 1;
    const double auto_pass_s = double(auto_n) * 0.001;
    const double share = auto_pass_s / (st.total_iter_s + auto_pass_s);
    std::printf("  S1 fast fake clock (20 s solve): %zu auto passes, share %.3f%%\n", auto_n, 100.0 * share);
    CHECK(auto_n >= 5);
    CHECK(share <= 0.10 + 1e-6);
  }

  // Case E: respects JobCoreOptions::measure_budget when stricter than ValueRefreshOptions::max_time_share.
  {
    api::ValueRefreshOptions on;
    on.enabled = true;
    on.min_interval_s = 0.5;
    on.min_iteration_fraction = 0.01;
    on.max_time_share = 0.25;
    auto [st, fin] = run_case(0.10, 0.02, 0.20, 1000, 0.0, 0.05, on);
    CHECK_EQ(fin.iteration, 1000u);
    const size_t auto_n = st.passes.size() - 1;
    const double auto_pass_s = double(auto_n) * 0.20;
    const double share = auto_pass_s / (st.total_iter_s + auto_pass_s);
    std::printf("  stricter measure_budget 5%%: %zu auto passes, share %.2f%%\n", auto_n, 100.0 * share);
    CHECK(auto_n >= 10);
    CHECK(share <= 0.05 + 1e-6);
  }

  // Case F: CheckSchedule compatibility on S1 trajectory (still stops at exact iteration 63 before 4^3 restart,
  // matching the run with auto-refresh disabled).
  {
    api::ValueRefreshOptions off;
    off.enabled = false;
    auto [st_off, fin_off] = run_case(0.001, 0.0005, 0.001, 200, 0.5, 0.10, off, kS1Exploit, 81, 8.0);
    CHECK(fin_off.stop_reason == "accuracy reached");
    CHECK_EQ(fin_off.iteration, 63u);

    api::ValueRefreshOptions on;
    on.enabled = true;
    on.min_interval_s = 0.005;
    on.min_iteration_fraction = 0.10;
    on.max_time_share = 0.10;
    auto [st, fin] = run_case(0.001, 0.0005, 0.001, 200, 0.5, 0.10, on, kS1Exploit, 81, 8.0);
    CHECK(fin.stop_reason == "accuracy reached");
    CHECK_EQ(fin.iteration, 63u);
    CHECK(st.passes.size() >= 2);  // at least one auto pass during solve + finish_stop pass
    const size_t auto_n = st.passes.size() - 1;
    const double auto_pass_s = double(auto_n) * 0.001;
    CHECK(auto_pass_s / (st.total_iter_s + auto_pass_s) <= 0.10 + 1e-6);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 5. Public facade Job::set_value_refresh validation, lifecycle, and live HU solve
// ---------------------------------------------------------------------------------------------------------
TEST(api_e2b_facade_set_value_refresh) {
  api::Status st;
  JobRef job(api::job_create("hu_postflop", st));
  CHECK(st.ok() && bool(job));
  if (!job) return;

  // Rejects invalid options without changing job state.
  api::ValueRefreshOptions bad;
  bad.min_interval_s = -0.5;
  CHECK(job->set_value_refresh(bad).code == api::Code::kInvalidArgument);
  bad = {};
  bad.max_time_share = 1.1;
  CHECK(job->set_value_refresh(bad).code == api::Code::kInvalidArgument);

  // Accepted in kEmpty, kReady, kRunning, kFinished; returns kStale after close().
  api::ValueRefreshOptions on;
  on.enabled = true;
  on.min_interval_s = 0.001;
  on.min_iteration_fraction = 0.10;
  on.max_time_share = 0.10;
  CHECK(job->set_value_refresh(on).ok());

  api::EngineOptions eo;
  eo.threads = 2;
  eo.engine_json = R"({"backend":"cpu","isomorphism":true})";
  CHECK(job->build(kIsoFlopSpot, eo).ok());
  for (int i = 0; i < 5000 && job->progress(UINT64_MAX).state != api::JobState::kReady; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK(job->progress(UINT64_MAX).state == api::JobState::kReady);

  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 25;
  CHECK(job->go(t).ok());
  for (int i = 0; i < 10000 && job->progress(UINT64_MAX).state != api::JobState::kFinished; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  const api::Progress fin = job->progress(UINT64_MAX);
  CHECK(fin.state == api::JobState::kFinished);
  CHECK_EQ(fin.iteration, 25u);
  CHECK_EQ(fin.values_iteration, 25u);

  SolRef sol(job->solution());
  CHECK(bool(sol));
  if (sol) {
    api::NodeQuery q;
    q.path = "-";
    q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity | api::kMatchups;
    const api::NodeView v = sol->node(q);
    CHECK(v.status.ok());
    CHECK(!v.values_stale);
    verify_eqr_node(v);
    CHECK_EQ(v.matchups.size(), size_t(2 * api::kNumCombos));
  }

  CHECK(job->close().ok());
  CHECK(job->set_value_refresh(on).code == api::Code::kStale);
}
