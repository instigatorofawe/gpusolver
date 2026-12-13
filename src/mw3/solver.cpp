// Exact 3-way NLHE postflop solver (Phase 1: multithreaded CPU DCFR for river, turn, and flop roots).
#include "gpusolver/mw3/solver.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "core/solver_common.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/mw3/layout.hpp"
#include "gpusolver/mw3/terminal.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/thread_pool.hpp"

// Never fuse a * b + c so DCFR arithmetic matches RefSolver / CpuSolver rounding.
#pragma clang fp contract(off)

namespace gs::mw3 {

namespace {

constexpr std::array<int, 2> opponents_of(int trav) {
  return {trav == 0 ? 1 : 0, trav == 2 ? 1 : 2};
}

CardMask validate_and_mask_board(const spot::MultiwayTree& tree, const std::vector<Card>& board) {
  const int expected = 3 + street_index(tree.config().initial_street);
  if (int(board.size()) != expected) {
    throw std::invalid_argument("Mw3Solver: board length (" + std::to_string(board.size()) +
                                ") does not match initial street (expected " + std::to_string(expected) + ")");
  }
  CardMask mask = 0;
  for (Card c : board) {
    if (c >= kNumCards) throw std::invalid_argument("Mw3Solver: invalid board card");
    const CardMask bit = card_bit(c);
    if (mask & bit) throw std::invalid_argument("Mw3Solver: duplicate card on board");
    mask |= bit;
  }
  return mask;
}

void validate_and_extract_hands(std::array<PrivateHands, kPlayers>&& in,
                                std::array<std::vector<Hole>, kPlayers>& holes,
                                std::array<std::vector<float>, kPlayers>& weights) {
  for (int p = 0; p < kPlayers; ++p) {
    auto& ph = in[size_t(p)];
    if (ph.hands.empty()) {
      throw std::invalid_argument("Mw3Solver: empty hand list for player " + std::to_string(p));
    }
    if (ph.weights.size() != ph.hands.size()) {
      throw std::invalid_argument("Mw3Solver: weights size does not match hands size for player " +
                                  std::to_string(p));
    }
    if (ph.hands.size() > size_t(kNumCombos)) {
      throw std::invalid_argument("Mw3Solver: too many hands for player " + std::to_string(p));
    }
    for (const Hole& h : ph.hands) {
      if (h.c1 >= kNumCards || h.c2 >= kNumCards || h.c1 == h.c2) {
        throw std::invalid_argument("Mw3Solver: invalid hole cards for player " + std::to_string(p));
      }
    }
    for (float w : ph.weights) {
      if (!(w > 0.f) || !std::isfinite(w)) {
        throw std::invalid_argument("Mw3Solver: weights must be finite and > 0 for player " + std::to_string(p));
      }
    }
    holes[size_t(p)] = std::move(ph.hands);
    weights[size_t(p)] = std::move(ph.weights);
  }
}

struct alignas(kCacheLine) WorkerScratch {
  Mw3TerminalWorkspace term_ws;
  std::vector<float> sigma_tmp;   // max_actions * slot_stride
  std::vector<float> child_buf;   // (max_depth + 1) * max_actions * slot_stride
  std::vector<float> tmp_cfv;     // (max_depth + 1) * slot_stride
  std::vector<double> chance_acc; // kNumStreets * slot_stride
};

}  // namespace

struct Mw3Solver::Impl {
  enum class Mode { kTrain, kAverage, kBestResponse };

  const spot::MultiwayTree* tree;
  Mw3SolverOptions opts;
  Street initial_street;
  std::array<std::vector<float>, kPlayers> weights;
  std::array<std::vector<CardMask>, kPlayers> hand_mask;
  std::array<std::vector<double>, kPlayers> compat_weight;
  double num_combinations = 0.0;

  Mw3Layout layout;
  Arena arena;
  std::vector<Mw3BoardRanks> board_ranks;
  std::array<std::vector<Mw3PotDecomp>, kPlayers> decomp;

  int max_depth = 0;
  int max_actions = 1;
  size_t slot_stride = 16;

  std::unique_ptr<ThreadPool> pool;
  std::vector<WorkerScratch> workers;
  std::vector<float> par_cfv;  // max_par_children * slot_stride (used only at initial_street chance node)
  std::array<std::vector<float>, kPlayers> root_cfv;

  DiscountFactors df{};
  uint32_t iteration = 0;

  Impl(const spot::MultiwayTree& t, std::vector<Card> root_board, std::array<std::vector<Hole>, kPlayers> holes,
       std::array<std::vector<float>, kPlayers> w, double ncomb,
       std::array<std::vector<double>, kPlayers> compat, Mw3SolverOptions o)
      : tree(&t),
        opts(o),
        initial_street(t.config().initial_street),
        weights(std::move(w)),
        compat_weight(std::move(compat)),
        num_combinations(ncomb),
        layout(t, std::move(root_board), std::move(holes), weights, {o.use_isomorphism}),
        arena(layout.arena_bytes()) {
    // Per-hand masks and root cfv buffers.
    for (int p = 0; p < kPlayers; ++p) {
      const auto& hp = layout.hands()[size_t(p)];
      hand_mask[size_t(p)].resize(hp.size());
      for (size_t i = 0; i < hp.size(); ++i) hand_mask[size_t(p)][i] = hp[i].mask();
      root_cfv[size_t(p)].assign(hp.size(), 0.f);
    }

    // Tree depth and branching bounds.
    for (uint32_t i = 0; i < uint32_t(tree->size()); ++i) {
      const spot::MwNode& n = tree->node(i);
      if (int(n.depth) > max_depth) max_depth = int(n.depth);
      if (n.kind == NodeKind::kDecision && int(n.num_children) > max_actions) {
        max_actions = int(n.num_children);
      }
    }
    slot_stride = round_up(size_t(std::max(1, layout.max_hands())), 16);

    // Precompute river board hand ranks (if any unique river boards exist).
    if (!layout.unique_river_boards().empty()) {
      board_ranks = build_board_ranks(layout.hands(), layout.unique_river_boards());
    }

    // Precompute exact pot decompositions for all terminal nodes and all 3 traversers.
    for (int trav = 0; trav < kPlayers; ++trav) {
      decomp[size_t(trav)].resize(tree->size());
      for (uint32_t node = 0; node < uint32_t(tree->size()); ++node) {
        if (tree->is_terminal(node)) {
          decomp[size_t(trav)][node] =
              Mw3PotDecomp::from_terminal(*tree, node, trav, opts.rake, num_combinations, opts.odd_chip_unit);
        }
      }
    }

    // Determine thread pool size capped by parallel width on the next street.
    const int requested = opts.num_threads <= 0 ? default_thread_count() : opts.num_threads;
    int par_width = 1;
    int max_par_children = 0;
    if (initial_street == Street::kFlop) {
      max_par_children = layout.num_boards(Street::kTurn);
      par_width = std::max(1, max_par_children);
    } else if (initial_street == Street::kTurn) {
      max_par_children = layout.num_boards(Street::kRiver);
      par_width = std::max(1, max_par_children);
    }
    const int nthreads = std::max(1, std::min(requested, par_width));

    ThreadPoolOptions pool_opts;
    pool_opts.num_threads = nthreads;
    pool_opts.qos = opts.qos;
    pool = std::make_unique<ThreadPool>(pool_opts);

    // Preallocate per-worker scratch buffers once (zero allocations during iterate / evaluate).
    workers.resize(size_t(nthreads));
    const size_t depth_count = size_t(max_depth) + 1;
    for (WorkerScratch& ws : workers) {
      ws.term_ws.accum.assign(size_t(std::max(1, layout.max_hands())), 0.0);
      ws.sigma_tmp.assign(size_t(max_actions) * slot_stride, 0.f);
      ws.child_buf.assign(depth_count * size_t(max_actions) * slot_stride, 0.f);
      ws.tmp_cfv.assign(depth_count * slot_stride, 0.f);
      ws.chance_acc.assign(size_t(kNumStreets) * slot_stride, 0.0);
    }

    if (nthreads > 1 && max_par_children > 0) {
      par_cfv.assign(size_t(max_par_children) * slot_stride, 0.f);
    }
  }

  void validate_decision(uint32_t node, int board, const char* who) const {
    if (size_t(node) >= tree->size()) {
      throw std::invalid_argument(std::string(who) + ": node index out of range");
    }
    const spot::MwNode& n = tree->node(node);
    if (n.kind != NodeKind::kDecision) {
      throw std::invalid_argument(std::string(who) + ": not a decision node");
    }
    if (board < 0 || board >= layout.num_boards(n.street)) {
      throw std::invalid_argument(std::string(who) + ": board index out of range");
    }
  }

  template <Mode M>
  void traverse(int trav) {
    const auto opp = opponents_of(trav);
    const float* reach_a = weights[size_t(opp[0])].data();
    const float* reach_b = weights[size_t(opp[1])].data();
    walk<M>(0, 0, trav, 0, reach_a, reach_b, root_cfv[size_t(trav)].data(), 0);
  }

  template <Mode M>
  void walk(uint32_t node, int board, int trav, int worker, const float* reach_a, const float* reach_b, float* out,
            int depth) {
    switch (tree->node(node).kind) {
      case NodeKind::kDecision:
        walk_decision<M>(node, board, trav, worker, reach_a, reach_b, out, depth);
        return;
      case NodeKind::kChance:
        walk_chance<M>(node, board, trav, worker, reach_a, reach_b, out, depth);
        return;
      case NodeKind::kFold:
      case NodeKind::kShowdown:
        walk_terminal(node, board, trav, worker, reach_a, reach_b, out);
        return;
    }
  }

  template <Mode M>
  void walk_decision(uint32_t node, int board, int trav, int worker, const float* reach_a, const float* reach_b,
                     float* __restrict out, int depth) {
    const spot::MwNode& n = tree->node(node);
    const int k = int(n.num_children);
    const int actor = int(n.player);
    const int nt = layout.num_hands(trav);
    const auto kids = tree->children(node);
    WorkerScratch& ws = workers[size_t(worker)];
    float* child_buf_base = ws.child_buf.data() + size_t(depth) * size_t(max_actions) * slot_stride;

    if (actor == trav) {
      // Traverser decision: both opponent reaches pass unchanged to every child.
      for (int a = 0; a < k; ++a) {
        walk<M>(kids[size_t(a)], board, trav, worker, reach_a, reach_b, child_buf_base + size_t(a) * slot_stride,
                depth + 1);
      }

      if constexpr (M == Mode::kBestResponse) {
        const float* __restrict c0 = child_buf_base;
        std::copy(c0, c0 + nt, out);
        for (int a = 1; a < k; ++a) {
          const float* __restrict ca = child_buf_base + size_t(a) * slot_stride;
          for (int i = 0; i < nt; ++i) out[i] = out[i] > ca[i] ? out[i] : ca[i];
        }
        return;
      } else {
        const size_t st = size_t(layout.strategy_stride(trav));
        float* sigma = ws.sigma_tmp.data();
        if constexpr (M == Mode::kTrain) {
          const float* reg = arena.at<float>(layout.regret_offset(node, board));
          gs::detail::normalize_rows(reg, st, k, nt, true, sigma, slot_stride);
        } else {
          const float* cum = arena.at<float>(layout.cum_offset(node, board));
          gs::detail::normalize_rows(cum, st, k, nt, false, sigma, slot_stride);
        }

        for (int a = 0; a < k; ++a) {
          const float* __restrict sg = sigma + size_t(a) * slot_stride;
          const float* __restrict q = child_buf_base + size_t(a) * slot_stride;
          if (a == 0) {
            for (int i = 0; i < nt; ++i) out[i] = sg[i] * q[i];
          } else {
            for (int i = 0; i < nt; ++i) out[i] += sg[i] * q[i];
          }
        }

        if constexpr (M == Mode::kTrain) {
          float* cum = arena.at<float>(layout.cum_offset(node, board));
          float* reg = arena.at<float>(layout.regret_offset(node, board));
          const float alpha = df.alpha;
          const float beta = df.beta;
          const float gamma = df.gamma;
          for (int a = 0; a < k; ++a) {
            float* __restrict c = cum + size_t(a) * st;
            float* __restrict r = reg + size_t(a) * st;
            const float* __restrict sg = sigma + size_t(a) * slot_stride;
            const float* __restrict q = child_buf_base + size_t(a) * slot_stride;
            if (gamma != 0.f) {
              for (int i = 0; i < nt; ++i) c[i] = c[i] * gamma + sg[i];
            } else {
              for (int i = 0; i < nt; ++i) c[i] = sg[i];
            }
            for (int i = 0; i < nt; ++i) {
              const float coef = std::signbit(r[i]) ? beta : alpha;
              r[i] = (r[i] * coef + q[i]) - out[i];
            }
          }
        }
        return;
      }
    } else {
      // Opponent decision: multiply only this opponent's reach by its strategy; the other passes unchanged.
      const auto opp = opponents_of(trav);
      const int opp_slot = (actor == opp[0]) ? 0 : 1;
      const int na = layout.num_hands(actor);
      const size_t st = size_t(layout.strategy_stride(actor));
      float* sigma = ws.sigma_tmp.data();
      if constexpr (M == Mode::kTrain) {
        const float* reg = arena.at<float>(layout.regret_offset(node, board));
        gs::detail::normalize_rows(reg, st, k, na, true, sigma, slot_stride);
      } else {
        const float* cum = arena.at<float>(layout.cum_offset(node, board));
        gs::detail::normalize_rows(cum, st, k, na, false, sigma, slot_stride);
      }

      const float* __restrict actor_reach = (opp_slot == 0) ? reach_a : reach_b;
      for (int a = 0; a < k; ++a) {
        float* __restrict cr = child_buf_base + size_t(a) * slot_stride;
        const float* __restrict sg = sigma + size_t(a) * slot_stride;
        for (int j = 0; j < na; ++j) cr[j] = sg[j] * actor_reach[j];
      }

      float* __restrict tmp = ws.tmp_cfv.data() + size_t(depth) * slot_stride;
      for (int a = 0; a < k; ++a) {
        const float* cr = child_buf_base + size_t(a) * slot_stride;
        const float* next_a = (opp_slot == 0) ? cr : reach_a;
        const float* next_b = (opp_slot == 1) ? cr : reach_b;
        if (a == 0) {
          walk<M>(kids[0], board, trav, worker, next_a, next_b, out, depth + 1);
        } else {
          walk<M>(kids[size_t(a)], board, trav, worker, next_a, next_b, tmp, depth + 1);
          for (int i = 0; i < nt; ++i) out[i] += tmp[i];
        }
      }
    }
  }

  template <Mode M>
  void walk_chance(uint32_t node, int board, int trav, int worker, const float* reach_a, const float* reach_b,
                   float* __restrict out, int depth) {
    const spot::MwNode& n = tree->node(node);
    const Street s = n.street;
    const uint32_t child = tree->children(node)[0];
    const int nt = layout.num_hands(trav);
    const ChanceOutcomes& oc = layout.outcomes(s, board);
    const auto [b0, b1] = layout.child_boards(s, board);
    const int m = b1 - b0;
    const Mw3HandPermutations& perms = layout.hand_permutations();

    // 3 players hold 6 cards total: 43 remaining on flop->turn, 42 on turn->river.
    const int cards_left = kNumCards - (3 + street_index(s)) - 2 * kPlayers;
    const double inv_cards = 1.0 / double(cards_left);

    WorkerScratch& ws = workers[size_t(worker)];
    double* __restrict acc = ws.chance_acc.data() + size_t(street_index(s)) * slot_stride;

    const bool run_parallel = (s == initial_street) && (pool->num_threads() > 1) && (m > 1);
    if (run_parallel) {
      pool->parallel_for(0, size_t(m), 1, [&](size_t idx, int w) {
        walk<M>(child, b0 + int(idx), trav, w, reach_a, reach_b, par_cfv.data() + idx * slot_stride, depth + 1);
      });
      std::fill(acc, acc + nt, 0.0);
      for (int idx = 0; idx < m; ++idx) {
        const float* __restrict v = par_cfv.data() + size_t(idx) * slot_stride;
        for (int i = 0; i < nt; ++i) acc[i] += double(v[i]);
        for (const IsoChild& iso : oc.iso) {
          if (int(iso.rep) != idx) continue;
          const uint16_t* __restrict perm = perms.get(trav, iso.perm_id);
          for (int i = 0; i < nt; ++i) acc[i] += double(v[perm[i]]);
        }
      }
    } else {
      std::fill(acc, acc + nt, 0.0);
      float* __restrict child_out = ws.tmp_cfv.data() + size_t(depth) * slot_stride;
      for (int idx = 0; idx < m; ++idx) {
        walk<M>(child, b0 + idx, trav, worker, reach_a, reach_b, child_out, depth + 1);
        for (int i = 0; i < nt; ++i) acc[i] += double(child_out[i]);
        for (const IsoChild& iso : oc.iso) {
          if (int(iso.rep) != idx) continue;
          const uint16_t* __restrict perm = perms.get(trav, iso.perm_id);
          for (int i = 0; i < nt; ++i) acc[i] += double(child_out[perm[i]]);
        }
      }
    }

    for (int i = 0; i < nt; ++i) out[i] = float(acc[i] * inv_cards);
  }

  void walk_terminal(uint32_t node, int board, int trav, int worker, const float* reach_a, const float* reach_b,
                     float* out) {
    const spot::MwNode& n = tree->node(node);
    const Mw3PotDecomp& d = decomp[size_t(trav)][node];
    Mw3TerminalWorkspace& tws = workers[size_t(worker)].term_ws;
    if (d.is_fold_only()) {
      eval_mw3_fold(layout.hands(), layout.board(n.street, board).mask, d, reach_a, reach_b, out, tws);
    } else {
      const int ub = layout.river_unique_index(board);
      eval_mw3_terminal(layout.hands(), board_ranks[size_t(ub)], d, reach_a, reach_b, out, tws);
    }
  }
};

// ---------------------------------------------------------------------------
// Mw3Solver public interface
// ---------------------------------------------------------------------------

Mw3Solver::Mw3Solver(const spot::MultiwayTree& tree, std::vector<Card> board,
                     std::array<PrivateHands, kPlayers> hands, Mw3SolverOptions opts) {
  if (tree.players() != kPlayers) {
    throw std::invalid_argument("Mw3Solver: tree must have 3 players (got " + std::to_string(tree.players()) + ")");
  }
  if (tree.size() == 0) {
    throw std::invalid_argument("Mw3Solver: tree is empty");
  }
  if (opts.odd_chip_unit < 1) {
    throw std::invalid_argument("Mw3Solver: odd_chip_unit must be >= 1");
  }
  if (const std::string rake_err = opts.rake.validate(); !rake_err.empty()) {
    throw std::invalid_argument("Mw3Solver: invalid rake rule: " + rake_err);
  }

  const CardMask root_mask = validate_and_mask_board(tree, board);
  std::array<std::vector<Hole>, kPlayers> holes;
  std::array<std::vector<float>, kPlayers> weights;
  validate_and_extract_hands(std::move(hands), holes, weights);

  const double ncomb = compute_num_combinations(holes, weights, root_mask);
  if (!(ncomb > 0.0)) {
    throw std::invalid_argument("Mw3Solver: no compatible 3-hand triples on root board");
  }
  auto compat = compute_compat_weights(holes, weights, root_mask);

  impl_ = std::make_unique<Impl>(tree, std::move(board), std::move(holes), std::move(weights), ncomb,
                                 std::move(compat), opts);
}

Mw3Solver::~Mw3Solver() = default;

void Mw3Solver::iterate(int n) {
  for (int k = 0; k < n; ++k) {
    impl_->df = discount_factors(impl_->opts.dcfr, impl_->iteration);
    for (int p = 0; p < kPlayers; ++p) {
      impl_->traverse<Impl::Mode::kTrain>(p);
    }
    ++impl_->iteration;
  }
}

uint32_t Mw3Solver::iterations() const { return impl_->iteration; }

int Mw3Solver::num_threads() const { return impl_->pool->num_threads(); }

std::array<double, kPlayers> Mw3Solver::current_values() {
  std::array<double, kPlayers> vals{};
  for (int p = 0; p < kPlayers; ++p) {
    impl_->traverse<Impl::Mode::kAverage>(p);
    const auto& w = impl_->weights[size_t(p)];
    const auto& cfv = impl_->root_cfv[size_t(p)];
    double sum = 0.0;
    for (size_t i = 0; i < w.size(); ++i) sum += double(w[i]) * double(cfv[i]);
    vals[size_t(p)] = sum;
  }
  return vals;
}

std::array<double, kPlayers> Mw3Solver::best_response_values() {
  std::array<double, kPlayers> vals{};
  for (int p = 0; p < kPlayers; ++p) {
    impl_->traverse<Impl::Mode::kBestResponse>(p);
    const auto& w = impl_->weights[size_t(p)];
    const auto& cfv = impl_->root_cfv[size_t(p)];
    double sum = 0.0;
    for (size_t i = 0; i < w.size(); ++i) sum += double(w[i]) * double(cfv[i]);
    vals[size_t(p)] = sum;
  }
  return vals;
}

Mw3EvalResult Mw3Solver::evaluate() {
  Mw3EvalResult res;
  res.current_values = current_values();
  res.best_response_values = best_response_values();
  double nc = 0.0;
  for (int p = 0; p < kPlayers; ++p) {
    res.gains[size_t(p)] = res.best_response_values[size_t(p)] - res.current_values[size_t(p)];
    nc += res.gains[size_t(p)];
  }
  res.nash_conv = nc;
  const double pot = double(impl_->tree->config().starting_pot);
  res.nash_conv_pct = 100.0 * nc / pot;
  res.mean_gain_pct = 100.0 * (nc / double(kPlayers)) / pot;
  return res;
}

Mw3RootValues Mw3Solver::root_values() {
  Mw3RootValues rv;
  for (int p = 0; p < kPlayers; ++p) {
    impl_->traverse<Impl::Mode::kAverage>(p);
    const auto& w = impl_->weights[size_t(p)];
    const auto& cfv = impl_->root_cfv[size_t(p)];
    const auto& cw = impl_->compat_weight[size_t(p)];
    rv.ev[size_t(p)].resize(w.size());
    double gv = 0.0;
    for (size_t i = 0; i < w.size(); ++i) {
      rv.ev[size_t(p)][i] = cw[i] > 0.0 ? float(double(cfv[i]) * impl_->num_combinations / cw[i]) : 0.f;
      gv += double(w[i]) * double(cfv[i]);
    }
    rv.game_value[size_t(p)] = gv;
  }
  return rv;
}

void Mw3Solver::average_strategy(uint32_t node, int board, float* out) const {
  impl_->validate_decision(node, board, "Mw3Solver::average_strategy");
  if (!out) throw std::invalid_argument("Mw3Solver::average_strategy: null output pointer");
  const spot::MwNode& n = impl_->tree->node(node);
  const int actor = int(n.player);
  const int nh = impl_->layout.num_hands(actor);
  const float* src = impl_->arena.at<float>(impl_->layout.cum_offset(node, board));
  gs::detail::normalize_rows(src, size_t(impl_->layout.strategy_stride(actor)), int(n.num_children), nh, false, out,
                             size_t(nh));
}

std::vector<float> Mw3Solver::average_strategy(uint32_t node, int board) const {
  impl_->validate_decision(node, board, "Mw3Solver::average_strategy");
  const spot::MwNode& n = impl_->tree->node(node);
  const int actor = int(n.player);
  std::vector<float> out(size_t(n.num_children) * size_t(impl_->layout.num_hands(actor)));
  average_strategy(node, board, out.data());
  return out;
}

void Mw3Solver::current_strategy(uint32_t node, int board, float* out) const {
  impl_->validate_decision(node, board, "Mw3Solver::current_strategy");
  if (!out) throw std::invalid_argument("Mw3Solver::current_strategy: null output pointer");
  const spot::MwNode& n = impl_->tree->node(node);
  const int actor = int(n.player);
  const int nh = impl_->layout.num_hands(actor);
  const float* src = impl_->arena.at<float>(impl_->layout.regret_offset(node, board));
  gs::detail::normalize_rows(src, size_t(impl_->layout.strategy_stride(actor)), int(n.num_children), nh, true, out,
                             size_t(nh));
}

void Mw3Solver::set_average_strategy(uint32_t node, int board, const float* strategy) {
  impl_->validate_decision(node, board, "Mw3Solver::set_average_strategy");
  if (!strategy) throw std::invalid_argument("Mw3Solver::set_average_strategy: null strategy pointer");
  const spot::MwNode& n = impl_->tree->node(node);
  const int actor = int(n.player);
  const int k = int(n.num_children);
  const int nh = impl_->layout.num_hands(actor);
  const size_t st = size_t(impl_->layout.strategy_stride(actor));
  float* dst = impl_->arena.at<float>(impl_->layout.cum_offset(node, board));
  const CardMask bm = impl_->layout.board(n.street, board).mask;
  const auto& hm = impl_->hand_mask[size_t(actor)];
  const float uniform = 1.0f / float(k);
  for (int i = 0; i < nh; ++i) {
    const bool blocked = (hm[size_t(i)] & bm) != 0;
    for (int a = 0; a < k; ++a) {
      dst[size_t(a) * st + size_t(i)] = blocked ? uniform : strategy[size_t(a) * size_t(nh) + size_t(i)];
    }
  }
}

const spot::MultiwayTree& Mw3Solver::tree() const { return *impl_->tree; }

const Mw3Layout& Mw3Solver::layout() const { return impl_->layout; }

const std::vector<Hole>& Mw3Solver::hands(int p) const {
  if (p < 0 || p >= kPlayers) throw std::out_of_range("Mw3Solver::hands: player index out of range");
  return impl_->layout.hands()[size_t(p)];
}

const std::vector<float>& Mw3Solver::initial_weights(int p) const {
  if (p < 0 || p >= kPlayers) throw std::out_of_range("Mw3Solver::initial_weights: player index out of range");
  return impl_->weights[size_t(p)];
}

double Mw3Solver::num_combinations() const { return impl_->num_combinations; }

size_t Mw3Solver::arena_bytes() const { return impl_->arena.size(); }

size_t Mw3Solver::memory_bytes() const {
  size_t b = impl_->arena.size();
  b += impl_->board_ranks.size() * sizeof(Mw3BoardRanks);
  for (const Mw3BoardRanks& br : impl_->board_ranks) {
    for (int p = 0; p < kPlayers; ++p) {
      b += br.rank[size_t(p)].size() * sizeof(HandRank);
      b += br.sorted[size_t(p)].size() * sizeof(uint16_t);
    }
  }
  for (int p = 0; p < kPlayers; ++p) {
    b += impl_->decomp[size_t(p)].size() * sizeof(Mw3PotDecomp);
    b += impl_->weights[size_t(p)].size() * sizeof(float);
    b += impl_->hand_mask[size_t(p)].size() * sizeof(CardMask);
    b += impl_->compat_weight[size_t(p)].size() * sizeof(double);
    b += impl_->root_cfv[size_t(p)].size() * sizeof(float);
  }
  b += impl_->workers.size() * sizeof(WorkerScratch);
  for (const WorkerScratch& ws : impl_->workers) {
    b += ws.term_ws.accum.size() * sizeof(double);
    b += ws.sigma_tmp.size() * sizeof(float);
    b += ws.child_buf.size() * sizeof(float);
    b += ws.tmp_cfv.size() * sizeof(float);
    b += ws.chance_acc.size() * sizeof(double);
  }
  b += impl_->par_cfv.size() * sizeof(float);
  return b;
}

}  // namespace gs::mw3
