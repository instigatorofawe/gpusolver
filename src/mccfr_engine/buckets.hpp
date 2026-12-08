// Postflop card buckets of a blueprint (MC10; docs/design/mc10.md §2, preflop_scope.md §5.2, mccfr.md §6).
//
// A Bucketing maps (hole cards, board) to a bucket per postflop street. Two kinds:
//  * an MC9 abstraction (gs.abs/1, gs::cardabs::Abstraction), loaded by fingerprint: the product;
//  * a synthetic map for tests and bring-up without a 277 MB file: bucket = Waugh hand index mod B per street
//    (suit-isomorphism invariant like the real tables, cheap, no card abstraction quality). Its fingerprint is
//    "synthetic:mod:<flop>,<turn>,<river>" (bucket counts), so a blueprint trained on it reopens without a file.
// Streets are slots 0 flop, 1 turn, 2 river; a board has 3 + slot cards. Const and thread-safe.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_indexer.hpp"

namespace gs::mccfr::nlhe {

class Bucketing {
 public:
  Bucketing() = default;
  explicit Bucketing(std::shared_ptr<const cardabs::Abstraction> abs);
  static Bucketing synthetic(std::array<uint32_t, 3> buckets);

  // "synthetic:mod:F,T,R" -> the counts; false for anything else.
  static bool parse_synthetic(const std::string& fingerprint, std::array<uint32_t, 3>& out);
  static std::string synthetic_fingerprint(std::array<uint32_t, 3> buckets);
  // Loads the abstraction `fingerprint` ("sha256:<hex>" or a synthetic one): from `file_hint` when it names an
  // existing file (its fingerprint must match), else from `dir`'s content-addressed file, else from the
  // default cache (gs::cardabs::default_cache_dir). Throws std::runtime_error ("abstraction file not found: ...")
  // or cardabs::FormatError.
  static Bucketing load(const std::string& fingerprint, const std::string& file_hint = {},
                        const std::filesystem::path& dir = {});

  bool empty() const { return fingerprint_.empty(); }
  bool is_synthetic() const { return !abs_ && !empty(); }
  const std::string& fingerprint() const { return fingerprint_; }
  uint32_t buckets(int slot) const { return counts_[size_t(slot)]; }
  const std::array<uint32_t, 3>& counts() const { return counts_; }
  const cardabs::Abstraction* abstraction() const { return abs_.get(); }
  std::string file_name() const;  // "<hex>.gsabs" ("" for synthetic)
  uint64_t table_bytes() const {   // memory of the bucket tables (0 for synthetic)
    uint64_t b = 0;
    if (abs_)
      for (const auto st : cardabs::kStreets) b += 2 * abs_->num_classes(st);
    return b;
  }

  // Bucket of a hole pair on the first 3 + slot cards of `board` (distinct cards).
  uint16_t bucket(int slot, Hole h, const Card* board) const {
    Card c[7] = {h.c1, h.c2};
    const int n = 3 + slot;
    for (int i = 0; i < n; ++i) c[2 + i] = board[i];
    const uint64_t idx = indexer_[size_t(slot)]->index(std::span<const Card>(c, size_t(n + 2)));
    if (abs_) return table_[size_t(slot)][idx];
    return uint16_t(idx % counts_[size_t(slot)]);
  }
  // out[combo] (1,326) on a 3-5 card board: the bucket, or cardabs::kNoBucket for combos on the board.
  void board_buckets(std::span<const Card> board, std::span<uint16_t> out) const;

 private:
  std::shared_ptr<const cardabs::Abstraction> abs_;
  std::array<const uint16_t*, 3> table_{};
  std::array<const RoundIndexer*, 3> indexer_{};
  std::array<uint32_t, 3> counts_{};
  std::string fingerprint_;
};

}  // namespace gs::mccfr::nlhe
