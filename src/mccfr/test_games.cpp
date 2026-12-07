#include <stdexcept>
#include <string>

#include "gpusolver/mccfr/test_games.hpp"

namespace gs::mccfr {

// ---------------------------------------------------------------------------------------------------------
// Kuhn
// ---------------------------------------------------------------------------------------------------------

KuhnGame::KuhnGame(int players) : n_(players) {
  if (players < 2 || players >= kMaxPlayers)
    throw std::invalid_argument("KuhnGame: players must be in 2.." + std::to_string(kMaxPlayers - 1));
  std::vector<int8_t> contrib(size_t(n_), 1);
  std::vector<uint8_t> folded(size_t(n_), 0);
  build(contrib, folded, -1, 0, 0);
  tree_.validate(n_);
}

uint32_t KuhnGame::build(std::vector<int8_t>& contrib, std::vector<uint8_t>& folded, int bettor, int turn,
                         int acted) {
  uint32_t exited = 0;
  for (int i = 0; i < n_; ++i)
    if (folded[size_t(i)]) exited |= 1u << i;
  const bool done = bettor < 0 ? turn == n_ : acted == n_ - 1;
  if (done) {
    Terminal t;
    for (int i = 0; i < n_; ++i) {
      t.contrib[size_t(i)] = contrib[size_t(i)];
      if (!folded[size_t(i)]) t.live |= 1u << i;
    }
    PublicNode nd;
    nd.kind = NodeKind::kTerminal;
    nd.exited = exited;
    nd.aux = uint32_t(terminals_.size());
    terminals_.push_back(t);
    return tree_.add(nd);
  }
  PublicNode nd;
  nd.kind = NodeKind::kDecision;
  nd.actor = uint8_t(turn);
  nd.num_children = 2;
  nd.num_classes = uint32_t(n_ + 1);
  nd.exited = exited;
  const uint32_t id = tree_.add(nd);
  if (bettor < 0) {
    tree_.set_child(id, 0, build(contrib, folded, -1, turn + 1, 0));  // check
    ++contrib[size_t(turn)];
    tree_.set_child(id, 1, build(contrib, folded, turn, (turn + 1) % n_, 0));  // bet
    --contrib[size_t(turn)];
  } else {
    folded[size_t(turn)] = 1;
    tree_.set_child(id, 0, build(contrib, folded, bettor, (turn + 1) % n_, acted + 1));  // fold
    folded[size_t(turn)] = 0;
    ++contrib[size_t(turn)];
    tree_.set_child(id, 1, build(contrib, folded, bettor, (turn + 1) % n_, acted + 1));  // call
    --contrib[size_t(turn)];
  }
  return id;
}

double KuhnGame::utility(uint32_t node, int player, const Deal& d) const {
  const PublicNode& nd = tree_.node(node);
  if (nd.kind != NodeKind::kTerminal) return -1.0;  // folded: only the ante is lost (folds face a bet)
  const Terminal& t = terminals_[nd.aux];
  if (!(t.live >> player & 1)) return -double(t.contrib[size_t(player)]);
  int winner = -1;
  for (int i = 0; i < n_; ++i)
    if ((t.live >> i & 1) && (winner < 0 || d.card[size_t(i)] > d.card[size_t(winner)])) winner = i;
  int pot = 0;
  for (int i = 0; i < n_; ++i) pot += t.contrib[size_t(i)];
  return winner == player ? double(pot - t.contrib[size_t(player)]) : -double(t.contrib[size_t(player)]);
}

// ---------------------------------------------------------------------------------------------------------
// Leduc
// ---------------------------------------------------------------------------------------------------------

LeducGame::LeducGame() {
  build_round(0, 1, 1, 0, 0, false);
  tree_.validate(2);
}

uint32_t LeducGame::build_round(int round, int16_t c0, int16_t c1, int raises, int to_act, bool acted) {
  const int16_t size = round == 0 ? 2 : 4;
  const int16_t mine = to_act == 0 ? c0 : c1, theirs = to_act == 0 ? c1 : c0;
  const bool facing = theirs > mine;
  const auto terminal = [&](int16_t a0, int16_t a1, int folder) {
    Terminal t;
    t.contrib[0] = a0;
    t.contrib[1] = a1;
    t.folder = int8_t(folder);
    PublicNode nd;
    nd.kind = NodeKind::kTerminal;
    nd.aux = uint32_t(terminals_.size());
    terminals_.push_back(t);
    return tree_.add(nd);
  };
  const auto round_end = [&](int16_t a0, int16_t a1) -> uint32_t {
    if (round == 1) return terminal(a0, a1, -1);
    PublicNode ch;
    ch.kind = NodeKind::kChance;
    ch.num_children = 3;  // board rank J, Q, K
    const uint32_t id = tree_.add(ch);
    for (uint32_t r = 0; r < 3; ++r) tree_.set_child(id, r, build_round(1, a0, a1, 0, 0, false));
    return id;
  };
  PublicNode nd;
  nd.kind = NodeKind::kDecision;
  nd.actor = uint8_t(to_act);
  nd.num_classes = 3;
  nd.num_children = uint32_t(facing) + 1 + uint32_t(raises < 2);
  nd.aux = uint32_t(round);
  const uint32_t id = tree_.add(nd);
  uint32_t a = 0;
  const auto with = [&](int16_t v) { return to_act == 0 ? std::pair<int16_t, int16_t>{v, c1} : std::pair<int16_t, int16_t>{c0, v}; };
  if (facing) {
    tree_.set_child(id, a++, terminal(c0, c1, to_act));  // fold
    const auto [a0, a1] = with(theirs);
    tree_.set_child(id, a++, round_end(a0, a1));  // call
  } else {
    // check: the second check ends the round
    tree_.set_child(id, a++, acted ? round_end(c0, c1) : build_round(round, c0, c1, raises, 1 - to_act, true));
  }
  if (raises < 2) {
    const auto [a0, a1] = with(int16_t(theirs + size));
    tree_.set_child(id, a++, build_round(round, a0, a1, raises + 1, 1 - to_act, true));
  }
  return id;
}

double LeducGame::utility(uint32_t node, int player, const Deal& d) const {
  const Terminal& t = terminals_[tree_.node(node).aux];
  const int other = 1 - player;
  if (t.folder >= 0) return t.folder == player ? -double(t.contrib[player]) : double(t.contrib[other]);
  const int board = d.card[2] / 2;
  const auto strength = [&](int i) {
    const int r = d.card[i] / 2;
    return r == board ? 10 + r : r;
  };
  const int a = strength(player), b = strength(other);
  if (a == b) return 0.0;
  return a > b ? double(t.contrib[other]) : -double(t.contrib[player]);
}

}  // namespace gs::mccfr
