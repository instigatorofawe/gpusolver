// Joint reach mass of a node (E9, gui_contracts.md §4.3): the sum over card-disjoint combo pairs (h0, h1) of
// reach0(h0) x reach1(h1), from the two seats' 1326-combo reach vectors (C1 combo order, display suits; 0 for
// combos that are not present). It is the probability of reaching the node with the deal probabilities left
// out, up to a constant: runout weights, target frequencies and line frequencies are ratios of it.
//
// Inclusion-exclusion: M = T0 x T1 - sum_k P0[k] x P1[k] + sum_h r0(h) x r1(h), with T_s the seat's total
// reach and P_s[k] the reach of the seat's combos holding card k (a pair sharing two cards, the same combo,
// is subtracted twice by the middle term and added back once by the last). The summation order is fixed
// (tools/dump_fixtures/compose_v02.cpp uses the same), so equal inputs give bitwise equal masses.
#pragma once

#include <array>
#include <cstddef>

#include "gpusolver/api/types.hpp"
#include "gpusolver/combos.hpp"

namespace gs::nav {

inline double joint_reach_mass(const float* r0, const float* r1) {
  const float* r[2] = {r0, r1};
  double tot[2] = {0, 0}, same = 0;
  std::array<double, kNumCards> per[2] = {};
  for (int s = 0; s < 2; ++s)
    for (int c = 0; c < api::kNumCombos; ++c) {
      const double x = double(r[s][c]);
      const Hole h = combo_hole(c);
      tot[s] += x;
      per[s][size_t(h.c1)] += x;
      per[s][size_t(h.c2)] += x;
    }
  for (int c = 0; c < api::kNumCombos; ++c) same += double(r0[c]) * double(r1[c]);
  double shared = 0;
  for (int k = 0; k < kNumCards; ++k) shared += per[0][size_t(k)] * per[1][size_t(k)];
  const double m = tot[0] * tot[1] - shared + same;
  return m > 0 ? m : 0;
}

// The number of cards a deal from a board of `board_cards` cards chooses from, given both hands (each has
// probability 1 / that: uniform over the cards not on the board and not in either hand).
inline double deal_outcomes(size_t board_cards) { return double(kNumCards - int(board_cards) - 4); }

}  // namespace gs::nav
