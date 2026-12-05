#include "solver_common.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

#include "gpusolver/isomorphism.hpp"
#include "gpusolver/terminal_eval.hpp"

// postflop-solver (Rust) never fuses a * b + c; neither do we, so node arithmetic rounds identically.
#pragma clang fp contract(off)

namespace gs::detail {

SpotData::SpotData(const ActionTree& tree, std::array<PrivateHands, 2> h, const char* who)
    : hands{std::move(h[0].hands), std::move(h[1].hands)}, weights{std::move(h[0].weights), std::move(h[1].weights)} {
  auto bad = [&](const char* m) { throw std::invalid_argument(std::string(who) + ": " + m); };
  for (int p = 0; p < 2; ++p) {
    if (weights[p].size() != hands[p].size()) bad("weights must match hands");
    for (float w : weights[p])
      if (!(w > 0.f) || !std::isfinite(w)) bad("weights must be finite and > 0");
  }
  for (int p = 0; p < 2; ++p) {
    hand_mask[p].resize(hands[p].size());
    for (size_t i = 0; i < hands[p].size(); ++i) hand_mask[p][i] = hands[p][i].mask();
  }
  for (int p = 0; p < 2; ++p) {
    const int o = 1 - p;
    compat_weight[p].assign(hands[p].size(), 0.0);
    same_hand[p].assign(hands[p].size(), -1);
    for (size_t i = 0; i < hands[p].size(); ++i) {
      double w = 0;
      for (size_t j = 0; j < hands[o].size(); ++j) {
        if (hand_mask[p][i] == hand_mask[o][j]) same_hand[p][i] = int16_t(j);
        if (!(hand_mask[p][i] & hand_mask[o][j])) w += double(weights[o][j]);
      }
      compat_weight[p][i] = w;
    }
  }
  num_combinations = 0;
  for (size_t i = 0; i < hands[0].size(); ++i) num_combinations += double(weights[0][i]) * compat_weight[0][i];
  if (!(num_combinations > 0)) bad("no valid hand pair");

  for (int p = 0; p < 2; ++p) {
    payoff[p].assign(tree.size(), 0.f);
    payoff_d[p].assign(tree.size(), 0.0);
    for (uint32_t i = 0; i < tree.size(); ++i) {
      if (!tree.is_terminal(i)) continue;
      payoff_d[p][i] = tree.payoff(i, p) / num_combinations;
      payoff[p][i] = float(payoff_d[p][i]);
    }
  }
}

CardMask board_mask(const TreeLayout& L, Street s, int b) {
  const BoardInstance& bi = L.board(s, b);
  CardMask m = 0;
  for (int k = 0; k < bi.num_cards; ++k) m |= card_bit(bi.cards[k]);
  return m;
}

void fold_f64(const SpotData& sd, int trav, CardMask board, const float* reach, double payoff, float* out,
              float* stage) {
  const int nt = sd.num_hands(trav), no = sd.num_hands(1 - trav);
  const auto& oh = sd.hands[1 - trav];
  const auto& om = sd.hand_mask[1 - trav];
  double total = 0;
  std::array<double, kNumCards> csum{};
  for (int j = 0; j < no; ++j) {
    if (om[j] & board) continue;
    const double p = reach[j];
    if (p != 0) {
      total += p;
      csum[oh[j].c1] += p;
      csum[oh[j].c2] += p;
    }
  }
  const auto& same = sd.same_hand[trav];
  for (int i = 0; i < nt; ++i) stage[i] = same[i] >= 0 ? reach[same[i]] : 0.f;
  const auto& th = sd.hands[trav];
  const auto& tm = sd.hand_mask[trav];
  for (int i = 0; i < nt; ++i) {
    if (tm[i] & board) {
      out[i] = 0.f;
      continue;
    }
    out[i] = float(payoff * (total + double(stage[i]) - csum[th[i].c1] - csum[th[i].c2]));
  }
}

void arena_average_strategy(const TreeLayout& L, const Arena& arena, int nh, NodeRef at, float* out) {
  const TreeNode& n = L.tree().node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("average_strategy: not a decision node");
  const float* s = arena.at<float>(L.offset(ArrayKind::kCumStrategy, at.node, at.board));
  normalize_rows(s, size_t(L.strategy_stride(n.player)), n.num_children, nh, false, out, size_t(nh));
}

void arena_current_strategy(const TreeLayout& L, const Arena& arena, int nh, NodeRef at, float* out) {
  const TreeNode& n = L.tree().node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("current_strategy: not a decision node");
  const float* r = arena.at<float>(L.offset(ArrayKind::kRegret, at.node, at.board));
  normalize_rows(r, size_t(L.strategy_stride(n.player)), n.num_children, nh, true, out, size_t(nh));
}

void arena_set_average_strategy(const TreeLayout& L, Arena& arena, const SpotData& sd, NodeRef at,
                                const float* strategy) {
  const TreeNode& n = L.tree().node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("set_average_strategy: not a decision node");
  float* s = arena.at<float>(L.offset(ArrayKind::kCumStrategy, at.node, at.board));
  const size_t st = size_t(L.strategy_stride(n.player));
  const int k = n.num_children, nh = sd.num_hands(n.player);
  const CardMask bm = board_mask(L, n.street, at.board);
  for (int i = 0; i < nh; ++i) {
    const bool blocked = (sd.hand_mask[n.player][i] & bm) != 0;
    for (int a = 0; a < k; ++a) s[a * st + i] = blocked ? 1.0f / float(k) : strategy[size_t(a) * nh + i];
  }
}

std::array<std::vector<float>, 2> root_equities(const SpotData& sd, const std::vector<Card>& root_board) {
  std::array<std::vector<float>, 2> eq;
  const RiverBoardSet rbs =
      enumerate_river_boards(root_board, sd.hands, sd.weights, false, int(root_board.size()));
  // pfs equity(): each 5-card board weighs 0.5 (river root), 0.5 / 44 (turn root) or 1 / (45 * 44) (flop
  // root; each unordered (turn, river) pair once), times sum_j sign(rank_i - rank_j) * w_j.
  const double amount = root_board.size() == 5   ? 0.5
                        : root_board.size() == 4 ? 0.5 / 44.0
                                                 : 1.0 / (45.0 * 44.0);
  for (int p = 0; p < 2; ++p) {
    const RiverTerminalIndex ix(sd.hands[p], sd.hands[1 - p], rbs.boards);
    std::vector<double> acc(sd.hands[p].size(), 0.0);
    std::vector<float> out(sd.hands[p].size());
    const float* r[1] = {sd.weights[1 - p].data()};
    float* o[1] = {out.data()};
    const float one = 1.f;
    for (int b = 0; b < ix.n_boards(); ++b) {
      showdown_scan<1>(ix, b, r, &one, o);
      for (size_t i = 0; i < out.size(); ++i) acc[i] += double(out[i]);
    }
    eq[p].resize(sd.hands[p].size());
    for (size_t i = 0; i < out.size(); ++i)
      eq[p][i] = sd.compat_weight[p][i] > 0 ? float(acc[i] * amount / sd.compat_weight[p][i] + 0.5) : 0.f;
  }
  return eq;
}

RootValues make_root_values(const SpotData& sd, const std::array<std::vector<float>, 2>& root_cfv,
                            const std::array<std::vector<float>, 2>& equity, double starting_pot) {
  RootValues rv;
  const double half_pot = 0.5 * starting_pot;
  for (int p = 0; p < 2; ++p) {
    const int n = sd.num_hands(p);
    rv.ev[p].resize(n);
    double num = 0, den = 0;
    for (int i = 0; i < n; ++i) {
      const double w = sd.compat_weight[p][i];
      const double ev = w > 0 ? double(root_cfv[p][i]) * sd.num_combinations / w + half_pot : 0.0;
      rv.ev[p][i] = float(ev);
      const double nw = double(sd.weights[p][i]) * w;  // pfs normalized_weights at the root
      num += ev * nw;
      den += nw;
    }
    rv.game_value[p] = den > 0 ? num / den : 0.0;
    rv.equity[p] = equity[p];
  }
  return rv;
}

}  // namespace gs::detail
