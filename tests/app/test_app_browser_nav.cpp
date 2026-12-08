// C3' BrowserModel, U4a (S2) over the stub engine: history with snapshots (D8), the progress-bar-and-dim
// rule (gui.md §3.6), vertical browsing (⌘ / ⇧⌘ arrows, §2.8) including a burst and an isomorphic card, the
// line view's card picker (ChanceView on the query thread), typing a card at a chance node, the engine
// fallback to the deepest common node, and the Workspace's nav.rank_* / nav.suit_* / nav.outer_* /
// nav.choose_card commands.
#include <chrono>
#include <filesystem>

#include "app/browser_model.hpp"
#include "app/job_model.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
using Clock = std::chrono::steady_clock;

namespace {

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
    return !b.loading() && (!b.chance_pick() || !b.chance_pick()->loading);
  });
}

int C(const char* s) { return *parse_card(s); }

}  // namespace

TEST(app_browser_nav_history_snapshots_and_busy) {
  auto job = solved_stub(10);
  ManualPoster ui;
  BrowserModel b(ui.poster());
  b.set_source(job->solution());
  CHECK(settle(b, ui));
  CHECK(b.history_snapshot(0) != nullptr);  // the root's answer is kept on its entry

  // A navigation in flight: no bar and no dim before 150 ms, then the bar, and the grid (still the root)
  // is dimmed, never emptied.
  b.go_to("X");
  const auto t0 = Clock::now();
  BrowserModel::Busy busy = b.busy(t0);
  CHECK(!busy.progress && !busy.dim);
  CHECK(busy.recheck_ms > 0 && busy.recheck_ms <= BrowserModel::kSlowMs);
  busy = b.busy(t0 + std::chrono::milliseconds(BrowserModel::kSlowMs + 50));
  CHECK(busy.progress && busy.dim);
  CHECK(b.snapshot() && b.snapshot()->node().header.path == "-");
  CHECK(settle(b, ui));
  busy = b.busy(Clock::now() + std::chrono::seconds(1));
  CHECK(!busy.progress && !busy.dim && busy.recheck_ms < 0);
  CHECK(b.history_snapshot(1) && b.history_snapshot(1)->node().header.path == "X");

  // D8: Back hits NodeCache immediately when valid, and shows the kept snapshot while re-querying after invalidation.
  const uint64_t hits_before = b.cache_hits();
  b.back();
  CHECK(b.snapshot() && b.snapshot()->node().header.path == "-");
  CHECK(!b.loading());
  CHECK_EQ(b.cache_hits(), hits_before + 1);
  b.forward();
  CHECK(b.snapshot()->node().header.path == "X");

  b.invalidate_cache();
  const uint64_t sent = b.queries_sent();
  b.back();
  CHECK(b.snapshot() && b.snapshot()->node().header.path == "-");
  CHECK(b.loading());
  CHECK_EQ(b.queries_sent(), sent + 1);
  busy = b.busy(Clock::now() + std::chrono::seconds(1));
  CHECK(busy.progress && !busy.dim);  // the shown node is the requested one: bar only
  CHECK(settle(b, ui));
  b.forward();
  CHECK(b.snapshot()->node().header.path == "X");
  CHECK(settle(b, ui));
  // A refresh of the same node keeps it undimmed as well.
  b.refresh();
  CHECK(!b.busy(Clock::now() + std::chrono::seconds(1)).dim);
  CHECK(settle(b, ui));
  // Bounded memory: only the newest kKeptSnapshots entries keep their snapshot.
  for (size_t i = 0; i < BrowserModel::kKeptSnapshots + 2; ++i) {
    b.go_to(i % 2 ? "X" : "-");
    CHECK(settle(b, ui));
  }
  CHECK(b.history_snapshot(0) == nullptr);
  CHECK(b.history_snapshot(b.history().size() - 1) != nullptr);
  // The bound holds while walking the whole history back and forth: old entries reached with Back
  // re-query but do not keep their answer.
  auto kept = [&] {
    size_t n = 0;
    for (size_t i = 0; i < b.history().size(); ++i) n += b.history_snapshot(i) != nullptr;
    return n;
  };
  while (b.can_back()) {
    b.back();
    CHECK(settle(b, ui));
  }
  CHECK(b.history_snapshot(0) == nullptr);
  while (b.can_forward()) {
    b.forward();
    CHECK(settle(b, ui));
  }
  CHECK(kept() <= BrowserModel::kKeptSnapshots);
  CHECK(b.history_snapshot(b.history().size() - 1) != nullptr);
  // The gate's query hold: the query waits (loading, no answer) until released; no timing involved.
  b.set_test_hold_queries(true);
  b.go_to(b.path() == "X" ? "-" : "X");
  ui.drain();
  CHECK(b.loading());
  CHECK(b.snapshot()->node().header.path != b.path());
  b.set_test_hold_queries(false);
  CHECK(settle(b, ui));
  CHECK(b.snapshot()->node().header.path == b.path());
  // A model destroyed while a query is held does not hang (the destructor releases it).
  {
    BrowserModel held(ui.poster());
    held.set_source(job->solution());
    held.set_test_hold_queries(true);
    held.go_to("X");
  }
  ui.drain();
}

TEST(app_browser_nav_vertical_browsing) {
  auto job = solved_stub(10);
  ManualPoster ui;
  BrowserModel b(ui.poster());
  b.set_source(job->solution());
  CHECK(settle(b, ui));
  CHECK(!b.can_move_card(CardMove::kRankUp, false));  // no card above the root
  CHECK(b.root_board().size() == 3);
  b.go_to("X/B18/C/D8d/X");
  CHECK(settle(b, ui));
  CHECK(b.error().ok());
  CHECK(b.can_move_card(CardMove::kRankUp, false));
  CHECK(!b.can_move_card(CardMove::kRankUp, true));  // no outer card on the turn
  b.move_card(CardMove::kRankUp, false);
  CHECK(b.path() == "X/B18/C/D9d/X");
  CHECK(settle(b, ui));
  CHECK(b.snapshot()->node().header.path == "X/B18/C/D9d/X");
  CHECK(b.notice().empty());
  // A burst of ⌘↓ works on the requested path: each press moves one rank, only the last answer applies
  // (D8d is already in NodeCache so that step is a cache hit while the remaining 3 query the engine).
  const uint64_t sent = b.queries_sent();
  const uint64_t hits = b.cache_hits();
  for (int i = 0; i < 4; ++i) b.move_card(CardMove::kRankDown, false);
  CHECK(b.path() == "X/B18/C/D5d/X");
  CHECK(settle(b, ui));
  CHECK_EQ(b.queries_sent() + (b.cache_hits() - hits), sent + 4);
  CHECK(b.snapshot()->node().header.path == "X/B18/C/D5d/X");
  // ⌘→ / ⌘← change the suit; clubs and diamonds are interchangeable on QsJh2h, so one of 5c / 5d is
  // solved through the other (the resolved path differs from the display path).
  b.move_card(CardMove::kSuitPrev, false);
  CHECK(b.path() == "X/B18/C/D5c/X");
  CHECK(settle(b, ui));
  const std::string r5c = b.snapshot()->node().resolved_path;
  b.move_card(CardMove::kSuitNext, false);
  CHECK(settle(b, ui));
  const std::string r5d = b.snapshot()->node().resolved_path;
  CHECK(r5c == r5d);  // both resolve to the same solved instance
  // The river: inner = river card, outer = turn card.
  b.go_to("X/B18/C/D8d/X/X/D3c");
  CHECK(settle(b, ui));
  CHECK(b.error().ok());
  b.move_card(CardMove::kRankUp, true);
  CHECK(b.path() == "X/B18/C/D9d/X/X/D3c");
  CHECK(settle(b, ui));
  // The turn becomes the river card: the line stops at the river chance node, and notice() says so.
  b.go_to("X/B18/C/D8d/X/X/D9d");
  CHECK(settle(b, ui));
  b.move_card(CardMove::kRankUp, true);
  CHECK(b.path() == "X/B18/C/D9d/X/X");
  CHECK(!b.notice().empty());
  CHECK(settle(b, ui));
  CHECK(b.at_chance_node());
  // The engine fallback: a line it cannot follow under the new card stops at the deepest common node.
  b.go_to("X/B18/C/D8d/B999");
  CHECK(settle(b, ui));
  CHECK(b.error().code == api::Code::kNotFound);
  b.move_card(CardMove::kRankUp, false);
  CHECK(settle(b, ui));
  CHECK(b.path() == "X/B18/C/D9d");
  CHECK(b.error().ok());
  CHECK(b.notice().find("B999") != std::string::npos);
  CHECK(b.snapshot()->node().header.path == "X/B18/C/D9d");
}

TEST(app_browser_nav_card_picker_and_typing) {
  auto job = solved_stub(10);
  ManualPoster ui;
  BrowserModel b(ui.poster());
  b.set_source(job->solution());
  CHECK(settle(b, ui));
  CHECK(!b.can_choose_card());
  b.go_to("X/B18/C/D8d/X");
  CHECK(settle(b, ui));
  CHECK(b.can_choose_card());
  CHECK(b.choose_card_target() == std::optional<std::string>("X/B18/C"));
  b.open_chance_pick("X/B18/C");
  CHECK(b.chance_pick() && b.chance_pick()->loading);
  CHECK(settle(b, ui));
  const auto* p = b.chance_pick();
  CHECK(p != nullptr);
  if (!p) return;
  CHECK(p->view.status.ok());
  CHECK_EQ(p->view.cards.size(), size_t(52));
  CHECK_EQ(p->current, C("8d"));
  CHECK(p->title == "Turn card (after X B18 C)");
  int iso = 0;
  for (const auto& c : p->view.cards) iso += c.state == api::CardState::kIsomorphic;
  CHECK(iso > 0);
  CHECK(!b.pick_card(C("Qs")));  // dead (a board card): nothing sent
  CHECK(b.chance_pick() != nullptr);
  CHECK(b.pick_card(C("9h")));
  CHECK(b.path() == "X/B18/C/D9h/X");  // the line below the card is kept
  CHECK(b.chance_pick() == nullptr);
  CHECK(settle(b, ui));
  CHECK(b.snapshot()->node().header.path == "X/B18/C/D9h/X");
  // Typing a card at a chance node deals it.
  b.go_to("X/B18/C");
  CHECK(settle(b, ui));
  CHECK(b.at_chance_node());
  CHECK(b.choose_card_target() == std::optional<std::string>("X/B18/C"));
  CHECK(!b.deal_typed_card(C("Jh")));  // on the board
  CHECK(b.deal_typed_card(C("8d")));
  CHECK(b.path() == "X/B18/C/D8d");
  CHECK(settle(b, ui));
  // Elsewhere typing only works through an open picker.
  CHECK(!b.at_chance_node());
  CHECK(!b.deal_typed_card(C("7c")));
  b.open_chance_pick("X/B18/C");
  CHECK(settle(b, ui));
  CHECK(b.deal_typed_card(C("7c")));
  CHECK(b.path() == "X/B18/C/D7c");
  // At the river chance node, a picker open on the turn box takes the typed card (not the river).
  b.go_to("X/B18/C/D7c/X/X");
  CHECK(settle(b, ui));
  CHECK(b.at_chance_node());
  b.open_chance_pick("X/B18/C");
  CHECK(settle(b, ui));
  CHECK(b.deal_typed_card(C("6s")));
  CHECK(b.path() == "X/B18/C/D6s/X/X");
  CHECK(settle(b, ui));
  // Navigating elsewhere closes a pick.
  b.open_chance_pick("X/B18/C");
  b.root();
  CHECK(b.chance_pick() == nullptr);
  CHECK(settle(b, ui));
}

TEST(app_browser_nav_workspace_commands) {
  test::TempDir tmp("u4a_ws");
  ManualPoster ui;
  WorkspaceEnv env;
  env.engine_id = "hu_postflop_stub";
  env.post_to_ui = ui.poster();
  env.library_root = tmp / "lib";
  SpotDocument d = default_spot_document();
  d.engine.reset();
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 10;
  d.targets = t;
  Workspace w(env, Settings{}, d);
  auto run = [&](const std::function<bool()>& pred) {
    return test::wait_until(20, [&] {
      ui.drain();
      w.tick();
      ui.drain();
      return pred();
    });
  };
  CHECK(!w.can("nav.rank_next") && !w.can("nav.choose_card"));
  CHECK(w.perform("tree.build").ok());
  CHECK(run([&] { return w.job().state() == api::JobState::kReady; }));
  CHECK(w.perform("solver.go").ok());
  CHECK(run([&] {
    return w.job().state() == api::JobState::kFinished && w.browser().snapshot() && !w.browser().loading();
  }));
  CHECK(!w.can("nav.rank_next"));  // at the root
  w.browser().go_to("X/B18/C/D8d/X/X/D3c/X");
  CHECK(run([&] { return !w.browser().loading(); }));
  for (const char* id : {"nav.rank_next", "nav.rank_prev", "nav.suit_next", "nav.suit_prev", "nav.outer_rank_next",
                         "nav.outer_rank_prev", "nav.outer_suit_next", "nav.outer_suit_prev", "nav.choose_card"})
    CHECK(w.can(id));
  CHECK(w.perform("nav.rank_next").ok());
  CHECK(w.browser().path() == "X/B18/C/D8d/X/X/D4c/X");
  CHECK(w.perform("nav.outer_suit_next").ok());
  CHECK(w.browser().path() == "X/B18/C/D8h/X/X/D4c/X");
  CHECK(run([&] { return !w.browser().loading(); }));
  CHECK(w.browser().error().ok());
  CHECK(!is_window_command("nav.choose_card"));  // the shell opens the picker
  // A focused text field keeps ⌘ + arrows (they are not bare keys, so the menu rule applies in the shell).
  w.set_text_input_active(true);
  CHECK(w.can("nav.rank_next"));
  w.set_text_input_active(false);
}
