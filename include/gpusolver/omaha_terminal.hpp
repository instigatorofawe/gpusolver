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
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_set.hpp"

namespace gs {

class ThreadPool;

// Bin ids of the proper non-empty card subsets of both players' hands, shared by the two lists (pl4.md §2.2).
class SubsetIndex {
 public:
  // Both sets must have the same k (2..6). Throws std::invalid_argument otherwise.
  SubsetIndex(const HandSet& h0, const HandSet& h1);

  int k() const { return k_; }
  int per_hand() const { return m_; }               // M = 2^K - 2 ids per hand
  uint32_t num_bins() const { return num_bins_; }   // 1 + distinct subsets; bin 0 is the zero bin
  // Hand i of player p: M bin ids, the K singletons first, then the C(K, 2) pairs, ..., the (K-1)-subsets;
  // subsets of one size in lexicographic order of their positions in the hand. Entry m has sign (-1)^|S|.
  const uint32_t* ids(int p, int i) const { return ids_[p].data() + size_t(i) * size_t(m_); }
  // Opponent position of the same hand as traverser hand i, or -1.
  int32_t same_hand(int trav, int i) const { return same_[trav][size_t(i)]; }
  CardMask bin_mask(uint32_t bin) const { return bin_mask_[bin]; }  // the subset of a bin (0 for bin 0)
  size_t memory_bytes() const;
  // num_bins() of SubsetIndex(h0, h1) without building it (a bitmap over the global subset slots; pl4.md
  // §11.5).
  static uint32_t count_bins(const HandSet& h0, const HandSet& h1);

 private:
  int k_ = 0, m_ = 0;
  uint32_t num_bins_ = 1;
  std::array<std::vector<uint32_t>, 2> ids_;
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

 private:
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
  size_t bytes() const;
};

// out[i] = payoff x (opponent reach compatible with hand i and the board): every street. Traverser hands touching
// `board` get 0. `reach` has hands(1 - trav).size() entries, `out` hands(trav).size(); they must not alias.
void k_fold(const SubsetIndex& ix, const HandSet& trav_hands, const HandSet& opp_hands, int trav, CardMask board,
            const float* reach, double payoff, float* out, TerminalScratch& scratch);

// River showdown on board `b` of `ranks`: out[i] = payoff x (win - lose) + rake_pay x all, with win / lose / all
// the compatible opponent reach with a lower / higher / any rank (rake.md's raked showdown; rake_pay = 0 for
// unraked trees). Traverser hands touching the board get 0. Same aliasing rule as k_fold.
void k_showdown(const SubsetIndex& ix, const OmahaRiverRanks& ranks, int trav, int b, const float* reach,
                double payoff, double rake_pay, float* out, TerminalScratch& scratch);

}  // namespace gs
