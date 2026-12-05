#include "gpusolver/isomorphism.hpp"

#include <Eigen/Core>
#include <algorithm>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "gpusolver/combos.hpp"
#include "gpusolver/range.hpp"

namespace gs {

namespace {

using Maps = std::array<HandIndexMap, 2>;
using Hands = std::array<std::vector<Hole>, 2>;
using Weights = std::array<std::vector<float>, 2>;

[[noreturn]] void fail(const char* fn, const std::string& what) {
  throw std::invalid_argument(std::string(fn) + ": " + what);
}

// Board: 52-card indices, no repeats, size in [min_size, max_size], root in [3, size].
void check_board(const char* fn, const std::vector<Card>& board, int root, size_t min_size, size_t max_size) {
  if (board.size() < min_size || board.size() > max_size) fail(fn, "unsupported board size");
  CardMask seen = 0;
  for (Card c : board) {
    if (c >= kNumCards || has_card(seen, c)) fail(fn, "board has an invalid or repeated card");
    seen |= card_bit(c);
  }
  if (root < 3 || root > int(board.size())) fail(fn, "root_board_size must be in [3, board size]");
}

// Validates the hand lists (valid distinct cards per hole, no repeated combo) and builds the
// combo -> list position maps.
Maps checked_maps(const char* fn, const Hands& hands) {
  Maps maps;
  for (int p = 0; p < 2; ++p) {
    if (hands[p].size() > size_t(kNumCombos)) fail(fn, "too many hands");
    maps[p].fill(-1);
    for (size_t i = 0; i < hands[p].size(); ++i) {
      const Hole h = hands[p][i];
      if (h.c1 >= kNumCards || h.c2 >= kNumCards || h.c1 == h.c2)
        fail(fn, "invalid hand at position " + std::to_string(i) + " for player " + std::to_string(p));
      int16_t& slot = maps[p][combo_index(h)];
      if (slot >= 0) fail(fn, "hand " + hole_string(h) + " listed twice for player " + std::to_string(p));
      slot = int16_t(i);
    }
  }
  return maps;
}

Maps checked_inputs(const char* fn, const Hands& hands, const Weights& weights) {
  for (int p = 0; p < 2; ++p)
    if (hands[p].size() != weights[p].size())
      fail(fn, "hands/weights size mismatch for player " + std::to_string(p));
  return checked_maps(fn, hands);
}

CardMask root_mask_of(const std::vector<Card>& board, int root) {
  CardMask m = 0;
  for (int k = 0; k < root; ++k) m |= card_bit(board[k]);
  return m;
}

bool is_symmetry(int a, int b, const std::vector<Card>& board, int root, const Maps& maps, const Hands& hands,
                 const Weights& weights) {
  const auto perm = suit_swap(a, b);
  const CardMask root_mask = root_mask_of(board, root);
  if (permute_suit(root_mask, perm) != root_mask) return false;
  for (size_t k = root; k < board.size(); ++k)
    if (suit_of(board[k]) == a || suit_of(board[k]) == b) return false;
  for (int p = 0; p < 2; ++p) {
    for (size_t i = 0; i < hands[p].size(); ++i) {
      if (conflicts(hands[p][i], root_mask)) continue;
      const int j = maps[p][combo_index(permute_suit(hands[p][i], perm))];
      if (j < 0 || weights[p][j] != weights[p][i]) return false;
    }
  }
  return true;
}

std::array<uint8_t, 4> suit_classes(const std::vector<Card>& board, int root, const Maps& maps,
                                    const Hands& hands, const Weights& weights) {
  std::array<uint8_t, 4> canon{0, 1, 2, 3};
  // Suits b > a in increasing order: canon[b] = smallest a interchangeable with b. Valid
  // transpositions form an equivalence relation, so checking against class minima suffices.
  for (int b = 1; b < 4; ++b) {
    for (int a = 0; a < b; ++a) {
      if (canon[a] != a) continue;  // only class minima
      if (is_symmetry(a, b, board, root, maps, hands, weights)) {
        canon[b] = uint8_t(a);
        break;
      }
    }
  }
  return canon;
}

// The single source of the instantiated-card order, shared by next_card_outcomes and
// enumerate_river_boards: undealt cards whose suit is its class minimum, ascending.
std::array<uint8_t, 4> canonical_dealt(const std::vector<Card>& board, int root, const Maps& maps,
                                       const Hands& hands, const Weights& weights, bool use_isomorphism,
                                       std::vector<Card>& dealt) {
  std::array<uint8_t, 4> canon{0, 1, 2, 3};
  if (use_isomorphism) canon = suit_classes(board, root, maps, hands, weights);
  const CardMask board_mask = mask_of(board);
  dealt.clear();
  for (int c = 0; c < kNumCards; ++c)
    if (!has_card(board_mask, Card(c)) && canon[suit_of(Card(c))] == suit_of(Card(c)))
      dealt.push_back(Card(c));
  return canon;
}

}  // namespace

std::array<uint8_t, 4> interchangeable_suits(const std::vector<Card>& board, const Hands& hands,
                                             const Weights& weights, int root_board_size) {
  constexpr const char* kFn = "interchangeable_suits";
  check_board(kFn, board, root_board_size, 3, 5);
  const Maps maps = checked_inputs(kFn, hands, weights);
  return suit_classes(board, root_board_size, maps, hands, weights);
}

ChanceOutcomes next_card_outcomes(const std::vector<Card>& board, const Hands& hands, const Weights& weights,
                                  bool use_isomorphism, int root_board_size, bool with_hand_swaps) {
  constexpr const char* kFn = "next_card_outcomes";
  check_board(kFn, board, root_board_size, 3, 4);
  const Maps maps = checked_inputs(kFn, hands, weights);

  ChanceOutcomes out;
  const auto canon =
      canonical_dealt(board, root_board_size, maps, hands, weights, use_isomorphism, out.dealt);
  if (!use_isomorphism) return out;

  std::array<int, kNumCards> dealt_pos;
  dealt_pos.fill(-1);
  for (size_t k = 0; k < out.dealt.size(); ++k) dealt_pos[out.dealt[k]] = int(k);
  const CardMask board_mask = mask_of(board);
  // Swap lists depend only on the suit pair: build each one once (at most 3 distinct pairs here).
  std::array<std::array<std::vector<HandSwap>, 2>, kNumSuitPairs> swaps_of_pair;
  std::array<bool, kNumSuitPairs> built{};
  for (int c = 0; c < kNumCards; ++c) {
    if (has_card(board_mask, Card(c)) || dealt_pos[c] >= 0) continue;
    const int s = suit_of(Card(c)), r = canon[s];
    const Card rep = make_card(rank_of(Card(c)), r);  // not on the board: sigma maps the board to itself
    const int pair = suit_pair_id(r, s);
    IsoChild child{Card(c), uint8_t(dealt_pos[rep]), uint8_t(pair), {}};
    if (with_hand_swaps) {
      if (!built[pair]) {
        const auto perm = suit_swap(r, s);
        for (int p = 0; p < 2; ++p) {
          for (size_t i = 0; i < hands[p].size(); ++i) {
            const int j = maps[p][combo_index(permute_suit(hands[p][i], perm))];
            if (j > int(i)) swaps_of_pair[pair][p].emplace_back(uint16_t(i), uint16_t(j));
          }
        }
        built[pair] = true;
      }
      child.hand_swaps = swaps_of_pair[pair];
    }
    out.iso.push_back(std::move(child));
  }
  return out;
}

HandPermutations hand_permutations(const Hands& hands, int stride) {
  constexpr const char* kFn = "hand_permutations";
  const Maps maps = checked_maps(kFn, hands);
  const int max_n = int(std::max(hands[0].size(), hands[1].size()));
  if (stride == 0) stride = max_n;
  if (stride < max_n || stride > 65536) fail(kFn, "stride must be in [max hand count, 65536]");

  HandPermutations out;
  out.stride = stride;
  for (int p = 0; p < 2; ++p) {
    auto& perm = out.perm[p];
    perm.resize(size_t(kNumSuitPairs) * size_t(stride));
    for (int a = 0; a < 4; ++a) {
      for (int b = a + 1; b < 4; ++b) {
        uint16_t* dst = perm.data() + size_t(suit_pair_id(a, b)) * size_t(stride);
        const auto sigma = suit_swap(a, b);
        for (int i = 0; i < stride; ++i) {
          int j = i;
          if (i < int(hands[p].size())) {
            const int m = maps[p][combo_index(permute_suit(hands[p][i], sigma))];
            if (m >= 0) j = m;
          }
          dst[i] = uint16_t(j);
        }
      }
    }
  }
  return out;
}

void add_permuted(const uint16_t* __restrict perm, const float* __restrict rep, float* __restrict dst,
                  int n) {
  for (int i = 0; i < n; ++i) dst[i] += rep[perm[i]];
}

void add_isomorphic(std::span<const HandSwap> swaps, float* rep, float* dst, int n) {
  apply_hand_swaps(swaps, rep);
  Eigen::Map<Eigen::ArrayXf>(dst, n) += Eigen::Map<const Eigen::ArrayXf>(rep, n);
  apply_hand_swaps(swaps, rep);
}

RiverBoardSet enumerate_river_boards(const std::vector<Card>& board, const Hands& hands,
                                     const Weights& weights, bool use_isomorphism, int root_board_size) {
  constexpr const char* kFn = "enumerate_river_boards";
  check_board(kFn, board, root_board_size, 3, 5);
  const Maps maps = checked_inputs(kFn, hands, weights);
  const int root = root_board_size;

  // First three cards as given, then the two later cards ascending.
  const auto river_board = [&](Card t, Card r) -> std::array<Card, 5> {
    return {board[0], board[1], board[2], std::min(t, r), std::max(t, r)};
  };
  RiverBoardSet out;
  std::unordered_map<CardMask, uint16_t> index;
  const auto add = [&](Card turn, Card river, std::array<Card, 5> b, bool runout) {
    const CardMask m = mask_of({b.begin(), b.end()});
    auto [it, inserted] = index.try_emplace(m, uint16_t(out.boards.size()));
    if (inserted) out.boards.push_back(b);
    out.board_of[turn * kNumCards + river] = it->second;
    if (runout) {
      out.runouts.push_back({turn, river, it->second});
      out.runout_board.push_back(it->second);
    }
  };

  if (board.size() == 5) {
    add(board[3], board[4], river_board(board[3], board[4]), false);
    return out;
  }
  std::vector<Card> rivers;
  if (board.size() == 4) {
    canonical_dealt(board, root, maps, hands, weights, use_isomorphism, rivers);
    for (Card r : rivers) add(board[3], r, river_board(board[3], r), true);
    return out;
  }
  std::vector<Card> turns;
  canonical_dealt(board, root, maps, hands, weights, use_isomorphism, turns);
  std::vector<Card> turn_board = board;
  turn_board.push_back(kNoCard);
  for (Card t : turns) {
    turn_board[3] = t;
    canonical_dealt(turn_board, root, maps, hands, weights, use_isomorphism, rivers);
    for (Card r : rivers) add(t, r, river_board(t, r), true);
  }
  return out;
}

}  // namespace gs
