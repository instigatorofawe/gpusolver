// MC11c step 2 (docs/design/mc11c.md §10.3, work unit U1): the preflop half of the full-width trainer
// (fw_preflop.hpp). pushfold_exact's Solver::step, with the rows of the flop roots that have a postflop replaced by
// the FwRootValues' rows between ClassGame::terminal_cfv and the bottom-up values. Every operation of the update is
// pushfold.cpp's (Solver::step, seat_pass without best responses, normalize_average) in the same order, so without
// roots the trainer is Solver::step bit for bit (tests/mccfr_engine/test_mc11c_fw_preflop.cpp).
#include "mccfr_engine/fw_preflop.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <string>

// Floating-point contraction as in gs_pushfold. gpusolver_mccfr compiles with -ffp-contract=off (it links gs_mccfr,
// cmake/GsMccfr.cmake), gs_pushfold with the compiler's default: Clang fuses a * b + c within a statement
// (-ffp-contract=on), GCC in ISO C++ mode does not. This file repeats pushfold.cpp's arithmetic and must round as
// it does to be Solver::step bit for bit, so it restores Clang's default here (GCC: off on both sides already).
#if defined(__clang__)
#pragma clang fp contract(on)
#endif

namespace gs::mccfr::nlhe {

namespace {

namespace rules = gs::mccfr::rules;

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

struct FwPreflopCfr::Impl {
  const pushfold::ClassGame* g = nullptr;
  FwPreflopOptions opt;
  FwRootValues* roots = nullptr;
  size_t K = 0;
  int64_t it = 0;
  double preflop_s = 0;
  std::vector<double> sigma, regret, avg;  // profile layout (pushfold.hpp)
  std::vector<double> reach, tcfv, val;    // scratch: edge reach, terminal rows, node values of one seat
  // The roots: root i is preflop node root_node[i], terminal root_term[i] of the class game.
  std::vector<int32_t> root_node, root_term;
  std::vector<double> opp_reach, own_reach, rows;  // roots x K

  Impl(const pushfold::ClassGame& game, FwPreflopOptions o, FwRootValues* r) : g(&game), opt(o), roots(r) {
    if (game.seats() != 2)
      throw std::invalid_argument("FwPreflopCfr: heads-up class games only, not " + std::to_string(game.seats()) +
                                  " seats");
    K = size_t(game.classes());
    const rules::PreflopTree& tree = game.tree();
    sigma = pushfold::uniform_profile(tree, game.classes());
    regret.assign(game.profile_size(), 0.0);
    avg.assign(game.profile_size(), 0.0);
    if (!roots) return;
    if (game.classes() != kFwClasses)
      throw std::invalid_argument("FwPreflopCfr: flop-root values need the 169 hand classes, not " +
                                  std::to_string(game.classes()));
    std::vector<int32_t> term_of_node(tree.size(), -1);
    const auto& terms = game.terminals();
    for (size_t t = 0; t < terms.size(); ++t) term_of_node[size_t(terms[t].node)] = int32_t(t);
    root_node = roots->root_nodes();
    for (const int32_t node : root_node) {
      if (node < 0 || size_t(node) >= tree.size())
        throw std::invalid_argument("FwPreflopCfr: root node " + std::to_string(node) + " is not a node of the tree");
      if (tree.node(node).kind != rules::NodeKind::kFlopRoot || term_of_node[size_t(node)] < 0 ||
          !terms[size_t(term_of_node[size_t(node)])].flop)
        throw std::invalid_argument("FwPreflopCfr: root node " + std::to_string(node) +
                                    " is not a flop-root terminal of the class game");
      if (std::find(root_term.begin(), root_term.end(), term_of_node[size_t(node)]) != root_term.end())
        throw std::invalid_argument("FwPreflopCfr: root node " + std::to_string(node) + " listed twice");
      root_term.push_back(term_of_node[size_t(node)]);
    }
    opp_reach.assign(root_node.size() * K, 0.0);
    own_reach.assign(root_node.size() * K, 0.0);
    rows.assign(root_node.size() * K, 0.0);
  }

  // Seat s's terminal rows under sigma: the class game's (ClassGame::terminal_cfv), then the roots' rows in place of
  // their terminals'. Leaves `reach` = the edge reach of sigma (the regret update reads s's own reach from it).
  void terminal_rows(int s, bool train) {
    auto t0 = std::chrono::steady_clock::now();
    g->edge_reach(sigma, reach);
    g->terminal_cfv(s, reach, tcfv, nullptr);  // heads-up: the pool is unused (pushfold.cpp)
    if (!roots) {
      preflop_s += seconds_since(t0);
      return;
    }
    for (size_t i = 0; i < root_node.size(); ++i) {
      const int32_t e = g->last_edge(root_node[i], 1 - s);
      double* o = opp_reach.data() + i * K;
      if (e < 0)
        std::fill(o, o + K, 1.0);
      else
        std::copy_n(reach.data() + size_t(e) * K, K, o);
      const int32_t eo = g->last_edge(root_node[i], s);
      double* own = own_reach.data() + i * K;
      if (eo < 0)
        std::fill(own, own + K, 1.0);
      else
        std::copy_n(reach.data() + size_t(eo) * K, K, own);
    }
    preflop_s += seconds_since(t0);
    roots->set_own_reach(s, own_reach);
    std::fill(rows.begin(), rows.end(), 0.0);
    roots->seat_rows(s, opp_reach, train, rows);
    t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < root_node.size(); ++i)
      std::copy_n(rows.data() + i * K, K, tcfv.data() + size_t(root_term[i]) * K);
    preflop_s += seconds_since(t0);
  }

  // Bottom-up values of seat s under sigma: pushfold.cpp's seat_pass without best responses and action values.
  void seat_values(int s) {
    const rules::PreflopTree& tree = g->tree();
    val.assign(tree.size() * K, 0.0);
    size_t t = g->terminals().size();
    for (int32_t id = int32_t(tree.size()) - 1; id >= 0; --id) {
      const rules::Node& nd = tree.node(id);
      double* v = val.data() + size_t(id) * K;
      if (nd.kind != rules::NodeKind::kDecision) {
        --t;  // terminals in node-id order
        const double* x = tcfv.data() + t * K;
        std::copy(x, x + K, v);
        continue;
      }
      const auto edges = tree.edges(id);
      const size_t k = edges.size();
      if (nd.actor == s) {
        const double* row = sigma.data() + size_t(tree.action_offset(nd.decision)) * K;
        for (size_t c = 0; c < K; ++c) {
          double sum = 0;
          for (size_t a = 0; a < k; ++a) sum += row[c * k + a] * val[size_t(edges[a].child) * K + c];
          v[c] = sum;
        }
      } else {
        for (size_t a = 0; a < k; ++a) {
          const double* cv = val.data() + size_t(edges[a].child) * K;
          for (size_t c = 0; c < K; ++c) v[c] += cv[c];
        }
      }
    }
  }

  // One iteration: pushfold::Solver::step's body, the roots' bracket around the two seat passes.
  void step() {
    const rules::PreflopTree& tree = g->tree();
    const auto& dec = tree.decision_nodes();
    const int64_t itn = ++it;
    const double t = double(itn);
    const bool dcfr = opt.algorithm == pushfold::Algorithm::kDcfr;
    double pos_disc = 1, neg_disc = 1, avg_w = t;
    if (dcfr) {
      const double ta = std::pow(t, opt.alpha), tb = std::pow(t, opt.beta);
      pos_disc = ta / (ta + 1);
      neg_disc = tb / (tb + 1);
      avg_w = std::pow(t, opt.gamma);
    }
    if (roots) roots->begin_iteration();
    for (int s = 0; s < 2; ++s) {
      terminal_rows(s, /*train=*/true);
      const auto t0 = std::chrono::steady_clock::now();
      seat_values(s);
      for (size_t d = 0; d < dec.size(); ++d) {
        const int32_t id = dec[d];
        const rules::Node& nd = tree.node(id);
        if (nd.actor != s) continue;
        const auto edges = tree.edges(id);
        const size_t k = edges.size();
        const size_t base = size_t(tree.action_offset(int32_t(d))) * K;
        const int32_t prev = g->last_edge(id, s);
        for (size_t c = 0; c < K; ++c) {
          const double own = prev < 0 ? 1.0 : reach[size_t(prev) * K + c];
          const double vn = val[size_t(id) * K + c];
          double* r = regret.data() + base + c * k;
          double* sg = sigma.data() + base + c * k;
          double* av = avg.data() + base + c * k;
          double pos = 0;
          for (size_t a = 0; a < k; ++a) {
            av[a] += avg_w * own * sg[a];
            const double inst = val[size_t(edges[a].child) * K + c] - vn;
            if (dcfr) {
              r[a] += inst;
              r[a] *= r[a] > 0 ? pos_disc : neg_disc;
            } else {
              r[a] = std::max(r[a] + inst, 0.0);
            }
            pos += std::max(r[a], 0.0);
          }
          for (size_t a = 0; a < k; ++a) sg[a] = pos > 0 ? std::max(r[a], 0.0) / pos : 1.0 / double(k);
        }
      }
      preflop_s += seconds_since(t0);
    }
    if (roots) roots->end_iteration();
  }
};

FwPreflopCfr::FwPreflopCfr(const pushfold::ClassGame& game, FwPreflopOptions opt, FwRootValues* roots)
    : impl_(std::make_unique<Impl>(game, opt, roots)) {}
FwPreflopCfr::~FwPreflopCfr() = default;

void FwPreflopCfr::iterate(int64_t n) {
  for (int64_t i = 0; i < n; ++i) impl_->step();
}

int64_t FwPreflopCfr::iterations() const { return impl_->it; }

// pushfold.cpp's normalize_average: normalized rows, uniform where the sum is 0.
std::vector<double> FwPreflopCfr::average() const {
  const Impl& m = *impl_;
  const rules::PreflopTree& tree = m.g->tree();
  const size_t K = m.K;
  std::vector<double> out(m.avg.size(), 0.0);
  const auto& dec = tree.decision_nodes();
  for (size_t d = 0; d < dec.size(); ++d) {
    const size_t k = tree.node(dec[d]).num_edges;
    const size_t base = size_t(tree.action_offset(int32_t(d))) * K;
    for (size_t c = 0; c < K; ++c) {
      double s = 0;
      for (size_t a = 0; a < k; ++a) s += m.avg[base + c * k + a];
      for (size_t a = 0; a < k; ++a) out[base + c * k + a] = s > 0 ? m.avg[base + c * k + a] / s : 1.0 / double(k);
    }
  }
  return out;
}

const std::vector<double>& FwPreflopCfr::current() const { return impl_->sigma; }
const std::vector<double>& FwPreflopCfr::regrets() const { return impl_->regret; }
const std::vector<double>& FwPreflopCfr::average_sums() const { return impl_->avg; }

std::array<double, 2> FwPreflopCfr::current_values() {
  Impl& m = *impl_;
  std::array<double, 2> v{};
  for (int s = 0; s < 2; ++s) {
    m.terminal_rows(s, /*train=*/false);
    const auto t0 = std::chrono::steady_clock::now();
    m.seat_values(s);
    double sum = 0;  // the tree's root is node 0 (evaluate_exact's sum)
    for (size_t c = 0; c < m.K; ++c) sum += m.val[c];
    v[size_t(s)] = sum / m.g->total_weight();
    m.preflop_s += seconds_since(t0);
  }
  return v;
}

double FwPreflopCfr::preflop_seconds() const { return impl_->preflop_s; }

}  // namespace gs::mccfr::nlhe
