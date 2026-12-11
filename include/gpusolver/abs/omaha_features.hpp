// Omaha card-abstraction features (gs_abs; PLO package PL9, docs/design/pl9.md §3, plo_scope.md §5.2).
//
// One exact integer river kernel serves every street:
//   * RiverKernel::run(board5): every live K-card hand of a river board (ascending colex order, the order of
//     HandSpace::for_each_live and MergedBoard::rank_live), its Omaha rank group, and by a sweep over the rank
//     groups with subset counters (inclusion-exclusion over the hero's cards, plo_scope.md §3.3) its wins and
//     ties against a uniform opponent with card removal (hs2 = 2 wins + ties), its nut rank, and in full mode its
//     equity against and blocked share of the top 50 / 20 / 5 / 1 % of the river range.
//   * BoardFeaturizer: the per-street feature vectors of every merged class of one board class (pl9.md §3.2-§3.4):
//     river (dim 8, L2) from one full kernel run; turn and flop (dim 48, EMD) from the kernel's equity bins and
//     nut classes over the board's runouts, aggregated as the mixture over the class's raw hands on the canonical
//     board. Class weight = raw hands x board orbit size; the cell (nut class x blocker class, pl9.md §4.1).
//
// Everything is an integer; results do not depend on the thread or the machine. A RiverKernel / BoardFeaturizer
// is per-thread scratch (not thread-safe); the functions are re-entrant otherwise. K = 4 or 5 (PLO6 is refused:
// its per-board arrays are 60x PLO4's; plo_scope.md §5.1 gives PLO6 run-time features).
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/abs/kmeans.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_space.hpp"

namespace gs::cardabs::omaha {

inline constexpr int kRiverDim = 8;
inline constexpr int kRunoutDim = 48;
inline constexpr int kEqBins = 40;
inline constexpr int kNutClasses = 8;
inline constexpr int kCells = 8;
inline constexpr int kTops = 4;
inline constexpr std::array<uint32_t, kTops> kTopPercent = {50, 20, 5, 1};
inline constexpr uint32_t kFixedOne = 65535;

// Hole cards supported by the features: 4 (PLO4) and 5 (PLO5).
constexpr bool supported_hole_cards(int k) { return k == 4 || k == 5; }

// Opponent hands disjoint from a live hero on a river: C(52 - 5 - K, K).
uint32_t river_opponents(int k);

// River nut class of a nut rank (0 = the nuts): 0, 1, 2, 3-4, 5-8, 9-16, 17-32, >= 33 -> 0..7.
constexpr int nut_class(uint32_t nut) {
  return nut == 0 ? 0 : nut == 1 ? 1 : nut == 2 ? 2 : nut <= 4 ? 3 : nut <= 8 ? 4 : nut <= 16 ? 5 : nut <= 32 ? 6 : 7;
}
// River equity bin of hs2 against `opp` opponents: min(39, floor(40 hs2 / (2 opp))).
constexpr int eq_bin(uint32_t hs2, uint32_t opp) {
  const uint64_t b = uint64_t(hs2) * kEqBins / (2 * uint64_t(opp));
  return b >= uint64_t(kEqBins) ? kEqBins - 1 : int(b);
}
// u16 fixed point of num / den (den > 0, num <= den), rounded half up.
constexpr uint16_t fixed_ratio(uint64_t num, uint64_t den) {
  return uint16_t((u128(num) * kFixedOne + den / 2) / den);
}

class RiverKernel {
 public:
  explicit RiverKernel(int hole_cards);  // 4 or 5; std::invalid_argument otherwise

  // full = false: hs2, lt / le and nut only (the runout passes); true: also the top-x quantities.
  void run(std::span<const Card> board5, bool full);

  int hole_cards() const { return k_; }
  uint32_t opponents() const { return opp_; }
  size_t size() const { return hands_.size(); }
  uint32_t groups() const { return num_groups_; }
  const HoleCards& hand(size_t i) const { return hands_[i]; }
  HandIndex colex(size_t i) const { return colex_[i]; }
  HandRank rank(size_t i) const { return rank_[i]; }
  uint32_t lt(size_t i) const { return lt_[i]; }
  uint32_t le(size_t i) const { return le_[i]; }
  uint32_t hs2(size_t i) const { return lt_[i] + le_[i]; }
  uint32_t nut(size_t i) const { return num_groups_ - 1 - group_[i]; }
  // Full mode only. x indexes kTopPercent.
  uint32_t top_size(int x) const { return top_size_[size_t(x)]; }       // |T_x|
  uint32_t top_group(int x) const { return top_group_[size_t(x)]; }     // t_x
  uint32_t top(size_t i, int x) const { return top_[i * kTops + size_t(x)]; }  // T_x hands disjoint from hand i
  uint32_t num(size_t i, int x) const { return num_[i * kTops + size_t(x)]; }  // 2 wins + ties vs T_x
  uint32_t blk(size_t i, int x) const { return top_size_[size_t(x)] - top_[i * kTops + size_t(x)]; }

 private:
  int64_t query(const uint32_t* ids, const uint32_t* w, uint64_t processed, int self) const;

  int k_;
  int m_;  // 2^K - 2 subset ids per hand
  uint32_t opp_;
  std::vector<HoleCards> hands_;
  std::vector<HandIndex> colex_;
  std::vector<HandRank> rank_;
  std::vector<HandRank> all_rank_;  // PLO4: rank_all over the whole HandSpace
  std::vector<uint32_t> ids_;       // size() x m_, in sweep (rank) order
  std::vector<uint32_t> group_, order_, group_start_;
  uint32_t num_groups_ = 0;
  std::vector<uint32_t> lt_, le_;
  std::vector<uint32_t> w_;                       // counters, one per proper subset of 1..K-1 cards
  std::vector<uint32_t> snap_;                    // kTops x counters
  std::array<uint64_t, kTops> snap_processed_{};  // processed count at each snapshot
  std::array<uint32_t, kTops> top_size_{}, top_group_{};
  std::vector<uint32_t> top_, num_;
  std::vector<uint32_t> rank_count_;  // 65,536 counting-sort buckets (touched entries reset after use)
};

// Merged-class points of one board class (pl9.md §3.4): one row per local id of the board.
struct BoardPoints {
  uint32_t classes = 0;
  uint32_t dim = 0;
  std::vector<uint16_t> points;  // classes x dim
  std::vector<uint32_t> weight;  // raw hands on the canonical board x board orbit size
  std::vector<uint8_t> cell;     // 0..7
  std::vector<uint16_t> eq;      // u16 equity (river: vs uniform; turn / flop: mean over runouts)
  uint32_t unsampled = 0;        // flop / turn classes without a runout sample (board-pooled histogram)
};

struct FeatureConfig {
  int hole_cards = 4;
  // Flop runouts: 0 = all C(49, 2) = 1,176 turn-river pairs; R > 0: a seeded sample of R of them per flop.
  uint32_t flop_runouts = 0;
  uint64_t seed = 20261211;  // runout sampling only
};

// Per-thread scratch for one board at a time.
class BoardFeaturizer {
 public:
  explicit BoardFeaturizer(const FeatureConfig& cfg);
  // Street from the board size: the canonical board of `board_class` of board_indexer(n). Fills `out`.
  void run(Street street, uint64_t board_class, BoardPoints& out);
  // The runout boards used for a flop or turn board (2-card or 1-card additions, in a fixed order).
  std::vector<std::array<Card, 2>> runouts(std::span<const Card> board, uint64_t board_class) const;
  // Per live hand of the last run (ascending colex order): the runout histogram (48 counts: 40 equity bins,
  // 8 nut classes), its hs2 sum and sample count. Turn / flop runs only (tests).
  std::span<const uint16_t> hand_hist(size_t live_pos) const {
    return {hist_.data() + live_pos * kRunoutDim, size_t(kRunoutDim)};
  }
  uint64_t hand_hs2_sum(size_t live_pos) const { return hs2_sum_[live_pos]; }
  uint32_t hand_samples(size_t live_pos) const { return samples_[live_pos]; }
  const RiverKernel& kernel() const { return kernel_; }

 private:
  void run_river(std::span<const Card> board, uint32_t mult, BoardPoints& out);
  void run_runouts(std::span<const Card> board, uint64_t board_class, uint32_t mult, BoardPoints& out);

  FeatureConfig cfg_;
  RiverKernel kernel_;
  std::vector<uint32_t> local_;
  std::vector<uint32_t> pos_of_colex_;
  std::vector<HoleCards> live_;
  std::vector<uint16_t> hist_;
  std::vector<uint64_t> hs2_sum_;
  std::vector<uint32_t> samples_;
};

// The nut-flush-card flag of pl9.md §4.1 (turn / flop blocker class): `hole` holds the highest rank of a suit
// absent from the board's cards of that suit, for some suit with at least 2 board cards.
bool holds_nut_flush_card(const HoleCards& hole, std::span<const Card> board);

}  // namespace gs::cardabs::omaha
