// PL2 PLO range expressions (docs/design/pl2.md §2, contract docs/design/plo.md §4): the goldens and macro counts
// PL1 checked as predicates (now through the parser), precedence, card specs and variables, weights, top-%
// rankings, diagnostics with positions, and the normalized text. Expected sets come from predicates on the hand's
// rank and suit counts, written independently of the parser.
#include <algorithm>
#include <array>
#include <functional>
#include <string>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/plo_ranking.hpp"
#include "test_framework.hpp"

using namespace gs;

namespace {

struct Counts {
  std::array<int, 13> rank{};
  std::array<int, 4> suit{};
  std::vector<int> suit_pattern() const {  // non-zero suit counts, descending
    std::vector<int> v;
    for (int n : suit)
      if (n) v.push_back(n);
    std::sort(v.rbegin(), v.rend());
    return v;
  }
  std::vector<int> rank_pattern() const {
    std::vector<int> v;
    for (int n : rank)
      if (n) v.push_back(n);
    std::sort(v.rbegin(), v.rend());
    return v;
  }
};
Counts counts_of(const HoleCards& h) {
  Counts c;
  for (int i = 0; i < h.k; ++i) {
    ++c.rank[size_t(rank_of(h.c[size_t(i)]))];
    ++c.suit[size_t(suit_of(h.c[size_t(i)]))];
  }
  return c;
}

constexpr int A = 12, K = 11, Q = 10;

// Hands matched (weight > 0) by `expr`, and by `pred`, over the whole K-card space: must be the same set.
void check_set(const std::string& expr, int k, const std::function<bool(const HoleCards&)>& pred, uint64_t expected) {
  const PloRangeExpr e = PloRangeExpr::parse(expr, k);
  std::vector<float> w(HandSpace(k).size());
  const PloRangeStats st = e.evaluate(w);
  uint64_t mismatches = 0, n = 0;
  HandSpace(k).for_each_live(0, [&](HandIndex i, const HoleCards& h) {
    const bool p = pred(h);
    n += p;
    mismatches += p != (w[i] > 0);
  });
  if (mismatches || n != expected || st.hands != expected)
    std::fprintf(stderr, "  %s (K = %d): parser %llu, predicate %llu, expected %llu, mismatches %llu\n", expr.c_str(), k,
                 (unsigned long long)st.hands, (unsigned long long)n, (unsigned long long)expected,
                 (unsigned long long)mismatches);
  CHECK_EQ(mismatches, uint64_t(0));
  CHECK_EQ(n, expected);
  CHECK_EQ(st.hands, expected);
}

uint64_t count(const std::string& expr, int k = 4) {
  uint64_t n = 0;
  PloRangeExpr::parse(expr, k).for_each([&](HandIndex, const HoleCards&, float) { ++n; });
  return n;
}

// The error a text gives: message, offset, length.
PloRangeDiagnostic error_of(const std::string& text, int k = 4) {
  try {
    PloRangeExpr::parse(text, k);
  } catch (const PloRangeError& e) {
    return e.diagnostic();
  }
  return {0, 0, 0, "(no error)"};
}

void check_error(const std::string& text, const std::string& message, uint32_t offset, uint32_t length, int k = 4) {
  const PloRangeDiagnostic d = error_of(text, k);
  if (d.message != message || d.offset != offset || d.length != length)
    std::fprintf(stderr, "  \"%s\": got \"%s\" at %u+%u, expected \"%s\" at %u+%u\n", text.c_str(), d.message.c_str(),
                 d.offset, d.length, message.c_str(), offset, length);
  CHECK(d.message == message);
  CHECK_EQ(d.offset, offset);
  CHECK_EQ(d.length, length);
}

}  // namespace

// plo.md §4.2's goldens and the macro counts, through the parser (PL1 checked them as predicates, pl1.md §4).
TEST(plo_range_goldens) {
  const auto aces = [](const HoleCards& h) { return counts_of(h).rank[A]; };
  const auto ds = [](const HoleCards& h) { return counts_of(h).suit_pattern() == std::vector<int>{2, 2}; };
  check_set("AA**", 4, [&](const HoleCards& h) { return aces(h) >= 2; }, 6961);
  check_set("AA", 4, [&](const HoleCards& h) { return aces(h) >= 2; }, 6961);  // padded with *
  check_set("QQ", 4, [](const HoleCards& h) { return counts_of(h).rank[Q] >= 2; }, 6961);
  check_set("AA**!AAA*", 4, [&](const HoleCards& h) { return aces(h) == 2; }, 6768);
  check_set("AA**!AAA*:$ds", 4, [&](const HoleCards& h) { return aces(h) == 2 && ds(h); }, 864);
  check_set("AA**!(AAA*:$ds)", 4, [&](const HoleCards& h) { return aces(h) >= 2; }, 6961);
  check_set("$ds!AA**:KK**", 4,
            [&](const HoleCards& h) { return ds(h) && aces(h) < 2 && counts_of(h).rank[K] >= 2; }, 858);
  check_set("$ds!(AA**:KK**)", 4,
            [&](const HoleCards& h) { return ds(h) && !(aces(h) >= 2 && counts_of(h).rank[K] >= 2); }, 36498);
  CHECK_EQ(count("AAA*:$ds"), uint64_t(0));
  // Macros (plo.md §4.2; the published ones checked against their expansions).
  const auto sp = [](std::vector<int> want) {
    return [want](const HoleCards& h) { return counts_of(h).suit_pattern() == want; };
  };
  const auto rp = [](std::vector<int> want) {
    return [want](const HoleCards& h) { return counts_of(h).rank_pattern() == want; };
  };
  check_set("$ds", 4, sp({2, 2}), 36504);
  check_set("xxyy", 4, sp({2, 2}), 36504);
  check_set("$ss", 4, sp({2, 1, 1}), 158184);
  check_set("xxyz", 4, sp({2, 1, 1}), 158184);
  check_set("$r", 4, sp({1, 1, 1, 1}), 28561);
  check_set("wxyz", 4, sp({1, 1, 1, 1}), 28561);
  check_set("$np", 4, rp({1, 1, 1, 1}), 183040);
  check_set("!RR", 4, rp({1, 1, 1, 1}), 183040);
  check_set("$1p", 4, rp({2, 1, 1}), 82368);
  check_set("$2p", 4, rp({2, 2}), 2808);
  check_set("RROO", 4, rp({2, 2}), 2808);
  check_set("RRR", 4, [](const HoleCards& h) { return counts_of(h).rank_pattern()[0] >= 3; }, 2496 + 13);
  check_set("RRRR", 4, rp({4}), 13);
  check_set("$DS", 4, sp({2, 2}), 36504);  // macro names are case-insensitive
}

// The suit macros are the hand's suit class (plo_taxonomy.hpp), exclusive for every K: $ss exactly one suit with
// two cards, $ds exactly two, the rest in suits of their own; where a class cannot occur the macro is an error.
TEST(plo_range_suit_macros_exclusive) {
  const auto sp = [](std::vector<int> want) {
    return [want](const HoleCards& h) { return counts_of(h).suit_pattern() == want; };
  };
  CHECK_EQ(count("$r:$ss") + count("$r:$ds") + count("$ss:$ds"), uint64_t(0));
  // PLO5: $ss = xxyzw: 4 suits x C(13,2) x 13^3; $ds = xxyyz: C(4,2) x 2 x C(13,2)^2 x 13. No rainbow PLO5 hand.
  check_set("$ss", 5, sp({2, 1, 1, 1}), uint64_t(4) * 78 * 2197);
  check_set("$ds", 5, sp({2, 2, 1}), uint64_t(12) * 78 * 78 * 13);
  CHECK_EQ(count("$ss:$ds", 5), uint64_t(0));
  CHECK_EQ(count("$ds", 5), uint64_t(949104));  // the 2-2-1 hands: $ds:$ss before the macros were exclusive
  check_error("$r", "$r is not defined for PLO5 hands", 0, 2, 5);
  // PLO6: $ds = xxyyzw: C(4,2) x C(13,2)^2 x 13^2; 2-2-2 is triple-suited, not $ds.
  CHECK_EQ(count("$ds", 6), uint64_t(6) * 78 * 78 * 169);
  check_error("$ss", "$ss is not defined for PLO6 hands", 0, 3, 6);
  check_error("$r", "$r is not defined for PLO6 hands", 0, 2, 6);
  check_error("AA:$ds", "$ds is not defined for hold'em hands", 3, 3, 2);
}

// Precedence (plo.md §4.1): grouping, then ':' and '!' left to right, then ','; '@' binds to the term before it.
TEST(plo_range_precedence) {
  const auto aces = [](const HoleCards& h) { return counts_of(h).rank[A]; };
  const auto kings = [](const HoleCards& h) { return counts_of(h).rank[K]; };
  const auto ds = [](const HoleCards& h) { return counts_of(h).suit_pattern() == std::vector<int>{2, 2}; };
  // X,Y:Z = X,(Y:Z)
  check_set("AA,KK:$ds", 4, [&](const HoleCards& h) { return aces(h) >= 2 || (kings(h) >= 2 && ds(h)); },
            uint64_t(count("AA")) + count("KK:$ds") - count("AA:KK:$ds"));
  // (X,Y):Z
  check_set("(AA,KK):$ds", 4, [&](const HoleCards& h) { return (aces(h) >= 2 || kings(h) >= 2) && ds(h); },
            count("AA:$ds") + count("KK:$ds") - count("AAKK:$ds"));
  // X!Y!Z = (X!Y)!Z
  check_set("AA!AAA!KK", 4, [&](const HoleCards& h) { return aces(h) == 2 && kings(h) < 2; },
            count("AA!AAA") - count("AAKK"));
  // A glued macro intersects: AA$ds = AA:$ds; a leading ! is "every hand except".
  check_set("AA$ds", 4, [&](const HoleCards& h) { return aces(h) >= 2 && ds(h); }, 864);
  check_set("!AA", 4, [&](const HoleCards& h) { return aces(h) < 2; }, 270725 - 6961);
  check_set("AA:!AAA", 4, [&](const HoleCards& h) { return aces(h) == 2; }, 6768);
  check_set("(AA,KK)$ds", 4, [&](const HoleCards& h) { return (aces(h) >= 2 || kings(h) >= 2) && ds(h); },
            count("(AA,KK):$ds"));
  // Whitespace between tokens is ignored.
  CHECK_EQ(count(" AA** ! AAA* : $ds "), uint64_t(864));
}

// Card specs: specific cards, rank sets, suits alone, suit and rank variables (distinct from each other and from
// explicitly named suits / ranks in the pattern).
TEST(plo_range_card_specs) {
  check_set("AsKsQhJh", 4, [](const HoleCards& h) { return hole_cards_string(h) == "AsKsQhJh"; }, 1);
  check_set("As", 4, [](const HoleCards& h) { return has_card(h.mask(), make_card(A, 3)); }, 20825);  // C(51,3)
  check_set("AsK", 4,
            [](const HoleCards& h) {
              return has_card(h.mask(), make_card(A, 3)) && counts_of(h).rank[K] >= 1;
            },
            20825 - 16215);  // As with at least one king: C(51,3) - C(47,3)
  check_set("s", 4, [](const HoleCards& h) { return counts_of(h).suit[3] >= 1; }, 270725 - 82251);
  check_set("ssxx", 4,
            [](const HoleCards& h) {
              const Counts c = counts_of(h);
              if (c.suit[3] < 2) return false;
              // two spades plus two cards of one other suit
              for (int s = 0; s < 3; ++s)
                if (c.suit[size_t(s)] >= 2) return true;
              return false;
            },
            uint64_t(78) * 3 * 78);  // exactly 2 spades and 2 of another suit
  check_set("AxKx", 4,
            [](const HoleCards& h) {
              for (int s = 0; s < 4; ++s)
                if (has_card(h.mask(), make_card(A, s)) && has_card(h.mask(), make_card(K, s))) return true;
              return false;
            },
            4 * 1225 - 6);  // per suit C(50, 2), minus the 6 hands holding two suited A-K pairs
  check_set("AARR", 4,
            [](const HoleCards& h) {
              const Counts c = counts_of(h);
              if (c.rank[A] != 2) return false;
              for (int r = 0; r < 12; ++r)
                if (c.rank[size_t(r)] == 2) return true;
              return false;
            },
            6 * 12 * 6);
  check_set("[A-T][A-T][A-T][A-T]", 4,
            [](const HoleCards& h) {
              for (int i = 0; i < 4; ++i)
                if (rank_of(h.c[size_t(i)]) < 8) return false;
              return true;
            },
            4845);  // C(20, 4)
  CHECK_EQ(count("[AKQ]"), count("[A-Q]"));
  CHECK_EQ(count("[A,K,Q]"), count("[Q-A]"));
  CHECK_EQ(count("[A-Q]"), uint64_t(270725 - 91390));  // at least one of 12 cards: C(52,4) - C(40,4)
  // Suits: explicit suits and suit variables never coincide; xs* = a card of suit x != s.
  CHECK_EQ(count("ssss"), uint64_t(715));  // C(13, 4)
  CHECK_EQ(count("ssxx"), uint64_t(78 * 3 * 78));
  CHECK_EQ(count("xxxx"), uint64_t(4 * 715));
  CHECK_EQ(count("wxyzz", 5), count("wxyz", 5) - count("wxyz!wxyzz", 5));
  // Rundowns: K distinct ranks spanning K - 1 + g ranks, ace high only.
  CHECK_EQ(count("$0g"), uint64_t(10 * 256));
  CHECK_EQ(count("$1g"), uint64_t(9 * 3 * 256));
  CHECK_EQ(count("$2g"), uint64_t(8 * 6 * 256));
  CHECK_EQ(count("$0g:[A-J][A-J][A-J][A-J]"), uint64_t(256));  // only JQKA (no A234: aces are high)
}

// K-generic parsing: PLO5 / PLO6 patterns pad to K, macros keep their expansions, hold'em K = 2 works too.
TEST(plo_range_other_k) {
  check_set("AA", 5, [](const HoleCards& h) { return counts_of(h).rank[A] >= 2; },
            6 * 17296 + 4 * 1128 + 48);  // C(4,2)C(48,3) + C(4,3)C(48,2) + C(48,1)
  check_set("$np", 5, [](const HoleCards& h) { return counts_of(h).rank_pattern()[0] == 1; }, uint64_t(1287) * 1024);
  check_set("AxKx", 2,
            [](const HoleCards& h) { return rank_of(h.c[1]) == A && rank_of(h.c[0]) == K && suit_of(h.c[0]) == suit_of(h.c[1]); },
            4);
  CHECK_EQ(count("AA", 2), uint64_t(6));
  // PLO6 AA: C(4,2)C(48,4) + C(4,3)C(48,3) + C(4,4)C(48,2) = 6 x 194580 + 4 x 17296 + 1128
  CHECK_EQ(count("AA", 6), uint64_t(6 * 194580 + 4 * 17296 + 1128));
}

// Weights (@ is a percentage, plo.md §4.1 as updated by PL2): last union term wins, intersections multiply,
// exclusions keep the left weight, a group weight overrides its members'.
TEST(plo_range_weights) {
  const HandSpace sp(4);
  std::vector<float> w(sp.size());
  const auto weight_of = [&](const char* hand) { return w[sp.index(*parse_hole_cards(hand))]; };
  {
    const PloRangeStats st = PloRangeExpr::parse("AA@50", 4).evaluate(w);
    CHECK_EQ(st.hands, uint64_t(6961));
    CHECK_NEAR(st.weighted, 6961 * 0.5, 1e-6);
    CHECK_EQ(weight_of("AsAh2c3d"), 0.5f);
    CHECK_EQ(weight_of("KsKh2c3d"), 0.f);
  }
  {
    const PloRangeStats st = PloRangeExpr::parse("AA**,AsAh@0", 4).evaluate(w);
    CHECK_EQ(st.hands, uint64_t(6961 - 1225));  // every hand with As and Ah removed: C(50, 2)
    CHECK_EQ(weight_of("AsAh2c3d"), 0.f);
    CHECK_EQ(weight_of("AsAd2c3d"), 1.f);
  }
  {
    PloRangeExpr::parse("AA@50,AAA@100", 4).evaluate(w);  // last wins
    CHECK_EQ(weight_of("AsAhAd3d"), 1.f);
    CHECK_EQ(weight_of("AsAh2c3d"), 0.5f);
    PloRangeExpr::parse("AAA@100,AA@50", 4).evaluate(w);
    CHECK_EQ(weight_of("AsAhAd3d"), 0.5f);
  }
  {
    PloRangeExpr::parse("(AA@50,KK)@25", 4).evaluate(w);  // the group weight overrides
    CHECK_EQ(weight_of("AsAh2c3d"), 0.25f);
    CHECK_EQ(weight_of("KsKh2c3d"), 0.25f);
    PloRangeExpr::parse("(AA@50):(xx@50)", 4).evaluate(w);  // intersection multiplies
    CHECK_EQ(weight_of("AsAh2s3d"), 0.25f);
    PloRangeExpr::parse("AA:$ds@50", 4).evaluate(w);  // @ binds to $ds; 1 x 0.5
    CHECK_EQ(weight_of("AsAh2s3h"), 0.5f);
    CHECK_EQ(weight_of("AsAh2c3d"), 0.f);
    PloRangeExpr::parse("AA@50!AAA@10", 4).evaluate(w);  // exclusion keeps the left weight
    CHECK_EQ(weight_of("AsAh2c3d"), 0.5f);
    CHECK_EQ(weight_of("AsAhAd3d"), 0.f);
    PloRangeExpr::parse("AA@12.5%", 4).evaluate(w);  // an optional % after the weight
    CHECK_EQ(weight_of("AsAh2c3d"), 0.125f);
  }
  // match() agrees with evaluate().
  const PloRangeExpr e = PloRangeExpr::parse("(AA@50,KK@20):$ds,QQ$ss@70", 4);
  e.evaluate(w);
  int bad = 0;
  sp.for_each_live(0, [&](HandIndex i, const HoleCards& h) {
    const float m = e.match(h);
    bad += (m > 0 ? m : 0.f) != w[i];
  });
  CHECK_EQ(bad, 0);
}

// Top-% (plo.md §4.3 as settled by PL2): 15% uses the default ranking, 5%-15% a band, 15%plo4_eq_v1 a named one;
// whole classes while the running count stays at or below p% of all hands.
TEST(plo_range_top_percent) {
  const PloRanking* r = default_plo_ranking(4);
  if (!r) {
    std::fprintf(stderr, "  (no plo4_eq_v1 in this build: top-%% tests skipped)\n");
    check_error("15%", "this build has no ranking plo4_eq_v1 for top-% ranges", 0, 3);
    return;
  }
  CHECK(r->name == "plo4_eq_v1");
  CHECK_EQ(r->order.size(), size_t(16432));
  std::vector<uint16_t> sorted(r->order.begin(), r->order.end());
  std::sort(sorted.begin(), sorted.end());
  bool perm = true;
  for (size_t i = 0; i < sorted.size(); ++i) perm = perm && sorted[i] == i;
  CHECK(perm);
  const auto sizes = preflop_class_sizes(4);
  uint64_t total = 0;
  for (uint32_t s : sizes) total += s;
  CHECK_EQ(total, uint64_t(270725));
  CHECK_EQ(count("100%"), uint64_t(270725));
  CHECK_EQ(count("15%"), count("15%plo4_eq_v1"));
  CHECK_EQ(count("0%-15%"), count("15%"));
  CHECK_EQ(count("5%-15%"), count("15%") - count("5%"));
  CHECK_EQ(count("5%-15%:5%"), uint64_t(0));
  // Whole classes: the top 15% stays at or below 15% and the next class would pass it.
  const uint64_t top15 = count("15%");
  uint64_t cum = 0;
  size_t i = 0;
  while (cum + sizes[r->order[i]] <= uint64_t(0.15 * 270725)) cum += sizes[r->order[i++]];
  CHECK_EQ(top15, cum);
  // The best hands against a random hand are aces with kings, double-suited.
  CHECK(PloRangeExpr::parse("1%", 4).match(*parse_hole_cards("AsAhKsKh")) > 0);
  CHECK(PloRangeExpr::parse("1%", 4).match(*parse_hole_cards("7c5d3h2s")) < 0);
  CHECK(PloRangeExpr::parse("15%$np", 4).normalized() == "15%plo4_eq_v1:$np");
}

// Diagnostics: messages and positions (plo.md §4.4, PL2's spelling).
TEST(plo_range_diagnostics) {
  check_error("AKs", "AKs is a hold'em hand; did you mean AK**?", 0, 3);
  check_error("QQ,T9o", "T9o is a hold'em hand; did you mean T9**?", 3, 3);
  check_error("AKs", "AKs is a hold'em hand; did you mean AK***?", 0, 3, 5);
  check_error("AAKKQ", "AAKKQ has 5 cards; PLO4 hands have 4", 0, 5);
  check_error("AsAs**", "As appears twice", 0, 6);
  check_error("AA:$xyz", "unknown macro $xyz", 3, 4);
  check_error("AK$s", "unknown macro $s ($s and $o are hold'em macros; write xx or xy)", 2, 2);
  check_error("AA@150", "weight 150 is outside 0 to 100", 2, 4);
  check_error("AA@", "expected a weight (a percentage, 0 to 100) after @", 2, 1);
  check_error("15%plo4_foo", "unknown ranking plo4_foo", 3, 8);
  check_error("150%", "150% is above 100%", 0, 4);
  check_error("(AA,KK", "missing ) for this (", 0, 1);
  check_error("AA)", "unmatched )", 2, 1);
  check_error("AA KK", "expected , : ! or @ before 'K'", 3, 1);
  check_error("AA,", "expected a hand pattern at the end", 3, 0);
  check_error("", "the range is empty", 0, 0);
  check_error("ak**", "ranks are upper case: write A", 0, 1);
  check_error("KK+", "+ (or better) is not supported in PLO4 ranges; list the hands", 2, 1);
  check_error("A-K", "rank ranges go in brackets: [A-T]", 1, 1);
  check_error("[A-T", "missing ] for this [", 0, 1);
  check_error("()", "empty parentheses", 0, 2);
  check_error("AA:#", "expected a hand pattern, found '#'", 3, 1);
  check_error("$1p", "$1p is not defined for hold'em hands", 0, 3, 2);
  check_error("15%", "there is no ranking of PLO5 hands for top-% ranges", 0, 3, 5);
  // A range with no hand above weight 0 is an error for the caller (empty_range_error), with term warnings.
  {
    const PloRangeExpr e = PloRangeExpr::parse("AAA*:$ds", 4);
    std::vector<float> w(270725);
    const PloRangeStats st = e.evaluate(w);
    CHECK_EQ(st.hands, uint64_t(0));
    CHECK(e.empty_range_error().message == "the range matches no hands");
    CHECK_EQ(e.empty_range_error().length, uint32_t(8));
  }
  {
    const PloRangeExpr e = PloRangeExpr::parse("KK, AAAA:$ds ,QQQQ!QQ", 4);
    std::vector<float> w(270725);
    const PloRangeStats st = e.evaluate(w);
    CHECK_EQ(st.hands, uint64_t(6961));
    CHECK_EQ(st.warnings.size(), size_t(2));
    if (st.warnings.size() == 2) {
      CHECK(st.warnings[0].message == "AAAA:$ds matches no hands");
      CHECK_EQ(st.warnings[0].offset, uint32_t(4));
      CHECK_EQ(st.warnings[0].length, uint32_t(8));
      CHECK(st.warnings[1].message == "QQQQ!QQ matches no hands");
      CHECK_EQ(st.warnings[1].severity, uint8_t(PloRangeDiagnostic::kWarning));
    }
  }
  {
    const PloRangeExpr e = PloRangeExpr::parse("AAAAA,KK", 5);  // a pattern that can never match
    std::vector<float> w(HandSpace(5).size());
    const PloRangeStats st = e.evaluate(w);
    CHECK_EQ(st.warnings.size(), size_t(1));
    if (!st.warnings.empty()) CHECK(st.warnings[0].message == "AAAAA matches no hands");
  }
  {
    // A weighted term warns once, for its pattern, not again for the weight.
    const PloRangeExpr e = PloRangeExpr::parse("AxAx@50,KK", 4);
    std::vector<float> w(270725);
    const PloRangeStats st = e.evaluate(w);
    CHECK_EQ(st.warnings.size(), size_t(1));
    if (!st.warnings.empty()) CHECK(st.warnings[0].message == "AxAx matches no hands");
    // A weighted group warns for itself as well as for its members (different spans).
    const PloRangeStats st2 = PloRangeExpr::parse("(AxAx,KxKx)@50,QQ", 4).evaluate(w);
    CHECK_EQ(st2.warnings.size(), size_t(3));
    if (st2.warnings.size() == 3) {
      CHECK(st2.warnings[0].message == "(AxAx,KxKx)@50 matches no hands");
      CHECK(st2.warnings[1].message == "AxAx matches no hands");
      CHECK(st2.warnings[2].message == "KxKx matches no hands");
    }
  }
  {
    const PloRangeExpr e = PloRangeExpr::parse("AA@0.5", 4);  // probably meant as a fraction
    CHECK_EQ(e.parse_warnings().size(), size_t(1));
    if (!e.parse_warnings().empty())
      CHECK(e.parse_warnings()[0].message == "@0.5 is a weight of 0.5%; weights are percentages (@50 is half)");
  }
}

// Normalized text: padded, lower-case macros, minimal parentheses, shortest numbers; a fixed point that parses
// to the same weights.
TEST(plo_range_normalized) {
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"AA", "AA**"},
      {" AA** ! AAA* : $DS ", "AA**!AAA*:$ds"},
      {"AA$ds", "AA**:$ds"},
      {"(AA,KK):$ds", "(AA**,KK**):$ds"},
      {"AA,(KK:$ds)", "AA**,KK**:$ds"},
      {"AA!(AAA!AAAA)", "AA**!(AAA*!AAAA)"},
      {"(AA!AAA)!KK", "AA**!AAA*!KK**"},
      {"(AA,KK)@25", "(AA**,KK**)@25"},
      {"AA@50.0%", "AA**@50"},
      {"!(AA@50)", "!(AA**@50)"},
      {"(!AA)@50", "!AA**@50"},
      {"[A,K,Q,J,T,5,4][2-4]xs", "[A-T,5,4][4-2]xs*"},  // x is the suit of [2-4]
      {"[KA]", "[A,K]***"},
      {"RROO", "RROO"},
      {"$0g,$1G", "$0g,$1g"},
      {"((AA))", "AA**"},
      {"AA@0.0001", "AA**@0.0001"},  // plain decimals, never an exponent (1e-04 would not parse back)
      {"AA@0.00000123", "AA**@0.00000123"},
      {"AA@00012.50", "AA**@12.5"},
      {"AA@33.333333333333336", "AA**@33.333333333333336"},
  };
  for (const auto& [in, want] : cases) {
    const std::string got = PloRangeExpr::parse(in, 4).normalized();
    if (got != want) std::fprintf(stderr, "  normalized(\"%s\") = \"%s\", expected \"%s\"\n", in.c_str(), got.c_str(), want.c_str());
    CHECK(got == want);
    CHECK(PloRangeExpr::parse(got, 4).normalized() == got);
    std::vector<float> a(270725), b(270725);
    PloRangeExpr::parse(in, 4).evaluate(a);
    PloRangeExpr::parse(got, 4).evaluate(b);
    CHECK(a == b);
  }
  if (default_plo_ranking(4)) {
    const std::string got = PloRangeExpr::parse("0.0001%,5%-12.5%,AA", 4).normalized();
    CHECK(got == "0.0001%plo4_eq_v1,5%-12.5%plo4_eq_v1,AA**");
    CHECK(PloRangeExpr::parse(got, 4).normalized() == got);
  }
}
