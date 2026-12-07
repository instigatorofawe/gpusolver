// Waugh-style hand/board isomorphism canonicalizer and lossless indexer (Kevin Waugh, "A Fast and Optimal
// Hand Isomorphism Algorithm", AAAI Workshop on Computer Poker and Imperfect Information, 2013).
//
// gs_poker (docs/design/mc2.md §3): written for E14 as src/canon/canonicalizer.hpp (namespace gs::canon,
// docs/design/e14_canon.md §2), moved here unchanged by MC2 so the preflop / multiway engines and the
// abstraction pipeline can use it without the HU engine; src/canon/canonicalizer.hpp keeps the old names.
//
// Supports arbitrary multi-round specifications (up to kMaxRounds = 4 rounds, e.g., unordered boards
// {3}, {4}, {5}, ordered street runouts {3, 1}, {3, 1, 1}, {4, 1}, or hole+board rounds {2}, {2, 3},
// {3, 2}, {2, 3, 1}, {2, 3, 1, 1}).
//
// Conventions:
//  * Cards follow include/gpusolver/cards.hpp: Card = 4 * rank + suit (rank 0..12 = 2..A,
//    suit 0..3 = c, d, h, s).
//  * Suit permutations follow include/gpusolver/combos.hpp: perm[old_suit] = canonical_suit.
//  * Within each round, canonical cards are sorted descending by Card index (matching spot.cpp).
//  * Two hands are suit-isomorphic (preserving round membership) iff they receive the same
//    canonical representation and the same dense index in [0, total_classes()).
#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <vector>

#include "gpusolver/cards.hpp"

namespace gs {

inline constexpr int kMaxRounds = 4;

// Specification of card counts per round (1..4 rounds, each >= 1, sum <= 52).
struct RoundSpec {
  std::array<uint8_t, kMaxRounds> sizes{};
  uint8_t num_rounds = 0;

  constexpr RoundSpec() = default;
  constexpr RoundSpec(std::initializer_list<uint8_t> list) {
    num_rounds = uint8_t(list.size() > 255 ? 255 : list.size());
    size_t i = 0;
    for (uint8_t n : list) {
      if (i < kMaxRounds) sizes[i] = n;
      ++i;
    }
  }
  constexpr int total_cards() const {
    int sum = 0;
    const int n = num_rounds <= kMaxRounds ? int(num_rounds) : kMaxRounds;
    for (int r = 0; r < n; ++r) sum += sizes[size_t(r)];
    return sum;
  }
};

struct CanonicalResult {
  std::vector<Card> canonical;                  // canonical cards, descending within each round
  std::array<uint8_t, 4> suit_perm{0, 1, 2, 3}; // perm[old_suit] = canonical_suit
  uint64_t index = 0;                           // dense index in [0, total_classes())
  uint32_t multiplicity = 0;                    // |S_4-orbit| = 24 / |stabilizer|
  std::array<uint8_t, 4> interchangeable{0, 1, 2, 3};  // smallest original suit in each suit's class
};

// Precomputed Waugh multi-round canonicalizer and dense indexer for a fixed RoundSpec.
// Thread-safe for concurrent read-only calls after construction.
class RoundIndexer {
 public:
  explicit RoundIndexer(RoundSpec spec);

  const RoundSpec& spec() const { return spec_; }
  int total_cards() const { return total_cards_; }
  uint64_t total_classes() const { return total_classes_; }
  size_t num_configurations() const { return configs_.size(); }

  // Validates cards (count == total_cards, each < 52, no duplicates) and computes canonical form,
  // suit permutation, dense index, orbit multiplicity, and interchangeable-suit classes.
  // Throws std::invalid_argument on invalid input.
  CanonicalResult canonicalize(std::span<const Card> cards) const;

  // Allocation-free fast path returning only the dense index in [0, total_classes()).
  // Validates cards identically to canonicalize(); throws std::invalid_argument on invalid input.
  uint64_t index(std::span<const Card> cards) const;

  // Inverse of canonicalize(): maps a dense index in [0, total_classes()) back to its canonical
  // card sequence (suit_perm is identity). Throws std::out_of_range if index >= total_classes().
  CanonicalResult unindex(uint64_t index) const;

  // Returns all suit permutations tau in S_4 that map `cards` to itself (preserving each round as
  // a set). Always non-empty (at least identity) and of size 24 / multiplicity.
  std::vector<std::array<uint8_t, 4>> stabilizer(std::span<const Card> cards) const;

 private:
  struct Config {
    // Sorted descending per-suit count vectors: counts[suit][round].
    std::array<std::array<uint8_t, kMaxRounds>, 4> counts{};
    uint64_t key = 0;  // packed counts for fast lookup
    uint64_t offset = 0;
    uint64_t size = 0;
    // Domain D(N_s) for each canonical suit s, and per-round mixed-radix strides for suit s.
    std::array<uint64_t, 4> suit_domain{};
    std::array<std::array<uint64_t, kMaxRounds>, 4> round_stride{};
    // Partition of {0, 1, 2, 3} into blocks of equal count vectors.
    uint8_t num_blocks = 0;
    std::array<uint8_t, 4> block_start{};
    std::array<uint8_t, 4> block_len{};
    std::array<uint64_t, 4> block_card{};  // binom(D + len - 1, len)
  };

  RoundSpec spec_;
  int total_cards_ = 0;
  uint64_t total_classes_ = 0;
  std::vector<Config> configs_;  // sorted by `offset`, also small enough for fast lookup
  // Sorted by `key` for O(log C) lookup during canonicalize().
  std::vector<std::pair<uint64_t, uint32_t>> key_to_config_;

  void build_configs();
  const Config& find_config(uint64_t key) const;
};

// Cached standard board indexers (thread-safe singletons).
const RoundIndexer& flop_indexer();             // {3}          -> 1,755 classes
const RoundIndexer& turn_unordered_indexer();   // {4}          -> 16,432 classes
const RoundIndexer& river_unordered_indexer();  // {5}          -> 134,459 classes
const RoundIndexer& turn_ordered_indexer();     // {3, 1}       -> ordered flop | turn
const RoundIndexer& river_ordered_indexer();    // {3, 1, 1}    -> ordered flop | turn | river

// Selects the appropriate cached board indexer for num_cards in {3, 4, 5}.
// Throws std::invalid_argument if num_cards is not 3, 4, or 5.
const RoundIndexer& board_indexer(int num_cards, bool ordered_streets = false);

// Convenience wrappers for 3-, 4-, or 5-card boards.
CanonicalResult canonicalize_board(std::span<const Card> board, bool ordered_streets = false);
CanonicalResult board_from_index(int num_cards, uint64_t index, bool ordered_streets = false);
std::vector<std::array<uint8_t, 4>> board_stabilizer(std::span<const Card> board,
                                                     bool ordered_streets = false);
std::array<uint8_t, 4> board_interchangeable_suits(std::span<const Card> board,
                                                   bool ordered_streets = false);

// Hold'em hand indexers: the seat's own hole cards (round 0) and the board as one set (round 1), the
// imperfect-recall indices of preflop_scope.md §5.1. The same for any number of players. Classes (Burnside
// counts, tests/test_poker_core.cpp): 169 / 1,286,792 / 13,960,050 / 123,156,254. Index layout: cards
// [hole0, hole1, board...]; the preflop index is not the 13x13 grid index of hand_classes.hpp (same
// partition of the 1,326 combos, different numbering).
const RoundIndexer& preflop_hand_indexer();  // {2}
const RoundIndexer& flop_hand_indexer();     // {2, 3}
const RoundIndexer& turn_hand_indexer();     // {2, 4}
const RoundIndexer& river_hand_indexer();    // {2, 5}
// Selects by board size 0, 3, 4 or 5; throws std::invalid_argument otherwise.
const RoundIndexer& hand_indexer(int board_cards);

}  // namespace gs
