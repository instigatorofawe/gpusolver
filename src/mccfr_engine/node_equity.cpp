// UA1: showdown equity and matchups at a blueprint postflop node (node_equity.hpp).
#include "mccfr_engine/node_equity.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"

namespace gs::mccfr_engine {

namespace {

CardMask mask_of_board(std::span<const Card> board) {
  if (board.size() < 3 || board.size() > 5) throw std::invalid_argument("showdown equity: a board of 3 to 5 cards");
  CardMask m = 0;
  for (Card c : board) {
    if (c >= kNumCards || (m & card_bit(c))) throw std::invalid_argument("showdown equity: invalid or repeated card");
    m |= card_bit(c);
  }
  return m;
}

}  // namespace

void board_matchups(std::span<const Card> board, std::span<const float, kNumCombos> opp,
                    std::span<float, kNumCombos> matchups) {
  const CardMask bm = mask_of_board(board);
  double total = 0;
  std::array<double, kNumCards> per_card{};
  for (int d = 0; d < kNumCombos; ++d) {
    const double p = opp[size_t(d)];
    if (!(p > 0) || (combo_mask(d) & bm)) continue;
    const Hole h = combo_hole(d);
    total += p;
    per_card[h.c1] += p;
    per_card[h.c2] += p;
  }
  for (int c = 0; c < kNumCombos; ++c) {
    if (combo_mask(c) & bm) {
      matchups[size_t(c)] = 0.f;
      continue;
    }
    const Hole h = combo_hole(c);
    const double self = opp[size_t(c)] > 0 ? double(opp[size_t(c)]) : 0.0;  // added back: removed twice
    matchups[size_t(c)] = float(std::max(0.0, total - per_card[h.c1] - per_card[h.c2] + self));
  }
}

void showdown_equity(std::span<const Card> board, std::span<const float, kNumCombos> opp,
                     std::span<float, kNumCombos> equity) {
  const CardMask bm = mask_of_board(board);
  const int k = 5 - int(board.size());  // cards still to come
  std::vector<Card> deck;
  for (int c = 0; c < kNumCards; ++c)
    if (!(bm & card_bit(Card(c)))) deck.push_back(Card(c));
  // Every runout of the remaining deck; a (hero, opponent) pair is valid on C(|deck| - 4, k) of them, so each
  // runout weighs 1 / C(|deck| - 4, k) and a pair's weights sum to 1 (node_values.cpp: 1/44 per river card on a
  // turn, 2 / (45 x 44) per flop runout).
  const double nd = double(deck.size()) - 4;
  const double prob = k == 0 ? 1.0 : k == 1 ? 1.0 / nd : 2.0 / (nd * (nd - 1));
  std::vector<double> acc(size_t(kNumCombos), 0.0);
  std::vector<std::pair<HandRank, int>> order;  // (rank, combo) of the combos valid on the full board
  order.reserve(size_t(kNumCombos));
  std::array<Card, 5> full{};
  std::copy(board.begin(), board.end(), full.begin());
  auto sweep = [&](CardMask full_mask) {
    const BoardEval be(std::span<const Card>(full.data(), 5));
    order.clear();
    for (int c = 0; c < kNumCombos; ++c)
      if (!(combo_mask(c) & full_mask)) order.emplace_back(be.rank(combo_hole(c)), c);
    std::sort(order.begin(), order.end());
    // Wins: the opponent's reach on lower ranks, less the combos sharing a card with the hero's (per-card bins;
    // a hero combo never shares both cards with a different lower combo, and its own combo is not lower).
    std::array<double, kNumCards> bins{};
    double sum = 0;
    size_t j = 0;
    for (size_t i = 0; i < order.size(); ++i) {
      const auto [r, c] = order[i];
      while (j < order.size() && order[j].first < r) {
        const int o = order[j++].second;
        const double p = opp[size_t(o)];
        if (!(p > 0)) continue;
        const Hole h = combo_hole(o);
        sum += p;
        bins[h.c1] += p;
        bins[h.c2] += p;
      }
      const Hole h = combo_hole(c);
      acc[size_t(c)] += prob * (sum - bins[h.c1] - bins[h.c2]);
    }
    bins.fill(0);
    sum = 0;
    size_t m = order.size();
    for (size_t i = order.size(); i-- > 0;) {  // losses: the opponent's reach on higher ranks
      const auto [r, c] = order[i];
      while (m > 0 && order[m - 1].first > r) {
        const int o = order[--m].second;
        const double p = opp[size_t(o)];
        if (!(p > 0)) continue;
        const Hole h = combo_hole(o);
        sum += p;
        bins[h.c1] += p;
        bins[h.c2] += p;
      }
      const Hole h = combo_hole(c);
      acc[size_t(c)] -= prob * (sum - bins[h.c1] - bins[h.c2]);
    }
  };
  if (k == 0) {
    sweep(bm);
  } else if (k == 1) {
    for (Card t : deck) {
      full[4] = t;
      sweep(bm | card_bit(t));
    }
  } else {
    for (size_t a = 0; a < deck.size(); ++a)
      for (size_t b = a + 1; b < deck.size(); ++b) {
        full[3] = deck[a];
        full[4] = deck[b];
        sweep(bm | card_bit(deck[a]) | card_bit(deck[b]));
      }
  }
  std::array<float, kNumCombos> m{};
  board_matchups(board, opp, m);
  for (int c = 0; c < kNumCombos; ++c) {
    const double mc = m[size_t(c)];
    equity[size_t(c)] = mc > 0 ? float(std::clamp(0.5 + 0.5 * acc[size_t(c)] / mc, 0.0, 1.0)) : 0.f;
  }
}

}  // namespace gs::mccfr_engine
