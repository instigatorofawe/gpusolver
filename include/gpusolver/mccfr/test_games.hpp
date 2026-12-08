// Test games for the MCCFR core (preflop_scope.md §6 "unit games"): Kuhn poker for N >= 2 players (Kuhn 1950;
// N-player rules as in OpenSpiel and Szafron, Gibson & Sturtevant 2013) and two-player Leduc hold'em
// (Southey et al. 2005). Both enumerate their deals, so exact.hpp gives exact NashConv.
//
// Kuhn, N players: a deck of N + 1 cards (ranks 0 .. N), everyone antes 1 and gets one card. Players act in
// order 0 .. N-1: check or bet 1. After the first bet every other player, in order from the bettor's left,
// folds or calls 1. The highest card among those still in wins the pot. Two-player game value for player 0:
// -1/18.
//
// Leduc: a deck of six cards (J J Q Q K K), antes 1, one private card each, two betting rounds with a fixed
// raise of 2 then 4, at most two raises per round, player 0 first in both rounds; folding is legal only when
// facing a bet. One public board card between the rounds (a chance node with a child per rank). A pair with
// the board wins, otherwise the higher card; equal ranks split.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>
#include <vector>

#include "gpusolver/mccfr/game.hpp"

namespace gs::mccfr {

class KuhnGame {
 public:
  struct Deal {
    std::array<uint8_t, kMaxPlayers> card{};
  };

  explicit KuhnGame(int players = 2);

  int num_players() const { return n_; }
  const PublicTree& tree() const { return tree_; }

  void deal(RngStream& rng, Deal& d) const {
    std::array<uint8_t, kMaxPlayers + 1> deck{};
    for (int i = 0; i <= n_; ++i) deck[size_t(i)] = uint8_t(i);
    for (int i = 0; i < n_; ++i) {  // partial Fisher-Yates
      const uint32_t j = uint32_t(i) + rng.below(uint32_t(n_ + 1 - i));
      std::swap(deck[size_t(i)], deck[j]);
      d.card[size_t(i)] = deck[size_t(i)];
    }
  }
  uint32_t infoset_class(uint32_t node, const Deal& d) const { return d.card[tree_.node(node).actor]; }
  uint32_t chance_child(uint32_t, const Deal&) const { return 0; }
  double utility(uint32_t node, int player, const Deal& d) const;

  template <class F>
  void for_each_deal(F&& f) const {
    std::vector<uint8_t> perm;
    for (int i = 0; i <= n_; ++i) perm.push_back(uint8_t(i));
    double count = 1;
    for (int i = 2; i <= n_ + 1; ++i) count *= i;  // (N+1)! orderings of the deck; the last card is unused
    Deal d;
    do {
      for (int i = 0; i < n_; ++i) d.card[size_t(i)] = perm[size_t(i)];
      f(d, 1.0 / count);
    } while (std::next_permutation(perm.begin(), perm.end()));
  }

 private:
  struct Terminal {
    std::array<int8_t, kMaxPlayers> contrib{};  // chips put in, ante included
    uint32_t live = 0;                          // players in the showdown (or the one left)
  };
  uint32_t build(std::vector<int8_t>& contrib, std::vector<uint8_t>& folded, int bettor, int turn, int acted);

  int n_;
  PublicTree tree_;
  std::vector<Terminal> terminals_;
};

class LeducGame {
 public:
  struct Deal {
    uint8_t card[3]{};  // private card of player 0, player 1, board (card / 2 = rank)
  };

  LeducGame();

  int num_players() const { return 2; }
  const PublicTree& tree() const { return tree_; }

  void deal(RngStream& rng, Deal& d) const {
    uint8_t deck[6] = {0, 1, 2, 3, 4, 5};
    for (int i = 0; i < 3; ++i) {
      const uint32_t j = uint32_t(i) + rng.below(uint32_t(6 - i));
      std::swap(deck[i], deck[j]);
      d.card[i] = deck[i];
    }
  }
  uint32_t infoset_class(uint32_t node, const Deal& d) const { return d.card[tree_.node(node).actor] / 2u; }
  uint32_t chance_child(uint32_t, const Deal& d) const { return d.card[2] / 2u; }
  double utility(uint32_t node, int player, const Deal& d) const;

  template <class F>
  void for_each_deal(F&& f) const {
    Deal d;
    for (uint8_t a = 0; a < 6; ++a)
      for (uint8_t b = 0; b < 6; ++b)
        for (uint8_t c = 0; c < 6; ++c) {
          if (a == b || a == c || b == c) continue;
          d.card[0] = a;
          d.card[1] = b;
          d.card[2] = c;
          f(d, 1.0 / 120.0);
        }
  }

 private:
  struct Terminal {
    int16_t contrib[2]{};
    int8_t folder = -1;  // -1: showdown
  };
  uint32_t build_round(int round, int16_t c0, int16_t c1, int raises, int to_act, bool checked);

  PublicTree tree_;
  std::vector<Terminal> terminals_;
};

}  // namespace gs::mccfr
