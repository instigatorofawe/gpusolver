// Chance-node outcomes with suit isomorphism, and river-board enumeration.
//
// A suit transposition sigma = (a b) is a symmetry of the game at a chance node when
//   1. sigma maps the root board (the board the solve starts from) to itself as a set,
//   2. sigma fixes every card dealt after the root board (turn, ...) individually, i.e. none of
//      them has suit a or b, and
//   3. sigma maps each player's private-hand list to itself with equal weights
//      (weights[p][i] == weights[p][index of sigma(hand i)]), ignoring hands that conflict with
//      the root board.
// Then the subtree below card c and the subtree below sigma(c) are identical up to relabelling
// hands by sigma, so only one of them is solved. Valid transpositions generate an equivalence
// relation on suits (composing symmetries gives a symmetry); each undealt card's canonical
// representative is the card of the same rank with the smallest suit in its class.
//
// Condition 2 matters for flop solves: on Ac7h2h with turn Ad, (c d) maps {Ac,7h,2h,Ad} to itself,
// but not the flop, so flop strategies (and the reach at the river chance node) are not symmetric.
// Treating the turn as a separately dealt card avoids that. For a turn solve pass
// root_board_size = 4 to treat all four cards as one set (slightly more symmetry).
//
// Hand swaps: for an isomorphic (skipped) card c with representative r = sigma(c), any per-hand
// vector v computed below r maps to the vector below c by v_c[i] = v_r[sigma(i)]. sigma is an
// involution, so this is a list of disjoint index pairs (i, j), i < j: swap v[i] and v[j].
// Hands fixed by sigma do not appear. Pairs are sorted by i.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "gpusolver/cards.hpp"

namespace gs {

using HandSwap = std::pair<uint16_t, uint16_t>;

struct IsoChild {
  Card card;    // the skipped card
  uint8_t rep;  // index into ChanceOutcomes::dealt of its canonical representative
  std::array<std::vector<HandSwap>, 2> hand_swaps;  // per player
};

struct ChanceOutcomes {
  std::vector<Card> dealt;    // cards whose subtrees are instantiated, ascending card index
  std::vector<IsoChild> iso;  // skipped cards, ascending card index (empty without isomorphism)
  int num_children() const { return int(dealt.size() + iso.size()); }  // = undealt cards
};

// For each suit, the smallest suit it is interchangeable with at this chance node (canon[s] <= s).
// `board` = root board followed by the cards dealt after it; see the conditions above.
std::array<uint8_t, 4> interchangeable_suits(const std::vector<Card>& board,
                                             const std::array<std::vector<Hole>, 2>& hands,
                                             const std::array<std::vector<float>, 2>& weights,
                                             int root_board_size = 3);

// Outcomes of dealing the next card onto `board` (3 or 4 cards). Without isomorphism, `dealt` is
// every card not on the board and `iso` is empty. `hands[p]` / `weights[p]` are player p's
// private-hand list for the whole solve (e.g. from private_hands()) and its initial weights.
// The first `root_board_size` cards of `board` form the root board (clamped to board.size()).
ChanceOutcomes next_card_outcomes(const std::vector<Card>& board,
                                  const std::array<std::vector<Hole>, 2>& hands,
                                  const std::array<std::vector<float>, 2>& weights, bool use_isomorphism,
                                  int root_board_size = 3);

// In-place v[i] <-> v[j] for every pair: turns values for the representative into values for the
// isomorphic card (and back; it is an involution). Allocation-free.
inline void apply_hand_swaps(std::span<const HandSwap> swaps, float* values) {
  for (const auto& [i, j] : swaps) {
    const float t = values[i];
    values[i] = values[j];
    values[j] = t;
  }
}

// dst[i] += rep[sigma(i)] for i < n: swaps `rep` in place, adds it (Eigen, vectorized), and swaps it
// back, so `rep` is restored bit-identically. Allocation-free; intended for chance-node aggregation.
void add_isomorphic(std::span<const HandSwap> swaps, float* rep, float* dst, int n);

// ---------------------------------------------------------------------------
// River boards
// ---------------------------------------------------------------------------

struct RiverRunout {
  Card turn, river;
  uint32_t board;  // index into RiverBoardSet::boards
};

struct RiverBoardSet {
  // Unique 5-card river boards (input for RiverTerminalIndex): the root board cards as given, then
  // the two runout cards ascending (for a 4-card root: the root, then the river).
  std::vector<std::array<Card, 5>> boards;
  // Every instantiated river node: turn-major in next_card_outcomes(...).dealt order, rivers in the
  // dealt order below that turn. For a 4-card root, turn = board[3]. Empty for a 5-card root.
  std::vector<RiverRunout> runouts;
};

// Enumerates the river boards reachable from `board` (3, 4 or 5 cards). With isomorphism only the
// canonical turns and, under each, the canonical rivers are instantiated (root_board_size = board size).
RiverBoardSet enumerate_river_boards(const std::vector<Card>& board,
                                     const std::array<std::vector<Hole>, 2>& hands,
                                     const std::array<std::vector<float>, 2>& weights, bool use_isomorphism);

}  // namespace gs
