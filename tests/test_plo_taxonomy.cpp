// PL2 hand taxonomy and per-board categories (docs/design/pl2.md §4). The preflop shape is checked against the PV0
// taxonomy counts and against the range macros; OmahaBoardClassifier against a brute-force classifier written
// from the definitions: the oracle's five-card evaluator over every hole pair and board triple (made categories,
// nut flags, nut rank) and every unseen next card (draws), sharing no code with the library's tables.
#include <algorithm>
#include <array>
#include <cstdio>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/plo_ranking.hpp"
#include "gpusolver/plo_taxonomy.hpp"
#include "omaha_oracle.hpp"
#include "test_framework.hpp"

using namespace gs;
using gs::test::oracle_eval5;

namespace {

std::vector<Card> cards_of(const char* t) {
  const auto c = parse_cards(t);
  CHECK(c.has_value());
  return c ? *c : std::vector<Card>{};
}

// ---- Brute-force classifier, from pl2.md §4.2's text ----

struct Five {
  Card a, b;              // hole cards
  std::array<Card, 3> t;  // board cards
  uint32_t key;
};

// Made category of one five-card choice (non-nut straights and flushes; the caller applies the nut rule).
int brute_made(const Five& f, const std::vector<int>& distinct_desc) {
  const int cat = int(f.key >> 20);
  std::array<int, 13> cnt{};
  for (Card c : {f.a, f.b, f.t[0], f.t[1], f.t[2]}) ++cnt[size_t(rank_of(c))];
  const int ra = rank_of(f.a), rb = rank_of(f.b);
  const int b1 = distinct_desc[0], b2 = distinct_desc.size() > 1 ? distinct_desc[1] : -1;
  const auto rank_with = [&](int n) {
    for (int r = 12; r >= 0; --r)
      if (cnt[size_t(r)] == n) return r;
    return -1;
  };
  switch (cat) {
    case 1:
      return int(PloMade::kHighCard);
    case 2: {
      const int p = rank_with(2);
      if (ra == p && rb == p) {  // a pocket pair
        if (p > b1) return int(PloMade::kOverpair);
        if (b2 < 0 || p > b2) return int(PloMade::kPocketBelowTop);
        return int(PloMade::kUnderpair);
      }
      if (ra == p || rb == p)  // one hole card pairs the board
        return int(p == b1 ? PloMade::kTopPair : p == b2 ? PloMade::kSecondPair : PloMade::kLowPair);
      return int(PloMade::kBoardPair);
    }
    case 3: {
      // Which pairs use a hole card: two pairs each made of a hole card and a board card -> two pair (top two
      // when they are b1 and b2); otherwise one of the pairs is the board's.
      const int hole_pairs = (ra != rb && cnt[size_t(ra)] == 2) + (ra != rb && cnt[size_t(rb)] == 2);
      if (hole_pairs == 2)
        return int(std::max(ra, rb) == b1 && std::min(ra, rb) == b2 ? PloMade::kTopTwoPair : PloMade::kTwoPair);
      return int(PloMade::kTwoPairBoard);
    }
    case 4: {
      const int t = rank_with(3);
      const int from_hole = (ra == t) + (rb == t);
      if (from_hole == 2) return int(t == b1 ? PloMade::kTopSet : PloMade::kSet);
      return int(from_hole == 1 ? PloMade::kTrips : PloMade::kBoardTrips);
    }
    case 5:
      return int(PloMade::kStraight);
    case 6:
      return int(PloMade::kFlush);
    case 7:
      return int(PloMade::kFullHouse);
    case 8:
      return int(PloMade::kQuads);
    default:
      return int(PloMade::kStraightFlush);
  }
}

// Ranks of five cards form a straight (A-2-3-4-5 counts).
bool ranks_straight(std::array<int, 5> r) {
  std::sort(r.begin(), r.end());
  for (int i = 1; i < 5; ++i)
    if (r[size_t(i)] == r[size_t(i - 1)]) return false;
  return r[4] - r[0] == 4 || (r[4] == 12 && r[3] == 3 && r[0] == 0);
}
// Some two hole cards and three board cards are a straight by ranks.
bool has_straight(const HoleCards& h, const std::vector<Card>& board) {
  const size_t n = board.size();
  for (int a = 0; a < h.k; ++a)
    for (int b = a + 1; b < h.k; ++b)
      for (size_t i = 0; i < n; ++i)
        for (size_t j = i + 1; j < n; ++j)
          for (size_t l = j + 1; l < n; ++l)
            if (ranks_straight({rank_of(h.c[size_t(a)]), rank_of(h.c[size_t(b)]), rank_of(board[i]), rank_of(board[j]),
                                rank_of(board[l])}))
              return true;
  return false;
}
// Some two hole cards and three board cards share a suit.
bool has_flush(const HoleCards& h, const std::vector<Card>& board) {
  for (int s = 0; s < 4; ++s) {
    int hn = 0, bn = 0;
    for (int i = 0; i < h.k; ++i) hn += suit_of(h.c[size_t(i)]) == s;
    for (Card c : board) bn += suit_of(c) == s;
    if (hn >= 2 && bn >= 3) return true;
  }
  return false;
}

struct BruteBoard {
  std::vector<Card> board;
  std::vector<std::array<Card, 3>> triples;
  std::vector<int> distinct_desc;
  std::vector<uint32_t> values;  // distinct best keys of live pairs, ascending
  // Every live pair: its cards, its best key, and its best straight and flush keys with any triple (0 if none).
  struct Pair {
    CardMask mask;
    uint32_t best, straight, flush;
  };
  std::vector<Pair> pairs;
  CardMask mask = 0;

  explicit BruteBoard(std::vector<Card> b) : board(std::move(b)) {
    mask = mask_of(board);
    const size_t n = board.size();
    for (size_t i = 0; i < n; ++i)
      for (size_t j = i + 1; j < n; ++j)
        for (size_t l = j + 1; l < n; ++l) triples.push_back({board[i], board[j], board[l]});
    std::set<int> d;
    for (Card c : board) d.insert(rank_of(c));
    distinct_desc.assign(d.rbegin(), d.rend());
    std::set<uint32_t> vals;
    for (int a = 0; a < 52; ++a)
      for (int b = a + 1; b < 52; ++b) {
        if (has_card(mask, Card(a)) || has_card(mask, Card(b))) continue;
        Pair p{card_bit(Card(a)) | card_bit(Card(b)), 0, 0, 0};
        for (const auto& t : triples) {
          const uint32_t k = oracle_eval5(Card(a), Card(b), t[0], t[1], t[2]);
          if ((k >> 20) == 5) p.straight = std::max(p.straight, k);
          if ((k >> 20) == 6) p.flush = std::max(p.flush, k);
          p.best = std::max(p.best, k);
        }
        vals.insert(p.best);
        pairs.push_back(p);
      }
    values.assign(vals.begin(), vals.end());
    std::sort(pairs.begin(), pairs.end(), [](const Pair& x, const Pair& y) { return x.best > y.best; });
  }

  // The nut notions count card removal (pl2.md §4.2): only pairs of cards the hand does not hold beat it. Distinct
  // best keys above `best` of such pairs, and whether one makes a straight / flush above `best`.
  uint16_t nut_rank(const HoleCards& h, uint32_t best) const {
    uint16_t n = 0;
    uint32_t last = 0;
    for (const Pair& p : pairs) {  // best keys descending
      if (p.best <= best) break;
      if ((p.mask & h.mask()) || p.best == last) continue;
      last = p.best;
      ++n;
    }
    return n;
  }
  bool beaten(const HoleCards& h, uint32_t best, uint32_t Pair::*key) const {
    for (const Pair& p : pairs)
      if (!(p.mask & h.mask()) && p.*key > best) return true;
    return false;
  }

  // The categories every best five-card choice of the hand gives (a set: equal values could in principle come
  // from different choices), the best key, and the nut flags.
  void classify(const HoleCards& h, std::set<int>& made, uint32_t& best) const {
    best = 0;
    std::vector<Five> all;
    for (int a = 0; a < h.k; ++a)
      for (int b = a + 1; b < h.k; ++b)
        for (const auto& t : triples) {
          const Five f{h.c[size_t(a)], h.c[size_t(b)], t, oracle_eval5(h.c[size_t(a)], h.c[size_t(b)], t[0], t[1], t[2])};
          best = std::max(best, f.key);
          all.push_back(f);
        }
    for (const Five& f : all) {
      if (f.key != best) continue;
      int m = brute_made(f, distinct_desc);
      if (m == int(PloMade::kStraight) && !beaten(h, best, &Pair::straight)) m = int(PloMade::kNutStraight);
      if (m == int(PloMade::kFlush) && !beaten(h, best, &Pair::flush)) m = int(PloMade::kNutFlush);
      made.insert(m);
    }
  }

  // Draw flags and straight outs by enumerating the next card (flop and turn); the backdoor flush by the suit
  // counts (two more cards of one suit: board one, hand two or more).
  uint16_t draws(const HoleCards& h, int cat, int& outs) const {
    uint16_t f = 0;
    outs = 0;
    const int n = int(board.size());
    std::array<int, 4> hs{}, bs{};
    for (int i = 0; i < h.k; ++i) ++hs[size_t(suit_of(h.c[size_t(i)]))];
    for (Card c : board) ++bs[size_t(suit_of(c))];
    if (n < 5) {
      std::set<int> out_ranks;
      bool flush_next = false;
      std::set<int> fd_suits;
      for (int c = 0; c < 52; ++c) {
        if (has_card(mask | h.mask(), Card(c))) continue;
        std::vector<Card> next = board;
        next.push_back(Card(c));
        if (cat < 5 && has_straight(h, next)) {
          out_ranks.insert(rank_of(Card(c)));
          ++outs;
        }
        if (cat < 6 && has_flush(h, next)) {
          flush_next = true;
          fd_suits.insert(suit_of(Card(c)));
        }
      }
      if (flush_next) f |= kPloFlushDraw;
      for (int s : fd_suits) {
        int top = -1;  // the highest rank of the suit not on the board
        for (int r = 12; r >= 0 && top < 0; --r)
          if (!has_card(mask, make_card(r, s))) top = r;
        if (has_card(h.mask(), make_card(top, s))) f |= kPloNutFlushDraw;
      }
      if (n == 3 && !flush_next && cat < 6)
        for (int s = 0; s < 4; ++s)
          if (bs[size_t(s)] == 1 && hs[size_t(s)] >= 2) f |= kPloBackdoorFlush;
      const size_t nr = out_ranks.size();
      if (nr == 1) f |= kPloGutshot;
      if (nr == 2) f |= kPloOpenEnded;
      if (nr >= 3) f |= kPloWrap;
    }
    for (int s = 0; s < 4; ++s) {
      if (bs[size_t(s)] < (n == 5 ? 3 : 2)) continue;
      for (int r = 12; r >= 0; --r)
        if (!has_card(mask, make_card(r, s))) {
          if (has_card(h.mask(), make_card(r, s))) f |= kPloNutFlushBlocker;
          break;
        }
    }
    return f;
  }
};

// Every `stride`-th hand of `space` on `board`: the library's category equals the brute force.
void check_board(const HandSpace& space, const char* board_text, int stride) {
  const auto board = cards_of(board_text);
  const OmahaBoardClassifier cls(board);
  const BruteBoard bb(board);
  CHECK_EQ(cls.values().size(), bb.values.size());
  int bad = 0, n = 0;
  std::map<int, int> seen;
  uint64_t i = 0;
  space.for_each_live(bb.mask, [&](HandIndex, const HoleCards& h) {
    if (i++ % uint64_t(stride)) return;
    ++n;
    const PloHandCategory got = cls.classify(h);
    std::set<int> made;
    uint32_t best = 0;
    bb.classify(h, made, best);
    int outs = 0;
    uint16_t want = bb.draws(h, int(best >> 20), outs);
    const uint16_t nut_rank = bb.nut_rank(h, best);
    if (nut_rank == 0) want |= kPloNuts;
    const bool ok = made.count(got.made) && got.draws == want && got.nut_rank == nut_rank &&
                    (want & (kPloGutshot | kPloOpenEnded | kPloWrap) ? got.straight_outs == outs : true);
    ++seen[got.made];
    if (!ok && bad++ < 5)
      std::fprintf(stderr, "  %s on %s: made %d (brute %d), draws %x (brute %x), nut rank %d (%d), outs %d (%d)\n",
                   hole_cards_string(h).c_str(), board_text, got.made, made.empty() ? -1 : *made.begin(), got.draws,
                   want, got.nut_rank, nut_rank, got.straight_outs, outs);
  });
  CHECK_EQ(bad, 0);
  // A hand touching the board is uncategorized.
  std::vector<Card> touching = {board[0]};
  for (int c = 0; c < 52 && int(touching.size()) < space.cards(); ++c)
    if (!has_card(bb.mask, Card(c))) touching.push_back(Card(c));
  CHECK(cls.classify(*make_hole_cards(touching)).made == kPloNoCategory);
  CHECK(n > 0);
}

}  // namespace

// The preflop shape over all 270,725 PLO4 hands: PV0's taxonomy counts, and the same sets as the range macros.
TEST(plo_taxonomy_preflop_shape) {
  const HandSpace sp(4);
  std::map<PairClass, uint32_t> pairs;
  std::map<SuitClass, uint32_t> suits;
  std::set<std::pair<int, int>> top2;
  std::vector<float> ds(sp.size()), ss(sp.size()), r(sp.size()), np(sp.size()), p1(sp.size()), p2(sp.size()),
      g0(sp.size()), g1(sp.size()), g2(sp.size()), bw(sp.size());
  PloRangeExpr::parse("$ds", 4).evaluate(ds);
  PloRangeExpr::parse("$ss", 4).evaluate(ss);
  PloRangeExpr::parse("$r", 4).evaluate(r);
  PloRangeExpr::parse("$np", 4).evaluate(np);
  PloRangeExpr::parse("$1p", 4).evaluate(p1);
  PloRangeExpr::parse("$2p", 4).evaluate(p2);
  PloRangeExpr::parse("$0g", 4).evaluate(g0);
  PloRangeExpr::parse("$1g", 4).evaluate(g1);
  PloRangeExpr::parse("$2g", 4).evaluate(g2);
  PloRangeExpr::parse("[A-T][A-T][A-T][A-T]", 4).evaluate(bw);
  int bad = 0;
  sp.for_each_live(0, [&](HandIndex i, const HoleCards& h) {
    const HandShape s = hand_shape(h);
    ++pairs[s.pair];
    ++suits[s.suits];
    top2.insert({s.high, s.second});
    bad += (s.suits == SuitClass::kDoubleSuited) != (ds[i] > 0);
    bad += (s.suits == SuitClass::kSingleSuited) != (ss[i] > 0);
    bad += (s.suits == SuitClass::kRainbow) != (r[i] > 0);
    bad += (s.pair == PairClass::kNoPair) != (np[i] > 0);
    bad += (s.pair == PairClass::kOnePair) != (p1[i] > 0);
    bad += (s.pair == PairClass::kTwoPair) != (p2[i] > 0);
    bad += (s.gaps == 0) != (g0[i] > 0);
    bad += (s.gaps == 1) != (g1[i] > 0);
    bad += (s.gaps == 2) != (g2[i] > 0);
    bad += (s.broadways == 4) != (bw[i] > 0);
  });
  CHECK_EQ(bad, 0);
  CHECK_EQ(pairs[PairClass::kNoPair], uint32_t(183040));
  CHECK_EQ(pairs[PairClass::kOnePair], uint32_t(82368));
  CHECK_EQ(pairs[PairClass::kTwoPair], uint32_t(2808));
  CHECK_EQ(pairs[PairClass::kTrips], uint32_t(2496));
  CHECK_EQ(pairs[PairClass::kQuads], uint32_t(13));
  CHECK_EQ(suits[SuitClass::kRainbow], uint32_t(28561));
  CHECK_EQ(suits[SuitClass::kSingleSuited], uint32_t(158184));
  CHECK_EQ(suits[SuitClass::kDoubleSuited], uint32_t(36504));
  CHECK_EQ(suits[SuitClass::kThreeSuited], uint32_t(44616));
  CHECK_EQ(suits[SuitClass::kMonotone], uint32_t(2860));
  CHECK_EQ(top2.size(), size_t(13 + 78));  // pairs of the top rank (AA..22) and 78 two-rank tops
  const HandShape s = hand_shape(*parse_hole_cards("AsKhQdJc"));
  CHECK(s.high == 12 && s.second == 11 && s.gaps == 0 && s.broadways == 4 && s.pair == PairClass::kNoPair &&
        s.suits == SuitClass::kRainbow);
  CHECK(pair_class_key(PairClass::kTwoPair) == "two_pair" && suit_class_key(SuitClass::kThreeSuited) == "three_suited");
  // The preflop class sizes sum to the space (PLO4: 16,432 classes).
  uint64_t total = 0;
  for (uint32_t n : preflop_class_sizes(4)) total += n;
  CHECK_EQ(total, uint64_t(270725));
  CHECK_EQ(preflop_class_count(4), uint32_t(16432));
}

// The category tables: ids in order, keys unique, the draw-class precedence.
TEST(plo_taxonomy_category_tables) {
  std::set<std::string_view> keys;
  for (size_t i = 0; i < plo_made_defs().size(); ++i) {
    CHECK_EQ(int(plo_made_defs()[i].id), int(i));
    keys.insert(plo_made_defs()[i].key);
  }
  CHECK_EQ(keys.size(), size_t(kNumPloMade));
  for (size_t i = 0; i < plo_draw_flag_defs().size(); ++i) CHECK_EQ(int(plo_draw_flag_defs()[i].id), int(i));
  for (size_t i = 0; i < plo_draw_class_defs().size(); ++i) CHECK_EQ(int(plo_draw_class_defs()[i].id), int(i));
  CHECK(plo_draw_class_of(kPloFlushDraw | kPloGutshot) == PloDrawClass::kComboDraw);
  CHECK(plo_draw_class_of(kPloFlushDraw | kPloNutFlushDraw) == PloDrawClass::kNutFlushDraw);
  CHECK(plo_draw_class_of(kPloFlushDraw) == PloDrawClass::kFlushDraw);
  CHECK(plo_draw_class_of(kPloWrap | kPloBackdoorFlush) == PloDrawClass::kWrap);
  CHECK(plo_draw_class_of(kPloOpenEnded) == PloDrawClass::kOpenEnded);
  CHECK(plo_draw_class_of(kPloGutshot | kPloNuts) == PloDrawClass::kGutshot);
  CHECK(plo_draw_class_of(kPloBackdoorFlush) == PloDrawClass::kBackdoorFlush);
  CHECK(plo_draw_class_of(kPloNuts | kPloNutFlushBlocker) == PloDrawClass::kNoDraw);
}

// Hand-picked hands with known categories.
TEST(plo_taxonomy_examples) {
  struct Ex {
    const char* board;
    const char* hand;
    PloMade made;
    uint16_t draws_mask;  // flags that must be set
  };
  const std::vector<Ex> ex = {
      {"AhKh2c", "AsAdKsKd", PloMade::kTopSet, kPloNuts},
      {"AhKh2c", "KsKd7c8c", PloMade::kSet, 0},
      {"AhKh2c", "AsKd7c8c", PloMade::kTopTwoPair, 0},
      {"AhKh2c", "As2d7c8c", PloMade::kTwoPair, 0},
      {"AhKh2c", "QhJh9s8s", PloMade::kHighCard, kPloFlushDraw | kPloNutFlushDraw | kPloGutshot},  // a T: AKQJT
      {"9h8h2c", "JhTh7s6s", PloMade::kHighCard, kPloFlushDraw | kPloWrap},  // out ranks 5, 6, 7, T, J, Q
      {"7c7d2h", "AsAhKdQd", PloMade::kTwoPairBoard, 0},
      {"7c7d2h", "7s3h4d5c", PloMade::kTrips, 0},
      {"7c7d7h", "AsKsQdJd", PloMade::kBoardTrips, 0},
      {"Kc8d2h", "QsQhJdTd", PloMade::kPocketBelowTop, 0},
      {"Kc8d2h", "5s5hJdTd", PloMade::kUnderpair, 0},
      {"Kc8d2h", "AsAhJdTd", PloMade::kOverpair, 0},
      {"Kc8d2h", "8s7hJdTd", PloMade::kSecondPair, 0},
      {"Kc8d2h", "2s7hJdTd", PloMade::kLowPair, 0},
      {"KcKd2h", "AsQh9d7c", PloMade::kBoardPair, 0},
      {"Ts9h8c", "QsJh2d3c", PloMade::kNutStraight, kPloNuts},
      {"Ts9h8c", "7s6h2d3c", PloMade::kStraight, 0},
      {"Ts9s8s", "AsKd2d3c", PloMade::kHighCard, kPloNutFlushBlocker},
      {"Ts9s8s2d", "AsKs4d5c", PloMade::kNutFlush, 0},
      {"Ts9s8s2d", "Ks3s4d5c", PloMade::kFlush, 0},     // AsQs beats it
      {"Ts9s8s2d", "As3s4d5c", PloMade::kNutFlush, 0},  // every better flush (AsKs ...) needs the As it holds
      {"Ks7s2s4d", "As3s9c8d", PloMade::kNutFlush, kPloNuts},  // no straight flush or full house possible
      {"KcKdKh2s", "AsAd3c4h", PloMade::kFullHouse, 0},
      {"KcKdKh2s", "KsAd4c5h", PloMade::kQuads, kPloNuts},  // the ace kicker: Ks3d is quads but not the nuts
      {"8h9hTh2c3d", "JhQh4c5d", PloMade::kStraightFlush, kPloNuts},
      {"AhKhQhJhTh", "2c3c4c5c", PloMade::kHighCard, 0},  // the board never plays: two of 2-5 with A K Q
  };
  for (const Ex& e : ex) {
    const OmahaBoardClassifier cls(cards_of(e.board));
    const PloHandCategory c = cls.classify(*parse_hole_cards(e.hand));
    if (c.made != uint8_t(e.made) || (c.draws & e.draws_mask) != e.draws_mask)
      std::fprintf(stderr, "  %s on %s: made %d (want %d), draws %x (want %x set)\n", e.hand, e.board, c.made,
                   int(e.made), c.draws, e.draws_mask);
    CHECK_EQ(int(c.made), int(e.made));
    CHECK_EQ(c.draws & e.draws_mask, e.draws_mask);
  }
  // Card removal (pl2.md §4.2): the nut notions count only what hole cards the hand does not hold can make.
  {
    const OmahaBoardClassifier cls(cards_of("Ks7s2s4d"));
    const PloHandCategory nut = cls.classify(*parse_hole_cards("As3s9c8d"));
    CHECK_EQ(int(nut.nut_rank), 0);
    CHECK(nut.rank < cls.nut_value());  // the board's best value (AsQs) needs the As
    const PloHandCategory ks = cls.classify(*parse_hole_cards("KhKc9c8d"));  // a set: AsXs flushes beat it
    CHECK(ks.nut_rank > 0 && !(ks.draws & kPloNuts));
    // The same flush without the As blocker is beaten by every AsXs flush with X above 3.
    const PloHandCategory q3 = cls.classify(*parse_hole_cards("Qs3s9c8d"));
    CHECK_EQ(int(q3.made), int(PloMade::kFlush));
    CHECK(q3.nut_rank > 0 && !(q3.draws & kPloNuts));
  }
  {
    // PLO5 with all four jacks: J7 makes the jack-high straight, and QJ (the board's best straight) needs a jack.
    const OmahaBoardClassifier cls(cards_of("Ts9h8c"));
    const PloHandCategory c = cls.classify(*parse_hole_cards("JsJhJdJc7s"));
    CHECK_EQ(int(c.made), int(PloMade::kNutStraight));
    CHECK(c.draws & kPloNuts);
    CHECK_EQ(int(c.nut_rank), 0);
    const PloHandCategory c3 = cls.classify(*parse_hole_cards("JsJhJd7s2c"));  // Jc left: QcJc beats it
    CHECK_EQ(int(c3.made), int(PloMade::kStraight));
    CHECK(c3.nut_rank > 0);
  }
}

// Against the brute force: every hand on adversarial boards (every 3rd / 7th on flops and turns, where the draw
// enumeration is slower) and random boards; PLO5 on two boards.
TEST(plo_taxonomy_vs_brute_force) {
  const HandSpace sp4(4);
  for (const char* b : {"AhKhQhJhTh", "2c2d3c3d4c", "KcKdKhKs2c", "5c6d7h8s9c", "AhKh7h2h9c", "7c7d2h2s7h",
                        "9s8s7s2d2h", "Ac5c4d3h2s"})
    check_board(sp4, b, 5);
  for (const char* b : {"KcKdKhKs", "AhKhQhJh", "5c6d7h8s", "2c2d3c3d", "Ac2c3c4d", "Ts9h8c7d"}) check_board(sp4, b, 11);
  for (const char* b : {"AhKhQh", "7c7d7h", "2c3c4c", "AsAhKd", "5c6d7h", "Ac2d3h", "9h8h2c", "Kc8d2h"})
    check_board(sp4, b, 13);
  std::mt19937_64 rng(99);
  for (int t = 0; t < 9; ++t) {
    CardMask used = 0;
    std::string text;
    for (int i = 0; i < 3 + t % 3;) {
      const Card c = Card(rng() % 52);
      if (has_card(used, c)) continue;
      used |= card_bit(c);
      text += card_string(c);
      ++i;
    }
    check_board(sp4, text.c_str(), 17);
  }
  const HandSpace sp5(5);
  check_board(sp5, "9h8h2c", 211);
  check_board(sp5, "Ts9s8s2d", 199);
}
