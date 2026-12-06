// Rake (E15, docs/design/rake.md) in the hybrid backend: the GPU river kernel's raked showdowns against
// CpuSolver (same iterates to f32 rounding after one iteration, same converged values), reproducibility (the
// raked showdown reads another hand's reach row, so it must never run in place), and the raked
// postflop-solver turn reference R2.
#import <Metal/Metal.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <tuple>

#include "gpusolver/pfs_ref.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::test;

namespace {

HybridSolverOptions rk_hyb_opts(bool iso, double fraction = 0.5, int threads = 4, int lanes = 0,
                                int gpu_threads = 0) {
  HybridSolverOptions o;
  o.use_isomorphism = iso;
  o.num_threads = threads;
  o.gpu_fraction = fraction;
  o.gpu_lanes = lanes;
  o.gpu_threads = gpu_threads;
  return o;
}
CpuSolverOptions rk_cpu_opts(bool iso, int threads = 4) {
  CpuSolverOptions o;
  o.use_isomorphism = iso;
  o.num_threads = threads;
  return o;
}

TreeConfig raked(TreeConfig c, double rate, double cap) {
  c.rake_rate = rate;
  c.rake_cap = cap;
  return c;
}

TreeConfig rk_turn_config() {  // river raises: several showdowns per river subtree
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 400;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", "3x"));
  return c;
}
TreeConfig rk_flop_config() {
  TreeConfig c;
  c.initial_street = Street::kFlop;
  c.starting_pot = 60;
  c.effective_stack = 300;
  c.set_sizes(Street::kFlop, BetSizeOptions::parse("50%", ""));
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "3x"));
  return c;
}
constexpr const char* kRkOop = "AA,KK,AK,KQs,T9s,A5s,87s,65s:0.5";
constexpr const char* kRkIp = "QQ-99,AQ,KJs,76s,A5s,JTs";
constexpr const char* kRkWideOop =
    "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+";
constexpr const char* kRkWideIp =
    "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s";

bool same_arrays(const Solver& s, const Arena& a, const Arena& b) {
  const TreeLayout& L = s.layout();
  for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
    if (std::memcmp(a.at<std::byte>(L.region_offset(k)), b.at<std::byte>(L.region_offset(k)),
                    L.region_bytes(k)))
      return false;
  return true;
}

}  // namespace

TEST(rake_hybrid_first_iteration_matches_cpu) {
  // OOP's first traversal starts from zero regrets, so after iteration 1 OOP's regrets and cumulative
  // strategy agree with CpuSolver's to f32 rounding on every spot (as in
  // solver_hybrid_first_iterations_match_cpu); the exploitability (raked definition) agrees closely after
  // iterations 1 and 2.
  struct Spot {
    TreeConfig cfg;
    const char* board;
  };
  const Spot spots[] = {
      {raked(rk_turn_config(), 0.05, 15), "Ks7s2s5h"},
      {raked(rk_flop_config(), 0.05, std::numeric_limits<double>::infinity()), "QsJh2d"},
  };
  struct Gpu {
    double fraction;
    int lanes, threads;
  };
  const Gpu gpus[] = {{0.5, 2, 512}, {1.0, 4, 128}, {0.3, 1, 64}, {0.6, 4, 256}};
  int case_no = 0;
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const double pot = sp.cfg.starting_pot;
    for (const bool iso : {false, true}) {
      const Gpu& g = gpus[size_t(case_no++) % 4];
      CpuSolver cpu(tree, board, hands_for(kRkOop, kRkIp, board), rk_cpu_opts(iso));
      HybridSolver hyb(tree, board, hands_for(kRkOop, kRkIp, board),
                       rk_hyb_opts(iso, g.fraction, 4, g.lanes, g.threads));
      CHECK(hyb.gpu_enabled());
      cpu.iterate(1);
      hyb.iterate(1);
      // OOP's arrays only (see above).
      double dr = 0, dc = 0;
      {
        const TreeLayout& L = cpu.layout();
        double sr = 0, sc = 0;
        for (const NodeRef r : cpu.decision_instances()) {
          const TreeNode& n = cpu.tree().node(r.node);
          if (n.player != 0) continue;
          const size_t st = size_t(L.strategy_stride(0));
          for (const auto [kind, d, s] :
               {std::tuple{ArrayKind::kRegret, &dr, &sr}, std::tuple{ArrayKind::kCumStrategy, &dc, &sc}}) {
            const float* x = hyb.arena().at<float>(L.offset(kind, r.node, r.board));
            const float* y = cpu.arena().at<float>(L.offset(kind, r.node, r.board));
            for (int k = 0; k < n.num_children; ++k)
              for (int i = 0; i < cpu.num_hands(0); ++i) {
                *d = std::max(*d, std::fabs(double(x[k * st + i]) - double(y[k * st + i])));
                *s = std::max(*s, std::fabs(double(y[k * st + i])));
              }
          }
        }
        dr /= std::max(sr, 1e-30);
        dc /= std::max(sc, 1e-30);
      }
      const double ec = cpu.exploitability(), eh = hyb.exploitability();
      cpu.iterate(1);
      hyb.iterate(1);
      const double ec2 = cpu.exploitability(), eh2 = hyb.exploitability();
      std::printf("    %s iso=%d raked, gpu %.0f%% (L%d, %d thr): it 1 OOP rel diff regrets %.2e, cum %.2e | "
                  "expl %.6f "
                  "vs %.6f | it 2 %.6f vs %.6f\n",
                  sp.board, int(iso), 100 * hyb.gpu_fraction(), g.lanes, g.threads, dr, dc, eh, ec, eh2, ec2);
      CHECK(dr < 1e-4);
      CHECK(dc < 1e-4);
      CHECK_NEAR(eh, ec, 1e-4 * std::max(ec, 1e-3 * pot));
      CHECK_NEAR(eh2, ec2, 1e-2 * ec2);
    }
  }
}

TEST(rake_hybrid_reproducible_and_converges_like_cpu) {
  // Wide ranges on an S2-like turn spot with rake: three solves bitwise identical (the raked showdown reads
  // the same combo's reach from another thread's entry; any in-place race shows up here), independent of the
  // CPU thread count; and the converged values match CpuSolver's.
  const auto board = cards("QsJh2h8d");
  TreeConfig cfg;
  cfg.initial_street = Street::kTurn;
  cfg.starting_pot = 120;
  cfg.effective_stack = 940;
  cfg.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  cfg.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "3x"));
  cfg = raked(cfg, 0.05, 30);
  const ActionTree tree(cfg);
  const auto hands = hands_for(kRkWideOop, kRkWideIp, board);
  HybridSolver a(tree, board, hands, rk_hyb_opts(false, 0.5, 0));
  CHECK(a.gpu_enabled());
  a.iterate(10);
  for (const int threads : {0, 3}) {
    HybridSolver b(tree, board, hands, rk_hyb_opts(false, 0.5, threads));
    b.iterate(10);
    CHECK(same_arrays(a, a.arena(), b.arena()));
  }
  const auto tb = cards("Ks7s2s5h");
  const ActionTree small(raked(rk_turn_config(), 0.05, 15));
  const auto sh = hands_for(kRkOop, kRkIp, tb);
  CpuSolver c(small, tb, sh, rk_cpu_opts(true));
  HybridSolver h(small, tb, sh, rk_hyb_opts(true, 0.5));
  c.iterate(400);
  h.iterate(400);
  const RootValues rc = c.root_values(), rh = h.root_values();
  const double pot = small.config().starting_pot;
  std::printf(
      "    raked 400 it: exploitability hybrid %.4f%% vs cpu %.4f%% pot, game values %.4f / %.4f vs %.4f / "
      "%.4f\n",
      h.exploitability_pct(), c.exploitability_pct(), rh.game_value[0], rh.game_value[1], rc.game_value[0],
      rc.game_value[1]);
  CHECK(h.exploitability_pct() < 0.5);
  for (int p = 0; p < 2; ++p) CHECK_NEAR(rh.game_value[p], rc.game_value[p], 0.005 * pot);
  // The expected rake (-(cur0 + cur1)) and the per-hand root EVs are far more sensitive to a GPU kernel that
  // mishandles the rake term than the game values above: compare them tightly.
  const auto cc = c.current_values(), ch = h.current_values();
  const double rake_c = -(cc[0] + cc[1]), rake_h = -(ch[0] + ch[1]);
  double ev_diff = 0;
  for (int p = 0; p < 2; ++p)
    for (size_t i = 0; i < rc.ev[p].size(); ++i) ev_diff = std::max(ev_diff, std::abs(double(rh.ev[p][i]) - rc.ev[p][i]));
  std::printf("    raked 400 it: expected rake hybrid %.6f vs cpu %.6f; max per-hand root EV diff %.3e chips\n", rake_h,
              rake_c, ev_diff);
  CHECK(rake_c > 0);
  CHECK_NEAR(rake_h, rake_c, 1e-4 * rake_c);  // measured 1e-5 relative
  CHECK(ev_diff < 3e-3 * pot);  // measured 7e-4 pot (low-reach hands)
}

TEST(rake_hybrid_matches_pfs_R2_turn) {
  const std::string path = find_ref("R2");
  if (path.empty()) {
    std::printf("    NOTE: R2.pfsref not found; skipped\n");
    return;
  }
  const PfsRef ref = read_pfsref(path, false);
  const TreeConfig cfg = ref.tree_config();
  CHECK(cfg.raked());
  const double pot = cfg.starting_pot;
  const ActionTree tree(cfg);
  std::array<PrivateHands, 2> hands;
  for (int p = 0; p < 2; ++p) hands[p] = private_hands(Range::parse(ref.range[p]), mask_of(ref.board));
  HybridSolver s(tree, ref.board, hands, rk_hyb_opts(false, 0.5, 0));
  CHECK(s.gpu_enabled());
  const TraceResult t = follow_trace(ref, s, pot, ref.iterations);
  const RootValues rv = s.root_values();
  std::printf(
      "    R2 hybrid raked solve (%d it): exploitability %.5f vs pfs %.5f, first trace point diff %.2e, game "
      "values %.4f / %.4f vs pfs %.4f / %.4f\n",
      t.iterations, t.expl, t.ref_expl, t.first_rel, rv.game_value[0], rv.game_value[1], ref.ev[0],
      ref.ev[1]);
  if (!ref.trace.empty() && ref.trace.front().first <= 10) CHECK(t.first_rel < 2e-2);
  CHECK(t.expl < 3.0 * t.ref_expl + 1e-4 * pot);
  for (int p = 0; p < 2; ++p)
    CHECK_NEAR(rv.game_value[p], ref.ev[p], std::max(4 * ref.exploitability, 1e-4 * pot));
}
