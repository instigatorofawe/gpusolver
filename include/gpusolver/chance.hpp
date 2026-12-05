// Chance outcomes (turn / river cards) as seen by the tree layout.
//
// The layout asks a ChanceProvider which cards to deal below each board. The provider returns the
// canonical cards (`dealt`, each gets its own board slot and arrays) and, optionally, isomorphic cards
// (`iso`) whose values are obtained from a canonical card by swapping hand indices. The default provider
// deals every card not on the board and returns no isomorphic children.
//
// IsoChild / ChanceOutcomes come from isomorphism.hpp (M1). Providers receive the root board size (the
// first `root_board_size` cards of `board` are the board the solve starts from), which suit isomorphism
// needs to stay correct below the first dealt card.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/isomorphism.hpp"

namespace gs {

using ChanceProvider = std::function<ChanceOutcomes(
    const std::vector<Card>& board, const std::array<std::vector<Hole>, 2>& hands,
    const std::array<std::vector<float>, 2>& weights, bool use_isomorphism, int root_board_size)>;

// Default provider: every card not on `board`, ascending card index; ignores hands, weights,
// `use_isomorphism` and `root_board_size`.
ChanceOutcomes all_card_outcomes(const std::vector<Card>& board,
                                 const std::array<std::vector<Hole>, 2>& hands,
                                 const std::array<std::vector<float>, 2>& weights, bool use_isomorphism,
                                 int root_board_size);

// Suit-isomorphism provider: next_card_outcomes (M1) without per-child swap lists; consumers use
// IsoChild::perm_id with hand_permutations(). With use_isomorphism = false it deals every card.
inline ChanceOutcomes isomorphic_outcomes(const std::vector<Card>& board,
                                          const std::array<std::vector<Hole>, 2>& hands,
                                          const std::array<std::vector<float>, 2>& weights,
                                          bool use_isomorphism, int root_board_size) {
  return next_card_outcomes(board, hands, weights, use_isomorphism, root_board_size, false);
}

}  // namespace gs
