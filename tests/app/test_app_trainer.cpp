// TR5 (docs/design/trainer.md §8; docs/design/tr2_tr5.md): unit tests for toolkit-free TrainerModel
// (table view, action shortcuts, Practice vs Play feedback, timed bot stepping, 3-line cumulative SVG
// graph, session breakdowns & newest-first hand list, step-by-step replayer + Browser target, and
// trainer.sqlite persistence + JSONL/HH export).
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "app/job_model.hpp"
#include "app/trainer_model.hpp"
#include "fixtures.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

namespace {

struct StubSolvedSpot {
  JobModel job{"hu_postflop_stub"};
  SolutionRef sol;

  StubSolvedSpot() {
    CHECK(job.build("", {}).ok());
    CHECK(test::wait_until(10, [&] {
      job.poll();
      return job.state() == api::JobState::kReady;
    }));
    api::Targets t;
    t.target_metric = 0.0;
    t.max_iterations = 5;
    CHECK(job.go(t).ok());
    CHECK(test::wait_until(15, [&] {
      job.poll();
      return job.state() == api::JobState::kFinished;
    }));
    sol = job.solution();
    CHECK(sol != nullptr);
  }
};

std::string to_lower_ascii(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

bool is_known_color_key(const std::string& k) {
  static const char* const kValid[] = {
      "fold", "check", "call", "bet-le25", "bet-le50", "bet-le80", "bet-le125", "bet-over", "allin",
  };
  for (const char* v : kValid) {
    if (k == v) return true;
  }
  return false;
}

size_t count_occurrences(const std::string& haystack, const std::string& needle) {
  if (needle.empty()) return 0;
  size_t count = 0;
  size_t pos = 0;
  while ((pos = haystack.find(needle, pos)) != std::string::npos) {
    ++count;
    pos += needle.size();
  }
  return count;
}

// Plays the active hand to completion using passive actions (Check/Call preferred, else action 0).
// Returns the number of hero actions taken.
int play_hand_to_end(TrainerModel& model, bool step_bots_one_by_one, int* bot_ticks_out = nullptr,
                     bool* tested_facing_bet_keys = nullptr) {
  int hero_acts = 0;
  int guard = 0;
  while (guard++ < 128) {
    const TrainerTableView tv = model.table_view();
    if (tv.hand_over) break;
    if (tv.hero_to_act) {
      CHECK(!tv.actions.empty());
      int32_t fold_idx = model.action_for_key("f");
      int32_t call_idx = model.action_for_key("c");
      int32_t check_idx = model.action_for_key("k");
      if (fold_idx >= 0 && check_idx < 0 && call_idx >= 0) {
        CHECK_EQ(model.action_for_key("F"), fold_idx);
        CHECK_EQ(model.action_for_key("C"), call_idx);
        if (tested_facing_bet_keys) *tested_facing_bet_keys = true;
      }
      int32_t chosen = check_idx >= 0 ? check_idx : (call_idx >= 0 ? call_idx : tv.actions[0].index);
      CHECK(model.hero_act(chosen).ok());
      ++hero_acts;
    } else if (step_bots_one_by_one) {
      const bool stepped = model.tick_bot();
      CHECK(stepped);
      if (bot_ticks_out) ++(*bot_ticks_out);
    } else {
      CHECK(model.finish_bots().ok());
    }
  }
  CHECK(model.table_view().hand_over);
  return hero_acts;
}

api::PracticeHandRecord make_synthetic_hand(uint64_t idx, double actual_bb, double allin_bb, double aivat_bb,
                                            double ev_loss_bb) {
  api::PracticeHandRecord rec;
  rec.hand_index = idx;
  rec.seed = idx + 100;
  rec.num_seats = 2;
  rec.hero_seat = 0;
  rec.seat_ids = {"BB", "BTN"};
  rec.bb = 2;
  rec.score.actual_bb = actual_bb;
  rec.score.actual_chips = actual_bb * 2.0;
  rec.score.allin_adj_bb = allin_bb;
  rec.score.allin_adj_chips = allin_bb * 2.0;
  rec.score.aivat_bb = aivat_bb;
  rec.score.aivat_chips = aivat_bb * 2.0;
  rec.score.has_aivat = true;
  rec.score.total_ev_loss_bb = ev_loss_bb;
  rec.score.total_ev_loss_chips = ev_loss_bb * 2.0;
  rec.score.has_ev_loss = true;
  return rec;
}

}  // namespace

TEST(app_trainer_play_and_feedback) {
  StubSolvedSpot spot;

  // --- Practice mode with timed bot stepping (bot_speed_ms > 0) ---
  TrainerModel model;
  TrainerTableView idle = model.table_view();
  CHECK(!idle.active);
  CHECK_EQ(idle.board.size(), size_t(5));
  CHECK_EQ(model.action_for_key("1"), -1);

  TrainerSessionConfig cfg;
  cfg.name = "Flop Practice";
  cfg.mode = api::PracticeMode::kPostflopDrill;
  cfg.primary_path = "/virtual/hu_stub.isol";
  cfg.hero_seat = 0;  // OOP BB acts first on flop
  cfg.seed = 42;
  cfg.bot_speed_ms = 250;
  cfg.feedback = TrainerFeedbackMode::kPractice;

  CHECK(model.start_session_with_solutions(cfg, spot.sol.get()).ok());
  CHECK(!model.session_id().empty());

  const TrainerTableView tv0 = model.table_view();
  CHECK(tv0.active);
  CHECK(!tv0.hand_over);
  CHECK(tv0.hero_to_act);
  CHECK_EQ(tv0.hand_index, uint64_t(0));
  CHECK(tv0.session_name == "Flop Practice");
  CHECK(tv0.feedback_label == "Practice");
  CHECK(tv0.pot_text.find("bb") != std::string::npos);
  CHECK_EQ(tv0.seats.size(), size_t(2));
  CHECK_EQ(tv0.board.size(), size_t(5));
  CHECK(tv0.board[0].present && tv0.board[1].present && tv0.board[2].present);
  CHECK(!tv0.board[3].present && !tv0.board[4].present);
  CHECK(tv0.board[0].suit >= 0 && tv0.board[0].suit <= 3);

  // Hero cards visible; bot cards hidden before showdown.
  CHECK(tv0.seats[0].is_hero);
  CHECK(tv0.seats[0].is_actor);
  CHECK(tv0.seats[0].cards_visible);
  CHECK(!tv0.seats[0].card1.empty() && !tv0.seats[0].card2.empty());
  CHECK(tv0.seats[0].suit1 >= 0 && tv0.seats[0].suit1 <= 3);
  CHECK(tv0.seats[0].suit2 >= 0 && tv0.seats[0].suit2 <= 3);
  CHECK(!tv0.seats[1].is_hero);
  CHECK(!tv0.seats[1].cards_visible);
  CHECK(tv0.seats[1].card1.empty() && tv0.seats[1].card2.empty());
  CHECK_EQ(tv0.seats[1].suit1, -1);
  CHECK_EQ(tv0.seats[1].suit2, -1);

  // Action buttons and color keys.
  CHECK(!tv0.actions.empty());
  for (const auto& btn : tv0.actions) {
    CHECK(!btn.label.empty());
    CHECK(is_known_color_key(btn.color_key));
  }
  CHECK(!tv0.feedback.visible);

  // Shortcut resolution: 1..9, K, C (falls back to Check when no Call), F (-1 when no Fold).
  CHECK_EQ(model.action_for_key("1"), tv0.actions[0].index);
  CHECK_EQ(model.action_for_key("9"), -1);
  CHECK_EQ(model.action_for_key(""), -1);
  CHECK_EQ(model.action_for_key("z"), -1);
  const int32_t k_idx = model.action_for_key("k");
  CHECK(k_idx >= 0);
  CHECK_EQ(model.action_for_key("K"), k_idx);
  CHECK_EQ(model.action_for_key("c"), k_idx);
  CHECK_EQ(model.action_for_key("C"), k_idx);
  CHECK_EQ(model.action_for_key("f"), -1);
  CHECK_EQ(model.action_for_key("F"), -1);

  // Hero checks: Practice feedback appears immediately, bot waits for tick_bot().
  CHECK(model.hero_act(k_idx).ok());
  const TrainerTableView tv_after_act = model.table_view();
  CHECK(!tv_after_act.hand_over);
  CHECK(!tv_after_act.hero_to_act);
  CHECK_EQ(model.action_for_key("1"), -1);
  CHECK(tv_after_act.feedback.visible);
  CHECK(!tv_after_act.feedback.header.empty());
  CHECK(!tv_after_act.feedback.probs.empty());
  CHECK(tv_after_act.feedback.has_ev_loss);
  CHECK(!tv_after_act.feedback.ev_loss_text.empty());
  int chosen_cnt = 0;
  for (const auto& p : tv_after_act.feedback.probs) {
    CHECK(is_known_color_key(p.color_key));
    if (p.chosen) ++chosen_cnt;
  }
  CHECK_EQ(chosen_cnt, 1);

  const TrainerBrowserTarget fbt = model.feedback_browser_target();
  CHECK(fbt.valid());
  CHECK(fbt.solution_path == "/virtual/hu_stub.isol");
  CHECK(!fbt.node_path.empty());

  int bot_ticks = 0;
  bool tested_facing_bet = false;
  play_hand_to_end(model, /*step_bots_one_by_one=*/true, &bot_ticks, &tested_facing_bet);
  CHECK(bot_ticks > 0);
  CHECK(!model.tick_bot());  // no-op once hand_over

  // Play a 2nd hand and check newest-first session hand list + breakdowns.
  CHECK(model.next_hand().ok());
  play_hand_to_end(model, /*step_bots_one_by_one=*/true, &bot_ticks, &tested_facing_bet);

  const TrainerSessionView sv = model.session_view();
  CHECK_EQ(sv.hands, uint64_t(2));
  CHECK_EQ(sv.hand_list.size(), size_t(2));
  CHECK_EQ(sv.hand_list[0].hand_index, uint64_t(1));  // newest first
  CHECK_EQ(sv.hand_list[1].hand_index, uint64_t(0));
  CHECK(!sv.hand_list[0].hero_cards.empty());
  CHECK(!sv.hand_list[0].board_text.empty());
  CHECK(!sv.actual_summary.empty());
  CHECK(!sv.allin_summary.empty());
  CHECK(!sv.aivat_summary.empty());
  CHECK(sv.variance_text.find("var reduction") != std::string::npos);
  CHECK(sv.ev_loss_summary.find("bb/100") != std::string::npos);
  CHECK(!sv.by_seat.empty());
  CHECK(!sv.by_pot_type.empty());
  CHECK(!sv.by_street.empty());
  CHECK(!sv.by_source.empty());
  CHECK(sv.graph.has_data);

  // --- Play mode: feedback stays hidden mid-hand, revealed once hand_over ---
  TrainerModel play_model;
  TrainerSessionConfig play_cfg = cfg;
  play_cfg.name = "Play Mode Test";
  play_cfg.feedback = TrainerFeedbackMode::kPlay;
  play_cfg.bot_speed_ms = 250;
  CHECK(play_model.start_session_with_solutions(play_cfg, spot.sol.get()).ok());

  const int32_t play_check = play_model.action_for_key("k");
  CHECK(play_check >= 0);
  CHECK(play_model.hero_act(play_check).ok());

  const TrainerTableView mid_play = play_model.table_view();
  CHECK(!mid_play.hand_over);
  CHECK(!mid_play.feedback.visible);
  CHECK(!play_model.feedback_browser_target().valid());

  play_hand_to_end(play_model, /*step_bots_one_by_one=*/false);
  const TrainerTableView end_play = play_model.table_view();
  CHECK(end_play.hand_over);
  CHECK(end_play.feedback.visible);
  CHECK(play_model.feedback_browser_target().valid());
}

TEST(app_trainer_graph_paths) {
  // 0 hands
  {
    const api::PracticeHandRecordVec empty;
    const TrainerGraphView g = TrainerModel::build_graph(empty, 360.0, 140.0);
    CHECK(!g.has_data);
    CHECK(g.actual_path.empty());
    CHECK(g.allin_path.empty());
    CHECK(g.aivat_path.empty());
    CHECK_NEAR(g.zero_y, 70.0, 1e-6);
    CHECK(g.min_label == "0.0 bb");
    CHECK(g.max_label == "0.0 bb");
  }

  // 1 hand
  {
    api::PracticeHandRecordVec one;
    one.push_back(make_synthetic_hand(0, 4.0, 2.5, 1.2, 0.1));
    const TrainerGraphView g = TrainerModel::build_graph(one, 360.0, 140.0);
    CHECK(g.has_data);
    CHECK(g.actual_path.rfind("M ", 0) == 0);
    CHECK(g.allin_path.rfind("M ", 0) == 0);
    CHECK(g.aivat_path.rfind("M ", 0) == 0);
    CHECK_EQ(count_occurrences(g.actual_path, " L "), size_t(1));
    CHECK_EQ(count_occurrences(g.allin_path, " L "), size_t(1));
    CHECK_EQ(count_occurrences(g.aivat_path, " L "), size_t(1));
    CHECK(g.actual_path != g.allin_path);
    CHECK(g.actual_path != g.aivat_path);
    CHECK(g.allin_path != g.aivat_path);
    CHECK_NEAR(g.zero_y, 132.0, 1e-6);  // min_y == 0 -> bottom pad (140 - 8)
    CHECK(g.max_label == "+4.0 bb");
    CHECK(g.min_label == "0.0 bb");
  }

  // N hands spanning positive and negative values
  {
    api::PracticeHandRecordVec many;
    many.push_back(make_synthetic_hand(0, 6.0, 4.0, 2.0, 0.0));
    many.push_back(make_synthetic_hand(1, -10.0, -5.0, -1.0, 0.3));
    many.push_back(make_synthetic_hand(2, 12.0, 7.0, 3.0, 0.02));
    many.push_back(make_synthetic_hand(3, -3.0, -2.0, 1.0, 0.15));
    many.push_back(make_synthetic_hand(4, 7.4, 2.0, 0.5, 0.0));
    // Cumulative ranges:
    // actual: 0, 6, -4, 8, 5, 12.4   (min=-4.0, max=12.4)
    // allin:  0, 4, -1, 6, 4, 6.0
    // aivat:  0, 2,  1, 4, 5, 5.5
    const TrainerGraphView g = TrainerModel::build_graph(many, 400.0, 160.0);
    CHECK(g.has_data);
    CHECK_NEAR(g.view_width, 400.0, 1e-6);
    CHECK_NEAR(g.view_height, 160.0, 1e-6);
    CHECK_EQ(count_occurrences(g.actual_path, " L "), size_t(5));
    CHECK_EQ(count_occurrences(g.allin_path, " L "), size_t(5));
    CHECK_EQ(count_occurrences(g.aivat_path, " L "), size_t(5));
    CHECK(g.actual_path != g.allin_path);
    CHECK(g.actual_path != g.aivat_path);
    CHECK(g.allin_path != g.aivat_path);
    CHECK(g.max_label == "+12.4 bb");
    CHECK(g.min_label == "-4.0 bb");
    // zero_y = 8 + (12.4 - 0) / (12.4 - (-4.0)) * (160 - 16)
    const double expected_zero_y = 8.0 + (12.4 / 16.4) * 144.0;
    CHECK_NEAR(g.zero_y, expected_zero_y, 1e-4);
  }

  // Flat 0 hands
  {
    api::PracticeHandRecordVec flat;
    flat.push_back(make_synthetic_hand(0, 0.0, 0.0, 0.0, 0.0));
    flat.push_back(make_synthetic_hand(1, 0.0, 0.0, 0.0, 0.0));
    const TrainerGraphView g = TrainerModel::build_graph(flat, 360.0, 140.0);
    CHECK(g.has_data);
    CHECK_NEAR(g.zero_y, 70.0, 1e-6);
    CHECK_EQ(count_occurrences(g.actual_path, " L "), size_t(2));
  }
}

TEST(app_trainer_replayer_and_browser_target) {
  StubSolvedSpot spot;

  TrainerModel model;
  TrainerSessionConfig cfg;
  cfg.name = "Replayer Test";
  cfg.mode = api::PracticeMode::kPostflopDrill;
  cfg.primary_path = "/solutions/hu_sample.isol";
  cfg.hero_seat = 0;
  cfg.seed = 77;
  cfg.bot_speed_ms = 0;  // instant bots
  cfg.feedback = TrainerFeedbackMode::kPractice;

  CHECK(model.start_session_with_solutions(cfg, spot.sol.get()).ok());
  play_hand_to_end(model, /*step_bots_one_by_one=*/false);

  // Missing hand returns kNotFound.
  CHECK(model.open_replayer(999).code == api::Code::kNotFound);
  CHECK(!model.replayer_view().active);
  CHECK(!model.replayer_browser_target().valid());

  // Open recorded hand 0.
  CHECK(model.open_replayer(0).ok());
  const TrainerReplayerView rv0 = model.replayer_view();
  CHECK(rv0.active);
  CHECK_EQ(rv0.hand_index, uint64_t(0));
  CHECK(rv0.total_steps >= 2);
  CHECK_EQ(rv0.current_step, 0);
  CHECK_EQ(rv0.steps.size(), static_cast<size_t>(rv0.total_steps));
  CHECK(!rv0.header.empty());
  CHECK(!rv0.settlement_text.empty());

  // Replayer reveals ALL seats' hole cards.
  CHECK_EQ(rv0.seats.size(), size_t(2));
  for (const auto& seat : rv0.seats) {
    CHECK(seat.cards_visible);
    CHECK(!seat.card1.empty() && !seat.card2.empty());
    CHECK(seat.suit1 >= 0 && seat.suit1 <= 3);
    CHECK(seat.suit2 >= 0 && seat.suit2 <= 3);
  }

  // Decision detail shows solver strategy probabilities.
  CHECK(rv0.decision_detail.visible);
  CHECK(!rv0.decision_detail.probs.empty());
  double prob_sum = 0.0;
  int chosen_cnt = 0;
  for (const auto& p : rv0.decision_detail.probs) {
    CHECK(p.prob >= 0.0 && p.prob <= 1.0001);
    prob_sum += p.prob;
    if (p.chosen) ++chosen_cnt;
  }
  CHECK_NEAR(prob_sum, 1.0, 1e-3);
  CHECK_EQ(chosen_cnt, 1);

  // Browser target valid at step 0.
  const TrainerBrowserTarget bt0 = model.replayer_browser_target();
  CHECK(bt0.valid());
  CHECK(bt0.solution_path == "/solutions/hu_sample.isol");
  CHECK(bt0.node_path == rv0.steps[0].node_path);

  // Step forward / last / prev / first / jump clamping.
  model.replayer_next();
  const TrainerReplayerView rv1 = model.replayer_view();
  CHECK_EQ(rv1.current_step, 1);
  CHECK(model.replayer_browser_target().node_path == rv1.steps[1].node_path);

  model.replayer_last();
  const TrainerReplayerView rv_last = model.replayer_view();
  CHECK_EQ(rv_last.current_step, rv0.total_steps - 1);
  CHECK(model.replayer_browser_target().node_path == rv_last.steps.back().node_path);

  model.replayer_prev();
  CHECK_EQ(model.replayer_view().current_step, rv0.total_steps - 2);

  model.replayer_first();
  CHECK_EQ(model.replayer_view().current_step, 0);

  model.replayer_jump(rv0.total_steps + 50);
  CHECK_EQ(model.replayer_view().current_step, rv0.total_steps - 1);

  model.replayer_jump(-10);
  CHECK_EQ(model.replayer_view().current_step, 0);

  model.close_replayer();
  CHECK(!model.replayer_view().active);
  CHECK(!model.replayer_browser_target().valid());
}

TEST(app_trainer_store_roundtrip_and_export) {
  StubSolvedSpot spot;
  test::TempDir dir("trainer_store");
  const std::string db_path = (dir / "trainer.sqlite").string();

  std::string sid;
  TrainerSessionView orig_sv;

  {
    TrainerModel model;
    CHECK(model.open_store(db_path).ok());

    TrainerSessionConfig cfg;
    cfg.name = "Saved Drill Session";
    cfg.mode = api::PracticeMode::kPostflopDrill;
    cfg.primary_path = "/solutions/persisted_stub.isol";
    cfg.hero_seat = 0;
    cfg.seed = 12345;
    cfg.bot_speed_ms = 0;
    cfg.feedback = TrainerFeedbackMode::kPractice;

    CHECK(model.start_session_with_solutions(cfg, spot.sol.get()).ok());
    sid = model.session_id();
    CHECK(!sid.empty());

    for (int h = 0; h < 3; ++h) {
      if (h > 0) CHECK(model.next_hand().ok());
      play_hand_to_end(model, /*step_bots_one_by_one=*/false);
    }

    orig_sv = model.session_view();
    CHECK_EQ(orig_sv.hands, uint64_t(3));
    CHECK_EQ(orig_sv.hand_list.size(), size_t(3));
  }

  // Reopen trainer.sqlite in a fresh TrainerModel and verify session + hands + stats survive.
  TrainerModel reopened;
  CHECK(reopened.open_store(db_path).ok());

  api::Status st;
  const api::TrainerSessionMetaVec sessions = reopened.saved_sessions(st);
  CHECK(st.ok());
  CHECK(!sessions.empty());
  bool found = false;
  for (const auto& s : sessions) {
    if (s.session_id == sid) {
      found = true;
      CHECK(s.name == "Saved Drill Session");
      CHECK_EQ(s.hands, uint64_t(3));
      CHECK(s.primary_path == "/solutions/persisted_stub.isol");
    }
  }
  CHECK(found);

  CHECK(reopened.load_saved_session(sid).ok());
  CHECK(reopened.session_id() == sid);
  const TrainerSessionView loaded_sv = reopened.session_view();
  CHECK_EQ(loaded_sv.hands, orig_sv.hands);
  CHECK_EQ(loaded_sv.hand_list.size(), orig_sv.hand_list.size());
  CHECK(loaded_sv.actual_summary == orig_sv.actual_summary);
  CHECK(loaded_sv.allin_summary == orig_sv.allin_summary);
  CHECK(loaded_sv.aivat_summary == orig_sv.aivat_summary);
  CHECK(loaded_sv.ev_loss_summary == orig_sv.ev_loss_summary);
  CHECK_EQ(loaded_sv.hand_list[0].hand_index, uint64_t(2));
  CHECK_EQ(loaded_sv.hand_list[2].hand_index, uint64_t(0));

  // Replayer works on loaded past session.
  CHECK(reopened.open_replayer(1).ok());
  CHECK(reopened.replayer_view().active);
  CHECK(reopened.replayer_browser_target().valid());
  CHECK(reopened.replayer_browser_target().solution_path == "/solutions/persisted_stub.isol");

  // Export JSONL and plain-text HH and verify contents + zero third-party product names.
  const std::string jsonl_path = (dir / "session.jsonl").string();
  const std::string hh_path = (dir / "session.hh.txt").string();
  CHECK(reopened.export_jsonl(jsonl_path).ok());
  CHECK(reopened.export_hh(hh_path).ok());

  const std::string jsonl_text = test::read_text(jsonl_path);
  const std::string hh_text = test::read_text(hh_path);
  CHECK(!jsonl_text.empty());
  CHECK(!hh_text.empty());

  // Parse each JSONL line as valid gs.hand/1 JSON.
  std::istringstream iss(jsonl_text);
  std::string line;
  int json_lines = 0;
  while (std::getline(iss, line)) {
    if (line.empty()) continue;
    const auto doc = nlohmann::json::parse(line, nullptr, false);
    CHECK(!doc.is_discarded());
    CHECK(doc.is_object());
    CHECK(doc.value("schema", "") == "gs.hand/1");
    ++json_lines;
  }
  CHECK_EQ(json_lines, 3);

  CHECK(hh_text.find("*** HOLE CARDS ***") != std::string::npos);
  CHECK(hh_text.find("*** SUMMARY ***") != std::string::npos);

  const std::string jsonl_lower = to_lower_ascii(jsonl_text);
  const std::string hh_lower = to_lower_ascii(hh_text);
  for (const char* banned : {"pokerstars", "ggpoker", "partypoker", "888poker", "winamax",
                             "americas cardroom", "piosolver", "gtowizard", "gto wizard"}) {
    CHECK(jsonl_lower.find(banned) == std::string::npos);
    CHECK(hh_lower.find(banned) == std::string::npos);
  }

  // Delete session and confirm removal.
  CHECK(reopened.delete_saved_session(sid).ok());
  const api::TrainerSessionMetaVec after_del = reopened.saved_sessions(st);
  CHECK(st.ok());
  bool still_there = false;
  for (const auto& s : after_del) {
    if (s.session_id == sid) still_there = true;
  }
  CHECK(!still_there);
}

TEST(app_trainer_review_regressions) {
  StubSolvedSpot spot;
  test::TempDir dir("trainer_review_reg");
  const std::string db_path = (dir / "trainer.sqlite").string();

  // (a) + (d): Replayer pot_text, non-double-subtracted postflop stacks, per-street bet_text,
  // and non-duplicated EV loss in feedback.header.
  TrainerModel model;
  TrainerSessionConfig cfg;
  cfg.name = "Regression Drill";
  cfg.mode = api::PracticeMode::kPostflopDrill;
  cfg.primary_path = "/virtual/hu_reg.isol";
  cfg.hero_seat = 0;
  cfg.seed = 314;
  cfg.bot_speed_ms = 250;
  cfg.feedback = TrainerFeedbackMode::kPractice;

  CHECK(model.start_session_with_solutions(cfg, spot.sol.get()).ok());
  const TrainerTableView tv0 = model.table_view();
  CHECK(tv0.active);
  CHECK(tv0.hero_to_act);
  CHECK(!tv0.pot_text.empty());
  CHECK_EQ(tv0.seats.size(), size_t(2));
  CHECK(!tv0.seats[0].all_in);
  CHECK(!tv0.seats[1].all_in);
  CHECK(tv0.seats[0].bet_text.empty());
  CHECK(tv0.seats[1].bet_text.empty());

  // Pick a bet action if available so step 1 has a non-empty street bet.
  int32_t bet_idx = -1;
  for (const auto& btn : tv0.actions) {
    if (btn.color_key != "fold" && btn.color_key != "check" && btn.color_key != "call") {
      bet_idx = btn.index;
      break;
    }
  }
  const int32_t first_act = bet_idx >= 0 ? bet_idx : tv0.actions[0].index;
  CHECK(model.hero_act(first_act).ok());

  const TrainerTableView tv_after_act = model.table_view();
  CHECK(tv_after_act.feedback.visible);
  CHECK(tv_after_act.feedback.has_ev_loss);
  CHECK(!tv_after_act.feedback.ev_loss_text.empty());
  CHECK(tv_after_act.feedback.header.find("EV loss:") == std::string::npos);

  play_hand_to_end(model, /*step_bots_one_by_one=*/true);

  CHECK(model.open_replayer(0).ok());
  const TrainerReplayerView rv0 = model.replayer_view();
  CHECK(rv0.active);
  CHECK(!rv0.pot_text.empty());
  CHECK(rv0.pot_text == tv0.pot_text);
  CHECK_EQ(rv0.seats.size(), size_t(2));
  CHECK(rv0.seats[0].stack_text == tv0.seats[0].stack_text);
  CHECK(rv0.seats[1].stack_text == tv0.seats[1].stack_text);
  CHECK(!rv0.seats[0].all_in);
  CHECK(!rv0.seats[1].all_in);
  CHECK(rv0.seats[0].bet_text.empty());
  CHECK(rv0.seats[1].bet_text.empty());
  CHECK(rv0.decision_detail.visible);
  CHECK(rv0.decision_detail.header.find("EV loss:") == std::string::npos);

  if (bet_idx >= 0 && rv0.total_steps >= 2) {
    model.replayer_next();
    const TrainerReplayerView rv1 = model.replayer_view();
    CHECK(rv1.pot_text == tv_after_act.pot_text);
    CHECK(rv1.seats[0].stack_text == tv_after_act.seats[0].stack_text);
    CHECK(rv1.seats[0].bet_text == tv_after_act.seats[0].bet_text);
    CHECK(!rv1.seats[0].bet_text.empty());
    CHECK(rv1.seats[1].bet_text.empty());
  }

  // Breakdown cells are compact (no repeated "bb/100" unit suffix per cell).
  const TrainerSessionView sv = model.session_view();
  CHECK(!sv.by_seat.empty());
  for (const auto& row : sv.by_seat) {
    CHECK(row.actual_text.find("bb/100") == std::string::npos);
    CHECK(row.aivat_text.find("bb/100") == std::string::npos);
    CHECK(row.ev_loss_text.find("bb/100") == std::string::npos);
  }

  // (b) open_store() persists active session, deleting active session detaches session_id_,
  // and export_jsonl/export_hh still write non-empty hands from memory.
  const std::string active_sid = model.session_id();
  CHECK(!active_sid.empty());
  CHECK(model.open_store(db_path).ok());

  api::Status st;
  const api::TrainerSessionMetaVec saved_before = model.saved_sessions(st);
  CHECK(st.ok());
  bool found_active = false;
  for (const auto& s : saved_before) {
    if (s.session_id == active_sid) {
      found_active = true;
      CHECK_EQ(s.hands, uint64_t(1));
    }
  }
  CHECK(found_active);

  CHECK(model.delete_saved_session(active_sid).ok());
  CHECK(model.session_id().empty());
  CHECK(model.table_view().active);
  CHECK_EQ(model.session_view().hands, uint64_t(1));

  const std::string jsonl_path = (dir / "detached.jsonl").string();
  const std::string hh_path = (dir / "detached.hh.txt").string();
  CHECK(model.export_jsonl(jsonl_path).ok());
  CHECK(model.export_hh(hh_path).ok());
  const std::string jsonl_text = test::read_text(jsonl_path);
  const std::string hh_text = test::read_text(hh_path);
  CHECK(!jsonl_text.empty());
  CHECK(!hh_text.empty());
  CHECK(jsonl_text.find("gs.hand/1") != std::string::npos);
  CHECK(hh_text.find("*** SUMMARY ***") != std::string::npos);

  // Atomic start_session failure leaves previous active session intact.
  TrainerSessionConfig bad_cfg = cfg;
  bad_cfg.primary_path = (dir / "does_not_exist.isol").string();
  CHECK(!model.start_session(bad_cfg).ok());
  CHECK(model.table_view().active);
  CHECK_EQ(model.session_view().hands, uint64_t(1));

  // (c) build_graph() with 1,000 hands caps vertices (<= 513 points) and produces valid SVG paths.
  api::PracticeHandRecordVec thousand;
  thousand.reserve(1000);
  for (uint64_t i = 0; i < 1000; ++i) {
    const double delta = (i % 3 == 0) ? 2.5 : -1.0;
    thousand.push_back(make_synthetic_hand(i, delta, delta * 0.75, delta * 0.5, 0.04));
  }
  const TrainerGraphView g1000 = TrainerModel::build_graph(thousand, 360.0, 140.0);
  CHECK(g1000.has_data);
  CHECK(g1000.actual_path.rfind("M ", 0) == 0);
  CHECK(g1000.allin_path.rfind("M ", 0) == 0);
  CHECK(g1000.aivat_path.rfind("M ", 0) == 0);
  const size_t actual_pts = 1 + count_occurrences(g1000.actual_path, " L ");
  const size_t allin_pts = 1 + count_occurrences(g1000.allin_path, " L ");
  const size_t aivat_pts = 1 + count_occurrences(g1000.aivat_path, " L ");
  CHECK(actual_pts >= 2 && actual_pts <= 513);
  CHECK(allin_pts >= 2 && allin_pts <= 513);
  CHECK(aivat_pts >= 2 && aivat_pts <= 513);

  // Enforce cfg.target_hands when > 0.
  TrainerModel capped;
  TrainerSessionConfig capped_cfg = cfg;
  capped_cfg.target_hands = 1;
  capped_cfg.bot_speed_ms = 0;
  CHECK(capped.start_session_with_solutions(capped_cfg, spot.sol.get()).ok());
  play_hand_to_end(capped, /*step_bots_one_by_one=*/false);
  const api::Status cap_st = capped.next_hand();
  CHECK(!cap_st.ok());
  CHECK(cap_st.code == api::Code::kInvalidArgument);
}
