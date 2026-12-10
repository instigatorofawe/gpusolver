// PLO range expressions: parser, diagnostics and evaluation to per-hand weights (gs_poker; PLO package PL2,
// contract docs/design/plo.md §4, notes docs/design/pl2.md §2).
//
// The syntax is a subset of the generic Omaha range syntax of the odds-calculator family plo_scope.md §3.5 names
// (checked against a published reference of that syntax, pl2.md §2.1). Hold'em keeps range.hpp's syntax.
//
//   Card spec      a rank part and / or a suit part:
//                    rank      A K Q J T 9..2          one card of that rank
//                    rank set  [AKQ] [A-T] [A,K,5-2]   one card with a rank in the set
//                    rank var  R O N P                 a rank; different letters are different ranks, and none
//                                                      equals a rank named explicitly in the same pattern
//                    wildcard  *                       any card
//                    suit      s h d c                 that suit (As = the ace of spades)
//                    suit var  w x y z                 a suit; different letters are different suits, and none
//                                                      equals a suit named explicitly in the same pattern
//                  A suit alone is a card of that suit: "ssxx" = two spades and two cards of one other suit.
//   Pattern        1 to K card specs: AA**, AxKxQyJy, RROO, [A-T][A-T]. A hand matches if the specs can be
//                  given distinct cards of the hand, each matching. Shorter patterns are padded with *
//                  ("AA" = "AA**" for PLO4).
//   Macros         $ds = xxyy (double-suited), $ss = xxyz (single-suited), $np = !RR (no pair), and ours:
//                  $r = wxyz (rainbow), $1p = RR!RRR!RROO (one pair), $2p = RROO!RRR (two pair), $0g / $1g / $2g
//                  rundowns (K different ranks spanning K - 1 + g ranks, the ace high only: A532 is not one).
//                  The suit macros are the hand's suit class (SuitClass, plo_taxonomy.hpp), exclusive for every
//                  K: $ss exactly one suit with two cards, $ds exactly two, the other cards in suits of their own
//                  (PLO5: $ss = xxyzw, $ds = xxyyz; PLO6: $ds = xxyyzw, and $ss, $r are errors, as is $r for
//                  PLO5). Names are case-insensitive.
//   Top-%          15% (the default ranking's top 15% of hands, whole classes), 5%-15% (a band), and a named
//                  ranking glued on: 15%plo4_eq_v1 (plo_ranking.hpp).
//   Operators      grouping ( ), then : (intersection) and ! (exclusion) at one level, left to right, then
//                  , (union). A leading ! is "every hand except". A $macro glued to a term intersects it:
//                  AA$ds = AA:$ds.
//   Weights        @w, a percentage 0..100, postfix on the term or group before it: AA@50, (AA,KK)@25. A term's
//                  hands get the weight (default 100%); in a union the last term that matches a hand sets its
//                  weight (as range.hpp); an intersection multiplies the two weights; an exclusion keeps the
//                  left weight.
//
// Diagnostics carry a byte offset and length into the text (plo.md §4.4). Errors throw PloRangeError; warnings
// (a term that matches no hands, a weight below 1% that was probably meant as a fraction) come with the result.
//
// Thread safety: a PloRangeExpr is immutable after parse; matching and evaluation are const.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "gpusolver/hand_space.hpp"

namespace gs {

struct PloRangeDiagnostic {
  enum Severity : uint8_t { kWarning = 1, kError = 2 };
  uint8_t severity = kError;
  uint32_t offset = 0;  // byte offset of the offending token in the text
  uint32_t length = 0;  // its length in bytes (0 at the end of the text)
  std::string message;
};

class PloRangeError : public std::invalid_argument {
 public:
  PloRangeError(uint32_t offset, uint32_t length, const std::string& message)
      : std::invalid_argument(message), offset_(offset), length_(length) {}
  uint32_t offset() const { return offset_; }
  uint32_t length() const { return length_; }
  PloRangeDiagnostic diagnostic() const { return {PloRangeDiagnostic::kError, offset_, length_, what()}; }

 private:
  uint32_t offset_, length_;
};

// What evaluating a range over the whole hand space gives.
struct PloRangeStats {
  uint64_t hands = 0;     // hands with weight > 0
  double weighted = 0;    // sum of weights
  std::vector<PloRangeDiagnostic> warnings;
};

class PloRangeExpr {
 public:
  // Parses `text` for K-card hands (K = 2..6). Throws PloRangeError for a syntax or validation error (an unknown
  // macro or ranking, too many cards, a card twice, a weight outside 0..100, a hold'em token such as AKs).
  static PloRangeExpr parse(std::string_view text, int cards);

  int cards() const;
  // Canonical text: patterns padded to K cards, macro names lower case, top-% with its ranking's name, weights
  // and percentages as the shortest plain decimal (never an exponent: 0.0001), no spaces, parentheses only where
  // needed. parse(normalized()) gives the same weights and the same normalized text.
  std::string normalized() const;
  // Weights below 1% (as `@0.5`) are legal but probably fractions meant as percentages: warned at parse.
  const std::vector<PloRangeDiagnostic>& parse_warnings() const;
  // The error for a range with no hand above weight 0, spanning the whole text.
  PloRangeDiagnostic empty_range_error() const;

  // Weight of one hand (h.k == cards()): in [0, 1] when the expression matches it, -1 when it does not. Hands
  // matched with weight 0 (AA@0) are in neither count of evaluate(). Allocates a small scratch vector; for many
  // hands use evaluate / for_each (one allocation per scan).
  float match(const HoleCards& h) const;

  // Weights of every hand of HandSpace(cards()) in colex order: out.size() >= C(52, K); 0 for hands not matched.
  // The stats count hands with weight > 0; warnings name each union term and each pattern that matches no hands.
  // A range in which no hand gets a weight above 0 is an error for the caller to report (plo.md §4.4, "the range
  // matches no hands": empty_range_error()); evaluate itself does not throw for it.
  PloRangeStats evaluate(std::span<float> out) const;
  // The same without the dense array: f(HandIndex, const HoleCards&, float weight) for every hand with weight > 0,
  // in index order.
  template <class F>
  PloRangeStats for_each(F&& f) const;

  PloRangeExpr(PloRangeExpr&&) noexcept;
  PloRangeExpr& operator=(PloRangeExpr&&) noexcept;
  ~PloRangeExpr();

  struct Impl;  // opaque (plo_range.cpp)

 private:
  explicit PloRangeExpr(std::unique_ptr<Impl> p);
  // Visits every hand: weight (or -1) per hand, then the stats.
  PloRangeStats scan(void (*sink)(void*, HandIndex, const HoleCards&, float), void* ctx) const;
  std::unique_ptr<Impl> impl_;
};

template <class F>
PloRangeStats PloRangeExpr::for_each(F&& f) const {
  return scan(
      [](void* ctx, HandIndex i, const HoleCards& h, float w) {
        if (w > 0) (*static_cast<std::remove_reference_t<F>*>(ctx))(i, h, w);
      },
      &f);
}

// "PLO4" / "PLO5" / "PLO6" / "hold'em" for K = 4 / 5 / 6 / 2 (diagnostic text).
std::string plo_hand_kind_name(int cards);

}  // namespace gs
