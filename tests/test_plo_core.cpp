// PL1 Omaha core (docs/design/pl1.md): variants, K-card hand space and colex indices, the Omaha evaluator, and
// the PV0 count goldens of plo_scope.md §6. Every evaluator check is against a reference that shares no code
// with the pair table: the from-scratch path (evaluate_omaha, OMPEval five-card ranks combined naively) and
// an independent oracle (tests/omaha_oracle.hpp: its own five-card evaluator and must-use-two loop). Counts
// are checked against closed forms, Burnside on board stabilizers and exhaustive enumeration. Seeds are fixed.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/variant.hpp"
#include "omaha_oracle.hpp"
#include "test_framework.hpp"

using namespace gs;

namespace {

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

std::vector<Card> cards_of(const char* text) {
  const auto c = parse_cards(text);
  CHECK(c.has_value());
  return c ? *c : std::vector<Card>{};
}

HoleCards hole_of(const char* text) {
  const auto h = parse_hole_cards(text);
  CHECK(h.has_value());
  return h ? *h : HoleCards{};
}

// n distinct cards not in `used` (which gains them).
std::vector<Card> deal(std::mt19937_64& rng, int n, CardMask& used) {
  std::vector<Card> out;
  while (int(out.size()) < n) {
    const Card c = Card(rng() % 52);
    if (has_card(used, c)) continue;
    used |= card_bit(c);
    out.push_back(c);
  }
  return out;
}

// Boards chosen to hit the rule traps and the extremes (plo_scope.md §6 PV0, §3.2).
const char* const kAdversarialRivers[] = {
    "AhKhQhJhTh",  // royal flush on board: plays only with two hearts and three board hearts
    "2c2d3c3d4c",  // 136 distinct pair-table ranks, the maximum (reached on 27.5% of rivers)
    "KcKdKhKs2c",  // board quads: at most trips, or a full house with a pocket pair
    "KcKdKh7s2c",  // board trips
    "5c6d7h8s9c",  // five straight cards on board do not play
    "Ac2d3h4s5c",  // wheel on board
    "AhKh7h2h9c",  // four-flush board
    "AsKsQsJs9s",  // five-flush board, no straight flush
    "2c3c4c5c6c",  // straight flush on board
    "7c7d2h2s7h",  // full house on board
    "AcAdKcKdQh",  // two pair on board
    "9s8s7s2d2h",  // three-flush, paired
    "JcTc9h8h2s",  // four to a straight, two two-flushes
    "Ac5c4d3h2s",  // wheel cards with a pair possibility
    "AsAhAdAcKs",  // four aces
    "TsJsQsKsAh",  // broadway with a four-flush
};
const char* const kAdversarialTurns[] = {"KcKdKhKs", "AhKhQhJh", "5c6d7h8s", "2c2d3c3d", "Ac2c3c4d"};
const char* const kAdversarialFlops[] = {"AhKhQh", "7c7d7h", "2c3c4c", "AsAhKd", "5c6d7h", "Ac2d3h"};

// Every hand of `space` on `board`: rank_all (nested colex) against rank(HoleCards) and, for every
// `naive_stride`-th live hand, against evaluate_omaha. Returns hands compared with the naive path.
uint64_t check_board_vs_naive(const HandSpace& space, const std::vector<Card>& board, int naive_stride,
                              int& mismatches) {
  const OmahaBoardEval be(board);
  std::vector<HandRank> all(space.size());
  be.rank_all(space, all);
  const CardMask bm = be.board_mask();
  uint64_t naive = 0, live = 0;
  // Live hands are checked non-zero below, so the dead ones are all kNoHandRank iff the non-zero count is the
  // live count.
  const uint64_t nonzero = uint64_t(all.size()) - uint64_t(std::count(all.begin(), all.end(), kNoHandRank));
  std::vector<HoleCards> list;
  std::vector<HandIndex> ids;
  space.for_each_live(bm, [&](HandIndex i, const HoleCards& h) {
    const HandRank r = be.rank(h);
    if (space.cards() <= 5 && live % 3 == 0) {  // rank_list (any order) on a third of the hands, reversed below
      list.push_back(h);
      ids.push_back(i);
    }
    if (r != all[i] || r == kNoHandRank) ++mismatches;
    if (be.rank(h.cards()) != r) ++mismatches;
    if (live++ % uint64_t(naive_stride) == 0) {
      ++naive;
      if (evaluate_omaha(h.cards(), board) != r) ++mismatches;
    }
  });
  CHECK_EQ(live, uint64_t(space.live_count(bm)));
  CHECK_EQ(nonzero, live);
  std::reverse(list.begin(), list.end());
  std::reverse(ids.begin(), ids.end());
  std::vector<HandRank> listed(list.size());
  be.rank_list(list, listed);
  for (size_t j = 0; j < list.size(); ++j)
    if (listed[j] != all[ids[j]]) ++mismatches;
  return naive;
}

// Built once (all five-card hands, about 0.3 s) and shared by the oracle tests.
const gs::test::RankTranslator& translator() {
  static const gs::test::RankTranslator t;
  return t;
}

// Burnside count of the K-card hands disjoint from `board`, up to the board's suit stabilizer (the hand
// classes on that board): (1 / |G|) * sum over g of the hands g fixes. A hand fixed by g is a union of g's
// cycles on the live cards, so the count is the x^K coefficient of prod over cycles of (1 + x^len).
uint64_t burnside_hands_on_board(const std::vector<Card>& board, int k) {
  const auto stab = board_stabilizer(board);
  const CardMask bm = mask_of(board);
  uint64_t total = 0;
  for (const auto& g : stab) {
    std::array<bool, 52> seen{};
    std::array<uint64_t, 7> poly{};
    poly[0] = 1;
    for (int c = 0; c < 52; ++c) {
      if (has_card(bm, Card(c)) || seen[size_t(c)]) continue;
      int len = 0;
      for (Card x = Card(c); !seen[x]; x = permute_suit(x, g)) {
        seen[x] = true;
        ++len;
      }
      for (int d = k; d >= len; --d) poly[size_t(d)] += poly[size_t(d - len)];
    }
    total += poly[size_t(k)];
  }
  return total / stab.size();
}

}  // namespace

// ===========================================================================================================
// Variants
// ===========================================================================================================

TEST(plo_variant_table) {
  CHECK(parse_variant("nlhe") == Variant::kNlhe);
  CHECK(parse_variant("plo4") == Variant::kPlo4);
  CHECK(parse_variant("plo5") == Variant::kPlo5);
  CHECK(parse_variant("plo6") == Variant::kPlo6);
  CHECK(!parse_variant("PLO4").has_value());
  CHECK(!parse_variant("plo").has_value());
  CHECK(!parse_variant("plo8").has_value());
  for (const VariantInfo& v : kVariants) {
    CHECK(parse_variant(variant_name(v.variant)) == v.variant);
    CHECK(&variant_info(v.variant) == &v);
  }
  CHECK_EQ(hole_cards(Variant::kNlhe), 2);
  CHECK_EQ(hole_cards(Variant::kPlo4), 4);
  CHECK_EQ(hole_cards(Variant::kPlo5), 5);
  CHECK_EQ(hole_cards(Variant::kPlo6), 6);
  CHECK(!variant_info(Variant::kNlhe).exactly_two);
  CHECK(variant_info(Variant::kPlo4).exactly_two && variant_info(Variant::kPlo6).exactly_two);
  CHECK(variant_info(Variant::kNlhe).default_limit == BetLimit::kNoLimit);
  CHECK(variant_info(Variant::kPlo5).default_limit == BetLimit::kPotLimit);
  CHECK(parse_limit("nl") == BetLimit::kNoLimit && parse_limit("pl") == BetLimit::kPotLimit);
  CHECK(!parse_limit("fl").has_value() && !parse_limit("NL").has_value());
  CHECK(limit_name(BetLimit::kPotLimit) == "pl" && limit_name(BetLimit::kNoLimit) == "nl");
  // plo_scope.md §2.2: 4n + 5 <= 52 etc.
  CHECK_EQ(deck_seat_limit(Variant::kNlhe), 23);
  CHECK_EQ(deck_seat_limit(Variant::kPlo4), 11);
  CHECK_EQ(deck_seat_limit(Variant::kPlo5), 9);
  CHECK_EQ(deck_seat_limit(Variant::kPlo6), 7);
}

// ===========================================================================================================
// Hand space: K-card hands, colex indices
// ===========================================================================================================

TEST(plo_hole_cards_parse_and_text) {
  const HoleCards h = hole_of("KsAhKhAs");
  CHECK_EQ(int(h.k), 4);
  CHECK(std::is_sorted(h.c.begin(), h.c.begin() + 4));
  CHECK(hole_cards_string(h) == "AsAhKsKh");
  CHECK(hole_cards_string(hole_of("2c3d4h5s6c7d")) == "7d6c5s4h3d2c");
  CHECK(h.mask() == (card_bit(*parse_card("As")) | card_bit(*parse_card("Ah")) | card_bit(*parse_card("Ks")) |
                     card_bit(*parse_card("Kh"))));
  CHECK(!parse_hole_cards("AsAs2c3c").has_value());  // duplicate
  CHECK(!parse_hole_cards("AsKsQsJsTs9s8s").has_value());  // 7 cards
  CHECK(!parse_hole_cards("").has_value());
  CHECK(!parse_hole_cards("AsK").has_value());
  CHECK(!parse_hole_cards("Xs2c3c4c").has_value());
  const std::array<Card, 2> bad{Card(52), Card(3)};
  CHECK(!make_hole_cards(bad).has_value());
  bool threw = false;
  try {
    HandSpace s(7);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    HandSpace s(1);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  CHECK_EQ(HandSpace::of(Variant::kNlhe).cards(), 2);
  CHECK_EQ(HandSpace::of(Variant::kPlo6).cards(), 6);
  CHECK(HandSpace::numbering() == "colex");
}

// Colex is a bijection onto [0, C(52, K)): exhaustive for K = 2..5 (for_each_live over the full deck yields
// every hand once, in index order 0, 1, 2, ...; colex_hand inverts), sampled for K = 6.
TEST(plo_hand_space_colex_bijection) {
  const auto t0 = std::chrono::steady_clock::now();
  const uint32_t sizes[] = {0, 0, 1326, 22100, 270725, 2598960, 20358520};
  for (int k = 2; k <= 6; ++k) {
    const HandSpace space(k);
    CHECK_EQ(space.size(), sizes[k]);
    CHECK_EQ(space.live_count(0), sizes[k]);
    if (k == 6) continue;
    HandIndex expect = 0;
    int bad = 0;
    space.for_each_live(0, [&](HandIndex i, const HoleCards& h) {
      if (i != expect++) ++bad;
      if (!(space.hand(i) == h)) ++bad;
      if (space.index(h) != i) ++bad;
      for (int j = 1; j < h.k; ++j)
        if (h.c[size_t(j - 1)] >= h.c[size_t(j)]) ++bad;
    });
    CHECK_EQ(bad, 0);
    CHECK_EQ(expect, sizes[k]);
  }
  // K = 6: the ends and 1,000,000 random indices round-trip, and the index order is colex order.
  {
    const HandSpace space(6);
    std::mt19937_64 rng(61);
    int bad = 0;
    auto check = [&](HandIndex i) {
      const HoleCards h = space.hand(i);
      if (space.index(h) != i) ++bad;
      for (int j = 1; j < 6; ++j)
        if (h.c[size_t(j - 1)] >= h.c[size_t(j)] || h.c[5] >= 52) ++bad;
    };
    for (HandIndex i = 0; i < 1000; ++i) {
      check(i);
      check(space.size() - 1 - i);
    }
    for (int n = 0; n < 1000000; ++n) check(HandIndex(rng() % space.size()));
    CHECK_EQ(bad, 0);
    CHECK(hole_cards_string(space.hand(0)) == "3d3c2s2h2d2c");
    CHECK(hole_cards_string(space.hand(space.size() - 1)) == "AsAhAdAcKsKh");
    // Random hands in any order index like their sorted form; index_of validates.
    for (int n = 0; n < 10000; ++n) {
      CardMask used = 0;
      std::vector<Card> c = deal(rng, 6, used);
      const auto i = space.index_of(c);
      CHECK(i.has_value());
      if (i) CHECK_EQ(space.mask(*i), used);
    }
    const std::array<Card, 6> dup{0, 1, 2, 3, 4, 4};
    CHECK(!space.index_of(dup).has_value());
    const std::array<Card, 5> short_hand{0, 1, 2, 3, 4};
    CHECK(!space.index_of(short_hand).has_value());
  }
  std::printf("  [plo] colex K = 2..5 exhaustive, K = 6 sampled: %.2fs\n", seconds_since(t0));
}

// K = 2: colex <-> combo_index is a bijection that maps the same card pair.
TEST(plo_hand_space_k2_combo_permutation) {
  const HandSpace space(2);
  std::array<int, kNumCombos> seen{};
  int bad = 0;
  for (HandIndex i = 0; i < space.size(); ++i) {
    const int combo = colex2_to_combo(i);
    if (combo < 0 || combo >= kNumCombos) {
      ++bad;
      continue;
    }
    ++seen[size_t(combo)];
    if (combo_mask(combo) != space.mask(i)) ++bad;
    if (combo_to_colex2(combo) != i) ++bad;
  }
  for (int c = 0; c < kNumCombos; ++c)
    if (seen[size_t(c)] != 1) ++bad;
  CHECK_EQ(bad, 0);
  static_assert(colex2_to_combo(0) == 0 && combo_to_colex2(1325) == 1325);
}

// Live hands on flop / turn / river boards: C(52 - n, K) of them (plo_scope.md §3.1), each disjoint from the
// board, in ascending index order; live_hands and for_each_live agree.
TEST(plo_hand_space_live_hands) {
  std::mt19937_64 rng(7);
  const uint32_t expect[7][3] = {{}, {}, {1176, 1128, 1081}, {}, {211876, 194580, 178365},
                                 {1906884, 1712304, 1533939}, {13983816, 12271512, 10737573}};
  for (int k : {2, 4, 5, 6}) {
    const HandSpace space(k);
    for (int n = 3; n <= 5; ++n) {
      CardMask used = 0;
      const auto board = deal(rng, n, used);
      CHECK_EQ(space.live_count(used), expect[k][n - 3]);
      if (k == 6 && n < 5) continue;  // one PLO6 enumeration (the river) is enough
      uint64_t count = 0;
      int bad = 0;
      HandIndex prev = 0;
      space.for_each_live(used, [&](HandIndex i, const HoleCards& h) {
        if (h.mask() & used) ++bad;
        if (count && i <= prev) ++bad;
        prev = i;
        ++count;
      });
      CHECK_EQ(bad, 0);
      CHECK_EQ(count, uint64_t(expect[k][n - 3]));
      if (k == 4) {
        const auto list = space.live_hands(used);
        CHECK_EQ(list.size(), size_t(expect[k][n - 3]));
        CHECK(std::is_sorted(list.begin(), list.end()));
      }
    }
  }
}

// ===========================================================================================================
// Omaha evaluator
// ===========================================================================================================

// The rule traps of plo_scope.md §6 PV0 (and a few more), each against the five cards that must play
// (evaluate_hand of exactly those five), on both paths and the independent oracle's key.
TEST(plo_eval_rule_traps) {
  struct Trap {
    const char* hole;
    const char* board;
    const char* best5;  // the five cards the rule makes play
    RankCategory cat;
    const char* note;
  };
  const Trap traps[] = {
      {"Qh3c5d8s", "AhKh7h2h9c", "QhAhKh9c8s", RankCategory::kHighCard, "four-flush board, one suited hole card: no flush"},
      {"Qh3h5d8s", "AhKh7h2c9d", "QhAhKh7h3h", RankCategory::kFlush, "two suited hole cards on a three-flush board"},
      {"AsKsQsJs", "Ts9s2h5d7c", "AsKsTs9s7c", RankCategory::kHighCard, "four suited hole cards, two on board: no flush"},
      {"AhAdKsKc", "5c6d7h8s9c", "AhAd9c8s7h", RankCategory::kPair, "five straight cards on board do not play"},
      {"9h2c2dAh", "5c6d7h8sKc", "2c2dKc8s7h", RankCategory::kPair, "one straight card in hand is not enough"},
      {"9hTh2c2d", "5c6d7h8sKc", "Th9h8s7h6d", RankCategory::kStraight, "two straight cards in hand"},
      {"4s5h9d9c", "Ac2d3hKsQc", "5h4s3h2dAc", RankCategory::kStraight, "wheel with two hole cards"},
      {"9s9h4d3c", "KcKdKh7s2c", "KcKdKh9s9h", RankCategory::kFullHouse, "board trips with a pocket pair: full house"},
      {"AsQh4d3c", "KcKdKh7s2c", "KcKdKhAsQh", RankCategory::kTrips, "board trips without a pair: trips, two hole kickers"},
      {"AsQhJdTc", "KcKdKhKs2c", "KcKdKhAsQh", RankCategory::kTrips, "board quads: only three of them play"},
      {"3s3h9d8c", "KcKdKhKs2c", "KcKdKh3s3h", RankCategory::kFullHouse, "board quads with a pocket pair: full house"},
      {"2d2h9d8c", "KcKdKhKs2c", "KcKdKh2d2h", RankCategory::kFullHouse, "kings full beats twos full (2c on board)"},
      {"KhKsKd4c", "Kc7h2s3d9c", "KhKsKc9c7h", RankCategory::kTrips, "three kings in hand and one on board: not quads"},
      {"KhKs4c5d", "KcKd7h2s3c", "KhKsKcKd7h", RankCategory::kQuads, "quads with two hole cards"},
      {"Ah2h3h4c", "KhQh5h9c9d", "AhKhQh5h3h", RankCategory::kFlush, "three suited hole cards: the best two play"},
      {"8h9h2c2d", "5h6h7hKcKd", "9h8h7h6h5h", RankCategory::kStraightFlush, "straight flush with two hole cards"},
      {"AsKs2c3d", "AhKhQhJhTh", "AsKsQhJhTh", RankCategory::kStraight, "royal flush on board does not play"},
      {"AhKs2c3d", "QhJhThKh4c", "AhKsQhJhTh", RankCategory::kStraight, "four to a royal on board, one hole heart: straight"},
      {"Ah2hKs3d", "QhJhThKh4c", "AhKhQhJh2h", RankCategory::kFlush, "two hole hearts: flush, still no royal"},
      {"AhAd2c3d", "AsAcKsQd5h", "AhAdAsAcKs", RankCategory::kQuads, "quads: two in hand, two on board"},
      {"Ah2c3d4h", "AsAcKsQd5h", "AhAsAcKs4h", RankCategory::kTrips, "one ace in hand: trips, the second hole card kicks"},
  };
  const gs::test::RankTranslator* tr = &translator();
  CHECK(tr->ok());
  for (const Trap& t : traps) {
    const HoleCards h = hole_of(t.hole);
    const auto board = cards_of(t.board);
    const auto best5 = cards_of(t.best5);
    const HandRank want = evaluate_hand(std::span<const Card>(best5));
    const HandRank naive = evaluate_omaha(h.cards(), board);
    const OmahaBoardEval be(board);
    const HandRank table = be.rank(h);
    const HandRank oracle = tr->rank(gs::test::oracle_omaha_key(h.cards(), board));
    if (naive != want || table != want || oracle != want || rank_category(want) != t.cat)
      std::printf("  [plo] trap failed: %s on %s (%s): want %u (cat %d), naive %u, table %u, oracle %u\n", t.hole,
                  t.board, t.note, unsigned(want), int(rank_category(want)), unsigned(naive), unsigned(table),
                  unsigned(oracle));
    CHECK_EQ(naive, want);
    CHECK_EQ(table, want);
    CHECK_EQ(oracle, want);
    CHECK(rank_category(want) == t.cat);
  }
  // The traps are real traps: hold'em (any five of the seven with the first two hole cards) differs.
  {
    const auto b = cards_of("AhKh7h2h9c");
    std::vector<Card> seven = cards_of("Qh3c");
    seven.insert(seven.end(), b.begin(), b.end());
    CHECK(rank_category(evaluate_hand(std::span<const Card>(seven))) == RankCategory::kFlush);
    const auto q = cards_of("KcKdKhKs2c");
    std::vector<Card> seven2 = cards_of("AsQh");
    seven2.insert(seven2.end(), q.begin(), q.end());
    CHECK(rank_category(evaluate_hand(std::span<const Card>(seven2))) == RankCategory::kQuads);
  }
  // Pair-table entries: kNoHandRank on the diagonal and for board cards.
  const auto board = cards_of("KcKdKhKs2c");
  const OmahaBoardEval be(board);
  CHECK_EQ(be.pair_rank(Card(5), Card(5)), kNoHandRank);
  CHECK_EQ(be.pair_rank(board[0], Card(5)), kNoHandRank);
  CHECK_EQ(be.rank(hole_of("Kc3s4s5s")), kNoHandRank);  // a hole card on the board: no hand
  const std::array<Card, 4> on_board{board[1], Card(0), Card(1), Card(2)};
  CHECK_EQ(be.rank(on_board), kNoHandRank);
  CHECK_EQ(be.board_size(), 5);
  bool threw = false;
  try {
    OmahaBoardEval bad(cards_of("KcKc2d"));
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    OmahaBoardEval bad(cards_of("KcQc"));
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// Pair table (nested rank_all and per-hand rank) against the from-scratch path, every PLO4 hand on random and
// adversarial rivers, turns and flops (plo_scope.md §6 PV0). The full 1,000-board run is
// `plo_eval_bench --check` (pl1.md §6).
TEST(plo_eval_pair_table_vs_naive) {
  const auto t0 = std::chrono::steady_clock::now();
  const HandSpace space(4);
  std::mt19937_64 rng(2026);
  int mismatches = 0;
  uint64_t naive = 0, boards = 0;
  auto run = [&](const std::vector<Card>& b) {
    naive += check_board_vs_naive(space, b, 1, mismatches);
    ++boards;
  };
  for (const char* b : kAdversarialRivers) run(cards_of(b));
  for (const char* b : kAdversarialTurns) run(cards_of(b));
  for (const char* b : kAdversarialFlops) run(cards_of(b));
  for (int i = 0; i < 40; ++i) {
    CardMask used = 0;
    run(deal(rng, 5, used));
  }
  for (int n = 3; n <= 4; ++n)
    for (int i = 0; i < 4; ++i) {
      CardMask used = 0;
      run(deal(rng, n, used));
    }
  CHECK_EQ(mismatches, 0);
  CHECK(naive > 10000000);
  std::printf("  [plo] pair table vs naive: %llu PLO4 hands on %llu boards, %d mismatches, %.2fs\n",
              (unsigned long long)naive, (unsigned long long)boards, mismatches, seconds_since(t0));
}

// PLO5, PLO6 and the K = 2 / K = 3 spaces: rank_all against rank and (sampled) evaluate_omaha.
TEST(plo_eval_other_k_vs_naive) {
  const auto t0 = std::chrono::steady_clock::now();
  std::mt19937_64 rng(56);
  int mismatches = 0;
  uint64_t naive = 0;
  for (int k : {2, 3, 5, 6}) {
    const HandSpace space(k);
    const int stride = k == 6 ? 53 : k == 5 ? 7 : 1;
    naive += check_board_vs_naive(space, cards_of("2c2d3c3d4c"), stride, mismatches);
    for (int n = 3; n <= 5; ++n) {
      CardMask used = 0;
      naive += check_board_vs_naive(space, deal(rng, n, used), stride, mismatches);
    }
  }
  CHECK_EQ(mismatches, 0);
  std::printf("  [plo] K = 2, 3, 5, 6 rank_all vs rank (all) and naive (%llu hands): %d mismatches, %.2fs\n",
              (unsigned long long)naive, mismatches, seconds_since(t0));
}

// The independent oracle (own five-card evaluator, own must-use-two loop) against the library: every PLO4 hand
// on the adversarial rivers, then random deals of every K on every street.
TEST(plo_eval_vs_independent_oracle) {
  const auto t0 = std::chrono::steady_clock::now();
  const gs::test::RankTranslator& tr = translator();
  CHECK(tr.ok());
  CHECK_EQ(tr.classes(), size_t(7462));
  const HandSpace space(4);
  int mismatches = 0;
  uint64_t hands = 0;
  for (const char* text : kAdversarialRivers) {
    const auto board = cards_of(text);
    const OmahaBoardEval be(board);
    std::vector<HandRank> all(space.size());
    be.rank_all(space, all);
    space.for_each_live(be.board_mask(), [&](HandIndex i, const HoleCards& h) {
      ++hands;
      if (tr.rank(gs::test::oracle_omaha_key(h.cards(), board)) != all[i]) ++mismatches;
    });
  }
  std::mt19937_64 rng(99);
  for (int k : {4, 5, 6})
    for (int n = 3; n <= 5; ++n)
      for (int d = 0; d < (k == 4 ? 100000 : 20000); ++d) {
        CardMask used = 0;
        const auto hole = deal(rng, k, used);
        const auto board = deal(rng, n, used);
        const HandRank want = tr.rank(gs::test::oracle_omaha_key(hole, board));
        ++hands;
        if (evaluate_omaha(hole, board) != want) ++mismatches;
        if (d % 16 == 0 && OmahaBoardEval(board).rank(hole) != want) ++mismatches;
      }
  CHECK_EQ(mismatches, 0);
  CHECK(hands > 3000000);
  std::printf("  [plo] independent oracle: %llu hands, %d mismatches, %.2fs\n", (unsigned long long)hands,
              mismatches, seconds_since(t0));
}

// A suit permutation of hand and board leaves the rank unchanged (24 permutations, every K, every street).
TEST(plo_eval_suit_permutation_invariance) {
  std::mt19937_64 rng(24);
  std::vector<std::array<uint8_t, 4>> perms;
  std::array<uint8_t, 4> p{0, 1, 2, 3};
  do perms.push_back(p);
  while (std::next_permutation(p.begin(), p.end()));
  int bad = 0;
  for (int d = 0; d < 3000; ++d) {
    const int k = 4 + d % 3, n = 3 + (d / 3) % 3;
    CardMask used = 0;
    const auto hole = deal(rng, k, used);
    const auto board = deal(rng, n, used);
    const HandRank r = evaluate_omaha(hole, board);
    for (const auto& g : perms) {
      std::vector<Card> h2(hole), b2(board);
      for (Card& c : h2) c = permute_suit(c, g);
      for (Card& c : b2) c = permute_suit(c, g);
      if (evaluate_omaha(h2, b2) != r) ++bad;
      if (d % 10 == 0 && OmahaBoardEval(b2).rank(h2) != r) ++bad;
    }
  }
  CHECK_EQ(bad, 0);
}

// Distinct pair-table values per river board (plo_scope.md §3.2): at most 136 over all 2,598,960 rivers, 106.7
// on average. 136 = 91 hole rank pairs + 45 suited pairs of a three-flush suit is a structural bound, reached on
// 715,128 rivers (27.5%; 2c2d3c3d4c is one), not by one worst board. Suit permutations permute the table, so
// the 134,459 canonical rivers weighted by their orbit sizes cover every board.
TEST(plo_eval_distinct_ranks_per_river) {
  const auto t0 = std::chrono::steady_clock::now();
  const RoundIndexer& rivers = river_unordered_indexer();
  CHECK_EQ(rivers.total_classes(), uint64_t(134459));
  std::vector<uint64_t> seen(65536 / 64);
  auto distinct = [&](const OmahaBoardEval& be) {
    std::fill(seen.begin(), seen.end(), 0);
    int n = 0;
    for (int a = 1; a < 52; ++a)
      for (int b = 0; b < a; ++b) {
        const HandRank r = be.pair_rank(Card(a), Card(b));
        if (r == kNoHandRank) continue;
        uint64_t& w = seen[r >> 6];
        if (!((w >> (r & 63)) & 1)) {
          w |= uint64_t{1} << (r & 63);
          ++n;
        }
      }
    return n;
  };
  int max_distinct = 0;
  uint64_t weighted = 0, boards = 0, at_max = 0;
  std::string worst;
  for (uint64_t i = 0; i < rivers.total_classes(); ++i) {
    const CanonicalResult u = rivers.unindex(i);
    const int n = distinct(OmahaBoardEval(u.canonical));
    weighted += uint64_t(n) * u.multiplicity;
    boards += u.multiplicity;
    if (n > max_distinct) {
      max_distinct = n;
      at_max = 0;
      worst.clear();
      for (Card c : u.canonical) worst += card_string(c);
    }
    if (n == max_distinct) at_max += u.multiplicity;
  }
  const double mean = double(weighted) / double(boards);
  CHECK_EQ(boards, uint64_t(2598960));
  CHECK_EQ(max_distinct, 136);
  CHECK_EQ(distinct(OmahaBoardEval(cards_of("2c2d3c3d4c"))), 136);
  CHECK_NEAR(mean, 106.7, 0.05);
  std::printf("  [plo] distinct pair-table ranks per river: max %d (%llu boards, e.g. %s), mean %.4f, %.2fs\n",
              max_distinct, (unsigned long long)at_max, worst.c_str(), mean, seconds_since(t0));
}

// ===========================================================================================================
// PV0 counts (plo_scope.md §3.1, §3.4, §3.5, §6)
// ===========================================================================================================

// §3.1's table: hands from 52 cards, live after a flop / turn / river, hole pairs, five-card hands per river.
TEST(plo_counts_hand_table) {
  const uint32_t from52[] = {1326, 270725, 2598960, 20358520};
  const uint32_t flop[] = {1176, 211876, 1906884, 13983816};
  const uint32_t turn[] = {1128, 194580, 1712304, 12271512};
  const uint32_t river[] = {1081, 178365, 1533939, 10737573};
  const int pairs[] = {1, 6, 10, 15};
  const int fives[] = {21, 60, 100, 150};  // hold'em: 7-card hands' 5-card subsets; Omaha: pairs x 10 triples
  for (const VariantInfo& v : kVariants) {
    const int i = int(v.variant), k = v.hole_cards;
    const HandSpace s = HandSpace::of(v.variant);
    CHECK_EQ(s.size(), from52[i]);
    CHECK_EQ(binom52(49, k), flop[i]);
    CHECK_EQ(binom52(48, k), turn[i]);
    CHECK_EQ(binom52(47, k), river[i]);
    CHECK_EQ(int(binom52(k, 2)), pairs[i]);
    CHECK_EQ(v.exactly_two ? int(binom52(k, 2)) * 10 : int(binom52(7, 5)), fives[i]);
  }
}

// Preflop suit classes by exhaustive enumeration: every PLO4 and PLO5 hand through the Waugh indexer [K]; the
// class sizes are the orbit sizes and every class is hit (16,432 / 134,459, §3.4). The live classes after
// K72 rainbow are the classes with a member disjoint from the flop: 16,429 (KKKK, 7777, 2222 are gone).
TEST(plo_counts_preflop_classes_exhaustive) {
  const auto t0 = std::chrono::steady_clock::now();
  for (int k : {4, 5}) {
    const HandSpace space(k);
    const RoundIndexer ix(RoundSpec{uint8_t(k)});
    const uint64_t expect = k == 4 ? 16432 : 134459;
    CHECK_EQ(ix.total_classes(), expect);
    std::vector<uint32_t> count(ix.total_classes(), 0);
    int bad = 0;
    space.for_each_live(0, [&](HandIndex, const HoleCards& h) {
      const uint64_t c = ix.index(h.cards());
      if (c >= count.size()) ++bad;
      else ++count[c];
    });
    uint64_t sum = 0;
    for (uint64_t c = 0; c < count.size(); ++c) {
      if (count[c] == 0 || count[c] != ix.unindex(c).multiplicity) ++bad;
      sum += count[c];
    }
    CHECK_EQ(bad, 0);
    CHECK_EQ(sum, uint64_t(space.size()));
    if (k == 4) {
      const CardMask flop = mask_of(cards_of("Kc7d2h"));
      std::vector<char> live(count.size(), 0);
      space.for_each_live(flop, [&](HandIndex, const HoleCards& h) { live[ix.index(h.cards())] = 1; });
      CHECK_EQ(std::count(live.begin(), live.end(), 1), 16429);
    }
  }
  std::printf("  [plo] PLO4 / PLO5 preflop classes exhaustive: %.2fs\n", seconds_since(t0));
}

// Hand classes on a fixed flop (§3.4 "hand symmetry on a fixed flop"): Burnside over the flop's stabilizer
// equals the number of distinct Waugh [4, 3] indices among the 211,876 live hands; the ratios are §3.4's; and
// summed over the 1,755 canonical flops the classes are the [4, 3] total, 204,461,673.
TEST(plo_counts_flop_symmetry) {
  const auto t0 = std::chrono::steady_clock::now();
  const HandSpace space(4);
  const RoundIndexer ix(RoundSpec{4, 3});
  struct Row {
    const char* flop;
    double ratio;
  };
  const Row rows[] = {{"AsKh7d", 1.00}, {"AsAh7d", 1.86}, {"AsKs7h", 1.89},
                      {"Ts9s8h", 1.89}, {"AsKs7s", 5.10}, {"AsAhAd", 4.84}};
  for (const Row& r : rows) {
    const auto flop = cards_of(r.flop);
    std::vector<uint64_t> ids;
    ids.reserve(211876);
    space.for_each_live(mask_of(flop), [&](HandIndex, const HoleCards& h) {
      std::array<Card, 7> c{h.c[0], h.c[1], h.c[2], h.c[3], flop[0], flop[1], flop[2]};
      ids.push_back(ix.index(c));
    });
    std::sort(ids.begin(), ids.end());
    const uint64_t distinct = uint64_t(std::unique(ids.begin(), ids.end()) - ids.begin());
    const uint64_t burnside = burnside_hands_on_board(flop, 4);
    CHECK_EQ(distinct, burnside);
    CHECK_NEAR(211876.0 / double(burnside), r.ratio, 0.005);
    std::printf("  [plo] %s: %llu hand classes (%.3fx)\n", r.flop, (unsigned long long)burnside,
                211876.0 / double(burnside));
  }
  const RoundIndexer& flops = flop_indexer();
  uint64_t total = 0;
  for (uint64_t i = 0; i < flops.total_classes(); ++i)
    total += burnside_hands_on_board(flops.unindex(i).canonical, 4);
  CHECK_EQ(total, uint64_t(204461673));
  CHECK_EQ(ix.total_classes(), uint64_t(204461673));
  std::printf("  [plo] flop symmetry: %.2fs\n", seconds_since(t0));
}

// Taxonomy of the 270,725 PLO4 hands (§6 PV0): rank multisets, suit patterns, pairing; and the range goldens of
// §3.5 as predicates (the grammar itself is PL2): at least two aces 6,961, exactly two 6,768, exactly two and
// double-suited 864. The precedence goldens of plo.md §4.1 (`:` and `!` at one level, left to right):
// `AA**!AAA*:$ds` = (AA**!AAA*):$ds = 864, while AA**!(AAA*:$ds) would be all of AA** because AAA*:$ds is empty;
// `$ds!AA**:KK**` = ($ds!AA**):KK** = 858, while $ds!(AA**:KK**) = 36,498. A short pattern is padded with `*`
// (plo.md §4.1): `QQ` = `QQ**` = 6,961.
TEST(plo_counts_taxonomy_and_range_goldens) {
  const HandSpace space(4);
  std::set<std::array<int, 4>> multisets;
  std::map<std::vector<int>, uint32_t> suit_pattern, rank_pattern;
  uint32_t aa_plus = 0, aa_exact = 0, aa_exact_ds = 0;
  uint32_t qq_short = 0, aaa_ds = 0, aa_minus_aaa_ds = 0, ds_minus_aa_kk = 0, ds_minus_aakk = 0;
  space.for_each_live(0, [&](HandIndex, const HoleCards& h) {
    std::array<int, 4> ranks{};
    std::array<int, 13> rc{};
    std::array<int, 4> sc{};
    for (int i = 0; i < 4; ++i) {
      ranks[size_t(i)] = rank_of(h.c[size_t(i)]);
      ++rc[size_t(rank_of(h.c[size_t(i)]))];
      ++sc[size_t(suit_of(h.c[size_t(i)]))];
    }
    std::sort(ranks.begin(), ranks.end());
    multisets.insert(ranks);
    std::vector<int> sp, rp;
    for (int n : sc)
      if (n) sp.push_back(n);
    for (int n : rc)
      if (n) rp.push_back(n);
    std::sort(sp.rbegin(), sp.rend());
    std::sort(rp.rbegin(), rp.rend());
    ++suit_pattern[sp];
    ++rank_pattern[rp];
    const int aces = rc[12];
    aa_plus += aces >= 2;
    aa_exact += aces == 2;
    const bool ds = sp == std::vector<int>{2, 2};
    aa_exact_ds += aces == 2 && ds;
    const int kings = rc[11];
    qq_short += rc[10] >= 2;                                       // QQ, padded to QQ**
    aaa_ds += aces >= 3 && ds;                                     // AAA*:$ds
    aa_minus_aaa_ds += aces >= 2 && !(aces >= 3 && ds);             // AA**!(AAA*:$ds), the rejected reading
    ds_minus_aa_kk += ds && aces < 2 && kings >= 2;                 // ($ds!AA**):KK**
    ds_minus_aakk += ds && !(aces >= 2 && kings >= 2);              // $ds!(AA**:KK**), the rejected reading
  });
  CHECK_EQ(multisets.size(), size_t(1820));
  CHECK_EQ(suit_pattern[(std::vector<int>{1, 1, 1, 1})], uint32_t(28561));   // rainbow
  CHECK_EQ(suit_pattern[(std::vector<int>{2, 1, 1})], uint32_t(158184));     // single-suited
  CHECK_EQ(suit_pattern[(std::vector<int>{2, 2})], uint32_t(36504));         // double-suited
  CHECK_EQ(suit_pattern[(std::vector<int>{3, 1})], uint32_t(44616));         // three of a suit
  CHECK_EQ(suit_pattern[(std::vector<int>{4})], uint32_t(2860));             // monotone
  CHECK_EQ(suit_pattern.size(), size_t(5));
  CHECK_EQ(rank_pattern[(std::vector<int>{1, 1, 1, 1})], uint32_t(183040));  // no pair
  CHECK_EQ(rank_pattern[(std::vector<int>{2, 1, 1})], uint32_t(82368));      // one pair
  CHECK_EQ(rank_pattern[(std::vector<int>{2, 2})], uint32_t(2808));          // two pair
  CHECK_EQ(rank_pattern[(std::vector<int>{3, 1})], uint32_t(2496));          // trips
  CHECK_EQ(rank_pattern[(std::vector<int>{4})], uint32_t(13));               // quads
  CHECK_EQ(rank_pattern.size(), size_t(5));
  CHECK_EQ(aa_plus, uint32_t(6961));
  CHECK_EQ(aa_exact, uint32_t(6768));
  CHECK_EQ(aa_exact_ds, uint32_t(864));
  CHECK_EQ(qq_short, uint32_t(6961));
  CHECK_EQ(aaa_ds, uint32_t(0));
  CHECK_EQ(aa_minus_aaa_ds, uint32_t(6961));
  CHECK_EQ(ds_minus_aa_kk, uint32_t(858));
  CHECK_EQ(ds_minus_aakk, uint32_t(36498));
}
