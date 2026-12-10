// All-in equity for K-card hands: exact enumeration of runouts for hands, seeded Monte Carlo for ranges (gs_poker;
// PLO package PL2, plo_scope.md §7.4, plo.md §6.4, notes docs/design/pl2.md §5).
//
// Equity is the expected share of the pot at showdown with ties split: a runout won alone gives 1, a runout tied
// among k best hands gives 1/k to each. The showdown rule comes from the variant: Omaha (exactly two hole cards
// and three board cards, evaluate_omaha) for plo4/5/6, the best five of seven for hold'em (evaluate_hand).
//
// * exact_equity: hands against hands over every runout, C(52 - used, 5 - n) boards. Integer counts, so equities
//   are exact fractions and eq(a vs b) + eq(b vs a) = 1 holds exactly.
// * mc_equity: N weighted ranges (a single hand is a range of one). Each sample deals every player a hand in
//   proportion to its weight, rejecting deals where two hands or a hand and the board share a card (so the joint
//   probability of a deal is proportional to the product of the weights over disjoint deals), then completes the
//   board uniformly. Seeded and deterministic: samples are split into fixed chunks, each with its own generator
//   derived from (seed, chunk), and summed in chunk order, so results do not depend on the thread count.
//
// Thread-safe; both functions run on their own std::threads when threads > 1.
#pragma once

#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/variant.hpp"

namespace gs {

struct ExactEquity {
  uint64_t boards = 0;       // runouts enumerated
  uint64_t denominator = 0;  // boards x lcm(1..N): every share is a whole multiple of 1 / denominator
  std::vector<uint64_t> share;  // player i's equity = share[i] / denominator (shares sum to denominator)
  std::vector<uint64_t> wins;   // runouts won alone
  std::vector<uint64_t> ties;   // runouts tied for the best hand
  double equity(size_t i) const { return denominator ? double(share[i]) / double(denominator) : 0.0; }
};

// hands: 2 to 10 hands of the variant's K cards; board: 0 to 5 cards. All cards distinct. Throws
// std::invalid_argument otherwise.
ExactEquity exact_equity(Variant v, std::span<const HoleCards> hands, std::span<const Card> board, int threads = 1);
// Runouts exact_equity enumerates: C(52 - dead, 5 - board_cards).
uint64_t runout_count(int dead_cards, int board_cards);

// A range as a hand list with weights > 0 (any order). An empty list means a random hand (every hand equally
// likely; mc_equity only): dealt from the cards the other players and the board leave, without a hand list.
struct WeightedHands {
  std::vector<HoleCards> hands;
  std::vector<double> weights;
};

struct McEquity {
  uint64_t samples = 0;             // accepted deals
  uint64_t attempts = 0;            // deals drawn, rejected ones included
  std::vector<double> equity, se;   // per player: mean share and its standard error (sd / sqrt(samples))
};

// mc_equity's error for ranges that cannot be dealt together (its own type, so callers can tell it from other
// runtime errors such as a thread that cannot be started).
class PloDealError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// players: 2 to 10 ranges of the variant's K cards; board: 0 to 5 distinct cards. Hands that touch the board are
// never dealt. Throws std::invalid_argument for bad input and PloDealError when the ranges cannot be dealt
// together (a chunk accepts no deal in 1,000 x its size + 100,000 attempts, e.g. AAAA against AA**).
McEquity mc_equity(Variant v, std::span<const WeightedHands> players, std::span<const Card> board, uint64_t samples,
                   uint64_t seed, int threads = 1);

}  // namespace gs
