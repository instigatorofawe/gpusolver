#include "gpusolver/mw3/layout.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/range.hpp"

namespace gs::mw3 {

namespace {

using Maps3 = std::array<HandIndexMap, kPlayers>;
using Hands3 = std::array<std::vector<Hole>, kPlayers>;
using Weights3 = std::array<std::vector<float>, kPlayers>;

[[noreturn]] void fail(const char* fn, const std::string& what) {
  throw std::invalid_argument(std::string(fn) + ": " + what);
}

// Validates board card indices, uniqueness, size in [min_size, max_size], and root in [3, size].
void check_board(const char* fn, const std::vector<Card>& board, int root, size_t min_size, size_t max_size) {
  if (board.size() < min_size || board.size() > max_size) fail(fn, "unsupported board size");
  CardMask seen = 0;
  for (Card c : board) {
    if (c >= kNumCards || has_card(seen, c)) fail(fn, "board has an invalid or repeated card");
    seen |= card_bit(c);
  }
  if (root < 3 || root > int(board.size())) fail(fn, "root_board_size must be in [3, board size]");
}

// Validates the 3 players' hand lists (distinct valid cards per hole, no repeated combo) and builds
// combo -> hand index maps.
Maps3 checked_maps(const char* fn, const Hands3& hands) {
  Maps3 maps;
  for (int p = 0; p < kPlayers; ++p) {
    const auto& hp = hands[size_t(p)];
    if (hp.size() > size_t(kNumCombos)) fail(fn, "too many hands");
    maps[size_t(p)].fill(-1);
    for (size_t i = 0; i < hp.size(); ++i) {
      const Hole h = hp[i];
      if (h.c1 >= kNumCards || h.c2 >= kNumCards || h.c1 == h.c2)
        fail(fn, "invalid hand at position " + std::to_string(i) + " for player " + std::to_string(p));
      int16_t& slot = maps[size_t(p)][size_t(combo_index(h))];
      if (slot >= 0) fail(fn, "hand " + hole_string(h) + " listed twice for player " + std::to_string(p));
      slot = int16_t(i);
    }
  }
  return maps;
}

Maps3 checked_inputs(const char* fn, const Hands3& hands, const Weights3& weights) {
  for (int p = 0; p < kPlayers; ++p)
    if (hands[size_t(p)].size() != weights[size_t(p)].size())
      fail(fn, "hands/weights size mismatch for player " + std::to_string(p));
  return checked_maps(fn, hands);
}

CardMask root_mask_of(const std::vector<Card>& board, int root) {
  CardMask m = 0;
  for (int k = 0; k < root; ++k) m |= card_bit(board[size_t(k)]);
  return m;
}

bool is_symmetry_3p(int a, int b, const std::vector<Card>& board, int root, const Maps3& maps,
                    const Hands3& hands, const Weights3& weights) {
  const auto perm = suit_swap(a, b);
  const CardMask root_mask = root_mask_of(board, root);
  if (permute_suit(root_mask, perm) != root_mask) return false;
  for (size_t k = size_t(root); k < board.size(); ++k)
    if (suit_of(board[k]) == a || suit_of(board[k]) == b) return false;
  for (int p = 0; p < kPlayers; ++p) {
    const auto& hp = hands[size_t(p)];
    const auto& wp = weights[size_t(p)];
    const auto& mp = maps[size_t(p)];
    for (size_t i = 0; i < hp.size(); ++i) {
      if (conflicts(hp[i], root_mask)) continue;
      const int j = mp[size_t(combo_index(permute_suit(hp[i], perm)))];
      if (j < 0 || wp[size_t(j)] != wp[i]) return false;
    }
  }
  return true;
}

std::array<uint8_t, 4> suit_classes_3p(const std::vector<Card>& board, int root, const Maps3& maps,
                                       const Hands3& hands, const Weights3& weights) {
  std::array<uint8_t, 4> canon{0, 1, 2, 3};
  for (int b = 1; b < 4; ++b) {
    for (int a = 0; a < b; ++a) {
      if (canon[size_t(a)] != a) continue;
      if (is_symmetry_3p(a, b, board, root, maps, hands, weights)) {
        canon[size_t(b)] = uint8_t(a);
        break;
      }
    }
  }
  return canon;
}

std::array<uint8_t, 4> canonical_dealt_3p(const std::vector<Card>& board, int root, const Maps3& maps,
                                          const Hands3& hands, const Weights3& weights, bool use_isomorphism,
                                          std::vector<Card>& dealt) {
  std::array<uint8_t, 4> canon{0, 1, 2, 3};
  if (use_isomorphism) canon = suit_classes_3p(board, root, maps, hands, weights);
  const CardMask board_mask = mask_of(board);
  dealt.clear();
  for (int c = 0; c < kNumCards; ++c) {
    const Card card = Card(c);
    if (!has_card(board_mask, card) && canon[size_t(suit_of(card))] == suit_of(card)) {
      dealt.push_back(card);
    }
  }
  return canon;
}

ChanceOutcomes next_card_outcomes_impl(const std::vector<Card>& board, const Maps3& maps, const Hands3& hands,
                                       const Weights3& weights, bool use_isomorphism, int root_board_size) {
  ChanceOutcomes out;
  const auto canon =
      canonical_dealt_3p(board, root_board_size, maps, hands, weights, use_isomorphism, out.dealt);
  if (!use_isomorphism) return out;

  std::array<int, kNumCards> dealt_pos;
  dealt_pos.fill(-1);
  for (size_t k = 0; k < out.dealt.size(); ++k) dealt_pos[size_t(out.dealt[k])] = int(k);

  const CardMask board_mask = mask_of(board);
  for (int c = 0; c < kNumCards; ++c) {
    const Card card = Card(c);
    if (has_card(board_mask, card) || dealt_pos[size_t(c)] >= 0) continue;
    const int s = suit_of(card);
    const int r = canon[size_t(s)];
    const Card rep = make_card(rank_of(card), r);
    const int pair = suit_pair_id(r, s);
    out.iso.push_back(IsoChild{card, uint8_t(dealt_pos[size_t(rep)]), uint8_t(pair), {}});
  }
  return out;
}

Mw3MemoryEstimate compute_memory_estimate(const spot::MultiwayTree& tree, const Hands3& hands,
                                          const std::array<int64_t, kNumStreets>& boards) {
  Mw3MemoryEstimate est;
  est.boards = boards;
  est.template_nodes = int64_t(tree.size());
  for (int p = 0; p < kPlayers; ++p) {
    est.strategy_stride[size_t(p)] = int(round_up(hands[size_t(p)].size(), kRowAlign / sizeof(float)));
  }

  size_t raw_regret_f32 = 0;
  size_t raw_regret_c16 = 0;
  for (const spot::MwNode& node : tree.nodes()) {
    const int s = street_index(node.street);
    const int64_t nb = est.boards[size_t(s)];
    if (node.kind == NodeKind::kDecision) {
      est.decisions[size_t(s)] += 1;
      est.actions[size_t(s)] += int64_t(node.num_children);
      est.decision_instances += nb;
      const size_t p = size_t(node.player);
      const size_t k = size_t(node.num_children);
      raw_regret_f32 += k * size_t(est.strategy_stride[p]) * sizeof(float) * size_t(nb);
      const size_t c16_inst = kC16HeaderBytes + k * size_t(est.strategy_stride[p]) * sizeof(int16_t);
      raw_regret_c16 += c16_inst * size_t(nb);
    } else if (node.kind == NodeKind::kFold || node.kind == NodeKind::kShowdown) {
      est.terminal_instances += nb;
    }
  }

  est.regret_bytes_f32 = round_up(raw_regret_f32, kArenaPageSize);
  est.cum_bytes_f32 = est.regret_bytes_f32;
  est.total_bytes_f32 = est.regret_bytes_f32 + est.cum_bytes_f32;
  const size_t reg_c16 = round_up(raw_regret_c16, kArenaPageSize);
  est.total_bytes_c16 = 2 * reg_c16;
  return est;
}

}  // namespace

ChanceOutcomes next_card_outcomes_3p(const std::vector<Card>& board,
                                     const std::array<std::vector<Hole>, kPlayers>& hands,
                                     const std::array<std::vector<float>, kPlayers>& weights,
                                     bool use_isomorphism, int root_board_size) {
  constexpr const char* kFn = "next_card_outcomes_3p";
  check_board(kFn, board, root_board_size, 3, 4);
  const Maps3 maps = checked_inputs(kFn, hands, weights);
  return next_card_outcomes_impl(board, maps, hands, weights, use_isomorphism, root_board_size);
}

Mw3HandPermutations build_hand_permutations_3p(const std::array<std::vector<Hole>, kPlayers>& hands, int stride) {
  constexpr const char* kFn = "build_hand_permutations_3p";
  const Maps3 maps = checked_maps(kFn, hands);
  const int max_n = int(std::max(hands[0].size(), std::max(hands[1].size(), hands[2].size())));
  if (stride == 0) stride = max_n;
  if (stride < max_n || stride > 65536) fail(kFn, "stride must be in [max hand count, 65536]");

  Mw3HandPermutations out;
  out.stride = stride;
  for (int p = 0; p < kPlayers; ++p) {
    auto& perm = out.perm[size_t(p)];
    perm.resize(size_t(kNumSuitPairs) * size_t(stride));
    const auto& hp = hands[size_t(p)];
    const auto& mp = maps[size_t(p)];
    for (int a = 0; a < 4; ++a) {
      for (int b = a + 1; b < 4; ++b) {
        uint16_t* dst = perm.data() + size_t(suit_pair_id(a, b)) * size_t(stride);
        const auto sigma = suit_swap(a, b);
        for (int i = 0; i < stride; ++i) {
          int j = i;
          if (i < int(hp.size())) {
            const int m = mp[size_t(combo_index(permute_suit(hp[size_t(i)], sigma)))];
            if (m >= 0) j = m;
          }
          dst[size_t(i)] = uint16_t(j);
        }
      }
    }
  }
  return out;
}

Mw3MemoryEstimate estimate_mw3_memory(const spot::MultiwayTree& tree, const std::vector<Card>& root_board,
                                      const std::array<std::vector<Hole>, kPlayers>& hands,
                                      const std::array<std::vector<float>, kPlayers>& weights,
                                      const Mw3LayoutOptions& opts) {
  constexpr const char* kFn = "estimate_mw3_memory";
  if (tree.players() != kPlayers) fail(kFn, "tree must have 3 players");

  Weights3 eff_weights = weights;
  for (int p = 0; p < kPlayers; ++p) {
    if (eff_weights[size_t(p)].empty() && !hands[size_t(p)].empty()) {
      eff_weights[size_t(p)].assign(hands[size_t(p)].size(), 1.0f);
    } else if (eff_weights[size_t(p)].size() != hands[size_t(p)].size()) {
      fail(kFn, "hands/weights size mismatch for player " + std::to_string(p));
    }
  }

  const Street initial = tree.config().initial_street;
  std::array<int64_t, kNumStreets> boards{};
  if (initial == Street::kRiver) {
    if (!root_board.empty()) check_board(kFn, root_board, 5, 5, 5);
    boards = {0, 0, 1};
  } else if (initial == Street::kTurn) {
    if (root_board.empty()) {
      boards = {0, 1, 48};
    } else {
      check_board(kFn, root_board, 4, 4, 4);
      const Maps3 maps = checked_inputs(kFn, hands, eff_weights);
      std::vector<Card> rivers;
      canonical_dealt_3p(root_board, 4, maps, hands, eff_weights, opts.use_isomorphism, rivers);
      boards = {0, 1, int64_t(rivers.size())};
    }
  } else {  // Street::kFlop
    if (root_board.empty()) {
      boards = {1, 49, 49 * 48};
    } else {
      check_board(kFn, root_board, 3, 3, 3);
      const Maps3 maps = checked_inputs(kFn, hands, eff_weights);
      std::vector<Card> turns;
      canonical_dealt_3p(root_board, 3, maps, hands, eff_weights, opts.use_isomorphism, turns);
      boards[0] = 1;
      boards[1] = int64_t(turns.size());
      std::vector<Card> turn_board = root_board;
      turn_board.push_back(kNoCard);
      std::vector<Card> rivers;
      int64_t total_rivers = 0;
      for (Card t : turns) {
        turn_board[3] = t;
        canonical_dealt_3p(turn_board, 3, maps, hands, eff_weights, opts.use_isomorphism, rivers);
        total_rivers += int64_t(rivers.size());
      }
      boards[2] = total_rivers;
    }
  }

  return compute_memory_estimate(tree, hands, boards);
}

Mw3Layout::Mw3Layout(const spot::MultiwayTree& tree, std::vector<Card> root_board,
                     std::array<std::vector<Hole>, kPlayers> hands,
                     std::array<std::vector<float>, kPlayers> weights, Mw3LayoutOptions opts)
    : tree_(&tree), opts_(opts), root_board_(std::move(root_board)), hands_(std::move(hands)) {
  constexpr const char* kFn = "Mw3Layout";

  // ---- Validate inputs ----
  if (tree.players() != kPlayers) fail(kFn, "tree must have 3 players");
  const Street initial = tree.config().initial_street;
  const int s0 = street_index(initial);
  const int sr = street_index(Street::kRiver);

  if (root_board_.size() != size_t(3 + s0)) {
    fail(kFn, "root_board must have " + std::to_string(3 + s0) + " cards for this street");
  }
  CardMask bm = 0;
  for (Card c : root_board_) {
    if (c >= kNumCards || has_card(bm, c)) fail(kFn, "root_board has an invalid or duplicate card");
    bm |= card_bit(c);
  }

  Maps3 maps;
  for (int p = 0; p < kPlayers; ++p) {
    const auto& hp = hands_[size_t(p)];
    if (hp.empty() || hp.size() > size_t(kNumCombos)) fail(kFn, "each player needs 1..1326 hands");
    maps[size_t(p)].fill(-1);
    for (size_t i = 0; i < hp.size(); ++i) {
      const Hole h = hp[i];
      if (h.c1 >= kNumCards || h.c2 >= kNumCards || h.c1 == h.c2)
        fail(kFn, "invalid hole cards for player " + std::to_string(p));
      if (conflicts(h, bm))
        fail(kFn, "player " + std::to_string(p) + " has a hand that overlaps root_board");
      int16_t& slot = maps[size_t(p)][size_t(combo_index(h))];
      if (slot >= 0) fail(kFn, "player " + std::to_string(p) + " has a repeated hand");
      slot = int16_t(i);
    }
    if (weights[size_t(p)].empty()) {
      weights[size_t(p)].assign(hp.size(), 1.0f);
    } else if (weights[size_t(p)].size() != hp.size()) {
      fail(kFn, "weights size must match hands size for player " + std::to_string(p));
    }
  }

  // ---- Strides ----
  max_hands_ = 0;
  for (int p = 0; p < kPlayers; ++p) {
    const int n = int(hands_[size_t(p)].size());
    strategy_stride_[size_t(p)] = int(round_up(size_t(n), kRowAlign / sizeof(float)));
    max_hands_ = std::max(max_hands_, n);
  }

  // ---- Boards and chance outcomes ----
  Mw3BoardInstance root;
  std::copy(root_board_.begin(), root_board_.end(), root.cards.begin());
  root.num_cards = uint8_t(root_board_.size());
  root.parent = -1;
  root.mask = bm;
  boards_[size_t(s0)].push_back(root);

  for (int s = s0; s < sr; ++s) {
    auto& cb = child_begin_[size_t(s)];
    cb.reserve(boards_[size_t(s)].size() + 1);
    outcomes_[size_t(s)].reserve(boards_[size_t(s)].size());
    for (size_t b = 0; b < boards_[size_t(s)].size(); ++b) {
      const Mw3BoardInstance parent = boards_[size_t(s)][b];
      const std::vector<Card> cards(parent.cards.begin(), parent.cards.begin() + parent.num_cards);
      ChanceOutcomes out = next_card_outcomes_impl(cards, maps, hands_, weights, opts_.use_isomorphism,
                                                   int(root_board_.size()));
      cb.push_back(uint32_t(boards_[size_t(s + 1)].size()));
      for (Card c : out.dealt) {
        Mw3BoardInstance child = parent;
        child.cards[child.num_cards++] = c;
        child.parent = int32_t(b);
        child.mask = parent.mask | card_bit(c);
        boards_[size_t(s + 1)].push_back(child);
      }
      outcomes_[size_t(s)].push_back(std::move(out));
    }
    cb.push_back(uint32_t(boards_[size_t(s + 1)].size()));
  }

  // ---- Deduplicate 5-card river boards ----
  {
    std::unordered_map<CardMask, int> index;
    const auto& rb = boards_[size_t(sr)];
    river_unique_.resize(rb.size());
    index.reserve(rb.size());
    for (size_t b = 0; b < rb.size(); ++b) {
      std::array<Card, 5> c = rb[b].cards;
      std::sort(c.begin(), c.end());
      auto [it, inserted] = index.try_emplace(rb[b].mask, int(unique_rivers_.size()));
      if (inserted) unique_rivers_.push_back(c);
      river_unique_[b] = it->second;
    }
  }

  // ---- Arena offsets (regrets region, then cumulative strategy region; board-major per street) ----
  // Laying out [street][board][node][action][hand] keeps all decision nodes of a given board contiguous in DFS
  // order, eliminating inter-thread cache-line false sharing across boards and minimizing TLB misses.
  const size_t n_nodes = tree.size();
  reg_base_.assign(n_nodes, 0);
  cum_base_.assign(n_nodes, 0);
  board_bytes_.assign(n_nodes, 0);

  std::array<size_t, kNumStreets> street_board_bytes{};
  std::vector<size_t> node_bytes(n_nodes, 0);
  for (uint32_t n = 0; n < n_nodes; ++n) {
    const spot::MwNode& node = tree.node(n);
    const int s = street_index(node.street);
    if (s < s0) fail(kFn, "internal: node before initial_street");
    if (node.kind != NodeKind::kDecision) continue;
    const size_t k = size_t(node.num_children);
    const size_t st = size_t(strategy_stride_[size_t(node.player)]);
    const size_t bb = opts_.compressed_16bit ? (kC16HeaderBytes + k * st * sizeof(int16_t)) : (k * st * sizeof(float));
    node_bytes[n] = bb;
    street_board_bytes[size_t(s)] += bb;
  }

  std::array<size_t, kNumStreets> street_cur{};
  size_t reg_cur = 0;
  for (int s = 0; s < kNumStreets; ++s) {
    street_cur[size_t(s)] = reg_cur;
    reg_cur += street_board_bytes[size_t(s)] * boards_[size_t(s)].size();
  }
  for (uint32_t n = 0; n < n_nodes; ++n) {
    const spot::MwNode& node = tree.node(n);
    if (node.kind != NodeKind::kDecision) continue;
    const size_t s = size_t(street_index(node.street));
    reg_base_[n] = street_cur[s];
    board_bytes_[n] = street_board_bytes[s];
    street_cur[s] += node_bytes[n];
  }
  const size_t single_region_bytes = round_up(reg_cur, kArenaPageSize);
  if (opts_.browse_only) {
    regret_region_bytes_ = 0;
    cum_region_offset_ = 0;
    for (uint32_t n = 0; n < n_nodes; ++n) {
      if (tree.node(n).kind == NodeKind::kDecision) {
        cum_base_[n] = reg_base_[n];
        reg_base_[n] = 0;
      }
    }
    cum_region_bytes_ = single_region_bytes;
    arena_bytes_ = cum_region_bytes_;
  } else {
    regret_region_bytes_ = single_region_bytes;
    cum_region_offset_ = regret_region_bytes_;
    for (uint32_t n = 0; n < n_nodes; ++n) {
      if (tree.node(n).kind == NodeKind::kDecision) {
        cum_base_[n] = cum_region_offset_ + reg_base_[n];
      }
    }
    cum_region_bytes_ = regret_region_bytes_;
    arena_bytes_ = cum_region_offset_ + cum_region_bytes_;
  }

  // ---- Hand permutations and memory summary ----
  perms_ = build_hand_permutations_3p(hands_, max_hands_);

  std::array<int64_t, kNumStreets> board_counts{};
  for (int s = 0; s < kNumStreets; ++s) board_counts[size_t(s)] = int64_t(boards_[size_t(s)].size());
  mem_ = compute_memory_estimate(tree, hands_, board_counts);
  const size_t full_arena = opts_.compressed_16bit ? mem_.total_bytes_c16 : mem_.total_bytes_f32;
  (void)full_arena;
  assert(arena_bytes_ == (opts_.browse_only ? (full_arena / 2) : full_arena));
}

}  // namespace gs::mw3
