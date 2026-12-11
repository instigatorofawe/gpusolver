// Flush-dead merged (hand, board) index for Omaha (gs_poker; package PL1m, docs/design/pl1m.md, plo_scope.md
// §5.1). The id space is named "merged" (plo.md §3.6).
//
// A suit is live on an n-card board if its board count is at least n - 2 (a flush in it is still possible by
// the river); otherwise dead. The merged class of a K-card hand on a board: the board keeps its lossless class
// (board_indexer(n), hand_indexer.hpp); each hole card in a dead suit keeps only its rank; hole cards in live
// suits keep their suits; then the board's stabilizer (permutations of live suits with identical board ranks)
// is factored out. A coarsening of the lossless RoundIndexer({K, n}) class. PLO4 totals: flop 150,111,949,
// turn 338,747,110, river 831,758,499.
//
// Ids are board-major: id = board_offset(board class) + local, local in [0, classes_on_board(board class)).
// The order inside a board (pl1m.md §4: configurations, then Waugh-style multiset ranks of the live suits'
// colex subsets, then the dead rank multiset) is part of the contract and pinned by a test.
//
// Thread-safety: every const member is safe to call concurrently. MergedBoard::local / index / rank_live do
// not allocate; prepare() and MergedIndexer::index do not allocate either; unindex allocates (the board vector).
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_space.hpp"

namespace gs {

namespace detail {
struct MergedSig;  // per-signature tables (merged_index.cpp)
}

// The live threshold: a suit is live on a board of `board_cards` cards iff its board count >= this.
constexpr int merged_live_min(int board_cards) { return board_cards - 2; }

// unindex() result: the canonical board (board_indexer(n).unindex order) and a representative hand.
struct MergedClass {
  std::vector<Card> board;
  HoleCards hole;
  uint64_t board_class = 0;
  uint32_t local = 0;
};

class MergedIndexer;

// A board prepared for lookups: its class, its id range and a per-card code table. Cheap to copy (about
// 80 bytes); valid while the MergedIndexer that made it lives.
class MergedBoard {
 public:
  uint64_t board_class() const { return board_class_; }
  uint64_t offset() const { return offset_; }  // first merged id of the board
  uint32_t size() const { return size_; }      // classes on this board
  CardMask board_mask() const { return board_mask_; }
  int hole_cards() const { return k_; }

  // Local id of a hand of hole_cards() distinct cards (< 52) disjoint from the board. Checked in every build
  // (a compare per card): std::invalid_argument otherwise, and on a default-constructed MergedBoard.
  uint32_t local(const HoleCards& h) const;
  uint64_t index(const HoleCards& h) const { return offset_ + local(h); }

  // Local ids of every hand disjoint from the board, in ascending colex hand order (HandSpace::for_each_live);
  // out.size() must be C(52 - n, K) (throws std::invalid_argument otherwise, and on a default-constructed board).
  void rank_live(std::span<uint32_t> out) const;

 private:
  friend class MergedIndexer;
  const detail::MergedSig* sig_ = nullptr;
  uint64_t board_class_ = 0;
  uint64_t offset_ = 0;
  uint32_t size_ = 0;
  CardMask board_mask_ = 0;
  int k_ = 0;
  // Per card: bit 7 set = dead suit, low 4 bits the rank; else bits 4..5 the slot, low 4 bits the rank
  // compressed to the slot's free ranks.
  std::array<uint8_t, kNumCards> code_{};
};

class MergedIndexer {
 public:
  // hole_cards 4..6, board_cards 3..5; throws std::invalid_argument otherwise. Walks every board class once
  // (PLO4 river: 134,459); prefer merged_indexer() for a cached instance.
  MergedIndexer(int hole_cards, int board_cards);
  ~MergedIndexer();
  MergedIndexer(const MergedIndexer&) = delete;
  MergedIndexer& operator=(const MergedIndexer&) = delete;

  static constexpr std::string_view id_space() { return "merged"; }
  int hole_cards() const { return k_; }
  int board_cards() const { return n_; }
  uint64_t total_classes() const { return offsets_.back(); }
  uint64_t board_classes() const { return offsets_.size() - 1; }
  uint64_t board_offset(uint64_t board_class) const { return offsets_.at(board_class); }
  uint32_t classes_on_board(uint64_t board_class) const {
    return uint32_t(offsets_.at(board_class + 1) - offsets_.at(board_class));
  }
  size_t num_signatures() const { return sigs_.size(); }

  // Validates the board (board_cards() distinct cards < 52; std::invalid_argument otherwise).
  MergedBoard prepare(std::span<const Card> board) const;

  // From scratch: validates both (K distinct hole cards, disjoint from the board).
  uint64_t index(std::span<const Card> hole, std::span<const Card> board) const;

  // Inverse: std::out_of_range if id >= total_classes(). index(r.hole, r.board) == id.
  MergedClass unindex(uint64_t id) const;

 private:
  int k_ = 0;
  int n_ = 0;
  std::vector<uint64_t> offsets_;   // board classes + 1
  std::vector<uint32_t> sig_of_;    // per board class
  std::vector<std::unique_ptr<detail::MergedSig>> sigs_;

  void fill_board(std::span<const Card> board, uint64_t board_class, MergedBoard& out) const;
};

// Cached instances, built on first use (thread-safe). hole_cards 4..6, board_cards 3..5.
const MergedIndexer& merged_indexer(int hole_cards, int board_cards);

}  // namespace gs
