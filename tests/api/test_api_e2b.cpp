// E2b (gui.md §4, §3.6; gui_contracts.md §4.12):
//   - kMatchups and "real" action frequency vs an independent brute-force reach x matchups computation on S1/S2
//     (and through isomorphic cards, Navigator fallback without EvaluatorValueSource, and StubBackend);
//   - EQR fields (NodeView::eqr, NodeView::seat_eqr) finite, NaN-free, consistent with seat_eqr and pot
//     conservation, gated cleanly on fresh values and kValues | kEquity;
//   - automatic in-run value refresh bounded under a fake clock, decoupled from JobCore's measure_budget,
//     without disabled-period credit banking, with query-starvation escape, post-measure near-check guard,
//     consistent in-run elapsed-time accounting, throwing-pass logging, and Progress counters.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../test_framework.hpp"
#include "api/stub/stub_backend.hpp"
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
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("start":{"street":"river","board":"QsJh2h8d3c","pot":200},)"
    R"("seats":[{"id":"BB","stack":900,"range":"99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s"},)"
    R"({"id":"BTN","stack":900,"range":"22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s"}],)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"river":[{"seat":"BB","bet":"33,75","raise":"3x"},)"
    R"({"seat":"BTN","bet":"33,75","raise":"3x"}]}}})";

// S2 (turn, QsJh2h8d, pot 120, stacks 940; 75% / 3x on turn, 75% on river).
const char* kS2Spot =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("start":{"street":"turn","board":"QsJh2h8d","pot":120},)"
    R"("seats":[{"id":"BB","stack":940,"range":"99-22,AJs-A2s,KJs-K9s,QJs-Q9s,J9s+,T8s+,97s+,86s+,75s+,64s+,54s,AJo,KJo,QJo"},)"
    R"({"id":"BTN","stack":940,"range":"AA-22,AKs-A2s,KQs-KTs,QJs-QTs,JTs,T9s,98s,87s,76s,65s,AKo-ATo,KQo,KJo,QJo"}],)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"turn":[{"seat":"BB","bet":"75","raise":"3x"},)"
    R"({"seat":"BTN","bet":"75","raise":"3x"}],"river":[{"seat":"BB","bet":"75","raise":""},)"
    R"({"seat":"BTN","bet":"75","raise":""}]}}})";

// Small two-tone flop spot with clubs/diamonds isomorphism (8c <-> 8d).
const char* kIsoFlopSpot =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
    R"("seats":[{"id":"BB","stack":80,"range":"AA,KK,KQs,JTs,T9s,A5s"},{"id":"BTN","stack":80,"range":"QQ,JJ,AKs,98s,KJs,AK"}],)"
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
    // Also verify a UI recomputing real frequency from v.reach x v.matchups x v.strategy agrees with action_freq_real.
    const size_t actor_off = size_t(v.header.actor) * C;
    double ui_den = 0;
    std::vector<double> ui_num(A, 0.0);
    for (size_t c = 0; c < C; ++c) {
      const double w = double(v.reach[actor_off + c]) * double(v.matchups[actor_off + c]);
      if (w <= 0) continue;
      ui_den += w;
      for (size_t a = 0; a < A; ++a) ui_num[a] += w * double(v.strategy[a * C + c]);
    }
    for (size_t a = 0; a < A; ++a) {
      CHECK_NEAR(v.action_freq_real[a], bf.action_freq_real[a], freq_tol);
      if (ui_den > 0) CHECK_NEAR(ui_num[a] / ui_den, v.action_freq_real[a], freq_tol);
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
  double iter_s_at_pass = 0;
  bool same_iter_as_measure = false;
};

struct FakeStats {
  std::vector<PassRecord> passes;
  std::vector<uint32_t> measure_iters;
  uint32_t measures = 0;
  double total_iter_s = 0;
  double total_measure_s = 0;
  double total_pass_s = 0;
};

class FakeClockBackend final : public session::SolveBackend {
 public:
  FakeClockBackend(FakeClock& clk, FakeStats& stats, double iter_s, double br_s, double pass_s,
                   const double* trajectory = nullptr, uint32_t traj_len = 0,
                   std::function<void(uint32_t)> on_iter = {}, bool throw_on_pass = false)
      : clk_(clk),
        stats_(stats),
        iter_s_(iter_s),
        br_s_(br_s),
        pass_s_(pass_s),
        traj_(trajectory),
        traj_len_(traj_len),
        on_iter_(std::move(on_iter)),
        throw_on_pass_(throw_on_pass) {}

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
    if (on_iter_) on_iter_(it_);
  }
  uint32_t iteration() const override { return it_; }
  api::MetricVec measure() override {
    clk_.advance(br_s_);
    stats_.total_measure_s += br_s_;
    ++stats_.measures;
    last_measure_it_ = it_;
    stats_.measure_iters.push_back(it_);
    double val = 25.0 * std::pow(double(it_) + 1.0, -0.5);
    if (traj_ && it_ < traj_len_) val = traj_[it_];
    return {{"exploitability_pct", val, it_}};
  }
  std::string primary_metric() const override { return "exploitability_pct"; }
  void value_pass() override {
    if (throw_on_pass_) throw std::runtime_error("synthetic value pass failure");
    clk_.advance(pass_s_);
    stats_.total_pass_s += pass_s_;
    vit_ = it_;
    stats_.passes.push_back({it_, clk_.read(), stats_.total_iter_s, it_ == last_measure_it_});
  }
  uint32_t values_iteration() const override { return vit_; }
  session::PathResolution resolve(const std::string&) override { return {}; }
  api::NavResult navigate(const api::NodeQuery&) override { return {}; }
  api::LineResult line(const std::string&) override { return {}; }
  api::NodeView node(const api::NodeQuery& q) override {
    if ((q.fields & api::kValues) && !q.allow_stale_values && vit_ < it_) value_pass();
    api::NodeView v;
    v.iteration = it_;
    v.values_iteration = vit_;
    v.values_stale = vit_ > 0 && vit_ < it_;
    return v;
  }
  api::ChanceView chance(const std::string&) override { return {}; }
  std::string canonical_path(const std::string&, api::Status&) override { return {}; }
  api::SaveResult save(const std::string&, api::SaveMode, const session::SaveContext&) override { return {}; }

 private:
  FakeClock& clk_;
  FakeStats& stats_;
  double iter_s_, br_s_, pass_s_;
  const double* traj_;
  uint32_t traj_len_;
  std::function<void(uint32_t)> on_iter_;
  bool throw_on_pass_ = false;
  uint32_t it_ = 0, vit_ = 0, last_measure_it_ = UINT32_MAX;
};

// Waits for `want` (false at kFailed). The deadline only guards against a hang: it is far longer than any of
// these fake-clock runs takes even on a loaded machine, so no result here depends on how fast the worker
// runs.
bool wait_core_state(session::JobCore& core, api::JobState want, int timeout_ms = 120000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  api::Progress p = core.progress(UINT64_MAX);
  while (p.state != want && p.state != api::JobState::kFailed && std::chrono::steady_clock::now() < deadline)
    p = core.wait_progress(p.seq, 100, UINT64_MAX);
  return p.state == want;
}

// Yields until pred() holds; false once timeout_ms have passed (a hang guard like wait_core_state's: a broken
// JobCore fails the test instead of hanging it).
template <class Pred>
bool spin_until(Pred pred, int timeout_ms = 120000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!pred()) {
    if (std::chrono::steady_clock::now() >= deadline) return pred();
    std::this_thread::yield();
  }
  return true;
}

// Closes the job and waits until its worker thread has exited (it holds the last other reference until then),
// so the backend, whose hooks capture the test's locals by reference, cannot run after the caller's scope
// ends.
bool close_and_join(const std::shared_ptr<session::JobCore>& core, int timeout_ms = 120000) {
  core->close();
  core->shutdown();
  return spin_until([&] { return core.use_count() == 1; }, timeout_ms);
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
  // On the isomorphic card, matchups are computed from display reach so they agree with brute force and
  // action_freq_real to float precision (no solved-instance symmetry drift).
  verify_real_freq_node(*iso, solved, iso_diff, 1e-4, 1e-6);
  verify_real_freq_node(*iso, other, iso_diff, 1e-4, 1e-6);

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
        R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
        R"("start":{"street":"river","board":"QsJh2h8d3c","pot":100},)"
        R"("seats":[{"id":"BB","stack":100,"range":"5c4c,AcAs"},{"id":"BTN","stack":100,"range":"KcKs,AdAh"}],)"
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

    // Stale Navigator + RootValueSource read -> eqr and seat_eqr must stay empty.
    q.fields = api::kReach | api::kValues | api::kEquity;
    const api::NodeView stale_nav = nav.node(q, s1->iteration() + 10);
    CHECK(stale_nav.status.ok());
    CHECK(stale_nav.values_stale);
    CHECK(!stale_nav.ev.empty() && !stale_nav.equity.empty());
    CHECK(stale_nav.eqr.empty() && stale_nav.seat_eqr.empty());
  }
}

// Regression test (Major #1 + StubBackend Nit): stale values leave eqr / seat_eqr empty (avoiding mixing an
// old pass's EV with current reach-based equity); fresh values populate them; StubBackend leaves per-combo eqr
// empty when kEquity is not requested.
TEST(api_e2b_stale_eqr_empty) {
  auto s2 = build_hu(kS2Spot, 3, true);
  s2->value_pass();
  s2->iterate(200);

  // Stale flop/turn nodes on S2: EV and equity are populated, but eqr / seat_eqr must be empty.
  for (const char* p : {"-", "X", "B90", "X/B90"}) {
    api::NodeQuery q;
    q.path = p;
    q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity | api::kMatchups;
    q.allow_stale_values = true;
    const api::NodeView stale = s2->node(q);
    CHECK(stale.status.ok());
    CHECK(stale.values_stale);
    CHECK_EQ(stale.values_iteration, 3u);
    CHECK_EQ(stale.iteration, 203u);
    CHECK(!stale.ev.empty() && !stale.seat_ev.empty());
    CHECK(!stale.equity.empty() && !stale.seat_equity.empty());
    CHECK(stale.eqr.empty());
    CHECK(stale.seat_eqr.empty());
  }

  // River nodes are evaluated on demand from the current profile -> fresh, so eqr / seat_eqr ARE populated.
  {
    api::NodeQuery q;
    q.path = "X/X/D3c";
    q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity | api::kMatchups;
    q.allow_stale_values = true;
    const api::NodeView river = s2->node(q);
    CHECK(river.status.ok());
    CHECK(!river.values_stale);
    verify_eqr_node(river);
  }

  // After a fresh value pass, turn nodes are no longer stale and eqr / seat_eqr equal EV / (equity * pot).
  s2->value_pass();
  for (const char* p : {"-", "X", "B90", "X/B90"}) {
    api::NodeQuery q;
    q.path = p;
    q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity | api::kMatchups;
    q.allow_stale_values = true;
    const api::NodeView fresh = s2->node(q);
    CHECK(fresh.status.ok());
    CHECK(!fresh.values_stale);
    CHECK_EQ(fresh.values_iteration, 203u);
    verify_eqr_node(fresh);
  }

  // StubBackend: per-combo eqr requires both kValues and kEquity, and stale values leave eqr / seat_eqr empty.
  {
    auto stub = api::stub::make_stub_backend({0.0, false});
    session::BuildRequest req;
    req.spot_json = api::stub::default_stub_spot_json();
    stub->build(req, [](const std::string&) {}, [](const std::string&) {});
    stub->iterate(10);
    stub->value_pass();

    api::NodeQuery q;
    q.path = "-";
    q.fields = api::kValues;  // kValues alone (no kEquity) -> eqr must stay empty
    const api::NodeView val_only = stub->node(q);
    CHECK(val_only.status.ok());
    CHECK(!val_only.ev.empty());
    CHECK(val_only.equity.empty());
    CHECK(val_only.eqr.empty());

    q.fields = api::kValues | api::kEquity;
    const api::NodeView fresh = stub->node(q);
    CHECK(fresh.status.ok() && !fresh.values_stale);
    CHECK_EQ(fresh.eqr.size(), size_t(2 * api::kNumCombos));
    CHECK_EQ(fresh.seat_eqr.size(), size_t(2));

    stub->iterate(10);  // values are now stale (10 < 20)
    const api::NodeView stale = stub->node(q);
    CHECK(stale.status.ok() && stale.values_stale);
    CHECK(!stale.ev.empty() && !stale.equity.empty());
    CHECK(stale.eqr.empty());
    CHECK(stale.seat_eqr.empty());
  }
}

// ---------------------------------------------------------------------------------------------------------
// 3. ValueRefreshSchedule pure unit tests (triggers, budget decoupling, credit reset, query escape, guards)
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
    CHECK(!sch.should_refresh(100, 0, 100.0, false, false, false));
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
      CHECK(!sch.should_refresh(it, 0, 100.0, false, false, false));
    }
    sch.record_solve(0.1);  // 10.0 s total
    CHECK(sch.should_refresh(100, 0, 100.0, false, false, false));
    // Guards suppress refresh when deferring for measure, stopping, near a predicted check, or query pending (< 2x).
    CHECK(!sch.should_refresh(100, 0, 100.0, true, false, false));
    CHECK(!sch.should_refresh(100, 0, 100.0, false, true, false));
    CHECK(!sch.should_refresh(100, 0, 100.0, false, false, true));
    CHECK(!sch.should_refresh(100, 0, 100.0, false, false, false, true));  // 1x min_interval_s: deferred for query
    sch.record_auto_pass(100, 0.1);
    CHECK(!sch.should_refresh(100, 100, 100.0, false, false, false));
  }

  // First-pass estimate seeded at 1.5 iterations (Minor #3): 100 ms/it -> est 0.15 s needs >= 1.35 s at 10%.
  {
    session::ValueRefreshSchedule sch;
    api::ValueRefreshOptions o;
    o.enabled = true;
    o.min_interval_s = 0.5;
    o.min_iteration_fraction = 0.0;
    o.max_time_share = 0.10;
    sch.set_options(o);
    sch.record_solve(1.0);  // 1.0 s would pass at 1.0x estimate (0.10 s), but fails at 1.5x (0.15 s)
    CHECK(!sch.should_refresh(10, 0, 100.0, false, false, false));
    sch.record_solve(0.4);  // 1.4 s >= 1.35 s
    CHECK(sch.should_refresh(14, 0, 100.0, false, false, false));
  }

  // Pending query starvation escape (Minor #4): defers until age >= 2x min_interval_s, still respects budget.
  {
    session::ValueRefreshSchedule sch;
    api::ValueRefreshOptions o;
    o.enabled = true;
    o.min_interval_s = 10.0;
    o.min_iteration_fraction = 0.05;
    o.max_time_share = 0.10;
    sch.set_options(o);
    sch.record_solve(15.0);  // 1.5x min_interval_s
    CHECK(sch.should_refresh(100, 0, 100.0, false, false, false, false));
    CHECK(!sch.should_refresh(100, 0, 100.0, false, false, false, true));
    sch.record_solve(5.0);  // 20.0 s == 2x min_interval_s
    CHECK(sch.should_refresh(120, 0, 100.0, false, false, false, true));
    // Budget still caps even when overdue with pending query.
    o.max_time_share = 0.0;
    sch.set_options(o);
    CHECK(!sch.should_refresh(120, 0, 100.0, false, false, false, true));
  }

  // Long refresh-off run does NOT bank credit (Minor #2); every window of N passes stays within max_time_share.
  {
    session::ValueRefreshSchedule sch;
    api::ValueRefreshOptions off;
    off.enabled = false;
    sch.set_options(off);
    for (int i = 0; i < 5000; ++i) sch.record_solve(0.1);  // 500 s disabled

    api::ValueRefreshOptions on;
    on.enabled = true;
    on.min_interval_s = 0.5;
    on.min_iteration_fraction = 0.01;
    on.max_time_share = 0.10;
    sch.set_options(on);
    CHECK_NEAR(sch.effective_budget(), 0.10, 1e-12);
    // Right after enabling, budget_solve_s == 0 -> must NOT fire immediately using disabled solve credit.
    CHECK(!sch.should_refresh(5000, 0, 100.0, false, false, false));

    struct Rec {
      double solve_s;
      double pass_s;
    };
    std::vector<Rec> recs;
    uint32_t vit = 0;
    double enabled_solve = 0;
    for (uint32_t it = 5001; it <= 7000; ++it) {
      sch.record_solve(0.1);
      enabled_solve += 0.1;
      if (sch.should_refresh(it, vit, 100.0, false, false, false)) {
        vit = it;
        sch.record_auto_pass(vit, 0.5);
        recs.push_back({enabled_solve, 0.5});
      }
    }
    CHECK(recs.size() >= 30);
    // Check EVERY window of N = 3 and N = 5 consecutive passes (including each pass's preceding solve interval).
    for (size_t N : {size_t(3), size_t(5)}) {
      for (size_t i = 0; i + N <= recs.size(); ++i) {
        const double prev_solve = i == 0 ? 0.0 : recs[i - 1].solve_s;
        const double win_solve = recs[i + N - 1].solve_s - prev_solve;
        const double win_pass = double(N) * 0.5;
        const double share = win_pass / (win_solve + win_pass);
        CHECK(share <= 0.10 + 1e-6);
      }
    }
    CHECK(sch.time_share() <= 0.10 + 1e-6);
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
    CHECK(sch.should_refresh(100, 0, 200.0, false, false, false));
    sch.observe_external_pass(100);
    CHECK_EQ(sch.state().refresh_s, 0.0);
    sch.record_solve(1.0);
    CHECK(!sch.should_refresh(105, 100, 200.0, false, false, false));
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
    CHECK_EQ(fin.auto_value_passes, 0u);
    CHECK_EQ(fin.auto_value_pass_s, 0.0);
    CHECK_EQ(fin.auto_value_pass_share, 0.0);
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
    CHECK_EQ(fin.auto_value_passes, uint32_t(auto_n));
    CHECK_NEAR(fin.auto_value_pass_s, auto_pass_s, 1e-6);
    CHECK_NEAR(fin.auto_value_pass_share, share, 1e-6);
    for (size_t i = 0; i < auto_n; ++i) CHECK(!st.passes[i].same_iter_as_measure);
  }

  // Case C: expensive value pass (5x iteration cost: 100 ms/it, 500 ms/pass, 1000 iters = 100 s solve).
  // Budget throttles refresh rate so cumulative and windowed auto-pass share stays <= 10%.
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
    CHECK_EQ(fin.auto_value_passes, uint32_t(auto_n));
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

  // Case E (Minor #7): decoupled budgets: measure_budget = 0 does NOT disable refresh, and max_time_share = 0.20
  // is NOT capped by a smaller measure_budget = 0.05 (while refresh time stays excluded from measure_base_s).
  {
    api::ValueRefreshOptions on;
    on.enabled = true;
    on.min_interval_s = 0.5;
    on.min_iteration_fraction = 0.01;
    on.max_time_share = 0.10;
    auto [st0, fin0] = run_case(0.10, 0.02, 0.20, 1000, 0.0, 0.0, on);
    CHECK_EQ(fin0.iteration, 1000u);
    CHECK(fin0.auto_value_passes >= 20);
    CHECK(fin0.auto_value_pass_share <= 0.10 + 1e-6);

    on.max_time_share = 0.20;
    auto [st, fin] = run_case(0.10, 0.02, 0.20, 1000, 0.0, 0.05, on);
    CHECK_EQ(fin.iteration, 1000u);
    const size_t auto_n = st.passes.size() - 1;
    const double auto_pass_s = double(auto_n) * 0.20;
    const double share = auto_pass_s / (st.total_iter_s + auto_pass_s);
    std::printf("  decoupled measure_budget=5%%, max_time_share=20%%: %zu auto passes, share %.2f%%\n", auto_n,
                100.0 * share);
    CHECK(share > 0.10 && share <= 0.20 + 1e-6);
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
// 5. Fix-round regression tests under fake clock (Minors #2, #4, #5, #6 and Nit 5: throwing pass logging)
// ---------------------------------------------------------------------------------------------------------
TEST(api_e2b_job_core_fix_round_fake_clock) {
  // Minor #2: long refresh-off run followed by enabling refresh with a short interval must NOT bank credit;
  // share stays <= max_time_share over EVERY window of N consecutive passes.
  {
    FakeClock clk;
    FakeStats stats;
    session::JobCoreOptions o;
    o.batch_ms = 100.0;
    o.measure_budget = 0.10;
    o.clock_seconds = [&clk] { return clk.read(); };
    api::Status st;
    auto core = session::JobCore::create(
        "fake",
        [&](const std::string&, api::Status&) { return std::make_unique<FakeClockBackend>(clk, stats, 0.10, 0.02, 0.50); },
        st, o);
    CHECK(st.ok());
    CHECK(core->build("{}", {}).ok());
    CHECK(wait_core_state(*core, api::JobState::kReady));

    // Phase 1: 2000 iterations (200 s) with refresh OFF.
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 2000;
    CHECK(core->go(t).ok());
    CHECK(wait_core_state(*core, api::JobState::kFinished));
    CHECK_EQ(core->progress(UINT64_MAX).auto_value_passes, 0u);
    const size_t passes_before = stats.passes.size();  // 1 (finish_stop)
    const double iter_s_before = stats.total_iter_s;

    // Phase 2: turn refresh ON with short interval (0.5 s) and continue for 1500 more iterations (150 s).
    api::ValueRefreshOptions on;
    on.enabled = true;
    on.min_interval_s = 0.5;
    on.min_iteration_fraction = 0.01;
    on.max_time_share = 0.10;
    CHECK(core->set_value_refresh(on).ok());
    t.max_iterations = 3500;
    CHECK(core->go(t).ok());
    CHECK(wait_core_state(*core, api::JobState::kFinished));
    const api::Progress fin = core->progress(UINT64_MAX);
    core->close();

    // Auto passes are stats.passes[passes_before .. stats.passes.size() - 2] (last is finish_stop).
    CHECK(stats.passes.size() > passes_before + 1);
    const size_t auto_n = stats.passes.size() - passes_before - 1;
    CHECK_EQ(fin.auto_value_passes, uint32_t(auto_n));
    CHECK(auto_n >= 20 && auto_n <= 35);
    CHECK(fin.auto_value_pass_share <= 0.10 + 1e-6);
    // Every window of N = 3 and N = 5 consecutive auto passes stays within max_time_share.
    for (size_t N : {size_t(3), size_t(5)}) {
      for (size_t i = 0; i + N <= auto_n; ++i) {
        const double prev_iter_s = i == 0 ? iter_s_before : stats.passes[passes_before + i - 1].iter_s_at_pass;
        const double win_solve_s = stats.passes[passes_before + i + N - 1].iter_s_at_pass - prev_iter_s;
        const double win_pass_s = double(N) * 0.50;
        const double share = win_pass_s / (win_solve_s + win_pass_s);
        CHECK(share <= 0.10 + 1e-6);
      }
    }
  }

  // Minor #4: continuous stream of pending queries must NOT starve auto refresh once age >= 2x
  // min_interval_s. Deterministic: no real time and no scheduling luck. Two query threads take turns (a
  // relay): while the worker runs one thread's query, that query hands the turn to the other thread and
  // returns only once the other thread's query is queued. So from the first answered query on, a query is
  // pending whenever the worker is not inside a drain, in particular every time it decides on an automatic
  // pass. (The old version raced a free-running query thread against a worker that slept 250 us per iteration
  // and asserted >= 40 answers: under load it got fewer.)
  {
    FakeClock clk;
    FakeStats stats;
    session::JobCoreOptions o;
    o.batch_ms = 1000.0;  // 1 iter/batch (iter_s = 1.0 s)
    o.fixed_batch = 1;
    o.measure_budget = 0.10;
    o.clock_seconds = [&clk] { return clk.read(); };
    api::Status st;
    auto core = session::JobCore::create(
        "fake",
        [&](const std::string&, api::Status&) {
          return std::make_unique<FakeClockBackend>(clk, stats, 1.0, 0.05, 0.5);
        },
        st, o);
    CHECK(st.ok());
    api::ValueRefreshOptions on;
    on.enabled = true;
    on.min_interval_s = 5.0;
    on.min_iteration_fraction = 0.0;
    on.max_time_share = 0.10;
    CHECK(core->set_value_refresh(on).ok());
    CHECK(core->build("{}", {}).ok());
    CHECK(wait_core_state(*core, api::JobState::kReady));

    std::mutex relay_mu;
    std::condition_variable relay_cv;
    int turn = 0;  // the thread that may submit the next query (-1: none)
    std::atomic<bool> stop_q{false};
    std::atomic<uint64_t> q_done{0};
    const uint64_t gen = core->generation();
    auto relay = [&](int me) {
      for (;;) {
        {
          std::unique_lock lk(relay_mu);
          relay_cv.wait(lk, [&] { return turn == me || stop_q.load(std::memory_order_acquire); });
          if (stop_q.load(std::memory_order_acquire)) return;
          turn = -1;
        }
        const api::Code c = core->query(gen, 0, [&](session::SolveBackend& b) {
          (void)b.node({"-", api::kStrategy});
          {
            std::lock_guard lk(relay_mu);
            turn = 1 - me;
          }
          relay_cv.notify_all();
          while (!core->queries_pending() && !stop_q.load(std::memory_order_acquire))
            std::this_thread::yield();
        });
        if (c == api::Code::kOk) q_done.fetch_add(1, std::memory_order_relaxed);
      }
    };
    std::thread qa(relay, 0), qb(relay, 1);
    const bool relay_up = spin_until([&] { return q_done.load(std::memory_order_relaxed) > 0; });
    CHECK(relay_up);  // the first query was answered: from now on one is always pending

    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 80;  // 80 s fake solve time -> at 2x 5 s = 10 s intervals, expect ~7 auto passes
    if (relay_up) {
      CHECK(core->go(t).ok());
      CHECK(wait_core_state(*core, api::JobState::kFinished));
    }
    const api::Progress fin = core->progress(UINT64_MAX);
    {
      std::lock_guard lk(relay_mu);
      stop_q.store(true, std::memory_order_release);
    }
    relay_cv.notify_all();
    CHECK(close_and_join(core));  // also answers (kStale) a query still waiting, so the joins cannot hang
    qa.join();
    qb.join();
    // Two queries per batch at least: one in the worker loop's drain, one in the drain after iterate().
    CHECK(q_done.load() >= 2 * 80);
    CHECK(fin.auto_value_passes >= 5);  // without Minor #4 fix this starves to 0
    CHECK(fin.auto_value_pass_share <= 0.10 + 1e-6);
    // Every automatic pass waited for 2x min_interval_s (10 s of solve + refresh time, = 10 iterations here):
    // a query was pending at each decision, so none ran at the plain 5 s interval.
    // The last pass is finish_stop's.
    const size_t auto_n = stats.passes.empty() ? 0 : stats.passes.size() - 1;
    std::printf("  continuous queries: %llu answered, %zu auto passes (iterations",
                (unsigned long long)q_done.load(), auto_n);
    for (size_t i = 0; i < auto_n; ++i) std::printf(" %u", stats.passes[i].iteration);
    std::printf(")\n");
    CHECK_EQ(fin.auto_value_passes, uint32_t(auto_n));
    for (size_t i = 0; i < auto_n; ++i) {
      const uint32_t prev_it = i == 0 ? 0u : stats.passes[i - 1].iteration;
      CHECK(stats.passes[i].iteration >= prev_it + 10);
    }
  }

  // Minor #5: near-check guard recomputed AFTER measure() with next_k > 1 so an auto pass never lands on a
  // batch immediately preceding a predicted check (including the very batch that enters the fine zone).
  {
    // Batch 1 runs k=1 (it=1), then k=5 -> measures at it 6, 11, 16, 21, 26 (check_every = 5, batch_ms = 50 ms,
    // iter_s = 10 ms). After DCFR restart at 16, checks (21, 1.8) and (26, 1.35) enter the fine zone (<= 1.5)
    // ON batch 26 and predict a check at it = 29 (3 iterations away: 1 < 3 <= next_k = 5).
    double traj[50];
    for (int i = 0; i < 50; ++i) traj[i] = 2.0;
    traj[21] = 1.8;
    traj[26] = 1.35;  // enters fine zone (<= 1.5 * 1.0) on this measure; predicts check at it 29
    traj[27] = 1.25;
    traj[28] = 1.15;
    traj[29] = 1.05;
    traj[30] = 0.95;  // crosses target 1.0
    for (int i = 31; i < 50; ++i) traj[i] = 0.9;

    FakeClock clk2;
    FakeStats stats2;
    session::JobCoreOptions o;
    o.batch_ms = 50.0;        // iter_s = 0.01 s -> next_k = 5
    o.check_every = 5;        // batch_k = 5 >= check_every -> defer_for_measure is false; only near_check guards it 26
    o.fine_ratio = 1.5;
    o.measure_budget = 0.50;
    o.predict_checks = true;
    o.clock_seconds = [&clk2] { return clk2.read(); };
    api::Status st;
    auto core2 = session::JobCore::create(
        "fake",
        [&](const std::string&, api::Status&) {
          return std::make_unique<FakeClockBackend>(clk2, stats2, 0.01, 0.002, 0.01, traj, 50);
        },
        st, o);
    CHECK(st.ok());
    api::ValueRefreshOptions on;
    on.enabled = true;
    on.min_interval_s = 0.25;  // not due at it 21 (0.21 s); becomes due right at it 26 (0.26 s)!
    on.min_iteration_fraction = 0.0;
    on.max_time_share = 0.50;
    CHECK(core2->set_value_refresh(on).ok());
    CHECK(core2->build("{}", {}).ok());
    CHECK(wait_core_state(*core2, api::JobState::kReady));
    api::Targets t;
    t.target_metric = 1.0;
    t.max_iterations = 45;
    CHECK(core2->go(t).ok());
    CHECK(wait_core_state(*core2, api::JobState::kFinished));
    core2->close();

    // Confirm measure() ran at it 26 and predicted the fine check at it 29 (3 iters away, inside next_k = 5).
    CHECK(std::find(stats2.measure_iters.begin(), stats2.measure_iters.end(), 26u) != stats2.measure_iters.end());
    CHECK(std::find(stats2.measure_iters.begin(), stats2.measure_iters.end(), 29u) != stats2.measure_iters.end());
    // No auto pass may land at it 26 (immediately before the predicted check at it 29)!
    bool pass_at_26 = false;
    const size_t auto_n = stats2.passes.empty() ? 0 : stats2.passes.size() - 1;
    for (size_t i = 0; i < auto_n; ++i)
      if (stats2.passes[i].iteration == 26) pass_at_26 = true;
    CHECK(!pass_at_26);
  }

  // Minor #6: elapsed_s & max_seconds count ALL value passes run while Running (auto, manual Refresh, query
  // with allow_stale_values = false) and do NOT count passes while Ready or Stopped.
  {
    // 6a: Passes while Ready and Stopped do NOT advance elapsed_s.
    FakeClock clk;
    FakeStats stats;
    session::JobCoreOptions o;
    o.fixed_batch = 1;
    o.check_every = 100;
    o.clock_seconds = [&clk] { return clk.read(); };
    api::Status st;
    auto core = session::JobCore::create(
        "fake",
        [&](const std::string&, api::Status&) { return std::make_unique<FakeClockBackend>(clk, stats, 1.0, 0.0, 4.0); },
        st, o);
    CHECK(st.ok());
    CHECK(core->build("{}", {}).ok());
    CHECK(wait_core_state(*core, api::JobState::kReady));

    // Manual Refresh while Ready: runs value_pass() but elapsed_s stays 0.
    CHECK(core->request_value_pass().ok());
    // Queries drain before do_values in worker_main, so two round-trips guarantee do_values has completed.
    CHECK(core->query(core->generation(), 1, [](session::SolveBackend&) {}) == api::Code::kOk);
    CHECK(core->query(core->generation(), 2, [](session::SolveBackend&) {}) == api::Code::kOk);
    CHECK_EQ(stats.passes.size(), size_t(1));
    CHECK_NEAR(core->progress(UINT64_MAX).elapsed_s, 0.0, 1e-9);

    // Run 3 iterations (= 3.0 s), stop, then manual Refresh while Finished: runs value_pass(), elapsed_s stays 3.0 s.
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 3;
    CHECK(core->go(t).ok());
    CHECK(wait_core_state(*core, api::JobState::kFinished));
    const double el_after_3 = core->progress(UINT64_MAX).elapsed_s;
    CHECK_NEAR(el_after_3, 3.0, 1e-9);
    const size_t passes_after_fin = stats.passes.size();
    CHECK(core->request_value_pass().ok());
    CHECK(core->query(core->generation(), 3, [](session::SolveBackend&) {}) == api::Code::kOk);
    CHECK(core->query(core->generation(), 4, [](session::SolveBackend&) {}) == api::Code::kOk);
    CHECK_EQ(stats.passes.size(), passes_after_fin + 1);
    CHECK_NEAR(core->progress(UINT64_MAX).elapsed_s, el_after_3, 1e-9);
    core->close();

    // 6b: Manual Refresh while Running counts toward elapsed_s and triggers max_seconds.
    FakeClock clk2;
    FakeStats stats2;
    o.clock_seconds = [&clk2] { return clk2.read(); };
    std::shared_ptr<session::JobCore> core2;
    core2 = session::JobCore::create(
        "fake",
        [&](const std::string&, api::Status&) {
          return std::make_unique<FakeClockBackend>(
              clk2, stats2, 1.0, 0.0, 5.0, nullptr, 0, [&](uint32_t it) {
                if (it == 2) (void)core2->request_value_pass();
              });
        },
        st, o);
    CHECK(st.ok());
    CHECK(core2->build("{}", {}).ok());
    CHECK(wait_core_state(*core2, api::JobState::kReady));
    t = {};
    t.target_metric = 0;
    t.max_iterations = 100;
    t.max_seconds = 6.5;  // 2 iters (2.0 s) + manual Refresh (5.0 s) = 7.0 s >= 6.5 s!
    CHECK(core2->go(t).ok());
    CHECK(wait_core_state(*core2, api::JobState::kFinished));
    const api::Progress fin2 = core2->progress(UINT64_MAX);
    core2->close();
    CHECK(fin2.stop_reason == "max seconds");
    CHECK_EQ(fin2.iteration, 2u);  // stopped immediately after Refresh pushed elapsed_s to 7.0 s
    CHECK_NEAR(fin2.elapsed_s, 7.0, 1e-9);

    // 6c: Query-triggered pass (allow_stale_values = false) while Running counts toward elapsed_s & max_seconds.
    FakeClock clk3;
    FakeStats stats3;
    o.clock_seconds = [&clk3] { return clk3.read(); };
    std::atomic<bool> query_fire{false};
    std::atomic<bool> query_done{false};
    std::atomic<bool> give_up{false};  // the test is over: hooks stop waiting, then close_and_join
    std::shared_ptr<session::JobCore> core3;
    core3 = session::JobCore::create(
        "fake",
        [&](const std::string&, api::Status&) {
          return std::make_unique<FakeClockBackend>(
              clk3, stats3, 1.0, 0.0, 5.0, nullptr, 0, [&](uint32_t it) {
                if (it == 2) {
                  query_fire.store(true, std::memory_order_release);
                  // Batch 2 ends only once the query is queued, so the drain right after it runs the query
                  // (deterministic: no sleep, no race with batch 3).
                  (void)spin_until([&] { return core3->queries_pending() || give_up.load(); });
                }
              });
        },
        st, o);
    CHECK(st.ok());
    CHECK(core3->build("{}", {}).ok());
    CHECK(wait_core_state(*core3, api::JobState::kReady));
    const uint64_t g3 = core3->generation();
    std::thread qt3([&] {
      if (!spin_until([&] { return query_fire.load(std::memory_order_acquire) || give_up.load(); }) ||
          !query_fire.load(std::memory_order_acquire))
        return;  // iteration 2 never came: the checks below fail
      api::NodeQuery q;
      q.path = "-";
      q.fields = api::kValues;
      q.allow_stale_values = false;
      (void)core3->query(g3, 1, [&](session::SolveBackend& b) { (void)b.node(q); });
      query_done.store(true, std::memory_order_release);
    });
    t = {};
    t.target_metric = 0;
    t.max_iterations = 100;
    t.max_seconds = 6.5;  // 2 iters (2.0 s) + query pass (5.0 s) = 7.0 s >= 6.5 s!
    CHECK(core3->go(t).ok());
    CHECK(wait_core_state(*core3, api::JobState::kFinished));
    const api::Progress fin3 = core3->progress(UINT64_MAX);
    give_up.store(true);
    CHECK(close_and_join(core3));  // the worker is gone before core3, query_fire and give_up go out of scope
    qt3.join();
    CHECK(query_done.load());
    CHECK(fin3.stop_reason == "max seconds");
    CHECK_EQ(fin3.iteration, 2u);  // stopped right after the query's pass pushed elapsed_s to 7.0 s
    CHECK_NEAR(fin3.elapsed_s, 7.0, 1e-9);

    // 6d: Auto pass while Running counts toward elapsed_s & max_seconds.
    FakeClock clk4;
    FakeStats stats4;
    o.clock_seconds = [&clk4] { return clk4.read(); };
    auto core4 = session::JobCore::create(
        "fake",
        [&](const std::string&, api::Status&) { return std::make_unique<FakeClockBackend>(clk4, stats4, 1.0, 0.0, 5.0); },
        st, o);
    CHECK(st.ok());
    api::ValueRefreshOptions on4;
    on4.enabled = true;
    on4.min_interval_s = 2.0;
    on4.min_iteration_fraction = 0.0;
    on4.max_time_share = 0.50;
    CHECK(core4->set_value_refresh(on4).ok());
    CHECK(core4->build("{}", {}).ok());
    CHECK(wait_core_state(*core4, api::JobState::kReady));
    t = {};
    t.target_metric = 0;
    t.max_iterations = 100;
    t.max_seconds = 6.5;  // 2 iters (2.0 s) + auto pass (5.0 s) = 7.0 s >= 6.5 s!
    CHECK(core4->go(t).ok());
    CHECK(wait_core_state(*core4, api::JobState::kFinished));
    const api::Progress fin4 = core4->progress(UINT64_MAX);
    core4->close();
    CHECK(fin4.stop_reason == "max seconds");
    CHECK_EQ(fin4.iteration, 2u);
    CHECK_NEAR(fin4.elapsed_s, 7.0, 1e-9);
    CHECK_EQ(fin4.auto_value_passes, 1u);
    CHECK_NEAR(fin4.auto_value_pass_s, 5.0, 1e-9);
  }

  // Nit 5: throwing value_pass() logs an error line for both manual Refresh and auto pass without crashing.
  {
    FakeClock clk;
    FakeStats stats;
    session::JobCoreOptions o;
    o.fixed_batch = 1;
    o.check_every = 100;
    o.clock_seconds = [&clk] { return clk.read(); };
    api::Status st;
    auto core = session::JobCore::create(
        "fake",
        [&](const std::string&, api::Status&) {
          return std::make_unique<FakeClockBackend>(clk, stats, 1.0, 0.0, 1.0, nullptr, 0,
                                                    std::function<void(uint32_t)>{}, /*throw_on_pass=*/true);
        },
        st, o);
    CHECK(st.ok());
    CHECK(core->build("{}", {}).ok());
    CHECK(wait_core_state(*core, api::JobState::kReady));

    // Manual Refresh while Ready throws -> logs "Value pass failed: synthetic value pass failure".
    CHECK(core->request_value_pass().ok());
    CHECK(core->query(core->generation(), 1, [](session::SolveBackend&) {}) == api::Code::kOk);
    CHECK(core->query(core->generation(), 2, [](session::SolveBackend&) {}) == api::Code::kOk);
    api::Progress p1 = core->progress(0);
    bool saw_manual_log = false;
    for (const auto& line : p1.log)
      if (line.find("Value pass failed: synthetic value pass failure") != std::string::npos) saw_manual_log = true;
    CHECK(saw_manual_log);

    // Auto pass while Running throws -> logs "Auto value pass failed: synthetic value pass failure".
    api::ValueRefreshOptions on;
    on.enabled = true;
    on.min_interval_s = 2.0;
    on.min_iteration_fraction = 0.0;
    on.max_time_share = 0.50;
    CHECK(core->set_value_refresh(on).ok());
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 5;
    CHECK(core->go(t).ok());
    // Note: finish_stop's value_pass also throws -> job ends in kFailed after reaching max_iterations.
    (void)wait_core_state(*core, api::JobState::kFinished);  // returns at kFailed too
    api::Progress p2 = core->progress(0);
    core->close();
    bool saw_auto_log = false;
    for (const auto& line : p2.log)
      if (line.find("Auto value pass failed: synthetic value pass failure") != std::string::npos) saw_auto_log = true;
    CHECK(saw_auto_log);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 6. Public facade Job::set_value_refresh validation, lifecycle (all states), and live HU solve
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

  // Accepted in kEmpty, kReady, kRunning, kStopped, kFinished; returns kStale after close().
  api::ValueRefreshOptions on;
  on.enabled = true;
  on.min_interval_s = 0.001;
  on.min_iteration_fraction = 0.10;
  on.max_time_share = 0.10;
  // 1) kEmpty
  CHECK(job->progress(UINT64_MAX).state == api::JobState::kEmpty);
  CHECK(job->set_value_refresh(on).ok());

  api::EngineOptions eo;
  eo.threads = 2;
  eo.engine_json = R"({"backend":"cpu","isomorphism":true})";
  CHECK(job->build(kIsoFlopSpot, eo).ok());
  for (int i = 0; i < 5000 && job->progress(UINT64_MAX).state != api::JobState::kReady; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  // 2) kReady
  CHECK(job->progress(UINT64_MAX).state == api::JobState::kReady);
  CHECK(job->set_value_refresh(on).ok());
  CHECK(job->progress(UINT64_MAX).state == api::JobState::kReady);

  // 3) kRunning -> stop -> kStopped
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 10000;
  CHECK(job->go(t).ok());
  CHECK(job->progress(UINT64_MAX).state == api::JobState::kRunning);
  on.min_interval_s = 0.002;
  CHECK(job->set_value_refresh(on).ok());
  CHECK(job->stop().ok());
  for (int i = 0; i < 10000 && job->progress(UINT64_MAX).state != api::JobState::kStopped; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  // 4) kStopped
  CHECK(job->progress(UINT64_MAX).state == api::JobState::kStopped);
  on.min_interval_s = 0.001;
  CHECK(job->set_value_refresh(on).ok());

  // 5) Continue to kFinished
  const uint32_t cur_it = job->progress(UINT64_MAX).iteration;
  t.max_iterations = std::max(cur_it + 5, 25u);
  CHECK(job->go(t).ok());
  for (int i = 0; i < 10000 && job->progress(UINT64_MAX).state != api::JobState::kFinished; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  const api::Progress fin = job->progress(UINT64_MAX);
  CHECK(fin.state == api::JobState::kFinished);
  CHECK_EQ(fin.iteration, t.max_iterations);
  CHECK_EQ(fin.values_iteration, t.max_iterations);
  CHECK(job->set_value_refresh(on).ok());  // accepted in kFinished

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

  // 6) kClosed -> kStale
  CHECK(job->close().ok());
  CHECK(job->set_value_refresh(on).code == api::Code::kStale);
}
