// Terminal (showdown / fold) evaluation on river boards.
//
// For one (traverser, opponent) pair of hole-card lists, `RiverTerminalIndex`
// precomputes, for every river board, everything that does not depend on reach
// probabilities: hand ranks, rank-sorted opponent order, per-card opponent lists
// and, for each traverser hand, the positions it needs in the prefix-summed
// opponent reach. Evaluating a terminal then reduces to
//   1. gather opponent reach into "concat order" (global rank order, then 52
//      per-card lists, each rank-sorted),
//   2. one exclusive prefix scan over that array,
//   3. a few lookups per traverser hand (inclusion-exclusion over its 2 cards).
// The same formulation runs on CPU (scalar or SIMD lanes across terminals that
// share a board) and on GPU (one threadgroup per board x terminal).
//
// Semantics (opponent reach p over opponent hands j, traverser hand i):
//   showdown: out[i] = payoff * sum_{j compatible with i and board} sign(rank_i - rank_j) * p[j]
//   fold:     out[i] = payoff * sum_{j compatible with i and board} p[j]
// Traverser hands that conflict with the board get 0.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "gpusolver/cards.hpp"

namespace gs {

// Per (board, traverser hand) lookup record; layout shared with the Metal kernels (16 bytes).
struct TravLookup {
  uint16_t g_lt;   // # valid opp hands with rank <  rank_i (position in global segment)
  uint16_t g_le;   // # valid opp hands with rank <= rank_i
  uint16_t c1_lt;  // absolute concat position: first entry of card c1's list with rank >= rank_i
  uint16_t c1_le;  // absolute concat position: first entry of card c1's list with rank >  rank_i
  uint16_t c2_lt;
  uint16_t c2_le;
  uint8_t c1, c2;  // the traverser hand's cards
  uint16_t valid;  // 0 if the hand conflicts with the board
};
static_assert(sizeof(TravLookup) == 16);

inline constexpr int kSegCount = 54;  // [0]=global start(0), [1+c]=card c list start, [53]=end

class RiverTerminalIndex {
 public:
  // `boards`: each entry is 5 distinct cards. Ranks come from OMPEval.
  RiverTerminalIndex(std::vector<Hole> trav, std::vector<Hole> opp, std::vector<std::array<Card, 5>> boards);

  int n_trav() const { return int(trav_.size()); }
  int n_opp() const { return int(opp_.size()); }
  int n_boards() const { return int(boards_.size()); }
  int concat_stride() const { return concat_stride_; }  // 3 * n_opp

  const std::vector<Hole>& trav_holes() const { return trav_; }
  const std::vector<Hole>& opp_holes() const { return opp_; }
  const std::array<Card, 5>& board(int b) const { return boards_[b]; }

  // Number of opponent hands not blocked by board b.
  int n_valid_opp(int b) const { return n_valid_opp_[b]; }
  // Rank of traverser / opponent hand on board b (0 = conflicts with board; higher = stronger).
  uint16_t trav_rank(int b, int i) const { return trav_rank_[size_t(b) * n_trav() + i]; }
  uint16_t opp_rank(int b, int j) const { return opp_rank_[size_t(b) * n_opp() + j]; }

  // Flat arrays (also uploaded to the GPU as-is).
  const std::vector<uint16_t>& concat_order() const { return concat_order_; }  // [board][stride]
  const std::vector<uint16_t>& segments() const { return seg_; }               // [board][kSegCount]
  const std::vector<TravLookup>& lookups() const { return lookup_; }           // [board][n_trav]
  const std::vector<int16_t>& same_hand() const { return same_hand_; }         // [n_trav] opp index or -1
  // Rank-ascending valid traverser hands per board (for the sweep reference): [board][n_trav], first
  // n_valid_trav(b) entries used.
  const std::vector<uint16_t>& trav_sorted() const { return trav_sorted_; }
  int n_valid_trav(int b) const { return n_valid_trav_[b]; }

  // Per-board hand lists: board b's reach rows then hold the opponent hands opp[b] and its output rows the
  // traverser hands trav[b] (positions in the original lists; kNoHand entries are padding), at the same
  // strides. slot_of_opp[b][j] is the row position that holds hand j's reach (its own, or that of a hand
  // which always has the same reach), for every hand j that fits the board. Only the W >= 4 kernels support a
  // compacted index; the rank and trav_sorted tables keep the original numbering.
  static constexpr uint16_t kNoHand = 0xFFFF;
  void compact(const std::vector<std::vector<uint16_t>>& trav, const std::vector<std::vector<uint16_t>>& opp,
               const std::vector<std::vector<uint16_t>>& slot_of_opp);
  bool compacted() const { return !board_same_.empty(); }
  // Row lengths and the same-hand table of board b (n_trav(), n_opp(), same_hand() unless compacted).
  int row_trav(int b) const { return compacted() ? row_trav_[size_t(b)] : n_trav(); }
  int row_opp(int b) const { return compacted() ? row_opp_[size_t(b)] : n_opp(); }
  const int16_t* row_same(int b) const {
    return compacted() ? &board_same_[size_t(b) * trav_.size()] : same_hand_.data();
  }

 private:
  std::vector<Hole> trav_, opp_;
  std::vector<std::array<Card, 5>> boards_;
  int concat_stride_ = 0;
  std::vector<uint16_t> trav_rank_, opp_rank_;
  std::vector<uint16_t> n_valid_opp_, n_valid_trav_;
  std::vector<uint16_t> concat_order_, seg_, trav_sorted_;
  std::vector<TravLookup> lookup_;
  std::vector<int16_t> same_hand_;
  std::vector<int> row_trav_, row_opp_;  // compact(): [board]
  std::vector<int16_t> board_same_;      // compact(): [board][n_trav]
};

// ---------------------------------------------------------------------------
// CPU kernels. `reach` has n_opp entries, `out` has n_trav entries.
// ---------------------------------------------------------------------------

// O(n_trav * n_opp) double-precision reference.
void showdown_naive(const RiverTerminalIndex& ix, int board, const float* reach, float payoff, float* out);
void fold_naive(const RiverTerminalIndex& ix, int board, const float* reach, float payoff, float* out);

// O(n) two-pass rank sweep with per-card running sums in double precision
// (the classic CPU algorithm; postflop-solver-style baseline).
void showdown_sweep_f64(const RiverTerminalIndex& ix, int board, const float* reach, float payoff, float* out);
void fold_bins_f64(const RiverTerminalIndex& ix, int board, const float* reach, float payoff, float* out);

// Prefix-scan formulation, f32, evaluating W terminals of the same board at once
// (SIMD lanes across terminals). W in {1, 4, 8, 16}. reach[w] has n_opp entries, out[w] n_trav entries,
// payoff[w] is terminal w's payoff. Each out[w] may alias reach[w] (in place), for showdowns and folds.
// Allocation-free (per-thread scratch); safe to call concurrently from different threads.
// simd_width: vector width in floats (4, 8 or 16; capped at W), 0 = the build's default (default_simd_width();
// docs/design/multiplatform.md §11.2). Every lane does the same operations at every width, so a terminal's
// results are bitwise identical for any simd_width and any W in {4, 8, 16}, whichever terminals share the call
// (W = 1 is a separate scalar formulation).
template <int W>
void showdown_scan(const RiverTerminalIndex& ix, int board, const float* const* reach, const float* payoff,
                   float* const* out, int simd_width = 0);
template <int W>
void fold_scan(const RiverTerminalIndex& ix, int board, const float* const* reach, const float* payoff,
               float* const* out, int simd_width = 0);

// Raked showdown (docs/design/rake.md): out[w][i] = payoff[w] * (win - lose) + rake[w] * all, where win / lose
// are the compatible opponent reach with lower / higher rank and `all` the whole compatible opponent reach
// (ties included; the fold sum). With payoff = (P/2 - r/2) / N and rake = -r/2 / N this is postflop-solver's
// raked showdown: win (P/2 - r) / N, tie -r/2 / N, lose -P/2 / N. Same aliasing rules as showdown_scan.
template <int W>
void showdown_scan_raked(const RiverTerminalIndex& ix, int board, const float* const* reach, const float* payoff,
                         const float* rake, float* const* out, int simd_width = 0);

// The CPU kernels' SIMD width in floats when none is requested (4, 8 or 16): chosen at compile time from the
// target (GPUSOLVER_SIMD_WIDTH, else the widest vector unit -march / -mcpu enables; multiplatform.md §11.2).
int default_simd_width();

}  // namespace gs
