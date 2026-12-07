// E6: hand ranks, the nlhe/1 hand-category classifier and blocker masks
// (include/gpusolver/hand_categories.hpp).
//
// The classifier is checked three ways:
//  1. against a brute-force classifier written here from the text of gui_contracts.md §4.2: its own five-card
//     evaluator (no OMPEval), five-card subsets for "a hand with a hole card that beats the board", and card
//     enumeration for out ranks and backdoors; every combo of many random flops, turns and rivers;
//  2. a hand-written board suite of the tricky cases (paired / trips / quads boards, counterfeits, wheel and
//     broadway, flush and straight flush on board, backdoor versus real draws, combo draws, overcards, ace
//     high, gutshot versus open-ended versus double gutshot); the C7 vectors are checked in
//     tests/api/test_api_e6.cpp through classify_board();
//  3. invariance: a suit permutation of the board permutes the answer, the order of the board cards does not
//     matter.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_categories.hpp"
#include "test_framework.hpp"

namespace {

using gs::Card;
using gs::HandCategory;
using gs::Hole;
using M = gs::api::MadeCategory;
namespace api = gs::api;

std::vector<Card> cards(const char* s) { return *gs::parse_cards(s); }
Hole hole(const char* s) {
  const auto c = cards(s);
  return Hole{c[0], c[1]};
}

// ---------------------------------------------------------------------------------------------------------
// Brute-force reference (independent of OMPEval and of the classifier's bit tricks)
// ---------------------------------------------------------------------------------------------------------

// Hand key: {class, tie-break ranks...}, compared lexicographically; a shorter key with an equal prefix is
// lower (a missing card is the worst kicker), as for partial boards. Ranks 0..12 = 2..A.
struct Key {
  std::array<int, 7> v{};
  int n = 0;
  bool operator<(const Key& o) const {
    return std::lexicographical_compare(v.begin(), v.begin() + n, o.v.begin(), o.v.begin() + o.n);
  }
  bool operator>(const Key& o) const { return o < *this; }
  int cls() const { return v[0]; }
};
enum { kHigh = 1, kPair, kTwoPair, kTrips, kStraight, kFlush, kFullHouse, kQuads, kStraightFlush };

// Top rank of a five-distinct-rank straight, or -1. The wheel's top is the five (rank 3).
int straight_top(const std::vector<int>& ranks_desc) {
  if (ranks_desc.size() != 5) return -1;
  bool run = true;
  for (int i = 1; i < 5; ++i) run = run && ranks_desc[size_t(i)] == ranks_desc[size_t(i - 1)] - 1;
  if (run) return ranks_desc[0];
  if (ranks_desc == std::vector<int>{12, 3, 2, 1, 0}) return 3;
  return -1;
}

// 1 to 5 cards.
Key eval_small(const std::vector<Card>& cs) {
  int cnt[13] = {};
  for (Card c : cs) ++cnt[gs::rank_of(c)];
  // groups: (count, rank) sorted by count then rank, descending
  std::vector<std::pair<int, int>> g;
  for (int r = 12; r >= 0; --r)
    if (cnt[r]) g.push_back({cnt[r], r});
  std::stable_sort(g.begin(), g.end(), [](auto a, auto b) { return a.first > b.first; });
  bool flush = cs.size() == 5;
  for (Card c : cs) flush = flush && gs::suit_of(c) == gs::suit_of(cs[0]);
  std::vector<int> distinct;
  for (auto [n, r] : g) distinct.push_back(r);
  std::vector<int> desc = distinct;
  std::sort(desc.rbegin(), desc.rend());
  const int st = g.size() == 5 ? straight_top(desc) : -1;
  Key k;
  auto put = [&](int x) { k.v[size_t(k.n++)] = x; };
  if (st >= 0 && flush) {
    put(kStraightFlush);
    put(st);
    return k;
  }
  int cls = kHigh;
  if (g[0].first == 4)
    cls = kQuads;
  else if (g[0].first == 3 && g.size() > 1 && g[1].first == 2)
    cls = kFullHouse;
  else if (flush)
    cls = kFlush;
  else if (st >= 0)
    cls = kStraight;
  else if (g[0].first == 3)
    cls = kTrips;
  else if (g[0].first == 2 && g.size() > 1 && g[1].first == 2)
    cls = kTwoPair;
  else if (g[0].first == 2)
    cls = kPair;
  put(cls);
  if (cls == kStraight) {
    put(st);
    return k;
  }
  for (auto [n, r] : g) put(r);
  return k;
}

struct Sub {
  Key key;
  bool with_hole;
  std::vector<Card> cs;
};

std::vector<Sub> five_subsets(const std::vector<Card>& all, Card a, Card b) {
  std::vector<Sub> out;
  const int n = int(all.size());
  for (int m = 0; m < (1 << n); ++m) {
    if (__builtin_popcount(unsigned(m)) != 5) continue;
    Sub s;
    s.with_hole = false;
    for (int i = 0; i < n; ++i)
      if (m >> i & 1) {
        s.cs.push_back(all[size_t(i)]);
        s.with_hole = s.with_hole || all[size_t(i)] == a || all[size_t(i)] == b;
      }
    s.key = eval_small(s.cs);
    out.push_back(std::move(s));
  }
  return out;
}

Key board_best(const std::vector<Card>& board) { return eval_small(board); }  // 3 to 5 cards

// True when the rank set (bit r) holds a straight (wheel included) that `base` does not.
bool new_straight(uint32_t ranks, uint32_t base) {
  for (int top = 3; top <= 12; ++top) {
    uint32_t w = 0;
    for (int i = 0; i < 5; ++i) {
      const int r = top - i;
      w |= 1u << (r < 0 ? 12 : r);  // top 3 (the five): 5, 4, 3, 2 and the ace
    }
    if ((ranks & w) == w && (base & w) != w) return true;
  }
  return false;
}

HandCategory brute(const std::vector<Card>& board, Hole h) {
  const Card a = h.c1, b = h.c2;
  for (Card c : board)
    if (c == a || c == b) return {};
  std::vector<Card> all = board;
  all.push_back(a);
  all.push_back(b);
  const Key bb = board_best(board);
  const auto subs = five_subsets(all, a, b);
  const int ra = gs::rank_of(a), rb = gs::rank_of(b);
  int bcnt[13] = {};
  for (Card c : board) ++bcnt[gs::rank_of(c)];
  std::vector<int> bd;  // distinct board ranks, high to low
  for (int r = 12; r >= 0; --r)
    if (bcnt[r]) bd.push_back(r);
  auto brank = [&](size_t i) { return i < bd.size() ? bd[i] : -100; };

  auto exists = [&](int cls) {
    for (const Sub& s : subs)
      if (s.with_hole && s.key.cls() == cls && s.key > bb) return true;
    return false;
  };
  uint8_t made = 255;
  if (exists(kStraightFlush)) made = uint8_t(M::kStraightFlush);
  if (made == 255)
    for (const Sub& s : subs) {
      if (s.key.cls() != kQuads) continue;
      const int q = s.key.v[1];
      if (q == ra || q == rb) made = uint8_t(M::kQuads);  // the four include a hole card
    }
  if (made == 255 && exists(kFullHouse)) {
    made = uint8_t(M::kFullHouse);
    for (const Sub& s : subs)
      if (s.with_hole && s.key.cls() == kFullHouse && s.key > bb && s.key.v[1] == brank(0))
        made = uint8_t(M::kTopFullHouse);
  }
  if (made == 255 && exists(kFlush)) made = uint8_t(M::kFlush);
  if (made == 255 && exists(kStraight)) made = uint8_t(M::kStraight);
  if (made == 255) {
    const bool pocket = ra == rb;
    const int hi = std::max(ra, rb), lo = std::min(ra, rb);
    int top_kicker = -1;
    for (int r = 12; r >= 0 && top_kicker < 0; --r)
      if (!bcnt[r]) top_kicker = r;
    auto pairs = [&](int r) { return !pocket && (ra == r || rb == r) && bcnt[r] > 0; };
    auto other = [&](int r) { return ra == r ? rb : ra; };
    if (pocket && bcnt[ra] == 1)
      made = uint8_t(M::kSet);
    else if (!pocket && (bcnt[ra] == 2 || bcnt[rb] == 2))
      made = uint8_t(M::kTrips);
    else if (!pocket && bcnt[ra] && bcnt[rb])
      made = uint8_t(M::kTwoPair);
    else if (pocket && ra > brank(0))
      made = uint8_t(M::kOverpair);
    else if (pairs(brank(0)) && other(brank(0)) == top_kicker)
      made = uint8_t(M::kTopPairTopKicker);
    else if (pairs(brank(0)))
      made = uint8_t(M::kTopPair);
    else if (pocket && ((ra < brank(0) && ra > brank(1)) || bd.size() == 1))
      made = uint8_t(M::kPocketBelowTopPair);
    else if (pairs(brank(1)))
      made = uint8_t(M::kSecondPair);
    else if (pairs(brank(2)))
      made = uint8_t(M::kThirdPair);
    else if (pocket && ra < brank(1))
      made = uint8_t(M::kUnderpair);
    else if (!pocket && ((bcnt[hi] && hi < brank(2)) || (bcnt[lo] && lo < brank(2))))
      made = uint8_t(M::kLowPair);
    else if (hi == 12)
      made = uint8_t(M::kAceHigh);
    else if (hi == 11)
      made = uint8_t(M::kKingHigh);
    else
      made = uint8_t(M::kNothing);
  }

  uint16_t f = 0;
  if (board.size() < 5) {
    const bool flop = board.size() == 3;
    if (made < uint8_t(M::kFlush)) {
      for (int s = 0; s < 4; ++s) {
        int n = 0, top_hole = -1;
        for (Card c : all)
          if (gs::suit_of(c) == s) ++n;
        for (Card c : {a, b})
          if (gs::suit_of(c) == s) top_hole = std::max(top_hole, gs::rank_of(c));
        if (top_hole < 0) continue;
        int nut = -1;
        for (int r = 12; r >= 0 && nut < 0; --r)
          if (std::find(board.begin(), board.end(), gs::make_card(r, s)) == board.end()) nut = r;
        if (n == 4) {
          f |= api::kDrawFlush;
          if (top_hole == nut) f |= api::kDrawNutFlush;
        }
      }
      if (flop && !(f & api::kDrawFlush))
        for (int s = 0; s < 4; ++s) {
          int n = 0;
          bool hole_s = gs::suit_of(a) == s || gs::suit_of(b) == s;
          for (Card c : all) n += gs::suit_of(c) == s;
          if (n == 3 && hole_s) f |= api::kDrawBackdoorFlush;
        }
    }
    if (made < uint8_t(M::kStraight)) {
      uint32_t ar = 0, br = 0;
      for (Card c : all) ar |= 1u << gs::rank_of(c);
      for (Card c : board) br |= 1u << gs::rank_of(c);
      std::set<int> out_ranks;
      for (Card c = 0; c < 52; ++c) {
        if (std::find(all.begin(), all.end(), c) != all.end()) continue;  // seen
        const uint32_t r = 1u << gs::rank_of(c);
        if (new_straight(ar | r, br | r)) out_ranks.insert(gs::rank_of(c));
      }
      if (out_ranks.size() >= 2) f |= api::kDraw8OutStraight;
      if (out_ranks.size() == 1) f |= api::kDraw4OutStraight;
      if (flop && out_ranks.empty()) {
        bool any = false;
        for (int r1 = 0; r1 < 13 && !any; ++r1)
          for (int r2 = r1 + 1; r2 < 13 && !any; ++r2) {
            int unseen1 = 0, unseen2 = 0;
            for (int s = 0; s < 4; ++s) {
              unseen1 += std::find(all.begin(), all.end(), gs::make_card(r1, s)) == all.end();
              unseen2 += std::find(all.begin(), all.end(), gs::make_card(r2, s)) == all.end();
            }
            if (!unseen1 || !unseen2) continue;
            const uint32_t two = (1u << r1) | (1u << r2);
            any = new_straight(ar | two, br | two);
          }
        if (any) f |= api::kDrawBackdoorStraight;
      }
    }
    if (made <= uint8_t(M::kAceHigh) && ra > brank(0) && rb > brank(0)) f |= api::kDrawOvercards;
  }
  return {made, f};
}

const char* kMadeKeys[] = {"nothing",     "king_high",
                           "ace_high",    "low_pair",
                           "underpair",   "third_pair",
                           "second_pair", "pp_below_top_pair",
                           "top_pair",    "top_pair_top_kicker",
                           "overpair",    "two_pair",
                           "trips",       "set",
                           "straight",    "flush",
                           "fullhouse",   "top_fullhouse",
                           "quads",       "straight_flush"};

std::string describe(HandCategory c) {
  std::string s = c.made == 255 ? "blocked" : kMadeKeys[c.made];
  s += " draws=" + std::to_string(c.draws);
  return s;
}

std::string board_string(const std::vector<Card>& b) {
  std::string s;
  for (Card c : b) s += gs::card_string(c);
  return s;
}

std::vector<Card> random_board(std::mt19937_64& rng, int n) {
  std::vector<Card> deck(52);
  for (int i = 0; i < 52; ++i) deck[size_t(i)] = Card(i);
  std::shuffle(deck.begin(), deck.end(), rng);
  return {deck.begin(), deck.begin() + n};
}

// Compares the classifier with the brute force on every combo of `board`; returns the mismatches.
int compare_board(const std::vector<Card>& board, int& printed) {
  const gs::BoardClassifier bc(board);
  std::array<uint8_t, gs::kNumCombos> made{};
  std::array<uint16_t, gs::kNumCombos> draws{};
  bc.classify_all(made, draws);
  int bad = 0;
  for (int i = 0; i < gs::kNumCombos; ++i) {
    const Hole h = gs::combo_hole(i);
    const HandCategory want = brute(board, h);
    const HandCategory got{made[size_t(i)], draws[size_t(i)]};
    if (!(got == bc.classify(h))) ++bad;
    if (got == want) continue;
    ++bad;
    if (printed++ < 10)
      std::fprintf(stderr, "  %s %s: classifier %s, brute force %s\n", board_string(board).c_str(),
                   gs::hole_string(h).c_str(), describe(got).c_str(), describe(want).c_str());
  }
  return bad;
}

}  // namespace

TEST(hand_rank_matches_categories) {
  using gs::HandClass;
  auto cls = [](const char* s) { return gs::hand_class(gs::hand_rank(std::span<const Card>(cards(s)))); };
  CHECK(cls("AsKsQsJsTs") == HandClass::kStraightFlush);
  CHECK(cls("5d4d3d2dAd") == HandClass::kStraightFlush);
  CHECK(cls("9c9d9h9s2c") == HandClass::kQuads);
  CHECK(cls("9c9d9h2s2c") == HandClass::kFullHouse);
  CHECK(cls("Ac9c7c4c2c") == HandClass::kFlush);
  CHECK(cls("5c4d3h2sAc") == HandClass::kStraight);
  CHECK(cls("9c9d9h") == HandClass::kTrips);
  CHECK(cls("9c9d") == HandClass::kPair);
  CHECK(cls("Ac") == HandClass::kHighCard);
  CHECK(gs::hand_rank(gs::CardMask{0}) < gs::hand_rank(gs::card_bit(0)));
  // Higher is better; partial hands: a missing card is the worst kicker.
  const auto r = [](const char* s) { return gs::hand_rank(std::span<const Card>(cards(s))); };
  CHECK(r("AsKsQsJsTs") > r("KsQsJsTs9s"));
  CHECK(r("6c5d4h3s2c") > r("5c4d3h2sAc"));
  CHECK(r("AcAd") > r("KcKdQs"));
  CHECK(r("AcAd2s") > r("AcAd"));
  CHECK(r("AcAdKsKh2c") < r("AcAdKsKhQc"));
  // The 7-card value is the best five's.
  CHECK(r("AsKsQsJsTs2c3d") == r("AsKsQsJsTs"));
  bool threw = false;
  try {
    gs::hand_rank(std::span<const Card>(cards("AsAs")));
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  // A mask bit at 52 or above is rejected (it would index past OMPEval's card table), as are 8 cards.
  for (const gs::CardMask bad : {gs::CardMask{1} << 52, gs::CardMask{1} << 60, gs::CardMask{1} << 63,
                                 gs::card_bit(0) | (gs::CardMask{1} << 55), gs::CardMask{0xFF}}) {
    threw = false;
    try {
      gs::hand_rank(bad);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  }
  threw = false;
  try {
    const std::array<Card, 1> out_of_range = {Card(52)};
    gs::hand_rank(std::span<const Card>(out_of_range));
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(hand_categories_straight_windows) {
  CHECK(gs::straight_windows(0) == 0);
  CHECK(gs::straight_windows(0x100F) == 1);                      // A2345
  CHECK(gs::straight_windows(0x1F00) == (1 << 9));               // TJQKA
  CHECK(gs::straight_windows(0x1FFF) == 0x3FF);                  // every window
  CHECK(gs::straight_windows(0x003F) == ((1 << 1) | (1 << 2)));  // 2-7: 2-6 and 3-7
}

// The board suite of the tricky cases. Expected values from the definitions of gui_contracts.md §4.2.
TEST(hand_categories_board_suite) {
  struct V {
    const char* board;
    const char* hand;
    M made;
    uint16_t draws;
  };
  using namespace gs::api;
  const uint16_t FD = kDrawFlush, NFD = kDrawNutFlush, BDF = kDrawBackdoorFlush, OE = kDraw8OutStraight,
                 GS = kDraw4OutStraight, BDS = kDrawBackdoorStraight, OC = kDrawOvercards;
  const V suite[] = {
      // Paired, trips and quads boards: only what the hole cards add.
      {"KsKd7c", "7h6h", M::kSecondPair, 0},
      {"KsKd8c", "Ah8h", M::kSecondPair, 0},
      {"Ks8d8c", "8hAd", M::kTrips, 0},
      {"7s7d7c", "AhKh", M::kAceHigh, OC},
      {"7s7d7c", "7h2c", M::kQuads, 0},
      {"7s7d7c", "8h8c", M::kTopFullHouse, 0},  // 777 88: the three of a kind is the top board rank
      {"7s7d7c", "2h2c", M::kTopFullHouse, 0},
      {"9s9d9h9c", "AhKh", M::kAceHigh, OC},  // board quads play; the ace only kicks
      {"9s9d9h9c", "KhQh", M::kKingHigh, OC},
      {"7s7d7c7h", "5h5d", M::kPocketBelowTopPair, 0},  // one board rank: a pocket pair below it
      {"7s7d7c7h", "9h9d", M::kOverpair, 0},
      {"Ks8d3c", "8h8s", M::kSet, 0},
      {"Ks8d3c", "KhKd", M::kSet, 0},
      {"Ks8s3d", "QsQh", M::kPocketBelowTopPair, BDF},
      // Counterfeits on the river: classified by what the hole cards add.
      {"KcKd7s7h2c", "7c3d", M::kFullHouse, 0},  // 777 KK; three of a kind below the top rank
      {"KcKd7s7h2c", "2d2s", M::kFullHouse, 0},  // 222 KK
      {"KcKd7s7h2c", "AhAs", M::kOverpair, 0},
      {"KcKd7s7h2c", "2d3h", M::kThirdPair, 0},
      {"8s8d4c4h", "5s5d", M::kPocketBelowTopPair, 0},
      // Kickers and pairs.
      {"Ks7d2c", "KhAd", M::kTopPairTopKicker, 0},
      {"AsKd2c", "AhQd", M::kTopPairTopKicker, BDS},  // Q: the highest rank not on the board; J T: A-K-Q-J-T
      {"AsKd2c", "KhQd", M::kSecondPair, BDS},        // Q K + J T: A K Q J T
      {"Ks9d6c3h", "3d2c", M::kLowPair, 0},
      // Wheel and broadway.
      {"As2d3c", "4h5h", M::kStraight, 0},
      {"As2d3c", "4hKh", M::kKingHigh, GS},  // the five makes the wheel; the board's ace is not a hole card
      {"As2d3c9h", "4d5d", M::kStraight, 0},
      {"As2d3cKh", "4d4c", M::kUnderpair, GS},
      {"TsJdQc", "AhKh", M::kStraight, 0},
      {"TsJdQcKh", "9c9d", M::kStraight, 0},
      {"TsJdQc", "Ah2h", M::kAceHigh, GS},  // only the king
      {"JdQcKs", "Th8h", M::kNothing, OE},  // 9 or A
      // Flushes and straight flushes on the board.
      {"AsKs8s5s2s", "Qs3d", M::kFlush, 0},
      {"AsKs8s5s2s", "3s4d", M::kFlush, 0},    // A K 8 5 3 beats the board's A K 8 5 2
      {"AsKs8s5s2s", "QhJd", M::kNothing, 0},  // the board's flush plays
      {"AsKs8s5s2s", "3h4h", M::kNothing, 0},  // a wheel does not beat the board's flush
      {"Ks8s5s2s", "Ah4h", M::kAceHigh, GS},   // no flush draw without a hole card of the suit
      {"Ks8s5s2s", "As4d", M::kFlush, 0},
      {"Ks8s5s2s", "4s3s", M::kFlush, 0},
      {"9s8s7s", "6s5s", M::kStraightFlush, 0},
      {"9s8s7s6s5s", "Ts2d", M::kStraightFlush, 0},
      {"9s8s7s6s5s", "4s3d", M::kNothing, 0},  // the board's straight flush plays
      {"9s8s7s2d", "6s5d", M::kStraight, FD},  // made straight, flush draw (not the nut: the ace is out)
      // Backdoor versus real draws.
      {"Ks8d3c", "QhJh", M::kNothing, BDS},
      {"Ks8d3d", "QdJd", M::kNothing, FD | BDS},
      {"Ks8s3d", "4c2c", M::kNothing, BDS},  // A-2-3-4-5 with two more ranks
      {"9s8d7c", "2h3h", M::kNothing, 0},    // the board's own straight draw is not the hand's
      {"KsKd8s", "As5s", M::kAceHigh, FD | NFD},
      // Combo draws.
      {"Th9h2c", "Jh8h", M::kNothing, FD | OE},
      {"Th9h2c", "AhJh", M::kAceHigh, FD | NFD | BDS | OC},
      // Gutshot, open-ended, double gutshot.
      {"9s8d2c", "6h5h", M::kNothing, GS},
      {"9s8d2c", "7h6h", M::kNothing, OE},
      {"Js8d5c", "9h7h", M::kNothing, OE},  // double gutshot: 6 and T
      {"9s8d7c", "Th2h", M::kNothing, OE},
      {"9s8d7c", "6h5h", M::kStraight, 0},
      // Overcards and ace high.
      {"8s5d2c", "AhKd", M::kAceHigh, BDS | OC},
      {"8s5d2c", "KhQd", M::kKingHigh, OC},
      {"8s5d2c", "QhJd", M::kNothing, BDS | OC},
  };
  int bad = 0;
  for (const V& v : suite) {
    const auto b = cards(v.board);
    const HandCategory want{uint8_t(v.made), v.draws};
    const HandCategory got = gs::classify(b, hole(v.hand));
    const HandCategory ref = brute(b, hole(v.hand));
    if (!(got == want) || !(ref == want)) {
      ++bad;
      std::fprintf(stderr, "  %s %s: want %s, classifier %s, brute force %s\n", v.board, v.hand,
                   describe(want).c_str(), describe(got).c_str(), describe(ref).c_str());
    }
  }
  CHECK_EQ(bad, 0);
  // Blocked combos.
  CHECK(gs::classify(cards("QsJh2h"), hole("QsAs")) == HandCategory{});
}

// Every combo of random flops, turns and rivers against the brute force.
TEST(hand_categories_brute_force_random) {
  std::mt19937_64 rng(0xE6C47E60);
  int bad = 0, printed = 0, boards = 0;
  std::array<int, gs::api::kNumMadeCategories> made_seen{};
  std::array<int, gs::api::kNumDrawFlags> flag_seen{};
  for (int n : {3, 4, 5}) {
    const int count = n == 5 ? 120 : 160;
    for (int i = 0; i < count; ++i) {
      const auto board = random_board(rng, n);
      bad += compare_board(board, printed);
      ++boards;
      std::array<uint8_t, gs::kNumCombos> made{};
      std::array<uint16_t, gs::kNumCombos> draws{};
      gs::classify_all(board, made, draws);
      for (int c = 0; c < gs::kNumCombos; ++c) {
        if (made[size_t(c)] != 255) ++made_seen[made[size_t(c)]];
        for (int f = 0; f < gs::api::kNumDrawFlags; ++f) flag_seen[size_t(f)] += draws[size_t(c)] >> f & 1;
      }
    }
  }
  CHECK_EQ(bad, 0);
  CHECK_EQ(boards, 440);
  // The sample exercises every flag and every made category except, possibly, the rarest.
  for (int f = 0; f < gs::api::kNumDrawFlags; ++f) CHECK(flag_seen[size_t(f)] > 0);
  for (int m = 0; m < gs::api::kNumMadeCategories; ++m)
    if (m != int(M::kStraightFlush) && m != int(M::kQuads)) CHECK(made_seen[size_t(m)] > 0);
}

// Structured boards the random sample rarely draws: every paired, trips, quads, monotone, two-tone, connected
// and wheel texture as a flop, turn or river.
TEST(hand_categories_brute_force_textures) {
  const char* boards[] = {"7s7d7c", "7s7d7c7h", "7s7d7c7h2c", "KsKd8s",     "KsKd8s8d",   "KcKd7s7h2c",
                          "AsKsQs", "AsKsQsJs", "AsKsQsJsTs", "9s8s7s6s5s", "9s8s7s6s",   "As2s3s4s",
                          "As2d3c", "As2d3c4h", "As2d3c4h5s", "TsJdQc",     "TsJdQcKh",   "TsJdQcKhAs",
                          "5s6d7c", "5s6d7c8h", "5s6d7c8h9s", "2s2d3c",     "QsQhQdQc2s", "AsAd2s2d",
                          "Th9h2c", "Th9h2c3h", "6h4h2h",     "Ac5c4c3c2c", "KsQsJsTs9s", "AhKdQs8c"};
  int bad = 0, printed = 0;
  for (const char* b : boards) bad += compare_board(cards(b), printed);
  CHECK_EQ(bad, 0);
}

// Suit isomorphism: permuting the board's suits permutes the answer the same way; board order is irrelevant.
TEST(hand_categories_isomorphic_boards) {
  std::mt19937_64 rng(0x150E6);
  int bad = 0;
  for (int i = 0; i < 60; ++i) {
    const int n = 3 + i % 3;
    auto board = random_board(rng, n);
    std::array<uint8_t, 4> perm{0, 1, 2, 3};
    std::shuffle(perm.begin(), perm.end(), rng);
    std::vector<Card> pb;
    for (Card c : board) pb.push_back(gs::permute_suit(c, perm));
    std::shuffle(pb.begin(), pb.end(), rng);  // and another order
    std::array<uint8_t, gs::kNumCombos> m0{}, m1{};
    std::array<uint16_t, gs::kNumCombos> d0{}, d1{};
    gs::classify_all(board, m0, d0);
    gs::classify_all(pb, m1, d1);
    for (int c = 0; c < gs::kNumCombos; ++c) {
      const int pc = gs::combo_index(gs::permute_suit(gs::combo_hole(c), perm));
      if (m0[size_t(c)] != m1[size_t(pc)] || d0[size_t(c)] != d1[size_t(pc)]) ++bad;
    }
  }
  CHECK_EQ(bad, 0);
}

TEST(hand_categories_invalid_boards) {
  auto throws = [](std::vector<Card> b) {
    try {
      gs::BoardClassifier bc(b);
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  CHECK(throws(cards("AsKs")));
  CHECK(throws(cards("AsKsQsJsTs9s")));
  CHECK(throws(cards("AsKsAs")));
  CHECK(throws({Card(52), Card(1), Card(2)}));
  CHECK(!throws(cards("AsKsQs")));
  std::vector<uint8_t> made;
  std::vector<uint16_t> draws;
  gs::classify_into({0, 1}, made, draws);
  CHECK(made.empty() && draws.empty());
  gs::classify_into({0, 1, 1}, made, draws);
  CHECK(made.empty());
  gs::classify_into({0, 1, 60}, made, draws);
  CHECK(made.empty());
  gs::classify_into({0, 4, 8}, made, draws);
  CHECK_EQ(int(made.size()), gs::kNumCombos);
  CHECK_EQ(int(draws.size()), gs::kNumCombos);
}

TEST(hand_categories_blocker_masks) {
  for (Card c = 0; c < 52; ++c) {
    const gs::ComboMask& m = gs::combos_with_card(c);
    CHECK_EQ(m.count(), 51);
    for (int i = 0; i < gs::kNumCombos; ++i) CHECK(m.test(i) == bool(gs::combo_mask(i) & gs::card_bit(c)));
  }
  const auto b = cards("QsJh2h");
  const gs::ComboMask blocked = gs::combos_blocked_by(gs::mask_of(b));
  CHECK_EQ(blocked.count(), gs::kNumCombos - 1176);  // 49 choose 2 = 1176 live combos
  CHECK(gs::combos_blocked_by(0) == gs::ComboMask{});
  // Blocked combos are exactly the classifier's kNoCategory ones.
  std::array<uint8_t, gs::kNumCombos> made{};
  std::array<uint16_t, gs::kNumCombos> draws{};
  gs::classify_all(b, made, draws);
  for (int i = 0; i < gs::kNumCombos; ++i)
    CHECK(blocked.test(i) == (made[size_t(i)] == gs::api::kNoCategory));
  std::array<float, gs::kNumCombos> w{};
  w.fill(1.f);
  CHECK_NEAR(gs::blocked_weight(w, gs::card_bit(b[0])), 51.0, 0);
  CHECK_NEAR(gs::blocked_weight(w, gs::mask_of(b)), double(gs::kNumCombos - 1176), 0);
}

// A one-off measurement (docs/design/v02_e6.md), not an assertion. Run:
//   GPUSOLVER_E6_TIMING=1 gpusolver_tests hand_categories_timing
TEST(hand_categories_timing) {
  if (!std::getenv("GPUSOLVER_E6_TIMING")) return;
  for (const char* b : {"QsJh2h", "QsJh2h8c", "QsJh2h8c3d"}) {
    const auto board = cards(b);
    std::array<uint8_t, gs::kNumCombos> made{};
    std::array<uint16_t, gs::kNumCombos> draws{};
    gs::classify_all(board, made, draws);  // warm the tables
    const int reps = 2000;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < reps; ++i) gs::classify_all(board, made, draws);
    const double us =
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / reps;
    std::fprintf(stderr, "  classify_all %s (board build + 1326 combos): %.1f us\n", b, us);
  }
}
