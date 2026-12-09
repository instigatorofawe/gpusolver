// MC19 (docs/design/mc19.md): node values against exact class values. The estimator (nlhe_values.cpp) on heads-up
// games that pushfold_exact evaluates exactly: push/fold and a small preflop tree with equity flop-root leaves,
// every decision node, every class and action, within a few standard errors of the exact Pio-convention values.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
