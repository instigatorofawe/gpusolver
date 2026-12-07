// Hand ranks over OMPEval, the nlhe/1 hand-category classifier and blocker masks (E6).
// Definitions: docs/design/gui_contracts.md §4.2. Notes and measurements: docs/design/v02_e6.md.
#include "gpusolver/hand_categories.hpp"

#include <omp/HandEvaluator.h>

#include <algorithm>
#include <bit>
#include <stdexcept>

#include "gpusolver/combos.hpp"

namespace gs {

namespace {

using api::MadeCategory;

const omp::HandEvaluator& evaluator() {
  static const omp::HandEvaluator eval;  // thread-safe one-time table init (OMPEval and C++11 statics)
  return eval;
}

constexpr uint16_t bit(int r) { return uint16_t(1u << r); }
constexpr uint8_t made(MadeCategory m) { return uint8_t(m); }

// Straight windows: w = 0 is the wheel (A,2,3,4,5), w = 1..9 the ranks w-1 .. w+3.
constexpr std::array<uint16_t, 10> kWindows = [] {
  std::array<uint16_t, 10> w{};
  w[0] = uint16_t(bit(12) | bit(0) | bit(1) | bit(2) | bit(3));
  for (int k = 1; k < 10; ++k) w[size_t(k)] = uint16_t(0x1F << (k - 1));
  return w;
}();

const std::array<uint16_t, 8192>& window_table() {
  static const std::array<uint16_t, 8192> t = [] {
    std::array<uint16_t, 8192> a{};
    for (uint32_t m = 0; m < 8192; ++m) {
      uint16_t f = 0;
      for (int w = 0; w < 10; ++w)
        if ((m & kWindows[size_t(w)]) == kWindows[size_t(w)]) f = uint16_t(f | bit(w));
      a[m] = f;
    }
    return a;
  }();
  return t;
}

std::vector<Card> to_cards(const std::vector<int32_t>& board) {
  std::vector<Card> cards;
  cards.reserve(board.size());
  for (int32_t c : board) {
    if (c < 0 || c >= kNumCards) throw std::invalid_argument("board card outside 0-51");
    cards.push_back(Card(c));
  }
  return cards;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// Hand ranks
// ---------------------------------------------------------------------------------------------------------
uint16_t hand_rank(CardMask cards) {
  if (cards >> kNumCards) throw std::invalid_argument("hand_rank: a card bit outside 0-51");
  if (std::popcount(cards) > 7) throw std::invalid_argument("hand_rank: more than 7 cards");
  omp::Hand h = omp::Hand::empty();
  for (CardMask m = cards; m; m &= m - 1) h += omp::Hand(unsigned(std::countr_zero(m)));
  return evaluator().evaluate(h);
}

uint16_t hand_rank(std::span<const Card> cards) {
  CardMask m = 0;
  for (Card c : cards) {
    if (c >= kNumCards || (m & card_bit(c)))
      throw std::invalid_argument("hand_rank: invalid or repeated card");
    m |= card_bit(c);
  }
  return hand_rank(m);
}

uint16_t straight_windows(uint16_t rank_mask) { return window_table()[rank_mask & 0x1FFF]; }

// ---------------------------------------------------------------------------------------------------------
// Classifier
// ---------------------------------------------------------------------------------------------------------
BoardClassifier::BoardClassifier(std::span<const Card> board) { init(board); }

BoardClassifier::BoardClassifier(const std::vector<int32_t>& board) {
  const std::vector<Card> cards = to_cards(board);
  init(cards);
}

void BoardClassifier::init(std::span<const Card> board) {
  if (board.size() < 3 || board.size() > 5) throw std::invalid_argument("a board has 3 to 5 cards");
  n_ = int(board.size());
  for (size_t i = 0; i < board.size(); ++i) {
    const Card c = board[i];
    if (c >= kNumCards) throw std::invalid_argument("board card outside 0-51");
    if (mask_ & card_bit(c)) throw std::invalid_argument("repeated board card");
    mask_ |= card_bit(c);
    cards_[i] = c;
    ++rank_count_[size_t(rank_of(c))];
    ++suit_count_[size_t(suit_of(c))];
    rank_mask_ = uint16_t(rank_mask_ | bit(rank_of(c)));
  }
  board_value_ = hand_rank(mask_);
  distinct_.fill(-1);
  for (int r = 12; r >= 0; --r)
    if (rank_count_[size_t(r)]) distinct_[size_t(num_distinct_++)] = int8_t(r);
  for (int r = 12; r >= 0 && top_kicker_ < 0; --r)
    if (!rank_count_[size_t(r)]) top_kicker_ = r;
  for (int s = 0; s < 4; ++s) {
    nut_rank_[size_t(s)] = -1;
    for (int r = 12; r >= 0; --r)
      if (!(mask_ & card_bit(make_card(r, s)))) {
        nut_rank_[size_t(s)] = int8_t(r);
        break;
      }
  }
  for (int r = 0; r < 13; ++r) board_windows_1_[size_t(r)] = straight_windows(uint16_t(rank_mask_ | bit(r)));
}

uint8_t BoardClassifier::made_of(Card a, Card b) const {
  const int ra = rank_of(a), rb = rank_of(b);
  const int h1 = std::max(ra, rb), h2 = std::min(ra, rb);
  const bool pocket = ra == rb;

  // Straight or better: the best hand must beat the board's own (the board-plays rule); a five-card hand that
  // beats the board uses a hole card. Quads need a hole card among the four.
  omp::Hand hand = omp::Hand::empty() + omp::Hand(a) + omp::Hand(b);  // empty() carries the suit-count base
  for (int i = 0; i < n_; ++i) hand += omp::Hand(cards_[size_t(i)]);
  const uint16_t value = evaluator().evaluate(hand);
  const HandClass cls = hand_class(value);
  const bool beats = value > board_value_;
  if (cls == HandClass::kStraightFlush && beats) return made(MadeCategory::kStraightFlush);
  const int ca = rank_count_[size_t(h1)] + 1 + pocket, cb = rank_count_[size_t(h2)] + 1 + pocket;
  if (ca == 4 || cb == 4) return made(MadeCategory::kQuads);
  if (beats) {
    if (cls == HandClass::kFullHouse) {
      int trips = -1;  // the best full house's three of a kind: the highest rank held three times or more
      for (int r = 12; r >= 0 && trips < 0; --r)
        if (rank_count_[size_t(r)] + (ra == r) + (rb == r) >= 3) trips = r;
      return trips == distinct_[0] ? made(MadeCategory::kTopFullHouse) : made(MadeCategory::kFullHouse);
    }
    if (cls == HandClass::kFlush) return made(MadeCategory::kFlush);
    if (cls == HandClass::kStraight) return made(MadeCategory::kStraight);
  }

  // Below a straight: only what the hole cards add, by rank (gui_contracts.md §4.2).
  const int b1 = distinct_[0], b2 = distinct_[1], b3 = distinct_[2];
  if (pocket) {
    const int c = rank_count_[size_t(h1)];
    if (c == 1) return made(MadeCategory::kSet);  // c == 2 is quads, above
    if (h1 > b1) return made(MadeCategory::kOverpair);
    if (num_distinct_ == 1 || h1 > b2) return made(MadeCategory::kPocketBelowTopPair);
    return made(MadeCategory::kUnderpair);
  }
  const int c1 = rank_count_[size_t(h1)], c2 = rank_count_[size_t(h2)];
  if (c1 == 2 || c2 == 2) return made(MadeCategory::kTrips);  // a count of 3 is quads, above
  if (c1 && c2) return made(MadeCategory::kTwoPair);
  if (c1 || c2) {
    const int p = c1 ? h1 : h2, other = c1 ? h2 : h1;
    if (p == b1)
      return other == top_kicker_ ? made(MadeCategory::kTopPairTopKicker) : made(MadeCategory::kTopPair);
    if (p == b2) return made(MadeCategory::kSecondPair);
    if (p == b3) return made(MadeCategory::kThirdPair);
    return made(MadeCategory::kLowPair);
  }
  if (h1 == 12) return made(MadeCategory::kAceHigh);
  if (h1 == 11) return made(MadeCategory::kKingHigh);
  return made(MadeCategory::kNothing);
}

uint16_t BoardClassifier::draws_of(Card a, Card b, uint8_t m) const {
  if (n_ >= 5) return 0;  // no draws on the river
  const bool flop = n_ == 3;
  const int ra = rank_of(a), rb = rank_of(b), sa = suit_of(a), sb = suit_of(b);
  uint16_t f = 0;

  if (m < made(MadeCategory::kFlush)) {
    // The suits of the hole cards: cards of that suit among board and hole, and the highest hole rank in it.
    const int na = suit_count_[size_t(sa)] + 1 + (sb == sa), nb = suit_count_[size_t(sb)] + 1 + (sb == sa);
    const int top_a = sa == sb ? std::max(ra, rb) : ra, top_b = sa == sb ? top_a : rb;
    if (na == 4 || nb == 4) {
      f |= api::kDrawFlush;
      const bool on_a = na == 4;
      if ((on_a ? top_a : top_b) == nut_rank_[size_t(on_a ? sa : sb)]) f |= api::kDrawNutFlush;
    } else if (flop && (na == 3 || nb == 3)) {
      f |= api::kDrawBackdoorFlush;
    }
  }

  if (m < made(MadeCategory::kStraight)) {
    const uint16_t all = uint16_t(rank_mask_ | bit(ra) | bit(rb));
    int outs = 0;
    for (int r = 0; r < 13; ++r) {
      if (all & bit(r)) continue;  // a rank already held adds nothing (and leaves no unseen card to matter)
      if (straight_windows(uint16_t(all | bit(r))) & ~board_windows_1_[size_t(r)]) ++outs;
    }
    if (outs >= 2)
      f |= api::kDraw8OutStraight;
    else if (outs == 1)
      f |= api::kDraw4OutStraight;
    else if (flop && (all != rank_mask_)) {
      bool bd = false;
      for (int r1 = 0; r1 < 13 && !bd; ++r1) {
        if (all & bit(r1)) continue;
        for (int r2 = r1 + 1; r2 < 13; ++r2) {
          if (all & bit(r2)) continue;
          const uint16_t two = uint16_t(bit(r1) | bit(r2));
          if (straight_windows(uint16_t(all | two)) & ~straight_windows(uint16_t(rank_mask_ | two))) {
            bd = true;
            break;
          }
        }
      }
      if (bd) f |= api::kDrawBackdoorStraight;
    }
  }

  if (m <= made(MadeCategory::kAceHigh) && std::min(ra, rb) > distinct_[0]) f |= api::kDrawOvercards;
  return f;
}

HandCategory BoardClassifier::classify_unblocked(Card a, Card b) const {
  HandCategory c;
  c.made = made_of(a, b);
  c.draws = draws_of(a, b, c.made);
  return c;
}

HandCategory BoardClassifier::classify(Hole h) const {
  if (h.c1 >= kNumCards || h.c2 >= kNumCards || h.c1 == h.c2)
    throw std::invalid_argument("invalid hole cards");
  if (h.mask() & mask_) return {};
  return classify_unblocked(h.c1, h.c2);
}

void BoardClassifier::classify_all(std::span<uint8_t, kNumCombos> made_out,
                                   std::span<uint16_t, kNumCombos> draws_out) const {
  for (int i = 0; i < kNumCombos; ++i) {
    if (combo_mask(i) & mask_) {
      made_out[size_t(i)] = api::kNoCategory;
      draws_out[size_t(i)] = 0;
      continue;
    }
    const Hole h = combo_hole(i);
    const HandCategory c = classify_unblocked(h.c1, h.c2);
    made_out[size_t(i)] = c.made;
    draws_out[size_t(i)] = c.draws;
  }
}

HandCategory classify(std::span<const Card> board, Hole h) { return BoardClassifier(board).classify(h); }

void classify_all(std::span<const Card> board, std::span<uint8_t, kNumCombos> made_out,
                  std::span<uint16_t, kNumCombos> draws_out) {
  BoardClassifier(board).classify_all(made_out, draws_out);
}

void classify_into(const std::vector<int32_t>& board, std::vector<uint8_t>& made_out,
                   std::vector<uint16_t>& draws_out) {
  made_out.clear();
  draws_out.clear();
  if (board.size() < 3 || board.size() > 5) return;
  for (int32_t c : board)
    if (c < 0 || c >= kNumCards) return;
  CardMask m = 0;
  for (int32_t c : board) {
    if (m & card_bit(Card(c))) return;
    m |= card_bit(Card(c));
  }
  const BoardClassifier bc(board);
  made_out.resize(kNumCombos);
  draws_out.resize(kNumCombos);
  bc.classify_all(std::span<uint8_t, kNumCombos>(made_out.data(), kNumCombos),
                  std::span<uint16_t, kNumCombos>(draws_out.data(), kNumCombos));
}

// ---------------------------------------------------------------------------------------------------------
// Blocker masks
// ---------------------------------------------------------------------------------------------------------
int ComboMask::count() const {
  int n = 0;
  for (uint64_t w : words) n += std::popcount(w);
  return n;
}

const ComboMask& combos_with_card(Card c) {
  static const std::array<ComboMask, kNumCards> t = [] {
    std::array<ComboMask, kNumCards> a{};
    for (int i = 0; i < kNumCombos; ++i) {
      const Hole h = combo_hole(i);
      a[h.c1].set(i);
      a[h.c2].set(i);
    }
    return a;
  }();
  if (c >= kNumCards) throw std::invalid_argument("combos_with_card: card outside 0-51");
  return t[c];
}

ComboMask combos_blocked_by(CardMask cards) {
  ComboMask m;
  for (CardMask x = cards & ((CardMask{1} << kNumCards) - 1); x; x &= x - 1)
    m |= combos_with_card(Card(std::countr_zero(x)));
  return m;
}

double blocked_weight(std::span<const float, kNumCombos> weights, CardMask held) {
  double w = 0;
  for (int i = 0; i < kNumCombos; ++i)
    if (combo_mask(i) & held) w += weights[size_t(i)];
  return w;
}

}  // namespace gs
