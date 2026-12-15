// TR1 (docs/design/trainer.md §2, §4, §5, §7.1): practice table state machine over strategy sources.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "gpusolver/api/practice.hpp"
#include "practice/dealer.hpp"
#include "practice/scoring.hpp"
#include "practice/source.hpp"

namespace gs::practice {

class Table {
 public:
  Table() = default;

  api::Status init(std::shared_ptr<Source> primary,
                   std::vector<std::shared_ptr<Source>> postflop_sources,
                   const api::PracticeOptions& opts);

  api::PracticeState deal();
  api::PracticeState deal_seed(uint64_t hand_seed);
  api::PracticeState state() const;
  api::PracticeState act(int32_t action_index);
  api::PracticeState bot_step();
  api::PracticeState step_to_hero();
  api::PracticeDecision last_decision() const;
  api::HandRow hero_row(bool want_values) const;
  api::PracticeHandRecord record() const;
  api::PracticeSessionStats stats() const;
  api::Status reset_stats();

 private:
  void start_hand(uint64_t hand_seed, bool advance_index);
  void advance_one_step();
  void apply_decision(int32_t action_index, bool is_hero, const SourceRow* prefetched_row = nullptr);
  void handle_chance_node();
  void handle_flop_root_transition();
  void settle_hand(const std::string& kind);
  void rebuild_state_view();
  uint16_t map_combo_to_source(uint16_t table_combo) const;
  Card map_card_to_source(Card table_card) const;
  int table_to_source_seat(int table_seat) const;
  int source_to_table_seat(int source_seat) const;

  api::PracticeOptions opts_;
  std::shared_ptr<Source> primary_;
  std::vector<std::shared_ptr<Source>> postflop_list_;
  std::unordered_map<std::string, std::shared_ptr<Source>> postflop_by_key_;
  std::vector<std::pair<int, std::string>> candidate_postflop_trees_;  // (seats, tree_json) for projection matching

  // Dealer per flop-set (postflop drill) or single start node.
  Dealer dealer_;
  std::vector<Dealer> flop_dealers_;  // when postflop drill spans multiple flop solutions
  bool has_hole_baseline_ = false;
  std::vector<std::vector<double>> root_ev_cache_;       // [seat][1326]
  std::vector<double> expected_root_ev_cache_;           // [seat]

  // Active hand state
  bool has_active_hand_ = false;
  uint64_t next_hand_index_ = 0;
  uint64_t current_hand_index_ = 0;
  uint64_t current_hand_seed_ = 0;
  uint64_t bot_step_counter_ = 0;
  int current_hero_seat_ = 0;
  DealResult current_deal_;

  std::shared_ptr<Source> active_source_;
  bool in_projected_postflop_ = false;
  std::array<int, 10> source_to_table_{};
  std::array<int, 10> table_to_source_{};
  std::array<uint8_t, 4> suit_map_{0, 1, 2, 3};  // table suit -> source suit
  std::array<int64_t, 10> pre_root_committed_{};
  std::array<int64_t, 10> pre_root_dead_{};

  std::string active_path_;
  std::string combined_path_;
  SourceNode current_node_;
  int visible_board_cards_ = 0;
  bool hand_over_ = false;
  bool went_allin_before_river_ = false;
  int allin_board_cards_ = 0;
  std::string pot_type_ = "unopened";

  api::PracticeState cached_state_;
  api::PracticeDecision last_decision_;
  std::vector<api::PracticeDecision> decisions_;
  api::PracticeHandRecord last_record_;
  HandScoringInput scoring_in_;
  SessionAccumulator accumulator_;
};

}  // namespace gs::practice
