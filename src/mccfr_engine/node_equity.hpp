// UA1 (docs/design/unified_app.md §3.2): heads-up showdown equity and matchups at a postflop node of the
// blueprint, for the two live seats (the heads-up engine computes its own from its terminal index, node_values.cpp).
#pragma once

#include <array>
#include <span>
#include <vector>

#include "gpusolver/cards.hpp"

namespace gs {
class ThreadPool;
}

namespace gs::mccfr_engine {

// matchups[c] = the opponent's reach over the combos disjoint from c and the board (nodeview.md §5); 0 for c on
// the board. `opp` is the opponent's reach per combo (its board combos are ignored).
void board_matchups(std::span<const Card> board, std::span<const float, kNumCombos> opp,
                    std::span<float, kNumCombos> matchups);

// equity[c] = the showdown share of combo c against `opp` (reach-weighted, card removal applied) on a 3-5 card
// board, every runout of the remaining cards equally likely, ties half (nodeview.md §5: the heads-up engine's
// definition). 0 where the matchups are 0. One sorted sweep per runout (1,176 on a flop, 48 on a turn, one on
// the river). Board cards must be distinct; anything else is std::invalid_argument.
void showdown_equity(std::span<const Card> board, std::span<const float, kNumCombos> opp,
                     std::span<float, kNumCombos> equity);

// UA4 (docs/design/ua4.md, gui_contracts.md §4.21): showdown equity in a pot of three, for the seats still in.
// `reach` holds the pot's three seats (any order); `live[k]` says whether seat k contests the showdown. A seat that
// folded in this pot keeps its reach: its hand is dead (off the deck, never shown), so it only removes cards. For
// each live seat s and combo c (with reach[s][c] > 0, off the board):
// * matchups[s][c] = the joint weight of the other two seats' hands: sum of reach[a][x] x reach[b][y] over hands x,
//   y disjoint from each other, from c and from the board (the three-way generalization of board_matchups);
// * equity[s][c] = the expected share of the pot at showdown: the other hands drawn jointly by that weight, every
//   runout of the remaining cards equally likely, the pot split equally among the tied best live hands.
// Rows of seats that are not live are left empty; entries without weight are 0. Exact: per runout one sorted sweep
// per live seat with per-card bins and inclusion-exclusion for the card removal between the two other hands (a flop
// sweeps 1,176 runouts; they are spread over `pool` when given, else run on the calling thread). At least two seats
// must be live; the board must be 3 to 5 distinct cards (std::invalid_argument otherwise). Without `with_equity`
// only the matchups are computed (no runouts: microseconds), and `equity` stays empty.
struct PotEquity3 {
  std::array<std::vector<float>, 3> equity, matchups;  // kNumCombos each, for live seats
};
PotEquity3 pot_equity3(std::span<const Card> board, const std::array<std::span<const float, kNumCombos>, 3>& reach,
                       const std::array<bool, 3>& live, ThreadPool* pool = nullptr, bool with_equity = true);

}  // namespace gs::mccfr_engine
