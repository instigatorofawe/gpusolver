// MC11c step 2, work unit U2 (docs/design/mc11c.md §10.2, §10.4, §10.5, §10.11): the flop-root coupling of the
// full-width trainer on the CPU path.
//   * flop_set_class_tables: w2 / total is the flop-set evaluator's class_pair_prob(); eq2 equals a brute force over
//     the hands and runouts of sampled class pairs; symmetric; independent of the pool. Opt-in (MC11C_FW_FULL_TABLES=1):
//     pooled over the 1,755 canonical flops with their class sizes it is the committed heads-up class table.
//   * TiedRootValues coupled to a local driver of §10.3's preflop arithmetic (pushfold_exact's DCFR; FwPreflopCfr is
//     work unit U1's): the driver's current values (class game + engine root rows) equal the flop-set evaluator's
//     value of the same current profile (preflop sigma, postflop current_postflop() as a TablePolicy) at iteration
//     0 and after a few iterations; the evaluator's IR NashConv of the average falls; flop sampling: a draw with every
//     flop is full width with weights c / m for that iteration, the same draw at every root, reproducible per seed;
//     refusals.
//   * Opt-in (MC11C_FW_ABS_DIR = the directory of the default abstraction): game (c) on the hu_100bb blueprint,
//     lean menu (or MC11C_FW_FULL_MENU=1), K = MC11C_FW_FLOPS canonical flops (default 1), MC11C_FW_ITERS iterations
//     (default 32): IR NashConv of the average over iterations, seconds per iteration, memory.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "../../bench/canonical_flops.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/solver_tied.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/tree_layout.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/fw_coupling.hpp"
#include "mccfr_engine/fw_trainer.hpp"
#include "mccfr_engine/hu_flops_eval.hpp"
#include "mccfr_engine/nlhe_game.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
namespace rules = gs::mccfr::rules;
namespace nlhe = gs::mccfr::nlhe;
namespace pf = gs::pushfold;
using nlohmann::json;

namespace {

constexpr int K = 169;

double now_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::array<gs::Card, 3> fw_cards3(const char* s) {
  const auto v = gs::parse_cards(s);
  return {(*v)[0], (*v)[1], (*v)[2]};
}

json fw_example_spot() {
  std::ifstream f(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "hu_100bb_blueprint.ispot");
  return json::parse(f)["spot"];
}

// Postflop menus: the example's (kFull); mc11c_converge's --lean (kLean: one bet size a street, flop 50%, turn and
// river 75%, raise 3x, raise cap 1); kLeanNoRaises: the same bets, raise cap 0 (bet, call, fold: about a third of the
// lean river nodes, for the tests whose claims do not depend on the tree's shape).
enum class Menu { kFull, kLean, kLeanNoRaises };

void fw_lean(json& spot, int raise_cap) {
  for (json& entry : spot["tree"]["postflop"]) {
    json& e = entry["tree"];
    for (const char* st : {"flop", "turn", "river"})
      for (json& r : e["sizes"][st]) {
        r["bet"] = std::string(st) == "flop" ? "50" : "75";
        r["raise"] = "3x";
      }
    e["raise_cap"] = {raise_cap, raise_cap, raise_cap};
  }
}

// Game (c): the HU blueprint example at `stack_bb` (0: as written), postflop menu `menu`, over `buckets`, on `flops`;
// its flop-set class tables and class game, and the PreflopGame the evaluator walks.
struct FwGame {
  std::unique_ptr<rules::PreflopTree> tree;
  nlhe::GameSettings settings;
  std::unique_ptr<nlhe::PreflopGame> game;
  pf::ClassTables tables;
  std::unique_ptr<pf::ClassGame> cg;
  // chip_unit > 0: the spot's chip unit (the example's is 1; its blinds and stacks are multiples of 10 and 50).
  FwGame(double stack_bb, Menu menu, std::shared_ptr<const nlhe::Bucketing> buckets,
         std::vector<nlhe::GameSettings::Flop> flops, gs::ThreadPool* pool, int64_t chip_unit = 0, int64_t bb_ante = 0) {
    json spot = fw_example_spot();
    if (chip_unit > 0) spot["game"]["chip_unit"] = chip_unit;
    if (bb_ante > 0) spot["game"]["ante"] = {{"mode", "bb"}, {"amount", bb_ante}};
    if (stack_bb > 0) {
      const int64_t bb = spot["game"].value("bb", int64_t(100));
      for (json& seat : spot["seats"]) seat["stack"] = int64_t(std::llround(stack_bb * double(bb)));
    }
    if (menu != Menu::kFull) fw_lean(spot, menu == Menu::kLean ? 1 : 0);
    const gs::spot::CheckResult cr = gs::spot::check_preflop(spot.dump());
    if (const auto* e = cr.first_error()) throw std::runtime_error(e->message);
    rules::CompileResult c = rules::compile_json(cr.normalized_json);
    if (!c.ok) throw std::runtime_error("compile");
    tree = std::make_unique<rules::PreflopTree>(std::move(c.tree));
    settings.blueprint = std::make_shared<const nlhe::Blueprint>(*tree, cr.normalized_json);
    settings.buckets = std::move(buckets);
    settings.flops = std::move(flops);
    game = std::make_unique<nlhe::PreflopGame>(*tree, settings);
    tables = nlhe::flop_set_class_tables(settings.flops, pool);
    cg = std::make_unique<pf::ClassGame>(*tree, tables, pf::TerminalModel::kTrueGame);
  }
};

std::shared_ptr<const nlhe::Bucketing> synth(uint32_t b) {
  return std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({b, b, b}));
}

// §10.3's preflop half, a local stand-in for FwPreflopCfr (U1) until it lands: pushfold_exact's Solver::step
// arithmetic, with the rows of the roots' terminals from an FwRootValues.
struct Driver {
  const pf::ClassGame& g;
  nlhe::FwRootValues* roots;
  double alpha = 1.5, beta = 0, gamma = 2;
  int64_t it = 0;
  std::vector<double> sigma, regret, avg, reach, tcfv, val, opp, rows;
  std::vector<int32_t> term;  // per root: the class game's terminal index
  double root_s = 0, pre_s = 0;

  Driver(const pf::ClassGame& game, nlhe::FwRootValues* r) : g(game), roots(r) {
    sigma = pf::uniform_profile(g.tree(), K);
    regret.assign(g.profile_size(), 0.0);
    avg.assign(g.profile_size(), 0.0);
    if (roots)
      for (const int32_t n : roots->root_nodes()) {
        int32_t t = -1;
        for (size_t i = 0; i < g.terminals().size(); ++i)
          if (g.terminals()[i].node == n) t = int32_t(i);
        if (t < 0) throw std::logic_error("driver: a root is not a terminal");
        term.push_back(t);
      }
  }

  void terminal_rows(int s, bool train) {
    double t0 = now_s();
    g.edge_reach(sigma, reach);
    g.terminal_cfv(s, reach, tcfv, nullptr);
    pre_s += now_s() - t0;
    if (!roots) return;
    t0 = now_s();
    const auto& nodes = roots->root_nodes();
    opp.assign(nodes.size() * K, 0.0);
    rows.assign(nodes.size() * K, 0.0);
    for (size_t i = 0; i < nodes.size(); ++i) {
      const int32_t e = g.last_edge(nodes[i], 1 - s);
      for (int c = 0; c < K; ++c) opp[i * K + size_t(c)] = e < 0 ? 1.0 : reach[size_t(e) * K + size_t(c)];
    }
    roots->seat_rows(s, opp, train, rows);
    for (size_t i = 0; i < nodes.size(); ++i)
      std::copy(rows.begin() + std::ptrdiff_t(i * K), rows.begin() + std::ptrdiff_t((i + 1) * K),
                tcfv.begin() + std::ptrdiff_t(size_t(term[i]) * K));
    root_s += now_s() - t0;
  }

  void values(int s) {
    const rules::PreflopTree& t = g.tree();
    val.assign(t.size() * K, 0.0);
    size_t ti = g.terminals().size();
    for (int32_t id = int32_t(t.size()) - 1; id >= 0; --id) {
      const rules::Node& nd = t.node(id);
      double* v = val.data() + size_t(id) * K;
      if (nd.kind != rules::NodeKind::kDecision) {
        --ti;
        std::copy(tcfv.begin() + std::ptrdiff_t(ti * K), tcfv.begin() + std::ptrdiff_t((ti + 1) * K), v);
        continue;
      }
      const auto edges = t.edges(id);
      const size_t k = edges.size();
      if (nd.actor == s) {
        const double* row = sigma.data() + size_t(t.action_offset(nd.decision)) * K;
        for (size_t c = 0; c < size_t(K); ++c) {
          double sum = 0;
          for (size_t a = 0; a < k; ++a) sum += row[c * k + a] * val[size_t(edges[a].child) * K + c];
          v[c] = sum;
        }
      } else {
        for (size_t a = 0; a < k; ++a)
          for (size_t c = 0; c < size_t(K); ++c) v[c] += val[size_t(edges[a].child) * K + c];
      }
    }
  }

  void step() {
    const rules::PreflopTree& t = g.tree();
    const auto& dec = t.decision_nodes();
    const double tt = double(++it);
    const double ta = std::pow(tt, alpha), tb = std::pow(tt, beta);
    const double pos_disc = ta / (ta + 1), neg_disc = tb / (tb + 1), avg_w = std::pow(tt, gamma);
    if (roots) roots->begin_iteration();
    for (int s = 0; s < 2; ++s) {
      terminal_rows(s, true);
      const double t0 = now_s();
      values(s);
      for (size_t d = 0; d < dec.size(); ++d) {
        const int32_t id = dec[d];
        const rules::Node& nd = t.node(id);
        if (nd.actor != s) continue;
        const auto edges = t.edges(id);
        const size_t k = edges.size();
        const size_t base = size_t(t.action_offset(int32_t(d))) * K;
        const int32_t prev = g.last_edge(id, s);
        for (size_t c = 0; c < size_t(K); ++c) {
          const double own = prev < 0 ? 1.0 : reach[size_t(prev) * K + c];
          const double vn = val[size_t(id) * K + c];
          double* r = regret.data() + base + c * k;
          double* sg = sigma.data() + base + c * k;
          double* av = avg.data() + base + c * k;
          double pos = 0;
          for (size_t a = 0; a < k; ++a) {
            av[a] += avg_w * own * sg[a];
            r[a] += val[size_t(edges[a].child) * K + c] - vn;
            r[a] *= r[a] > 0 ? pos_disc : neg_disc;
            pos += std::max(r[a], 0.0);
          }
          for (size_t a = 0; a < k; ++a) sg[a] = pos > 0 ? std::max(r[a], 0.0) / pos : 1.0 / double(k);
        }
      }
      pre_s += now_s() - t0;
    }
    if (roots) roots->end_iteration();
  }

  std::array<double, 2> current_values() {
    std::array<double, 2> v{};
    for (int s = 0; s < 2; ++s) {
      terminal_rows(s, false);
      values(s);
      double sum = 0;
      for (int c = 0; c < K; ++c) sum += val[size_t(c)];
      v[size_t(s)] = sum / g.total_weight();
    }
    return v;
  }

  std::vector<double> average() const {
    const rules::PreflopTree& t = g.tree();
    std::vector<double> out(avg.size());
    const auto& dec = t.decision_nodes();
    for (size_t d = 0; d < dec.size(); ++d) {
      const size_t k = t.node(dec[d]).num_edges;
      const size_t base = size_t(t.action_offset(int32_t(d))) * K;
      for (size_t c = 0; c < size_t(K); ++c) {
        double s = 0;
        for (size_t a = 0; a < k; ++a) s += avg[base + c * k + a];
        for (size_t a = 0; a < k; ++a) out[base + c * k + a] = s > 0 ? avg[base + c * k + a] / s : 1.0 / double(k);
      }
    }
    return out;
  }
};

nlhe::FlopsEval eval_profile(const nlhe::HuFlopsEvaluator& ev, const nlhe::PreflopGame& game,
                             const std::vector<double>& pre, std::vector<float> post, bool ir) {
  const nlhe::TablePolicy tp(game, std::move(post));
  nlhe::FlopsEvalOptions o;
  o.pr_best_response = false;
  o.ir_sweeps = ir ? 1 : 0;
  return ev.evaluate(nlhe::Policy{pre, &tp}, o);
}

bool fw_throws(const std::function<void()>& f) {
  try {
    f();
  } catch (const std::invalid_argument&) {
    return true;
  } catch (const std::logic_error&) {
    return true;
  }
  return false;
}

}  // namespace

// Gate 1: the flop-set class tables.
TEST(mc11c_fw_coupling_class_tables) {
  gs::ThreadPool p1(gs::ThreadPoolOptions{1, 0, gs::ThreadQos::kUserInitiated});
  gs::ThreadPool p4(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  const std::vector<nlhe::GameSettings::Flop> flops = {{fw_cards3("Kd7h2c"), 1.0}, {fw_cards3("9s8s8d"), 2.5}};
  double t0 = now_s();
  const pf::ClassTables a = nlhe::flop_set_class_tables(flops, &p4);
  const double s4 = now_s() - t0;
  t0 = now_s();
  const pf::ClassTables b = nlhe::flop_set_class_tables(flops, nullptr);
  const double s1 = now_s() - t0;
  std::printf("  2 flops: %.2f s on 4 threads, %.2f s on one\n", s4, s1);
  CHECK(a.w2 == b.w2);
  CHECK(a.eq2 == b.eq2);
  CHECK_EQ(a.classes, K);
  // w2 / total = the evaluator's class_pair_prob (push/fold 10 bb on the same flop set: the deal is the game's).
  {
    const rules::RulesSpot spot = pf::pushfold_spot(2, std::array<double, 2>{10, 10}, 0.0);
    const rules::PreflopTree tree = pf::compile_or_throw(spot);
    nlhe::GameSettings gs_;
    gs_.flops = flops;
    const nlhe::PreflopGame g(tree, gs_);
    const nlhe::HuFlopsEvaluator ev(g, &p4);
    const auto& cpp = ev.class_pair_prob();
    double worst = 0, sum = 0;
    for (size_t x = 0; x < cpp.size(); ++x) {
      sum += a.w2[x];
      worst = std::max(worst, std::fabs(a.w2[x] / (1326.0 * 1225.0) - cpp[x]) / std::max(cpp[x], 1e-300));
      if (cpp[x] == 0) CHECK_EQ(a.w2[x], 0.0);
    }
    std::printf("  w2 / total vs class_pair_prob: worst relative difference %.3g; total %.6f\n", worst, sum);
    CHECK(worst < 1e-12);
    CHECK_NEAR(sum, 1326.0 * 1225.0, 1e-6);
  }
  // eq2: symmetric (eq[i][j] + eq[j][i] = 1 where dealt, 0.5 on the diagonal) and equal to a brute force over the
  // hands and the turn-river pairs of some class pairs, flop-weighted.
  double asym = 0;
  for (int i = 0; i < K; ++i) {
    CHECK_EQ(a.eq2[size_t(i) * K + size_t(i)], 0.5);
    for (int j = 0; j < K; ++j)
      if (a.w2[size_t(i) * K + size_t(j)] > 0)
        asym = std::max(asym, std::fabs(a.eq2[size_t(i) * K + size_t(j)] + a.eq2[size_t(j) * K + size_t(i)] - 1.0));
  }
  CHECK(asym < 1e-12);
  const char* pairs[][2] = {{"AsAh", "KsKh"}, {"AsKs", "QsQh"}, {"7s2h", "3s2d"}, {"Ks7s", "AhKh"},
                            {"9h8h", "8h8c"}, {"AsKs", "AhKh"}, {"Js9s", "Tc9c"}, {"2s2h", "AhKd"}};
  double worst = 0;
  for (const auto& pr : pairs) {
    const int ca = gs::hand_class_of(gs::Hole{(*gs::parse_cards(pr[0]))[0], (*gs::parse_cards(pr[0]))[1]});
    const int cb = gs::hand_class_of(gs::Hole{(*gs::parse_cards(pr[1]))[0], (*gs::parse_cards(pr[1]))[1]});
    double num = 0, den = 0;
    for (const auto& f : flops) {
      const gs::CardMask fm = gs::card_bit(f.cards[0]) | gs::card_bit(f.cards[1]) | gs::card_bit(f.cards[2]);
      double fw = 0, fe = 0;
      for (int x = 0; x < gs::kNumCombos; ++x) {
        if (gs::kComboClass[size_t(x)] != ca || (gs::combo_mask(x) & fm)) continue;
        for (int y = 0; y < gs::kNumCombos; ++y) {
          if (gs::kComboClass[size_t(y)] != cb || (gs::combo_mask(y) & (fm | gs::combo_mask(x)))) continue;
          const gs::CardMask used = fm | gs::combo_mask(x) | gs::combo_mask(y);
          double wins = 0;
          int n = 0;
          for (int t = 0; t < 52; ++t)
            for (int r = t + 1; r < 52; ++r) {
              if (((used >> t) & 1) || ((used >> r) & 1)) continue;
              const gs::CardMask bm = fm | gs::card_bit(gs::Card(t)) | gs::card_bit(gs::Card(r));
              const auto hx = gs::evaluate_hand(bm | gs::combo_mask(x)), hy = gs::evaluate_hand(bm | gs::combo_mask(y));
              wins += hx > hy ? 1.0 : hx == hy ? 0.5 : 0.0;
              ++n;
            }
          fw += 1;
          fe += wins / n;
        }
      }
      num += f.weight * fe / (1176.0 * 1081.0);
      den += f.weight * fw / (1176.0 * 1081.0);
    }
    const double brute = den > 0 ? num / den : 0.5;
    const double got = a.eq2[size_t(ca) * K + size_t(cb)];
    std::printf("  %s vs %s (classes %d, %d): eq %.12f, brute force %.12f\n", pr[0], pr[1], ca, cb, got, brute);
    worst = std::max(worst, std::fabs(got - brute));
  }
  CHECK(worst < 1e-12);
  CHECK(fw_throws([] { nlhe::flop_set_class_tables({}, nullptr); }));
  CHECK(fw_throws([] {
    const std::vector<nlhe::GameSettings::Flop> bad = {{{gs::Card(1), gs::Card(1), gs::Card(5)}, 1.0}};
    nlhe::flop_set_class_tables(bad, nullptr);
  }));
}

// Gate 1, the full sum (opt-in, minutes): over the 1,755 canonical flops weighted by their class sizes, the tables are
// the full deck's (the committed heads-up class table).
TEST(mc11c_fw_coupling_class_tables_full_deck) {
  const char* e = std::getenv("MC11C_FW_FULL_TABLES");
  if (!e || std::string(e) != "1") {
    std::printf("  skipped (MC11C_FW_FULL_TABLES=1 runs it)\n");
    return;
  }
  std::vector<nlhe::GameSettings::Flop> all;
  for (const auto& f : gs::bench::canonical_flops()) all.push_back({f.cards, double(f.multiplicity)});
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  const double t0 = now_s();
  const pf::ClassTables t = nlhe::flop_set_class_tables(all, &pool);
  const double secs = now_s() - t0;
  const pf::ClassTables ref = pf::load_equity_tables_from_dir(
      2, pf::TerminalModel::kTrueGame, fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity");
  double we = 0, ww = 0;
  for (size_t x = 0; x < t.eq2.size(); ++x) {
    ww = std::max(ww, std::fabs(t.w2[x] - ref.w2[x]) / std::max(ref.w2[x], 1.0));
    we = std::max(we, std::fabs(t.eq2[x] - ref.eq2[x]));
  }
  std::printf("  1,755 canonical flops: %.1f s on 4 threads (%.3f s per flop); w2 worst relative %.3g, eq2 worst %.3g\n",
              secs, secs / 1755.0, ww, we);
  CHECK(ww < 1e-12);
  CHECK(we < 1e-9);
}

// Gate 2: the driver's current values (class game + engine root rows) = the evaluator's values of the same current
// profile, at iteration 0 (uniform) and after a few iterations. Also: store-order rows of the game's size, the
// roots and their nodes, a zero-sum game. Lean menu without raises; 4 bb (two roots: limped and raised) or 3 bb (one
// root, limped: the engines' builds, a fixed 0.4 s each on the box, are most of the cost). Games: 4 bb, one flop
// (P(f) = 1); 3 bb, three flops of weights 1 / 2.5 / 0.7 (the sum over flops of P(f) x root values against the
// evaluator's deal: a wrong flop weighting or normalization shows); 3 bb, a big-blind ante (dead money at the flop
// roots: the rows' offset_s = fixed + pot / 2 is not 0); 4 bb, chip unit 10 (the rows' S x chip_unit scale and the pot
// check in engine units). The chip-unit game is compared with the evaluator on its own game (PreflopGame scales the
// templates' engine units to chips: mc11c.md §10.9.6, test_chip_unit.cpp) and with the same game at chip unit 1 (same
// chips, engine trees in units of 10 chips), the latter only at iterations 0 and 1 (afterwards f32 rounding in other
// units flips near-tied regret matching, as the CPU and the GPU do).
// Tolerance: absolute, 2e-6 of the 400-chip stack (8e-4 chips, at 3 bb too), as the zero-sum check: the engines' rows
// are f32 (measured worst 2.5e-4 to 5.1e-4 chips), and a relative tolerance would depend on the game's value.
namespace {
constexpr double kGate2Tol = 2e-6 * 400;

// ref: values of the same game at chip unit 1 for the first ref->size() entries of upto_list, compared too.
std::vector<std::array<double, 2>> gate2(const FwGame& gm, const char* label, int flops,
                                         const std::vector<int>& upto_list, gs::ThreadPool& pool,
                                         const std::vector<std::array<double, 2>>* ref = nullptr) {
  nlhe::FwPostflopOptions po;
  po.threads = 4;
  po.engines.threads = 4;
  double t0 = now_s();
  nlhe::TiedRootValues rv(*gm.cg, gm.settings, po);
  std::printf("  %s: %d roots, %d flops, built in %.2f s, tables %.2f MB, memory %.1f MB (engine arenas estimated "
              "%.1f MB)\n",
              label, rv.roots(), rv.flops(), now_s() - t0, double(rv.table_bytes()) / 1e6,
              double(rv.memory_bytes()) / 1e6, double(rv.estimated_engine_bytes()) / 1e6);
  const nlhe::Blueprint& bp = *gm.settings.blueprint;
  CHECK_EQ(rv.roots(), int(bp.roots().size()));
  CHECK_EQ(rv.flops(), flops);
  CHECK(rv.estimated_engine_bytes() > 0 && rv.estimated_engine_bytes() <= rv.memory_bytes());
  for (int r = 0; r < rv.roots(); ++r) CHECK_EQ(rv.root_nodes()[size_t(r)], bp.root(r).pre);
  CHECK_EQ(uint64_t(rv.current_postflop().size()), nlhe::TablePolicy::size_for(*gm.game));
  CHECK_EQ(uint64_t(rv.average_postflop().size()), nlhe::TablePolicy::size_for(*gm.game));
  const nlhe::HuFlopsEvaluator ev(*gm.game, &pool);
  Driver d(*gm.cg, &rv);
  std::vector<std::array<double, 2>> out;
  double worst = 0, worst_rel = 0, worst_ref = 0;
  for (const int upto : upto_list) {
    while (d.it < upto) d.step();
    const std::array<double, 2> mine = d.current_values();
    const nlhe::FlopsEval e = eval_profile(ev, *gm.game, d.sigma, rv.current_postflop(), false);
    const std::array<double, 2> other{e.value[0], e.value[1]};
    const bool with_ref = ref && out.size() < ref->size();
    const std::array<double, 2> unit1 = with_ref ? (*ref)[out.size()] : std::array<double, 2>{};
    out.push_back(mine);
    for (int s = 0; s < 2; ++s) {
      const double diff = std::fabs(mine[size_t(s)] - other[size_t(s)]);
      worst = std::max(worst, diff);
      worst_rel = std::max(worst_rel, diff / std::max(1.0, std::fabs(other[size_t(s)])));
      if (with_ref) worst_ref = std::max(worst_ref, std::fabs(mine[size_t(s)] - unit1[size_t(s)]));
    }
    std::printf("    iteration %d: driver values %.8f / %.8f chips, evaluator %.8f / %.8f", upto, mine[0], mine[1],
                other[0], other[1]);
    if (with_ref) std::printf(", chip unit 1 %.8f / %.8f", unit1[0], unit1[1]);
    std::printf("\n");
    // Zero-sum up to the engines' f32 rows (the evaluator's sums are f64): 2e-6 of the stack (400 chips).
    CHECK(std::fabs(mine[0] + mine[1]) <= kGate2Tol);
  }
  std::printf("    worst difference %.3g chips (gate %.3g), %.3g relative", worst, kGate2Tol, worst_rel);
  if (ref) std::printf("; against chip unit 1 %.3g chips", worst_ref);
  std::printf("\n");
  CHECK(worst <= kGate2Tol);
  CHECK(worst_ref <= kGate2Tol);
  // Values only: no state change.
  const auto before = rv.tied(0).regrets();
  d.current_values();
  CHECK(rv.tied(0).regrets() == before);
  const nlhe::FwPostflopStats st = rv.stats();
  std::printf("    stats: %.3f s in roots (%.3f traverse, %.3f expand, %.3f contract, %.3f apply), %llu flop "
              "traversals, %llu skipped\n",
              st.seconds, st.traverse_s, st.expand_s, st.contract_s, st.apply_s, (unsigned long long)st.flop_traversals,
              (unsigned long long)st.skipped);
  // One per (root, flop, iteration), less the members skipped on seat 0's passes (zero opponent reach).
  const uint64_t all = uint64_t(d.it) * uint64_t(rv.roots()) * uint64_t(flops);
  CHECK(st.flop_traversals <= all && st.flop_traversals + st.skipped >= all);
  return out;
}
}  // namespace

TEST(mc11c_fw_coupling_values_match_evaluator) {
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  std::vector<std::array<double, 2>> unit1;
  {
    FwGame gm(4, Menu::kLeanNoRaises, synth(6), {{fw_cards3("Kd7h2c"), 1.0}}, &pool);
    unit1 = gate2(gm, "game (c) 4 bb lean without raises, 1 flop, synthetic 6/6/6", 1, {0, 1, 3, 8}, pool);
  }
  {
    FwGame gm(3, Menu::kLeanNoRaises, synth(6),
              {{fw_cards3("Kd7h2c"), 1.0}, {fw_cards3("9s8s8d"), 2.5}, {fw_cards3("AhQh3d"), 0.7}}, &pool);
    gate2(gm, "3 bb, 3 flops (weights 1 / 2.5 / 0.7)", 3, {0, 1, 3}, pool);
  }
  {
    FwGame gm(3, Menu::kLeanNoRaises, synth(6), {{fw_cards3("Kd7h2c"), 1.0}}, &pool, 0, 40);
    bool dead = false;  // the ante is the big blind's alone: the flop roots' pots hold chips the seats did not match
    for (const auto& r : gm.settings.blueprint->roots()) dead |= r.pot != 2 * r.c_pre;
    CHECK(dead);
    gate2(gm, "3 bb, big-blind ante of 40, 1 flop", 1, {0, 1, 3}, pool);
  }
  {
    FwGame gm(4, Menu::kLeanNoRaises, synth(6), {{fw_cards3("Kd7h2c"), 1.0}}, &pool, 10);
    CHECK_EQ(int64_t(gm.tree->spot().chip_unit), int64_t(10));
    CHECK_EQ(int64_t(gm.settings.blueprint->tree_of(0).config().starting_pot) * 10, gm.settings.blueprint->root(0).pot);
    const std::vector<std::array<double, 2>> unit1_01(unit1.begin(), unit1.begin() + 2);  // iterations 0 and 1
    gate2(gm, "chip unit 10, 1 flop (and against chip unit 1)", 1, {0, 1, 3}, pool, &unit1_01);
  }
}

// Gate 4 (synthetic buckets, always on): the evaluator's IR NashConv of the average falls over iterations (1, 4, 16)
// on game (c) at 4 bb, lean without raises, one flop (measured 147.5 / 50.5 / 5.2 chips).
TEST(mc11c_fw_coupling_nashconv_falls) {
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  FwGame gm(4, Menu::kLeanNoRaises, synth(6), {{fw_cards3("Kd7h2c"), 1.0}}, &pool);
  nlhe::FwPostflopOptions po;
  po.threads = 2;
  po.engines.threads = 2;
  nlhe::TiedRootValues rv(*gm.cg, gm.settings, po);
  const nlhe::HuFlopsEvaluator ev(*gm.game, &pool);
  Driver d(*gm.cg, &rv);
  std::vector<double> nc;
  for (const int upto : {1, 4, 16}) {
    while (d.it < upto) d.step();
    const nlhe::FlopsEval e = eval_profile(ev, *gm.game, d.average(), rv.average_postflop(), true);
    nc.push_back(e.nash_conv_ir());
    std::printf("  %3d iterations: NashConv IR %.4f chips (value %.4f)\n", upto, e.nash_conv_ir(), e.value[0]);
  }
  CHECK(nc[1] < nc[0]);
  CHECK(nc[2] < 0.5 * nc[0]);
}

// MC11c T0 averaging fix: FullWidthTrainer (which passes preflop own_reach to TiedRootValues) with
// kReachWeighted and kDcfrWeighted eliminates the power-of-4 restart discontinuity across t = 16 -> 17,
// actively wires own_reach into the postflop average, converges smoothly on game (c), and is bitwise
// thread-count deterministic. Game (c) at 5 bb (three roots), lean without raises, synthetic 8/8/8, one flop; the
// evaluator's IR NashConv with one sweep (measured: legacy jumps 10.0 chips at 16 -> 17, dcfr and reach 2.7 and 2.5).
// Legacy runs to 17 only (nothing checks it at 32).
TEST(mc11c_fw_coupling_averaging_modes) {
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  FwGame gm(5, Menu::kLeanNoRaises, synth(8), {{fw_cards3("Kd7h2c"), 1.0}}, &pool);
  const nlhe::HuFlopsEvaluator ev(*gm.game, &pool);

  auto make_fw = [&](gs::TiedAverageMode mode, double gamma, bool reset_p4, int threads = 4) {
    nlhe::FwOptions fo;
    fo.postflop.average_mode = mode;
    fo.postflop.dcfr.gamma = gamma;
    fo.postflop.dcfr.reset_at_powers_of_4 = reset_p4;
    fo.postflop.threads = threads;
    fo.postflop.engines.threads = threads;
    return std::make_unique<nlhe::FullWidthTrainer>(*gm.tree, gm.settings, gm.tables, fo);
  };

  auto eval_ir = [&](const nlhe::FullWidthTrainer& tr) {
    const nlhe::TablePolicy tp(*gm.game, tr.average_postflop());
    nlhe::FlopsEvalOptions o;
    o.pr_best_response = false;
    o.ir_sweeps = 1;
    return ev.evaluate(nlhe::Policy{tr.average_profile(), &tp}, o).nash_conv_ir();
  };

  auto legacy = make_fw(gs::TiedAverageMode::kLegacyUnweighted, 3.0, true);
  auto dcfr = make_fw(gs::TiedAverageMode::kDcfrWeighted, 2.0, false);
  auto reach = make_fw(gs::TiedAverageMode::kReachWeighted, 2.0, false);

  reach->iterate(1);
  const double rch1 = eval_ir(*reach);
  reach->iterate(15);
  legacy->iterate(16);
  dcfr->iterate(16);
  const double leg16 = eval_ir(*legacy), dcfr16 = eval_ir(*dcfr), rch16 = eval_ir(*reach);

  // Step across the t = 16 power-of-4 restart boundary.
  legacy->iterate(1);
  dcfr->iterate(1);
  reach->iterate(1);
  const double leg17 = eval_ir(*legacy), dcfr17 = eval_ir(*dcfr), rch17 = eval_ir(*reach);

  dcfr->iterate(15);
  reach->iterate(15);
  const double dcfr32 = eval_ir(*dcfr), rch32 = eval_ir(*reach);

  std::printf("  IR NashConv (1 sweep, chips): rch1=%.4f; t=16/17(/32): legacy %.4f / %.4f; "
              "dcfr %.4f / %.4f / %.4f; reach %.4f / %.4f / %.4f\n",
              rch1, leg16, leg17, dcfr16, dcfr17, dcfr32, rch16, rch17, rch32);
  // Significant convergence from iteration 1 and monotone progress across 16 -> 32.
  CHECK(rch16 < 0.5 * rch1);
  CHECK(rch32 < rch16);
  CHECK(dcfr32 < dcfr16);
  // Smoothness across the t = 16 -> 17 power-of-4 boundary (far smaller jump than legacy's reset).
  CHECK(std::fabs(rch17 - rch16) < std::fabs(leg17 - leg16));
  CHECK(std::fabs(dcfr17 - dcfr16) < std::fabs(leg17 - leg16));
  // Own-reach weighting produces a distinct postflop average from unweighted dcfr.
  CHECK(reach->average_postflop() != dcfr->average_postflop());

  // Bitwise thread-count determinism (1 vs 4 threads) for kReachWeighted through FullWidthTrainer.
  {
    auto t1 = make_fw(gs::TiedAverageMode::kReachWeighted, 2.0, false, 1);
    auto t4 = make_fw(gs::TiedAverageMode::kReachWeighted, 2.0, false, 4);
    t1->iterate(6);
    t4->iterate(6);
    CHECK(t1->average_profile() == t4->average_profile());
    CHECK(t1->average_postflop() == t4->average_postflop());
  }

  // set_own_reach validation refusals.
  nlhe::FwPostflopOptions po;
  po.threads = 1;
  po.engines.threads = 1;
  nlhe::TiedRootValues rv(*gm.cg, gm.settings, po);
  std::vector<double> own(size_t(rv.roots()) * K, 1.0);
  CHECK(fw_throws([&] { rv.set_own_reach(2, own); }));
  CHECK(fw_throws([&] { rv.set_own_reach(0, std::span<const double>(own).subspan(1)); }));
  own[0] = -0.1;
  CHECK(fw_throws([&] { rv.set_own_reach(0, own); }));
  own[0] = std::nan("");
  CHECK(fw_throws([&] { rv.set_own_reach(0, own); }));
}

// Gate 5: flop sampling. A draw (m = 3 of two flops) that holds both flops is, for that iteration, full width over
// them with weights c / m (preflop and postflop state equal); every root draws the same flops; the same seed gives the
// same run and another seed another one. The sampled run keeps one engine resident per root (rebuilt as needed: the
// engines are scratch), the full-width run and the seed runs keep every engine (so the first comparison also shows
// that rebuilding does not change the state). Engine builds (a fixed 0.4 s each on the box) are most of the cost:
// one seed whose draw holds both flops is compared, and the seed runs are on the game at 3 bb (one root). Game (c) at
// 4 bb (two roots), lean without raises.
TEST(mc11c_fw_coupling_flop_sampling) {
  gs::ThreadPool pool(gs::ThreadPoolOptions{4, 0, gs::ThreadQos::kUserInitiated});
  FwGame gm(4, Menu::kLeanNoRaises, synth(4), {{fw_cards3("Kd7h2c"), 1.0}, {fw_cards3("9s8s8d"), 1.0}}, &pool);
  FwGame g3(3, Menu::kLeanNoRaises, synth(4), {{fw_cards3("Kd7h2c"), 1.0}, {fw_cards3("9s8s8d"), 1.0}}, &pool);
  auto opts = [](int m, uint64_t seed, int resident) {
    nlhe::FwPostflopOptions po;
    po.threads = 2;
    po.engines.threads = 2;
    po.flops_per_iteration = m;
    po.seed = seed;
    po.resident = resident;
    return po;
  };
  struct State {
    std::vector<double> regret, sigma, avg;
    std::vector<std::vector<double>> R, C;
  };
  auto state = [](const Driver& d, const nlhe::TiedRootValues& rv) {
    State s{d.regret, d.sigma, d.avg, {}, {}};
    for (int r = 0; r < rv.roots(); ++r) {
      s.R.push_back(rv.tied(r).regrets());
      s.C.push_back(rv.tied(r).cumulative());
    }
    return s;
  };
  int checked = 0;
  for (uint64_t seed = 1; seed <= 16 && checked < 1; ++seed) {
    std::array<int, 2> count{};
    State sampled;
    {
      nlhe::TiedRootValues s(*gm.cg, gm.settings, opts(3, seed, 1));
      CHECK(s.roots() >= 2);
      Driver ds(*gm.cg, &s);
      ds.step();
      for (const int f : s.tied(0).last_draw()) ++count[size_t(f)];
      for (int r = 1; r < s.roots(); ++r) CHECK(s.tied(r).last_draw() == s.tied(0).last_draw());
      if (!count[0] || !count[1]) continue;
      sampled = state(ds, s);
    }
    ++checked;
    // Full width with the draw's weights (the class tables stay the game's).
    nlhe::GameSettings w = gm.settings;
    w.flops[0].weight = count[0];
    w.flops[1].weight = count[1];
    nlhe::TiedRootValues f(*gm.cg, w, opts(0, seed, 0));
    Driver df(*gm.cg, &f);
    df.step();
    std::printf("  seed %llu: draw %d / %d of 3\n", (unsigned long long)seed, count[0], count[1]);
    const State full = state(df, f);
    CHECK(sampled.regret == full.regret);
    CHECK(sampled.sigma == full.sigma);
    CHECK(sampled.avg == full.avg);
    CHECK(sampled.R == full.R);
    CHECK(sampled.C == full.C);
  }
  CHECK_EQ(checked, 1);
  // Reproducible per seed.
  auto run = [&](uint64_t seed, std::vector<int>& draws) {
    nlhe::TiedRootValues s(*g3.cg, g3.settings, opts(1, seed, 0));
    Driver d(*g3.cg, &s);
    for (int i = 0; i < 6; ++i) {
      d.step();
      draws.insert(draws.end(), s.tied(0).last_draw().begin(), s.tied(0).last_draw().end());
    }
    std::vector<double> out = d.regret;
    for (int r = 0; r < s.roots(); ++r) out.insert(out.end(), s.tied(r).regrets().begin(), s.tied(r).regrets().end());
    return out;
  };
  std::vector<int> d1, d2, d3;
  const auto a = run(7, d1), b = run(7, d2), c = run(8, d3);
  std::printf("  seed 7 draws:");
  for (const int x : d1) std::printf(" %d", x);
  std::printf("; seed 8:");
  for (const int x : d3) std::printf(" %d", x);
  std::printf("\n");
  CHECK(a == b);
  CHECK(d1 == d2);
  CHECK(d1 != d3);
  CHECK(a != c);
}

TEST(mc11c_fw_coupling_refusals) {
  gs::ThreadPool pool(gs::ThreadPoolOptions{2, 0, gs::ThreadQos::kUserInitiated});
  FwGame gm(3, Menu::kLean, synth(4), {{fw_cards3("Kd7h2c"), 1.0}}, &pool);
  nlhe::FwPostflopOptions po;
  po.threads = 1;
  po.engines.threads = 1;
  auto with = [&](auto edit) {
    return fw_throws([&] {
      nlhe::GameSettings s = gm.settings;
      edit(s);
      nlhe::TiedRootValues rv(*gm.cg, s, po);
    });
  };
  CHECK(with([](nlhe::GameSettings& s) { s.blueprint.reset(); }));
  CHECK(with([](nlhe::GameSettings& s) { s.buckets.reset(); }));
  CHECK(with([](nlhe::GameSettings& s) { s.rake.rate = 0.05; }));
  CHECK(with([](nlhe::GameSettings& s) { s.weights.resize(2); }));
  CHECK(with([](nlhe::GameSettings& s) { s.flops.clear(); }));
  CHECK(with([](nlhe::GameSettings& s) { s.flops[0].weight = 0; }));
  // The host memory check, before any engine is built: a limit below the engines' estimate refuses with a
  // runtime_error naming the estimate; at the estimate it builds.
  {
    nlhe::FwPostflopOptions o = po;
    o.host_memory_limit = 1 << 20;
    std::string what;
    try {
      nlhe::TiedRootValues rv(*gm.cg, gm.settings, o);
    } catch (const std::runtime_error& e) {
      what = e.what();
    }
    std::printf("  1 MiB limit: %s\n", what.c_str());
    CHECK(what.find("host memory") != std::string::npos);
    const nlhe::TiedRootValues ok(*gm.cg, gm.settings, po);
    o.host_memory_limit = ok.estimated_engine_bytes();
    const nlhe::TiedRootValues at(*gm.cg, gm.settings, o);
    CHECK_EQ(at.estimated_engine_bytes(), ok.estimated_engine_bytes());
    // The estimate is the engines' arenas (TreeLayout), as built.
    uint64_t arenas = 0;
    for (int r = 0; r < ok.roots(); ++r)
      for (int f = 0; f < ok.flops(); ++f)  // every engine resident: solver() builds nothing
        arenas += const_cast<gs::TiedTrainer&>(ok.tied(r)).solver(f).arena_bytes();
    CHECK_EQ(arenas, ok.estimated_engine_bytes());
  }
  // The flop set from all_flops when the game has none.
  {
    nlhe::GameSettings s = gm.settings;
    nlhe::FwPostflopOptions o = po;
    o.all_flops = s.flops;
    s.flops.clear();
    nlhe::TiedRootValues rv(*gm.cg, s, o);
    CHECK_EQ(rv.flops(), 1);
  }
  nlhe::TiedRootValues rv(*gm.cg, gm.settings, po);
  std::vector<double> reach(size_t(rv.roots()) * K, 1.0), rows(size_t(rv.roots()) * K);
  CHECK(fw_throws([&] { rv.seat_rows(0, reach, true, rows); }));   // training outside an iteration
  CHECK(fw_throws([&] { rv.seat_rows(2, reach, false, rows); }));  // seat
  CHECK(fw_throws([&] { rv.seat_rows(0, std::span<const double>(reach).subspan(1), false, rows); }));
  reach[3] = -1;
  CHECK(fw_throws([&] { rv.seat_rows(0, reach, false, rows); }));
  reach[3] = 1;
  rv.begin_iteration();
  CHECK(fw_throws([&] { rv.seat_rows(0, reach, false, rows); }));  // values inside an iteration
  CHECK(fw_throws([&] { rv.begin_iteration(); }));
  rv.end_iteration();
  CHECK(fw_throws([&] { rv.end_iteration(); }));
  // A zero opponent reach skips the traversals and gives zero rows (no dead money here).
  std::fill(reach.begin(), reach.end(), 0.0);
  rv.seat_rows(1, reach, false, rows);
  for (const double x : rows) CHECK_EQ(x, 0.0);
  CHECK(rv.stats().skipped > 0);
}

// Gate 4 on the default abstraction and the measurements (opt-in: MC11C_FW_ABS_DIR).
TEST(mc11c_fw_coupling_default_abstraction) {
  const char* dir = std::getenv("MC11C_FW_ABS_DIR");
  if (!dir || !*dir) {
    std::printf("  skipped (MC11C_FW_ABS_DIR=<dir of the default abstraction> runs it)\n");
    return;
  }
  const char* fp_env = std::getenv("MC11C_FW_ABSTRACTION");
  const std::string fp = fp_env && *fp_env ? fp_env : "83302f478e69102d490a5a33c2ce6781d8d46fc83fee033336696f384409fed3";
  const char* kf = std::getenv("MC11C_FW_FLOPS");
  const char* it = std::getenv("MC11C_FW_ITERS");
  const char* fm = std::getenv("MC11C_FW_FULL_MENU");
  const char* th = std::getenv("MC11C_FW_THREADS");
  const char* ev_at = std::getenv("MC11C_FW_EVAL");  // comma list of iteration counts to evaluate at
  const int nflops = kf ? std::atoi(kf) : 1;
  const int iters = it ? std::atoi(it) : 32;
  const bool lean = !(fm && std::string(fm) == "1");
  const int threads = th ? std::atoi(th) : 4;
  const char* rs = std::getenv("MC11C_FW_RESIDENT");  // engines kept per root (0 = all)
  const char* mm = std::getenv("MC11C_FW_M");         // flops drawn per iteration (0 = full width)
  const int resident = rs ? std::atoi(rs) : 0;
  const int per_iter = mm ? std::atoi(mm) : 0;
  const int built = resident > 0 ? std::min(resident, nflops) : nflops;
  std::vector<int> at;
  {
    std::string s = ev_at ? ev_at : "1,4,16,32";
    size_t p = 0;
    while (p < s.size()) {
      const size_t q = s.find(',', p);
      at.push_back(std::atoi(s.substr(p, q == std::string::npos ? std::string::npos : q - p).c_str()));
      if (q == std::string::npos) break;
      p = q + 1;
    }
  }
  gs::ThreadPool pool(gs::ThreadPoolOptions{threads, 0, gs::ThreadQos::kUserInitiated});
  double t0 = now_s();
  auto buckets = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::load(fp, "", dir));
  std::vector<nlhe::GameSettings::Flop> flops;
  const auto all = gs::bench::canonical_flops();
  for (int i = 0; i < nflops; ++i) flops.push_back({all[size_t(i)].cards, double(all[size_t(i)].multiplicity)});
  FwGame gm(0, lean ? Menu::kLean : Menu::kFull, buckets, flops, &pool);
  std::printf("  game (c): 100 bb, %s menu, K = %d, abstraction %u / %u / %u buckets; setup (abstraction, tables) %.1f s\n",
              lean ? "lean" : "full", nflops, buckets->buckets(0), buckets->buckets(1), buckets->buckets(2),
              now_s() - t0);
  // The engines' memory first (TreeLayout's estimate of a CpuSolver arena: nothing is built), MC11C_FW_MAX_GB caps the run
  // (default 24); MC11C_FW_ESTIMATE_ONLY=1 stops after the estimate.
  {
    const nlhe::Blueprint& bp = *gm.settings.blueprint;
    double sum = 0;
    for (int r = 0; r < int(bp.roots().size()); ++r) {
      gs::LayoutOptions lo;  // CpuSolver's (CpuEngine::layout_options): river rows in per-thread workspaces
      lo.terminal_lanes = 1;
      lo.river_scratch = false;
      const gs::MemoryEstimate me =
          gs::estimate_memory(bp.tree_of(r), {1176, 1176}, gs::default_board_counts(gs::Street::kFlop), lo);
      const double mb = double(me.total_bytes) / 1e6;
      sum += mb;
      std::printf("  root %d (pre node %d, pot %lld, eff %lld): template %zu nodes, engine arena %.1f MB\n", r,
                  bp.root(r).pre, (long long)bp.root(r).pot, (long long)bp.root(r).eff, bp.tree_of(r).size(), mb);
    }
    const char* mx = std::getenv("MC11C_FW_MAX_GB");
    const double cap = (mx ? std::atof(mx) : 24.0) * 1e3;
    std::printf("  engine arenas: %.1f MB per flop, %.1f MB for K = %d (%d resident per root)\n", sum, sum * built, nflops,
                built);
    const char* eo = std::getenv("MC11C_FW_ESTIMATE_ONLY");
    if (eo && std::string(eo) == "1") return;
    if (sum * built > cap) {
      std::printf("  skipped: over MC11C_FW_MAX_GB\n");
      return;
    }
  }
  nlhe::FwPostflopOptions po;
  po.threads = threads;
  po.engines.threads = threads;
  po.resident = resident;
  po.flops_per_iteration = per_iter;
  t0 = now_s();
  nlhe::TiedRootValues rv(*gm.cg, gm.settings, po);
  std::printf("  %d roots x %d flops: built in %.1f s; tables %.1f MB, memory (tables + engines + maps) %.1f MB\n",
              rv.roots(), rv.flops(), now_s() - t0, double(rv.table_bytes()) / 1e6, double(rv.memory_bytes()) / 1e6);
  std::unique_ptr<nlhe::HuFlopsEvaluator> ev;
  if (!at.empty() && at[0] > 0) {
    t0 = now_s();
    ev = std::make_unique<nlhe::HuFlopsEvaluator>(*gm.game, &pool);
    std::printf("  evaluator built in %.1f s (%.1f MB)\n", now_s() - t0, double(ev->bytes()) / 1e6);
  }
  Driver d(*gm.cg, &rv);
  std::vector<double> nc;
  double train_s = 0;
  for (const int upto : at) {
    if (upto > iters) break;
    if (upto <= d.it) continue;
    const double ts = now_s();
    const int64_t from = d.it;
    while (d.it < upto) d.step();
    const double dt = now_s() - ts;
    train_s += dt;
    std::printf("  iterations %lld-%d: %.2f s per iteration", (long long)from + 1, upto, dt / double(upto - from));
    if (ev) {
      const double te = now_s();
      nlhe::FlopsEvalOptions o;
      o.pr_best_response = false;
      o.ir_sweeps = 1;
      const nlhe::TablePolicy tp(*gm.game, rv.average_postflop());
      const std::vector<double> avg = d.average();
      const nlhe::FlopsEval e = ev->evaluate(nlhe::Policy{avg, &tp}, o);
      nc.push_back(e.nash_conv_ir());
      std::printf("; NashConv IR %.4f bb (%.2f mbb/hand per seat avg) [eval %.1f s]", e.nash_conv_ir() / 100.0,
                  e.nash_conv_ir() / 100.0 * 1000.0 / 2.0, now_s() - te);
    }
    std::printf("\n");
  }
  const nlhe::FwPostflopStats st = rv.stats();
  std::printf("  %lld iterations in %.1f s (%.2f s per iteration): roots %.1f s (traverse %.1f, expand %.1f, contract "
              "%.1f, apply %.1f, engine builds %llu in %.1f s), preflop %.3f s; memory %.1f MB\n",
              (long long)d.it, train_s, train_s / double(std::max<int64_t>(d.it, 1)), d.root_s, st.traverse_s,
              st.expand_s, st.contract_s, st.apply_s, (unsigned long long)st.engine_builds, st.build_s, d.pre_s,
              double(rv.memory_bytes()) / 1e6);
  for (size_t i = 1; i < nc.size(); ++i) CHECK(nc[i] < nc[0]);
  if (nc.size() >= 2) CHECK(nc.back() < nc.front());
}
