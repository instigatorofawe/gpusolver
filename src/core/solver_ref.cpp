#include "gpusolver/solver_ref.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>

// postflop-solver (Rust) never fuses a * b + c; neither do we, so node arithmetic rounds identically.
#pragma clang fp contract(off)

namespace gs {

DiscountFactors discount_factors(const DcfrParams& p, uint32_t t) {
  // Largest power of 4 <= t (0 for t = 0): 0, 1, 1, 1, 4, ..., 4, 16, ...
  const uint32_t p4 = t == 0 ? 0u : 1u << ((31 - std::countl_zero(t)) & ~1);
  const double ta = t > 0 ? double(t - 1) : 0.0;
  const double tg = double(p.reset_at_powers_of_4 ? t - p4 : t);
  // pfs computes t^1.5 as t * sqrt(t) and the cube with powi; use the same forms for the defaults so the
  // f32 factors are bit-identical.
  const double pa = p.alpha == 1.5 ? ta * std::sqrt(ta) : std::pow(ta, p.alpha);
  const double pb = std::pow(ta, p.beta);
  const double g = tg / (tg + 1.0);
  const double pg = p.gamma == 3.0 ? g * g * g : std::pow(g, p.gamma);
  return {float(pa / (pa + 1.0)), float(pb / (pb + 1.0)), float(pg)};
}

namespace {

LayoutOptions layout_options(const RefSolverOptions& o) {
  if (o.chunk_size < 0 || o.scratch_ring < 0) throw std::invalid_argument("RefSolver: negative chunk options");
  LayoutOptions l;
  l.chunk_size = o.chunk_size;
  l.scratch_ring = o.scratch_ring;
  l.use_isomorphism = o.use_isomorphism;
  return l;
}

// dst[a * dst_stride + i] = row-normalized src over actions (pfs regret_matching / normalized_strategy):
// x = clamp ? max(src, 0) : src; dst = x / sum_a x (summed in action order), or 1 / k where the sum is +0.
// Row-wise so every loop vectorizes over hands; the arithmetic per element is the same as pfs's.
void normalize_rows(const float* __restrict src, size_t src_stride, int k, int n, bool clamp, float* __restrict dst,
                    size_t dst_stride) {
  alignas(64) float denom[kNumCombos];
  const float uniform = 1.0f / float(k);
  for (int a = 0; a < k; ++a) {
    const float* __restrict s = src + a * src_stride;
    float* __restrict d = dst + a * dst_stride;
    for (int i = 0; i < n; ++i) {
      const float x = clamp ? (s[i] > 0.f ? s[i] : 0.f) : s[i];
      d[i] = x;
      denom[i] = a == 0 ? x : denom[i] + x;
    }
  }
  for (int a = 0; a < k; ++a) {
    float* __restrict d = dst + a * dst_stride;
    for (int i = 0; i < n; ++i) d[i] = std::bit_cast<uint32_t>(denom[i]) == 0 ? uniform : d[i] / denom[i];
  }
}

}  // namespace

RefSolver::RefSolver(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
                     RefSolverOptions opts)
    : tree_(&tree),
      opts_(opts),
      root_board_(std::move(board)),
      hands_{std::move(hands[0].hands), std::move(hands[1].hands)},
      weights_{std::move(hands[0].weights), std::move(hands[1].weights)},
      layout_(tree, root_board_, hands_, layout_options(opts), isomorphic_outcomes, weights_),
      arena_(layout_.arena_bytes()) {
  for (int p = 0; p < 2; ++p) {
    if (weights_[p].size() != hands_[p].size()) throw std::invalid_argument("RefSolver: weights must match hands");
    for (float w : weights_[p])
      if (!(w > 0.f) || !std::isfinite(w)) throw std::invalid_argument("RefSolver: weights must be finite and > 0");
  }
  for (int p = 0; p < 2; ++p) river_index_.emplace_back(hands_[p], hands_[1 - p], layout_.unique_river_boards());
  perms_ = hand_permutations(hands_);

  for (int p = 0; p < 2; ++p) {
    hand_mask_[p].resize(hands_[p].size());
    for (size_t i = 0; i < hands_[p].size(); ++i) hand_mask_[p][i] = hands_[p][i].mask();
  }
  for (int p = 0; p < 2; ++p) {
    const int o = 1 - p;
    compat_weight_[p].assign(hands_[p].size(), 0.0);
    same_hand_[p].assign(hands_[p].size(), -1);
    for (size_t i = 0; i < hands_[p].size(); ++i) {
      double w = 0;
      for (size_t j = 0; j < hands_[o].size(); ++j) {
        if (hand_mask_[p][i] == hand_mask_[o][j]) same_hand_[p][i] = int16_t(j);
        if (!(hand_mask_[p][i] & hand_mask_[o][j])) w += double(weights_[o][j]);
      }
      compat_weight_[p][i] = w;
    }
  }
  num_combinations_ = 0;
  for (size_t i = 0; i < hands_[0].size(); ++i) num_combinations_ += double(weights_[0][i]) * compat_weight_[0][i];
  if (!(num_combinations_ > 0)) throw std::invalid_argument("RefSolver: no valid hand pair");

  for (int p = 0; p < 2; ++p) {
    payoff_[p].assign(tree.size(), 0.f);
    payoff_d_[p].assign(tree.size(), 0.0);
    for (uint32_t i = 0; i < tree.size(); ++i) {
      if (!tree.is_terminal(i)) continue;
      payoff_d_[p][i] = tree.payoff(i, p) / num_combinations_;
      payoff_[p][i] = float(payoff_d_[p][i]);
    }
  }

  const size_t ss = size_t(layout_.scratch_stride());
  sigma_.assign(size_t(kMaxActions) * ss, 0.f);
  chance_acc_.assign(size_t(tree.max_depth() + 1) * ss, 0.0);
  stage_.assign(ss, 0.f);
  for (int p = 0; p < 2; ++p) root_cfv_[p].assign(hands_[p].size(), 0.f);
}

CardMask RefSolver::board_mask(Street s, int b) const {
  const BoardInstance& bi = layout_.board(s, b);
  CardMask m = 0;
  for (int k = 0; k < bi.num_cards; ++k) m |= card_bit(bi.cards[k]);
  return m;
}

// ---------------------------------------------------------------------------
// Strategies
// ---------------------------------------------------------------------------

void RefSolver::regret_matching(uint32_t node, int board, float* sigma) const {
  const TreeNode& n = tree_->node(node);
  const float* r = arena_.at<float>(layout_.offset(ArrayKind::kRegret, node, board));
  normalize_rows(r, size_t(layout_.strategy_stride(n.player)), n.num_children, num_hands(n.player), true, sigma,
                 size_t(layout_.scratch_stride()));
}

void RefSolver::normalized_average(uint32_t node, int board, float* sigma) const {
  const TreeNode& n = tree_->node(node);
  const float* s = arena_.at<float>(layout_.offset(ArrayKind::kCumStrategy, node, board));
  normalize_rows(s, size_t(layout_.strategy_stride(n.player)), n.num_children, num_hands(n.player), false, sigma,
                 size_t(layout_.scratch_stride()));
}

void RefSolver::average_strategy(NodeRef at, float* out) const {
  const TreeNode& n = tree_->node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("average_strategy: not a decision node");
  const float* s = arena_.at<float>(layout_.offset(ArrayKind::kCumStrategy, at.node, at.board));
  const int nh = num_hands(n.player);
  normalize_rows(s, size_t(layout_.strategy_stride(n.player)), n.num_children, nh, false, out, size_t(nh));
}

std::vector<float> RefSolver::average_strategy(NodeRef at) const {
  const TreeNode& n = tree_->node(at.node);
  std::vector<float> out(size_t(n.num_children) * size_t(num_hands(n.player)));
  average_strategy(at, out.data());
  return out;
}

void RefSolver::current_strategy(NodeRef at, float* out) const {
  const TreeNode& n = tree_->node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("current_strategy: not a decision node");
  const float* r = arena_.at<float>(layout_.offset(ArrayKind::kRegret, at.node, at.board));
  const int nh = num_hands(n.player);
  normalize_rows(r, size_t(layout_.strategy_stride(n.player)), n.num_children, nh, true, out, size_t(nh));
}

void RefSolver::set_average_strategy(NodeRef at, const float* strategy) {
  const TreeNode& n = tree_->node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("set_average_strategy: not a decision node");
  float* s = arena_.at<float>(layout_.offset(ArrayKind::kCumStrategy, at.node, at.board));
  const size_t st = size_t(layout_.strategy_stride(n.player));
  const int k = n.num_children, nh = num_hands(n.player);
  const CardMask bm = board_mask(n.street, at.board);
  for (int i = 0; i < nh; ++i) {
    const bool blocked = (hand_mask_[n.player][i] & bm) != 0;
    for (int a = 0; a < k; ++a) s[a * st + i] = blocked ? 1.0f / float(k) : strategy[size_t(a) * nh + i];
  }
}

// ---------------------------------------------------------------------------
// Traversal
// ---------------------------------------------------------------------------

void RefSolver::run(Mode m, int trav) {
  const int no = num_hands(1 - trav);
  std::copy(weights_[1 - trav].begin(), weights_[1 - trav].begin() + no, scratch(layout_.reach_offset(0, 0)));
  switch (m) {
    case Mode::kTrain:
      walk<Mode::kTrain>(0, 0, trav);
      break;
    case Mode::kAverage:
      walk<Mode::kAverage>(0, 0, trav);
      break;
    case Mode::kBestResponse:
      walk<Mode::kBestResponse>(0, 0, trav);
      break;
  }
  const float* v = scratch(layout_.cfv_offset(0, 0));
  std::copy(v, v + num_hands(trav), root_cfv_[trav].begin());
}

template <RefSolver::Mode M>
void RefSolver::walk(uint32_t node, int board, int trav) {
  switch (tree_->node(node).kind) {
    case NodeKind::kDecision:
      decision<M>(node, board, trav);
      return;
    case NodeKind::kChance:
      chance<M>(node, board, trav);
      return;
    case NodeKind::kFold:
    case NodeKind::kShowdown:
      terminal(node, board, trav);
      return;
  }
}

template <RefSolver::Mode M>
void RefSolver::decision(uint32_t node, int board, int trav) {
  const TreeNode& n = tree_->node(node);
  const int k = n.num_children;
  const int nt = num_hands(trav), no = num_hands(1 - trav);
  const auto kids = tree_->children(node);
  const size_t ss = size_t(layout_.scratch_stride());
  const float* reach = scratch(layout_.reach_offset(node, board));
  float* sigma = sigma_.data();
  const float* cfv[kMaxActions];

  if (n.player == trav) {
    for (int a = 0; a < k; ++a) {
      std::copy(reach, reach + no, scratch(layout_.reach_offset(kids[a], board)));
      walk<M>(kids[a], board, trav);
    }
    for (int a = 0; a < k; ++a) cfv[a] = scratch(layout_.cfv_offset(kids[a], board));
    float* __restrict out = scratch(layout_.cfv_offset(node, board));  // over the reach row, no longer needed

    if constexpr (M == Mode::kBestResponse) {
      std::copy(cfv[0], cfv[0] + nt, out);
      for (int a = 1; a < k; ++a) {
        const float* __restrict c = cfv[a];
        for (int i = 0; i < nt; ++i) out[i] = out[i] > c[i] ? out[i] : c[i];
      }
      return;
    } else {
      if constexpr (M == Mode::kTrain) regret_matching(node, board, sigma);
      else normalized_average(node, board, sigma);
      for (int a = 0; a < k; ++a) {
        const float* __restrict sg = sigma + a * ss;
        const float* __restrict c = cfv[a];
        if (a == 0) {
          for (int i = 0; i < nt; ++i) out[i] = sg[i] * c[i];
        } else {
          for (int i = 0; i < nt; ++i) out[i] += sg[i] * c[i];
        }
      }
      if constexpr (M == Mode::kTrain) {
        const size_t st = size_t(layout_.strategy_stride(trav));
        float* cum = arena_.at<float>(layout_.offset(ArrayKind::kCumStrategy, node, board));
        float* reg = arena_.at<float>(layout_.offset(ArrayKind::kRegret, node, board));
        const float alpha = df_.alpha, beta = df_.beta, gamma = df_.gamma;
        for (int a = 0; a < k; ++a) {
          float* __restrict c = cum + a * st;
          float* __restrict r = reg + a * st;
          const float* __restrict s = sigma + a * ss;
          const float* __restrict q = cfv[a];
          for (int i = 0; i < nt; ++i) {
            c[i] = c[i] * gamma + s[i];
            const float coef = std::signbit(r[i]) ? beta : alpha;
            r[i] = r[i] * coef + q[i];
            r[i] -= out[i];
          }
        }
      }
    }
  } else {
    if constexpr (M == Mode::kTrain) regret_matching(node, board, sigma);
    else normalized_average(node, board, sigma);
    for (int a = 0; a < k; ++a) {
      float* __restrict cr = scratch(layout_.reach_offset(kids[a], board));
      const float* __restrict s = sigma + a * ss;
      for (int j = 0; j < no; ++j) cr[j] = s[j] * reach[j];
    }
    for (int a = 0; a < k; ++a) walk<M>(kids[a], board, trav);
    for (int a = 0; a < k; ++a) cfv[a] = scratch(layout_.cfv_offset(kids[a], board));
    float* __restrict out = scratch(layout_.cfv_offset(node, board));
    std::copy(cfv[0], cfv[0] + nt, out);
    for (int a = 1; a < k; ++a) {
      const float* __restrict c = cfv[a];
      for (int i = 0; i < nt; ++i) out[i] += c[i];
    }
  }
}

template <RefSolver::Mode M>
void RefSolver::chance(uint32_t node, int board, int trav) {
  const TreeNode& n = tree_->node(node);
  const Street s = n.street;
  const uint32_t child = tree_->children(node)[0];
  const int nt = num_hands(trav), no = num_hands(1 - trav);
  const size_t ss = size_t(layout_.scratch_stride());
  const float* reach = scratch(layout_.reach_offset(node, board));
  // Cards that can still come, given both players' hands: 52 - board - 4 (pfs chance_factor: 45 / 44).
  const float scale = 1.0f / float(kNumCards - (3 + street_index(s)) - 4);
  double* acc = chance_acc_.data() + size_t(n.depth) * ss;
  std::fill(acc, acc + nt, 0.0);

  const ChanceOutcomes& oc = layout_.outcomes(s, board);
  const auto [b0, b1] = layout_.child_boards(s, board);
  for (int cb = b0; cb < b1; ++cb) {
    float* cr = scratch(layout_.reach_offset(child, cb));
    for (int j = 0; j < no; ++j) cr[j] = reach[j] * scale;
    walk<M>(child, cb, trav);
    // Add the child's values now: with a pooled scratch ring, the next child may reuse its rows.
    const float* v = scratch(layout_.cfv_offset(child, cb));
    for (int i = 0; i < nt; ++i) acc[i] += double(v[i]);
    for (const IsoChild& iso : oc.iso) {
      if (iso.rep != cb - b0) continue;
      const uint16_t* perm = perms_.get(trav, iso.perm_id);
      for (int i = 0; i < nt; ++i) acc[i] += double(v[perm[i]]);
    }
  }
  float* out = scratch(layout_.cfv_offset(node, board));
  for (int i = 0; i < nt; ++i) out[i] = float(acc[i]);
}

void RefSolver::terminal(uint32_t node, int board, int trav) {
  const TreeNode& n = tree_->node(node);
  const float pay = payoff_[trav][node];
  const float* reach = scratch(layout_.reach_offset(node, board));
  float* out = scratch(layout_.cfv_offset(node, board));
  if (n.street == Street::kRiver) {
    const int ub = layout_.river_unique_index(board);
    const float* r[1] = {reach};
    float* o[1] = {out};
    if (opts_.f64_terminals) {
      if (n.kind == NodeKind::kShowdown) showdown_f64(trav, ub, reach, payoff_d_[trav][node], out);
      else fold_f64(trav, board_mask(n.street, board), reach, payoff_d_[trav][node], out);
      return;
    }
    if (n.kind == NodeKind::kShowdown) showdown_scan<1>(river_index_[trav], ub, r, &pay, o);  // in place
    else fold_scan<1>(river_index_[trav], ub, r, &pay, o);                                     // row 0 -> row 1
    return;
  }
  // Every showdown is on the river (all-in runouts are chance chains), so this is a flop / turn fold.
  fold_f64(trav, board_mask(n.street, board), reach, payoff_d_[trav][node], out);
}

// Fold on any board, postflop-solver's evaluator rounding: out[i] = payoff * (sum of opponent reach over
// hands compatible with hand i and the board), by inclusion-exclusion total + reach[same combo] - C[c1] -
// C[c2] (f64 sums in hand order, zero reach skipped, same association order as pfs). In place (out may alias
// reach), so the same-combo reach is staged first.
void RefSolver::fold_f64(int trav, CardMask board, const float* reach, double payoff, float* out) {
  const int nt = num_hands(trav), no = num_hands(1 - trav);
  const auto& oh = hands_[1 - trav];
  const auto& om = hand_mask_[1 - trav];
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
  const auto& same = same_hand_[trav];
  float* st = stage_.data();
  for (int i = 0; i < nt; ++i) st[i] = same[i] >= 0 ? reach[same[i]] : 0.f;
  const auto& th = hands_[trav];
  const auto& tm = hand_mask_[trav];
  for (int i = 0; i < nt; ++i) {
    if (tm[i] & board) {
      out[i] = 0.f;
      continue;
    }
    out[i] = float(payoff * (total + double(st[i]) - csum[th[i].c1] - csum[th[i].c2]));
  }
}

// River showdown with postflop-solver's two-pass sweep and rounding: traverser hands in (rank, index) order;
// opponent reach accumulated in f64 with per-card sums; win pass stores f32(win_amount * reach), loss pass
// adds f32(-win_amount * reach). Reads the reach while writing, so the reach row is staged first.
void RefSolver::showdown_f64(int trav, int ub, const float* reach_in, double amount_win, float* out) {
  const RiverTerminalIndex& ix = river_index_[trav];
  const int nt = ix.n_trav(), nv = ix.n_valid_opp(ub), ntv = ix.n_valid_trav(ub);
  float* reach = stage_.data();
  std::copy(reach_in, reach_in + ix.n_opp(), reach);
  const uint16_t* opp = &ix.concat_order()[size_t(ub) * ix.concat_stride()];  // global segment: rank order
  const uint16_t* ts = &ix.trav_sorted()[size_t(ub) * nt];
  const auto& oh = ix.opp_holes();
  const auto& th = ix.trav_holes();
  std::fill(out, out + nt, 0.f);
  std::array<double, kNumCards> minus{};
  double sum = 0;
  auto add = [&](int o) {
    const float p = reach[o];
    if (p != 0.f) {
      sum += double(p);
      minus[oh[o].c1] += double(p);
      minus[oh[o].c2] += double(p);
    }
  };
  int j = 0;
  for (int k = 0; k < ntv; ++k) {
    const int i = ts[k];
    const uint16_t r = ix.trav_rank(ub, i);
    while (j < nv && ix.opp_rank(ub, opp[j]) < r) add(opp[j++]);
    out[i] = float(amount_win * (sum - minus[th[i].c1] - minus[th[i].c2]));
  }
  sum = 0;
  minus.fill(0.0);
  j = nv - 1;
  const double amount_lose = -amount_win;
  for (int k = ntv - 1; k >= 0; --k) {
    const int i = ts[k];
    const uint16_t r = ix.trav_rank(ub, i);
    while (j >= 0 && ix.opp_rank(ub, opp[j]) > r) add(opp[j--]);
    out[i] += float(amount_lose * (sum - minus[th[i].c1] - minus[th[i].c2]));
  }
}

// ---------------------------------------------------------------------------
// Public driving / evaluation
// ---------------------------------------------------------------------------

void RefSolver::iterate(int n) {
  for (int k = 0; k < n; ++k) {
    df_ = discount_factors(opts_.dcfr, iteration_);
    run(Mode::kTrain, 0);
    run(Mode::kTrain, 1);
    ++iteration_;
  }
}

std::array<double, 2> RefSolver::best_response_values() {
  std::array<double, 2> br{};
  for (int p = 0; p < 2; ++p) {
    run(Mode::kBestResponse, p);
    for (int i = 0; i < num_hands(p); ++i) br[p] += double(weights_[p][i]) * double(root_cfv_[p][i]);
  }
  return br;
}

double RefSolver::exploitability() {
  const auto br = best_response_values();
  return 0.5 * (br[0] + br[1]);
}

double RefSolver::exploitability_pct() { return 100.0 * exploitability() / tree_->config().starting_pot; }

RootValues RefSolver::root_values() {
  if (equity_[0].empty()) {
    const RiverBoardSet rbs = enumerate_river_boards(root_board_, hands_, weights_, false, int(root_board_.size()));
    // pfs equity(): each 5-card board weighs 0.5 (river root), 0.5 / 44 (turn root) or 1 / (45 * 44) (flop
    // root; each unordered (turn, river) pair once), times sum_j sign(rank_i - rank_j) * w_j.
    const double amount = root_board_.size() == 5   ? 0.5
                          : root_board_.size() == 4 ? 0.5 / 44.0
                                                    : 1.0 / (45.0 * 44.0);
    for (int p = 0; p < 2; ++p) {
      const RiverTerminalIndex ix(hands_[p], hands_[1 - p], rbs.boards);
      std::vector<double> acc(hands_[p].size(), 0.0);
      std::vector<float> out(hands_[p].size());
      const float* r[1] = {weights_[1 - p].data()};
      float* o[1] = {out.data()};
      const float one = 1.f;
      for (int b = 0; b < ix.n_boards(); ++b) {
        showdown_scan<1>(ix, b, r, &one, o);
        for (size_t i = 0; i < out.size(); ++i) acc[i] += double(out[i]);
      }
      equity_[p].resize(hands_[p].size());
      for (size_t i = 0; i < out.size(); ++i)
        equity_[p][i] = compat_weight_[p][i] > 0 ? float(acc[i] * amount / compat_weight_[p][i] + 0.5) : 0.f;
    }
  }

  RootValues rv;
  const double half_pot = 0.5 * tree_->config().starting_pot;
  for (int p = 0; p < 2; ++p) {
    run(Mode::kAverage, p);
    const int n = num_hands(p);
    rv.ev[p].resize(n);
    double num = 0, den = 0;
    for (int i = 0; i < n; ++i) {
      const double w = compat_weight_[p][i];
      const double ev = w > 0 ? double(root_cfv_[p][i]) * num_combinations_ / w + half_pot : 0.0;
      rv.ev[p][i] = float(ev);
      const double nw = double(weights_[p][i]) * w;  // pfs normalized_weights at the root
      num += ev * nw;
      den += nw;
    }
    rv.game_value[p] = den > 0 ? num / den : 0.0;
    rv.equity[p] = equity_[p];
  }
  return rv;
}

// ---------------------------------------------------------------------------
// Navigation
// ---------------------------------------------------------------------------

std::vector<std::string> RefSolver::action_tokens(uint32_t node) const {
  std::vector<std::string> t;
  for (int a = 0; a < tree_->node(node).num_children; ++a) t.push_back(to_string(tree_->action(node, a)));
  return t;
}

std::optional<NodeRef> RefSolver::find(std::string_view path) const {
  NodeRef cur{0, 0};
  if (path.empty() || path == "-") return cur;
  size_t pos = 0;
  while (pos <= path.size()) {
    const size_t end = std::min(path.find('/', pos), path.size());
    const std::string_view tok = path.substr(pos, end - pos);
    pos = end + 1;
    const TreeNode& n = tree_->node(cur.node);
    if (n.kind == NodeKind::kChance) {
      if (tok.size() != 3 || tok[0] != 'D') return std::nullopt;
      const auto card = parse_card(tok.substr(1));
      if (!card) return std::nullopt;
      const uint32_t child = tree_->children(cur.node)[0];
      const Street cs = tree_->node(child).street;
      const auto [b0, b1] = layout_.child_boards(n.street, cur.board);
      int found = -1;
      for (int cb = b0; cb < b1 && found < 0; ++cb) {
        const BoardInstance& bi = layout_.board(cs, cb);
        if (bi.cards[bi.num_cards - 1] == *card) found = cb;
      }
      if (found < 0) return std::nullopt;
      cur = {child, found};
    } else if (n.kind == NodeKind::kDecision) {
      int found = -1;
      for (int a = 0; a < n.num_children && found < 0; ++a)
        if (to_string(tree_->action(cur.node, a)) == tok) found = a;
      if (found < 0) return std::nullopt;
      cur = {tree_->children(cur.node)[found], cur.board};
    } else {
      return std::nullopt;
    }
  }
  return cur;
}

std::string RefSolver::path(NodeRef at) const {
  std::vector<std::string> toks;
  uint32_t node = at.node;
  int board = at.board;
  while (tree_->node(node).parent >= 0) {
    const TreeNode& n = tree_->node(node);
    const uint32_t parent = uint32_t(n.parent);
    if (tree_->node(parent).kind == NodeKind::kChance) {
      const BoardInstance& bi = layout_.board(n.street, board);
      toks.push_back("D" + card_string(bi.cards[bi.num_cards - 1]));
      board = layout_.parent_board(n.street, board);
    } else {
      toks.push_back(to_string(n.action));
    }
    node = parent;
  }
  if (toks.empty()) return "-";
  std::string s;
  for (auto it = toks.rbegin(); it != toks.rend(); ++it) {
    if (!s.empty()) s += '/';
    s += *it;
  }
  return s;
}

std::vector<NodeRef> RefSolver::decision_instances() const {
  std::vector<NodeRef> out;
  for (uint32_t i = 0; i < tree_->size(); ++i) {
    const TreeNode& n = tree_->node(i);
    if (n.kind != NodeKind::kDecision) continue;
    for (int b = 0; b < layout_.num_boards(n.street); ++b) out.push_back({i, b});
  }
  return out;
}

}  // namespace gs
