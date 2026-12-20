// MC11c step 2, work unit U1 (docs/design/mc11c.md §10.3, §10.11): the full-width trainer's preflop class CFR
// (FwPreflopCfr, src/mccfr_engine/fw_preflop.cpp). Gates: (1) without roots, iterate(n) is pushfold::Solver::step(n)
// bit for bit (regrets, current, average sums and average) on game (a) (push/fold 10 bb) and game (b) (the HU 100bb
// example's preflop with EQR and with equity leaves), for DCFR at the defaults and other parameters and for CFR+;
// (2) it reaches the exact references' tolerance, NashConv <= 1e-6 bb, on (a) and on (b) at 30 bb; (3) an
// FwRootValues that echoes the class game's own leaf rows (for every flop root, or a subset) changes nothing, bit for
// bit, and is called in the iteration bracket of fw_preflop.hpp, while rows that differ do change the run; (4)
// current_values() equals pushfold::evaluate_exact's values of the current profile (1e-12 relative), with and without
// roots. Plus the constructor's refusals. The committed heads-up class table.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/pushfold/pushfold.hpp"
#include "mccfr_engine/fw_preflop.hpp"
#include "test_framework.hpp"

// Contraction as in gs_pushfold (fw_preflop.cpp): the formula roots below repeat ClassGame::terminal_cfv's arithmetic
// and must round as it does.
#if defined(__clang__)
#pragma clang fp contract(on)
#endif

namespace fs = std::filesystem;
namespace rules = gs::mccfr::rules;
namespace nlhe = gs::mccfr::nlhe;
namespace pf = gs::pushfold;
using nlohmann::json;

namespace {

const fs::path kTables = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";

const pf::ClassTables& tables() {
  static const pf::ClassTables t = pf::load_equity_tables_from_dir(2, pf::TerminalModel::kTrueGame, kTables);
  return t;
}

rules::PreflopTree compile_spot(const std::string& j) {
  rules::CompileResult r = rules::compile_json(j);
  if (!r.ok) throw std::runtime_error("compile: " + (r.diagnostics.empty() ? std::string() : r.diagnostics[0].message));
  return std::move(r.tree);
}

// Game (a): heads-up push/fold at `stack_bb`.
rules::PreflopTree pushfold_tree(double stack_bb) {
  const std::array<double, 2> st{stack_bb, stack_bb};
  return pf::compile_or_throw(pf::pushfold_spot(2, st, 0.0));
}

// Game (b): mc11c_converge --game hu-leaf's game: the HU 100bb example's preflop rules on (BB, SB) at `stack_bb`,
// flop roots as `leaf` ("eqr" or "equity") leaves.
rules::PreflopTree hu_leaf_tree(const char* leaf, double stack_bb = 100) {
  std::ifstream f(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "hu_100bb_blueprint.ispot");
  json spot = json::parse(f)["spot"];
  const int64_t bb = spot["game"].value("bb", int64_t(100));
  const int64_t stack = int64_t(std::llround(stack_bb * double(bb)));
  spot["seats"] = json::array({{{"id", "BB"}, {"stack", stack}}, {{"id", "SB"}, {"stack", stack}}});
  spot["tree"]["max_postflop_players"] = 2;
  spot["tree"]["leaf_model"] = {{"kind", leaf}};
  spot["tree"].erase("postflop");
  return compile_spot(spot.dump());
}

std::vector<int32_t> flop_root_nodes(const rules::PreflopTree& t) {
  std::vector<int32_t> out;
  for (int32_t id = 0; id < int32_t(t.size()); ++id)
    if (t.node(id).kind == rules::NodeKind::kFlopRoot) out.push_back(id);
  return out;
}

int32_t terminal_index(const pf::ClassGame& g, int32_t node) {
  const auto& terms = g.terminals();
  for (size_t t = 0; t < terms.size(); ++t)
    if (terms[t].node == node) return int32_t(t);
  return -1;
}

// Bitwise equality of two double vectors (the first differing index printed).
bool same_bits(const std::vector<double>& a, const std::vector<double>& b, const char* what) {
  if (a.size() != b.size()) {
    std::printf("  %s: sizes %zu vs %zu\n", what, a.size(), b.size());
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i)
    if (std::memcmp(&a[i], &b[i], sizeof(double)) != 0) {
      std::printf("  %s: first difference at %zu: %.17g vs %.17g\n", what, i, a[i], b[i]);
      return false;
    }
  return true;
}

bool same_state(const pf::Solver& ref, const nlhe::FwPreflopCfr& fw) {
  bool ok = ref.iterations() == fw.iterations();
  ok = same_bits(ref.regrets(), fw.regrets(), "regrets") && ok;
  ok = same_bits(ref.current(), fw.current(), "current") && ok;
  ok = same_bits(ref.average_sums(), fw.average_sums(), "average sums") && ok;
  ok = same_bits(ref.average(), fw.average(), "average") && ok;
  return ok;
}

bool same_state(const nlhe::FwPreflopCfr& a, const nlhe::FwPreflopCfr& b) {
  bool ok = a.iterations() == b.iterations();
  ok = same_bits(a.regrets(), b.regrets(), "regrets") && ok;
  ok = same_bits(a.current(), b.current(), "current") && ok;
  ok = same_bits(a.average_sums(), b.average_sums(), "average sums") && ok;
  return ok;
}

// Steps both in the same chunks and compares the full state after each chunk.
void check_bitwise(const pf::ClassGame& g, pf::Algorithm alg, double alpha, double beta, double gamma,
                   std::initializer_list<int64_t> chunks) {
  pf::SolveOptions so;
  so.algorithm = alg;
  so.alpha = alpha;
  so.beta = beta;
  so.gamma = gamma;
  pf::Solver ref(g, so);
  nlhe::FwPreflopOptions fo;
  fo.algorithm = alg;
  fo.alpha = alpha;
  fo.beta = beta;
  fo.gamma = gamma;
  nlhe::FwPreflopCfr fw(g, fo);
  CHECK(same_state(ref, fw));  // iteration 0: uniform, zero sums
  for (const int64_t n : chunks) {
    ref.step(n);
    fw.iterate(n);
    const bool ok = same_state(ref, fw);
    if (!ok) std::printf("  after %lld iterations (%s)\n", (long long)ref.iterations(), pf::algorithm_name(alg));
    CHECK(ok);
  }
}

// The test roots: seat s's rows at the given flop roots as the class game computes them.
//  * kEcho: ClassGame::terminal_cfv itself, on an edge reach that holds only the opponent's reach handed in (at its
//    last edge into each root): bit for bit the class game's rows if and only if the trainer passes the right
//    reach and puts the rows at the right terminals.
//  * kFormula: the equity leaf's row computed here from the class tables (fixed chips x the opponent's weight +
//    contested pot x its equity-weighted weight, in terminal_cfv's order): an independent computation, bit for bit
//    the same numbers.
//  * kShift: the echo plus 1 chip per unit of weight (rows that differ: the run must change).
// Also checks the call protocol of fw_preflop.hpp: begin, seat 0 (train), seat 1 (train), end; evaluations outside.
class TestRoots final : public nlhe::FwRootValues {
 public:
  enum Mode { kEcho, kFormula, kShift };
  TestRoots(const pf::ClassGame& g, std::vector<int32_t> nodes, Mode mode) : g_(g), nodes_(std::move(nodes)), mode_(mode) {
    for (const int32_t n : nodes_) terms_.push_back(terminal_index(g, n));
  }
  const std::vector<int32_t>& root_nodes() const override { return nodes_; }
  void begin_iteration() override {
    if (open_) protocol_ok = false;
    open_ = true;
    next_seat_ = 0;
    ++begins;
  }
  void end_iteration() override {
    if (!open_ || next_seat_ != 2) protocol_ok = false;
    open_ = false;
    ++ends;
  }
  void seat_rows(int s, std::span<const double> opp_reach, bool train, std::span<double> rows) override {
    const size_t K = 169, R = nodes_.size();
    if (opp_reach.size() != R * K || rows.size() != R * K) protocol_ok = false;
    if (train) {
      if (!open_ || s != next_seat_) protocol_ok = false;
      ++next_seat_;
      ++trains;
    } else {
      if (open_) protocol_ok = false;
      ++evals;
    }
    // The opponent's reach at each root, written at its last edge (two roots behind the same edge must agree).
    reach_.assign(g_.num_edges() * K, 0.0);
    std::vector<char> set(g_.num_edges(), 0);
    for (size_t i = 0; i < R; ++i) {
      const double* r = opp_reach.data() + i * K;
      const int32_t e = g_.last_edge(nodes_[i], 1 - s);
      if (e < 0) {
        for (size_t c = 0; c < K; ++c)
          if (r[c] != 1.0) protocol_ok = false;
        continue;
      }
      double* x = reach_.data() + size_t(e) * K;
      if (set[size_t(e)] && !std::equal(r, r + K, x)) protocol_ok = false;
      std::copy(r, r + K, x);
      set[size_t(e)] = 1;
    }
    if (mode_ == kFormula) {
      const pf::ClassTables& tb = g_.tables();
      for (size_t i = 0; i < R; ++i) {
        const pf::TerminalInfo& ti = g_.terminals()[size_t(terms_[i])];
        const double* r = opp_reach.data() + i * K;
        double* o = rows.data() + i * K;
        if (std::all_of(r, r + K, [](double x) { return x == 0; })) {
          std::fill(o, o + K, 0.0);
          continue;
        }
        double pot = 0;
        for (const pf::ContestedPot& p : ti.contested) pot += p.amount;
        const double fixed = ti.fixed[size_t(s)];
        for (size_t c = 0; c < K; ++c) {
          double sw = 0, se = 0;
          for (size_t j = 0; j < K; ++j) {
            const double x = tb.w2[c * K + j] * r[j];
            sw += x;
            se += x * tb.eq2[c * K + j];
          }
          o[c] = fixed * sw + pot * se;
        }
      }
      return;
    }
    g_.terminal_cfv(s, reach_, out_, nullptr);
    for (size_t i = 0; i < R; ++i) {
      const double* x = out_.data() + size_t(terms_[i]) * K;
      double* o = rows.data() + i * K;
      for (size_t c = 0; c < K; ++c) o[c] = mode_ == kShift ? x[c] + g_.class_weight()[c] : x[c];
    }
  }

  bool protocol_ok = true;
  int begins = 0, ends = 0, trains = 0, evals = 0;

 private:
  const pf::ClassGame& g_;
  std::vector<int32_t> nodes_, terms_;
  Mode mode_;
  bool open_ = false;
  int next_seat_ = 0;
  std::vector<double> reach_, out_;
};

double nash_conv(const pf::ClassGame& g, const std::vector<double>& profile) {
  return pf::evaluate_exact(g, profile).nash_conv_bb;
}

// current_values() against evaluate_exact's values of current() (chips per hand: value_bb x bb), 1e-12 relative.
void check_values(nlhe::FwPreflopCfr& fw, const pf::ClassGame& g) {
  const std::array<double, 2> v = fw.current_values();
  const pf::Evaluation ev = pf::evaluate_exact(g, fw.current());
  const double bb = double(g.tree().spot().bb);
  for (int s = 0; s < 2; ++s) {
    const double want = ev.value_bb[size_t(s)] * bb;
    const double tol = 1e-12 * std::max(1.0, std::fabs(want));
    if (!(std::fabs(v[size_t(s)] - want) <= tol))
      std::printf("  seat %d: current_values %.17g vs evaluate_exact %.17g chips (iteration %lld)\n", s, v[size_t(s)],
                  want, (long long)fw.iterations());
    CHECK_NEAR(v[size_t(s)], want, tol);
  }
  CHECK_NEAR(v[0] + v[1], 0.0, 1e-9);  // rake-free, zero-sum
}

template <class F>
bool throws_invalid(F&& f) {
  try {
    f();
  } catch (const std::invalid_argument&) {
    return true;
  }
  return false;
}

}  // namespace

// Gate 1 on game (a): push/fold 10 bb, DCFR at pushfold_exact's defaults and at other parameters, and CFR+.
TEST(mc11c_fw_preflop_pushfold_bitwise) {
  const rules::PreflopTree tree = pushfold_tree(10);
  const pf::ClassGame g(tree, tables(), pf::TerminalModel::kTrueGame);
  check_bitwise(g, pf::Algorithm::kDcfr, 1.5, 0.0, 2.0, {1, 1, 3, 17, 100, 500});
  check_bitwise(g, pf::Algorithm::kDcfr, 2.0, 0.5, 3.0, {1, 9, 90});
  check_bitwise(g, pf::Algorithm::kCfrPlus, 1.5, 0.0, 2.0, {1, 9, 90});
}

// Gate 1 on game (b): the HU 100bb example's preflop with EQR leaves and with equity leaves.
TEST(mc11c_fw_preflop_hu_leaf_bitwise) {
  for (const char* leaf : {"eqr", "equity"}) {
    const rules::PreflopTree tree = hu_leaf_tree(leaf);
    CHECK(tree.counts().flop_roots > 0);
    const pf::ClassGame g(tree, tables(), pf::TerminalModel::kTrueGame);
    std::printf("  hu-leaf %s: %zu decisions, %lld flop roots, %zu terminals\n", leaf, tree.decision_nodes().size(),
                (long long)tree.counts().flop_roots, g.terminals().size());
    check_bitwise(g, pf::Algorithm::kDcfr, 1.5, 0.0, 2.0, {1, 2, 13, 84, 200});
    check_bitwise(g, pf::Algorithm::kCfrPlus, 1.5, 0.0, 2.0, {1, 29});
  }
}

// Gate 2: NashConv of the average <= 1e-6 bb (the exact references' tolerance: mc11c_converge / mc8_eqr --fw-target)
// on (a) and on (b) with both leaf models. (b) at 30 bb: the same preflop rules with one raise level fewer before
// the all-in (12 decisions, 14 at 100 bb), the tolerance in about 5,000 iterations (100 bb needs 15,000 with EQR
// leaves and 19,000 with equity leaves, 20 s; gate 1 checks the trainer at 100 bb bit for bit against
// pushfold::Solver). The three cases run on their own threads (the trainer is single-threaded).
TEST(mc11c_fw_preflop_reaches_reference) {
  struct Case {
    const char* name;
    rules::PreflopTree tree;
    int64_t every, max;
    double nc = 1, sec = 0, pre_sec = 0;
    int64_t iterations = 0;
  };
  std::vector<Case> cases;
  cases.push_back({"pushfold 10bb", pushfold_tree(10), 100, 20000});
  cases.push_back({"hu-leaf eqr 30bb", hu_leaf_tree("eqr", 30), 1000, 40000});
  cases.push_back({"hu-leaf equity 30bb", hu_leaf_tree("equity", 30), 1000, 40000});
  (void)tables();  // loaded once, before the threads
  std::vector<std::thread> threads;
  for (Case& c : cases)
    threads.emplace_back([&c] {
      const pf::ClassGame g(c.tree, tables(), pf::TerminalModel::kTrueGame);
      nlhe::FwPreflopCfr fw(g);
      const auto t0 = std::chrono::steady_clock::now();
      double nc = nash_conv(g, fw.average());
      while (nc > 1e-6 && fw.iterations() < c.max) {
        fw.iterate(c.every);
        nc = nash_conv(g, fw.average());
      }
      c.nc = nc;
      c.iterations = fw.iterations();
      c.sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      c.pre_sec = fw.preflop_seconds();
    });
  for (std::thread& t : threads) t.join();
  for (const Case& c : cases) {
    std::printf("  %s: NashConv %.3g bb after %lld iterations, %.2f s (class game %.2f s)\n", c.name, c.nc,
                (long long)c.iterations, c.sec, c.pre_sec);
    CHECK(c.nc <= 1e-6);
  }
}

// Gate 3: test roots that return the class game's own leaf rows, at every flop root and at a subset, leave the run
// bit for bit unchanged (and are called in the bracket); rows that differ change it.
TEST(mc11c_fw_preflop_echo_roots) {
  for (const char* leaf : {"eqr", "equity"}) {
    const rules::PreflopTree tree = hu_leaf_tree(leaf);
    const pf::ClassGame g(tree, tables(), pf::TerminalModel::kTrueGame);
    const std::vector<int32_t> all = flop_root_nodes(tree);
    CHECK(all.size() >= 2);
    std::vector<int32_t> some;  // every other root, in reverse order (the roots' order is the object's)
    for (size_t i = 0; i < all.size(); i += 2) some.insert(some.begin(), all[i]);
    const bool equity = std::string(leaf) == "equity";
    std::vector<std::pair<std::vector<int32_t>, TestRoots::Mode>> variants = {{all, TestRoots::kEcho},
                                                                              {some, TestRoots::kEcho}};
    if (equity) variants.push_back({all, TestRoots::kFormula});
    for (const auto& [nodes, mode] : variants) {
      nlhe::FwPreflopCfr plain(g);
      TestRoots roots(g, nodes, mode);
      nlhe::FwPreflopCfr fw(g, {}, &roots);
      for (const int64_t n : {1, 1, 5, 50, 143}) {
        plain.iterate(n);
        fw.iterate(n);
        const bool ok = same_state(plain, fw);
        if (!ok)
          std::printf("  %s, %zu roots, mode %d: differs after %lld iterations\n", leaf, nodes.size(), int(mode),
                      (long long)fw.iterations());
        CHECK(ok);
      }
      CHECK(roots.protocol_ok);
      CHECK_EQ(roots.begins, 200);
      CHECK_EQ(roots.ends, 200);
      CHECK_EQ(roots.trains, 400);
      CHECK_EQ(roots.evals, 0);
      // The values through the roots: the same as without them (evaluation outside the bracket, no state change).
      const auto vp = plain.current_values(), vr = fw.current_values();
      CHECK(std::memcmp(vp.data(), vr.data(), sizeof(vp)) == 0);
      CHECK_EQ(roots.evals, 2);
      CHECK(roots.protocol_ok);
      CHECK(same_state(plain, fw));
    }
    // Rows that differ (1 chip more at every root for every hand) change the run.
    nlhe::FwPreflopCfr plain(g);
    TestRoots shifted(g, all, TestRoots::kShift);
    nlhe::FwPreflopCfr fw(g, {}, &shifted);
    plain.iterate(5);
    fw.iterate(5);
    CHECK(plain.regrets() != fw.regrets());
    CHECK(shifted.protocol_ok);
  }
}

// Gate 4: current_values() equals evaluate_exact's values of the current profile (1e-12 relative): at iteration 0
// (uniform) and after training, on (a) and (b), and through echo roots.
TEST(mc11c_fw_preflop_current_values) {
  {
    const rules::PreflopTree tree = pushfold_tree(10);
    const pf::ClassGame g(tree, tables(), pf::TerminalModel::kTrueGame);
    nlhe::FwPreflopCfr fw(g);
    check_values(fw, g);
    for (const int64_t n : {1, 10, 300}) {
      fw.iterate(n);
      check_values(fw, g);
    }
  }
  for (const char* leaf : {"eqr", "equity"}) {
    const rules::PreflopTree tree = hu_leaf_tree(leaf);
    const pf::ClassGame g(tree, tables(), pf::TerminalModel::kTrueGame);
    nlhe::FwPreflopCfr fw(g);
    TestRoots roots(g, flop_root_nodes(tree), TestRoots::kEcho);
    nlhe::FwPreflopCfr fr(g, {}, &roots);
    check_values(fw, g);
    check_values(fr, g);
    for (const int64_t n : {1, 10, 300}) {
      fw.iterate(n);
      fr.iterate(n);
      check_values(fw, g);
      check_values(fr, g);
    }
    CHECK(roots.protocol_ok);
  }
}

// The constructor refuses roots that are not flop-root terminals of the game (a decision, a fold, out of range) and a
// root listed twice; an empty root list only brackets the iterations.
TEST(mc11c_fw_preflop_refusals) {
  const rules::PreflopTree tree = hu_leaf_tree("eqr");
  const pf::ClassGame g(tree, tables(), pf::TerminalModel::kTrueGame);
  const std::vector<int32_t> all = flop_root_nodes(tree);
  int32_t fold = -1;
  for (int32_t id = 0; id < int32_t(tree.size()) && fold < 0; ++id)
    if (tree.node(id).kind == rules::NodeKind::kFold) fold = id;
  CHECK(fold >= 0);
  for (const std::vector<int32_t>& bad : std::vector<std::vector<int32_t>>{
           {0}, {fold}, {int32_t(tree.size())}, {-1}, {all[0], all[1], all[0]}}) {
    TestRoots roots(g, bad, TestRoots::kEcho);
    CHECK(throws_invalid([&] { nlhe::FwPreflopCfr fw(g, {}, &roots); }));
  }
  TestRoots none(g, {}, TestRoots::kEcho);  // an empty root list is allowed: brackets only
  nlhe::FwPreflopCfr fw(g, {}, &none);
  fw.iterate(3);
  CHECK_EQ(none.begins, 3);
  CHECK_EQ(none.trains, 6);
}
