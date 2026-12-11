// The MCCFR game variant and its preflop classes (PL8): see game_variant.hpp.
#include "mccfr_engine/game_variant.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace gs::mccfr::variant {

GameVariant GameVariant::of(Variant v, BetLimit limit) {
  const VariantInfo& i = variant_info(v);
  GameVariant g;
  g.variant = v;
  g.hole_cards = i.hole_cards;
  g.exactly_two = i.exactly_two;
  g.limit = limit;
  g.preflop_classes = preflop_class_count(v);
  return g;
}

PreflopClasses::PreflopClasses(Variant v) : v_(v), k_(gs::hole_cards(v)), count_(preflop_class_count(v)) {
  if (v == Variant::kNlhe) return;
  RoundSpec spec{uint8_t(k_)};
  own_ = std::make_unique<RoundIndexer>(spec);
  indexer_ = own_.get();
  if (indexer_->total_classes() != count_)
    throw std::logic_error("PreflopClasses: the indexer's class count differs from the Burnside count");
  if (v == Variant::kPlo6) return;  // 20,358,520 hands: no table (81 MB); the indexer per lookup
  const uint32_t n = binom52(52, k_);
  if (v == Variant::kPlo4) table16_.resize(n);
  else table32_.resize(n);
  // Every hand in colex order (the highest card outermost: HandSpace::for_each_live with no dead cards).
  HandSpace space(k_);
  space.for_each_live(0, [&](HandIndex id, const HoleCards& h) {
    const uint64_t c = indexer_->index(h.cards());
    if (!table16_.empty()) table16_[id] = uint16_t(c);
    else table32_[id] = uint32_t(c);
  });
}

uint32_t PreflopClasses::of_id(uint32_t id) const {
  if (v_ == Variant::kNlhe) return uint32_t(hand_class_of_combo(int(id)));
  if (!table16_.empty()) return table16_[id];
  if (!table32_.empty()) return table32_[id];
  return of(colex_hand(id, k_));
}

HoleCards PreflopClasses::hand_of_id(uint32_t id) const {
  if (v_ == Variant::kNlhe) {
    const Hole h = combo_hole(int(id));
    HoleCards out;
    out.k = 2;
    out.c[0] = std::min(h.c1, h.c2);
    out.c[1] = std::max(h.c1, h.c2);
    return out;
  }
  return colex_hand(id, k_);
}

uint32_t PreflopClasses::members(uint32_t cls) const {
  std::call_once(members_once_, [&] {
    members_.assign(count_, 0);
    if (v_ == Variant::kNlhe) {
      for (int c = 0; c < kNumCombos; ++c) ++members_[size_t(hand_class_of_combo(c))];
      return;
    }
    HandSpace space(k_);
    space.for_each_live(0, [&](HandIndex id, const HoleCards&) { ++members_[of_id(id)]; });
  });
  return members_.at(cls);
}

const PreflopClasses& preflop_classes(Variant v) {
  switch (v) {
    case Variant::kNlhe: {
      static const PreflopClasses c(Variant::kNlhe);
      return c;
    }
    case Variant::kPlo4: {
      static const PreflopClasses c(Variant::kPlo4);
      return c;
    }
    case Variant::kPlo5: {
      static const PreflopClasses c(Variant::kPlo5);
      return c;
    }
    case Variant::kPlo6: {
      static const PreflopClasses c(Variant::kPlo6);
      return c;
    }
  }
  throw std::invalid_argument("preflop_classes: unknown variant");
}

}  // namespace gs::mccfr::variant
