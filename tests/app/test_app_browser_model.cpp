// C3' BrowserModel over a stub solve: navigation round trips on the query thread, results posted back
// (ManualPoster stands in for slint::invoke_from_event_loop), latest-wins, history, view re-derivation.
#include "app/browser_model.hpp"
#include "app/job_model.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

namespace {
// A stub job built and solved to `iterations` (stopped: queries answer at once).
std::unique_ptr<JobModel> solved_stub(uint32_t iterations) {
  auto m = std::make_unique<JobModel>("hu_postflop_stub");
  m->build("", {});
  test::wait_until(10, [&] {
    m->poll();
    return m->state() == api::JobState::kReady;
  });
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  m->go(t);
  test::wait_until(20, [&] {
    m->poll();
    return m->state() == api::JobState::kFinished;
  });
  return m;
}

bool settle(BrowserModel& b, ManualPoster& ui) {
  return test::wait_until(10, [&] {
    ui.drain();
    return !b.loading();
  });
}
}  // namespace

TEST(app_browser_navigate_and_history) {
  auto job = solved_stub(20);
  CHECK(job->state() == api::JobState::kFinished);
  ManualPoster ui;
  BrowserModel b(ui.poster());
  int changes = 0;
  b.on_changed = [&] { ++changes; };
  b.set_source(job->solution());
  CHECK(b.loading());
  CHECK(settle(b, ui));
  CHECK(changes >= 2);  // loading, then the answer
  const BrowserSnapshot* s = b.snapshot();
  CHECK(s != nullptr);
  if (!s) return;
  CHECK(s->node().header.path == "-");
  CHECK_EQ(s->grid.cells.size(), size_t(kNumClasses));
  CHECK(!s->nav->line.empty());
  CHECK(s->latency_ms >= 0);
  // Take the bet (B18 in the stub's S3 tree), then back / forward / up / root.
  int bet = -1;
  for (size_t i = 0; i < s->node().header.actions.size(); ++i)
    if (s->node().header.actions[i].token.rfind("B", 0) == 0) bet = int(i);
  CHECK(bet >= 0);
  b.take_action(bet);
  CHECK(settle(b, ui));
  CHECK(b.path().rfind("B", 0) == 0);
  CHECK(b.snapshot()->node().header.path == b.path());
  CHECK_EQ(b.snapshot()->nav->line.size(), size_t(2));
  CHECK(b.can_back());
  b.back();
  CHECK(settle(b, ui));
  CHECK(b.path() == "-");
  CHECK(b.can_forward());
  b.forward();
  CHECK(settle(b, ui));
  CHECK(b.path().rfind("B", 0) == 0);
  b.up();
  CHECK(settle(b, ui));
  CHECK(b.path() == "-");
  CHECK(!b.can_forward());  // up() is a new history entry
}

TEST(app_browser_latest_wins_and_errors) {
  auto job = solved_stub(10);
  ManualPoster ui;
  BrowserModel b(ui.poster());
  b.set_source(job->solution());
  CHECK(settle(b, ui));
  const uint64_t sent = b.queries_sent();
  // A burst: only the last answer is applied.
  for (const char* p : {"X", "-", "X", "B18"}) b.go_to(p);
  CHECK(settle(b, ui));
  CHECK_EQ(b.queries_sent(), sent + 4);
  CHECK(b.snapshot()->node().header.path == "B18");
  // An unknown path: error set, the previous grid stays.
  b.go_to("X/B999");
  CHECK(settle(b, ui));
  CHECK(b.error().code == api::Code::kNotFound);
  CHECK(b.snapshot()->node().header.path == "B18");
  b.back();
  CHECK(settle(b, ui));
  CHECK(b.error().ok());
}

TEST(app_browser_view_changes) {
  auto job = solved_stub(10);
  ManualPoster ui;
  BrowserModel b(ui.poster());
  b.set_source(job->solution());
  CHECK(settle(b, ui));
  const uint64_t sent = b.queries_sent();
  ViewState v = b.view();
  v.mode = ViewMode::kRange;  // no new fields: re-derived on the UI thread
  b.set_view(v);
  CHECK_EQ(b.queries_sent(), sent);
  CHECK(b.snapshot()->grid.bands.empty());
  v.mode = ViewMode::kEv;  // needs values: one query
  b.set_view(v);
  CHECK_EQ(b.queries_sent(), sent + 1);
  CHECK(settle(b, ui));
  CHECK(!b.snapshot()->node().ev.empty());
  v.mode = ViewMode::kStrategy;
  v.grid = {GridSelection::Kind::kSeat, 1 - b.snapshot()->node().header.actor};
  b.set_view(v);
  CHECK_EQ(b.queries_sent(), sent + 1);
  CHECK(!b.snapshot()->grid.actor_shown);
  GridAppearance a;
  a.band_order = BandOrder::kEngine;
  b.set_appearance(a);
  CHECK_EQ(b.queries_sent(), sent + 1);
}

TEST(app_browser_while_running_and_teardown) {
  // Queries while the stub solves are answered at batch boundaries; destroying the model with a query in
  // flight returns promptly (the watermark cancels it) and drops the late answer.
  JobModel job("hu_postflop_stub");
  job.build("", {});
  CHECK(test::wait_until(10, [&] {
    job.poll();
    return job.state() == api::JobState::kReady;
  }));
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 100000;
  CHECK(job.go(t).ok());
  ManualPoster ui;
  {
    BrowserModel b(ui.poster());
    b.set_source(job.solution());
    CHECK(settle(b, ui));
    CHECK(b.snapshot() != nullptr);
    const uint32_t it0 = b.snapshot()->node().iteration;
    test::wait_until(2, [&] {
      job.poll();
      return job.progress().iteration > it0 + 5;
    });
    b.refresh();
    CHECK(settle(b, ui));
    CHECK(b.snapshot()->node().iteration > it0);
    b.refresh();  // in flight at destruction
  }
  ui.drain();  // the late answer finds the model gone
  job.stop();
  CHECK(test::wait_until(10, [&] {
    job.poll();
    return job.state() == api::JobState::kStopped;
  }));
}
