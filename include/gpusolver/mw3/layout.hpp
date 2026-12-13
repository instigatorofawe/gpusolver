// 3-way template x board instantiation, suit isomorphism, and arena layout (exact 3-way postflop engine).
//
// Mirrors TreeLayout (include/gpusolver/tree_layout.hpp) for gs::spot::MultiwayTree with 3 seats:
//   * Decision nodes store kRegret and kCumStrategy in the arena: [street][board][node][action][hand_padded(actor)].
//   * Suit isomorphism checks that a suit transposition preserves the root board, fixes dealt cards, and maps
//     ALL THREE players' (hands[p], weights[p]) to themselves.
//   * Also provides Phase 0 memory estimation for f32 and hypothetical c16 (16-bit) storage without allocating.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "gpusolver/arena.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/mw3/terminal.hpp"
#include "spot/multiway_tree.hpp"

namespace gs::mw3 {

struct Mw3LayoutOptions {
  bool use_isomorphism = true;
  bool compressed_16bit = false;  // c16: int16_t regrets & uint16_t cum_strategy with per-instance float scale
  bool browse_only = false;       // allocate cumulative strategy region only (regret_region_bytes = 0)
};

// Block-floating-point header at the start of each c16 decision instance (node, board) in the arena.
// Followed immediately by num_actions * strategy_stride(actor) int16_t (regrets) or uint16_t (cum_strategy).
inline constexpr size_t kC16HeaderBytes = 16;  // float scale + 12 bytes padding for 16-byte SIMD alignment

struct Mw3MemoryEstimate {
  std::array<int64_t, kNumStreets> boards{};     // instantiated boards per street
  std::array<int64_t, kNumStreets> decisions{};  // template decision nodes per street
  std::array<int64_t, kNumStreets> actions{};    // template decision actions per street
  int64_t template_nodes = 0;
  int64_t decision_instances = 0;  // sum over streets of decisions[s] * boards[s]
  int64_t terminal_instances = 0;  // fold + showdown instances
  std::array<int, kPlayers> strategy_stride{};
  size_t regret_bytes_f32 = 0;
  size_t cum_bytes_f32 = 0;
  size_t total_bytes_f32 = 0;  // regret + cum (page-rounded arena bytes)
  size_t total_bytes_c16 = 0;  // projected 16-bit storage (2 bytes/elem + 4B scale per row)
};

// Fast memory estimate without building board instances or allocating an arena.
// If `use_isomorphism` is true and `root_board` is given, computes exact isomorphic board counts on that board.
Mw3MemoryEstimate estimate_mw3_memory(const spot::MultiwayTree& tree, const std::vector<Card>& root_board,
                                      const std::array<std::vector<Hole>, kPlayers>& hands,
                                      const std::array<std::vector<float>, kPlayers>& weights,
                                      const Mw3LayoutOptions& opts = {});

// 3-player suit permutations for the 6 unordered suit pairs (same numbering as gs::suit_pair_id).
struct Mw3HandPermutations {
  int stride = 0;
  std::array<std::vector<uint16_t>, kPlayers> perm;  // [p][pair * stride + i]
  const uint16_t* get(int player, int perm_id) const {
    return perm[size_t(player)].data() + size_t(perm_id) * size_t(stride);
  }
};

// 3-player chance outcomes at a board (mirroring gs::next_card_outcomes, requiring all 3 players' symmetry).
ChanceOutcomes next_card_outcomes_3p(const std::vector<Card>& board,
                                     const std::array<std::vector<Hole>, kPlayers>& hands,
                                     const std::array<std::vector<float>, kPlayers>& weights, bool use_isomorphism,
                                     int root_board_size);

Mw3HandPermutations build_hand_permutations_3p(const std::array<std::vector<Hole>, kPlayers>& hands, int stride = 0);

struct Mw3BoardInstance {
  std::array<Card, 5> cards{kNoCard, kNoCard, kNoCard, kNoCard, kNoCard};
  uint8_t num_cards = 0;
  int32_t parent = -1;  // board index on the previous street (-1 on initial street)
  CardMask mask = 0;
};

class Mw3Layout {
 public:
  Mw3Layout(const spot::MultiwayTree& tree, std::vector<Card> root_board,
            std::array<std::vector<Hole>, kPlayers> hands, std::array<std::vector<float>, kPlayers> weights,
            Mw3LayoutOptions opts = {});

  const spot::MultiwayTree& tree() const { return *tree_; }
  const Mw3LayoutOptions& options() const { return opts_; }
  bool compressed_16bit() const { return opts_.compressed_16bit; }
  const std::vector<Card>& root_board() const { return root_board_; }
  const std::array<std::vector<Hole>, kPlayers>& hands() const { return hands_; }
  int num_hands(int p) const { return int(hands_[size_t(p)].size()); }
  int strategy_stride(int p) const { return strategy_stride_[size_t(p)]; }
  int max_hands() const { return max_hands_; }

  // ---- Boards ----
  int num_boards(Street s) const { return int(boards_[street_index(s)].size()); }
  const Mw3BoardInstance& board(Street s, int b) const { return boards_[street_index(s)][size_t(b)]; }
  int parent_board(Street s, int b) const { return boards_[street_index(s)][size_t(b)].parent; }
  std::pair<int, int> child_boards(Street s, int b) const {
    const auto& cb = child_begin_[street_index(s)];
    return {int(cb[size_t(b)]), int(cb[size_t(b + 1)])};
  }
  const ChanceOutcomes& outcomes(Street s, int b) const { return outcomes_[street_index(s)][size_t(b)]; }

  // Unique 5-card river boards (first-appearance order) and per-river-instance lookup.
  const std::vector<std::array<Card, 5>>& unique_river_boards() const { return unique_rivers_; }
  int river_unique_index(int river_board) const { return river_unique_[size_t(river_board)]; }

  // ---- Arena offsets (f32 or c16 regrets + cumulative strategy) ----
  size_t arena_bytes() const { return arena_bytes_; }
  size_t regret_region_bytes() const { return regret_region_bytes_; }
  size_t cum_region_offset() const { return cum_region_offset_; }
  size_t cum_region_bytes() const { return cum_region_bytes_; }

  // Byte offset of decision instance (node, board) in the arena.
  // f32 layout: [action][hand_padded(actor)] floats (row stride = strategy_stride(actor) floats).
  // c16 layout: 16-byte header (float scale at byte 0) + [action][hand_padded(actor)] int16_t / uint16_t.
  size_t regret_offset(uint32_t node, int board) const {
    return reg_base_[node] + size_t(board) * board_bytes_[node];
  }
  size_t cum_offset(uint32_t node, int board) const {
    return cum_base_[node] + size_t(board) * board_bytes_[node];
  }

  const Mw3MemoryEstimate& memory() const { return mem_; }
  const Mw3HandPermutations& hand_permutations() const { return perms_; }

 private:
  const spot::MultiwayTree* tree_;
  Mw3LayoutOptions opts_;
  std::vector<Card> root_board_;
  std::array<std::vector<Hole>, kPlayers> hands_;
  std::array<int, kPlayers> strategy_stride_{};
  int max_hands_ = 0;

  std::array<std::vector<Mw3BoardInstance>, kNumStreets> boards_;
  std::array<std::vector<uint32_t>, kNumStreets> child_begin_;
  std::array<std::vector<ChanceOutcomes>, kNumStreets> outcomes_;
  std::vector<std::array<Card, 5>> unique_rivers_;
  std::vector<int> river_unique_;

  std::vector<size_t> reg_base_;
  std::vector<size_t> cum_base_;
  std::vector<size_t> board_bytes_;
  size_t regret_region_bytes_ = 0;
  size_t cum_region_offset_ = 0;
  size_t cum_region_bytes_ = 0;
  size_t arena_bytes_ = 0;

  Mw3MemoryEstimate mem_;
  Mw3HandPermutations perms_;
};

}  // namespace gs::mw3
