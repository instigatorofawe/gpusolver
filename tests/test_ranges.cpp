#include <algorithm>
#include <random>
#include <set>

#include "gpusolver/combos.hpp"
#include "gpusolver/range.hpp"
#include "test_data.hpp"
#include "test_framework.hpp"

namespace {

using gs::Range;

// Compile-time checks of the combo indexing.
static_assert(gs::combo_index(0, 1) == 0);
static_assert(gs::combo_index(1, 0) == 0);
static_assert(gs::combo_index(0, 51) == 50);
static_assert(gs::combo_index(1, 2) == 51);
static_assert(gs::combo_index(50, 51) == gs::kNumCombos - 1);
static_assert(gs::combo_hole(gs::kNumCombos - 1) == gs::Hole{51, 50});
static_assert(gs::combo_index(gs::combo_hole(777)) == 777);

gs::Hole hole(const char* s) {
  const auto c = *gs::parse_cards(s);
  return gs::Hole{c[0], c[1]};
}

int count(const char* text) { return Range::parse(text).num_combos(); }

bool throws_naming(const char* text, const char* fragment) {
  try {
    (void)Range::parse(text);
  } catch (const gs::RangeParseError& e) {
    return std::string(e.what()).find(fragment) != std::string::npos;
  }
  return false;
}

}  // namespace

TEST(combo_index_is_bijective_and_lexicographic) {
  int expect = 0;
  for (int lo = 0; lo < gs::kNumCards; ++lo) {
    for (int hi = lo + 1; hi < gs::kNumCards; ++hi) {
      CHECK_EQ(gs::combo_index(gs::Card(lo), gs::Card(hi)), expect);
      CHECK_EQ(gs::combo_index(gs::Card(hi), gs::Card(lo)), expect);
      const gs::Hole h = gs::combo_hole(expect);
      CHECK_EQ(int(h.c1), hi);
      CHECK_EQ(int(h.c2), lo);
      CHECK_EQ(gs::combo_mask(expect), (uint64_t{1} << lo) | (uint64_t{1} << hi));
      ++expect;
    }
  }
  CHECK_EQ(expect, gs::kNumCombos);
}

TEST(suit_permutation_of_masks_matches_cards) {
  std::mt19937_64 rng(7);
  const auto perm = gs::suit_swap(0, 2);
  const std::array<uint8_t, 4> cycle{1, 2, 3, 0};
  for (int t = 0; t < 1000; ++t) {
    const gs::CardMask m = rng() & ((uint64_t{1} << 52) - 1);
    for (const auto& p : {perm, cycle}) {
      gs::CardMask expect = 0;
      for (int c = 0; c < 52; ++c)
        if (gs::has_card(m, gs::Card(c))) expect |= gs::card_bit(gs::permute_suit(gs::Card(c), p));
      CHECK(gs::permute_suit(m, p) == expect);
    }
  }
  CHECK(gs::permute_suit(hole("AcKh"), perm) == hole("AhKc"));
  CHECK(gs::permute_suit(hole("2c2h"), perm) == hole("2h2c"));
}

TEST(range_parse_basic_tokens) {
  CHECK_EQ(count(""), 0);
  CHECK_EQ(count("  "), 0);
  CHECK_EQ(count("AA"), 6);
  CHECK_EQ(count("AKs"), 4);
  CHECK_EQ(count("AKo"), 12);
  CHECK_EQ(count("AK"), 16);
  CHECK_EQ(count("KA"), 16);
  CHECK_EQ(count("AhKh"), 1);
  CHECK_EQ(count("KhAh"), 1);
  CHECK_EQ(count("22+"), 78);
  CHECK_EQ(count("TT+"), 30);
  CHECK_EQ(count("AA+"), 6);
  CHECK_EQ(count("A2s+"), 48);
  CHECK_EQ(count("KTo+"), 36);
  CHECK_EQ(count("K9+"), 64);
  CHECK_EQ(count("T9s+"), 4);
  CHECK_EQ(count("T9s-76s"), 16);
  CHECK_EQ(count("76s-T9s"), 16);
  CHECK_EQ(count("A5s-A2s"), 16);
  CHECK_EQ(count("99-66"), 24);
  CHECK_EQ(count("J8o-74o"), 60);
  CHECK(throws_naming("J8o-64o", "gap"));
  CHECK(Range::parse("66-99") == Range::parse("99-66"));
  CHECK(Range::parse("A2s-A5s") == Range::parse("A5s-A2s"));
  CHECK(Range::parse("T9s-76s") == Range::parse("T9s,98s,87s,76s"));
  CHECK(Range::parse("KTo+") == Range::parse("KQo,KJo,KTo"));
  CHECK(Range::parse("AK") == Range::parse("AKs,AKo"));
  CHECK(Range::parse(" aks ,\tqq-jj\n") == Range::parse("AKs,QQ-JJ"));
  CHECK_EQ(count("22+,A2s+,AKo"), 78 + 48 + 12);  // overlapping tokens count once

  const Range aks = Range::parse("AKs");
  CHECK_EQ(aks.weight(hole("AhKh")), 1.f);
  CHECK_EQ(aks.weight(hole("AhKs")), 0.f);
  const Range ako = Range::parse("AKo");
  CHECK_EQ(ako.weight(hole("AhKs")), 1.f);
  CHECK_EQ(ako.weight(hole("AsKs")), 0.f);
}

TEST(range_parse_weights_and_overrides) {
  const Range r = Range::parse("AA:0.5, AK:0.25, AsKs:1, QQ+:0.75, AhAd:0");
  CHECK_EQ(r.weight(hole("AcAd")), 0.75f);  // QQ+ overrides AA:0.5
  CHECK_EQ(r.weight(hole("AhAd")), 0.f);    // removed
  CHECK_EQ(r.weight(hole("QcQd")), 0.75f);
  CHECK_EQ(r.weight(hole("AcKd")), 0.25f);
  CHECK_EQ(r.weight(hole("AsKs")), 1.f);
  CHECK_EQ(r.num_combos(), 18 - 1 + 16);
  CHECK_EQ(Range::parse("AK : 0.5").weight(hole("AcKd")), 0.5f);
  CHECK_EQ(Range::parse("AK:1").weight(hole("AcKd")), 1.f);
  CHECK_EQ(Range::parse("AK:.5").weight(hole("AcKd")), 0.5f);
  CHECK_EQ(Range::parse("AK+:0").num_combos(), 0);
}

TEST(range_parse_errors_name_the_token) {
  CHECK(throws_naming("AA,XX", "'XX'"));
  CHECK(throws_naming("AKx", "'AKx'"));
  CHECK(throws_naming("AAs", "'AAs'"));
  CHECK(throws_naming("AK:1.5", "'AK:1.5'"));
  CHECK(throws_naming("AK:-0.1", "'AK:-0.1'"));
  CHECK(throws_naming("AK:abc", "'AK:abc'"));
  CHECK(throws_naming("AK:", "'AK:'"));
  CHECK(throws_naming("AK:nan", "'AK:nan'"));
  CHECK(throws_naming(":0.5", "':0.5'"));
  CHECK(throws_naming("AhAh", "'AhAh'"));
  CHECK(throws_naming("AhKh+", "'AhKh+'"));
  CHECK(throws_naming("AhKh-AsKs", "'AhKh-AsKs'"));
  CHECK(throws_naming("AKs-AQo", "'AKs-AQo'"));
  CHECK(throws_naming("AKs-QJs-T9s", "'AKs-QJs-T9s'"));
  CHECK(throws_naming("AKs-T8s", "'AKs-T8s'"));
  CHECK(throws_naming("99-AKs", "'99-AKs'"));
  CHECK(throws_naming("A", "'A'"));
  CHECK(throws_naming("AKQJ", "'AKQJ'"));
  CHECK(throws_naming("AA,,KK", "empty token"));
  CHECK(throws_naming("AA,", "empty token"));
}

TEST(range_to_string_compact_forms) {
  const auto fmt = [](const char* s) { return Range::parse(s).to_string(); };
  CHECK(fmt("AA,KK,QQ") == "QQ+");
  CHECK(fmt("22+") == "22+");
  CHECK(fmt("99-66") == "99-66");
  CHECK(fmt("AA") == "AA");
  CHECK(fmt("A2s+") == "A2s+");
  CHECK(fmt("A2s+,A2o+") == "A2+");
  CHECK(fmt("A5s-A2s") == "A5s-A2s");
  CHECK(fmt("AKs") == "AKs");
  CHECK(fmt("AK:0.5") == "AK:0.5");
  CHECK(fmt("AA,AhAs:0") == "AA,AsAh:0");
  CHECK(fmt("AhKh") == "AhKh");
  CHECK(fmt("") == "");
}

TEST(range_round_trip) {
  for (const char* s : {gs::test::kSrpOopRange, gs::test::kSrpIpRange, "AA:0.5,KK:0.3,AsKs:0.125,T9s-65s:0.7",
                        "22+:0.1,AhAs:0,K2:0.33333334,QJo:1e-05"}) {
    const Range r = Range::parse(s);
    CHECK(Range::parse(r.to_string()) == r);
  }
  // Random ranges: class-structured weights plus random per-combo perturbations.
  std::mt19937 rng(123);
  const float levels[] = {0.f, 1.f, 0.5f, 0.25f, 0.1f, 0.3333f};
  for (int t = 0; t < 200; ++t) {
    Range r;
    std::uniform_int_distribution<int> lvl(0, 5), coin(0, 99);
    for (int hi = 0; hi < 13; ++hi)
      for (int lo = 0; lo <= hi; ++lo) {
        const float ws = levels[lvl(rng)], wo = coin(rng) < 50 ? ws : levels[lvl(rng)];
        for (int s1 = 0; s1 < 4; ++s1)
          for (int s2 = 0; s2 < 4; ++s2) {
            const gs::Card a = gs::make_card(hi, s1), b = gs::make_card(lo, s2);
            if (a == b) continue;
            r.set_weight(gs::combo_index(a, b), s1 == s2 ? ws : wo);
          }
      }
    for (int k = 0; k < t % 20; ++k)
      r.set_weight(std::uniform_int_distribution<int>(0, gs::kNumCombos - 1)(rng),
                   std::uniform_real_distribution<float>(0.f, 1.f)(rng));
    CHECK(Range::parse(r.to_string()) == r);
  }
  CHECK(Range::parse(Range::full().to_string()) == Range::full());
  CHECK(Range::full().to_string() == "22+,A2+,K2+,Q2+,J2+,T2+,92+,82+,72+,62+,52+,42+,32");
}

TEST(private_hands_match_postflop_solver_dump) {
  const auto dump = gs::test::load_hand_dump("srp_btn_bb_QsJh2h.txt");
  CHECK(dump.flop == "QsJh2h");
  CHECK_EQ(dump.hands[0].size(), size_t(372));
  CHECK_EQ(dump.hands[1].size(), size_t(483));
  const gs::CardMask flop = gs::mask_of(*gs::parse_cards("QsJh2h"));
  const char* ranges[2] = {gs::test::kSrpOopRange, gs::test::kSrpIpRange};
  for (int p = 0; p < 2; ++p) {
    const gs::PrivateHands ph = gs::private_hands(Range::parse(ranges[p]), flop);
    CHECK_EQ(ph.size(), int(dump.hands[p].size()));
    std::set<int> got, want;
    for (const auto& h : ph.hands) got.insert(gs::combo_index(h));
    for (const auto& h : dump.hands[p]) want.insert(gs::combo_index(h));
    CHECK(got == want);
    // Same order too: both list hands in ascending combo index.
    bool same_order = ph.hands.size() == dump.hands[p].size();
    for (size_t i = 0; same_order && i < ph.hands.size(); ++i)
      same_order = gs::combo_index(ph.hands[i]) == gs::combo_index(dump.hands[p][i]);
    CHECK(same_order);
    for (size_t i = 0; i < ph.hands.size(); ++i) {
      CHECK(ph.hands[i].c1 > ph.hands[i].c2);
      CHECK(!gs::conflicts(ph.hands[i], flop));
      CHECK_EQ(ph.weights[i], 1.f);
      if (i) CHECK(gs::combo_index(ph.hands[i - 1]) < gs::combo_index(ph.hands[i]));
    }
    const auto map = gs::hand_index_map(ph.hands);
    for (int c = 0; c < gs::kNumCombos; ++c) {
      const int i = map[c];
      if (i >= 0) CHECK_EQ(gs::combo_index(ph.hands[i]), c);
    }
  }
}

TEST(private_hands_keep_weights_and_drop_board_conflicts) {
  const Range r = Range::parse("AA:0.5,AsKs:0.25,KK:0");
  const auto ph = gs::private_hands(r, gs::mask_of(*gs::parse_cards("AcKd2h")));
  CHECK_EQ(ph.size(), 3 + 1);  // AA without Ac, plus AsKs
  for (int i = 0; i < ph.size(); ++i)
    CHECK_EQ(ph.weights[i], ph.hands[i] == gs::canonical_hole(hole("AsKs")) ? 0.25f : 0.5f);
}
