// Internal: pieces shared by the solver backends (RefSolver, CpuSolver, later the hybrid). Not installed.
//
// Everything here follows postflop-solver's semantics as documented in docs/design/m3.md §2.
#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/tree_layout.hpp"

namespace gs::detail {

// Per-solve hand data that does not depend on the board instance or the strategy.
struct SpotData {
  std::array<std::vector<Hole>, 2> hands;
  std::array<std::vector<float>, 2> weights;
  std::array<std::vector<CardMask>, 2> hand_mask;
  std::array<std::vector<double>, 2> compat_weight;  // [p][i]: sum of compatible opponent initial weights
  std::array<std::vector<int16_t>, 2> same_hand;     // [trav][i]: opponent index of the same combo or -1
  double num_combinations = 0;                       // N (pfs num_combinations)
  std::array<std::vector<float>, 2> payoff;          // [trav][node]: terminal payoff / N (0 elsewhere)
  std::array<std::vector<double>, 2> payoff_d;

  // Validates the hand lists (sizes, weights finite and > 0, at least one compatible pair); throws
  // std::invalid_argument with `who` as the message prefix.
  SpotData(const ActionTree& tree, std::array<PrivateHands, 2> h, const char* who);
  int num_hands(int p) const { return int(hands[p].size()); }
};

CardMask board_mask(const TreeLayout& layout, Street s, int b);

// dst[a * dst_stride + i] = row-normalized src over actions (pfs regret_matching / normalized_strategy):
// x = clamp ? max(src, 0) : src; dst = x / sum_a x (summed in action order), or 1 / k where the sum is +0.
// Row-wise so every loop vectorizes over hands; the arithmetic per element is the same as pfs's.
inline void normalize_rows(const float* __restrict src, size_t src_stride, int k, int n, bool clamp,
                           float* __restrict dst, size_t dst_stride) {
  alignas(64) float denom[kNumCombos];
  const float uniform = 1.0f / float(k);
  for (int a = 0; a < k; ++a) {
    const float* __restrict s = src + a * src_stride;
    float* __restrict d = dst + a * dst_stride;
    for (int i = 0; i < n; ++i) {
      const float x = clamp ? (s[i] > 0.f ? s[i] : 0.f) : s[i];
      d[i] = x;
      denom[i] = a == 0 ? x : denom[i] + x;
    }
  }
  for (int a = 0; a < k; ++a) {
    float* __restrict d = dst + a * dst_stride;
    for (int i = 0; i < n; ++i) d[i] = std::bit_cast<uint32_t>(denom[i]) == 0 ? uniform : d[i] / denom[i];
  }
}

// Fold on any board, postflop-solver's evaluator rounding: out[i] = payoff * (sum of opponent reach over
// hands compatible with hand i and the board), by inclusion-exclusion total + reach[same combo] - C[c1] -
// C[c2] (f64 sums in hand order, zero reach skipped, same association order as pfs). `out` may alias
// `reach`; `stage` (>= num_hands(trav) floats) holds the same-combo reach meanwhile.
void fold_f64(const SpotData& sd, int trav, CardMask board, const float* reach, double payoff, float* out,
              float* stage);

// Strategy access on the TreeLayout arena (kRegret / kCumStrategy rows), identical for every backend.
void arena_average_strategy(const TreeLayout& L, const Arena& arena, int num_hands, NodeRef at, float* out);
void arena_current_strategy(const TreeLayout& L, const Arena& arena, int num_hands, NodeRef at, float* out);
void arena_set_average_strategy(const TreeLayout& L, Arena& arena, const SpotData& sd, NodeRef at,
                                const float* strategy);

// pfs equity(p) at the root for both players (allocates; computed once per solver).
std::array<std::vector<float>, 2> root_equities(const SpotData& sd, const std::vector<Card>& root_board);

// RootValues from the root cfv of each player under the average profile (pfs expected_values) and the
// equities.
RootValues make_root_values(const SpotData& sd, const std::array<std::vector<float>, 2>& root_cfv,
                            const std::array<std::vector<float>, 2>& equity, double starting_pot);

}  // namespace gs::detail
