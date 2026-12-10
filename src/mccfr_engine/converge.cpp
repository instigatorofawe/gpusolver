// Convergence measures for heads-up preflop strategies (MC11c step 1): see converge.hpp.
#include "mccfr_engine/converge.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "mccfr_engine/hu_flops_eval.hpp"
#include "mccfr_engine/nlhe_engine.hpp"

namespace gs::mccfr::nlhe::converge {

namespace {
constexpr int K = kClasses;
const double kNaN = std::numeric_limits<double>::quiet_NaN();

void check_two_seats(const rules::PreflopTree& tree) {
  if (tree.seats() != 2) throw std::invalid_argument("the convergence measures are heads-up (two seats)");
}
void check_profile(const rules::PreflopTree& tree, std::span<const double> p) {
  if (p.size() != size_t(K) * size_t(tree.counts().actions))
    throw std::invalid_argument("profile size does not match the tree");
}
const double* row_of(const rules::PreflopTree& tree, std::span<const double> p, int32_t node, int c) {
  const rules::Node& nd = tree.node(node);
  return p.data() + size_t(K) * size_t(tree.action_offset(nd.decision)) + size_t(c) * nd.num_edges;
}
// P(the opponent's play reaches the node | the seat holds class c), heads-up card removal by class pairs.
double opp_mass(const std::vector<double>& w2, const double* opp_reach, int c) {
  double num = 0, den = 0;
  for (int o = 0; o < K; ++o) {
    const double w = w2[size_t(c) * K + size_t(o)];
    num += w * opp_reach[o];
    den += w;
  }
  return den > 0 ? num / den : 0.0;
}
}  // namespace

const std::vector<double>& hu_pair_weights() {
  static const std::vector<double> w = [] {
    std::vector<double> x(size_t(K) * K, 0.0);
    for (int a = 0; a < kNumCombos; ++a)
      for (int b = 0; b < kNumCombos; ++b) {
        if (combo_mask(a) & combo_mask(b)) continue;
        x[size_t(kComboClass[size_t(a)]) * K + size_t(kComboClass[size_t(b)])] += 1.0;
      }
    return x;
  }();
  return w;
}

std::vector<double> own_reach(const rules::PreflopTree& tree, std::span<const double> profile) {
  check_two_seats(tree);
  check_profile(tree, profile);
  const size_t N = tree.size();
  std::vector<double> r(N * 2 * K, 0.0);
  std::fill(r.begin(), r.begin() + 2 * K, 1.0);
  for (int32_t n = 1; n < int32_t(N); ++n) {  // pre-order: the parent comes first
    const rules::Node& nd = tree.node(n);
    const int32_t u = nd.parent;
    const rules::Node& un = tree.node(u);
    std::copy(r.begin() + size_t(u) * 2 * K, r.begin() + size_t(u + 1) * 2 * K, r.begin() + size_t(n) * 2 * K);
    const int s = un.actor;
    for (int c = 0; c < K; ++c)
      r[size_t(n) * 2 * K + size_t(s) * K + size_t(c)] *= row_of(tree, profile, u, c)[nd.index_in_parent];
  }
  return r;
}

PreflopValues values_of(const pushfold::ClassGame& game, std::span<const double> profile,
                        const pushfold::Evaluation& ev) {
  const rules::PreflopTree& tree = game.tree();
  check_two_seats(tree);
  check_profile(tree, profile);
  const double bb = double(tree.spot().bb);
  const std::vector<double>& w2 = hu_pair_weights();
  const std::vector<double> reach = own_reach(tree, profile);
  auto rs = [&](int32_t n, int s) { return reach.data() + size_t(n) * 2 * K + size_t(s) * K; };
  PreflopValues v;
  v.action_ev.assign(profile.size(), kNaN);
  for (int32_t n : tree.decision_nodes()) {
    const rules::Node& nd = tree.node(n);
    const size_t base = size_t(K) * size_t(tree.action_offset(nd.decision));
    for (int c = 0; c < K; ++c) {
      const double m = opp_mass(w2, rs(n, 1 - nd.actor), c);
      if (!(m > 0)) continue;
      for (int a = 0; a < nd.num_edges; ++a)
        v.action_ev[base + size_t(c) * nd.num_edges + size_t(a)] =
            ev.action_value_bb[base + size_t(c) * nd.num_edges + size_t(a)] * bb / m;
    }
  }
  // Class values: per seat, the counterfactual values where the seat first acts plus the fold terminals reached
  // before it acts (heads-up: the other seat's folds), per dealt hand of the class.
  const auto cw = game.class_weight();
  std::vector<int32_t> term_of(tree.size(), -1);
  for (size_t i = 0; i < game.terminals().size(); ++i) term_of[size_t(game.terminals()[i].node)] = int32_t(i);
  for (int s = 0; s < 2; ++s) {
    v.class_value[size_t(s)].assign(K, 0.0);
    v.class_prob[size_t(s)].resize(K);
    for (int c = 0; c < K; ++c) v.class_prob[size_t(s)][size_t(c)] = cw[size_t(c)] / game.total_weight();
    std::vector<int32_t> stack{0};
    while (!stack.empty()) {
      const int32_t n = stack.back();
      stack.pop_back();
      const rules::Node& nd = tree.node(n);
      if (nd.kind == rules::NodeKind::kDecision) {
        if (nd.actor == s) {
          const size_t base = size_t(K) * size_t(tree.action_offset(nd.decision));
          for (int c = 0; c < K; ++c) {
            const double* row = row_of(tree, profile, n, c);
            double x = 0;
            for (int a = 0; a < nd.num_edges; ++a)
              x += row[a] * ev.action_value_bb[base + size_t(c) * nd.num_edges + size_t(a)];
            v.class_value[size_t(s)][size_t(c)] += x * bb;
          }
          continue;
        }
        for (const rules::Edge& e : tree.edges(n)) stack.push_back(e.child);
        continue;
      }
      const int32_t ti = term_of[size_t(n)];
      if (ti < 0) throw std::logic_error("values_of: a node that is neither a decision nor a terminal");
      const pushfold::TerminalInfo& t = game.terminals()[size_t(ti)];
      if (!t.contested.empty())
        throw std::invalid_argument("values_of: a showdown before the seat's first decision");
      for (int c = 0; c < K; ++c)
        v.class_value[size_t(s)][size_t(c)] += t.fixed[size_t(s)] * opp_mass(w2, rs(n, 1 - s), c);
    }
  }
  return v;
}

PreflopValues values_of(const rules::PreflopTree& tree, const FlopsEval& ev) {
  check_two_seats(tree);
  PreflopValues v;
  v.action_ev.assign(ev.action_cfv.size(), kNaN);
  for (int32_t n : tree.decision_nodes()) {
    const rules::Node& nd = tree.node(n);
    const size_t base = size_t(K) * size_t(tree.action_offset(nd.decision));
    for (int c = 0; c < K; ++c) {
      const double m = ev.opp_mass[size_t(nd.decision) * K + size_t(c)];
      if (!(m > 0)) continue;
      for (int a = 0; a < nd.num_edges; ++a) {
        const size_t i = base + size_t(c) * nd.num_edges + size_t(a);
        v.action_ev[i] = ev.action_cfv[i] / m;
      }
    }
  }
  for (int s = 0; s < 2; ++s) {
    v.class_value[size_t(s)] = ev.class_value[size_t(s)];
    v.class_prob[size_t(s)] = ev.class_prob[size_t(s)];
  }
  return v;
}

PreflopValues values_of_root(const PreflopGame& game, const NodeValues& root) {
  const rules::PreflopTree& tree = game.rules_tree();
  check_two_seats(tree);
  if (root.classes != K) throw std::invalid_argument("values_of_root: preflop root values (169 classes) expected");
  const double paid[2] = {game.paid_at(0, 0), game.paid_at(0, 1)};  // the blinds
  PreflopValues v;
  v.action_ev.assign(size_t(K) * size_t(tree.counts().actions), kNaN);
  v.action_se.assign(v.action_ev.size(), kNaN);
  const rules::Node& nd = tree.node(0);
  if (nd.kind == rules::NodeKind::kDecision && !root.action_ev.empty()) {
    const size_t base = size_t(K) * size_t(tree.action_offset(nd.decision));
    for (int c = 0; c < K; ++c)
      for (int a = 0; a < nd.num_edges; ++a) {
        const size_t i = base + size_t(c) * nd.num_edges + size_t(a);
        v.action_ev[i] = root.action_ev[size_t(a) * K + size_t(c)] - paid[size_t(nd.actor)];
        if (!root.action_se.empty()) v.action_se[i] = root.action_se[size_t(a) * K + size_t(c)];
      }
  }
  for (int s = 0; s < 2; ++s) {
    v.class_value[size_t(s)].assign(K, kNaN);
    v.class_se[size_t(s)].assign(K, kNaN);
    v.class_prob[size_t(s)].resize(K);
    for (int c = 0; c < K; ++c) {
      v.class_prob[size_t(s)][size_t(c)] = double(hand_class_size(c)) / double(kNumCombos);
      const size_t i = size_t(s) * K + size_t(c);
      if (root.weight[i] > 0) {
        v.class_value[size_t(s)][size_t(c)] = root.ev[i] - paid[s];
        if (!root.ev_se.empty()) v.class_se[size_t(s)][size_t(c)] = root.ev_se[i];
      }
    }
  }
  return v;
}

DistanceBasis make_basis(const rules::PreflopTree& tree, std::span<const double> reference,
                         const PreflopValues* rv, const DistanceOptions& opt, std::span<const double> pair_prob) {
  check_two_seats(tree);
  // The joint class distribution of the deal, [c0 * 169 + c1] (seat 0's class first).
  std::vector<double> full;
  if (pair_prob.empty()) {
    const std::vector<double>& w2 = hu_pair_weights();
    const double total = double(kNumCombos) * 1225.0;  // ordered (combo, combo) pairs without a shared card
    full.resize(w2.size());
    for (size_t i = 0; i < w2.size(); ++i) full[i] = w2[i] / total;
    pair_prob = full;
  }
  if (pair_prob.size() != size_t(K) * K) throw std::invalid_argument("make_basis: pair_prob must be 169 x 169");
  const std::vector<double> reach = own_reach(tree, reference);
  const size_t D = tree.decision_nodes().size();
  DistanceBasis b;
  b.weight.assign(D * K, 0.0);
  b.class_reach.assign(D * K, 0.0);
  b.edge.assign(D * K, 0);
  b.counted.assign(D * K, 0);
  b.reach.assign(D, 0.0);
  b.edge_by_values = rv != nullptr && !rv->action_ev.empty();
  for (int32_t n : tree.decision_nodes()) {
    const rules::Node& nd = tree.node(n);
    const size_t d = size_t(nd.decision);
    const double* me = reach.data() + size_t(n) * 2 * K + size_t(nd.actor) * K;
    const double* ot = reach.data() + size_t(n) * 2 * K + size_t(1 - nd.actor) * K;
    const size_t base = size_t(K) * size_t(tree.action_offset(nd.decision));
    for (int c = 0; c < K; ++c) {
      double num = 0, den = 0;  // sum over the opponent's classes of P(actor c, opponent o) (x its reach)
      for (int o = 0; o < K; ++o) {
        const double p = nd.actor == 0 ? pair_prob[size_t(c) * K + size_t(o)] : pair_prob[size_t(o) * K + size_t(c)];
        num += p * ot[o];
        den += p;
      }
      b.weight[d * K + size_t(c)] = me[c] * num;
      b.class_reach[d * K + size_t(c)] = den > 0 ? me[c] * num / den : 0.0;
      b.counted[d * K + size_t(c)] = b.class_reach[d * K + size_t(c)] >= opt.min_reach ? 1 : 0;
      b.reach[d] += b.weight[d * K + size_t(c)];
      // Edge: near-indifferent by the values where known, else mixed.
      const size_t k = nd.num_edges;
      bool decided = false;
      if (b.edge_by_values) {
        double best = -std::numeric_limits<double>::infinity(), second = best;
        int finite = 0;
        for (size_t a = 0; a < k; ++a) {
          const double x = rv->action_ev[base + size_t(c) * k + a];
          if (!std::isfinite(x)) continue;
          ++finite;
          if (x > best) {
            second = best;
            best = x;
          } else if (x > second) {
            second = x;
          }
        }
        if (finite == int(k)) {
          b.edge[d * K + size_t(c)] = best - second < opt.edge_gap_bb * opt.bb ? 1 : 0;
          decided = true;
        }
      }
      if (!decided) {
        const double* row = row_of(tree, reference, n, c);
        double mx = 0;
        for (size_t a = 0; a < k; ++a) mx = std::max(mx, row[a]);
        b.edge[d * K + size_t(c)] = mx < 1.0 - opt.mix_tol ? 1 : 0;
      }
    }
  }
  return b;
}

StrategyDistance strategy_distance(const rules::PreflopTree& tree, std::span<const double> a,
                                   std::span<const double> b, const DistanceBasis& basis) {
  check_two_seats(tree);
  check_profile(tree, a);
  check_profile(tree, b);
  StrategyDistance r;
  double wsum = 0, wl1 = 0, esum = 0, el1 = 0;
  r.worst_l1 = -1;
  for (int32_t n : tree.decision_nodes()) {
    const rules::Node& nd = tree.node(n);
    const size_t d = size_t(nd.decision);
    const size_t k = nd.num_edges;
    NodeDistance x;
    x.node = n;
    x.path = tree.path(n);
    x.actor = nd.actor;
    x.reach = basis.reach[d];
    double nl1 = 0, ne = 0;
    for (int c = 0; c < K; ++c) {
      const double* ra = row_of(tree, a, n, c);
      const double* rb = row_of(tree, b, n, c);
      double l1 = 0;
      for (size_t i = 0; i < k; ++i) l1 += std::fabs(ra[i] - rb[i]);
      const double w = basis.weight[d * K + size_t(c)];
      nl1 += w * l1;
      if (basis.edge[d * K + size_t(c)]) {
        ne += w;
        esum += w;
        el1 += w * l1;
      }
      if (basis.counted[d * K + size_t(c)] && l1 > r.worst_l1) {
        r.worst_l1 = l1;
        r.worst = x.path + " " + hand_class_name(c);
      }
    }
    wsum += basis.reach[d];
    wl1 += nl1;
    x.l1 = basis.reach[d] > 0 ? nl1 / basis.reach[d] : 0.0;
    x.edge_share = basis.reach[d] > 0 ? ne / basis.reach[d] : 0.0;
    r.nodes.push_back(std::move(x));
  }
  if (r.worst_l1 < 0) r.worst_l1 = 0;
  r.l1 = wsum > 0 ? wl1 / wsum : 0.0;
  r.l1_edge = esum > 0 ? el1 / esum : 0.0;
  r.edge_share = wsum > 0 ? esum / wsum : 0.0;
  return r;
}

EvDistance ev_distance(const rules::PreflopTree& tree, std::span<const double> ap, const PreflopValues& a,
                       std::span<const double> bp, const PreflopValues& b, const DistanceBasis& basis, double bb) {
  check_two_seats(tree);
  const double to_mbb = 1000.0 / bb;
  EvDistance r;
  double sum = 0, wsum = 0, se = 0;
  for (int s = 0; s < 2; ++s) {
    const auto& va = a.class_value[size_t(s)];
    const auto& vb = b.class_value[size_t(s)];
    if (va.size() != size_t(K) || vb.size() != size_t(K)) continue;
    const auto& pw = !b.class_prob[size_t(s)].empty() ? b.class_prob[size_t(s)] : a.class_prob[size_t(s)];
    for (int c = 0; c < K; ++c) {
      if (!std::isfinite(va[size_t(c)]) || !std::isfinite(vb[size_t(c)])) continue;
      const double w = pw.empty() ? double(hand_class_size(c)) / kNumCombos : pw[size_t(c)];
      const double dlt = std::fabs(va[size_t(c)] - vb[size_t(c)]) * to_mbb;
      sum += w * dlt;
      wsum += w;
      double e2 = 0;
      if (!a.class_se[size_t(s)].empty() && std::isfinite(a.class_se[size_t(s)][size_t(c)]))
        e2 += a.class_se[size_t(s)][size_t(c)] * a.class_se[size_t(s)][size_t(c)];
      if (!b.class_se[size_t(s)].empty() && std::isfinite(b.class_se[size_t(s)][size_t(c)]))
        e2 += b.class_se[size_t(s)][size_t(c)] * b.class_se[size_t(s)][size_t(c)];
      se += w * std::sqrt(e2) * to_mbb;
      if (dlt > r.max_abs_mbb) {
        r.max_abs_mbb = dlt;
        r.worst = tree.positions()[size_t(s)] + " " + hand_class_name(c);
      }
    }
  }
  r.mean_abs_mbb = wsum > 0 ? sum / wsum : kNaN;
  r.mean_se_mbb = wsum > 0 ? se / wsum : kNaN;
  // Conditional class values at every decision, where both sides' action values are exact.
  if (a.action_se.empty() && b.action_se.empty() && !a.action_ev.empty() && !b.action_ev.empty()) {
    double ns = 0, nw = 0;
    for (int32_t n : tree.decision_nodes()) {
      const rules::Node& nd = tree.node(n);
      const size_t d = size_t(nd.decision);
      const size_t k = nd.num_edges;
      const size_t base = size_t(K) * size_t(tree.action_offset(nd.decision));
      for (int c = 0; c < K; ++c) {
        const double w = basis.weight[d * K + size_t(c)];
        if (!(w > 0)) continue;
        const double* ra = row_of(tree, ap, n, c);
        const double* rb = row_of(tree, bp, n, c);
        double ea = 0, eb = 0;
        bool ok = true;
        for (size_t i = 0; i < k; ++i) {
          const double xa = a.action_ev[base + size_t(c) * k + i], xb = b.action_ev[base + size_t(c) * k + i];
          if (ra[i] > 0) {
            ok = ok && std::isfinite(xa);
            if (std::isfinite(xa)) ea += ra[i] * xa;
          }
          if (rb[i] > 0) {
            ok = ok && std::isfinite(xb);
            if (std::isfinite(xb)) eb += rb[i] * xb;
          }
        }
        if (!ok) continue;
        ns += w * std::fabs(ea - eb) * to_mbb;
        nw += w;
      }
    }
    r.node_mean_abs_mbb = nw > 0 ? ns / nw : kNaN;
  } else {
    r.node_mean_abs_mbb = kNaN;
  }
  return r;
}

// ---------------------------------------------------------------------------------------------------------------
// The snapshot schedule

std::vector<double> snapshot_schedule(double first, double budget, int n) {
  if (n < 1 || !(budget > 0) || !(first > 0) || first > budget)
    throw std::invalid_argument("snapshot_schedule: need n >= 1 and 0 < first <= budget");
  std::vector<double> sched;
  for (int i = 0; i < n; ++i)
    sched.push_back(n == 1 ? budget : first * std::pow(budget / first, double(i) / double(n - 1)));
  return sched;
}

std::vector<int> run_schedule(std::span<const double> sched, const std::function<double()>& progress,
                              const std::function<void()>& step, const std::function<void(int)>& snapshot) {
  std::vector<int> points;
  size_t next = 0;
  while (next < sched.size()) {
    while (progress() < sched[next]) step();
    while (next < sched.size() && progress() >= sched[next]) ++next;
    const int point = int(next) - 1;  // the last point reached
    snapshot(point);
    points.push_back(point);
  }
  return points;
}

std::vector<std::array<size_t, 2>> pair_by_point(std::span<const int> a, std::span<const int> b) {
  std::vector<std::array<size_t, 2>> out;
  size_t i = 0, j = 0;
  while (i < a.size() && j < b.size()) {
    if (a[i] < b[j]) {
      ++i;
    } else if (b[j] < a[i]) {
      ++j;
    } else {
      out.push_back({i, j});
      ++i;
      ++j;
    }
  }
  return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Trainers

namespace {

class EsTrainer final : public ConvergeTrainer {
 public:
  EsTrainer(rules::PreflopTree tree, GameSettings settings, TrainerOptions o, int threads)
      : e_(std::move(tree), std::move(settings), nullptr, o, threads) {}
  std::string name() const override { return "es"; }
  void step() override { e_.run_rounds(1); }
  uint64_t iterations() const override { return e_.iteration(); }
  std::vector<double> preflop_profile() const override { return e_.average_profile(); }
  const PostflopPolicy* postflop() override {
    if (!e_.game().has_postflop()) return nullptr;
    snap_ = TablePolicy::of_engine(e_);
    return &snap_;
  }
  double proxy_mbb() const override {
    const auto apr = e_.avg_pos_regret();
    double m = 0;
    for (double x : apr) m += x;
    return apr.empty() ? kNaN : m / double(apr.size()) * 1000.0 / double(e_.tree().spot().bb);
  }

 private:
  Engine e_;
  TablePolicy snap_;
};

class ClassCfrTrainer final : public ConvergeTrainer {
 public:
  ClassCfrTrainer(const pushfold::ClassGame& g, const pushfold::SolveOptions& o, int64_t per_step)
      : opt_(o), s_(g, opt_), per_step_(std::max<int64_t>(per_step, 1)) {}
  std::string name() const override { return "class_cfr"; }
  void step() override { s_.step(per_step_); }
  uint64_t iterations() const override { return uint64_t(s_.iterations()); }
  std::vector<double> preflop_profile() const override { return s_.average(); }
  const PostflopPolicy* postflop() override { return nullptr; }
  double proxy_mbb() const override { return kNaN; }

 private:
  pushfold::SolveOptions opt_;
  pushfold::Solver s_;
  int64_t per_step_;
};

}  // namespace

std::unique_ptr<ConvergeTrainer> make_es_trainer(rules::PreflopTree tree, GameSettings settings, TrainerOptions o,
                                                 int threads) {
  return std::make_unique<EsTrainer>(std::move(tree), std::move(settings), o, threads);
}
std::unique_ptr<ConvergeTrainer> make_class_cfr_trainer(const pushfold::ClassGame& game,
                                                        const pushfold::SolveOptions& options, int64_t per_step) {
  return std::make_unique<ClassCfrTrainer>(game, options, per_step);
}

}  // namespace gs::mccfr::nlhe::converge
