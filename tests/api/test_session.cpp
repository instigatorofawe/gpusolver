// Contract C8: job state table, query queue with watermark, progress board.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "../test_framework.hpp"
#include "mini_json.hpp"
#include "session/check_schedule.hpp"
#include "session/job_core.hpp"
#include "session/job_state.hpp"
#include "session/progress_board.hpp"
#include "session/query_queue.hpp"
#include "session/uuid.hpp"

using namespace gs;
using session::JobEvent;
using session::QueryQueue;

namespace {
// Waits until the job is in `s` (false at once when it fails instead). The deadline only guards against a
// hang (these jobs run simulated time and finish in milliseconds), so a loaded machine cannot make a test
// fail.
bool wait_job_state(const session::JobCore& job, api::JobState s, int timeout_ms = 120000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  api::Progress p = job.progress(UINT64_MAX);
  while (p.state != s && p.state != api::JobState::kFailed && std::chrono::steady_clock::now() < deadline)
    p = job.wait_progress(p.seq, 100, UINT64_MAX);
  return p.state == s;
}

// S1's exploitability (% pot) after 1..80 iterations (bench/solve --backend cpu, a check after every
// iteration): the average restarts at index 64, so it jumps from 0.4306 (64) to 3.6940 (65).
constexpr double kS1[81] = {0,
    76.9587, 91.4656, 54.0509, 42.6531, 43.2673, 12.9061, 11.6185, 9.1817, 12.6764, 13.7022,
    6.9611, 6.3436, 5.2730, 7.7171, 5.9121, 5.3598, 5.5974, 4.7630, 5.3358, 7.3511,
    6.3139, 5.5403, 4.9763, 4.6974, 6.2761, 4.5471, 3.1271, 3.1881, 3.1803, 2.7260,
    3.0307, 2.5984, 2.2951, 2.0416, 1.8308, 1.3265, 1.3226, 1.3360, 1.3159, 1.3065,
    1.1577, 1.0042, 0.9269, 0.9375, 0.9720, 0.9731, 0.8805, 0.7811, 0.7375, 0.7189,
    0.7041, 0.6398, 0.6909, 0.7000, 0.5947, 0.5473, 0.5237, 0.5494, 0.5095, 0.5845,
    0.5807, 0.5262, 0.4516, 0.4306, 3.6940, 4.7540, 2.7904, 1.8329, 1.5092, 1.2181,
    0.7145, 0.6966, 0.8522, 0.6914, 0.5624, 0.6321, 0.6023, 0.4569, 0.4111, 0.3587};

std::string fixture(const std::string& rel) { return std::string(GPUSOLVER_SOURCE_DIR) + "/tests/fixtures/" + rel; }
}  // namespace

// The C++ transition function equals the hand-written shared table (U3's Swift JobModel checks the same file).
TEST(api_job_state_table_matches_fixture) {
  const auto doc = test::json::parse_file(fixture("jobstate/transitions.json"));
  CHECK_EQ(doc["states"].size(), size_t(session::kNumJobStates));
  CHECK_EQ(doc["events"].size(), size_t(session::kNumJobEvents));
  for (int s = 0; s < session::kNumJobStates; ++s) {
    CHECK(doc["states"][size_t(s)].str == session::name(api::JobState(s)));
    const auto& row = doc["table"][doc["states"][size_t(s)].str];
    CHECK_EQ(row.size(), size_t(session::kNumJobEvents));
    for (int e = 0; e < session::kNumJobEvents; ++e) {
      CHECK(doc["events"][size_t(e)].str == session::name(JobEvent(e)));
      const std::string& cell = row[size_t(e)].str;
      const auto t = session::transition(api::JobState(s), JobEvent(e));
      std::string got = t.accepted() ? std::string(session::name(t.next)) : "!" + std::string(session::code_name(t.code));
      if (!t.accepted()) CHECK(t.next == api::JobState(s));
      if (got != cell) {
        CHECK(got == cell);
        std::cerr << "    " << session::name(api::JobState(s)) << " x " << session::name(JobEvent(e)) << ": " << got
                  << " vs fixture " << cell << "\n";
      }
    }
    CHECK(doc["solution_available"][std::string(session::name(api::JobState(s)))].b ==
          session::solution_available(api::JobState(s)));
  }
}

TEST(api_query_queue_runs_on_drain) {
  QueryQueue q;
  std::atomic<int> ran{0};
  api::Code code = api::Code::kInternal;
  std::thread t([&] { code = q.submit(5, [&] { ++ran; }); });
  while (q.pending() == 0) std::this_thread::yield();
  CHECK_EQ(ran.load(), 0);
  CHECK_EQ(q.drain(), size_t(1));
  t.join();
  CHECK(code == api::Code::kOk);
  CHECK_EQ(ran.load(), 1);
}

// D7: a waiting query below the watermark is woken and answered at once; a later one is never queued.
TEST(api_query_queue_watermark_cancels_waiting_and_new) {
  QueryQueue q;
  api::Code c1 = api::Code::kOk, c2 = api::Code::kOk;
  bool ran1 = false;
  std::thread t1([&] { c1 = q.submit(3, [&] { ran1 = true; }); });
  while (q.pending() == 0) std::this_thread::yield();
  q.cancel_before(4);
  t1.join();  // nothing drains the queue: only the cancellation can wake the waiting query (no timing
              // assumed)
  CHECK(c1 == api::Code::kCancelled);
  CHECK(!ran1);
  c2 = q.submit(2, [] {});
  CHECK(c2 == api::Code::kCancelled);
  CHECK_EQ(q.pending(), size_t(0));
  // Monotonic: a lower watermark is ignored; epoch 0 is never cancelled; epoch == watermark is live.
  q.cancel_before(1);
  CHECK_EQ(q.watermark(), uint64_t(4));
  bool ran0 = false, ran4 = false;
  std::thread t3([&] { q.submit(0, [&] { ran0 = true; }); });
  std::thread t4([&] { q.submit(4, [&] { ran4 = true; }); });
  while (q.pending() < 2) std::this_thread::yield();
  q.drain();
  t3.join();
  t4.join();
  CHECK(ran0 && ran4);
}

TEST(api_query_queue_burst_only_newest_runs) {
  // A burst of N navigations (SolverKit's supersede(): watermark = newest epoch) costs one query.
  QueryQueue q;
  constexpr int kN = 10;
  std::vector<std::thread> ts;
  std::vector<api::Code> codes(kN, api::Code::kInternal);
  std::vector<std::atomic<bool>> done(kN);
  std::atomic<int> ran{0};
  for (int i = 1; i <= kN; ++i) {
    q.cancel_before(uint64_t(i));  // wakes and cancels the previous one
    if (i > 1)
      while (!done[size_t(i - 2)]) std::this_thread::yield();
    ts.emplace_back([&, i] {
      codes[size_t(i - 1)] = q.submit(uint64_t(i), [&] { ++ran; });
      done[size_t(i - 1)] = true;
    });
    while (q.pending() != 1) std::this_thread::yield();
  }
  q.drain();
  for (auto& t : ts) t.join();
  CHECK_EQ(ran.load(), 1);
  CHECK(codes[kN - 1] == api::Code::kOk);
  for (int i = 0; i < kN - 1; ++i) CHECK(codes[size_t(i)] == api::Code::kCancelled);
}

TEST(api_query_queue_close_and_inline) {
  QueryQueue q;
  api::Code c = api::Code::kOk;
  std::thread t([&] { c = q.submit(1, [] {}); });
  while (q.pending() == 0) std::this_thread::yield();
  q.close(api::Code::kStale);
  t.join();
  CHECK(c == api::Code::kStale);
  CHECK(q.submit(2, [] {}) == api::Code::kStale);
  q.reopen();
  q.set_inline(true);
  int x = 0;
  CHECK(q.submit(2, [&] { x = 7; }) == api::Code::kOk);
  CHECK_EQ(x, 7);
  CHECK(q.submit(3, [] { throw std::runtime_error("boom"); }) == api::Code::kInternal);
  q.cancel_before(10);
  CHECK(q.submit(9, [&] { x = 8; }) == api::Code::kCancelled);
  CHECK_EQ(x, 7);
}

TEST(api_progress_board_log_cursor) {
  session::ProgressBoard b;
  b.append_log("a");
  b.append_log("b");
  auto p = b.snapshot(0);
  CHECK_EQ(p.log.size(), size_t(2));
  CHECK_EQ(p.log_cursor, uint64_t(2));
  b.update([](api::Progress& x) { x.iteration = 9; });
  b.append_log("c");
  auto p2 = b.snapshot(p.log_cursor);
  CHECK_EQ(p2.log.size(), size_t(1));
  CHECK(p2.log[0] == "c");
  CHECK_EQ(p2.iteration, uint32_t(9));
  CHECK(p2.seq > p.seq);
  // wait() returns once seq moves
  std::thread t([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    b.update([](api::Progress& x) { x.iteration = 10; });
  });
  auto p3 = b.wait(p2.seq, 120000, p2.log_cursor);  // returns when seq moves; the timeout only guards a hang
  t.join();
  CHECK_EQ(p3.iteration, uint32_t(10));
}

TEST(api_uuid_v7) {
  const std::string a = session::make_uuid_v7(), b = session::make_uuid_v7();
  CHECK(session::is_uuid_v7(a));
  CHECK(a != b);
  CHECK(!session::is_uuid_v7("not-a-uuid"));
}

// The check schedule near a target (check_schedule.hpp; docs/design/eng_gpu_br.md §5): a power-law trajectory
// is predicted exactly; the step is a share of the predicted distance, at least 1 and at most max_step; checks
// before DCFR's last average restart (iteration indices 1, 4, 16, 64, ...) are ignored; the earlier of a near
// (last 4 checks) and a wide (span 20%) fit counts; no trend means every iteration.
TEST(api_check_schedule_predicts_power_law) {
  using session::CheckSchedule;
  auto metric = [](uint32_t it) { return 100.0 * std::pow(double(it), -1.5); };  // 1.0 at it ~21.5
  std::vector<CheckSchedule::Check> c;
  for (uint32_t it : {10u, 12u, 14u, 16u}) c.push_back({it, metric(it)});
  // Only 16 is after the restart at index 16 (iteration 17 on): the checks before it do not count.
  CHECK(CheckSchedule::crossing(c, 17, 1.0) < 0);
  CHECK_EQ(CheckSchedule::step(c, 17, 1.0), 1u);
  // Within one restart period (16 < it <= 64, last index < 64): exact (the slope's standard error is 0).
  c.clear();
  for (uint32_t it : {17u, 18u, 19u}) c.push_back({it, metric(it)});
  const double want = std::pow(100.0, 1 / 1.5);
  CHECK(std::fabs(CheckSchedule::crossing(c, 19, 1.0) - want) < 1e-9 * want);
  CHECK_EQ(CheckSchedule::step(c, 19, 1.0), 1u);   // 2.5 left: floor(0.5 x 2.5) = 1
  CHECK_EQ(CheckSchedule::step(c, 19, 0.5), 7u);   // 0.5 at ~34.2: floor(0.5 x 15.2)
  CHECK_EQ(CheckSchedule::step(c, 19, 0.1), 10u);  // 0.1 at ~100: capped at max_step
  CHECK_EQ(CheckSchedule::step(c, 19, 0.1, 0.5, 30), 30u);
  CHECK_EQ(CheckSchedule::step(c, 19, 0.5, 0.25), 3u);
  // The windows: the last 4 checks, which here span 20% of the iterations (an older, different trend does not
  // count) ...
  c = {{20, 1e6}, {21, 1e6}};
  for (uint32_t it : {40u, 44u, 48u, 52u}) c.push_back({it, metric(it)});
  CHECK(std::fabs(CheckSchedule::crossing(c, 52, 0.1) - 100.0) < 1e-9 * 100.0);
  // ... else also a wide window extended back until they do: 40..43 span 7.5%, so 20 and 21 count there and
  // its trend is much steeper.
  c = {{20, 1e6}, {21, 1e6}};
  for (uint32_t it : {40u, 41u, 42u, 43u}) c.push_back({it, metric(it)});
  CHECK(CheckSchedule::crossing(c, 43, 0.1) < 50);
  c.erase(c.begin(), c.begin() + 2);
  CHECK(std::fabs(CheckSchedule::crossing(c, 43, 0.1) - 100.0) < 1e-9 * 100.0);  // all there is since 16
  // A noisy plateau (R1, checks after every iteration from 30; the fine rule reaches 1.5% pot at 36): the four
  // checks 30..33 alone fit a nearly flat line (a step of 9 without the standard-error margin, 4 with it); with
  // the check at 20 the wide fit (span 20%) predicts ~36, so the next check is the next iteration.
  std::vector<CheckSchedule::Check> r1 = {{30, 1.8589}, {31, 1.9131}, {32, 1.8650}, {33, 1.7889}};
  CHECK_EQ(CheckSchedule::step(r1, 33, 1.5), 4u);
  r1.insert(r1.begin(), {20, 4.1904});
  CHECK_EQ(CheckSchedule::step(r1, 33, 1.5), 1u);
  // A plateau, then faster (Kh8h3h deep, hybrid, checks of a bench/solve run; the fine rule reaches 0.3% pot at
  // 347): the wide fit (from 283, span 20%) still sees the plateau and predicts 0.3% pot at ~361, a step of 10
  // past the crossing; the near fit (317..340) predicts ~347, so the next check is at 343.
  const std::vector<CheckSchedule::Check> kh = {
      {281, 0.4429}, {282, 0.4484}, {283, 0.4402}, {284, 0.4342}, {285, 0.4298}, {286, 0.4275}, {287, 0.4250},
      {288, 0.4225}, {289, 0.4201}, {290, 0.4160}, {291, 0.4171}, {292, 0.4175}, {293, 0.4155}, {294, 0.4143},
      {295, 0.4146}, {296, 0.4143}, {297, 0.4135}, {298, 0.4135}, {299, 0.4166}, {300, 0.4183}, {301, 0.4198},
      {302, 0.4195}, {303, 0.4204}, {305, 0.4209}, {307, 0.4194}, {309, 0.4163}, {310, 0.4155}, {312, 0.4113},
      {313, 0.4088}, {314, 0.4073}, {315, 0.4053}, {316, 0.4024}, {317, 0.3999}, {320, 0.3920}, {330, 0.3569},
      {340, 0.3211}};
  CHECK(CheckSchedule::fit_crossing(std::span(kh).subspan(2), 0.3) > 360);
  CHECK(std::fabs(CheckSchedule::crossing(kh, 340, 0.3) - 347) < 1);
  CHECK_EQ(CheckSchedule::step(kh, 340, 0.3), 3u);
  // Flat or rising: no trend, every iteration.
  std::vector<CheckSchedule::Check> flat = {{20, 1.2}, {21, 1.2}, {22, 1.3}};
  CHECK(CheckSchedule::crossing(flat, 22, 1.0) < 0);
  CHECK_EQ(CheckSchedule::step(flat, 22, 1.0), 1u);
  // Nearly flat: a crossing far away (even infinite) is a capped step, not an overflow.
  std::vector<CheckSchedule::Check> slow = {{20, 1.2}, {40, 1.2 * (1 - 1e-15)}};
  CHECK_EQ(CheckSchedule::step(slow, 40, 1e-300, 0.5, 10), 10u);
}

// The step stops at the last iteration before the next average restart (index 4^k, so after 4^k iterations):
// the exploitability jumps right after it, and a crossing just before it would be seen only much later.
TEST(api_check_schedule_stops_before_a_restart) {
  using session::CheckSchedule;
  CHECK_EQ(CheckSchedule::next_restart(1), 1u);
  CHECK_EQ(CheckSchedule::next_restart(17), 64u);
  CHECK_EQ(CheckSchedule::next_restart(64), 64u);
  CHECK_EQ(CheckSchedule::next_restart(65), 256u);
  for (uint32_t done : {55u, 60u, 62u, 63u, 64u, 250u, 256u}) {
    const std::vector<CheckSchedule::Check> c = {{done - 20, 10.0}, {done, 1.0}};  // a crossing far away
    const uint32_t want = done == 64 || done == 256 ? 10 : std::min(10u, uint32_t(CheckSchedule::next_restart(done) - done));
    CHECK_EQ(CheckSchedule::step(c, done, 1e-3), want);
  }
  // S1 (kS1): 0.5262% pot after 62 iterations, 0.4516 after 63, 0.4306 after 64, 3.6940 after 65. Replaying bench/solve's predict rule (a
  // check every 10 iterations, after the predicted step once <= 1.5 x the next target) finds 0.7 and 0.5% pot at
  // 52 and 63 as the fine rule does; stepping past 64 found 0.5% pot at 80.
  const double targets[2] = {0.7, 0.5};
  int reached[2] = {-1, -1}, checks = 0;
  std::vector<CheckSchedule::Check> trend;
  uint32_t next_check = 10;
  for (uint32_t done = 1; done <= 80 && reached[1] < 0; ++done) {
    if (done % 10 != 0 && done < next_check) continue;
    ++checks;
    for (int k = 0; k < 2; ++k)
      if (reached[k] < 0 && kS1[done] <= targets[k]) reached[k] = int(done);
    trend.push_back({done, kS1[done]});
    next_check = (done / 10 + 1) * 10;
    const double tg = reached[0] < 0 ? targets[0] : targets[1];
    if (kS1[done] <= 1.5 * tg) next_check = std::min(next_check, done + CheckSchedule::step(trend, done, tg));
  }
  CHECK_EQ(reached[0], 52);
  CHECK_EQ(reached[1], 63);
  std::printf("    S1 to 0.7 / 0.5%% pot: %d checks (the fine rule: 18)\n", checks);
  CHECK(checks < 18);  // the fine rule: 10, 20, 30, 40, then every iteration from 50 (<= 1.05) to 63
}

// JobCore near the target: a time-sized batch ends at the predicted check, so a GUI solve of S1's trajectory
// stops at 63 (0.4516 <= 0.5% pot), before the restart at index 64 hides the crossing until 80.
namespace {
class TrajectoryBackend final : public session::SolveBackend {
 public:
  void build(const session::BuildRequest&, const PhaseFn&, const LogFn&) override {}
  std::string backend_name() const override { return "cpu"; }
  uint64_t memory_bytes() const override { return 0; }
  api::Capabilities capabilities() const override { return {}; }
  std::string spot_json() const override { return "{}"; }
  std::string provenance_json() const override { return "{}"; }
  void set_performance(api::Performance, int32_t) override {}
  int32_t threads() const override { return 1; }
  void iterate(uint32_t n) override { it_ += n; }
  uint32_t iteration() const override { return it_; }
  api::MetricVec measure() override { return {{"exploitability_pct", it_ <= 80 ? kS1[it_] : 0.3, it_}}; }
  std::string primary_metric() const override { return "exploitability_pct"; }
  void value_pass() override {}
  uint32_t values_iteration() const override { return it_; }
  session::PathResolution resolve(const std::string&) override { return {}; }
  api::NavResult navigate(const api::NodeQuery&) override { return {}; }
  api::LineResult line(const std::string&) override { return {}; }
  api::NodeView node(const api::NodeQuery&) override { return {}; }
  api::ChanceView chance(const std::string&) override { return {}; }
  std::string canonical_path(const std::string&, api::Status&) override { return {}; }
  api::SaveResult save(const std::string&, api::SaveMode, const session::SaveContext&) override { return {}; }

 private:
  uint32_t it_ = 0;
};
}  // namespace

TEST(api_job_core_predicted_check_ends_the_batch) {
  session::JobCoreOptions o;
  o.simulated_ms_per_iteration = 1;
  o.batch_ms = 8;  // 8 iterations per batch (the first: 1)
  api::Status st;
  auto job = session::JobCore::create(
      "trajectory", [](const std::string&, api::Status&) { return std::make_unique<TrajectoryBackend>(); }, st, o);
  CHECK(st.ok());
  CHECK(job->build("{}", {}).ok());
  auto wait = [&](api::JobState s) { return wait_job_state(*job, s); };
  CHECK(wait(api::JobState::kReady));
  api::Targets t;
  t.target_metric = 0.5;
  t.max_iterations = 200;
  CHECK(job->go(t).ok());
  CHECK(wait(api::JobState::kFinished));
  const api::Progress p = job->progress(0);
  CHECK(p.stop_reason == "accuracy reached");
  // Batches of 8 iterations end at 57 (0.5237) and 65 (3.6940, after the restart), so a check after every batch
  // (predict_checks = false, the rule before) or one that waits for the batch's end first sees 0.5% pot at 81.
  std::printf("    stopped at %u after %zu measurements\n", p.iteration, p.trace_value.size());
  CHECK_EQ(p.iteration, 63u);
  job->close();
}

// Open issue 14: after a stop or a lock change, JobCore seeds last_metric_ from the metric the check actually
// compares (gain_pct_seat<target_seat> when target_seat is a seat and reported, else primary_metric), not always
// primary_metric.
namespace {
class SeatMetricBackend final : public session::SolveBackend {
 public:
  struct Shared {
    std::mutex mu;
    std::vector<uint32_t> measured_at;
    std::function<api::MetricVec(uint32_t)> metrics;
  };
  explicit SeatMetricBackend(std::shared_ptr<Shared> s) : s_(std::move(s)) {}
  void build(const session::BuildRequest&, const PhaseFn&, const LogFn&) override {}
  std::string backend_name() const override { return "cpu"; }
  uint64_t memory_bytes() const override { return 0; }
  api::Capabilities capabilities() const override { return {}; }
  std::string spot_json() const override { return "{}"; }
  std::string provenance_json() const override { return "{}"; }
  void set_performance(api::Performance, int32_t) override {}
  int32_t threads() const override { return 1; }
  void iterate(uint32_t n) override { it_ += n; }
  uint32_t iteration() const override { return it_; }
  api::MetricVec measure() override {
    std::lock_guard lk(s_->mu);
    s_->measured_at.push_back(it_);
    return s_->metrics(it_);
  }
  std::string primary_metric() const override { return "exploitability_pct"; }
  void value_pass() override {}
  uint32_t values_iteration() const override { return it_; }
  session::PathResolution resolve(const std::string&) override { return {}; }
  api::NavResult navigate(const api::NodeQuery&) override { return {}; }
  api::LineResult line(const std::string&) override { return {}; }
  api::NodeView node(const api::NodeQuery&) override { return {}; }
  api::ChanceView chance(const std::string&) override { return {}; }
  std::string canonical_path(const std::string&, api::Status&) override { return {}; }
  api::SaveResult save(const std::string&, api::SaveMode, const session::SaveContext&) override { return {}; }
  api::LockResult set_locks(const std::string&, bool apply) override {
    api::LockResult r;
    r.locks = 1;
    r.instances = 1;
    r.rows = 1;
    r.applied = apply;
    return r;
  }

 private:
  std::shared_ptr<Shared> s_;
  uint32_t it_ = 0;
};
}  // namespace

TEST(api_job_core_target_seat_seeds_last_metric) {
  auto make = [](std::shared_ptr<SeatMetricBackend::Shared> sh) {
    session::JobCoreOptions o;
    o.fixed_batch = 1;
    o.check_every = 10;
    o.fine_ratio = 1.5;
    o.simulated_ms_per_iteration = 1;
    o.predict_checks = true;
    api::Status st;
    auto job = session::JobCore::create(
        "seat_metric", [sh](const std::string&, api::Status&) { return std::make_unique<SeatMetricBackend>(sh); }, st,
        o);
    CHECK(st.ok() && bool(job));
    CHECK(job->build("{}", {}).ok());
    CHECK(wait_job_state(*job, api::JobState::kReady));
    return job;
  };
  auto wait_state = [](session::JobCore& job, api::JobState s) { return wait_job_state(job, s); };

  // (1) After a stop (finish_stop): primary metric is 5.0 (far from target 1.0), seat 1 gain is 1.2 (in fine zone
  // <= 1.5) at it 5 and crosses to 0.8 at it 6. Next Go must enter fine checking and stop at it 6, not 8.
  {
    auto sh = std::make_shared<SeatMetricBackend::Shared>();
    sh->metrics = [](uint32_t it) -> api::MetricVec {
      const double g1 = it <= 5 ? 1.2 : 0.8;
      return {{"exploitability_pct", 5.0, it}, {"gain_pct_seat0", 8.8, it}, {"gain_pct_seat1", g1, it}};
    };
    auto job = make(sh);
    api::Targets t;
    t.target_metric = 1.0;
    t.target_seat = 1;
    t.max_iterations = 5;
    CHECK(job->go(t).ok());
    CHECK(wait_state(*job, api::JobState::kFinished));
    t.max_iterations = 8;
    CHECK(job->go(t).ok());
    CHECK(wait_state(*job, api::JobState::kFinished));
    const api::Progress p = job->progress(UINT64_MAX);
    CHECK(p.stop_reason == "accuracy reached");
    CHECK_EQ(p.iteration, 6u);
    job->close();
  }

  // (2) After a lock change: both when target_seat was already 1 and when target_seat switches from -1 to 1 on
  // the next Go.
  for (const int32_t prev_seat : {1, -1}) {
    auto sh = std::make_shared<SeatMetricBackend::Shared>();
    sh->metrics = [](uint32_t it) -> api::MetricVec {
      const double g1 = it <= 5 ? 1.2 : 0.8;
      return {{"exploitability_pct", 5.0, it}, {"gain_pct_seat0", 8.8, it}, {"gain_pct_seat1", g1, it}};
    };
    auto job = make(sh);
    api::Targets t;
    t.target_metric = 1.0;
    t.target_seat = prev_seat;
    t.max_iterations = 5;
    CHECK(job->go(t).ok());
    CHECK(wait_state(*job, api::JobState::kFinished));
    CHECK(job->locks("{}", true).applied);
    t.target_seat = 1;
    t.max_iterations = 8;
    CHECK(job->go(t).ok());
    CHECK(wait_state(*job, api::JobState::kFinished));
    const api::Progress p = job->progress(UINT64_MAX);
    CHECK(p.stop_reason == "accuracy reached");
    CHECK_EQ(p.iteration, 6u);
    job->close();
  }

  // (3) Reverse direction: primary metric is 0.5 (would look fine for target 1.0) while seat 1 gain is 5.0 (far).
  // After stop + lock change, Go(target_seat = 1) must NOT run spurious fine checks at it 6 or 7.
  {
    auto sh = std::make_shared<SeatMetricBackend::Shared>();
    sh->metrics = [](uint32_t it) -> api::MetricVec {
      return {{"exploitability_pct", 0.5, it}, {"gain_pct_seat0", 0.0, it}, {"gain_pct_seat1", 5.0, it}};
    };
    auto job = make(sh);
    api::Targets t;
    t.target_metric = 1.0;
    t.target_seat = 1;
    t.max_iterations = 5;
    CHECK(job->go(t).ok());
    CHECK(wait_state(*job, api::JobState::kFinished));
    CHECK(job->locks("{}", true).applied);
    {
      std::lock_guard lk(sh->mu);
      sh->measured_at.clear();
    }
    t.max_iterations = 8;
    CHECK(job->go(t).ok());
    CHECK(wait_state(*job, api::JobState::kFinished));
    std::lock_guard lk(sh->mu);
    const bool measured_early = std::find(sh->measured_at.begin(), sh->measured_at.end(), 6u) != sh->measured_at.end() ||
                                std::find(sh->measured_at.begin(), sh->measured_at.end(), 7u) != sh->measured_at.end();
    CHECK(!measured_early);
    job->close();
  }

  // (4) MC18: an N-seat engine reports gain_pct_seat2; target_seat = 2 stops on it, not on the primary metric
  // (5.0, never at the target 1.0, so a fallback to it would run to max_iterations).
  {
    auto sh = std::make_shared<SeatMetricBackend::Shared>();
    sh->metrics = [](uint32_t it) -> api::MetricVec {
      return {{"exploitability_pct", 5.0, it},
              {"gain_pct_seat0", 8.8, it},
              {"gain_pct_seat1", 8.8, it},
              {"gain_pct_seat2", 0.8, it}};
    };
    auto job = make(sh);
    api::Targets t;
    t.target_metric = 1.0;
    t.target_seat = 2;
    t.max_iterations = 50;
    CHECK(job->go(t).ok());
    CHECK(wait_state(*job, api::JobState::kFinished));
    const api::Progress p = job->progress(UINT64_MAX);
    std::printf("    seat 2: stopped at %u (%s)\n", p.iteration, p.stop_reason.c_str());
    CHECK(p.stop_reason == "accuracy reached");
    CHECK(p.iteration < 50u);
    job->close();
  }
}

// SolveBackend::route (docs/design/health1.md): the backend a factory makes may hand a build to another one
// (nlhe_mccfr: a three-way postflop spot). JobCore asks once per build, then builds, runs and queries only
// the routed backend (every method, the defaulted ones included: nothing forwards by hand), and never asks it
// again.
namespace {
class RouteProbe final : public session::SolveBackend {
 public:
  struct Log {
    std::mutex mu;
    std::vector<std::string> calls;  // "<backend>.<method>"
  };
  RouteProbe(std::string name, std::shared_ptr<Log> log) : name_(std::move(name)), log_(std::move(log)) {}
  std::unique_ptr<SolveBackend> route(const session::BuildRequest& req) override {
    note("route");
    if (req.spot_json == "{\"route\":true}") return std::make_unique<RouteProbe>("routed", log_);
    return nullptr;
  }
  void build(const session::BuildRequest&, const PhaseFn&, const LogFn&) override { note("build"); }
  std::string backend_name() const override { return "cpu"; }
  uint64_t memory_bytes() const override { return 0; }
  api::Capabilities capabilities() const override { return {}; }
  std::string spot_json() const override { return "{}"; }
  std::string provenance_json() const override { return "{}"; }
  void set_performance(api::Performance, int32_t) override {}
  int32_t threads() const override { return 1; }
  void iterate(uint32_t n) override {
    note("iterate");
    it_ += n;
  }
  uint32_t iteration() const override { return it_; }
  api::MetricVec measure() override { return {{"exploitability_pct", 1.0, it_}}; }
  std::string primary_metric() const override { return "exploitability_pct"; }
  void value_pass() override {}
  uint32_t values_iteration() const override { return it_; }
  session::PathResolution resolve(const std::string&) override { return {}; }
  api::NavResult navigate(const api::NodeQuery&) override { return {}; }
  api::LineResult line(const std::string&) override { return {}; }
  api::NodeView node(const api::NodeQuery&) override {
    note("node");
    return {};
  }
  api::ChanceView chance(const std::string&) override { return {}; }
  std::string canonical_path(const std::string&, api::Status&) override { return {}; }
  api::SaveResult save(const std::string&, api::SaveMode, const session::SaveContext&) override { return {}; }
  api::Projection project(const api::ProjectQuery&) override {
    note("project");
    return {};
  }
  std::shared_ptr<const session::AbstractRootPolicy> abstract_policy(const std::string&,
                                                                     api::Status&) override {
    note("abstract_policy");
    return nullptr;
  }
  LbrRunner lbr_runner(const api::LbrQuery&, api::Status&) override {
    note("lbr_runner");
    return {};
  }

 private:
  void note(const char* method) {
    std::lock_guard lk(log_->mu);
    log_->calls.push_back(name_ + "." + method);
  }
  std::string name_;
  std::shared_ptr<Log> log_;
  uint32_t it_ = 0;
};
}  // namespace

TEST(api_job_core_route_serves_the_routed_backend) {
  for (const bool route : {false, true}) {
    auto log = std::make_shared<RouteProbe::Log>();
    session::JobCoreOptions o;
    o.fixed_batch = 1;
    o.simulated_ms_per_iteration = 1;
    api::Status st;
    auto job = session::JobCore::create(
        "probe",
        [log](const std::string&, api::Status&) { return std::make_unique<RouteProbe>("made", log); }, st, o);
    CHECK(st.ok() && bool(job));
    {
      std::lock_guard lk(log->mu);
      log->calls.clear();  // JobCore::create probes the factory once
    }
    CHECK(job->build(route ? "{\"route\":true}" : "{}", {}).ok());
    CHECK(wait_job_state(*job, api::JobState::kReady));
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 2;
    CHECK(job->go(t).ok());
    CHECK(wait_job_state(*job, api::JobState::kFinished));
    CHECK(job->query(job->generation(), 0, [](session::SolveBackend& b) {
      (void)b.node({"-", api::kStrategy});
      (void)b.project({});
      api::Status s;
      (void)b.abstract_policy("-", s);
      (void)b.lbr_runner({}, s);
    }) == api::Code::kOk);
    job->close();
    const std::string served = route ? "routed" : "made";
    const std::vector<std::string> want = {
        "made.route",     served + ".build",   served + ".iterate",         served + ".iterate",
        served + ".node", served + ".project", served + ".abstract_policy", served + ".lbr_runner"};
    std::lock_guard lk(log->mu);
    CHECK(log->calls == want);
  }
}
