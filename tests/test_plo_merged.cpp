// PL1m flush-dead merged index (docs/design/pl1m.md §5-§7). The ranker is checked against references that
// share no code with it: a Burnside closed form for the counts, and a brute-force key (the merged form of the
// hand minimized over the board's 24-permutation stabilizer) whose classes must be in bijection with the local
// ids. Board classes come from board_indexer (E14's tested indexer). Seeds are fixed.
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <numeric>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/merged_index.hpp"
#include "merged_oracle.hpp"
#include "test_framework.hpp"

using namespace gs;
using gs::test::all_perms;
using gs::test::burnside_total;
using gs::test::NaiveBoard;
using gs::test::permute;

namespace {

std::vector<Card> cards_of(const char* text) {
  const auto c = parse_cards(text);
  CHECK(c.has_value());
  return c ? *c : std::vector<Card>{};
}

// Boards for the exhaustive checks: every live-suit pattern of each street, paired boards, and the extremes.
const char* const kFlops[] = {"AsKs7s", "AsKs7h", "AsKh7d", "AsAh7d", "AsAhAd", "Ts9s8h", "2c2d2h", "KhQh2c",
                              "7c7d7h", "AhKh2h", "5d4c3h"};
const char* const kTurns[] = {"AsKs7h2d", "AsKsQhJh", "AsKhQh2h", "AsKs7s2h", "AsKsQsJs", "AsKhQd2c",
                              "AsAhKsKh", "7c7d7h7s", "9s8s9h8h", "AcKd2c2d"};
const char* const kRivers[] = {"AsKsQs2h3d", "AsKhQd2c3s", "AsKsQsJsTs", "AsKsQsJh2c", "AcAdAhKcKd",
                               "6s5s5c2s2c", "2c2d3c3d4c", "AhKhQhJhTh", "9c9d9h9s2c", "AsKsQhJhTd"};

// The brute-force bijection on one board: every live hand's naive key <-> its local id, onto [0, size).
void check_board_bijection(const MergedIndexer& mi, const std::vector<Card>& board) {
  const MergedBoard mb = mi.prepare(board);
  const NaiveBoard nb(board);
  const HandSpace hs(mi.hole_cards());
  std::vector<std::pair<uint64_t, uint64_t>> key_of(mb.size(), {~0ull, ~0ull});
  std::vector<uint32_t> all(hs.live_count(mb.board_mask()));
  mb.rank_live(all);
  size_t i = 0, bad = 0;
  hs.for_each_live(mb.board_mask(), [&](HandIndex, const HoleCards& h) {
    const uint32_t l = mb.local(h);
    if (l >= mb.size() || all[i++] != l) {
      ++bad;
      return;
    }
    const auto k = nb.key(h);
    if (key_of[l].first == ~0ull) key_of[l] = k;
    else if (key_of[l] != k) ++bad;  // one local id for two naive classes
  });
  CHECK_EQ(bad, size_t(0));
  size_t unfilled = 0;
  for (const auto& k : key_of) unfilled += k.first == ~0ull;
  CHECK_EQ(unfilled, size_t(0));
  std::sort(key_of.begin(), key_of.end());
  CHECK(std::adjacent_find(key_of.begin(), key_of.end()) == key_of.end());  // one naive class, one local id
}

void check_board_round_trip(const MergedIndexer& mi, const std::vector<Card>& board) {
  const MergedBoard mb = mi.prepare(board);
  size_t bad = 0;
  for (uint32_t l = 0; l < mb.size(); ++l) {
    const MergedClass mc = mi.unindex(mb.offset() + l);
    if (mc.board_class != mb.board_class() || mc.local != l || (mc.hole.mask() & mask_of(mc.board)) ||
        mi.index(mc.hole.cards(), mc.board) != mb.offset() + l)
      ++bad;
  }
  CHECK_EQ(bad, size_t(0));
}

}  // namespace

TEST(plo_merged_counts) {
  // PLO4: plo_scope.md §5.1's scout counts; PLO5 / PLO6: new (pl1m.md §8), equal to the Burnside closed form.
  const uint64_t golden[3][3] = {{150111949ull, 338747110ull, 831758499ull},
                                 {1193164583ull, 1990430299ull, 3749037578ull},
                                 {7927364302ull, 9988569877ull, 14470208324ull}};
  const uint64_t boards[3] = {1755, 16432, 134459};
  for (int K = 4; K <= 6; ++K)
    for (int n = 3; n <= 5; ++n) {
      const MergedIndexer& mi = merged_indexer(K, n);
      CHECK_EQ(mi.total_classes(), golden[K - 4][n - 3]);
      CHECK_EQ(mi.board_classes(), boards[n - 3]);
      CHECK_EQ(burnside_total(K, n), golden[K - 4][n - 3]);
      uint64_t sum = 0;
      for (uint64_t b = 0; b < mi.board_classes(); ++b) sum += mi.classes_on_board(b);
      CHECK_EQ(sum, mi.total_classes());
      CHECK(MergedIndexer::id_space() == std::string_view("merged"));
    }
  // plo_scope.md §5.1: 75,543 of the 134,459 canonical rivers have no three-flush (there hands are rank
  // multisets).
  const MergedIndexer& r4 = merged_indexer(4, 5);
  const RoundIndexer& bi = board_indexer(5);
  uint64_t no_flush = 0;
  for (uint64_t b = 0; b < bi.total_classes(); ++b) {
    std::array<int, 4> cnt{};
    for (Card c : bi.unindex(b).canonical) ++cnt[size_t(suit_of(c))];
    no_flush += *std::max_element(cnt.begin(), cnt.end()) < 3;
  }
  CHECK_EQ(no_flush, uint64_t(75543));
  // AsKhQd2c3s: ranks A, K, Q, 3, 2 once each, all suits dead (cap 3 each): 4-multisets of 13 ranks with
  // multiplicity <= 3 for those five ranks and <= 4 otherwise = C(16, 4) - 5 = 1,815.
  CHECK_EQ(r4.prepare(cards_of("AsKhQd2c3s")).size(), 1815u);
}

TEST(plo_merged_brute_force_boards) {
  for (const char* b : kFlops) check_board_bijection(merged_indexer(4, 3), cards_of(b));
  for (const char* b : kTurns) check_board_bijection(merged_indexer(4, 4), cards_of(b));
  for (const char* b : kRivers) check_board_bijection(merged_indexer(4, 5), cards_of(b));
  std::mt19937_64 rng(11);
  for (int n = 3; n <= 5; ++n)
    for (int t = 0; t < 4; ++t) {
      std::vector<Card> deck(52);
      std::iota(deck.begin(), deck.end(), Card(0));
      std::shuffle(deck.begin(), deck.end(), rng);
      check_board_bijection(merged_indexer(4, n), std::vector<Card>(deck.begin(), deck.begin() + n));
    }
  // PLO5 / PLO6 on the boards with the largest stabilizers and live sets.
  check_board_bijection(merged_indexer(5, 3), cards_of("AsAhAd"));
  check_board_bijection(merged_indexer(5, 4), cards_of("9s8s9h8h"));
  check_board_bijection(merged_indexer(5, 5), cards_of("AsKsQsJh2c"));
  check_board_bijection(merged_indexer(6, 5), cards_of("2c2d3c3d4c"));
}

TEST(plo_merged_round_trip) {
  for (const char* b : kFlops) check_board_round_trip(merged_indexer(4, 3), cards_of(b));
  for (const char* b : kTurns) check_board_round_trip(merged_indexer(4, 4), cards_of(b));
  for (const char* b : kRivers) check_board_round_trip(merged_indexer(4, 5), cards_of(b));
  check_board_round_trip(merged_indexer(6, 3), cards_of("AsAhAd"));
}

TEST(plo_merged_round_trip_random) {
  // G2's unit-test part (pl1m.md §6): 200,000 random global ids per (K, n), the only round-trip coverage of the
  // streets without an exhaustive check (PLO5 turn / river, PLO6).
  std::mt19937_64 rng(5);
  for (int K = 4; K <= 6; ++K)
    for (int n = 3; n <= 5; ++n) {
      const MergedIndexer& mi = merged_indexer(K, n);
      size_t bad = 0;
      for (int t = 0; t < 200000; ++t) {
        const uint64_t id = t < 2 ? (t == 0 ? 0 : mi.total_classes() - 1) : rng() % mi.total_classes();
        const MergedClass mc = mi.unindex(id);
        if (mi.index(mc.hole.cards(), mc.board) != id || mc.hole.k != K) ++bad;
      }
      CHECK_EQ(bad, size_t(0));
      bool threw = false;
      try {
        (void)mi.unindex(mi.total_classes());
      } catch (const std::out_of_range&) {
        threw = true;
      }
      CHECK(threw);
    }
}

TEST(plo_merged_suit_invariance_and_lossless_map) {
  const auto perms = all_perms();
  std::mt19937_64 rng(7);
  for (int K = 4; K <= 6; ++K)
    for (int n = 3; n <= 5; ++n) {
      const MergedIndexer& mi = merged_indexer(K, n);
      const RoundIndexer lossless({uint8_t(K), uint8_t(n)});
      size_t bad = 0;
      for (int t = 0; t < 1500; ++t) {
        std::vector<Card> deck(52);
        std::iota(deck.begin(), deck.end(), Card(0));
        std::shuffle(deck.begin(), deck.end(), rng);
        const std::vector<Card> hole(deck.begin(), deck.begin() + K), board(deck.begin() + K, deck.begin() + K + n);
        const uint64_t id = mi.index(hole, board);
        for (const auto& p : perms) {
          std::vector<Card> ph, pb;
          for (Card c : hole) ph.push_back(permute(c, p));
          for (Card c : board) pb.push_back(permute(c, p));
          bad += mi.index(ph, pb) != id;
        }
        // The lossless class's canonical representative lands in the same merged class.
        std::vector<Card> hb(hole);
        hb.insert(hb.end(), board.begin(), board.end());
        const CanonicalResult cr = lossless.canonicalize(hb);
        const std::vector<Card> ch(cr.canonical.begin(), cr.canonical.begin() + K),
            cb(cr.canonical.begin() + K, cr.canonical.end());
        bad += mi.index(ch, cb) != id;
        const MergedClass back = mi.unindex(id);
        bad += mi.index(back.hole.cards(), back.board) != id;
      }
      CHECK_EQ(bad, size_t(0));
    }
}

TEST(plo_merged_examples_and_validation) {
  const MergedIndexer& f4 = merged_indexer(4, 3);
  const auto idx = [&](const MergedIndexer& mi, const char* hole, const char* board) {
    return mi.index(cards_of(hole), cards_of(board));
  };
  // Flop AhKs7h: live h, s; dead c, d. Suited dead cards merge with offsuit ones.
  CHECK_EQ(idx(f4, "8c7cAsQh", "AhKs7h"), idx(f4, "8d7cAsQh", "AhKs7h"));
  CHECK_EQ(idx(f4, "8c7cAsQh", "AhKs7h"), idx(f4, "8c7dAsQh", "AhKs7h"));
  // A live singleton keeps its suit: As (live) vs Ac (dead).
  CHECK(idx(f4, "AsQc9c8d", "AhKs7h") != idx(f4, "AcQc9c8d", "AhKs7h"));
  // Ranks still matter in dead suits.
  CHECK(idx(f4, "8c7cAsQh", "AhKs7h") != idx(f4, "8c6cAsQh", "AhKs7h"));
  // Turn KsQs7h2d: live s only. 9h and 9d (both dead) merge; 9s does not.
  const MergedIndexer& t4 = merged_indexer(4, 4);
  CHECK_EQ(idx(t4, "9hTc3c4d", "KsQs7h2d"), idx(t4, "9dTc3c4d", "KsQs7h2d"));
  CHECK(idx(t4, "9sTc3c4d", "KsQs7h2d") != idx(t4, "9dTc3c4d", "KsQs7h2d"));
  // River without a three-flush: every hand is its rank multiset.
  const MergedIndexer& r4 = merged_indexer(4, 5);
  CHECK_EQ(idx(r4, "AdAcKsKc", "AsKhQd2c3s"), idx(r4, "AcAhKdKc", "AsKhQd2c3s"));
  // Interchangeable live suits (AsAh7d: s and h): AsKs-with-Kh vs AhKh-with-Ks are one class.
  CHECK_EQ(idx(f4, "KsQsKhJc", "AsAh7d"), idx(f4, "KhQhKsJc", "AsAh7d"));
  CHECK(idx(f4, "KsQsKhJc", "AsAh7d") != idx(f4, "KsQsJhKc", "AsAh7d"));

  // index() = prepare().index() = rank_live entry; the global id range of a board.
  const auto board = cards_of("Ts9s8h");
  const MergedBoard mb = f4.prepare(board);
  CHECK_EQ(mb.offset(), f4.board_offset(mb.board_class()));
  CHECK_EQ(mb.size(), f4.classes_on_board(mb.board_class()));
  const HandSpace hs(4);
  std::vector<uint32_t> all(hs.live_count(mb.board_mask()));
  mb.rank_live(all);
  size_t i = 0, bad = 0;
  hs.for_each_live(mb.board_mask(), [&](HandIndex, const HoleCards& h) {
    bad += f4.index(h.cards(), board) != mb.offset() + all[i++];
  });
  CHECK_EQ(bad, size_t(0));
  std::vector<uint32_t> wrong(3);
  bool threw = false;
  try {
    mb.rank_live(wrong);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);

  auto throws = [](auto&& f) {
    try {
      f();
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  CHECK(throws([&] { (void)f4.index(cards_of("AsKsQs"), cards_of("2c3c4c")); }));      // 3 hole cards
  CHECK(throws([&] { (void)f4.index(cards_of("AsKsQsJs"), cards_of("2c3c4c5c")); }));  // 4 board cards
  CHECK(throws([&] { (void)f4.index(cards_of("AsKsQsJs"), cards_of("AsKd4c")); }));    // overlap
  CHECK(throws([&] { (void)f4.index(cards_of("AsAsQsJs"), cards_of("2c3c4c")); }));    // duplicate
  CHECK(throws([&] { (void)f4.prepare(cards_of("2c2c4c")); }));
  CHECK(throws([] { (void)MergedIndexer(2, 3); }));  // hold'em: the flush-dead rule assumes two hole cards play
  CHECK(throws([] { (void)MergedIndexer(4, 2); }));
  CHECK(throws([] { (void)merged_indexer(7, 3); }));

  // MergedBoard::local checks its precondition in every build: before, a PLO5 hand on a PLO4 board read past the
  // configuration table in Release, and a hand overlapping the board returned another hand's id.
  const auto hand = [](const char* text) {
    const auto h = parse_hole_cards(text);
    CHECK(h.has_value());
    return h ? *h : HoleCards{};
  };
  const MergedBoard b4 = f4.prepare(cards_of("AsKh7d"));
  CHECK(b4.local(hand("AdQs2c3c")) < b4.size());
  CHECK(throws([&] { (void)b4.local(hand("2d3d4d5d6d")); }));  // PLO5 hand, PLO4 board
  CHECK(throws([&] { (void)b4.index(hand("2d3d4d")); }));
  CHECK(throws([&] { (void)b4.local(hand("AsQs2c3c")); }));    // As is on the board
  CHECK(throws([&] { (void)merged_indexer(5, 3).prepare(cards_of("AsKh7d")).local(hand("AdQs2c3c")); }));
  HoleCards dup = hand("2c3c4c5c");
  dup.c[1] = dup.c[0];
  CHECK(throws([&] { (void)b4.local(dup); }));
  HoleCards no_card = hand("2c3c4c5c");
  no_card.c[3] = kNoCard;
  CHECK(throws([&] { (void)b4.local(no_card); }));
  const MergedBoard unprepared;
  CHECK(throws([&] { (void)unprepared.local(hand("2c3c4c5c")); }));
  std::vector<uint32_t> none;
  CHECK(throws([&] { unprepared.rank_live(none); }));
}

TEST(plo_merged_numbering_pinned) {
  // pl1m.md §3: the numbering is a contract. FNV-1a over the local ids of every live PLO4 hand (colex order) on
  // fixed boards, plus the first and last classes' representatives. A change here is a format change.
  auto fnv = [](const std::vector<uint32_t>& v) {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t x : v)
      for (int b = 0; b < 4; ++b) {
        h ^= (x >> (8 * b)) & 0xFFu;
        h *= 1099511628211ull;
      }
    return h;
  };
  const struct {
    int n;
    const char* board;
    uint64_t hash;
    uint64_t offset;
    uint32_t size;
  } pins[] = {{3, "AsKs7h", 0xb5917ef2d86da498ull, 70613800, 66718},
              {3, "AsAhAd", 0xd344143f10d751c6ull, 150068188, 43761},  // one dead suit: no merging (lossless 43,761)
              {4, "AsKhQh2h", 0xd0f5db74a36689b5ull, 40885540, 12200},
              {5, "AsKsQs2h3d", 0x4f925e32eb389515ull, 694448622, 12178}};
  for (const auto& p : pins) {
    const MergedBoard mb = merged_indexer(4, p.n).prepare(cards_of(p.board));
    std::vector<uint32_t> all(HandSpace(4).live_count(mb.board_mask()));
    mb.rank_live(all);
    CHECK_EQ(fnv(all), p.hash);
    CHECK_EQ(mb.offset(), p.offset);
    CHECK_EQ(mb.size(), p.size);
  }
}
