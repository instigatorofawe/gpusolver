// The MCCFR game variant (PL8; docs/design/pl8.md §2.1, plo_scope.md §4.1.1, plo.md §2, §3.6).
//
// GameVariant is what the variant game (variant_game.hpp) needs to know about the cards: the variant (hole-card
// count K and the showdown rule, gs::VariantInfo), the betting limit (the tree already carries it; recorded here so a
// game states what it plays) and the preflop class count. PreflopClasses maps a K-card hand to its preflop class:
//
//  * Omaha (plo4 / plo5 / plo6): the lossless suit-isomorphism class, numbered as plo.md §3.6 pins it: the dense
//    index of the Waugh indexer RoundIndexer({K}) (hand_indexer.hpp). 16,432 / 134,459 / 962,988 classes. PLO4 and
//    PLO5 look the class up in a table indexed by the colex hand id (hand_space.hpp; 270,725 u16 = 541 KB and
//    2,598,960 u32 = 10.4 MB, built on first use); PLO6 asks the indexer (a table would be 81 MB).
//  * Hold'em (nlhe): the 169 classes in the 13x13 grid order of hand_classes.hpp (hand_class_of), which the NLHE
//    game uses, so the variant game at K = 2 numbers its infosets exactly as the NLHE game does (pl8.md §5 G5). The
//    partition is the Waugh one; only the numbering differs.
//
// Hand ids (the index of a per-seat weight vector): the combo index (combos.hpp, 1,326) for hold'em, the colex index
// (hand_space.hpp, C(52, K)) for Omaha.
//
// Thread-safe: preflop_classes() builds each variant's tables once (static local) and they are immutable.
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/variant.hpp"

namespace gs::mccfr::variant {

struct GameVariant {
  Variant variant = Variant::kNlhe;
  int hole_cards = 2;
  bool exactly_two = false;
  BetLimit limit = BetLimit::kNoLimit;
  uint32_t preflop_classes = 169;

  bool omaha() const { return exactly_two; }
  // The variant's defaults from gs::VariantInfo and its class count.
  static GameVariant of(Variant v, BetLimit limit);
  static GameVariant of(Variant v) { return of(v, variant_info(v).default_limit); }
};

// Preflop class counts (Burnside over S4; plo_scope.md §3.1).
constexpr uint32_t preflop_class_count(Variant v) {
  switch (v) {
    case Variant::kNlhe: return 169;
    case Variant::kPlo4: return 16432;
    case Variant::kPlo5: return 134459;
    case Variant::kPlo6: return 962988;
  }
  return 0;
}

// Hands per variant: the length of a dense per-hand weight vector (hand ids above).
constexpr uint32_t hand_count(Variant v) { return v == Variant::kNlhe ? uint32_t(kNumCombos) : binom52(52, hole_cards(v)); }

class PreflopClasses {
 public:
  explicit PreflopClasses(Variant v);

  Variant variant() const { return v_; }
  int hole_cards() const { return k_; }
  uint32_t count() const { return count_; }

  // The class of a hand of K ascending cards (HoleCards). Hold'em: hand_class_of.
  uint32_t of(const HoleCards& h) const {
    if (v_ == Variant::kNlhe) return uint32_t(hand_class_of(Hole{h.c[1], h.c[0]}));
    if (!table16_.empty()) return table16_[colex_index(h)];
    if (!table32_.empty()) return table32_[colex_index(h)];
    return uint32_t(indexer_->index(h.cards()));
  }
  // The class of a hand id (combo index for hold'em, colex index for Omaha).
  uint32_t of_id(uint32_t id) const;
  // The hand of a hand id: K ascending cards.
  HoleCards hand_of_id(uint32_t id) const;
  // Hands in a class (the orbit size under the 24 suit permutations), for frequency checks; built on first use.
  uint32_t members(uint32_t cls) const;
  // Whether of() is a table lookup (PLO4, PLO5) or the indexer (PLO6).
  bool tabled() const { return v_ == Variant::kNlhe || !table16_.empty() || !table32_.empty(); }

 private:
  Variant v_;
  int k_;
  uint32_t count_;
  const RoundIndexer* indexer_ = nullptr;  // Omaha: RoundIndexer({K}), owned below
  std::unique_ptr<RoundIndexer> own_;
  std::vector<uint16_t> table16_;  // PLO4: class by colex id
  std::vector<uint32_t> table32_;  // PLO5: class by colex id
  mutable std::vector<uint32_t> members_;
  mutable std::once_flag members_once_;
};

// Cached per variant (built on first use).
const PreflopClasses& preflop_classes(Variant v);

}  // namespace gs::mccfr::variant
