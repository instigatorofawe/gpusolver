// UA1 (docs/design/unified_app.md §3.2): heads-up showdown equity and matchups at a postflop node of the
// blueprint, for the two live seats (the heads-up engine computes its own from its terminal index, node_values.cpp).
#pragma once

#include <span>

#include "gpusolver/cards.hpp"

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

}  // namespace gs::mccfr_engine
