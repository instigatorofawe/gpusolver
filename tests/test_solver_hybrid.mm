// hybrid (M6): HybridSolver against CpuSolver (same iterates to f32 rounding, same evaluation), postflop-solver
// references, isomorphism, determinism, fallbacks and resource reuse.
#import <Metal/Metal.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "alloc_counter.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/pfs_ref.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

using gs::test::g_allocs;
using gs::test::g_count_allocs;

using namespace gs;
using namespace gs::test;

namespace {

HybridSolverOptions hyb_opts(bool iso, double fraction = 0.5, int threads = 4, int lanes = 0, int gpu_threads = 0,
                             int tg = 0, int parts = 0) {
  HybridSolverOptions o;
  o.use_isomorphism = iso;
  o.num_threads = threads;
  o.gpu_fraction = fraction;
  o.gpu_lanes = lanes;
  o.gpu_threads = gpu_threads;
  o.gpu_threadgroups = tg;
  o.gpu_parts = parts;
  return o;
}
CpuSolverOptions cpu_opts(bool iso, int threads = 4) {
  CpuSolverOptions o;
  o.use_isomorphism = iso;
  o.num_threads = threads;
  return o;
}

TreeConfig turn_config() {  // as test_solver_cpu.cpp: river raises too
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 400;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", "3x"));
  return c;
}
// Flop spot with bets and raises on every street (deeper river subtrees, more terminals per subtree).
TreeConfig flop_config() {
  TreeConfig c;
  c.initial_street = Street::kFlop;
  c.starting_pot = 60;
  c.effective_stack = 300;
  c.set_sizes(Street::kFlop, BetSizeOptions::parse("50%", ""));
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "3x"));
  return c;
}
constexpr const char* kTurnOop = "AA,KK,AK,KQs,T9s,A5s,87s,65s:0.5";
constexpr const char* kTurnIp = "QQ-99,AQ,KJs,76s,A5s,JTs";
constexpr const char* kWideOop = "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+";
constexpr const char* kWideIp = "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s";

// Largest |a - b| / max |b| over the regrets or cumulative strategies of two solvers with the same layout
// (nodes of `player` only if it is 0 or 1).
double max_rel_diff(const Arena& a, const Arena& b, const Solver& s, ArrayKind kind, int player = -1) {
  const TreeLayout& L = s.layout();
  double diff = 0, scale = 0;
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& n = s.tree().node(r.node);
    if (player >= 0 && n.player != player) continue;
    const int nh = s.num_hands(n.player);
    const float* x = a.at<float>(L.offset(kind, r.node, r.board));
    const float* y = b.at<float>(L.offset(kind, r.node, r.board));
    const size_t st = size_t(L.strategy_stride(n.player));
    for (int k = 0; k < n.num_children; ++k)
      for (int i = 0; i < nh; ++i) {
        diff = std::max(diff, std::fabs(double(x[k * st + i]) - double(y[k * st + i])));
        scale = std::max(scale, std::fabs(double(y[k * st + i])));
      }
  }
  return scale > 0 ? diff / scale : diff;
}

double max_ev_diff(const RootValues& a, const RootValues& b) {
  double m = 0;
  for (int p = 0; p < 2; ++p) m = std::max(m, max_abs_diff(a.ev[p], b.ev[p]));
  return m;
}

// Regrets and cumulative strategies only (the scratch rows of the upper streets are rewritten every traversal).
bool same_strategy_arrays(const Solver& s, const Arena& a, const Arena& b) {
  const TreeLayout& L = s.layout();
  for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
    if (std::memcmp(a.at<std::byte>(L.region_offset(k)), b.at<std::byte>(L.region_offset(k)), L.region_bytes(k)))
      return false;
  return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// Same iterates and evaluation as CpuSolver
// ---------------------------------------------------------------------------

TEST(solver_hybrid_first_iterations_match_cpu) {
  // The GPU runs CpuSolver's node arithmetic operation for operation (IEEE, no contraction); its terminal
  // scans sum in a different order, so values agree to f32 rounding. As for cpu vs ref (test_solver_cpu.cpp),
  // regrets that are 0 in exact arithmetic (ties: hands that win / lose the same with every action) can get
  // either sign by rounding, and regret matching jumps there. OOP's first traversal starts from all-zero
  // regrets, so OOP's arrays after iteration 1 agree to 1e-4 relative on every spot; IP's traversal sees
  // OOP's rounded regrets, so IP's arrays agree to 1e-4 only on spots without such ties within iteration 1
  // (`all_exact`). The deep flop spot (all-ins on every river line) has them: there cpu vs ref differs by
  // ~2e-3 just the same, and later iterations are compared through the exploitability.
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    bool all_exact;
    double it2_tol;  // relative, exploitability after iteration 2
  };
  const Spot spots[] = {
      {turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, true, 1e-4},
      {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp, true, 1e-4},
      {flop_config(), "QsJh2d", kTurnOop, kTurnIp, false, 1e-2},
      {turn_config(), "QsJh2h8d", kWideOop, kWideIp, true, 1e-4},
  };
  struct Gpu {
    double fraction;
    int lanes, threads;
  };
  const Gpu gpus[] = {{0.5, 2, 512}, {1.0, 4, 128}, {0.3, 1, 64}};
  int case_no = 0;
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const double pot = sp.cfg.starting_pot;
    for (const bool iso : {false, true}) {
      const Gpu& g = gpus[size_t(case_no++) % 3];
      CpuSolver cpu(tree, board, hands_for(sp.oop, sp.ip, board), cpu_opts(iso));
      HybridSolver hyb(tree, board, hands_for(sp.oop, sp.ip, board), hyb_opts(iso, g.fraction, 4, g.lanes, g.threads));
      CHECK(hyb.gpu_enabled());
      cpu.iterate(1);
      hyb.iterate(1);
      const int pl = sp.all_exact ? -1 : 0;
      const double dr = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kRegret, pl);
      const double dc = max_rel_diff(hyb.arena(), cpu.arena(), cpu, ArrayKind::kCumStrategy, pl);
      const double ec = cpu.exploitability(), eh = hyb.exploitability();
      std::printf("    %s iso=%d gpu %.0f%% (L%d, %d thr): it 1 max rel diff (%s) regrets %.2e, cum %.2e | expl %.6f vs "
                  "%.6f",
                  sp.board, int(iso), 100 * hyb.gpu_fraction(), g.lanes, g.threads, sp.all_exact ? "all" : "OOP", dr,
                  dc, eh, ec);
      CHECK(dr < 1e-4);
      CHECK(dc < 1e-4);
      CHECK_NEAR(eh, ec, 1e-4 * std::max(ec, 1e-3 * pot));
      CHECK(max_ev_diff(hyb.root_values(), cpu.root_values()) < 1e-4 * pot);
      cpu.iterate(1);
      hyb.iterate(1);
      const double ec2 = cpu.exploitability(), eh2 = hyb.exploitability();
      std::printf(" | it 2 expl %.6f vs %.6f\n", eh2, ec2);
      CHECK_NEAR(eh2, ec2, sp.it2_tol * ec2);
    }
  }
}

TEST(solver_hybrid_fixed_profile_equals_cpu) {
  // Evaluation runs CpuSolver's code: for the same profile, best response and root values are identical.
  const auto board = cards("QsJh2d");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  CpuSolver c(tree, board, hands, cpu_opts(false));
  HybridSolver h(tree, board, hands, hyb_opts(false));
  load_pseudo_random_profile(c, 5);
  load_pseudo_random_profile(h, 5);
  const auto bc = c.best_response_values(), bh = h.best_response_values();
  CHECK(bc[0] == bh[0] && bc[1] == bh[1]);
  const RootValues rc = c.root_values(), rh = h.root_values();
  for (int p = 0; p < 2; ++p) {
    CHECK(rc.ev[p] == rh.ev[p]);
    CHECK(rc.game_value[p] == rh.game_value[p]);
  }
  // And the brute-force evaluator agrees (small spot).
  const auto fb = cards("QsJh2h");
  const ActionTree ft(brute_flop_config());
  const auto fh = hands_for(kBruteFlopOop, kBruteFlopIp, fb);
  HybridSolver s(ft, fb, fh, hyb_opts(false));
  load_pseudo_random_profile(s, 11);
  BruteForce bf(ft, fb, fh);
  bf.use_profile_of(s);
  check_against_brute_force(s, bf, "hybrid flop random profile");
}

TEST(solver_hybrid_converged_values_match_cpu) {
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(turn_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const double pot = tree.config().starting_pot;
  CpuSolver c(tree, board, hands, cpu_opts(true));
  HybridSolver h(tree, board, hands, hyb_opts(true, 0.5));
  c.iterate(400);
  h.iterate(400);
  const double ec = c.exploitability_pct(), eh = h.exploitability_pct();
  const RootValues rc = c.root_values(), rh = h.root_values();
  std::printf("    400 it: exploitability hybrid %.4f%% vs cpu %.4f%% pot, game value oop %.4f vs %.4f\n", eh, ec,
              rh.game_value[0], rc.game_value[0]);
  CHECK(eh < 0.5 && ec < 0.5);
  for (int p = 0; p < 2; ++p) CHECK_NEAR(rh.game_value[p], rc.game_value[p], 0.005 * pot);
}

// ---------------------------------------------------------------------------
// Determinism, isomorphism, fallbacks, resources
// ---------------------------------------------------------------------------

TEST(solver_hybrid_deterministic) {
  // Which boards run on the GPU depends only on gpu_fraction; each item is computed by one threadgroup with a
  // fixed order; the CPU sums in a fixed order. So neither the CPU thread count nor the GPU threadgroup count
  // or command-buffer split changes a bit.
  const auto board = cards("QsJh2h");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  HybridSolver a(tree, board, hands, hyb_opts(true, 0.5, 1, 2, 256, 64, 4));
  HybridSolver b(tree, board, hands, hyb_opts(true, 0.5, 12, 2, 256, 7, 1));
  HybridSolver c(tree, board, hands, hyb_opts(true, 0.5, 5, 2, 256, 200, 9));
  // The default kernel shape (automatic lanes, threads per threadgroup, threadgroups, parts; all cores).
  HybridSolver d(tree, board, hands, hyb_opts(true, 0.5, 0));
  HybridSolver e(tree, board, hands, hyb_opts(true, 0.5, 3));
  for (HybridSolver* s : {&a, &b, &c, &d, &e}) s->iterate(10);
  CHECK(same_strategy_arrays(a, a.arena(), b.arena()));
  CHECK(same_strategy_arrays(a, a.arena(), c.arena()));
  CHECK(same_strategy_arrays(d, d.arena(), e.arena()));
  CHECK(a.exploitability() == b.exploitability());
  CHECK(d.exploitability() == e.exploitability());
}

TEST(solver_hybrid_reproducible_wide_ranges) {
  // The same configuration solved three times gives bitwise identical regrets and cumulative strategies: wide
  // ranges (many hands per GPU thread, so threads of a threadgroup drift apart) on an S2-like turn spot, with
  // the default GPU options and all cores. Catches cross-thread races in the GPU kernel (e.g. the fold step
  // reading another hand's reach row while bottom-up already overwrites it with a cfv).
  const auto board = cards("QsJh2h8d");
  TreeConfig cfg;
  cfg.initial_street = Street::kTurn;
  cfg.starting_pot = 120;
  cfg.effective_stack = 940;
  cfg.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  cfg.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "3x"));
  const ActionTree tree(cfg);
  const auto hands = hands_for(kWideOop, kWideIp, board);
  HybridSolver a(tree, board, hands, hyb_opts(false, 0.5, 0));
  CHECK(a.gpu_enabled());
  a.iterate(10);
  for (int rep = 0; rep < 2; ++rep) {
    HybridSolver b(tree, board, hands, hyb_opts(false, 0.5, 0));
    b.iterate(10);
    CHECK(same_strategy_arrays(a, a.arena(), b.arena()));
  }
}

TEST(solver_hybrid_isomorphism_equivalence) {
  // An iso hybrid solve's profile copied into a solver without isomorphism evaluates identically, and iso and
  // full hybrid solves converge alike.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const double pot = tree.config().starting_pot;
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  HybridSolver a(tree, board, hands, hyb_opts(true));
  HybridSolver f(tree, board, hands, hyb_opts(false));
  CHECK(a.layout().num_boards(Street::kRiver) < f.layout().num_boards(Street::kRiver));
  a.iterate(30);
  CpuSolver g(tree, board, hands, cpu_opts(false));
  copy_strategy_from_iso(a, g);
  const double ea = a.exploitability(), eg = g.exploitability();
  std::printf("    iso solve: exploitability %.7f vs copied into full %.7f\n", ea, eg);
  CHECK(ea > 0);
  CHECK_NEAR(ea, eg, 1e-6 * pot);
  f.iterate(300);
  a.iterate(270);
  const RootValues ra = a.root_values(), rf = f.root_values();
  std::printf("    300 it: exploitability iso %.4f%% vs full %.4f%%, game value %.4f vs %.4f\n", a.exploitability_pct(),
              f.exploitability_pct(), ra.game_value[0], rf.game_value[0]);
  for (int p = 0; p < 2; ++p) CHECK_NEAR(ra.game_value[p], rf.game_value[p], 0.005 * pot);
}

TEST(solver_hybrid_falls_back_to_cpu) {
  // River root (no turn boards to split) and a fraction that rounds to no board: CPU-only, CpuSolver's results.
  {
    const auto board = cards("QsJh2h8d3c");
    const ActionTree tree(river_config(100, 300, "50%,a", "60%"));
    HybridSolver h(tree, board, hands_for(kTurnOop, kTurnIp, board), hyb_opts(false, 0.5));
    CpuSolver c(tree, board, hands_for(kTurnOop, kTurnIp, board), cpu_opts(false));
    CHECK(!h.gpu_enabled());
    h.iterate(20);
    c.iterate(20);
    CHECK(same_strategy_arrays(c, c.arena(), h.arena()));
  }
  {
    const auto board = cards("Ks7s2s5h");
    const ActionTree tree(turn_config());
    HybridSolver h(tree, board, hands_for(kTurnOop, kTurnIp, board), hyb_opts(false, 0.0));
    CpuSolver c(tree, board, hands_for(kTurnOop, kTurnIp, board), cpu_opts(false));
    CHECK(!h.gpu_enabled());
    h.iterate(5);
    c.iterate(5);
    CHECK(same_strategy_arrays(c, c.arena(), h.arena()));
  }
}

TEST(solver_hybrid_iterate_reuses_resources) {
  // After a warm-up iteration: no heap allocation on our side and no growth of the device's allocations
  // (only command buffers and encoders are created per traversal). Metal's driver allocates a few blocks
  // with operator new per command buffer (command buffer init, resource binding at dispatch), which the test
  // binary's counter sees; so iterate with 1 and with 4 command buffers per traversal: the count must be the
  // same per command buffer, i.e. nothing is allocated per traversal, task or item.
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  const auto board = cards("QsJh2d");
  const ActionTree tree(flop_config());
  for (const bool iso : {false, true}) {
    long per_cb[2] = {-1, -1};
    for (const int parts : {1, 4}) {
      HybridSolver h(tree, board, hands_for(kTurnOop, kTurnIp, board), hyb_opts(iso, 0.5, 4, 0, 0, 0, parts));
      CHECK(h.gpu_enabled());
      h.iterate(1);
      h.exploitability();
      h.reset_stats();
      const NSUInteger before = dev.currentAllocatedSize;
      g_allocs = 0;
      g_count_allocs = true;
      h.iterate(5);
      g_count_allocs = false;
      const NSUInteger after = dev.currentAllocatedSize;
      const long allocs = g_allocs.load();
      const HybridStats st = h.stats();
      CHECK_EQ(st.traversals, 10);
      CHECK_EQ(st.command_buffers, 10 * int64_t(parts));
      CHECK(after <= before);
      CHECK_EQ(allocs % long(st.command_buffers), 0L);
      per_cb[parts == 4] = allocs / long(st.command_buffers);
      std::printf("    iso=%d parts=%d: %lld command buffers for %lld traversals, %ld operator-new calls (driver), "
                  "device allocations %lu -> %lu bytes\n",
                  int(iso), parts, (long long)st.command_buffers, (long long)st.traversals, allocs,
                  (unsigned long)before, (unsigned long)after);
    }
    CHECK_EQ(per_cb[0], per_cb[1]);
    CHECK(per_cb[0] <= 8);
  }
}

// ---------------------------------------------------------------------------
// postflop-solver references
// ---------------------------------------------------------------------------

namespace {

void check_hybrid_against_pfs(const std::string& spot, int max_iters, bool expect_gpu) {
  const std::string path = find_ref(spot);
  if (path.empty()) {
    std::printf("    NOTE: %s.pfsref not found; skipped\n", spot.c_str());
    return;
  }
  const PfsRef ref = read_pfsref(path);
  const TreeConfig cfg = ref.tree_config();
  const double pot = cfg.starting_pot;
  const ActionTree tree(cfg);
  std::array<PrivateHands, 2> hands;
  for (int p = 0; p < 2; ++p) hands[p] = private_hands(Range::parse(ref.range[p]), mask_of(ref.board));
  HybridSolver s(tree, ref.board, hands, hyb_opts(false, 0.5, 0));
  CHECK_EQ(s.gpu_enabled(), expect_gpu);
  const TraceResult t = follow_trace(ref, s, pot, max_iters);
  const RootValues rv = s.root_values();
  std::printf("    %s hybrid (gpu %d) solve (%d of %d it): exploitability %.5f vs %.5f, first trace point diff %.2e, "
              "game value %.4f vs pfs %.4f\n",
              spot.c_str(), int(s.gpu_enabled()), t.iterations, ref.iterations, t.expl, t.ref_expl, t.first_rel,
              rv.game_value[0], ref.ev[0]);
  if (!ref.trace.empty() && ref.trace.front().first <= 10) CHECK(t.first_rel < 2e-2);
  CHECK(t.expl < 2.0 * t.ref_expl && t.ref_expl < 2.0 * t.expl);
  if (t.complete)
    for (int p = 0; p < 2; ++p) CHECK_NEAR(rv.game_value[p], ref.ev[p], 0.005 * pot);
}

}  // namespace

TEST(solver_hybrid_matches_pfs_S1_river) { check_hybrid_against_pfs("S1", 4000, false); }

TEST(solver_hybrid_matches_pfs_S2_turn) { check_hybrid_against_pfs("S2", 1000, true); }
