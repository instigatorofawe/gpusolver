// TR3 (docs/design/trainer.md §6, §7.3): all-in adjustment, unbiased AIVAT, EV loss, and session aggregation.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "gpusolver/api/practice.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/showdown.hpp"
#include "practice/source.hpp"

namespace gs::practice {

struct ChanceEvent {
  int street_before = 0;  // 0=preflop->flop, 1=flop->turn, 2=turn->river
  std::string path_before;
  std::vector<Card> board_before;
  std::vector<Card> dealt;
  uint32_t folded_mask = 0;
  std::array<int64_t, 10> committed{};
  std::array<int64_t, 10> dead{};
  std::shared_ptr<const Source> source;
  std::array<int, 10> source_to_table_seat{};
  int source_seats = 0;
  std::array<int64_t, 10> pre_root_committed{};
  bool is_projected_postflop = false;
  std::array<uint8_t, 4> suit_map{0, 1, 2, 3};  // table suit -> source suit
};

struct BotDecisionEvent {
  int street = 0;
  int table_seat = 0;
  int source_seat = 0;
  std::string path;
  std::vector<Card> board;
  uint32_t folded_mask = 0;
  int chosen_index = 0;
  std::vector<float> probs;
  std::vector<std::string> child_paths;
  std::shared_ptr<const Source> source;
  std::array<int, 10> source_to_table_seat{};
  int source_seats = 0;
  std::array<int64_t, 10> pre_root_committed{};
  std::array<int64_t, 10> dead{};
  bool is_projected_postflop = false;
  std::array<uint8_t, 4> suit_map{0, 1, 2, 3};
};

struct HandScoringInput {
  int num_seats = 0;
  int hero_seat = 0;
  int64_t bb = 0;
  int64_t odd_chip_unit = 1;
  RakeRule rake;
  std::array<uint16_t, 10> hole_combos{};
  std::array<Card, 5> board5{};
  int realized_board_cards = 0;
  bool went_allin_before_river = false;
  int allin_board_cards = 0;
  uint32_t final_folded_mask = 0;
  std::array<int64_t, 10> final_committed{};
  std::array<int64_t, 10> final_dead{};
  bool saw_flop = false;
  int players_saw_flop = 0;
  double actual_hero_chips = 0.0;
  std::vector<ChanceEvent> chance_events;
  std::vector<BotDecisionEvent> bot_events;
  std::vector<api::PracticeDecision> hero_decisions;
  bool has_hole_baseline = false;
  double hero_hole_ev_chips = 0.0;
  double expected_hole_ev_chips = 0.0;
  bool aivat_estimated = false;
  int aivat_samples = 64;
  uint64_t scoring_seed = 1;
};

// Exact expected net chips for every seat over all C(52 - used, 5 - board.size()) runouts, blocking all
// `num_seats` hole cards (including folded seats) and settling with exact side pots, odd chips, and rake.
std::array<double, 10> compute_exact_expected_net(int num_seats, const std::array<uint16_t, 10>& hole_combos,
                                                  std::span<const Card> board, const PotInput& pi,
                                                  const RakeRule& rake);

// Exact expected hero net chips over all C(52 - used, 5 - board_cards) runouts with side pots, odd chips & rake.
double compute_allin_adjusted_chips(const HandScoringInput& in);

// Computes actual, all-in adjusted, unbiased AIVAT, and hero EV loss for one completed hand.
api::PracticeHandScore score_hand(const HandScoringInput& in, bool compute_aivat);

// Online Welford accumulator for O(1)-memory streaming session statistics and breakdowns.
class SessionAccumulator {
 public:
  void add(const api::PracticeHandRecord& rec);
  void reset();
  api::PracticeSessionStats summarize() const;

 private:
  struct OnlineStat {
    uint64_t n = 0;
    double mean = 0.0;
    double m2 = 0.0;
    double sum = 0.0;
    void push(double x);
    api::MetricSummary to_summary() const;
  };
  struct GroupBucket {
    uint64_t hands = 0;
    OnlineStat actual;
    OnlineStat allin;
    OnlineStat aivat;
    double total_ev_loss_bb = 0.0;
  };

  void add_to_group(std::unordered_map<std::string, GroupBucket>& map, const std::string& key,
                    const api::PracticeHandRecord& rec);
  static api::BreakdownRowVec finalize_groups(const std::unordered_map<std::string, GroupBucket>& map);

  uint64_t hands_ = 0;
  OnlineStat actual_;
  OnlineStat allin_;
  OnlineStat aivat_;
  double total_ev_loss_bb_ = 0.0;
  bool aivat_estimated_ = false;
  std::unordered_map<std::string, GroupBucket> by_seat_;
  std::unordered_map<std::string, GroupBucket> by_pot_type_;
  std::unordered_map<std::string, GroupBucket> by_street_;
  std::unordered_map<std::string, GroupBucket> by_source_;
};

api::PracticeSessionStats aggregate_records(std::span<const api::PracticeHandRecord> records);

}  // namespace gs::practice
