// Rake (E15, docs/design/rake.md): % of the pot with a cap at fold and showdown terminals, with
// postflop-solver's semantics, in RefSolver and CpuSolver (HybridSolver: test_rake_hybrid.mm).
//
//  * TreeConfig: validation, raked(), rake_of();
//  * raked showdown kernels (every lane width, in place) against a naive f64 win / tie / lose sum;
//  * a rate with a zero cap (pfs: not raked) gives bit-identical solves to no rake;
//  * fixed profiles: RefSolver (both terminal modes) and CpuSolver against the brute-force evaluator, which
//    applies the rake rule per hand pair (no shared coefficients);
//  * postflop-solver references R1 (river) and R2 (turn) made with rake (tools/pfs_baseline): pfs's profile
//    evaluated by us; our f64 solve bit-identical to pfs (every trace point in pfs's f32 exploitability
//    formula, every strategy at every node); the f32 solves (ref, cpu) converge alike;
//  * value identities: game_value = pot / 2 + current_values; the EVs sum to the pot minus the expected rake.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <random>

#include "gpusolver/pfs_ref.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_ref.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::test;

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

TreeConfig with_rake(TreeConfig c, double rate, double cap) {
  c.rake_rate = rate;
  c.rake_cap = cap;
  return c;
}

CpuSolverOptions cpu_opts(bool iso, int threads = 4) {
  CpuSolverOptions o;
  o.use_isomorphism = iso;
  o.num_threads = threads;
  return o;
}

// pfs compute_exploitability in its own f32 arithmetic from our f64 sums: mes / current EVs are the f64 sums
// cast to f32 (weighted_sum), then ((mes0 - cur0) + (mes1 - cur1)) * 0.5 (raked) in f32.
float pfs_f32_exploitability(Solver& s) {
  const auto br = s.best_response_values();
  const float m0 = float(br[0]), m1 = float(br[1]);
  if (!s.tree().config().raked()) return (m0 + m1) * 0.5f;
  const auto cur = s.current_values();
  const float c0 = float(cur[0]), c1 = float(cur[1]);
  return ((m0 - c0) + (m1 - c1)) * 0.5f;
}

}  // namespace

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

TEST(rake_tree_config) {
  TreeConfig c = river_config(100, 300, "50%", "");
  CHECK(!c.raked());  // default: rate 0, no cap
  CHECK(std::isinf(c.rake_cap));
  c.rake_rate = 0.05;
  CHECK(c.raked());
  CHECK_EQ(c.rake_of(100), 5.0);
  c.rake_cap = 3;
  CHECK_EQ(c.rake_of(100), 3.0);
  CHECK_EQ(c.rake_of(40), 2.0);
  c.rake_cap = 0;  // pfs: a zero cap means no rake
  CHECK(!c.raked());
  CHECK_EQ(c.rake_of(100), 0.0);
  c.validate();
  for (const auto& [rate, cap] : {std::pair{-0.01, 1.0}, std::pair{1.5, 1.0}, std::pair{0.05, -1.0},
                                  std::pair{std::nan(""), 1.0}, std::pair{0.05, std::nan("")}}) {
    TreeConfig b = with_rake(c, rate, cap);
    bool threw = false;
    try {
      b.validate();
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  }
  // The tree does not depend on rake.
  const ActionTree a(river_config(100, 300, "50%", "3x")),
      b(with_rake(river_config(100, 300, "50%", "3x"), 0.05, 7));
  CHECK_EQ(a.size(), b.size());
}

// ---------------------------------------------------------------------------
// Raked showdown kernels
// ---------------------------------------------------------------------------

TEST(rake_showdown_scan_matches_naive) {
  std::mt19937 rng(42);
  std::vector<Hole> all;
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b) all.push_back({Card(b), Card(a)});
  double worst = 0;
  for (int trial = 0; trial < 6; ++trial) {
    std::shuffle(all.begin(), all.end(), rng);
    std::vector<Hole> trav(all.begin(), all.begin() + 300);
    std::vector<Hole> opp(all.begin() + 150, all.begin() + 500);  // overlap: same-hand terms matter
    std::array<Card, 52> deck;
    for (int i = 0; i < 52; ++i) deck[i] = Card(i);
    std::vector<std::array<Card, 5>> boards;
    for (int b = 0; b < 3; ++b) {
      std::shuffle(deck.begin(), deck.end(), rng);
      boards.push_back({deck[0], deck[1], deck[2], deck[3], deck[4]});
    }
    // A paired board makes ties frequent.
    boards.push_back({Card(48), Card(49), Card(20), Card(21), Card(0)});
    const RiverTerminalIndex ix(trav, opp, boards);
    std::uniform_real_distribution<float> u(0.f, 1.f);
    for (int b = 0; b < ix.n_boards(); ++b) {
      constexpr int W = 16;
      std::array<std::vector<float>, W> reach, out;
      std::array<float, W> pay, rk;
      std::array<double, W> win, tie, lose;
      for (int w = 0; w < W; ++w) {
        reach[w].resize(opp.size());
        for (auto& x : reach[w]) x = u(rng) < 0.2f ? 0.f : u(rng);
        // pfs constants for a pot P with rake r, N = 1.
        const double P = 20 + 30 * w, r = std::min(P * 0.05, 12.0);
        win[w] = P / 2 - r, tie[w] = -r / 2, lose[w] = -P / 2;
        pay[w] = float(P / 2 - r / 2);
        rk[w] = float(-r / 2);
      }
      // Naive: per (i, j) the rule.
      std::array<std::vector<double>, W> want;
      double scale = 0;
      for (int w = 0; w < W; ++w) {
        want[w].assign(trav.size(), 0.0);
        for (size_t i = 0; i < trav.size(); ++i) {
          const uint16_t ri = ix.trav_rank(b, int(i));
          if (!ri) continue;
          for (size_t j = 0; j < opp.size(); ++j) {
            const uint16_t rj = ix.opp_rank(b, int(j));
            if (!rj || (trav[i].mask() & opp[j].mask())) continue;
            want[w][i] += reach[w][j] * (ri > rj ? win[w] : ri < rj ? lose[w] : tie[w]);
          }
          scale = std::max(scale, std::fabs(want[w][i]));
        }
      }
      for (const int lanes : {1, 4, 8, 16}) {
        for (const bool in_place : {false, true}) {
          std::array<const float*, W> rp;
          std::array<float*, W> op;
          std::array<std::vector<float>, W> buf;
          for (int w = 0; w < lanes; ++w) {
            buf[w] = reach[w];
            out[w].assign(trav.size(), -1.f);
            rp[w] = buf[w].data();
            op[w] = in_place ? buf[w].data() : out[w].data();
            if (in_place) buf[w].resize(std::max(opp.size(), trav.size()));
          }
          switch (lanes) {
            case 1:
              showdown_scan_raked<1>(ix, b, rp.data(), pay.data(), rk.data(), op.data());
              break;
            case 4:
              showdown_scan_raked<4>(ix, b, rp.data(), pay.data(), rk.data(), op.data());
              break;
            case 8:
              showdown_scan_raked<8>(ix, b, rp.data(), pay.data(), rk.data(), op.data());
              break;
            case 16:
              showdown_scan_raked<16>(ix, b, rp.data(), pay.data(), rk.data(), op.data());
              break;
          }
          for (int w = 0; w < lanes; ++w)
            for (size_t i = 0; i < trav.size(); ++i)
              worst = std::max(worst, std::fabs(op[w][i] - want[w][i]) / scale);
        }
      }
    }
  }
  std::printf("    raked showdown scans (W = 1, 4, 8, 16, in place and not): max error %.2e of max |value|\n",
              worst);
  CHECK(worst < 1e-5);
}

// ---------------------------------------------------------------------------
// Rate with a zero cap = no rake (bit-identical), and a fixed profile against the brute force
// ---------------------------------------------------------------------------

TEST(rake_zero_cap_is_unraked) {
  const auto board = cards("Ks7s2s5h");
  const ActionTree plain(brute_turn_config()), zero_cap(with_rake(brute_turn_config(), 0.05, 0.0));
  CHECK(!zero_cap.config().raked());
  const auto hands = hands_for(kBruteOop, kBruteIp, board);
  RefSolver a(plain, board, hands), b(zero_cap, board, hands);
  CpuSolver c(plain, board, hands, cpu_opts(true)), d(zero_cap, board, hands, cpu_opts(true));
  a.iterate(20);
  b.iterate(20);
  c.iterate(20);
  d.iterate(20);
  auto same = [](const Solver& x, const Solver& y, const Arena& ax, const Arena& ay) {
    const TreeLayout& L = x.layout();
    for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
      if (std::memcmp(ax.at<std::byte>(L.region_offset(k)), ay.at<std::byte>(y.layout().region_offset(k)),
                      L.region_bytes(k)))
        return false;
    return true;
  };
  CHECK(same(a, b, a.arena(), b.arena()));
  CHECK(same(c, d, c.arena(), d.arena()));
  CHECK(a.exploitability() == b.exploitability());
  CHECK(c.exploitability() == d.exploitability());
}

TEST(rake_fixed_profile_matches_brute_force) {
  // Turn spot with turn folds, all-in runouts and river play; flop spot with flop folds, turn all-in folds
  // and runout chains. Rake 5% with a cap that binds in the larger pots, and an uncapped 3%.
  struct Case {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
  };
  const Case cases[] = {
      {with_rake(brute_turn_config(), 0.05, 20), "Ks7s2s5h", kBruteOop, kBruteIp},
      {with_rake(brute_turn_config(), 0.03, kInf), "Ks7s2s5h", kBruteOop, kBruteIp},
      {with_rake(brute_flop_config(), 0.05, 12), "QsJh2h", kBruteFlopOop, kBruteFlopIp},
  };
  for (const Case& c : cases) {
    const auto board = cards(c.board);
    const ActionTree tree(c.cfg);
    const auto hands = hands_for(c.oop, c.ip, board);
    BruteForce bf(tree, board, hands);
    for (const bool f64 : {false, true}) {
      RefSolverOptions o;
      o.f64_terminals = f64;
      RefSolver s(tree, board, hands, o);
      load_pseudo_random_profile(s, 7);
      bf.use_profile_of(s);
      check_against_brute_force(s, bf,
                                f64 ? "ref f64, raked random profile" : "ref f32, raked random profile");
    }
    CpuSolver s(tree, board, hands, cpu_opts(false));
    load_pseudo_random_profile(s, 7);
    bf.use_profile_of(s);
    check_against_brute_force(s, bf, "cpu, raked random profile");
  }
}

// ---------------------------------------------------------------------------
// Values: identities and the raked exploitability definition
// ---------------------------------------------------------------------------

TEST(rake_values_and_exploitability_definition) {
  const auto board = cards("Ks7s2s5h");
  const auto hands = hands_for(kBruteOop, kBruteIp, board);
  const ActionTree plain(brute_turn_config()), raked(with_rake(brute_turn_config(), 0.05, 20));
  const double pot = plain.config().starting_pot;
  RefSolver u(plain, board, hands), r(raked, board, hands);
  CpuSolver c(raked, board, hands, cpu_opts(true));
  u.iterate(300);
  r.iterate(300);
  c.iterate(300);

  // Unraked: zero-sum.
  const auto cu = u.current_values();
  CHECK_NEAR(cu[0] + cu[1], 0.0, 1e-5 * pot);
  // Raked: the players lose the expected rake together, between the rake of the starting pot and of the
  // largest pot; root values are pot / 2 + current values; exploitability is the mean best-response gain.
  for (Solver* s : {static_cast<Solver*>(&r), static_cast<Solver*>(&c)}) {
    const auto cur = s->current_values();
    const auto br = s->best_response_values();
    const RootValues rv = s->root_values();
    const double expected_rake = -(cur[0] + cur[1]);
    std::printf(
        "    %s raked: game values %.4f + %.4f = pot - %.4f expected rake; exploitability %.5f%% pot\n",
        s->backend(), rv.game_value[0], rv.game_value[1], expected_rake, s->exploitability_pct());
    CHECK(expected_rake > 5.0 - 1e-6 && expected_rake < 20.0 + 1e-6);
    for (int p = 0; p < 2; ++p) CHECK_NEAR(rv.game_value[p], 0.5 * pot + cur[p], 1e-5 * pot);
    CHECK_NEAR(rv.game_value[0] + rv.game_value[1], pot - expected_rake, 1e-5 * pot);
    CHECK_NEAR(s->exploitability(), 0.5 * ((br[0] - cur[0]) + (br[1] - cur[1])), 1e-9 * pot);
    // The unraked formula would report the rake as exploitability.
    CHECK(0.5 * (br[0] + br[1]) < s->exploitability() - 0.4 * expected_rake);
    CHECK(s->exploitability() >= -1e-6 * pot);
    CHECK(s->exploitability_pct() < 1.0);
  }
}

// ---------------------------------------------------------------------------
// cpu against ref with rake
// ---------------------------------------------------------------------------

TEST(rake_cpu_matches_ref) {
  // First iteration (from all-zero regrets): CpuSolver's lanes and RefSolver's single scans give the same
  // values to f32 rounding; then the same convergence and values (the flop spot runs fewer iterations: the
  // single-threaded RefSolver is slow there).
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    int iters;
    double max_pct;
  };
  const Spot spots[] = {
      {with_rake(river_config(100, 300, "50%,a", "60%"), 0.05, 10), "QsJh2h8d3c", kBruteOop, kBruteIp, 300, 0.5},
      {with_rake(brute_turn_config(), 0.05, 20), "Ks7s2s5h", kBruteOop, kBruteIp, 300, 0.5},
      {with_rake(brute_flop_config(), 0.04, kInf), "QsJh2h", kBruteFlopOop, kBruteFlopIp, 60, 1.0},
  };
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const double pot = sp.cfg.starting_pot;
    for (const bool iso : {false, true}) {
      RefSolverOptions ro;
      ro.use_isomorphism = iso;
      RefSolver ref(tree, board, hands_for(sp.oop, sp.ip, board), ro);
      CpuSolver cpu(tree, board, hands_for(sp.oop, sp.ip, board), cpu_opts(iso));
      ref.iterate(1);
      cpu.iterate(1);
      const double e1r = ref.exploitability(), e1c = cpu.exploitability();
      CHECK_NEAR(e1c, e1r, 1e-4 * std::max(e1r, 1e-3 * pot));
      double ev = 0;
      const RootValues a = cpu.root_values(), b = ref.root_values();
      for (int p = 0; p < 2; ++p) ev = std::max(ev, max_abs_diff(a.ev[p], b.ev[p]));
      CHECK(ev < 1e-4 * pot);
      ref.iterate(sp.iters - 1);
      cpu.iterate(sp.iters - 1);
      const double er = ref.exploitability_pct(), ec = cpu.exploitability_pct();
      const RootValues ra = ref.root_values(), ca = cpu.root_values();
      std::printf(
          "    %s iso=%d raked: it 1 expl %.6f vs %.6f | %d it %.4f%% vs %.4f%% pot, game value oop %.4f vs "
          "%.4f\n",
          sp.board, int(iso), e1c, e1r, sp.iters, ec, er, ca.game_value[0], ra.game_value[0]);
      CHECK(er < sp.max_pct && ec < sp.max_pct);
      for (int p = 0; p < 2; ++p) CHECK_NEAR(ca.game_value[p], ra.game_value[p], 0.005 * pot);
    }
  }
}

// ---------------------------------------------------------------------------
// postflop-solver references with rake
// ---------------------------------------------------------------------------

namespace {

void check_raked_ref(const std::string& spot) {
  const std::string path = find_ref(spot);
  if (path.empty()) {
    std::printf("    NOTE: %s.pfsref not found; skipped\n", spot.c_str());
    return;
  }
  const PfsRef ref = read_pfsref(path);
  const TreeConfig cfg = ref.tree_config();
  CHECK(cfg.raked());
  const double pot = cfg.starting_pot;
  const ActionTree tree(cfg);
  std::array<PrivateHands, 2> hands;
  for (int p = 0; p < 2; ++p) {
    hands[p] = private_hands(Range::parse(ref.range[p]), mask_of(ref.board));
    CHECK_EQ(hands[p].hands.size(), ref.hands[p].size());
    if (hands[p].hands.size() != ref.hands[p].size()) return;
  }
  CHECK(!ref.nodes.empty());
  if (ref.nodes.empty()) return;

  // 1. pfs's final profile evaluated by us (both terminal modes, and cpu).
  for (int mode = 0; mode < 3; ++mode) {
    std::unique_ptr<Solver> s;
    if (mode < 2) {
      RefSolverOptions o;
      o.f64_terminals = mode == 1;
      s = std::make_unique<RefSolver>(tree, ref.board, hands, o);
    } else {
      s = std::make_unique<CpuSolver>(tree, ref.board, hands, cpu_opts(false));
    }
    if (!load_pfs_profile(ref, *s)) return;
    const double e = s->exploitability();
    const RootValues rv = s->root_values();
    double ev_diff = 0;
    for (int p = 0; p < 2; ++p) ev_diff = std::max(ev_diff, max_abs_diff(rv.ev[p], ref.hand_ev[p]));
    const char* name = mode == 0 ? "ref f32" : mode == 1 ? "ref f64" : "cpu";
    std::printf(
        "    %s pfs profile, %s: exploitability %.7f vs pfs %.7f | game value oop %.6f vs %.6f, ip %.6f vs "
        "%.6f | max hand ev diff %.2e\n",
        spot.c_str(), name, e, ref.exploitability, rv.game_value[0], ref.ev[0], rv.game_value[1], ref.ev[1],
        ev_diff);
    CHECK_NEAR(e, ref.exploitability, (mode == 1 ? 1e-5 : 1e-4) * std::max(ref.exploitability, 1e-3 * pot));
    for (int p = 0; p < 2; ++p) CHECK_NEAR(rv.game_value[p], ref.ev[p], 1e-5 * pot);
    CHECK(ev_diff < 1e-5 * pot);
  }

  // 2. Our own solve with pfs's rounding is pfs's computation: every trace point bit-identical in pfs's f32
  //    exploitability formula, and every strategy at every node bit-identical at the end.
  {
    RefSolverOptions o;
    o.f64_terminals = true;
    RefSolver s(tree, ref.board, hands, o);
    int done = 0, mismatches = 0;
    float worst = 0;
    for (const auto& [it, expl] : ref.trace) {
      s.iterate(it - done);
      done = it;
      const float e = pfs_f32_exploitability(s);
      if (e != float(expl)) ++mismatches;
      worst = std::max(worst, std::fabs(e - float(expl)));
    }
    s.iterate(ref.iterations - done);
    const float e = pfs_f32_exploitability(s);
    const double sd = max_strategy_diff(ref, s);
    std::printf(
        "    %s own solve, f64 terminals: %zu trace points, %d differ (max %.2e) | final exploitability %.9g "
        "vs "
        "%.9g | max strategy diff %.2e\n",
        spot.c_str(), ref.trace.size(), mismatches, double(worst), double(e), ref.exploitability, sd);
    CHECK_EQ(mismatches, 0);
    CHECK(e == float(ref.exploitability));
    CHECK(sd == 0.0);
  }

  // 3. f32 kernels (ref and cpu): same convergence and values.
  for (const bool cpu : {false, true}) {
    std::unique_ptr<Solver> s;
    if (cpu)
      s = std::make_unique<CpuSolver>(tree, ref.board, hands, cpu_opts(false));
    else
      s = std::make_unique<RefSolver>(tree, ref.board, hands);
    s->iterate(ref.iterations);
    const double e = s->exploitability();
    const RootValues rv = s->root_values();
    std::printf("    %s own solve, %s f32: exploitability %.5f vs pfs %.5f | game value oop %.4f vs %.4f\n",
                spot.c_str(), cpu ? "cpu" : "ref", e, ref.exploitability, rv.game_value[0], ref.ev[0]);
    CHECK(e < 3.0 * ref.exploitability + 1e-4 * pot);
    for (int p = 0; p < 2; ++p)
      CHECK_NEAR(rv.game_value[p], ref.ev[p], std::max(4 * ref.exploitability, 1e-4 * pot));
  }
}

}  // namespace

TEST(rake_ref_matches_pfs_R1_river) { check_raked_ref("R1"); }

TEST(rake_ref_matches_pfs_R2_turn) { check_raked_ref("R2"); }
