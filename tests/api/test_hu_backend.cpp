// E1 / E2 through JobCore with the real engine (HuBackend): the C8 state machine with Build allocating,
// batched Go / Stop / continue equal to one iterate(n), the exploitability schedule and metrics, the value
// pass at stop and on request, runtime performance profiles (threads and QoS), the hybrid -> cpu fallback,
// the warming-GPU phase, and NodeView values (C5) against the engine's root values.
#include <pthread.h>
#if defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cmath>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <thread>

#include "../test_framework.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"  // GPUSOLVER_HAS_GPU_DEVICE
#include "hybrid/device_memory.hpp"
#include "session/hu_backend.hpp"
#include "session/job_core.hpp"
#include "spot/spot.hpp"
#if defined(__APPLE__) || defined(__linux__)
#include "gqos.hpp"
#endif

using namespace gs;
using session::HuBackend;
using session::JobCore;

namespace {

const char* kRiverSpot =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":200},{"id":"BTN","role":"IP","stack":200}],)"
    R"("start":{"street":"river","board":"QsJh2h8d3c","pot":100,"committed":{"BB":50,"BTN":50}},)"
    R"("ranges":{"BB":"QQ,JJ,AQs,KQs,T9s,76s,A2s","BTN":"AA,KK,AJs,QJs,A5s,T8s"},)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"river":[{"seat":"BB","bet":"50,100","raise":"2x"},)"
    R"({"seat":"BTN","bet":"50,100","raise":"2x"}]}}})";

const char* kTurnSpot =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":150},{"id":"BTN","role":"IP","stack":150}],)"
    R"("start":{"street":"turn","board":"QsJh2h8d","pot":60},)"
    R"("ranges":{"BB":"AA,QQ,JJ,AQs,KQs,JTs,T9s,98s,A5s","BTN":"KK,JJ,TT,AJs,KQs,QJs,98s,87s,AK"},)"
    R"("tree":{"kind":"sizes","sizes":{"turn":[{"seat":"BB","bet":"50","raise":"2.5x"},{"seat":"BTN","bet":"50","raise":"2.5x"}],)"
    R"("river":[{"seat":"BB","bet":"75","raise":""},{"seat":"BTN","bet":"75","raise":""}]}}})";

// Flop QsJh2h: clubs and diamonds are interchangeable, so with isomorphism one of 8c / 8d is solved through
// the other.
const char* kFlopSpot =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":80},{"id":"BTN","role":"IP","stack":80}],)"
    R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
    R"("ranges":{"BB":"AA,KK,KQs,JTs,T9s,A5s","BTN":"QQ,JJ,AKs,98s,KJs,AK"},)"
    R"("tree":{"kind":"sizes","sizes":{"flop":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}],)"
    R"("turn":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}],)"
    R"("river":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}]}}})";

std::string read_file(const std::string& path) {
  std::ifstream f(path);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

std::shared_ptr<JobCore> make_job(session::JobCoreOptions opts = {}) {
  api::Status st;
  auto core = JobCore::create(
      "hu_postflop",
      [](const std::string&, api::Status&) -> std::unique_ptr<session::SolveBackend> {
        return std::make_unique<HuBackend>();
      },
      st, opts);
  CHECK(st.ok());
  return core;
}

bool wait_for(const std::shared_ptr<JobCore>& job, const std::function<bool(const api::Progress&)>& pred,
              double seconds = 60) {
  const auto t0 = std::chrono::steady_clock::now();
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < seconds) {
    if (pred(job->progress(UINT64_MAX))) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return false;
}
bool wait_state(const std::shared_ptr<JobCore>& job, api::JobState s, double seconds = 60) {
  return wait_for(job, [&](const api::Progress& p) { return p.state == s; }, seconds);
}

std::vector<std::string> all_log(const std::shared_ptr<JobCore>& job) { return job->progress(0).log; }
int log_index(const std::vector<std::string>& log, const std::string& prefix) {
  for (size_t i = 0; i < log.size(); ++i)
    if (log[i].rfind(prefix, 0) == 0) return int(i);
  return -1;
}
double metric(const api::Progress& p, const std::string& id) {
  for (const auto& m : p.metrics)
    if (m.id == id) return m.value;
  return std::nan("");
}

api::EngineOptions cpu_options(int threads = 4) {
  api::EngineOptions o;
  o.threads = threads;
  o.engine_json = R"({"backend":"cpu","isomorphism":true})";
  return o;
}

// Runs fn(HuBackend&) on the worker (between batches).
api::Code with_backend(const std::shared_ptr<JobCore>& job, const std::function<void(HuBackend&)>& fn) {
  return job->query(job->generation(), 0, [&](session::SolveBackend& b) { fn(dynamic_cast<HuBackend&>(b)); });
}

}  // namespace

TEST(api_hu_spot_golden) {
  const session::HuSpot s =
      session::compile_hu_spot(read_file(std::string(GPUSOLVER_SOURCE_DIR) + "/schemas/examples/S3_QsJh2h.ispot"));
  CHECK(s.board == *parse_cards("QsJh2h"));
  CHECK_EQ(s.config.starting_pot, 55);
  CHECK_EQ(s.config.effective_stack, 975);
  CHECK(s.seat_ids[0] == "BB" && s.seat_ids[1] == "BTN");
  // bench/solve's S3: flop 33%, turn / river 75% + 3x, thresholds 1.5 / 0.15 / 0.1.
  TreeConfig b;
  b.initial_street = Street::kFlop;
  b.starting_pot = 55;
  b.effective_stack = 975;
  b.set_sizes(Street::kFlop, BetSizeOptions::parse("33%", ""));
  b.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  b.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "3x"));
  CHECK(s.config.sizes == b.sizes);
  CHECK(s.config.add_allin_threshold == 1.5 && s.config.force_allin_threshold == 0.15 &&
        s.config.merging_threshold == 0.1);
  CHECK(!s.config.donk_sizes[1] && !s.config.donk_sizes[2]);
  CHECK(ActionTree(s.config).size() == ActionTree(b).size());
  // Errors name the field.
  bool threw = false;
  try {
    session::compile_hu_spot(R"({"schema":"gs.spot/1"})");
  } catch (const std::invalid_argument& e) {
    threw = std::string(e.what()).rfind("/game: ", 0) == 0;  // check_spot reports /game first
  }
  CHECK(threw);
}

// D34: Build constructs the solver and allocates the arena; "Build tree OK!" follows "Allocated"; Ready is
// browsable with uniform strategies and no values; Go runs to the target; Finished has fresh values whose
// root seat EVs equal the engine's root_values() and the progress metrics.
TEST(api_hu_job_lifecycle_river) {
  auto job = make_job();
  CHECK(job->build(kRiverSpot, cpu_options()).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  const auto log = all_log(job);
  const int tree = log_index(log, "Building tree..."), alloc = log_index(log, "Allocated"),
            ok = log_index(log, "Build tree OK!");
  CHECK(tree >= 0 && alloc > tree && ok > alloc);
  // The tree statistics come before the allocation starts (D34: the allocation can take seconds on S4).
  const int allocating = log_index(log, "Allocating (");
  CHECK(allocating > tree && alloc > allocating);
  api::Progress p = job->progress(UINT64_MAX);
  CHECK(p.memory_bytes > 0);
  CHECK(p.backend == "cpu");
  CHECK_EQ(p.values_iteration, 0u);
  const uint64_t gen = job->generation();
  api::NodeView root;
  api::NodeQuery q;
  q.path = "-";
  q.fields = api::kStrategy | api::kReach | api::kValues | api::kEquity;
  CHECK(job->query(gen, 1, [&](session::SolveBackend& b) { root = b.node(q); }) == api::Code::kOk);
  CHECK(root.status.ok());
  CHECK_EQ(root.iteration, 0u);
  CHECK_EQ(root.header.actor, 0);
  CHECK(!root.header.actions.empty());
  CHECK_EQ(root.strategy.size(), root.header.actions.size() * size_t(api::kNumCombos));
  for (size_t c = 0; c < size_t(api::kNumCombos); ++c)
    if (root.present[c]) CHECK_NEAR(root.strategy[c], 1.0 / root.header.actions.size(), 1e-6);
  // No value pass yet and stale values allowed: EV vectors empty (nodeview.md §6); equity is current.
  CHECK_EQ(root.values_iteration, 0u);
  CHECK(root.ev.empty() && root.seat_ev.empty());
  CHECK_EQ(root.equity.size(), size_t(2 * api::kNumCombos));
  CHECK_NEAR(root.seat_equity[0] + root.seat_equity[1], 1.0, 1e-4);

  api::Targets t;
  t.target_metric = 1.0;  // % pot
  t.max_iterations = 2000;
  CHECK(job->go(t).ok());
  CHECK(wait_state(job, api::JobState::kFinished));
  p = job->progress(0);
  CHECK(p.stop_reason == "accuracy reached");
  CHECK(metric(p, "exploitability_pct") <= 1.0);
  CHECK_EQ(p.values_iteration, p.iteration);
  const double ev0 = metric(p, "ev_seat0"), ev1 = metric(p, "ev_seat1");
  CHECK_NEAR(ev0 + ev1, 100.0, 1e-3);
  CHECK(metric(p, "mes_seat0") >= ev0 - 1e-4 && metric(p, "mes_seat1") >= ev1 - 1e-4);
  CHECK_NEAR(metric(p, "exploitability_chips"),
             0.5 * (metric(p, "mes_seat0") + metric(p, "mes_seat1") - 100.0), 1e-6);
  CHECK(log_index(p.log, "Go: target 1") >= 0);
  CHECK(log_index(p.log, "Finished: accuracy reached.") >= 0);
  CHECK(log_index(p.log, "Results: ") >= 0);

  RootValues rv;
  q.fields = api::kValues | api::kActionValues | api::kEquity | api::kReach | api::kStrategy;
  CHECK(with_backend(job, [&](HuBackend& b) {
          rv = b.solver().root_values();
          root = b.node(q);
        }) == api::Code::kOk);
  CHECK_EQ(root.values_iteration, p.iteration);
  CHECK(!root.values_stale);
  for (int s = 0; s < 2; ++s) CHECK_NEAR(root.seat_ev[size_t(s)], rv.game_value[s], 1e-4);
  CHECK_NEAR(root.seat_ev[0], ev0, 1e-9);
  CHECK_NEAR(root.seat_ev[0] + root.seat_ev[1], 100.0, 1e-3);
  // Per-action EV identities (nodeview.md §5): sum_a strategy x action_ev = ev per hand, and the
  // matchup-weighted action frequencies recombine action_ev_avg into seat_ev.
  const size_t k = root.header.actions.size(), C = size_t(api::kNumCombos);
  CHECK_EQ(root.action_ev.size(), k * C);
  for (size_t c = 0; c < C; ++c) {
    if (!root.present[c]) continue;
    double mix = 0;
    for (size_t a = 0; a < k; ++a) mix += double(root.strategy[a * C + c]) * root.action_ev[a * C + c];
    CHECK_NEAR(mix, root.ev[c], 1e-3);
  }
  double fsum = 0, avg = 0;
  {
    // f_a = sum_c w sigma_a / sum_c w with w = reach x matchups; recompute matchups through the backend.
    api::NodeQuery qm = q;
    qm.fields |= api::kMatchups;
    api::NodeView vm;
    with_backend(job, [&](HuBackend& b) { vm = b.node(qm); });
    double W = 0;
    std::vector<double> fa(k, 0.0);
    for (size_t c = 0; c < C; ++c) {
      const double w = double(vm.reach[c]) * vm.matchups[c];
      W += w;
      for (size_t a = 0; a < k; ++a) fa[a] += w * vm.strategy[a * C + c];
    }
    for (size_t a = 0; a < k; ++a) {
      fsum += fa[a] / W;
      avg += fa[a] / W * vm.action_ev_avg[a];
    }
  }
  CHECK_NEAR(fsum, 1.0, 1e-6);
  CHECK_NEAR(avg, root.seat_ev[0], 1e-3);
  // Equity: per hand in [0, 1]; the two seats' range equities sum to 1.
  CHECK_NEAR(root.seat_equity[0] + root.seat_equity[1], 1.0, 1e-4);
  // A deeper node: line headers, the pot and the uncalled bet in the pot. OOP's most frequent bet (a node
  // the solved strategy never reaches has no matchups: seat EVs are 0 there).
  size_t bet = 1;
  for (size_t a = 2; a < k; ++a)
    if (root.header.action_freq[a] > root.header.action_freq[bet]) bet = a;
  CHECK(root.header.action_freq[bet] > 0.05);
  api::NavResult nav;
  q.path = root.header.actions[bet].token;
  CHECK(job->query(gen, 2, [&](session::SolveBackend& b) { nav = b.navigate(q); }) == api::Code::kOk);
  CHECK(nav.status.ok());
  CHECK_EQ(nav.line.size(), size_t(2));
  CHECK_EQ(nav.line[0].taken, int(bet));
  CHECK_EQ(nav.node.header.actor, 1);
  const int64_t size = root.header.actions[bet].street_to;  // 50 or 100 into 100
  CHECK_EQ(nav.node.header.pot, 100 + size);
  CHECK(nav.node.header.pio_id == "r:0:b" + std::to_string(size));
  CHECK_NEAR(root.header.actions[bet].pot_fraction, double(size) / 100.0, 1e-12);
  CHECK_NEAR(nav.node.seat_ev[0] + nav.node.seat_ev[1], double(100 + size), 1e-3);
  job->close();
}

// Rake: the exploitability metrics are Solver::exploitability() (nodeview.md §5), not (br0 + br1) / 2,
// which is short by half the expected rake (about 1.5 chips here), so the target stopped the solve while the
// real exploitability was still above it (on wider raked spots the short form is negative and the solve
// stopped at the first measurement).
TEST(api_hu_raked_exploitability) {
  std::string spot = kRiverSpot;
  const std::string game = R"("game":{"variant":"nlhe","bb":2,"chip_unit":1)";
  spot.replace(spot.find(game), game.size(), game + R"(,"rake":{"pct":5,"cap":3})");
  session::JobCoreOptions o;
  o.fixed_batch = 10;  // first measurement at iteration 10 (check_every)
  auto job = make_job(o);
  CHECK(job->build(spot, cpu_options(2)).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  api::Targets t;
  t.target_metric = 1.0;  // % pot
  t.max_iterations = 2000;
  CHECK(job->go(t).ok());
  CHECK(wait_state(job, api::JobState::kFinished));
  const api::Progress p = job->progress(0);
  CHECK(p.stop_reason == "accuracy reached");
  CHECK(p.iteration > o.fixed_batch);
  CHECK(!p.trace_value.empty());
  for (const double v : p.trace_value) CHECK(v >= 0);
  CHECK(p.trace_value.front() > t.target_metric);
  const double pct = metric(p, "exploitability_pct"), chips = metric(p, "exploitability_chips");
  CHECK(pct >= 0 && pct <= 1.0);
  CHECK_NEAR(pct, chips, 1e-12);  // pot 100
  double want = -1, want_pct = -1;
  uint32_t it = 0;
  CHECK(with_backend(job, [&](HuBackend& b) {
          it = b.solver().iterations();
          want = b.solver().exploitability();
          want_pct = b.solver().exploitability_pct();
        }) == api::Code::kOk);
  CHECK_EQ(it, p.iteration);
  CHECK_NEAR(chips, want, 1e-9);
  CHECK_NEAR(pct, want_pct, 1e-9);
  CHECK(want_pct <= t.target_metric);  // the target holds for the real exploitability
  // The short form misses the expected rake (seat EVs no longer sum to the pot).
  const double ev0 = metric(p, "ev_seat0"), ev1 = metric(p, "ev_seat1");
  CHECK(ev0 + ev1 < 100.0 - 0.5);
  CHECK(0.5 * (metric(p, "mes_seat0") + metric(p, "mes_seat1") - 100.0) < chips - 0.25);
  job->close();
}

// Go in batches, Stop and Go again: the result is bitwise one iterate(n) of the engine (gui.md §3.10).
TEST(api_hu_stop_continue_equivalence) {
  session::JobCoreOptions o;
  o.fixed_batch = 3;
  auto job = make_job(o);
  CHECK(job->build(kTurnSpot, cpu_options(3)).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  api::Targets t;
  t.target_metric = 1e-9;
  t.max_iterations = 5;
  CHECK(job->go(t).ok());
  CHECK(wait_state(job, api::JobState::kFinished));
  CHECK_EQ(job->progress(UINT64_MAX).iteration, 5u);
  t.max_iterations = 11;
  CHECK(job->go(t).ok());
  CHECK(wait_state(job, api::JobState::kFinished));
  CHECK_EQ(job->progress(UINT64_MAX).iteration, 11u);

  std::vector<float> got;
  CHECK(with_backend(job, [&](HuBackend& b) {
          for (const NodeRef r : b.solver().decision_instances()) {
            const auto v = b.solver().average_strategy(r);
            got.insert(got.end(), v.begin(), v.end());
          }
        }) == api::Code::kOk);
  const session::HuSpot sp = session::compile_hu_spot(kTurnSpot);
  const ActionTree tree(sp.config);
  CpuSolverOptions co;
  co.use_isomorphism = true;
  co.num_threads = 7;
  CpuSolver ref(tree, sp.board,
                {private_hands(Range::parse(sp.range_text[0]), mask_of(sp.board)),
                 private_hands(Range::parse(sp.range_text[1]), mask_of(sp.board))},
                co);
  ref.iterate(11);
  std::vector<float> want;
  for (const NodeRef r : ref.decision_instances()) {
    const auto v = ref.average_strategy(r);
    want.insert(want.end(), v.begin(), v.end());
  }
  CHECK(got == want);
  job->close();
}

// Performance profiles at runtime: thread count and the QoS of the pool and of the worker (participant 0).
TEST(api_hu_set_performance_runtime) {
  auto job = make_job();
  api::EngineOptions eo = cpu_options(0);
  eo.perf = api::Performance::kBalanced;
  CHECK(job->build(kTurnSpot, eo).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  std::optional<gs::ThreadQos> q;
  with_backend(job, [&](HuBackend&) { q = gs::current_thread_qos(); });
  CHECK(q == gs::ThreadQos::kUserInitiated);  // Default profile: one level below the main thread
  api::Targets t;
  t.target_metric = 1e-9;
  t.max_iterations = 100000;
  CHECK(job->go(t).ok());
  CHECK(job->set_performance(api::Performance::kBackground, 2).ok());
  CHECK(wait_for(job, [](const api::Progress& p) { return p.threads == 2 && p.perf == api::Performance::kBackground; }));
  int n = 0;
  with_backend(job, [&](HuBackend& b) {
    q = gs::current_thread_qos();
    n = b.solver().num_threads();
  });
  CHECK(q == gs::ThreadQos::kUtility);
  CHECK_EQ(n, 2);
  CHECK(job->set_performance(api::Performance::kMax, 0).ok());
  CHECK(wait_for(job, [](const api::Progress& p) { return p.perf == api::Performance::kMax; }));
  with_backend(job, [&](HuBackend&) { q = gs::current_thread_qos(); });
  // Linux classes are nice values, which a lowered thread cannot undo without privileges: the job hands
  // itself over to a fresh thread at the base priority (JobCore::worker_main), so Max is reached all the
  // same.
  CHECK(q == gs::ThreadQos::kUserInteractive);
#if defined(__linux__)
  int nice = -100;
  with_backend(job, [&](HuBackend&) { nice = getpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid))); });
  CHECK_EQ(nice, gs::thread_qos_nice(gs::ThreadQos::kUserInteractive));
#endif
  CHECK(job->stop().ok());
  CHECK(wait_state(job, api::JobState::kStopped));
  job->close();
}

// A document's job builds again with a higher profile after a lower one (Linux: the lowered job thread
// cannot go back up by itself and is replaced; review finding on eng/followups).
TEST(api_hu_rebuild_raises_class) {
  for (const api::Performance first : {api::Performance::kBalanced, api::Performance::kBackground}) {
    auto job = make_job();
    api::EngineOptions eo = cpu_options(2);
    eo.perf = first;
    CHECK(job->build(kTurnSpot, eo).ok());
    CHECK(wait_state(job, api::JobState::kReady));
    std::optional<gs::ThreadQos> q;
    with_backend(job, [&](HuBackend&) { q = gs::current_thread_qos(); });
    CHECK(q ==
          (first == api::Performance::kBalanced ? gs::ThreadQos::kUserInitiated : gs::ThreadQos::kUtility));
    eo.perf = api::Performance::kMax;
    CHECK(job->build(kTurnSpot, eo).ok());
    CHECK(wait_state(job, api::JobState::kReady));
    int nice = -100;
    with_backend(job, [&](HuBackend&) {
      q = gs::current_thread_qos();
#if defined(__linux__)
      nice = getpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)));
#endif
    });
    CHECK(q == gs::ThreadQos::kUserInteractive);
    CHECK(job->progress(0).perf == api::Performance::kMax);
#if defined(__linux__)
    CHECK_EQ(nice, gs::thread_qos_nice(gs::ThreadQos::kUserInteractive));
#else
    (void)nice;
#endif
    // The solve still runs on the new thread.
    api::Targets t;
    t.target_metric = 1e-9;
    t.max_iterations = 3;
    CHECK(job->go(t).ok());
    CHECK(wait_state(job, api::JobState::kFinished));
    CHECK_EQ(job->progress(0).iteration, 3u);
    job->close();
  }
}

// Values while running: a Refresh (request_value_pass) or a query with allow_stale_values = false runs a pass
// between batches; the progress board reports its iteration.
TEST(api_hu_value_refresh_while_running) {
  auto job = make_job();
  CHECK(job->build(kTurnSpot, cpu_options()).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  api::Targets t;
  t.target_metric = 1e-9;
  t.max_iterations = 100000;
  CHECK(job->go(t).ok());
  CHECK(wait_for(job, [](const api::Progress& p) { return p.iteration >= 5; }));
  CHECK(job->request_value_pass().ok());
  CHECK(wait_for(job, [](const api::Progress& p) { return p.values_iteration > 0; }));
  api::NodeView v;
  api::NodeQuery q;
  q.path = "-";
  CHECK(job->query(job->generation(), 2, [&](session::SolveBackend& b) { v = b.node(q); }) == api::Code::kOk);
  q.path = v.header.action_freq[0] >= v.header.action_freq[1] ? "X" : v.header.actions[1].token;
  const double pot = q.path == "X" ? 60.0 : 60.0 + double(v.header.actions[1].street_to);
  q.fields = api::kValues;
  q.allow_stale_values = false;
  CHECK(job->query(job->generation(), 3, [&](session::SolveBackend& b) { v = b.node(q); }) == api::Code::kOk);
  CHECK(v.status.ok());
  CHECK_EQ(v.values_iteration, v.iteration);
  CHECK(!v.values_stale);
  CHECK_NEAR(v.seat_ev[0] + v.seat_ev[1], pot, 1e-3);
  CHECK(job->stop().ok());
  CHECK(wait_state(job, api::JobState::kStopped));
  const api::Progress p = job->progress(0);
  CHECK_EQ(p.values_iteration, p.iteration);
  CHECK(log_index(p.log, "Stopped: user.") >= 0);
  job->close();
}

TEST(api_hu_hybrid_fallback_and_failures) {
  auto job = make_job();
  api::EngineOptions eo = cpu_options(2);
  eo.engine_json = R"({"backend":"hybrid","_test_fail_hybrid":true})";
  CHECK(job->build(kRiverSpot, eo).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  api::Progress p = job->progress(0);
  CHECK(p.backend == "cpu");
#if GPUSOLVER_HAS_GPU_DEVICE
  CHECK(log_index(p.log, "hybrid unavailable (HybridSolver: test-induced failure); using cpu") >= 0);
#else
  CHECK(log_index(p.log, "hybrid unavailable (built without a GPU backend); using cpu") >= 0);
#endif
  // A bad spot fails the build with the field in the message, and Build is accepted again from Failed.
  std::string bad = kRiverSpot;
  bad.replace(bad.find("QQ,JJ"), 5, "QQ,ZZ");
  CHECK(job->build(bad, cpu_options()).ok());
  CHECK(wait_state(job, api::JobState::kFailed));
  p = job->progress(0);
  CHECK(p.error.message.find("ZZ") != std::string::npos);
  CHECK(log_index(p.log, "Build failed: ") >= 0);
  CHECK(job->build(kRiverSpot, cpu_options()).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  job->close();
}

#if GPUSOLVER_HAS_GPU_DEVICE
// The automatic backend (spot::auto_backend): engine options without "backend" let the engine pick cpu where
// the hybrid would not pay off (this small turn spot's arena fits any CPU's cache); an explicit "hybrid" is
// respected (api_hu_hybrid_warmup).
TEST(api_hu_automatic_backend) {
  const spot::GpuLimits gpu = spot::gpu_limits();
  if (gpu.device.empty() || platform::last_level_cache_bytes() == 0) {
    std::printf("  (skipped: no GPU device or cache size unknown)\n");
    return;
  }
  auto job = make_job();
  api::EngineOptions eo = cpu_options(2);
  eo.engine_json = R"({"isomorphism":true})";
  CHECK(job->build(kTurnSpot, eo).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  const api::Progress p = job->progress(0);
  CHECK(p.backend == "cpu");
  CHECK(log_index(p.log, "Automatic backend: cpu (the arena, ") >= 0);
  CHECK(log_index(p.log, "hybrid unavailable") < 0);
  job->close();
}

#if GPUSOLVER_HAS_CUDA
// E10: a device allocation failure while apply_locks uploads the device's copies of the locked rows is
// kOutOfMemory and changes nothing (get_locks empty, the device memory as before); the same document then
// applies.
TEST(api_hu_cuda_lock_allocation_failure_changes_nothing) {
  auto& ledger = hybrid::DeviceMemoryLedger::process();
  const size_t start = ledger.in_use();
  auto job = make_job();
  api::EngineOptions eo = cpu_options(2);
  eo.engine_json = R"({"backend":"hybrid"})";
  CHECK(job->build(kTurnSpot, eo).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  if (job->progress(0).backend != "hybrid") {
    std::printf("  (skipped: no CUDA device)\n");
    job->close();
    return;
  }
  // Every instance of OOP's first river decision, 50 / 50 (check, bet) with every combo.
  std::string row = "[";
  for (int c = 0; c < int(api::kNumCombos); ++c) row += c ? ",1" : "1";
  row += "]";
  const std::string doc = R"({"schema":"gs.locks/1","locks":[{"path":"X/X/D*","all_runouts":true,"strategy":[)" +
                          row + "," + row + "]}]}";
  const size_t before = ledger.in_use();
  ledger.fail_after = 0;
  const api::LockResult r = job->locks(doc, true);
  ledger.fail_after = -1;
  std::printf("    refused: %d %s\n", int(r.status.code), r.status.message.c_str());
  CHECK(r.status.code == api::Code::kOutOfMemory);
  CHECK(!r.applied);
  CHECK(job->locks_json().empty());
  CHECK_EQ(ledger.in_use(), before);
  const api::LockResult ok = job->locks(doc, true);
  CHECK(ok.status.ok() && ok.applied);
  CHECK(!job->locks_json().empty());
  CHECK(ledger.in_use() > before);
  api::Targets t;
  t.target_metric = 1e-9;
  t.max_iterations = 4;
  CHECK(job->go(t).ok());
  CHECK(wait_state(job, api::JobState::kFinished));
  job->close();
  job.reset();
  // The solver goes with the job (and its worker): wait for its device memory, so the next test starts from the
  // same ledger.
  for (int i = 0; i < 1000 && ledger.in_use() != start; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK_EQ(ledger.in_use(), start);
}

// A device allocation failure while the hybrid is set up (another process took the memory) falls back to cpu
// cleanly: the job builds and solves, the failed solver's device memory is returned (the process ledger is
// back where it was), the setup gate is released, and the next hybrid build gets the GPU (device_memory.hpp).
TEST(api_hu_cuda_allocation_failure_falls_back) {
  auto& ledger = hybrid::DeviceMemoryLedger::process();
  const size_t before = ledger.in_use();
  auto job = make_job();
  api::EngineOptions eo = cpu_options(2);
  eo.engine_json = R"({"backend":"hybrid"})";
  ledger.fail_after = 1;  // the second device allocation of the setup fails
  CHECK(job->build(kTurnSpot, eo).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  ledger.fail_after = -1;
  api::Progress p = job->progress(0);
  if (log_index(p.log, "hybrid unavailable (HybridSolver: no CUDA device)") >= 0) {
    std::printf("  (skipped: no CUDA device)\n");
    job->close();
    return;
  }
  CHECK(p.backend == "cpu");
  CHECK(log_index(p.log, "hybrid unavailable (HybridSolver (CUDA): allocating ") >= 0);
  CHECK_EQ(ledger.in_use(), before);
  api::Targets t;
  t.target_metric = 1e-9;
  t.max_iterations = 4;
  CHECK(job->go(t).ok());
  CHECK(wait_state(job, api::JobState::kFinished));
  CHECK(job->build(kTurnSpot, eo).ok());  // the gate is free and the memory is back: the GPU again
  CHECK(wait_state(job, api::JobState::kReady));
  p = job->progress(0);
  CHECK(p.backend == "hybrid");
  CHECK(ledger.in_use() > before);
  job->close();
}
#endif

// A hybrid solve shows the "warming GPU" phase during its first batch and logs it.
TEST(api_hu_hybrid_warmup) {
  auto job = make_job();
  api::EngineOptions eo = cpu_options(4);
  eo.engine_json = R"({"backend":"hybrid"})";
  CHECK(job->build(kTurnSpot, eo).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  if (job->progress(0).backend != "hybrid") {
    std::printf("  (skipped: no GPU device)\n");
    return;
  }
  api::Targets t;
  t.target_metric = 1e-9;
  t.max_iterations = 6;
  CHECK(job->go(t).ok());
  CHECK(wait_state(job, api::JobState::kFinished));
  const api::Progress p = job->progress(0);
  CHECK(log_index(p.log, "Warming GPU... done in") >= 0);
  CHECK(log_index(p.log, "Warming GPU...") == log_index(p.log, "Warming GPU... done in"));  // one line
  CHECK(p.phase.empty());
  CHECK_NEAR(metric(p, "ev_seat0") + metric(p, "ev_seat1"), 60.0, 1e-3);
  job->close();
}
#endif

TEST(api_hu_chance_view) {
  auto job = make_job();
  CHECK(job->build(kTurnSpot, cpu_options()).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  api::ChanceView cv;
  CHECK(job->query(job->generation(), 1, [&](session::SolveBackend& b) { cv = b.chance("X/X"); }) == api::Code::kOk);
  CHECK(cv.status.ok());
  CHECK(cv.street == api::Street::kRiver);
  CHECK_EQ(cv.cards.size(), size_t(52));
  int dead = 0, dealt = 0, iso = 0;
  for (const auto& c : cv.cards) {
    dead += c.state == api::CardState::kDead;
    dealt += c.state == api::CardState::kDealt;
    iso += c.state == api::CardState::kIsomorphic;
    if (c.state == api::CardState::kIsomorphic) CHECK(c.representative >= 0 && c.representative != c.card);
  }
  CHECK_EQ(dead, 4);
  CHECK_EQ(dealt + iso, 48);
  api::NodeView v;
  api::NodeQuery q;
  q.path = "X/X/D9c";  // not a board card; dealt or solved through a representative
  CHECK(job->query(job->generation(), 2, [&](session::SolveBackend& b) { v = b.node(q); }) == api::Code::kOk);
  CHECK(v.status.ok() || v.status.code == api::Code::kNotFound);
  q.path = "X/B999";
  CHECK(job->query(job->generation(), 3, [&](session::SolveBackend& b) { v = b.node(q); }) == api::Code::kOk);
  CHECK(v.status.code == api::Code::kNotFound);
  CHECK(v.status.location == "B999");
  job->close();
}

#if defined(__APPLE__) || defined(__linux__)
// G-QoS harness test hook (tools/gqos, macOS and Linux): a short interleaved run on a turn spot measures every
// configuration in every round, with UI frames and navigation latencies sampled.
TEST(api_gqos_harness_smoke) {
  gs::gqos::Options o;
  o.spot_json = kTurnSpot;
  o.engine_json = R"({"backend":"cpu"})";
  o.configs = {{"default", api::Performance::kBalanced, 0}, {"max", api::Performance::kMax, 0}};
  o.rounds = 2;
  o.warmup_s = 0.05 * gs::test::time_scale();
  o.window_s = 0.4 * gs::test::time_scale();  // must span two solver batches and a query
  o.query_period_s = 0.05;
  const gs::gqos::Report r = gs::gqos::run(o);
  const int failures_before = gs::test::failures();
  // A stall bound, not a quality bar (that is the gqos tool's job); a shared CI VM stalls longer.
  const double frame_p95_max = 200 * gs::test::time_scale();
  CHECK_EQ(r.runs.size(), size_t(4));
  CHECK(r.backend == "cpu");
  for (const auto& run : r.runs) {
    CHECK(run.it_per_s > 0);
    CHECK(run.frame_p95_ms > 10 && run.frame_p95_ms < frame_p95_max);
    CHECK(run.frame_late_p95_ms >= 0 && run.frame_late_max_ms >= run.frame_late_p95_ms);
    CHECK(run.queries > 0);
  }
  // The idle baseline: one window per round with the solver stopped, reported first.
  CHECK_EQ(r.idle_runs.size(), size_t(2));
  for (const auto& run : r.idle_runs) {
    CHECK_EQ(run.config, -1);
    CHECK(run.it_per_s == 0);
    CHECK(run.frame_p95_ms > 10 && run.frame_p95_ms < frame_p95_max);
  }
  CHECK(r.to_text().find("idle (no solve)") != std::string::npos);
  CHECK_EQ(r.summary.size(), size_t(2));
  CHECK(r.default_vs_max > 0);
  CHECK(std::isnan(r.qos_cost));
  CHECK(r.to_text().find("default / max") != std::string::npos);
  if (gs::test::failures() != failures_before) std::cerr << r.to_text();  // the measurements, for CI logs
}
#endif

namespace {
std::unique_ptr<HuBackend> built_backend(const char* spot, bool iso, std::vector<std::string>* log = nullptr) {
  auto b = std::make_unique<HuBackend>();
  session::BuildRequest req;
  req.spot_json = spot;
  req.options = cpu_options(4);
  req.options.engine_json = iso ? R"({"backend":"cpu","isomorphism":true})" : R"({"backend":"cpu","isomorphism":false})";
  b->build(req, [](const std::string&) {}, [&](const std::string& l) {
    if (log) log->push_back(l);
  });
  return b;
}
}  // namespace

// The "Building tree..." line is logged before the solver exists; its river board count is the layout's.
TEST(api_hu_build_log_river_boards) {
  for (const bool iso : {true, false}) {
    std::vector<std::string> log;
    auto b = built_backend(kFlopSpot, iso, &log);
    CHECK(!log.empty());
    const std::string want = "; " + std::to_string(b->solver().layout().num_boards(Street::kRiver)) + " river boards";
    CHECK(log[0].rfind("Building tree...", 0) == 0);
    CHECK(log[0].size() > want.size() && log[0].compare(log[0].size() - want.size(), want.size(), want) == 0);
  }
  std::vector<std::string> log;
  built_backend(kRiverSpot, true, &log);
  CHECK(log[0].find("; 1 river boards") != std::string::npos);
}

// fill_values with a suit permutation (the seam E3 uses for isomorphic cards): (1) exactly the identity read
// with the 1326 combos relabelled; (2) in a non-iso solve, where 8c and 8d are mirror subtrees, reading one
// card's node through the c/d swap gives the other card's own values (up to float rounding). (An iso
// and a non-iso solve are different float trajectories: at 40 iterations they differ by chips at this node,
// so they are not compared.)
TEST(api_hu_fill_values_suit_perm) {
  auto iso = built_backend(kFlopSpot, true);
  auto plain = built_backend(kFlopSpot, false);
  iso->iterate(40);
  plain->iterate(40);
  const auto solved = iso->solver().find("X/X/D8c") ? std::string("X/X/D8c") : std::string("X/X/D8d");
  const std::string other = solved == "X/X/D8c" ? "X/X/D8d" : "X/X/D8c";
  CHECK(!iso->solver().find(other));  // solved through its representative
  const NodeRef at = *iso->solver().find(solved);
  const std::array<uint8_t, 4> swap_cd = {1, 0, 2, 3};  // display suit -> solved suit
  const uint32_t f = api::kValues | api::kActionValues | api::kEquity | api::kMatchups;
  api::NodeView id, sw, ref;
  iso->fill_values(at, f, false, id);
  iso->fill_values(at, f, false, sw, swap_cd);
  plain->fill_values(*plain->solver().find(other), f, false, ref);
  api::NodeView mirrored;
  plain->fill_values(*plain->solver().find(solved), f, false, mirrored, swap_cd);
  const size_t C = size_t(api::kNumCombos);
  CHECK_EQ(sw.ev.size(), 2 * C);
  CHECK(!sw.action_ev.empty());
  const size_t k = sw.action_ev.size() / C;
  double max_ev = 0, max_eq = 0;
  int compared = 0;
  for (int s = 0; s < 2; ++s)
    for (size_t d = 0; d < C; ++d) {
      const size_t c = size_t(s) * C + d;
      const size_t e = size_t(s) * C + size_t(combo_index(permute_suit(combo_hole(int(d)), swap_cd)));
      CHECK(sw.ev[c] == id.ev[e]);
      CHECK(sw.equity[c] == id.equity[e]);
      CHECK(sw.matchups[c] == id.matchups[e]);
      if (s == 0)
        for (size_t a = 0; a < k; ++a) CHECK(sw.action_ev[a * C + d] == id.action_ev[a * C + size_t(e)]);
      if (ref.matchups[c] > 0.05) {
        max_ev = std::max(max_ev, double(std::fabs(mirrored.ev[c] - ref.ev[c])));
        max_eq = std::max(max_eq, double(std::fabs(mirrored.equity[c] - ref.equity[c])));
        ++compared;
      }
    }
  for (int s = 0; s < 2; ++s) CHECK(sw.seat_ev[size_t(s)] == id.seat_ev[size_t(s)]);
  CHECK(compared > 50);
  // The mirror subtrees see their hands in different orders, so float rounding differs (measured: 0.07 chips
  // at worst per combo, 0.003 per seat at 40 iterations); a wrong permutation is off by whole chips.
  for (int s = 0; s < 2; ++s) CHECK_NEAR(mirrored.seat_ev[size_t(s)], ref.seat_ev[size_t(s)], 2e-2);
  CHECK(max_ev < 0.25);
  CHECK(max_eq < 1e-3);
  std::printf("  (non-iso 8c / 8d mirror through the swap: %d combos, max |ev| %.3g, max |equity| %.3g)\n", compared, max_ev,
              max_eq);
}

// Progress.memory_bytes follows the backend (the value rows are allocated at Build; the equity tables of the
// first equity query and any later growth are republished).
TEST(api_hu_memory_reporting) {
  auto job = make_job();
  CHECK(job->build(kFlopSpot, cpu_options()).ok());
  CHECK(wait_state(job, api::JobState::kReady));
  uint64_t backend_mem = 0;
  auto sync = [&] {
    with_backend(job, [&](HuBackend& b) { backend_mem = b.memory_bytes(); });
    return wait_for(job, [&](const api::Progress& p) { return p.memory_bytes == backend_mem; }, 5);
  };
  CHECK(sync());
  api::Targets t;
  t.target_metric = 1e-9;
  t.max_iterations = 3;
  t.max_seconds = 100.5;
  CHECK(job->go(t).ok());
  CHECK(wait_state(job, api::JobState::kFinished));
  CHECK(log_index(job->progress(0).log, "Go: target 1e-09, max 3 iterations, max 100.5 s") >= 0);
  api::NodeQuery q;
  q.path = "-";
  q.fields = api::kValues | api::kEquity;
  api::NodeView v;
  uint64_t before = 0;
  with_backend(job, [&](HuBackend& b) { before = b.memory_bytes(); });
  CHECK(job->query(job->generation(), 1, [&](session::SolveBackend& b) { v = b.node(q); }) == api::Code::kOk);
  CHECK(v.status.ok());
  CHECK(sync());
  CHECK(backend_mem >= before);
  job->close();
}
