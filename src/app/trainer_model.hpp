// TR5 (docs/design/trainer.md §8; docs/design/tr2_tr5.md): toolkit-free app-core model for the iSolver Trainer
// window (table state, action bar, Practice/Play feedback, 3-line cumulative graph, session breakdowns, hand
// list, step-by-step replayer with "Open in Browser" target, and trainer.sqlite persistence).
// Strict app include rules: std headers, gpusolver/api/*.hpp, and app/*.hpp only (no Slint, SQLite, or JSON).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/practice.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

enum class TrainerFeedbackMode : int32_t {
  kPractice = 0,  // show solver strategy row + EV loss + "Show range" after every hero decision
  kPlay = 1,      // hide feedback until hand / session ends
};

struct TrainerSessionConfig {
  std::string name;
  api::PracticeMode mode = api::PracticeMode::kPreflopDrill;
  std::string primary_path;
  api::StringVec postflop_paths;
  std::string start_path = "-";
  api::SeatRotation rotation = api::SeatRotation::kFixed;
  int32_t hero_seat = 0;
  uint64_t seed = 1;
  uint32_t target_hands = 0;  // 0 = unlimited
  int32_t bot_speed_ms = 250; // 0 = instant
  TrainerFeedbackMode feedback = TrainerFeedbackMode::kPractice;
  api::FlopDrawMode flop_draw = api::FlopDrawMode::kNatural;
  bool allow_blueprint_fallback = true;
};

struct TrainerSeatView {
  int32_t seat = 0;
  std::string seat_id;
  std::string stack_text;
  std::string bet_text;
  std::string card1;       // "" when hidden
  std::string card2;       // "" when hidden
  int32_t suit1 = -1;      // 0..3 (c,d,h,s) or -1
  int32_t suit2 = -1;
  bool cards_visible = false;
  bool is_hero = false;
  bool is_button = false;
  bool is_actor = false;
  bool folded = false;
  bool all_in = false;
};

struct TrainerActionButton {
  int32_t index = 0;
  std::string label;       // e.g. "Raise 7.5bb · 3x"
  std::string shortcut;    // "1".."9" / "F" / "C" / "K"
  std::string color_key;   // "fold" | "check" | "call" | "bet-le25" | ... | "allin"
};

struct TrainerProbEntry {
  std::string label;
  double prob = 0.0;       // 0..1
  double ev_bb = 0.0;
  bool has_ev = false;
  bool chosen = false;
  std::string color_key;
};

struct TrainerFeedbackView {
  bool visible = false;
  std::string header;      // e.g. "Hero chose Raise 7.5bb (EV loss: 0.12 bb)"
  std::string ev_loss_text;
  bool has_ev_loss = false;
  bool values_estimated = false;
  std::string source_label;
  std::string browser_solution_path;
  std::string browser_node_path;
  std::vector<TrainerProbEntry> probs;
};

struct TrainerBoardCard {
  std::string text;        // e.g. "Q♠" or "Qs"
  std::string rank;
  int32_t suit = -1;       // 0..3 (c,d,h,s)
  bool present = false;
};

struct TrainerTableView {
  bool active = false;
  bool hand_over = false;
  bool hero_to_act = false;
  uint64_t hand_index = 0;
  std::string session_name;
  std::string mode_label;
  std::string feedback_label;
  std::string source_label;
  std::string pot_text;
  std::string status_line;
  std::string hand_result_line;
  std::vector<TrainerSeatView> seats;
  std::vector<TrainerBoardCard> board;  // 5 slots
  std::vector<TrainerActionButton> actions;
  TrainerFeedbackView feedback;
};

struct TrainerGraphView {
  double view_width = 360.0;
  double view_height = 140.0;
  std::string actual_path;
  std::string allin_path;
  std::string aivat_path;
  double zero_y = 70.0;
  std::string min_label = "0.0 bb";
  std::string max_label = "0.0 bb";
  bool has_data = false;
};

struct TrainerBreakdownItem {
  std::string key;
  uint64_t hands = 0;
  std::string actual_text;
  std::string allin_text;
  std::string aivat_text;
  std::string ev_loss_text;
};

struct TrainerHandListItem {
  uint64_t hand_index = 0;
  std::string hero_cards;
  std::string board_text;
  std::string pot_type;
  std::string actual_text;
  std::string aivat_text;
  std::string ev_loss_text;
  bool has_mistake = false;  // ev_loss > 0.05 bb
};

struct TrainerSessionView {
  uint64_t hands = 0;
  std::string actual_summary;
  std::string allin_summary;
  std::string aivat_summary;
  std::string variance_text;
  std::string ev_loss_summary;
  bool aivat_estimated = false;
  TrainerGraphView graph;
  std::vector<TrainerBreakdownItem> by_seat;
  std::vector<TrainerBreakdownItem> by_pot_type;
  std::vector<TrainerBreakdownItem> by_street;
  std::vector<TrainerBreakdownItem> by_source;
  std::vector<TrainerHandListItem> hand_list;  // newest first
};

struct TrainerReplayerStep {
  int32_t step_index = 0;
  std::string summary;      // e.g. "Flop: BB checks (exact)"
  std::string source_label;
  std::string node_path;
  bool is_hero = false;
  std::string ev_loss_text;
  bool has_ev_loss = false;
};

struct TrainerReplayerView {
  bool active = false;
  uint64_t hand_index = 0;
  int32_t current_step = 0;
  int32_t total_steps = 0;
  std::string header;
  std::string pot_text;
  std::string board_text;
  std::string settlement_text;
  std::string browser_solution_path;
  std::string browser_node_path;
  std::vector<TrainerSeatView> seats;
  std::vector<TrainerBoardCard> board;
  std::vector<TrainerReplayerStep> steps;
  TrainerFeedbackView decision_detail;
};

struct TrainerBrowserTarget {
  std::string solution_path;
  std::string node_path;
  bool valid() const { return !solution_path.empty() && !node_path.empty(); }
};

class TrainerModel {
 public:
  TrainerModel();
  ~TrainerModel();
  TrainerModel(const TrainerModel&) = delete;
  TrainerModel& operator=(const TrainerModel&) = delete;

  // Opens or switches the persistent trainer.sqlite database (optional; in-memory works without it).
  api::Status open_store(const std::string& db_path);

  // Starts a new live session from file paths (uses TR2 lean reader + prefetcher).
  api::Status start_session(const TrainerSessionConfig& cfg);
  // Starts a session over already-open Solutions (used by GUI gate & unit tests).
  api::Status start_session_with_solutions(const TrainerSessionConfig& cfg, api::Solution* primary,
                                           const api::SolutionPtrVec& postflop = {});

  // Play controls.
  api::Status next_hand();
  api::Status hero_act(int32_t action_index);
  // Resolves keyboard shortcuts ('1'..'9', 'f'/'F', 'c'/'C', 'k'/'K') into an action index (-1 if none).
  int32_t action_for_key(const std::string& key) const;
  // Advances one bot/chance step (for timed bot pacing); returns true if state changed.
  bool tick_bot();
  // Advances all bot steps immediately until hero_to_act or hand_over.
  api::Status finish_bots();

  // Replayer controls (over current session's hands or a loaded past session).
  api::Status open_replayer(uint64_t hand_index);
  void close_replayer();
  void replayer_first();
  void replayer_prev();
  void replayer_next();
  void replayer_last();
  void replayer_jump(int32_t step_index);
  TrainerBrowserTarget replayer_browser_target() const;
  TrainerBrowserTarget feedback_browser_target() const;

  // Saved sessions & exports.
  api::TrainerSessionMetaVec saved_sessions(api::Status& out) const;
  api::Status load_saved_session(const std::string& session_id);
  api::Status delete_saved_session(const std::string& session_id);
  api::Status export_jsonl(const std::string& out_file) const;
  api::Status export_hh(const std::string& out_file) const;

  // Read-only view snapshots for UI binding.
  const TrainerSessionConfig& config() const { return cfg_; }
  const std::string& session_id() const { return session_id_; }
  TrainerTableView table_view() const;
  TrainerSessionView session_view() const;
  TrainerReplayerView replayer_view() const;

  // Pure helper: builds 3-line cumulative SVG paths (actual, allin, aivat) from a hand sequence.
  static TrainerGraphView build_graph(const api::PracticeHandRecordVec& hands,
                                      double view_width = 360.0, double view_height = 140.0);

 private:
  void finish_active_hand();
  void sync_after_state(const api::PracticeState& st);
  const api::PracticeHandRecord* find_hand(uint64_t hand_index) const;

  api::TrainerStore* store_ = nullptr;
  api::PracticeTable* table_ = nullptr;
  TrainerSessionConfig cfg_;
  std::string session_id_;
  api::PracticeState state_;
  api::PracticeDecision last_hero_decision_;
  bool has_last_hero_decision_ = false;
  api::PracticeHandRecordVec hands_;
  api::PracticeSessionStats stats_;

  bool replayer_open_ = false;
  uint64_t replayer_hand_index_ = 0;
  int32_t replayer_step_ = 0;
};

}  // namespace gs::app
