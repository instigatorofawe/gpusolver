// Chance-node outcomes with suit isomorphism, and river-board enumeration.
//
// Every function here takes `root_board_size` explicitly (no default): the first root_board_size
// cards of `board` are the root board (the board the solve starts from, 3 or 4 cards), the rest
// were dealt after it. A chance provider and the river-board enumeration of one solve must pass the
// same value, or they disagree on which runouts are instantiated.
//
// A suit transposition sigma = (a b) is a symmetry of the game at a chance node when
//   1. sigma maps the root board to itself as a set,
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
// A flop solve passes root_board_size = 3 everywhere; a turn solve passes 4 (all four cards form
// the root set, which allows slightly more symmetry).
//
// Hand permutations: for an isomorphic (skipped) card c with representative r = sigma(c), any
// per-hand vector v computed below r maps to the vector below c by v_c[i] = v_r[sigma(i)]. The
// permutation depends only on the suit pair {suit(r), suit(c)} and the player (hand lists are fixed
// for the whole solve), so it is stored once per solve in HandPermutations, indexed by
// IsoChild::perm_id. IsoChild::hand_swaps is the same permutation as a list of disjoint swaps
// (sigma is an involution): pairs (i, j), i < j, sorted by i; hands fixed by sigma do not appear.
// Swap lists are opt-in (next_card_outcomes(..., with_hand_swaps = true)): building them is almost
// the whole cost of the call and they duplicate HandPermutations, the preferred path.
//
// Memoization: for one solve, hands, weights, use_isomorphism and root_board_size are fixed, so
// next_card_outcomes depends only on the board, never on the action history above the chance
// node. A chance provider should compute it once per distinct board (at most 1 + 49 calls for a
// flop solve: the flop and each canonical turn) and share the result between all chance-node
// instances (templates) on that board.
//
// Inputs are validated: board cards and hand cards must be < 52 and distinct within a board / hole,
// hands must not repeat within a player's list, hands[p] and weights[p] must have equal sizes, and
// root_board_size must be in [3, board.size()]. Violations throw std::invalid_argument.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "gpusolver/cards.hpp"

namespace gs {

using HandSwap = std::pair<uint16_t, uint16_t>;

// The 6 unordered suit pairs {a, b}, a < b, numbered 0..5 in lexicographic order.
inline constexpr int kNumSuitPairs = 6;
constexpr int suit_pair_id(int a, int b) {
  const int lo = a < b ? a : b, hi = a < b ? b : a;
  return lo == 0 ? hi - 1 : lo + hi;  // (0,1)=0 (0,2)=1 (0,3)=2 (1,2)=3 (1,3)=4 (2,3)=5
}

struct IsoChild {
  Card card = kNoCard;  // the skipped card
  uint8_t rep = 0;      // index into ChanceOutcomes::dealt of its canonical representative
  uint8_t perm_id = 0;  // suit_pair_id(suit of rep, suit of card): selects the HandPermutations entry
  // Per player; the same permutation as perm_id. Empty unless next_card_outcomes was called with
  // with_hand_swaps = true.
  std::array<std::vector<HandSwap>, 2> hand_swaps;
};

struct ChanceOutcomes {
  std::vector<Card> dealt;    // cards whose subtrees are instantiated, ascending card index
  std::vector<IsoChild> iso;  // skipped cards, ascending card index (empty without isomorphism)
  int num_children() const { return int(dealt.size() + iso.size()); }  // = undealt cards
};

// For each suit, the smallest suit it is interchangeable with at this chance node (canon[s] <= s).
std::array<uint8_t, 4> interchangeable_suits(const std::vector<Card>& board,
                                             const std::array<std::vector<Hole>, 2>& hands,
                                             const std::array<std::vector<float>, 2>& weights,
                                             int root_board_size);

// Outcomes of dealing the next card onto `board` (3 or 4 cards; the first `root_board_size` are
// the root board). Without isomorphism, `dealt` is every card not on the board and `iso` is empty.
// `hands[p]` / `weights[p]` are player p's private-hand list for the whole solve (e.g. from
// private_hands()) and its initial weights. IsoChild::hand_swaps is filled only when
// `with_hand_swaps` is true; by default only card, rep and perm_id are set (use HandPermutations).
ChanceOutcomes next_card_outcomes(const std::vector<Card>& board,
                                  const std::array<std::vector<Hole>, 2>& hands,
                                  const std::array<std::vector<float>, 2>& weights, bool use_isomorphism,
                                  int root_board_size, bool with_hand_swaps = false);

// ---------------------------------------------------------------------------
// Aggregation helpers (allocation-free; for chance nodes, per iteration)
// ---------------------------------------------------------------------------

// Gather permutations for the 6 suit transpositions, per player, built once per solve:
// perm(p, k)[i] = index of sigma_k(hands[p][i]) in hands[p], or i if absent; entries
// i in [hands[p].size(), stride) are the identity, so a gather may run over the padded stride.
// Only the permutations referenced by some IsoChild::perm_id are symmetries; the others are
// well-defined but meaningless. Flat layout [player][pair][stride], ready for a GPU upload.
struct HandPermutations {
  int stride = 0;
  std::array<std::vector<uint16_t>, 2> perm;  // perm[p][k * stride + i]
  const uint16_t* get(int player, int perm_id) const {
    return perm[player].data() + size_t(perm_id) * size_t(stride);
  }
};
// `stride` >= max hand-list size (0 = max hand-list size); must be <= 65536.
HandPermutations hand_permutations(const std::array<std::vector<Hole>, 2>& hands, int stride = 0);

// dst[i] += rep[perm[i]] for i < n. `rep` and `dst` must not overlap. Preferred aggregation path:
// group a chance node's isomorphic children by perm_id, sum their representatives' rows, then
// apply one add_permuted per group (see docs/design/m1.md).
void add_permuted(const uint16_t* perm, const float* rep, float* dst, int n);

// In-place v[i] <-> v[j] for every pair: turns values for the representative into values for the
// isomorphic card (and back; it is an involution).
inline void apply_hand_swaps(std::span<const HandSwap> swaps, float* values) {
  for (const auto& [i, j] : swaps) {
    const float t = values[i];
    values[i] = values[j];
    values[j] = t;
  }
}

// dst[i] += rep[sigma(i)] for i < n via swap / add / swap back (rep restored bit-identically).
// Fallback for callers holding only hand_swaps (with_hand_swaps = true); add_permuted is about 2x faster and
// leaves rep const.
void add_isomorphic(std::span<const HandSwap> swaps, float* rep, float* dst, int n);

// ---------------------------------------------------------------------------
// River boards
// ---------------------------------------------------------------------------

inline constexpr uint16_t kNoRiverBoard = 0xFFFF;

struct RiverRunout {
  Card turn, river;
  uint16_t board;  // index into RiverBoardSet::boards
};

struct RiverBoardSet {
  // Unique 5-card river boards (input for RiverTerminalIndex): the first three board cards as given,
  // then the turn and river ascending (for every input size).
  std::vector<std::array<Card, 5>> boards;
  // Every instantiated river node: turn-major in next_card_outcomes(..., root_board_size).dealt
  // order, rivers in the dealt order below that turn. For a 4-card input, turn = board[3].
  // Empty for a 5-card input (no river chance node).
  std::vector<RiverRunout> runouts;
  // runout_board[k] == runouts[k].board, flat for a GPU upload. River-node rows are runouts but
  // static terminal tables are unique boards (runouts.size() >= boards.size(), e.g. 1429 rows over
  // 799 boards on QsJh2h), so kernels need this per-row board index rather than `offset + row`.
  // Rows of one turn are contiguous in `runouts`, but their boards are not contiguous in `boards`
  // (a board is created under whichever of its two cards comes first as a turn).
  std::vector<uint16_t> runout_board;
  // (turn, river) -> index into `boards` for every instantiated river node (and, for a 5-card
  // input, (board[3], board[4]) -> 0); kNoRiverBoard elsewhere. Callers should map the river nodes
  // they create through this table rather than by position in `runouts`.
  std::array<uint16_t, kNumCards * kNumCards> board_of;

  RiverBoardSet() { board_of.fill(kNoRiverBoard); }
  uint16_t board_index(Card turn, Card river) const { return board_of[turn * kNumCards + river]; }
};

// Enumerates the river boards reachable from `board` (3, 4 or 5 cards, the first
// `root_board_size` of which are the root). With isomorphism only the canonical turns and, under
// each, the canonical rivers are instantiated, exactly as next_card_outcomes with the same
// root_board_size reports them.
RiverBoardSet enumerate_river_boards(const std::vector<Card>& board,
                                     const std::array<std::vector<Hole>, 2>& hands,
                                     const std::array<std::vector<float>, 2>& weights, bool use_isomorphism,
                                     int root_board_size);

}  // namespace gs
