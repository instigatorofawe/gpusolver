// One player's private hands for the K-card engines (PLO package PL4, docs/design/pl4.md §2.1; plo.md §3.3-§3.4).
//
// A HandSet lists a player's hands in solver order, which is ascending colex id (hand_space.hpp): every per-hand
// array of a K-card engine (regret rows, strategies, counterfactual values, root values) is indexed by the
// position in `ids`, and a dense per-hand array over the whole HandSpace is a scatter through `ids`. Hands with
// weight 0 or touching the dead cards (the root board) are not listed, as private_hands() does for hold'em.
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/range.hpp"

namespace gs {

struct HandSet {
  int k = 0;                     // cards per hand, 2..6
  std::vector<HandIndex> ids;    // u32 colex ids, strictly ascending
  std::vector<HoleCards> cards;  // hand i's cards, ascending
  std::vector<CardMask> masks;   // hand i's card mask
  std::vector<float> weights;    // initial weights, finite and > 0
  int size() const { return int(ids.size()); }
};

// Every hand of `space` with dense[id] > 0 that does not touch `dead`. dense.size() must equal space.size()
// (PloRangeExpr::evaluate's output). Throws std::invalid_argument on a size mismatch or a non-finite weight.
HandSet hand_set_from_dense(const HandSpace& space, std::span<const float> dense, CardMask dead);

// Explicit hands (any order, each with k cards) and their weights; sorted into colex order. Hands with weight 0
// are dropped. Throws std::invalid_argument on duplicates, a wrong card count, or a negative / non-finite weight.
HandSet make_hand_set(int k, std::span<const HoleCards> hands, std::span<const float> weights);

// K = 2 from a hold'em hand list (private_hands). `to_input`, if given, receives for every set position the
// position of the same hand in `ph` (so a K = 2 result compares with the hold'em engines' combo order).
HandSet hand_set_from_holes(const PrivateHands& ph, std::vector<int>* to_input = nullptr);

}  // namespace gs
