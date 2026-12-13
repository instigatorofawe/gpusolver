// Exact 3-way NLHE postflop terminal evaluation (Phase 1 of exact 3-way engine; PLAN §10).
//
// Evaluates 3-player folds, 2-way showdowns (with 1 folded blocker), and 3-way showdowns (with side pots,
// 2-way / 3-way ties, odd chips, and rake) in O(52 * n + 52^3) time using 52 x 52 card-pair inclusion-exclusion
// matrices, plus an independent O(n^3) brute-force oracle built directly on gs::settle_pots for validation.
//
// Units: chips relative to the postflop root (`won - commit - rake_paid`, so the 3 seats' utilities sum to
// `starting_pot - rake`, matching MC14 FlopGame::utility). Payoffs stored in Mw3PotDecomp are already divided
// by `num_combinations` (the sum of w_0(i) * w_1(j) * w_2(k) over pairwise-disjoint triples on the root board),
// unless the caller passes scale = 1.0 (unscaled).
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/showdown.hpp"
#include "spot/multiway_tree.hpp"

namespace gs::mw3 {

inline constexpr int kPlayers = 3;
inline constexpr size_t kCardStride = 56;  // 52 cards padded to multiple of 8 for aligned 128-bit SIMD rows

struct Mw3ActiveHand {
  Card c1 = 0;
  Card c2 = 0;
  HandRank rank = 0;
  float w = 0.0f;
};

struct Mw3SortedHand {
  uint16_t idx = 0;
  HandRank rank = 0;
  Card c1 = 0;
  Card c2 = 0;
  uint16_t pad = 0;
};

// Exact additive pot decomposition of a single terminal node for traverser `trav` (0..2), where the other
// two seats in ascending seat order are `opp[0]`, `opp[1]`.
//
// Because gs::settle_pots is additive over contested pots (each pot independently distributes odd chips and
// proportional rake), ANY 3-way terminal utility for `trav` is exactly:
//   const_pay * [i, j, k disjoint]
//   + two_way_win * [r_t > r_other] + two_way_tie * [r_t == r_other]      (if has_two_way)
//   + main_win * [r_t > max(r_a, r_b)]
//   + main_tie_a * [r_t == r_a > r_b]
//   + main_tie_b * [r_t == r_b > r_a]
//   + main_tie_all * [r_t == r_a == r_b]                                  (if has_three_way)
// where a = opp[0], b = opp[1], and all payoffs are divided by `scale` (= num_combinations).
struct Mw3PotDecomp {
  int trav = 0;
  std::array<int, 2> opp{1, 2};  // the other two seats, ascending: opp[0] < opp[1]
  double const_pay = 0.0;        // (-commit + returned + uncontested_won - uncontested_rake) / scale

  // Optional 2-way contested pot (either a 2-live-player showdown or a 2-way side pot in a 3-way showdown).
  bool has_two_way = false;
  int two_way_opp_slot = 0;  // 0 -> opp[0], 1 -> opp[1]
  double two_way_win = 0.0;  // extra net chips when trav beats opp[two_way_opp_slot]
  double two_way_tie = 0.0;  // extra net chips when trav ties opp[two_way_opp_slot]

  // Optional 3-way contested main pot (all 3 seats live and eligible).
  bool has_three_way = false;
  double main_win = 0.0;      // r_t > max(r_a, r_b)
  double main_tie_a = 0.0;    // r_t == r_a > r_b
  double main_tie_b = 0.0;    // r_t == r_b > r_a
  double main_tie_all = 0.0;  // r_t == r_a == r_b

  bool is_fold_only() const { return !has_two_way && !has_three_way; }

  // Builds the exact decomposition for terminal `node` and seat `trav` from `gs::settle_pots`, divided by `scale`.
  static Mw3PotDecomp from_terminal(const spot::MultiwayTree& tree, uint32_t node, int trav, const RakeRule& rake,
                                    double scale, Chips odd_chip_unit = 1);
};

// Precomputed river hand ranks and rank-sorted indices for one unique 5-card river board, for all 3 players.
// Blocked hands (overlapping the 5-card board) are omitted from `sorted[p]` and have rank 0.
struct Mw3BoardRanks {
  CardMask board_mask = 0;
  std::array<std::vector<HandRank>, kPlayers> rank;  // [p][hand_idx]: 0 if blocked, else > 0
  // [p]: valid (unblocked) hand indices sorted ascending by rank[p][idx] (ties broken by index).
  std::array<std::vector<uint16_t>, kPlayers> sorted;
  // [p]: compact rank-sorted entries with (idx, rank, c1, c2) to avoid indirect lookups on the hot path.
  std::array<std::vector<Mw3SortedHand>, kPlayers> sorted_hands;
};

// Precomputes Mw3BoardRanks for every 5-card board in `boards` using OMPEval.
std::vector<Mw3BoardRanks> build_board_ranks(const std::array<std::vector<Hole>, kPlayers>& hands,
                                             std::span<const std::array<Card, 5>> boards);

// Reusable L1-resident scratch workspace (zero per-call allocation on the hot path).
struct Mw3TerminalWorkspace {
  alignas(64) std::array<double, 52 * kCardStride> ma{};
  alignas(64) std::array<double, 52 * kCardStride> mb{};
  alignas(64) std::array<double, 52 * kCardStride> pmat{};
  alignas(64) std::array<double, kCardStride> ca{};
  alignas(64) std::array<double, kCardStride> cb{};
  alignas(64) std::array<double, kCardStride> row_sum{};
  alignas(64) std::array<uint64_t, kNumCards> mask_a{};
  alignas(64) std::array<uint64_t, kNumCards> mask_b{};
  uint64_t dirty_ma = 0;
  uint64_t dirty_mb = 0;
  uint64_t dirty_pmat = 0;
  std::vector<double> accum;  // sized to max num_hands(p)
  std::array<Mw3ActiveHand, kNumCombos> nz_a{};
  std::array<Mw3ActiveHand, kNumCombos> nz_b{};

  // Reusable scratch for large tie groups (kept after hot fields so untouched pages stay out of L1D).
  alignas(64) std::array<double, 52 * kCardStride> tie_ma{};
  alignas(64) std::array<double, 52 * kCardStride> tie_mb{};
  alignas(64) std::array<double, 52 * kCardStride> tie_pmat{};
  alignas(64) std::array<double, kCardStride> tie_ca{};
  alignas(64) std::array<double, kCardStride> tie_cb{};
  alignas(64) std::array<double, kCardStride> tie_row_sum{};
  alignas(64) std::array<uint64_t, kNumCards> tie_mask_a{};
  alignas(64) std::array<uint64_t, kNumCards> tie_mask_b{};
  uint64_t tie_dirty_ma = 0;
  uint64_t tie_dirty_mb = 0;
  uint64_t tie_dirty_pmat = 0;
};

// Exact total compatible 3-hand weight sum_{i,j,k pairwise disjoint} w0[i]*w1[j]*w2[k] on `board_mask` (f64).
double compute_num_combinations(const std::array<std::vector<Hole>, kPlayers>& hands,
                                const std::array<std::vector<float>, kPlayers>& weights, CardMask board_mask);

// Exact per-hand compatible weight for each seat p: compat[p][i] = sum_{j,k disjoint from i and board} w_a[j]*w_b[k].
std::array<std::vector<double>, kPlayers> compute_compat_weights(
    const std::array<std::vector<Hole>, kPlayers>& hands,
    const std::array<std::vector<float>, kPlayers>& weights, CardMask board_mask);

// Exact f64 compatible joint opponent weight for traverser `trav` on `board_mask`, clamped >= 0.0.
// `reach_a` and `reach_b` are opp[0] and opp[1]'s reach vectors (ascending seat order).
// Hands overlapping `board_mask` get output 0.0.
void eval_mw3_matchups_f64(const std::array<std::vector<Hole>, kPlayers>& hands, CardMask board_mask, int trav,
                           const float* reach_a, const float* reach_b, double* out, Mw3TerminalWorkspace& ws);

// Evaluates a fold (constant-payoff) terminal on ANY street (flop, turn, or river) in O(n + 52^3).
// `hands` are the 3 players' hand lists; `reach_a` and `reach_b` are opp[0] and opp[1]'s reach vectors.
// Hands overlapping `board_mask` are treated as reach 0 and get output 0.
void eval_mw3_fold(const std::array<std::vector<Hole>, kPlayers>& hands, CardMask board_mask,
                   const Mw3PotDecomp& decomp, const float* reach_a, const float* reach_b, float* out,
                   Mw3TerminalWorkspace& ws);

// Evaluates any river terminal (fold, 2-way showdown with folded 3rd blocker, or 3-way showdown with
// side pots, 2-way/3-way ties, odd chips, and rake) in O(52 * n + 52^3).
// Blocked traverser hands get output 0.
void eval_mw3_terminal(const std::array<std::vector<Hole>, kPlayers>& hands, const Mw3BoardRanks& br,
                       const Mw3PotDecomp& decomp, const float* reach_a, const float* reach_b, float* out,
                       Mw3TerminalWorkspace& ws);

// Independent O(n^3) brute-force oracle calling gs::settle_pots directly on every pairwise-disjoint triple.
// For unit tests and cross-checking only (small ranges). `br` may be null for non-river fold terminals.
void eval_mw3_bruteforce(const spot::MultiwayTree& tree, uint32_t node, int trav, const RakeRule& rake,
                         double scale, const std::array<std::vector<Hole>, kPlayers>& hands, CardMask board_mask,
                         const Mw3BoardRanks* br, const float* reach_a, const float* reach_b, float* out,
                         Chips odd_chip_unit = 1);

}  // namespace gs::mw3
