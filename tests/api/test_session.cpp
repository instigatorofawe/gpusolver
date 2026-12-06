// Contract C8: job state table, query queue with watermark, progress board.
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <thread>
#include <vector>

#include "../test_framework.hpp"
#include "mini_json.hpp"
#include "session/check_schedule.hpp"
#include "session/job_state.hpp"
#include "session/progress_board.hpp"
#include "session/query_queue.hpp"
#include "session/uuid.hpp"

using namespace gs;
using session::JobEvent;
using session::QueryQueue;

namespace {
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
  const auto t0 = std::chrono::steady_clock::now();
  q.cancel_before(4);
  t1.join();
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  CHECK(c1 == api::Code::kCancelled);
  CHECK(!ran1);
  CHECK(ms < 50);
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
  auto p3 = b.wait(p2.seq, 2000, p2.log_cursor);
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
// before DCFR's last average restart (iteration indices 1, 4, 16, 64, ...) are ignored; no trend means every
// iteration.
TEST(api_check_schedule_predicts_power_law) {
  using session::CheckSchedule;
  auto metric = [](uint32_t it) { return 100.0 * std::pow(double(it), -1.5); };  // 1.0 at it ~21.5
  std::vector<CheckSchedule::Check> c;
  for (uint32_t it : {10u, 12u, 14u, 16u}) c.push_back({it, metric(it)});
  // Only 16 is after the restart at index 16 (iteration 17 on): the checks before it do not count.
  CHECK(CheckSchedule::crossing(c, 17, 1.0) < 0);
  CHECK_EQ(CheckSchedule::step(c, 17, 1.0), 1u);
  // Within one restart period (16 < it <= 64, last index < 64): exact.
  c.clear();
  for (uint32_t it : {17u, 18u, 19u}) c.push_back({it, metric(it)});
  const double want = std::pow(100.0, 1 / 1.5);
  CHECK(std::fabs(CheckSchedule::crossing(c, 19, 1.0) - want) < 1e-9 * want);
  CHECK_EQ(CheckSchedule::step(c, 19, 1.0), 1u);   // 2.5 left: floor(0.5 x 2.5) = 1
  CHECK_EQ(CheckSchedule::step(c, 19, 0.5), 7u);   // 0.5 at ~34.2: floor(0.5 x 15.2)
  CHECK_EQ(CheckSchedule::step(c, 19, 0.1), 10u);  // 0.1 at ~100: capped at max_step
  CHECK_EQ(CheckSchedule::step(c, 19, 0.1, 0.5, 30), 30u);
  CHECK_EQ(CheckSchedule::step(c, 19, 0.5, 0.25), 3u);
  // The window: the last 4 checks only (an older, different trend does not count).
  c.insert(c.begin(), {17u, 1e6});
  c.insert(c.begin() + 1, {17u, 1e6});
  c.push_back({20, metric(20)});
  CHECK(std::fabs(CheckSchedule::crossing(c, 20, 1.0) - want) < 1e-9 * want);
  // Flat or rising: no trend, every iteration.
  std::vector<CheckSchedule::Check> flat = {{20, 1.2}, {21, 1.2}, {22, 1.3}};
  CHECK(CheckSchedule::crossing(flat, 22, 1.0) < 0);
  CHECK_EQ(CheckSchedule::step(flat, 22, 1.0), 1u);
  // Nearly flat: a crossing far away (even infinite) is a capped step, not an overflow.
  std::vector<CheckSchedule::Check> slow = {{20, 1.2}, {40, 1.2 * (1 - 1e-15)}};
  CHECK_EQ(CheckSchedule::step(slow, 40, 1e-300, 0.5, 10), 10u);
}
