// Terminal (fold / showdown) evaluation for K-card hands (PLO package PL4, docs/design/pl4.md §2.2-§2.4; the
// card-removal formula of plo_scope.md §3.3).
//
// For a traverser hand H of K cards the opponent reach compatible with H is, by inclusion-exclusion over the
// cards of H,
//
//   sum over S subset of H of (-1)^|S| W(S),   W(S) = opponent reach over hands containing S, W({}) = total,
//
// whose last term W(H) is the opponent's identical hand. The kernels accumulate W(S) for every proper non-empty
// subset into f64 bins (SubsetIndex numbers them) and answer each traverser hand with 2^K - 2 gathers. A
// showdown sweeps the board's rank groups (OmahaRiverRanks: a u8 group per hand, at most 136 on any river)
// in ascending order after an O(n) counting sort, querying "rank < r" before adding a group's opponent hands
// and "rank <= r" after: win - lose = lt + le - all, in which the identical hand (always a tie) cancels.
//
// K = 2 with the hold'em rule is hold'em's fold_bins_f64 / showdown sweep (the PV1 regression); K = 4..6 with
// the Omaha rule is PLO4 / PLO5 / PLO6. Every sum is f64 in a fixed order (opponent index order within a
// group, groups ascending); each output rounds once to f32. Results do not depend on the caller's thread.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_set.hpp"

namespace gs {

class ThreadPool;

// Bin ids of the proper non-empty card subsets of both players' hands, shared by the two lists (pl4.md §2.2).
class SubsetIndex {
 public:
  // Both sets must have the same k (2..6). Throws std::invalid_argument otherwise. `with_ids16`: also build the u16
  // ids for k <= 4 (k_terminals needs them; OmahaSolver builds them only with batched terminals).
  SubsetIndex(const HandSet& h0, const HandSet& h1, bool with_ids16 = true);

  int k() const { return k_; }
  int per_hand() const { return m_; }               // M = 2^K - 2 ids per hand
  uint32_t num_bins() const { return num_bins_; }   // 1 + distinct subsets; bin 0 is the zero bin
  // Hand i of player p: M bin ids, the K singletons first, then the C(K, 2) pairs, ..., the (K-1)-subsets;
  // subsets of one size in lexicographic order of their positions in the hand. Entry m has sign (-1)^|S|.
  const uint32_t* ids(int p, int i) const { return ids_[p].data() + size_t(i) * size_t(m_); }
  // PL4k (docs/design/pl4k.md §2.2): the same ids as u16 for k <= 4 (every subset of up to 3 of 52 cards has a
  // bin below 23,479) when built with_ids16, else null. ids() stays the u32 list.
  bool has_ids16() const { return has16_; }
  const uint16_t* ids16(int p, int i) const { return has16_ ? ids16_[p].data() + size_t(i) * size_t(m_) : nullptr; }
  // Opponent position of the same hand as traverser hand i, or -1.
  int32_t same_hand(int trav, int i) const { return same_[trav][size_t(i)]; }
  CardMask bin_mask(uint32_t bin) const { return bin_mask_[bin]; }  // the subset of a bin (0 for bin 0)
  size_t memory_bytes() const;
  // num_bins() of SubsetIndex(h0, h1) without building it (a bitmap over the global subset slots; pl4.md
  // §11.5).
  static uint32_t count_bins(const HandSet& h0, const HandSet& h1);
  // PL4k: a process-unique number of this object (keys TerminalScratch's showdown-order cache).
  uint64_t serial() const { return serial_; }

 private:
  uint64_t serial_ = 0;
  int k_ = 0, m_ = 0;
  uint32_t num_bins_ = 1;
  bool has16_ = false;
  std::array<std::vector<uint32_t>, 2> ids_;
  std::array<std::vector<uint16_t>, 2> ids16_;
  std::array<std::vector<int32_t>, 2> same_;
  std::vector<CardMask> bin_mask_;
};

// Rank groups of both players' hands on a list of river boards (pl4.md §2.3).
class OmahaRiverRanks {
 public:
  static constexpr uint8_t kBlocked = 0xFF;  // the hand touches the board

  // exactly_two: the Omaha rule (two hole cards and three board cards); false: hold'em (k = 2 only). The
  // boards' groups are built in parallel on `pool` when given. Throws std::invalid_argument on k = 2..6
  // mismatches (hold'em needs k = 2) and std::runtime_error if a board has more than 255 distinct ranks.
  OmahaRiverRanks(bool exactly_two, const HandSet& h0, const HandSet& h1, std::vector<std::array<Card, 5>> boards,
                  ThreadPool* pool = nullptr);

  int num_boards() const { return int(boards_.size()); }
  int num_hands(int p) const { return int(n_[p]); }
  const std::array<Card, 5>& board(int b) const { return boards_[size_t(b)]; }
  CardMask board_mask(int b) const { return masks_[size_t(b)]; }
  int num_groups(int b) const { return groups_n_[size_t(b)]; }
  // Group of every hand of player p on board b (n_p entries; kBlocked for hands touching the board). Groups
  // number the distinct ranks of both players' hands on the board ascending, so they compare across players.
  const uint8_t* groups(int p, int b) const { return group_[p].data() + size_t(b) * n_[p]; }
  HandRank group_rank(int b, int g) const { return rank_[size_t(b) * 256 + size_t(g)]; }
  size_t memory_bytes() const;
  // PL4k: a process-unique number of this object (keys TerminalScratch's showdown-order cache).
  uint64_t serial() const { return serial_; }

  // PL10: recomputes board slot `b` (0 <= b < num_boards()) in place for `board5` with zero heap reallocations
  // (caller owns a single-board OmahaRiverRanks per worker for O(n_hands) streaming ranks). Bumps serial_ so
  // TerminalScratch::order invalidates.
  void reset_board(int b, bool exactly_two, const HandSet& h0, const HandSet& h1, std::array<Card, 5> board5);

 private:
  uint64_t serial_ = 0;
  std::vector<std::array<Card, 5>> boards_;
  std::vector<CardMask> masks_;
  std::array<size_t, 2> n_{};
  std::array<std::vector<uint8_t>, 2> group_;  // [p][board][hand]
  std::vector<uint16_t> groups_n_;
  std::vector<HandRank> rank_;  // [board][256]
};

// Per-thread scratch of the kernels; grows on first use (reserve it up front to keep hot loops allocation-free).
struct TerminalScratch {
  std::vector<double> bins, run, all, lt;
  std::vector<uint32_t> ord_t, ord_o;
  void reserve(uint32_t num_bins, int n_trav, int n_opp);

  // PL4k, k_terminals (docs/design/pl4k.md §2.5): lane bins (lanes x num_bins), per-hand f64 rows of the showdown
  // lanes (sd_lanes x n_trav, rank-group order), and the cached showdown order of one river board.
  struct Order {
    uint64_t serial = 0, index_serial = 0;  // OmahaRiverRanks / SubsetIndex serial() of the cache (0: none)
    int board = -1;
    bool copied = false;  // ids16 / ids32 hold the ids (copy_ids when built)
    std::array<std::vector<uint32_t>, 2> pos;     // [p]: p's live hands in group order (positions)
    std::array<std::vector<uint16_t>, 2> ids16;   // [p]: their subset ids in that order (u16 indexes)
    std::array<std::vector<uint32_t>, 2> ids32;   // [p]: same, u32 (when the index has no u16 ids)
    std::array<std::array<uint32_t, 257>, 2> bounds{};  // [p][g]: first position of group g
  };
  std::vector<double> lbins, lall, llt;
  Order order;
  int lanes = 0, sd_lanes = 0;  // reserved lane counts (0: not reserved; k_terminals reserves 4 / 4 then)
  // Whether the showdown order holds its own copy of the subset ids (sequential reads, M x 2-4 B per hand more) or
  // reads the index's lists through the order's positions (prefetched; shared by every worker, so it stays in a
  // shared cache: OmahaSolver's choice, pl4k.md §8). Set before reserving.
  bool copy_ids = false;
  // Sizes everything k_terminals needs for up to `lanes` reach rows per pass and `sd_lanes` showdown rows, lists of
  // up to n_trav / n_opp hands, and (with `showdowns`) one board's showdown order of both players.
  void reserve_batch(const SubsetIndex& ix, int max_hands0, int max_hands1, int lanes, int sd_lanes,
                     bool showdowns);
  // reserve_batch's bytes without the objects (OmahaSolver::estimate_memory).
  static size_t batch_bytes(uint32_t num_bins, int k, int max_hands0, int max_hands1, int lanes, int sd_lanes,
                            bool showdowns, bool copy_ids = false);
  size_t bytes() const;
};

// PL4k: lane cap of k_terminals by cards per hand (pl4k.md §3.1): 4 for k <= 4 (at most 23,478 bins: 4 lanes of
// f64 bins fit in 0.75 MB), 2 for PLO5 / PLO6. Results never depend on it.
int terminal_lane_cap(int k);

// out[i] = payoff x (opponent reach compatible with hand i and the board): every street. Traverser hands touching
// `board` get 0. `reach` has hands(1 - trav).size() entries, `out` hands(trav).size(); they must not alias.
void k_fold(const SubsetIndex& ix, const HandSet& trav_hands, const HandSet& opp_hands, int trav, CardMask board,
            const float* reach, double payoff, float* out, TerminalScratch& scratch);

// River showdown on board `b` of `ranks`: out[i] = payoff x (win - lose) + rake_pay x all, with win / lose / all
// the compatible opponent reach with a lower / higher / any rank (rake.md's raked showdown; rake_pay = 0 for
// unraked trees). Traverser hands touching the board get 0. Same aliasing rule as k_fold.
void k_showdown(const SubsetIndex& ix, const OmahaRiverRanks& ranks, int trav, int b, const float* reach,
                double payoff, double rake_pay, float* out, TerminalScratch& scratch);

// PL4k (docs/design/pl4k.md §2.4): one terminal of a batch.
struct TerminalTask {
  const float* reach = nullptr;  // opponent reach (n_opp floats); tasks may share one row
  float* out = nullptr;          // traverser output (n_trav floats); must not alias any reach of the batch
  double payoff = 0;             // the terminal's payoff / N (as k_fold / k_showdown)
  double rake_pay = 0;           // showdowns of raked trees
  bool showdown = false;
};

// Evaluates a batch of terminals of one board for traverser `trav`: folds on `board` (the street's board mask),
// showdowns on river board `b` of `ranks` (whose mask is `board`; ranks may be null for a batch of folds). Every
// task's output is bitwise what k_fold / k_showdown write for that task alone (pl4k.md §2.1): tasks sharing a
// reach row share their passes, distinct rows run side by side in lanes of f64 bins, and showdowns sweep the
// board's cached showdown order. Throws std::invalid_argument on a showdown without ranks, and for k <= 4 on an
// index without u16 ids. More than 64 tasks run as consecutive calls of at most 64.
void k_terminals(const SubsetIndex& ix, const HandSet& trav_hands, const HandSet& opp_hands,
                 const OmahaRiverRanks* ranks, int trav, int b, CardMask board, std::span<const TerminalTask> tasks,
                 TerminalScratch& scratch);

}  // namespace gs
