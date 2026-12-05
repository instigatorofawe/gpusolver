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

void validate_inputs(const std::vector<Card>& board, const std::array<std::vector<Hole>, 2>& hands,
                     const std::array<std::vector<float>, 2>& weights) {
  CardMask seen = 0;
  for (Card c : board) {
    if (c >= kNumCards || has_card(seen, c))
      throw std::invalid_argument("board has an invalid or repeated card");
    seen |= card_bit(c);
  }
  for (int p = 0; p < 2; ++p) {
    if (hands[p].size() != weights[p].size())
      throw std::invalid_argument("hands/weights size mismatch for player " + std::to_string(p));
    if (hands[p].size() > size_t(kNumCombos)) throw std::invalid_argument("too many hands");
  }
}

int clamp_root(const std::vector<Card>& board, int root_board_size) {
  return std::clamp(root_board_size, 0, int(board.size()));
}

bool is_symmetry(int a, int b, const std::vector<Card>& board, int root,
                 const std::array<HandIndexMap, 2>& maps, const std::array<std::vector<Hole>, 2>& hands,
                 const std::array<std::vector<float>, 2>& weights) {
  const auto perm = suit_swap(a, b);
  CardMask root_mask = 0;
  for (int k = 0; k < root; ++k) root_mask |= card_bit(board[k]);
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

std::array<uint8_t, 4> suit_classes(const std::vector<Card>& board, int root,
                                    const std::array<std::vector<Hole>, 2>& hands,
                                    const std::array<std::vector<float>, 2>& weights) {
  const std::array<HandIndexMap, 2> maps{hand_index_map(hands[0]), hand_index_map(hands[1])};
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

}  // namespace

std::array<uint8_t, 4> interchangeable_suits(const std::vector<Card>& board,
                                             const std::array<std::vector<Hole>, 2>& hands,
                                             const std::array<std::vector<float>, 2>& weights,
                                             int root_board_size) {
  validate_inputs(board, hands, weights);
  return suit_classes(board, clamp_root(board, root_board_size), hands, weights);
}

ChanceOutcomes next_card_outcomes(const std::vector<Card>& board,
                                  const std::array<std::vector<Hole>, 2>& hands,
                                  const std::array<std::vector<float>, 2>& weights, bool use_isomorphism,
                                  int root_board_size) {
  if (board.size() < 3 || board.size() > 4)
    throw std::invalid_argument("next_card_outcomes: board must have 3 or 4 cards");
  validate_inputs(board, hands, weights);
  const CardMask board_mask = mask_of(board);

  ChanceOutcomes out;
  std::array<uint8_t, 4> canon{0, 1, 2, 3};
  if (use_isomorphism) canon = suit_classes(board, clamp_root(board, root_board_size), hands, weights);

  std::array<int, kNumCards> dealt_pos;
  dealt_pos.fill(-1);
  for (int c = 0; c < kNumCards; ++c) {
    if (has_card(board_mask, Card(c))) continue;
    if (canon[suit_of(Card(c))] == suit_of(Card(c))) {
      dealt_pos[c] = int(out.dealt.size());
      out.dealt.push_back(Card(c));
    }
  }
  if (!use_isomorphism) return out;

  std::array<HandIndexMap, 2> maps{};
  bool have_maps = false;
  for (int c = 0; c < kNumCards; ++c) {
    if (has_card(board_mask, Card(c)) || dealt_pos[c] >= 0) continue;
    if (!have_maps) {
      maps = {hand_index_map(hands[0]), hand_index_map(hands[1])};
      have_maps = true;
    }
    const int s = suit_of(Card(c)), r = canon[s];
    const Card rep = make_card(rank_of(Card(c)), r);  // not on the board: sigma maps the board to itself
    IsoChild child{Card(c), uint8_t(dealt_pos[rep]), {}};
    const auto perm = suit_swap(r, s);
    for (int p = 0; p < 2; ++p) {
      for (size_t i = 0; i < hands[p].size(); ++i) {
        const int j = maps[p][combo_index(permute_suit(hands[p][i], perm))];
        if (j > int(i)) child.hand_swaps[p].emplace_back(uint16_t(i), uint16_t(j));
      }
    }
    out.iso.push_back(std::move(child));
  }
  return out;
}

void add_isomorphic(std::span<const HandSwap> swaps, float* rep, float* dst, int n) {
  apply_hand_swaps(swaps, rep);
  Eigen::Map<Eigen::ArrayXf>(dst, n) += Eigen::Map<const Eigen::ArrayXf>(rep, n);
  apply_hand_swaps(swaps, rep);
}

RiverBoardSet enumerate_river_boards(const std::vector<Card>& board,
                                     const std::array<std::vector<Hole>, 2>& hands,
                                     const std::array<std::vector<float>, 2>& weights, bool use_isomorphism) {
  if (board.size() < 3 || board.size() > 5)
    throw std::invalid_argument("enumerate_river_boards: board must have 3, 4 or 5 cards");
  validate_inputs(board, hands, weights);
  const int root = int(board.size());

  RiverBoardSet out;
  std::unordered_map<CardMask, uint32_t> index;
  const auto add = [&](Card turn, Card river, std::array<Card, 5> b) {
    const CardMask m = mask_of({b.begin(), b.end()});
    auto [it, inserted] = index.try_emplace(m, uint32_t(out.boards.size()));
    if (inserted) out.boards.push_back(b);
    out.runouts.push_back({turn, river, it->second});
  };

  if (root == 5) {
    out.boards.push_back({board[0], board[1], board[2], board[3], board[4]});
    return out;
  }
  if (root == 4) {
    for (Card r : next_card_outcomes(board, hands, weights, use_isomorphism, 4).dealt)
      add(board[3], r, {board[0], board[1], board[2], board[3], r});
    return out;
  }
  for (Card t : next_card_outcomes(board, hands, weights, use_isomorphism, 3).dealt) {
    std::vector<Card> turn_board = board;
    turn_board.push_back(t);
    for (Card r : next_card_outcomes(turn_board, hands, weights, use_isomorphism, 3).dealt)
      add(t, r, {board[0], board[1], board[2], std::min(t, r), std::max(t, r)});
  }
  return out;
}

}  // namespace gs
