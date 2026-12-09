// MC19 (docs/design/mc19.md): node values against exact class values. The estimator (nlhe_values.cpp) on heads-up
// games that pushfold_exact evaluates exactly: push/fold and a small preflop tree with equity flop-root leaves,
// every decision node, every class and action, within a few standard errors of the exact Pio-convention values.
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/combos.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
namespace rules = gs::mccfr::rules;
namespace pf = gs::pushfold;
using json = nlohmann::json;
using namespace gs::mccfr::nlhe;

namespace {

const fs::path kTables = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";
constexpr int K = 169;

rules::PreflopTree compile_spot(const std::string& j) {
  rules::CompileResult r = rules::compile_json(j);
  if (!r.ok) throw std::runtime_error("compile: " + (r.diagnostics.empty() ? std::string() : r.diagnostics[0].message));
  return std::move(r.tree);
}

// The 6-max example's rules on two seats (BB, SB) at `stack` chips: flop roots are equity leaves.
std::string hu_leaf_spot(int64_t stack) {
  std::ifstream f(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "6max_100bb.ispot");
  std::stringstream ss;
  ss << f.rdbuf();
  json s = json::parse(ss.str())["spot"];
  s["seats"] = json::array({{{"id", "BB"}, {"stack", stack}}, {{"id", "SB"}, {"stack", stack}}});
  return s.dump();
}

const gs::equity::HuComboTable& combo_table() {
  static const gs::equity::HuComboTable t =
      gs::equity::read_hu_combo(gs::equity::ensure_table(gs::equity::TableKind::kHuCombo));
  return t;
}

// Every node's line from the root (node ids, inclusive).
std::vector<std::vector<int32_t>> lines_of(const rules::PreflopTree& t) {
  std::vector<std::vector<int32_t>> lines(size_t(t.size()));
  lines[0] = {0};
  std::vector<int32_t> stack{0};
  while (!stack.empty()) {
    const int32_t id = stack.back();
    stack.pop_back();
    for (const auto& e : t.edges(id)) {
      lines[size_t(e.child)] = lines[size_t(id)];
      lines[size_t(e.child)].push_back(e.child);
      stack.push_back(e.child);
    }
  }
  return lines;
}

// The deals' seed (MC19_TEST_SEED overrides it, to rerun the comparisons on other deals).
uint64_t seed_base() {
  const char* e = std::getenv("MC19_TEST_SEED");
  return e ? std::strtoull(e, nullptr, 10) : 17;
}

struct Compare {
  int cells = 0;
  double worst_z = 0, worst_bb = 0, worst_se_bb = 0;
};

// The estimator at every decision node of a heads-up tree against evaluate_exact's action values, converted to the
// Pio convention: divided by the opponent's reach mass given the class (the exact evaluator's counterfactual values
// carry it), plus the chips the actor has put in.
Compare compare_exact(const rules::PreflopTree& tree, const pf::ClassGame& cg, const std::vector<double>& prof,
                      const PreflopGame& game, const ValueOptions& vo, gs::ThreadPool* pool, bool verbose) {
  const pf::Evaluation ev = pf::evaluate_exact(cg, prof);
  const auto lines = lines_of(tree);
  const auto& w2 = cg.tables().w2;
  const double bb = double(tree.spot().bb);
  Compare out;
  const auto& dec = tree.decision_nodes();
  for (size_t d = 0; d < dec.size(); ++d) {
    const int32_t id = dec[d];
    const rules::Node& nd = tree.node(id);
    const int actor = nd.actor, opp = 1 - actor;
    const size_t k = nd.num_edges;
    const std::vector<int32_t>& line = lines[size_t(id)];
    // The opponent's reach per class along the line.
    std::vector<double> reach(K, 1.0);
    for (size_t j = 0; j + 1 < line.size(); ++j) {
      const rules::Node& p = tree.node(line[j]);
      if (p.actor != opp) continue;
      const auto edges = tree.edges(line[j]);
      size_t a = 0;
      while (edges[a].child != line[j + 1]) ++a;
      const double* base = prof.data() + size_t(K) * size_t(tree.action_offset(p.decision));
      for (int c = 0; c < K; ++c) reach[size_t(c)] *= base[size_t(c) * p.num_edges + a];
    }
    const NodeValues nv = node_values(game, Policy{prof, nullptr}, line, {}, vo, seed_base() + uint64_t(d), pool);
    CHECK_EQ(nv.classes, K);
    const double paid = game.paid_at(uint32_t(id), actor) / bb;
    const double* row0 = prof.data() + size_t(K) * size_t(tree.action_offset(nd.decision));
    for (int c = 0; c < K; ++c) {
      double mass = 0;
      for (int j = 0; j < K; ++j) mass += w2[size_t(c) * K + size_t(j)] * reach[size_t(j)];
      if (!(mass > 1e-9 * cg.class_weight()[size_t(c)])) continue;
      double exact_ev = 0;
      for (size_t a = 0; a < k; ++a) {
        const double exact =
            ev.action_value_bb[size_t(K) * size_t(tree.action_offset(nd.decision)) + size_t(c) * k + a] *
                cg.class_weight()[size_t(c)] / mass +
            paid;
        exact_ev += row0[size_t(c) * k + a] * exact;
        const double est = nv.action_ev[a * K + size_t(c)] / bb, se = nv.action_se[a * K + size_t(c)] / bb;
        CHECK(std::isfinite(est) && std::isfinite(se));
        const double err = std::fabs(est - exact);
        out.worst_bb = std::max(out.worst_bb, err);
        out.worst_se_bb = std::max(out.worst_se_bb, se);
        out.worst_z = std::max(out.worst_z, err / std::max(se, 1e-9));
        ++out.cells;
        if (verbose && err > 4 * se + 1e-6)
          std::printf("    node %d %s action %zu: est %.5f exact %.5f se %.5f\n", id,
                      gs::hand_class_name(c).c_str(), a, est, exact, se);
      }
      // The actor's own value is its row's mix of the action values.
      const double est = nv.ev[size_t(actor * K + c)] / bb, se = nv.ev_se[size_t(actor * K + c)] / bb;
      out.worst_z = std::max(out.worst_z, std::fabs(est - exact_ev) / std::max(se, 1e-9));
      ++out.cells;
    }
  }
  return out;
}

std::vector<double> mixed_with_uniform(const rules::PreflopTree& tree, std::vector<double> prof, double u) {
  const std::vector<double> uni = pf::uniform_profile(tree);
  for (size_t i = 0; i < prof.size(); ++i) prof[i] = (1 - u) * prof[i] + u * uni[i];
  return prof;
}


// A class's heads-up equity against a random hand (the committed class table): a strength order for synthetic
// profiles.
std::vector<double> class_strength() {
  const pf::ClassTables t = pf::load_equity_tables_from_dir(2, pf::TerminalModel::kTrueGame, kTables);
  std::vector<double> s(K);
  for (int c = 0; c < K; ++c) {
    double num = 0, den = 0;
    for (int j = 0; j < K; ++j) {
      num += t.w2[size_t(c * K + j)] * t.eq2[size_t(c * K + j)];
      den += t.w2[size_t(c * K + j)];
    }
    s[size_t(c)] = num / den;
  }
  return s;
}

// A tight synthetic profile: classes below `fold_below` mostly fold, those above `jam_above` mostly take the last
// (largest) action, the rest mostly the passive one; every action keeps some weight so every line is played. Weak
// classes fold, so a folded seat's cards are biased toward low ranks: the dead-card effect is visible.
std::vector<double> tight_profile(const rules::PreflopTree& tree, double fold_below, double jam_above) {
  const std::vector<double> s = class_strength();
  std::vector<double> p(size_t(K) * size_t(tree.counts().actions), 0.0);
  for (int32_t id : tree.decision_nodes()) {
    const rules::Node& nd = tree.node(id);
    const auto e = tree.edges(id);
    const size_t k = e.size();
    double* base = p.data() + size_t(K) * size_t(tree.action_offset(nd.decision));
    int fold = -1, passive = -1;
    for (size_t a = 0; a < k; ++a) {
      if (e[a].kind == rules::ActKind::kFold) fold = int(a);
      if ((e[a].kind == rules::ActKind::kCall || e[a].kind == rules::ActKind::kCheck) && passive < 0) passive = int(a);
    }
    const double nonfold = double(k) - (fold >= 0 ? 1 : 0);
    for (int c = 0; c < K; ++c) {
      double* r = base + size_t(c) * k;
      if (s[size_t(c)] > jam_above || (fold >= 0 && s[size_t(c)] > fold_below)) {
        r[s[size_t(c)] > jam_above || passive < 0 ? k - 1 : size_t(passive)] += 0.7;
        for (size_t a = 0; a < k; ++a)
          if (int(a) != fold) r[a] += 0.3 / nonfold;
      } else if (fold < 0) {
        for (size_t a = 0; a < k; ++a) r[a] += 1.0 / double(k);
      } else {
        r[size_t(fold)] += 0.95;
        for (size_t a = 0; a < k; ++a) r[a] += 0.05 / double(k);
      }
    }
  }
  return p;
}

// The policy below a preflop node on a dealt hand, every branch enumerated, terminals paid by the game itself
// (the dealt board, every seat's cards removed).
void enumerate_below(const PreflopGame& g, const std::vector<double>& prof, int32_t id, Deal& d, double* u) {
  const rules::PreflopTree& t = g.rules_tree();
  const rules::Node& nd = t.node(id);
  const int n = g.num_players();
  if (nd.kind != rules::NodeKind::kDecision) {
    g.utilities(uint32_t(id), d, u);
    return;
  }
  const auto e = t.edges(id);
  const double* row =
      prof.data() + size_t(K) * size_t(t.action_offset(nd.decision)) + size_t(d.cls[size_t(nd.actor)]) * e.size();
  std::fill(u, u + n, 0.0);
  double tmp[gs::kMaxSeats];
  for (size_t a = 0; a < e.size(); ++a) {
    if (!(row[a] > 0)) continue;
    enumerate_below(g, prof, e[a].child, d, tmp);
    for (int s = 0; s < n; ++s) u[s] += row[a] * tmp[s];
  }
}

// A brute-force reference for any seat count: the game's own deals (uniform, true card removal between every seat,
// folded ones included), each seat's sample weighted by the other seats' reach to the node, the policy below it
// enumerated on the dealt board. Same layout as NodeValues (preflop: classes), with delta-method errors. Nothing
// in it is shared with the estimator but the game's deal and utilities.
struct BruteValues {
  std::vector<double> ev, se, action_ev, action_se;
};
BruteValues brute_force_values(const PreflopGame& g, const std::vector<double>& prof, const std::vector<int32_t>& line,
                               int64_t deals, uint64_t seed, gs::ThreadPool& pool) {
  const rules::PreflopTree& t = g.rules_tree();
  const int n = g.num_players();
  const int32_t node = line.back();
  const rules::Node& nd = t.node(node);
  const int actor = nd.kind == rules::NodeKind::kDecision ? int(nd.actor) : -1;
  const auto kids = t.edges(node);
  const int k = actor >= 0 ? int(kids.size()) : 0;
  std::vector<size_t> taken(line.size(), 0);
  for (size_t j = 0; j + 1 < line.size(); ++j) {
    const auto e = t.edges(line[j]);
    while (e[taken[j]].child != line[j + 1]) ++taken[j];
  }
  // Per (seat, class): S0, S1, Q0, Q1, Q2; then per (actor class, action): A1, AQ1, AQ2.
  const size_t stride = size_t(n * K) * 5 + size_t(K * k) * 3;
  constexpr int64_t kChunk = 1 << 14;
  const size_t chunks = size_t((deals + kChunk - 1) / kChunk);
  std::vector<std::vector<double>> acc(chunks);
  pool.parallel_for(0, chunks, 1, [&](size_t ci, int) {
    std::vector<double>& a = acc[ci];
    a.assign(stride, 0.0);
    Deal d{};
    double u[gs::kMaxSeats], ua[gs::mccfr::kMaxActions][gs::kMaxSeats], reach[gs::kMaxSeats];
    for (int64_t i = int64_t(ci) * kChunk; i < std::min<int64_t>(deals, int64_t(ci + 1) * kChunk); ++i) {
      gs::mccfr::RngStream rng(seed, uint64_t(i), 0, gs::mccfr::RngPurpose::kValuePass);
      g.deal(rng, d);
      std::fill(reach, reach + n, 1.0);
      for (size_t j = 0; j + 1 < line.size(); ++j) {
        const rules::Node& p = t.node(line[j]);
        reach[p.actor] *= prof[size_t(K) * size_t(t.action_offset(p.decision)) +
                               size_t(d.cls[size_t(p.actor)]) * p.num_edges + taken[j]];
      }
      if (actor >= 0) {
        const double* row = prof.data() + size_t(K) * size_t(t.action_offset(nd.decision)) +
                            size_t(d.cls[size_t(actor)]) * size_t(k);
        std::fill(u, u + n, 0.0);
        for (int x = 0; x < k; ++x) {
          enumerate_below(g, prof, kids[size_t(x)].child, d, ua[x]);
          for (int s = 0; s < n; ++s) u[s] += row[x] * ua[x][s];
        }
      } else {
        enumerate_below(g, prof, node, d, u);
      }
      for (int s = 0; s < n; ++s) {
        if (!((nd.live_mask >> s) & 1)) continue;
        double w = 1;
        for (int q = 0; q < n; ++q)
          if (q != s) w *= reach[q];
        if (!(w > 0)) continue;
        const double paid = g.paid_at(uint32_t(node), s), v = u[s] + paid, w2 = w * w;
        double* st = a.data() + size_t(s * K + d.cls[size_t(s)]) * 5;
        st[0] += w;
        st[1] += w * v;
        st[2] += w2;
        st[3] += w2 * v;
        st[4] += w2 * v * v;
        if (s == actor)
          for (int x = 0; x < k; ++x) {
            const double va = ua[x][s] + paid;
            double* as = a.data() + size_t(n * K) * 5 + (size_t(d.cls[size_t(s)]) * size_t(k) + size_t(x)) * 3;
            as[0] += w * va;
            as[1] += w2 * va;
            as[2] += w2 * va * va;
          }
      }
    }
  });
  std::vector<double> tot(stride, 0.0);
  for (const auto& a : acc)
    for (size_t j = 0; j < stride; ++j) tot[j] += a[j];
  const double nan = std::numeric_limits<double>::quiet_NaN();
  BruteValues out;
  out.ev.assign(size_t(n * K), nan);
  out.se.assign(size_t(n * K), nan);
  out.action_ev.assign(size_t(k * K), nan);
  out.action_se.assign(size_t(k * K), nan);
  const auto se_of = [](double s0, double s1, double q0, double q1, double q2) {
    const double m = s1 / s0;
    return std::sqrt(std::max(0.0, q2 - 2 * m * q1 + m * m * q0)) / s0;
  };
  for (int i = 0; i < n * K; ++i) {
    const double* st = tot.data() + size_t(i) * 5;
    if (!(st[0] > 0)) continue;
    out.ev[size_t(i)] = st[1] / st[0];
    out.se[size_t(i)] = se_of(st[0], st[1], st[2], st[3], st[4]);
    if (i / K != actor) continue;
    const int c = i % K;
    for (int x = 0; x < k; ++x) {
      const double* as = tot.data() + size_t(n * K) * 5 + (size_t(c) * size_t(k) + size_t(x)) * 3;
      out.action_ev[size_t(x * K + c)] = as[0] / st[0];
      out.action_se[size_t(x * K + c)] = se_of(st[0], as[0], st[2], as[1], as[2]);
    }
  }
  return out;
}

// z-scores of the estimator against the brute force over every cell both have (finite values and errors).
struct ZStats {
  int cells = 0, over4 = 0;
  double worst_z = 0, worst_bb = 0, sum_z = 0;
  void add(double est, double est_se, double ref, double ref_se, double bb) {
    if (!std::isfinite(est) || !std::isfinite(ref) || !std::isfinite(est_se) || !std::isfinite(ref_se)) return;
    const double se = std::hypot(est_se, ref_se);
    if (!(se > 0)) return;
    const double z = (est - ref) / se;
    ++cells;
    over4 += std::fabs(z) > 4;
    sum_z += z;
    worst_z = std::max(worst_z, std::fabs(z));
    worst_bb = std::max(worst_bb, std::fabs(est - ref) / bb);
  }
  double mean_z() const { return cells ? sum_z / cells : 0.0; }
};
}  // namespace

// Heads-up push/fold 10 bb: pushfold_exact's equilibrium, both decisions, every class and action. With the combo
// table the only noise is the opponent's hand (the showdown is exact); without it the dealt board adds its own.
TEST(mc19_values_hu_pushfold_exact) {
  const std::array<double, 2> st{10, 10};
  const rules::PreflopTree tree = pf::compile_or_throw(pf::pushfold_spot(2, st, 0.0));
  const pf::ClassTables tables = pf::load_equity_tables_from_dir(2, pf::TerminalModel::kTrueGame, kTables);
  const pf::ClassGame cg(tree, tables, pf::TerminalModel::kTrueGame);
  pf::SolveOptions so;
  so.max_iterations = 2000;
  const std::vector<double> prof = pf::solve(cg, so).profile;
  const PreflopGame game(tree, {});
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  ValueOptions vo;
  vo.max_deals = 1 << 20;
  vo.combo = &combo_table();
  const Compare a = compare_exact(tree, cg, prof, game, vo, &pool, true);
  std::printf("  HU push/fold, combo equity: %d cells, worst |z| %.2f, worst %.4f bb, worst se %.4f bb\n", a.cells,
              a.worst_z, a.worst_bb, a.worst_se_bb);
  CHECK(a.cells > 600);
  CHECK(a.worst_z < 5);
  CHECK(a.worst_bb < 0.15);
  vo.combo = nullptr;  // the dealt board: unbiased, noisier
  vo.roulette = 0;     // and every branch walked (push/fold has no deep subtree: the same either way)
  const Compare b = compare_exact(tree, cg, prof, game, vo, &pool, true);
  std::printf("  HU push/fold, dealt boards: %d cells, worst |z| %.2f, worst %.4f bb, worst se %.4f bb\n", b.cells,
              b.worst_z, b.worst_bb, b.worst_se_bb);
  CHECK(b.worst_z < 5.5);
  CHECK(b.worst_bb < 0.75);
}

// A small exact heads-up preflop game with equity leaves (the 6-max rules on two seats at 20 bb: limps, raises,
// 3-bets, all-ins, flop roots paid at equity): an equilibrium-ish profile mixed with the uniform one so every line
// is played, every decision node within a few standard errors of the exact values.
TEST(mc19_values_hu_equity_leaves_exact) {
  const rules::PreflopTree tree = compile_spot(hu_leaf_spot(2000));
  CHECK(tree.counts().flop_roots > 0);
  const pf::ClassTables tables = pf::load_equity_tables_from_dir(2, pf::TerminalModel::kTrueGame, kTables);
  const pf::ClassGame cg(tree, tables, pf::TerminalModel::kTrueGame);
  pf::SolveOptions so;
  so.max_iterations = 300;
  const std::vector<double> prof = mixed_with_uniform(tree, pf::solve(cg, so).profile, 0.3);
  const PreflopGame game(tree, {});
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  ValueOptions vo;
  vo.max_deals = 1 << 19;
  vo.combo = &combo_table();
  const Compare a = compare_exact(tree, cg, prof, game, vo, &pool, true);
  std::printf("  HU 20 bb with equity leaves (%zu decisions): %d cells, worst |z| %.2f, worst %.4f bb, worst se %.4f bb\n",
              tree.decision_nodes().size(), a.cells, a.worst_z, a.worst_bb, a.worst_se_bb);
  CHECK(a.cells > 2000);
  CHECK(a.worst_z < 5.5);
  CHECK(a.worst_bb < 1.0);
  // Without Russian roulette (the default plays branches under 1% by it): the same agreement.
  vo.roulette = 0;
  const Compare b = compare_exact(tree, cg, prof, game, vo, &pool, true);
  std::printf("  ... every branch walked: worst |z| %.2f, worst %.4f bb, worst se %.4f bb\n", b.worst_z, b.worst_bb,
              b.worst_se_bb);
  CHECK(b.worst_z < 5.5);
  CHECK(b.worst_bb < 1.0);
}

// The adaptive rounds: a standard-error target stops early once every target meets it (fewer deals than the cap),
// the same bits for 1 and 4 threads without a time cap, and the reached-only mode leaves unreached classes unknown.
TEST(mc19_values_adaptive_and_deterministic) {
  const rules::PreflopTree tree = compile_spot(hu_leaf_spot(2000));
  const pf::ClassTables tables = pf::load_equity_tables_from_dir(2, pf::TerminalModel::kTrueGame, kTables);
  const pf::ClassGame cg(tree, tables, pf::TerminalModel::kTrueGame);
  pf::SolveOptions so;
  so.max_iterations = 300;
  std::vector<double> prof = pf::solve(cg, so).profile;
  // 72o never leaves the root by the raise: its value there is unknown (reached-only).
  const size_t k0 = tree.node(0).num_edges;
  int c72 = 0;
  while (gs::hand_class_name(c72) != "72o") ++c72;
  for (size_t a = 0; a < k0; ++a) prof[size_t(c72) * k0 + a] = a == 0 ? 1.0 : 0.0;
  const PreflopGame game(tree, {});
  const auto lines = lines_of(tree);
  // A raise and the big blind's answer: the second decision on the raise line.
  int32_t node = -1;
  for (const auto& e : tree.edges(0))
    if (e.kind == rules::ActKind::kRaise) node = e.child;
  CHECK(node > 0);
  ValueOptions vo;
  vo.max_deals = 1 << 22;
  vo.se_target = 10.0;  // chips (0.1 bb)
  vo.combo = &combo_table();
  vo.reached_only = true;
  gs::ThreadPool p1(gs::ThreadPoolOptions{1, 0, gs::ThreadQos::kUserInitiated});
  gs::ThreadPool p4(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  const NodeValues a = node_values(game, Policy{prof, nullptr}, lines[size_t(node)], {}, vo, 5, &p4);
  const NodeValues b = node_values(game, Policy{prof, nullptr}, lines[size_t(node)], {}, vo, 5, &p1);
  std::printf("  adaptive: %lld deals in %d rounds (cap %lld)\n", (long long)a.deals, a.rounds, (long long)vo.max_deals);
  CHECK(a.deals < vo.max_deals);
  CHECK(!a.timed_out);
  CHECK_EQ(a.deals, b.deals);
  CHECK(a.ev.size() == b.ev.size() && a.action_ev.size() == b.action_ev.size());
  bool same = true;
  for (size_t i = 0; i < a.ev.size(); ++i)
    same = same && (a.ev[i] == b.ev[i] || (std::isnan(a.ev[i]) && std::isnan(b.ev[i])));
  for (size_t i = 0; i < a.action_ev.size(); ++i)
    same = same && (a.action_ev[i] == b.action_ev[i] || (std::isnan(a.action_ev[i]) && std::isnan(b.action_ev[i])));
  CHECK(same);
  // Every reached target meets the target; the raiser's classes that never raise are unknown.
  const int raiser = tree.node(0).actor, actor = tree.node(node).actor;
  const double* row = prof.data();  // the root is decision 0
  size_t raise_edge = 0;
  while (tree.edges(0)[raise_edge].child != node) ++raise_edge;
  int known = 0, unknown = 0;
  for (int c = 0; c < K; ++c) {
    const bool reached = row[size_t(c) * k0 + raise_edge] > 0;
    const double x = a.ev[size_t(raiser * K + c)];
    if (reached) {
      CHECK(std::isfinite(x));
      CHECK(a.ev_se[size_t(raiser * K + c)] <= vo.se_target * 1.0001);
      ++known;
    } else {
      CHECK(std::isnan(x));
      ++unknown;
    }
    CHECK(std::isfinite(a.ev[size_t(actor * K + c)]));
    for (size_t act = 0; act < tree.node(node).num_edges; ++act)
      CHECK(a.action_se[act * K + size_t(c)] <= vo.se_target * 1.0001);
  }
  CHECK(known > 0);
  CHECK(unknown >= 1);
  std::printf("  raiser classes: %d known, %d never raise (unknown)\n", known, unknown);
}

// A time cap stops the rounds: the result is flagged and every value it has is still finite with its error.
TEST(mc19_values_time_cap) {
  const rules::PreflopTree tree = compile_spot(hu_leaf_spot(2000));
  const std::vector<double> prof = pf::uniform_profile(tree);
  const PreflopGame game(tree, {});
  ValueOptions vo;
  vo.max_deals = int64_t(1) << 40;
  vo.se_target = 1e-6;
  vo.max_seconds = 0.2;
  vo.combo = &combo_table();
  const int32_t root[1] = {0};
  const auto t0 = std::chrono::steady_clock::now();
  const NodeValues v = node_values(game, Policy{prof, nullptr}, root, {}, vo, 3, nullptr);
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("  time cap 0.2 s: %.3f s, %lld deals, %d rounds\n", s, (long long)v.deals, v.rounds);
  CHECK(v.timed_out);
  CHECK(s < 1.0);
  for (int c = 0; c < 2 * K; ++c) {
    CHECK(std::isfinite(v.ev[size_t(c)]));
    CHECK(std::isfinite(v.ev_se[size_t(c)]));
  }
}

// Three-way push/fold 10 bb (review fix): the multiway paths against the brute force, at every decision node: the
// seat-ordered sequential importance sampling with inclusion-exclusion over the used cards, multiway showdowns,
// and the heads-up showdowns with a folded seat whose cards are dead. A tight profile makes the folded seats'
// hands weak (the dead-card effect the heads-up combo table ignores). The combo table is passed as the backend
// passed it: node_values must not use it with three seats. Every cell within 5 combined errors, few beyond 4, and
// no systematic shift. Measured (box, 2^21 / 2^23 deals per node, about 5 s): mean z within +-0.06 over 6 seeds
// (folded-seat nodes too); with the table used here, mean z +0.33 and +0.52 on the folded-seat nodes.
TEST(mc19_values_3way_pushfold_vs_brute_force) {
  const std::array<double, 3> st{10, 10, 10};
  const rules::PreflopTree tree = pf::compile_or_throw(pf::pushfold_spot(3, st, 0.0));
  const std::vector<double> prof = tight_profile(tree, 0.5, 0.62);
  const PreflopGame game(tree, {});
  const double bb = double(tree.spot().bb);
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  const auto lines = lines_of(tree);
  ValueOptions vo;
  vo.max_deals = int64_t(1) << 21;
  vo.combo = &combo_table();
  vo.reached_only = true;
  ZStats all, folded;  // every node; the nodes with a folded seat
  int nodes = 0;
  for (const int32_t id : tree.decision_nodes()) {
    const std::vector<int32_t>& line = lines[size_t(id)];
    const NodeValues v = node_values(game, Policy{prof, nullptr}, line, {}, vo, seed_base() + uint64_t(id), &pool);
    const BruteValues b = brute_force_values(game, prof, line, int64_t(1) << 23, 7919 + seed_base() + uint64_t(id), pool);
    const bool any_folded = std::popcount(uint32_t(tree.node(id).live_mask)) < 3;
    ZStats z;
    for (size_t i = 0; i < b.ev.size(); ++i) z.add(v.ev[i], v.ev_se[i], b.ev[i], b.se[i], bb);
    for (size_t i = 0; i < b.action_ev.size(); ++i) z.add(v.action_ev[i], v.action_se[i], b.action_ev[i], b.action_se[i], bb);
    std::printf("  3-way %-6s (%d live): %d cells, worst |z| %.2f, |z|>4 %d, mean z %+.3f, worst %.3f bb\n",
                tree.path(id).c_str(), std::popcount(uint32_t(tree.node(id).live_mask)), z.cells, z.worst_z, z.over4,
                z.mean_z(), z.worst_bb);
    for (ZStats* t : {&all, any_folded ? &folded : nullptr}) {
      if (!t) continue;
      t->cells += z.cells;
      t->over4 += z.over4;
      t->sum_z += z.sum_z;
      t->worst_z = std::max(t->worst_z, z.worst_z);
      t->worst_bb = std::max(t->worst_bb, z.worst_bb);
    }
    ++nodes;
  }
  std::printf("  3-way push/fold: %d nodes, %d cells, worst |z| %.2f, |z|>4 %d, mean z %+.3f (folded-seat nodes %+.3f "
              "over %d cells)\n",
              nodes, all.cells, all.worst_z, all.over4, all.mean_z(), folded.mean_z(), folded.cells);
  CHECK_EQ(nodes, 6);
  CHECK(all.cells > 1500);
  CHECK(folded.cells > 500);
  CHECK(all.worst_z < 5);
  CHECK(all.over4 <= 3);
  CHECK(std::fabs(all.mean_z()) < 0.15);
  CHECK(std::fabs(folded.mean_z()) < 0.2);
}

// No standard error from a handful of samples (review fix): with 64 deals at a deep 6-max node, a value is served
// but its error is +inf (unknown, "±?") unless it rests on enough samples; never 0. max_deals is a hard cap.
TEST(mc19_values_few_samples_no_error) {
  std::ifstream f(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "6max_100bb.ispot");
  std::stringstream ss;
  ss << f.rdbuf();
  const rules::PreflopTree tree = compile_spot(json::parse(ss.str())["spot"].dump());
  const std::vector<double> prof = tight_profile(tree, 0.5, 0.62);
  const PreflopGame game(tree, {});
  const auto w = tree.walk("F/F/F/R250/F");
  CHECK(w.error == rules::PathWalk::kOk);
  if (w.error != rules::PathWalk::kOk) return;
  for (const int64_t deals : {int64_t(1), int64_t(64), int64_t(2048)}) {
    ValueOptions vo;
    vo.max_deals = deals;
    vo.combo = &combo_table();
    vo.reached_only = true;
    const NodeValues v = node_values(game, Policy{prof, nullptr}, w.line, {}, vo, 7, nullptr);
    int estimated = 0, unknown = 0, zero = 0;
    for (size_t i = 0; i < v.ev.size(); ++i) {
      if (!std::isfinite(v.ev[i]) || v.weight[i] == 1) continue;  // not estimated, or folded (exact 0)
      ++estimated;
      unknown += !std::isfinite(v.ev_se[i]);
      zero += v.ev_se[i] == 0;
    }
    int azero = 0, aunknown = 0, afinite = 0;
    for (size_t i = 0; i < v.action_ev.size(); ++i)
      if (std::isfinite(v.action_ev[i])) {
        ++afinite;
        azero += v.action_se[i] == 0;
        aunknown += !std::isfinite(v.action_se[i]);
      }
    std::printf("  max_deals %lld: %lld deals, %d estimated values (%d without an error, %d with 0), actions %d (%d "
                "without, %d with 0)\n",
                (long long)deals, (long long)v.deals, estimated, unknown, zero, afinite, aunknown, azero);
    CHECK(v.deals <= deals);
    CHECK_EQ(zero, 0);
    CHECK_EQ(azero, 0);
    if (deals <= 64) {
      CHECK(estimated > 0);
      CHECK(unknown == estimated);  // no target reaches 8 samples in 64 deals over 5 seats and 169 classes
    }
  }
}
