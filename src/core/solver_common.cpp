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

  // Rake: postflop-solver's evaluate_internal constants, in the same f64 operations (pot = starting pot +
  // 2 x matched amount, half_pot = 0.5 x pot, rake = min(pot x rate, cap)).
  const TreeConfig& cfg = tree.config();
  raked = cfg.raked();
  if (!raked) return;
  rake_pay.assign(tree.size(), 0.f);
  showdown_d.assign(tree.size(), {0.0, 0.0, 0.0});
  const double n = num_combinations;
  for (uint32_t i = 0; i < tree.size(); ++i) {
    if (!tree.is_terminal(i)) continue;
    const TreeNode& t = tree.node(i);
    const int matched = t.kind == NodeKind::kFold ? t.commit[t.player] : t.commit[0];
    const double pot = double(cfg.starting_pot + 2 * matched);
    const double half_pot = 0.5 * pot;
    const double rake = cfg.rake_of(pot);
    const double win = (half_pot - rake) / n, lose = -half_pot / n, tie = -0.5 * rake / n;
    if (t.kind == NodeKind::kFold) {
      for (int p = 0; p < 2; ++p) {
        payoff_d[p][i] = p == t.player ? lose : win;
        payoff[p][i] = float(payoff_d[p][i]);
      }
    } else {
      showdown_d[i] = {win, tie, lose};
      // win W + tie T + lose L = (half_pot - rake / 2) / N x (W - L) - rake / 2 / N x (W + T + L).
      for (int p = 0; p < 2; ++p) {
        payoff_d[p][i] = (half_pot - 0.5 * rake) / n;
        payoff[p][i] = float(payoff_d[p][i]);
      }
      rake_pay[i] = float(tie);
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

void showdown_raked_f64(const RiverTerminalIndex& ix, int ub, const float* reach_in,
                        const std::array<double, 3>& amounts, float* out, float* stage) {
  const int nt = ix.n_trav(), nv = ix.n_valid_opp(ub), ntv = ix.n_valid_trav(ub);
  float* reach = stage;
  std::copy(reach_in, reach_in + ix.n_opp(), reach);
  const uint16_t* opp = &ix.concat_order()[size_t(ub) * ix.concat_stride()];  // global segment: rank order
  const uint16_t* ts = &ix.trav_sorted()[size_t(ub) * nt];
  const auto& oh = ix.opp_holes();
  const auto& th = ix.trav_holes();
  const auto& same = ix.same_hand();
  std::fill(out, out + nt, 0.f);

  // Whole compatible reach (zero reach skipped, as pfs does in this pass only).
  double sum = 0;
  std::array<double, kNumCards> minus{};
  for (int k = 0; k < nv; ++k) {
    const int o = opp[k];
    const float p = reach[o];
    if (p != 0.f) {
      sum += double(p);
      minus[oh[o].c1] += double(p);
      minus[oh[o].c2] += double(p);
    }
  }
  if (sum == 0.0) return;

  // Running sums over opponents with rank < r ("lt") and rank <= r ("le"), advanced per rank level of the
  // traverser's hands; at a new level the "lt" state continues from the "le" state of the previous one.
  double sum_lt = 0, sum_le = 0;
  std::array<double, kNumCards> minus_lt{}, minus_le{};
  int i_lt = 0, i_le = 0;
  uint16_t level = 0;  // ranks are > 0
  auto add = [&](double& s, std::array<double, kNumCards>& m, int o) {
    const double p = double(reach[o]);
    s += p;
    m[oh[o].c1] += p;
    m[oh[o].c2] += p;
  };
  const double a_win = amounts[0], a_tie = amounts[1], a_lose = amounts[2];
  for (int k = 0; k < ntv; ++k) {
    const int i = ts[k];
    const uint16_t r = ix.trav_rank(ub, i);
    if (r > level) {
      level = r;
      if (i_lt < i_le) {
        sum_lt = sum_le;
        minus_lt = minus_le;
        i_lt = i_le;
      }
      while (i_lt < nv && ix.opp_rank(ub, opp[i_lt]) < r) add(sum_lt, minus_lt, opp[i_lt++]);
      if (i_le < i_lt) {
        sum_le = sum_lt;
        minus_le = minus_lt;
        i_le = i_lt;
      }
      while (i_le < nv && ix.opp_rank(ub, opp[i_le]) == r) add(sum_le, minus_le, opp[i_le++]);
    }
    const Card c1 = th[i].c1, c2 = th[i].c2;
    const double total = sum - minus[c1] - minus[c2];
    const double win = sum_lt - minus_lt[c1] - minus_lt[c2];
    const double tie = sum_le - minus_le[c1] - minus_le[c2];
    const double same_reach = same[i] >= 0 ? double(reach[same[i]]) : 0.0;
    const double v = a_win * win + a_tie * (tie - win + same_reach) + a_lose * (total - tie);
    out[i] = float(v);
  }
}

static void refuse_compact_river(const TreeLayout& L, const TreeNode& n) {
  if (L.options().compact_river && n.street == Street::kRiver)
    throw std::logic_error("compact_river: no direct access to the river rows");
}

void arena_average_strategy(const TreeLayout& L, const Arena& arena, int nh, NodeRef at, float* out) {
  const TreeNode& n = L.tree().node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("average_strategy: not a decision node");
  refuse_compact_river(L, n);
  if (L.options().compact_average) {
    const uint16_t* u = arena.at<uint16_t>(L.offset(ArrayKind::kCumStrategy, at.node, at.board));
    const size_t st = size_t(L.average_stride(n.player));
    const int last = n.num_children - 1;
    for (int i = 0; i < nh; ++i) {
      float D = 0;
      for (int a = 0; a < last; ++a) D += float(u[size_t(a) * st + size_t(i)]);
      const float l = D < kAverageOne ? kAverageOne - D : 0.f;
      D += l;
      for (int a = 0; a < last; ++a)
        out[size_t(a) * size_t(nh) + size_t(i)] = float(u[size_t(a) * st + size_t(i)]) / D;
      out[size_t(last) * size_t(nh) + size_t(i)] = l / D;
    }
    return;
  }
  const float* s = arena.at<float>(L.offset(ArrayKind::kCumStrategy, at.node, at.board));
  normalize_rows(s, size_t(L.strategy_stride(n.player)), n.num_children, nh, false, out, size_t(nh));
}

void arena_current_strategy(const TreeLayout& L, const Arena& arena, int nh, NodeRef at, float* out) {
  const TreeNode& n = L.tree().node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("current_strategy: not a decision node");
  refuse_compact_river(L, n);
  if (L.options().half_regrets) {  // regret matching does not depend on the node's scale
    const _Float16* h = arena.at<_Float16>(L.offset(ArrayKind::kRegret, at.node, at.board));
    const size_t st = size_t(L.regret_stride(n.player));
    std::vector<float> rows(size_t(n.num_children) * size_t(nh));
    for (size_t a = 0; a < size_t(n.num_children); ++a)
      for (size_t i = 0; i < size_t(nh); ++i) rows[a * size_t(nh) + i] = float(h[a * st + i]);
    return normalize_rows(rows.data(), size_t(nh), n.num_children, nh, true, out, size_t(nh));
  }
  const float* r = arena.at<float>(L.offset(ArrayKind::kRegret, at.node, at.board));
  normalize_rows(r, size_t(L.strategy_stride(n.player)), n.num_children, nh, true, out, size_t(nh));
}

void arena_set_average_strategy(const TreeLayout& L, Arena& arena, const SpotData& sd, NodeRef at,
                                const float* strategy) {
  const TreeNode& n = L.tree().node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("set_average_strategy: not a decision node");
  refuse_compact_river(L, n);
  const size_t st = size_t(L.strategy_stride(n.player));
  const int k = n.num_children, nh = sd.num_hands(n.player);
  const CardMask bm = board_mask(L, n.street, at.board);
  if (L.options()
          .compact_average) {  // stored normalized, so normalize here (uniform where the row sums to 0)
    uint16_t* u = arena.at<uint16_t>(L.offset(ArrayKind::kCumStrategy, at.node, at.board));
    const size_t ast = size_t(L.average_stride(n.player));
    for (int i = 0; i < nh; ++i) {
      const bool blocked = (sd.hand_mask[n.player][i] & bm) != 0;
      float D = 0;
      for (int a = 0; a < k; ++a) D += strategy[size_t(a) * nh + i];
      const bool uniform = blocked || !(D > 0.f);
      for (int a = 0; a + 1 < k; ++a)
        u[size_t(a) * ast + size_t(i)] =
            average_u16(uniform ? 1.0f / float(k) : strategy[size_t(a) * nh + i] / D);
    }
    return;
  }
  float* s = arena.at<float>(L.offset(ArrayKind::kCumStrategy, at.node, at.board));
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
