// Exact evaluation of a strategy profile on a small game whose deals can be enumerated (EnumerableGame):
// every player's expected value and best-response value, and NashConv = sum_p (BR_p - value_p). For a
// two-player zero-sum game, exploitability = NashConv / 2 (preflop_scope.md §0 units). Any player count.
//
// Vector form over the enumerated deals: a walk of the public tree carries, per deal, the reach of every
// player but the responder times the chance probability; at the responder's decision nodes the best action is
// chosen per (node, class) from the summed weighted action values (the responder's own reach is not in the
// weights). The result is one action per (node, class): a pure strategy over the game's own infosets, and
// best_response is that strategy's exact value.
//  * Perfect recall ((node, class) determines the responder's own classes at its earlier decisions, e.g. a class
//    game or a perfect-recall class numbering): the responder's own reach is constant within each (node, class),
//    so the counterfactual argmax is the true best response and best_response is exact.
//  * Imperfect recall (a (node, class) merges deals on which the responder's earlier classes differ, e.g. card
//    buckets that forget the earlier streets): the pure strategy is still a valid strategy of the game, so
//    best_response is a LOWER bound on the game's best-response value (and on any refinement's, such as the
//    real game behind an abstraction), not necessarily at or above value[p]; NashConv is then a lower bound too
//    and may even be negative. docs/design/mc11c.md §2.1 has the bounds for the bucketed blueprint.
//  * An upper bound would arise only if the game's infosets spanned several public nodes (the per-node choice
//    would then refine them); infosets here are (public node, class), so that does not occur.
#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

#include "gpusolver/mccfr/game.hpp"

namespace gs::mccfr {

struct ExactResult {
  std::vector<double> value;          // per player: expected utility of the profile
  std::vector<double> best_response;  // per player: best-response value against the others (above: exact with
                                      // perfect recall, a lower bound with imperfect recall)
  double nash_conv = 0;               // sum_p (best_response[p] - value[p])
};

// policy(node, cls, double* out) writes the profile's action probabilities at the infoset.
template <EnumerableGame G, class Policy>
ExactResult evaluate_exact(const G& game, Policy&& policy) {
  using Deal = typename G::Deal;
  std::vector<Deal> deals;
  std::vector<double> prob;
  game.for_each_deal([&](Deal& d, double p) {
    deals.push_back(d);
    prob.push_back(p);
  });
  const size_t D = deals.size();
  const PublicTree& tree = game.tree();
  const int n = game.num_players();

  struct Walk {
    const G& game;
    const PublicTree& tree;
    Policy& policy;
    std::vector<Deal>& deals;
    size_t D;
    int p;
    bool best;

    // u[d] = p's expected utility from `node` on deal d (others follow the profile; p plays the profile or a
    // best response); w[d] = reach of everyone but p times chance, used for p's decisions.
    std::vector<double> run(uint32_t node, const std::vector<double>& w) {
      std::vector<double> u(D, 0.0);
      if (std::all_of(w.begin(), w.end(), [](double x) { return x == 0; })) return u;
      const PublicNode& nd = tree.node(node);
      if ((nd.exited >> p & 1) || nd.kind == NodeKind::kTerminal) {
        for (size_t d = 0; d < D; ++d)
          if (w[d] != 0) u[d] = game.utility(node, p, deals[d]);
        return u;
      }
      if (nd.kind == NodeKind::kChance) {
        std::vector<uint32_t> outcome(D);
        for (size_t d = 0; d < D; ++d) outcome[d] = game.chance_child(node, deals[d]);
        for (uint32_t c = 0; c < nd.num_children; ++c) {
          std::vector<double> wc(D, 0.0);
          for (size_t d = 0; d < D; ++d)
            if (outcome[d] == c) wc[d] = w[d];
          const auto uc = run(tree.child(node, c), wc);
          for (size_t d = 0; d < D; ++d)
            if (outcome[d] == c) u[d] = uc[d];
        }
        return u;
      }
      const uint32_t k = nd.num_children;
      std::vector<uint32_t> cls(D);
      for (size_t d = 0; d < D; ++d) cls[d] = game.infoset_class(node, deals[d]);
      // sigma per class actually present
      std::vector<double> sigma(size_t(nd.num_classes) * k, 0.0);
      std::vector<char> have(nd.num_classes, 0);
      for (size_t d = 0; d < D; ++d)
        if (!have[cls[d]]) {
          have[cls[d]] = 1;
          policy(node, cls[d], sigma.data() + size_t(cls[d]) * k);
        }
      std::vector<std::vector<double>> ua(k);
      if (nd.actor == p) {
        for (uint32_t a = 0; a < k; ++a) ua[a] = run(tree.child(node, a), w);
        if (best) {
          std::vector<double> q(size_t(nd.num_classes) * k, 0.0);
          for (size_t d = 0; d < D; ++d)
            for (uint32_t a = 0; a < k; ++a) q[size_t(cls[d]) * k + a] += w[d] * ua[a][d];
          std::vector<uint32_t> pick(nd.num_classes, 0);
          for (uint32_t c = 0; c < nd.num_classes; ++c)
            for (uint32_t a = 1; a < k; ++a)
              if (q[size_t(c) * k + a] > q[size_t(c) * k + pick[c]]) pick[c] = a;
          for (size_t d = 0; d < D; ++d) u[d] = ua[pick[cls[d]]][d];
        } else {
          for (size_t d = 0; d < D; ++d)
            for (uint32_t a = 0; a < k; ++a) u[d] += sigma[size_t(cls[d]) * k + a] * ua[a][d];
        }
        return u;
      }
      for (uint32_t a = 0; a < k; ++a) {
        std::vector<double> wa(D);
        for (size_t d = 0; d < D; ++d) wa[d] = w[d] * sigma[size_t(cls[d]) * k + a];
        ua[a] = run(tree.child(node, a), wa);
        for (size_t d = 0; d < D; ++d) u[d] += sigma[size_t(cls[d]) * k + a] * ua[a][d];
      }
      return u;
    }
  };

  ExactResult r;
  r.value.assign(size_t(n), 0.0);
  r.best_response.assign(size_t(n), 0.0);
  for (int p = 0; p < n; ++p) {
    for (bool best : {false, true}) {
      Walk wk{game, tree, policy, deals, D, p, best};
      const auto u = wk.run(0, prob);
      double v = 0;
      for (size_t d = 0; d < D; ++d) v += prob[d] * u[d];
      (best ? r.best_response : r.value)[size_t(p)] = v;
    }
    r.nash_conv += r.best_response[size_t(p)] - r.value[size_t(p)];
  }
  return r;
}

}  // namespace gs::mccfr
