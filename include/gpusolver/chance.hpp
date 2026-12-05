// Chance outcomes (turn / river cards) as seen by the tree layout.
//
// The layout asks a ChanceProvider which cards to deal below each board. The provider returns the
// canonical cards (`dealt`, each gets its own board slot and arrays) and, optionally, isomorphic cards
// (`iso`) whose values are obtained from a canonical card by swapping hand indices. The default provider
// deals every card not on the board and returns no isomorphic children.
//
// MERGE NOTE: these two structs mirror the M1 contract (ranges / suit isomorphism). When M1 lands, delete
// them here and include M1's header instead; `next_card_outcomes` then has exactly the ChanceProvider
// signature and can be passed to TreeLayout directly.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

#include "gpusolver/cards.hpp"

namespace gs {

struct IsoChild {
  Card card = kNoCard;
  uint8_t rep = 0;  // index into ChanceOutcomes::dealt of the canonical card
  // Per player: hand-index swaps mapping rep's values to this card's values.
  std::array<std::vector<std::pair<uint16_t, uint16_t>>, 2> hand_swaps;
};

struct ChanceOutcomes {
  std::vector<Card> dealt;    // canonical cards, in the order their board slots are laid out
  std::vector<IsoChild> iso;  // non-canonical cards (empty without isomorphism)
};

using ChanceProvider = std::function<ChanceOutcomes(
    const std::vector<Card>& board, const std::array<std::vector<Hole>, 2>& hands,
    const std::array<std::vector<float>, 2>& weights, bool use_isomorphism)>;

// Default provider: every card not on `board`, ascending card index; ignores hands, weights and
// `use_isomorphism`.
ChanceOutcomes all_card_outcomes(const std::vector<Card>& board,
                                 const std::array<std::vector<Hole>, 2>& hands,
                                 const std::array<std::vector<float>, 2>& weights, bool use_isomorphism);

}  // namespace gs
