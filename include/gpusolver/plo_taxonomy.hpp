// PLO hand taxonomy (board-free shape of a K-card hand) and per-board categories (made category, draw flags, nut
// rank) under the Omaha rule (gs_poker; PLO package PL2, plo_scope.md §7.1 / §5.2, plo.md §6.3, notes
// docs/design/pl2.md §4).
//
// Preflop: HandShape gives the group keys of plo.md §6.3 that need no board: `pair` (PairClass), `suits`
// (SuitClass), `high` (top rank), `top2` (top two ranks), plus rundown gaps and broadway count (filter chips of
// plo_scope.md §7.1: AAxx, ds, ss, rundowns, broadways). The iso class is preflop_class (plo_ranking.hpp).
//
// Per board: OmahaBoardClassifier assigns every hand on a 3 to 5 card board one made category (scheme "plo/1",
// plo_category_defs(); exclusive), draw flags (bits) and its nut rank (how many distinct hand values on this
// board beat it). The nut notions (nut_straight, nut_flush, nut_rank, kPloNuts) count card removal: a value beats
// the hand only if some two hole cards the hand does not hold make it (As3s on Ks7s2s4d is the nut flush, since
// every better flush needs the As). Categories follow the board's best five cards made of exactly two hole cards and three board
// cards, so they say what those two hole cards make with the board (no NLHE "board plays" case exists: the board
// never plays alone). Definitions are in plo_category_defs() and pl2.md §4.2; tests/test_plo_taxonomy.cpp checks
// them against a brute-force classifier written from the text.
//
// Thread safety: every function is thread-safe; an OmahaBoardClassifier is immutable after construction.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/omaha_eval.hpp"

namespace gs {

// ---- Preflop shape ----

// Rank structure: no two cards of a rank / exactly one pair / two or more pairs, no trips / three of a rank (the
// most of any rank) / four of a rank.
enum class PairClass : uint8_t { kNoPair, kOnePair, kTwoPair, kTrips, kQuads };
// Suit structure by the sorted suit counts c1 >= c2 >= c3 ...: rainbow (c1 = 1), single-suited (c1 = 2, c2 < 2:
// exactly one suit with two cards), double-suited (c1 = c2 = 2, c3 < 2: exactly two), three of a suit (c1 = 3),
// monotone (c1 >= 4; for PLO4 all four cards), triple-suited (c1 = c2 = c3 = 2: PLO6 only). Each hand has
// exactly one class; the range macros $r / $ss / $ds are the first three (plo_range.hpp). Ids are stable.
enum class SuitClass : uint8_t { kRainbow, kSingleSuited, kDoubleSuited, kThreeSuited, kMonotone, kTripleSuited };

struct HandShape {
  PairClass pair = PairClass::kNoPair;
  SuitClass suits = SuitClass::kRainbow;
  uint8_t high = 0;       // highest rank (0 = deuce .. 12 = ace)
  uint8_t second = 0;     // highest rank below `high`, or `high` again when the hand holds two of it
  int8_t gaps = -1;       // rundowns: K distinct ranks spanning K - 1 + gaps ranks (ace high); -1 when paired
  uint8_t broadways = 0;  // cards of rank T or higher
};
HandShape hand_shape(const HoleCards& h);

std::string_view pair_class_key(PairClass c);  // "no_pair", "one_pair", "two_pair", "trips", "quads"
std::string_view suit_class_key(SuitClass c);  // "rainbow", "single_suited", "double_suited", "three_suited",
                                               // "monotone", "triple_suited"

// ---- Per-board categories (scheme "plo/1") ----

// Made categories, weakest first (ids are stable: stored values, never renumbered). b1 > b2 > ... are the
// distinct board ranks high to low.
enum class PloMade : uint8_t {
  kHighCard = 0,       // no pair
  kBoardPair = 1,      // one pair, and it is the board's
  kLowPair = 2,        // a hole card pairs b3 or lower
  kUnderpair = 3,      // a pocket pair below b2
  kSecondPair = 4,     // a hole card pairs b2
  kPocketBelowTop = 5, // a pocket pair between b2 and b1 (below b1 on a board of one rank)
  kTopPair = 6,        // a hole card pairs b1
  kOverpair = 7,       // a pocket pair above b1
  kTwoPairBoard = 8,   // two pair, one of them the board's
  kTwoPair = 9,        // two pair, both hole cards pairing the board, not b1 and b2
  kTopTwoPair = 10,    // both hole cards pairing b1 and b2
  kBoardTrips = 11,    // three of a kind, all three on the board
  kTrips = 12,         // three of a kind: a hole card and a board pair
  kSet = 13,           // three of a kind: a pocket pair and a board card below b1
  kTopSet = 14,        // a pocket pair and b1
  kStraight = 15,      // a straight that is not a nut straight
  kNutStraight = 16,   // no two hole cards the hand does not hold make a higher straight with the board
  kFlush = 17,         // a flush that is not a nut flush
  kNutFlush = 18,      // no two hole cards the hand does not hold make a higher flush with the board
  kFullHouse = 19,
  kQuads = 20,
  kStraightFlush = 21,
};
inline constexpr int kNumPloMade = 22;
inline constexpr uint8_t kPloNoCategory = 0xFF;  // a hand that touches the board

// Draw flags (bits). Draws are counted on the flop and turn only (0 on the river), and only for hands whose made
// hand is below what the draw makes (straight draws below a straight, flush draws below a flush).
enum PloDrawFlag : uint16_t {
  kPloFlushDraw = 1u << 0,        // the board has exactly two of a suit and the hand at least two of it
  kPloNutFlushDraw = 1u << 1,     // a flush draw whose suit's highest rank not on the board is in the hand
  kPloBackdoorFlush = 1u << 2,    // flop, no flush draw: the board has one of a suit and the hand at least two
  kPloGutshot = 1u << 3,          // exactly one out rank (a rank whose card completes a straight)
  kPloOpenEnded = 1u << 4,        // exactly two out ranks (open-ended or double gutshot)
  kPloWrap = 1u << 5,             // three or more out ranks
  kPloNutFlushBlocker = 1u << 6,  // holds the highest rank, not on the board, of a suit with at least two board
                                  // cards (three on the river)
  kPloNuts = 1u << 7,             // nut_rank 0: no hand the hand's cards allow beats it (any street)
};
inline constexpr int kNumPloDrawFlags = 8;

// Exclusive draw class of the flags (the first that holds, top to bottom of pl2.md §4.3).
enum class PloDrawClass : uint8_t {
  kNoDraw = 0,
  kBackdoorFlush = 1,
  kGutshot = 2,
  kOpenEnded = 3,
  kWrap = 4,
  kFlushDraw = 5,
  kNutFlushDraw = 6,
  kComboDraw = 7,  // a flush draw and a straight draw
};
inline constexpr int kNumPloDrawClasses = 8;
PloDrawClass plo_draw_class_of(uint16_t flags);

struct PloCategoryDef {
  uint8_t id;
  std::string_view key;    // machine key (stable)
  std::string_view label;  // English label
  std::string_view group;  // made: the OMPEval category ("pair", "two_pair", ...); draws: "draw" or "flag"
};
// Scheme "plo/1": made categories by id, draw flags by bit, draw classes by id.
std::span<const PloCategoryDef> plo_made_defs();
std::span<const PloCategoryDef> plo_draw_flag_defs();
std::span<const PloCategoryDef> plo_draw_class_defs();
inline constexpr std::string_view kPloCategoryScheme = "plo/1";

struct PloHandCategory {
  uint8_t made = kPloNoCategory;  // PloMade
  uint16_t draws = 0;             // PloDrawFlag bits
  uint16_t nut_rank = 0;          // distinct hand values above this hand's that two hole cards it does not hold
                                  // make on this board (0 = the nuts)
  uint8_t straight_outs = 0;      // unseen cards that complete a straight (counted with the draw flags)
  HandRank rank = kNoHandRank;
  constexpr bool operator==(const PloHandCategory&) const = default;
};

class OmahaBoardClassifier {
 public:
  // board: 3 to 5 distinct cards. Throws std::invalid_argument otherwise.
  explicit OmahaBoardClassifier(std::span<const Card> board);

  // h: 2 to 6 cards; a hand touching the board gets kPloNoCategory and zeros.
  PloHandCategory classify(const HoleCards& h) const;
  // Every hand of `space` in colex order: out.size() >= space.size().
  void classify_all(const HandSpace& space, std::span<PloHandCategory> out) const;

  const OmahaBoardEval& eval() const { return eval_; }
  // The board's best value, whatever the hand holds (a hand's kPloNuts also counts its own cards).
  HandRank nut_value() const { return all_.vals.empty() ? kNoHandRank : all_.vals.back(); }
  // Distinct values a hand can have on this board, ascending (river: at most 136, pl1.md §4.2).
  std::span<const HandRank> values() const { return all_.vals; }

 private:
  // Values made by hole pairs, with the pairs that make each one: counts the values above a hand's that some pair
  // of cards the hand does not hold makes (card removal).
  struct PairValues {
    std::vector<HandRank> vals;    // distinct, ascending
    std::vector<uint32_t> first;   // value v's pairs are masks[first[v] .. first[v + 1])
    std::vector<CardMask> masks;
    std::vector<uint8_t> matching;  // per value: a greedy matching of its pairs, size capped at 7; a hand blocks
                                    // the value only if it holds a card of each pair, so it needs as many cards
    // Per card: the values (descending) whose first pair holds it and that a hand of up to 6 cards could block.
    std::array<std::vector<uint32_t>, kNumCards> by_card;
    void build(std::vector<std::pair<HandRank, CardMask>> pairs);
    // Values above x that a pair disjoint from `hand` makes.
    uint32_t count_above(HandRank x, CardMask hand) const;
    bool any_above(HandRank x, CardMask hand) const;
  };

  OmahaBoardEval eval_;
  CardMask board_ = 0;
  int n_ = 0;
  std::array<uint8_t, 4> suit_count_{};
  std::array<int8_t, 4> top_unseen_{};       // per suit: the highest rank not on the board, -1 if none
  // Per hole pair (a, b): the made category of its best five cards (the pair table's argmax).
  std::array<std::array<uint8_t, kNumCards>, kNumCards> made_{};
  PairValues all_;        // each live pair's value (best five)
  PairValues straights_;  // each live pair's best straight with some board triple, for pairs that make one
  PairValues flushes_;    // the same for flushes
  // out_ranks_[a][b] (a != b): bit r set when hole ranks a and b make a straight with the board plus one card of
  // rank r (flop and turn). A hand's out ranks are the union over its pairs of distinct ranks.
  std::array<std::array<uint16_t, 13>, 13> out_ranks_{};
  std::array<uint8_t, 13> rank_on_board_{};
};

}  // namespace gs
