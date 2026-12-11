// Postflop card buckets for K-card hands (PL8; docs/design/pl8.md §2.3): the seam between the variant game and
// PL9's PLO abstraction tables.
//
// A CardBucketing maps (K hole cards, board) to a bucket per postflop street (slot 0 flop, 1 turn, 2 river; the board
// has 3 + slot cards). A lookup is split in two so the board's work is paid once per deal and street: prepare() fills
// a small opaque BoardState for the board, bucket() maps one hand on it. The variant game keeps one BoardState per
// street in its deal.
//
// Implementations here:
//  * merged_mod_bucketing(K, B): bucket = flush-dead merged id (PL1m, merged_index.hpp) mod B. The placeholder PLO
//    abstraction until PL9: no card-abstraction quality, but the same id space and lookup path as PL9's tables
//    (bucket = table[merged id]), so a blueprint plumbed through it and the microbenchmark see the real index cost.
//    Fingerprint "synthetic:merged:K:F,T,R". K = 4..6.
//  * iso_mod_bucketing(K, B): bucket = the lossless Waugh index of (hand, board) (RoundIndexer({K, 3 + slot})) mod B,
//    the K-card twin of nlhe::Bucketing::synthetic. Fingerprint "synthetic:iso:K:F,T,R". K = 2..6.
//  * holdem_bucketing(b): K = 2 through an nlhe::Bucketing (an MC9 abstraction or the synthetic map): the variant
//    game at K = 2 then buckets exactly as the NLHE game does (pl8.md §5 G5).
// PL9 adds its table-backed implementation in its own files (prepare: MergedBoard + the street's table; bucket: one
// read). Const and thread-safe.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_space.hpp"
#include "mccfr_engine/buckets.hpp"

namespace gs::mccfr::variant {

class CardBucketing {
 public:
  // Per (deal, street) board state; contents are the implementation's (trivially copyable data only).
  struct BoardState {
    alignas(16) unsigned char bytes[128];
  };

  virtual ~CardBucketing() = default;
  virtual int hole_cards() const = 0;
  virtual uint32_t buckets(int slot) const = 0;
  virtual const std::string& fingerprint() const = 0;
  // `board` holds 3 + slot distinct cards.
  virtual void prepare(int slot, const Card* board, BoardState& st) const = 0;
  // A hand of hole_cards() cards, disjoint from the prepared board. < buckets(slot).
  virtual uint32_t bucket(int slot, const HoleCards& h, const BoardState& st) const = 0;

  // Convenience: prepare + bucket.
  uint32_t bucket(int slot, const HoleCards& h, const Card* board) const {
    BoardState st;
    prepare(slot, board, st);
    return bucket(slot, h, st);
  }
  std::array<uint32_t, 3> counts() const { return {buckets(0), buckets(1), buckets(2)}; }
};

// Throws std::invalid_argument for K out of range or a bucket count of 0.
std::shared_ptr<const CardBucketing> merged_mod_bucketing(int k, std::array<uint32_t, 3> buckets);
std::shared_ptr<const CardBucketing> iso_mod_bucketing(int k, std::array<uint32_t, 3> buckets);
std::shared_ptr<const CardBucketing> holdem_bucketing(std::shared_ptr<const nlhe::Bucketing> b);

}  // namespace gs::mccfr::variant
