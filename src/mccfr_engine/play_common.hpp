// Shared pieces of MC12b's evaluators (docs/design/mc12b.md): AIVAT head-to-head (aivat.hpp) and the multiway local
// best response (lbr_multiway.hpp). Both play whole hands on a PreflopGame's public tree (preflop, heads-up and
// three-way postflop alike) with any number of seats.
//
//  * TreeInfo: per public node the passive child (check, else call, else the first action that is not a fold), the
//    fold child, the kind of the edge into it, and the terminal its passive line ends at (the check-down rollout of
//    MC12a's LBR, on every tree of the blueprint).
//  * policy_row: the actor's row at any decision node for a hand class (preflop) or bucket (postflop).
//  * Completions: the boards that complete the cards known at a node (enumerated postflop, sampled preflop) with
//    every seat's rank on each, grouped by the order of the live seats' ranks. A terminal's payoff depends on the
//    board only through that order (pots, side pots, odd chips and rake do not), so the expected payoff over the
//    completions settles one representative board per group.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/mccfr/philox.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"

namespace gs::mccfr::nlhe::play {

// Kind code of an action: 0 fold, 1 check, 2 call, 3 bet / raise / all-in.
int action_code(const PreflopGame& g, uint32_t node, int a);
// fold, check or call, bet or raise (0, 1, 2) of a kind code.
inline int action_class(int code) { return code == 0 ? 0 : code <= 2 ? 1 : 2; }

struct TreeInfo {
  std::vector<int8_t> passive, fold;  // per public node: decision children (-1 elsewhere, fold -1 when none)
  std::vector<int8_t> code;           // per public node: kind code of the edge into it (-1 for the root)
  std::vector<uint32_t> cc_term;      // per public node: the terminal its passive line ends at
  explicit TreeInfo(const PreflopGame& g);
};

// The actor's row at decision `node` for class (preflop) or bucket (postflop) `cls`; out has the node's children.
void policy_row(const PreflopGame& g, const Policy& pol, uint32_t node, uint32_t cls, double* out);
// The row for the actor's cards in `d` (its class preflop, its bucket in g's abstraction postflop).
inline void policy_row(const PreflopGame& g, const Policy& pol, uint32_t node, Deal& d, double* out) {
  policy_row(g, pol, node, g.infoset_class(node, d), out);
}
// An action drawn from a row (non-negative entries; uniform if they sum to 0).
int sample_row(const double* p, int k, RngStream& rng);

// Throws std::invalid_argument for a profile of the wrong size or a blueprint without its postflop policy.
void check_policy(const PreflopGame& g, const Policy& pol);

class Completions {
 public:
  // Every completion of d.board[0, nb) (nb 3-5) by cards in no seat's hand (folded seats included: one deck).
  void enumerate(const PreflopGame& g, const Deal& d, int nb, uint32_t seats);
  // m five-card boards drawn uniformly from the cards in no seat's hand (the preflop rollout).
  void sample(const PreflopGame& g, const Deal& d, int m, RngStream& rng, uint32_t seats);
  // Seat `seat`'s expected payoff at terminal `term` over the completions (d: the hands; its board is ignored).
  double value(const PreflopGame& g, uint32_t term, int seat, const Deal& d);
  int size() const { return int(boards_.size()); }
  int known() const { return known_; }

 private:
  void rank_all(const PreflopGame& g, const Deal& d, uint32_t seats);
  struct Group {
    uint64_t key = 0;
    uint32_t count = 0;
    Deal rep{};
  };
  struct Groups {
    uint32_t live = 0;
    std::vector<Group> g;
  };
  Groups& groups(const PreflopGame& g, uint32_t live, const Deal& d);
  int known_ = -1;
  uint32_t seats_ = 0;  // seats ranked
  std::vector<std::array<Card, 5>> boards_;
  std::vector<std::array<HandRank, kMaxSeats>> ranks_;
  std::vector<Groups> cache_;
  std::vector<std::pair<uint64_t, uint32_t>> scratch_;
};

}  // namespace gs::mccfr::nlhe::play
