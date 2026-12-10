// Game variants and betting limits (gs_poker; PLO package PL1, contracts in docs/design/plo.md §2).
//
// The names here are the spot format's strings (gs.spot/2 `game.variant`, `game.limit`; plo.md §2): "nlhe",
// "plo4", "plo5", "plo6" and "nl", "pl". A variant fixes the hole-card count and the showdown rule; the
// betting limit is a separate field so pot-limit hold'em (the PV1 cross-check) and no-limit Omaha stay
// expressible, defaulted by variant (hold'em no-limit, Omaha pot-limit).
//
// Nothing in the hold'em engines reads this header: it is the vocabulary the K-card layer (hand_space.hpp,
// omaha_eval.hpp) and later the spot reader, the tree builder (PL3) and the MCCFR GameVariant (PL8) share.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace gs {

enum class Variant : uint8_t { kNlhe, kPlo4, kPlo5, kPlo6 };
inline constexpr int kNumVariants = 4;

// "nl" no-limit, "pl" pot-limit. Fixed-limit is not reserved as an enumerator (plo_scope.md §2.2 leaves room
// in the schema only).
enum class BetLimit : uint8_t { kNoLimit, kPotLimit };

struct VariantInfo {
  Variant variant;
  std::string_view name;   // gs.spot/2 game.variant
  int hole_cards;          // K
  bool exactly_two;        // showdown uses exactly two hole cards and three board cards (Omaha)
  BetLimit default_limit;  // what normalization writes when game.limit is absent
};

inline constexpr std::array<VariantInfo, kNumVariants> kVariants{{
    {Variant::kNlhe, "nlhe", 2, false, BetLimit::kNoLimit},
    {Variant::kPlo4, "plo4", 4, true, BetLimit::kPotLimit},
    {Variant::kPlo5, "plo5", 5, true, BetLimit::kPotLimit},
    {Variant::kPlo6, "plo6", 6, true, BetLimit::kPotLimit},
}};

constexpr const VariantInfo& variant_info(Variant v) { return kVariants[size_t(v)]; }
constexpr std::string_view variant_name(Variant v) { return variant_info(v).name; }
constexpr int hole_cards(Variant v) { return variant_info(v).hole_cards; }

// Exact, case-sensitive match on the spot strings ("PLO4" is not a variant name; the spot format is lower case).
constexpr std::optional<Variant> parse_variant(std::string_view s) {
  for (const VariantInfo& i : kVariants)
    if (i.name == s) return i.variant;
  return std::nullopt;
}

constexpr std::string_view limit_name(BetLimit l) { return l == BetLimit::kNoLimit ? "nl" : "pl"; }
constexpr std::optional<BetLimit> parse_limit(std::string_view s) {
  if (s == "nl") return BetLimit::kNoLimit;
  if (s == "pl") return BetLimit::kPotLimit;
  return std::nullopt;
}

// Most seats one deck can deal: K hole cards each plus a 5-card board (plo_scope.md §2.2: PLO4 11, PLO5 9,
// PLO6 7; hold'em 23). Engines cap seats further (gs.spot/2 allows 10).
constexpr int deck_seat_limit(Variant v) { return (52 - 5) / hole_cards(v); }

}  // namespace gs
