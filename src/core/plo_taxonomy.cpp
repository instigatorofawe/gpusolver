// PLO hand taxonomy and per-board categories (plo_taxonomy.hpp; docs/design/pl2.md §4).
#include "gpusolver/plo_taxonomy.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>

#include "gpusolver/combos.hpp"

namespace gs {

// ---- Preflop shape ----

HandShape hand_shape(const HoleCards& h) {
  std::array<uint8_t, 13> rc{};
  std::array<uint8_t, 4> sc{};
  HandShape s;
  for (int i = 0; i < h.k; ++i) {
    ++rc[size_t(rank_of(h.c[size_t(i)]))];
    ++sc[size_t(suit_of(h.c[size_t(i)]))];
    s.broadways += rank_of(h.c[size_t(i)]) >= 8;
  }
  int max_rank_count = 0, pairs = 0;
  for (uint8_t n : rc) {
    max_rank_count = std::max(max_rank_count, int(n));
    pairs += n == 2;
  }
  s.pair = max_rank_count >= 4   ? PairClass::kQuads
           : max_rank_count == 3 ? PairClass::kTrips
           : pairs >= 2          ? PairClass::kTwoPair
           : pairs == 1          ? PairClass::kOnePair
                                 : PairClass::kNoPair;
  std::sort(sc.rbegin(), sc.rend());
  s.suits = sc[0] >= 4   ? SuitClass::kMonotone
            : sc[0] == 3 ? SuitClass::kThreeSuited
            : sc[0] == 2 ? (sc[1] < 2    ? SuitClass::kSingleSuited
                            : sc[2] < 2  ? SuitClass::kDoubleSuited
                                         : SuitClass::kTripleSuited)
                         : SuitClass::kRainbow;
  // Cards are ascending, so the last is the highest.
  s.high = uint8_t(rank_of(h.c[size_t(h.k - 1)]));
  s.second = h.k >= 2 ? uint8_t(rank_of(h.c[size_t(h.k - 2)])) : s.high;
  if (max_rank_count == 1) s.gaps = int8_t(s.high - rank_of(h.c[0]) - (h.k - 1));
  return s;
}

std::string_view pair_class_key(PairClass c) {
  static constexpr std::array<std::string_view, 5> k{"no_pair", "one_pair", "two_pair", "trips", "quads"};
  return k[size_t(c)];
}
std::string_view suit_class_key(SuitClass c) {
  static constexpr std::array<std::string_view, 6> k{"rainbow", "single_suited", "double_suited", "three_suited",
                                                     "monotone", "triple_suited"};
  return k[size_t(c)];
}

// ---- Category tables (scheme "plo/1") ----

namespace {

constexpr std::array<PloCategoryDef, kNumPloMade> kMade{{
    {0, "high_card", "High card", "high_card"},
    {1, "board_pair", "Board pair", "pair"},
    {2, "low_pair", "Low pair", "pair"},
    {3, "underpair", "Underpair", "pair"},
    {4, "second_pair", "Second pair", "pair"},
    {5, "pp_below_top_pair", "Pocket pair below top pair", "pair"},
    {6, "top_pair", "Top pair", "pair"},
    {7, "overpair", "Overpair", "pair"},
    {8, "two_pair_board", "Two pair with a board pair", "two_pair"},
    {9, "two_pair", "Two pair", "two_pair"},
    {10, "top_two_pair", "Top two pair", "two_pair"},
    {11, "board_trips", "Trips on the board", "three_of_a_kind"},
    {12, "trips", "Trips", "three_of_a_kind"},
    {13, "set", "Set", "three_of_a_kind"},
    {14, "top_set", "Top set", "three_of_a_kind"},
    {15, "straight", "Straight", "straight"},
    {16, "nut_straight", "Nut straight", "straight"},
    {17, "flush", "Flush", "flush"},
    {18, "nut_flush", "Nut flush", "flush"},
    {19, "full_house", "Full house", "full_house"},
    {20, "quads", "Quads", "quads"},
    {21, "straight_flush", "Straight flush", "straight_flush"},
}};

constexpr std::array<PloCategoryDef, kNumPloDrawFlags> kFlags{{
    {0, "flush_draw", "Flush draw", "draw"},
    {1, "nut_flush_draw", "Nut flush draw", "draw"},
    {2, "backdoor_flush_draw", "Backdoor flush draw", "draw"},
    {3, "gutshot", "Gutshot (one out rank)", "draw"},
    {4, "open_ended", "Open-ended (two out ranks)", "draw"},
    {5, "wrap", "Wrap (three or more out ranks)", "draw"},
    {6, "nut_flush_blocker", "Nut flush blocker", "flag"},
    {7, "nuts", "The nuts", "flag"},
}};

constexpr std::array<PloCategoryDef, kNumPloDrawClasses> kClasses{{
    {0, "no_draw", "No draw", "draw"},
    {1, "backdoor_flush_draw", "Backdoor flush draw", "draw"},
    {2, "gutshot", "Gutshot", "draw"},
    {3, "open_ended", "Open-ended", "draw"},
    {4, "wrap", "Wrap", "draw"},
    {5, "flush_draw", "Flush draw", "draw"},
    {6, "nut_flush_draw", "Nut flush draw", "draw"},
    {7, "combo_draw", "Combo draw", "draw"},
}};

constexpr uint16_t kStraightDraws = kPloGutshot | kPloOpenEnded | kPloWrap;

// Straight windows as rank masks: w = 0 is A-2-3-4-5, w = k (1..9) ranks k-1 .. k+3.
constexpr std::array<uint16_t, 10> make_windows() {
  std::array<uint16_t, 10> w{};
  w[0] = uint16_t((1u << 12) | 0xFu);
  for (int k = 1; k < 10; ++k) w[size_t(k)] = uint16_t(0x1Fu << (k - 1));
  return w;
}
constexpr auto kWindows = make_windows();

}  // namespace

PloDrawClass plo_draw_class_of(uint16_t f) {
  const bool fd = f & kPloFlushDraw;
  if (fd && (f & kStraightDraws)) return PloDrawClass::kComboDraw;
  if (fd && (f & kPloNutFlushDraw)) return PloDrawClass::kNutFlushDraw;
  if (fd) return PloDrawClass::kFlushDraw;
  if (f & kPloWrap) return PloDrawClass::kWrap;
  if (f & kPloOpenEnded) return PloDrawClass::kOpenEnded;
  if (f & kPloGutshot) return PloDrawClass::kGutshot;
  if (f & kPloBackdoorFlush) return PloDrawClass::kBackdoorFlush;
  return PloDrawClass::kNoDraw;
}

std::span<const PloCategoryDef> plo_made_defs() { return kMade; }
std::span<const PloCategoryDef> plo_draw_flag_defs() { return kFlags; }
std::span<const PloCategoryDef> plo_draw_class_defs() { return kClasses; }

// ---- OmahaBoardClassifier ----

namespace {

// Made category of five cards: hole cards a, b and three board cards t[0..2], ranked `r`. b1 > b2 are the distinct
// board ranks (b2 = -1 on a board of one rank). Straights and flushes come out non-nut; the caller upgrades them.
uint8_t made_of(Card a, Card b, const std::array<Card, 3>& t, HandRank r, int b1, int b2) {
  std::array<int, 13> cnt{};
  for (Card c : {a, b, t[0], t[1], t[2]}) ++cnt[size_t(rank_of(c))];
  const int ra = rank_of(a), rb = rank_of(b);
  switch (rank_category(r)) {
    case RankCategory::kHighCard:
      return uint8_t(PloMade::kHighCard);
    case RankCategory::kPair: {
      int p = 0;
      for (int x = 0; x < 13; ++x)
        if (cnt[size_t(x)] == 2) p = x;
      if (ra == rb) {
        if (p > b1) return uint8_t(PloMade::kOverpair);
        if (b2 < 0 || p > b2) return uint8_t(PloMade::kPocketBelowTop);
        return uint8_t(PloMade::kUnderpair);
      }
      if (ra == p || rb == p) {
        if (p == b1) return uint8_t(PloMade::kTopPair);
        if (p == b2) return uint8_t(PloMade::kSecondPair);
        return uint8_t(PloMade::kLowPair);
      }
      return uint8_t(PloMade::kBoardPair);
    }
    case RankCategory::kTwoPair: {
      if (ra == rb) return uint8_t(PloMade::kTwoPairBoard);
      const bool a_pairs = cnt[size_t(ra)] == 2, b_pairs = cnt[size_t(rb)] == 2;
      if (a_pairs && b_pairs) {
        const int hi = std::max(ra, rb), lo = std::min(ra, rb);
        return uint8_t(hi == b1 && lo == b2 ? PloMade::kTopTwoPair : PloMade::kTwoPair);
      }
      return uint8_t(PloMade::kTwoPairBoard);
    }
    case RankCategory::kTrips: {
      int t3 = 0;
      for (int x = 0; x < 13; ++x)
        if (cnt[size_t(x)] == 3) t3 = x;
      if (ra == t3 && rb == t3) return uint8_t(t3 == b1 ? PloMade::kTopSet : PloMade::kSet);
      if (ra == t3 || rb == t3) return uint8_t(PloMade::kTrips);
      return uint8_t(PloMade::kBoardTrips);
    }
    case RankCategory::kStraight:
      return uint8_t(PloMade::kStraight);
    case RankCategory::kFlush:
      return uint8_t(PloMade::kFlush);
    case RankCategory::kFullHouse:
      return uint8_t(PloMade::kFullHouse);
    case RankCategory::kQuads:
      return uint8_t(PloMade::kQuads);
    case RankCategory::kStraightFlush:
      return uint8_t(PloMade::kStraightFlush);
  }
  return uint8_t(PloMade::kHighCard);
}

}  // namespace

void OmahaBoardClassifier::PairValues::build(std::vector<std::pair<HandRank, CardMask>> pairs) {
  std::sort(pairs.begin(), pairs.end());
  for (size_t i = 0; i < pairs.size(); ++i) {
    if (i == 0 || pairs[i].first != pairs[i - 1].first) {
      vals.push_back(pairs[i].first);
      first.push_back(uint32_t(i));
    }
    masks.push_back(pairs[i].second);
  }
  first.push_back(uint32_t(masks.size()));
  matching.resize(vals.size());
  for (size_t v = 0; v < vals.size(); ++v) {
    CardMask used = 0;
    int m = 0;
    for (uint32_t i = first[v]; i < first[v + 1] && m <= kMaxHandCards; ++i)
      if (!(masks[i] & used)) {
        used |= masks[i];
        ++m;
      }
    matching[v] = uint8_t(m);
  }
  for (size_t v = vals.size(); v-- > 0;) {
    if (matching[v] > kMaxHandCards) continue;
    for (CardMask p = masks[first[v]]; p; p &= p - 1) by_card[size_t(std::countr_zero(p))].push_back(uint32_t(v));
  }
}

uint32_t OmahaBoardClassifier::PairValues::count_above(HandRank x, CardMask hand) const {
  const uint32_t lo = uint32_t(std::upper_bound(vals.begin(), vals.end(), x) - vals.begin());
  uint32_t n = uint32_t(vals.size()) - lo;
  if (!n) return 0;
  // A blocked value has a card of the hand in every pair, its first pair included: look only at the values filed
  // under the hand's cards, each once (under the lowest card of its first pair that the hand holds).
  const int k = std::popcount(hand);
  for (CardMask m = hand; m; m &= m - 1) {
    const int c = std::countr_zero(m);
    for (uint32_t v : by_card[size_t(c)]) {
      if (v < lo) break;
      if (matching[v] > k || std::countr_zero(masks[first[v]] & hand) != c) continue;
      bool blocked = true;
      for (uint32_t i = first[v] + 1; i < first[v + 1] && blocked; ++i) blocked = (masks[i] & hand) != 0;
      n -= blocked;
    }
  }
  return n;
}

bool OmahaBoardClassifier::PairValues::any_above(HandRank x, CardMask hand) const {
  const int k = std::popcount(hand);
  for (size_t v = vals.size(); v-- > 0 && vals[v] > x;) {
    if (matching[v] > k) return true;
    for (uint32_t i = first[v]; i < first[v + 1]; ++i)
      if (!(masks[i] & hand)) return true;
  }
  return false;
}

OmahaBoardClassifier::OmahaBoardClassifier(std::span<const Card> board) : eval_(board) {
  n_ = int(board.size());
  board_ = eval_.board_mask();
  uint16_t board_ranks = 0;
  for (Card c : board) {
    ++suit_count_[size_t(suit_of(c))];
    ++rank_on_board_[size_t(rank_of(c))];
    board_ranks = uint16_t(board_ranks | (1u << rank_of(c)));
  }
  for (int s = 0; s < 4; ++s) {
    top_unseen_[size_t(s)] = -1;
    for (int r = 12; r >= 0; --r)
      if (!has_card(board_, make_card(r, s))) {
        top_unseen_[size_t(s)] = int8_t(r);
        break;
      }
  }
  const int b1 = 31 - std::countl_zero(unsigned(board_ranks));
  const unsigned rest = unsigned(board_ranks) & ~(1u << b1);
  const int b2 = rest ? 31 - std::countl_zero(rest) : -1;

  // Best five cards of every live hole pair: the same maxima as the pair table, plus which triple gives them.
  std::vector<std::array<Card, 3>> triples;
  for (int i = 0; i < n_; ++i)
    for (int j = i + 1; j < n_; ++j)
      for (int l = j + 1; l < n_; ++l) triples.push_back({board[size_t(i)], board[size_t(j)], board[size_t(l)]});
  for (auto& row : made_) row.fill(kPloNoCategory);
  std::vector<std::pair<HandRank, CardMask>> all, straights, flushes;
  for (int a = 0; a < kNumCards; ++a) {
    if (has_card(board_, Card(a))) continue;
    for (int b = a + 1; b < kNumCards; ++b) {
      if (has_card(board_, Card(b))) continue;
      HandRank best = 0, straight = 0, flush = 0;
      size_t arg = 0;
      for (size_t t = 0; t < triples.size(); ++t) {
        const std::array<Card, 5> five{Card(a), Card(b), triples[t][0], triples[t][1], triples[t][2]};
        const HandRank r = evaluate_hand(std::span<const Card>(five));
        if (rank_category(r) == RankCategory::kStraight) straight = std::max(straight, r);
        if (rank_category(r) == RankCategory::kFlush) flush = std::max(flush, r);
        if (r > best) {
          best = r;
          arg = t;
        }
      }
      made_[size_t(a)][size_t(b)] = made_[size_t(b)][size_t(a)] = made_of(Card(a), Card(b), triples[arg], best, b1, b2);
      const CardMask pm = card_bit(Card(a)) | card_bit(Card(b));
      all.emplace_back(best, pm);
      if (straight) straights.emplace_back(straight, pm);
      if (flush) flushes.emplace_back(flush, pm);
    }
  }
  all_.build(std::move(all));
  straights_.build(std::move(straights));
  flushes_.build(std::move(flushes));

  // Straight completion by one more card of rank r (flop and turn).
  if (n_ < 5)
    for (int r = 0; r < 13; ++r) {
      const unsigned with_r = unsigned(board_ranks) | (1u << r);
      for (uint16_t w : kWindows)
        for (int x = 0; x < 13; ++x) {
          if (!((w >> x) & 1)) continue;
          for (int y = x + 1; y < 13; ++y) {
            if (!((w >> y) & 1)) continue;
            const unsigned need = unsigned(w) & ~((1u << x) | (1u << y));
            if ((need & with_r) != need) continue;
            out_ranks_[size_t(x)][size_t(y)] = uint16_t(out_ranks_[size_t(x)][size_t(y)] | (1u << r));
            out_ranks_[size_t(y)][size_t(x)] = out_ranks_[size_t(x)][size_t(y)];
          }
        }
    }
}

PloHandCategory OmahaBoardClassifier::classify(const HoleCards& h) const {
  PloHandCategory out;
  if (h.mask() & board_) return out;
  // The hand's value and the pair that makes it (the first of equal maxima; equal values have equal categories).
  HandRank best = 0;
  uint8_t made = uint8_t(PloMade::kHighCard);
  for (int i = 0; i < h.k; ++i)
    for (int j = i + 1; j < h.k; ++j) {
      const HandRank r = eval_.pair_rank(h.c[size_t(i)], h.c[size_t(j)]);
      if (r > best) {
        best = r;
        made = made_[h.c[size_t(i)]][h.c[size_t(j)]];
      }
    }
  // Nut notions count card removal: a value beats the hand only if a pair the hand does not hold makes it.
  const CardMask hm = h.mask();
  if (made == uint8_t(PloMade::kStraight) && !straights_.any_above(best, hm)) made = uint8_t(PloMade::kNutStraight);
  if (made == uint8_t(PloMade::kFlush) && !flushes_.any_above(best, hm)) made = uint8_t(PloMade::kNutFlush);
  out.made = made;
  out.rank = best;
  out.nut_rank = uint16_t(all_.count_above(best, hm));

  std::array<uint8_t, 4> hs{};
  std::array<uint8_t, 13> hr{};
  for (int i = 0; i < h.k; ++i) {
    ++hs[size_t(suit_of(h.c[size_t(i)]))];
    ++hr[size_t(rank_of(h.c[size_t(i)]))];
  }
  uint16_t f = 0;
  const RankCategory cat = rank_category(best);
  if (n_ < 5) {
    if (cat < RankCategory::kFlush) {
      for (int s = 0; s < 4; ++s) {
        if (hs[size_t(s)] < 2) continue;
        if (suit_count_[size_t(s)] == 2) {
          f |= kPloFlushDraw;
          if (top_unseen_[size_t(s)] >= 0 && has_card(hm, make_card(top_unseen_[size_t(s)], s))) f |= kPloNutFlushDraw;
        }
      }
      if (n_ == 3 && !(f & kPloFlushDraw))
        for (int s = 0; s < 4; ++s)
          if (hs[size_t(s)] >= 2 && suit_count_[size_t(s)] == 1) f |= kPloBackdoorFlush;
    }
    if (cat < RankCategory::kStraight) {
      // Out ranks: the union over the hand's pairs of distinct ranks, keeping ranks with an unseen card.
      std::array<int, kMaxHandCards> ranks{};
      int nr = 0;
      for (int x = 0; x < 13; ++x)
        if (hr[size_t(x)]) ranks[size_t(nr++)] = x;
      unsigned mask = 0;
      for (int i = 0; i < nr; ++i)
        for (int j = i + 1; j < nr; ++j) mask |= out_ranks_[size_t(ranks[size_t(i)])][size_t(ranks[size_t(j)])];
      int out_ranks = 0, outs = 0;
      for (; mask; mask &= mask - 1) {
        const int r = std::countr_zero(mask);
        const int unseen = 4 - rank_on_board_[size_t(r)] - hr[size_t(r)];
        if (unseen <= 0) continue;
        ++out_ranks;
        outs += unseen;
      }
      out.straight_outs = uint8_t(outs);
      if (out_ranks == 1) f |= kPloGutshot;
      if (out_ranks == 2) f |= kPloOpenEnded;
      if (out_ranks >= 3) f |= kPloWrap;
    }
  }
  const int need = n_ == 5 ? 3 : 2;
  for (int s = 0; s < 4; ++s)
    if (suit_count_[size_t(s)] >= need && top_unseen_[size_t(s)] >= 0 &&
        has_card(hm, make_card(top_unseen_[size_t(s)], s)))
      f |= kPloNutFlushBlocker;
  if (out.nut_rank == 0) f |= kPloNuts;
  out.draws = f;
  return out;
}

void OmahaBoardClassifier::classify_all(const HandSpace& space, std::span<PloHandCategory> out) const {
  if (out.size() < space.size()) throw std::invalid_argument("classify_all: out too small");
  space.for_each_live(0, [&](HandIndex i, const HoleCards& h) { out[i] = classify(h); });
}

}  // namespace gs
