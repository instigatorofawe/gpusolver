// Kuhn and Leduc trees and the exact evaluator (exact.hpp) on known profiles.
#include <cmath>
#include <vector>

#include "gpusolver/mccfr/exact.hpp"
#include "gpusolver/mccfr/test_games.hpp"
#include "test_framework.hpp"

using namespace gs::mccfr;

namespace {
template <class G>
void count(const G& g, int& decisions, int& infosets, int& terminals, int& chance) {
  decisions = infosets = terminals = chance = 0;
  for (const auto& n : g.tree().nodes) {
    if (n.kind == NodeKind::kDecision) {
      ++decisions;
      infosets += int(n.num_classes);
    } else if (n.kind == NodeKind::kTerminal) {
      ++terminals;
    } else {
      ++chance;
    }
  }
}
}  // namespace

TEST(mccfr_kuhn_tree) {
  int d, i, t, c;
  KuhnGame k2(2);
  count(k2, d, i, t, c);
  CHECK_EQ(d, 4);  // -, c, b, cb
  CHECK_EQ(i, 12);
  CHECK_EQ(t, 5);  // cc, cbf, cbc, bf, bc
  KuhnGame k3(3);
  count(k3, d, i, t, c);
  CHECK_EQ(i, d * 4);
  int deals = 0;
  double total = 0;
  k3.for_each_deal([&](KuhnGame::Deal&, double p) {
    ++deals;
    total += p;
  });
  CHECK_EQ(deals, 24);
  CHECK_NEAR(total, 1.0, 1e-12);
}

TEST(mccfr_leduc_tree) {
  LeducGame g;
  int d, i, t, c;
  count(g, d, i, t, c);
  CHECK_EQ(d, 6 + 5 * 3 * 6);  // 6 decision nodes per betting round; 5 round-1 lines reach the board
  CHECK_EQ(i, 288);            // Leduc's 288 information sets
  CHECK_EQ(c, 5);
  int deals = 0;
  g.for_each_deal([&](LeducGame::Deal&, double) { ++deals; });
  CHECK_EQ(deals, 120);
}

TEST(mccfr_exact_kuhn_uniform_and_equilibrium) {
  KuhnGame g(2);
  auto unif = [](uint32_t, uint32_t, double* out) { out[0] = out[1] = 0.5; };
  const ExactResult u = evaluate_exact(g, unif);
  // Uniform random play: NashConv 11/12 (OpenSpiel's exploitability 0.458333 = NashConv / 2), value 0.125.
  CHECK_NEAR(u.nash_conv, 11.0 / 12.0, 1e-12);
  CHECK_NEAR(u.value[0], 0.125, 1e-12);
  CHECK_NEAR(u.value[0] + u.value[1], 0.0, 1e-12);
  // The alpha = 0 equilibrium: player 0 checks everything, calls a bet with K and with Q 1/3; player 1 bets K
  // and J 1/3 after a check, checks Q; facing a bet calls K, Q 1/3, folds J. Value -1/18, NashConv 0.
  const auto& tree = g.tree();
  auto eq = [&](uint32_t node, uint32_t cls, double* out) {
    // Node ids in build order: 0 root (P0), 1 "c" (P1), 3 "cb" (P0 facing), 6 "b" (P1 facing).
    const auto& n = tree.node(node);
    double bet_or_call = 0;
    if (node == 0) bet_or_call = 0;                                            // P0 opens: check
    else if (n.actor == 1 && node == 1) bet_or_call = cls == 2 ? 1 : cls == 0 ? 1.0 / 3 : 0;  // P1 after check
    else bet_or_call = cls == 2 ? 1 : cls == 1 ? 1.0 / 3 : 0;                 // facing a bet
    out[0] = 1 - bet_or_call;
    out[1] = bet_or_call;
  };
  CHECK_EQ(int(tree.node(1).actor), 1);
  CHECK_EQ(int(tree.node(3).actor), 0);
  CHECK_EQ(int(tree.node(6).actor), 1);
  const ExactResult e = evaluate_exact(g, eq);
  CHECK_NEAR(e.value[0], -1.0 / 18.0, 1e-12);
  CHECK_NEAR(e.nash_conv, 0.0, 1e-12);
}

TEST(mccfr_exact_leduc_uniform) {
  LeducGame g;
  auto unif = [&](uint32_t node, uint32_t, double* out) {
    const uint32_t k = g.tree().node(node).num_children;
    for (uint32_t a = 0; a < k; ++a) out[a] = 1.0 / k;
  };
  const ExactResult u = evaluate_exact(g, unif);
  CHECK_NEAR(u.value[0] + u.value[1], 0.0, 1e-12);
  // OpenSpiel's NashConv of the uniform policy in Leduc (same rules): 4.747222.
  CHECK_NEAR(u.nash_conv, 4.747222222, 1e-6);
}
