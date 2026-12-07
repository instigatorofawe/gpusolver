#include "gpusolver/solver_ref.hpp"

#include "node_lock.hpp"
#include "solver_common.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>

// postflop-solver (Rust) never fuses a * b + c; neither do we, so node arithmetic rounds identically.
#pragma clang fp contract(off)

namespace gs {

namespace {

LayoutOptions layout_options(const RefSolverOptions& o) {
  if (o.chunk_size < 0 || o.scratch_ring < 0) throw std::invalid_argument("RefSolver: negative chunk options");
  LayoutOptions l;
  l.chunk_size = o.chunk_size;
  l.scratch_ring = o.scratch_ring;
  l.use_isomorphism = o.use_isomorphism;
  return l;
}

using detail::normalize_rows;

}  // namespace

RefSolver::RefSolver(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
                     RefSolverOptions opts)
    : tree_(&tree),
      opts_(opts),
      root_board_(std::move(board)),
      spot_(std::make_unique<detail::SpotData>(tree, std::move(hands), "RefSolver")),
      layout_(tree, root_board_, spot_->hands, layout_options(opts), isomorphic_outcomes, spot_->weights),
      arena_(layout_.arena_bytes()) {
  for (int p = 0; p < 2; ++p)
    river_index_.emplace_back(spot_->hands[p], spot_->hands[1 - p], layout_.unique_river_boards());
  perms_ = hand_permutations(spot_->hands);

  const size_t ss = size_t(layout_.scratch_stride());
  sigma_.assign(size_t(kMaxActions) * ss, 0.f);
  chance_acc_.assign(size_t(tree.max_depth() + 1) * ss, 0.0);
  stage_.assign(ss, 0.f);
  for (int p = 0; p < 2; ++p) root_cfv_[p].assign(spot_->hands[p].size(), 0.f);
  locks_ = std::make_unique<detail::LockTable>();
}

RefSolver::~RefSolver() = default;

const std::vector<Hole>& RefSolver::hands(int p) const { return spot_->hands[p]; }
const std::vector<float>& RefSolver::initial_weights(int p) const { return spot_->weights[p]; }
double RefSolver::num_combinations() const { return spot_->num_combinations; }
size_t RefSolver::memory_bytes() const {
  size_t b = arena_.size();
  for (const RiverTerminalIndex& ix : river_index_)
    b += ix.concat_order().size() * 2 + ix.segments().size() * 2 + ix.lookups().size() * sizeof(TravLookup);
  return b;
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
  detail::arena_average_strategy(layout_, arena_, num_hands(tree_->node(at.node).player), at, out);
}

void RefSolver::current_strategy(NodeRef at, float* out) const {
  detail::arena_current_strategy(layout_, arena_, num_hands(tree_->node(at.node).player), at, out);
}

void RefSolver::set_average_strategy(NodeRef at, const float* strategy) {
  detail::arena_set_average_strategy(layout_, arena_, *spot_, at, strategy);
}

void RefSolver::set_locks(const std::vector<NodeLock>& locks) {
  detail::LockTable unlocked;
  locks_->build(layout_, *spot_, locks, /*regrets=*/true, &unlocked);
  unlocked.write_all(arena_);
  locks_->write_all(arena_);
}

size_t RefSolver::locked_rows() const { return locks_->rows(); }

// ---------------------------------------------------------------------------
// Traversal
// ---------------------------------------------------------------------------

void RefSolver::run(Mode m, int trav) {
  const int no = num_hands(1 - trav);
  std::copy(spot_->weights[1 - trav].begin(), spot_->weights[1 - trav].begin() + no,
            scratch(layout_.reach_offset(0, 0)));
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
      if (const int32_t e = locks_->find(node, board); e >= 0)  // the constrained game (E10)
        locks_->best_response(locks_->entry(e), cfv, out);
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
  const float pay = spot_->payoff[trav][node];
  const float* reach = scratch(layout_.reach_offset(node, board));
  float* out = scratch(layout_.cfv_offset(node, board));
  if (n.street == Street::kRiver) {
    const int ub = layout_.river_unique_index(board);
    const float* r[1] = {reach};
    float* o[1] = {out};
    if (spot_->raked && n.kind == NodeKind::kShowdown) {  // docs/design/rake.md
      if (opts_.f64_terminals) {
        detail::showdown_raked_f64(river_index_[trav], ub, reach, spot_->showdown_d[node], out, stage_.data());
      } else {
        const float rk = spot_->rake_pay[node];
        showdown_scan_raked<1>(river_index_[trav], ub, r, &pay, &rk, o);  // in place
      }
      return;
    }
    if (opts_.f64_terminals) {
      if (n.kind == NodeKind::kShowdown) showdown_f64(trav, ub, reach, spot_->payoff_d[trav][node], out);
      else
        detail::fold_f64(*spot_, trav, detail::board_mask(layout_, n.street, board), reach,
                         spot_->payoff_d[trav][node], out, stage_.data());
      return;
    }
    if (n.kind == NodeKind::kShowdown) showdown_scan<1>(river_index_[trav], ub, r, &pay, o);  // in place
    else fold_scan<1>(river_index_[trav], ub, r, &pay, o);                                     // row 0 -> row 1
    return;
  }
  // Every showdown is on the river (all-in runouts are chance chains), so this is a flop / turn fold.
  detail::fold_f64(*spot_, trav, detail::board_mask(layout_, n.street, board), reach, spot_->payoff_d[trav][node],
                   out, stage_.data());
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
    for (int p = 0; p < 2; ++p) {
      run(Mode::kTrain, p);
      if (!locks_->empty()) locks_->write(arena_, p);  // regret fix-up (E10)
    }
    ++iteration_;
  }
}

std::array<double, 2> RefSolver::best_response_values() {
  std::array<double, 2> br{};
  for (int p = 0; p < 2; ++p) {
    run(Mode::kBestResponse, p);
    for (int i = 0; i < num_hands(p); ++i) br[p] += double(spot_->weights[p][i]) * double(root_cfv_[p][i]);
  }
  return br;
}

std::array<double, 2> RefSolver::current_values() {
  std::array<double, 2> ev{};
  for (int p = 0; p < 2; ++p) {
    run(Mode::kAverage, p);
    for (int i = 0; i < num_hands(p); ++i) ev[p] += double(spot_->weights[p][i]) * double(root_cfv_[p][i]);
  }
  return ev;
}

RootValues RefSolver::root_values() {
  if (equity_[0].empty()) equity_ = detail::root_equities(*spot_, root_board_);
  for (int p = 0; p < 2; ++p) run(Mode::kAverage, p);
  return detail::make_root_values(*spot_, root_cfv_, equity_, tree_->config().starting_pot);
}

}  // namespace gs
