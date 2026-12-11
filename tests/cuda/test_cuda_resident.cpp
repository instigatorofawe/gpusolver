// ResidentSolver (docs/design/eng_gpu_resident.md): the device-resident engine against the CUDA hybrid with every
// river board on the device (bitwise: same kernels, same upper-street arithmetic and f64 order), against CpuSolver
// (the hybrid suite's tolerances: tests/hybrid_suite.hpp), graph replay against direct launches, determinism,
// refusals and the fits-in-VRAM check. Every solver gets a 1 GiB device budget.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <vector>

#include "cuda/cuda_device.hpp"
#include "cuda/resident_solver.hpp"
#include "cuda_test_util.hpp"
#include "hybrid_suite.hpp"

using namespace gs;
using namespace gs::test;
using namespace gs::test::hybrid_suite;
using cuda::ResidentSolver;
using cuda::ResidentSolverOptions;
using CudaHybrid = hybrid::HybridSolver<cuda::CudaDevice>;

namespace {

constexpr size_t kTestBudget = size_t(1) << 30;

ResidentSolverOptions res_opts(const HybridSolverOptions& o, bool graph = true) {
  ResidentSolverOptions r;
  r.use_isomorphism = o.use_isomorphism;
  r.dcfr = o.dcfr;
  r.gpu_threads = o.gpu_threads;
  r.gpu_lanes = o.gpu_lanes;
  r.gpu_blocks = o.gpu_threadgroups;
  r.cuda_graph = graph;
  r.gpu_memory_budget = kTestBudget;
  return r;
}

// The hybrid suite's factory: HybridSolverOptions mapped onto the resident engine (gpu_fraction, CPU threads and
// parts have no meaning there; threadgroups are its persistent river blocks).
struct MakeResident {
  bool graph = true;
  std::unique_ptr<ResidentSolver> operator()(const ActionTree& tree, const std::vector<Card>& board,
                                             const std::array<PrivateHands, 2>& hands, const HybridSolverOptions& o) const {
    auto r = std::make_unique<ResidentSolver>(tree, board, hands, res_opts(o, graph));
    CHECK(r->gpu_buffer_bytes() <= kTestBudget);
    return r;
  }
};

bool same_root_values(const RootValues& a, const RootValues& b) {
  for (int p = 0; p < 2; ++p)
    if (a.ev[p] != b.ev[p] || a.game_value[p] != b.game_value[p]) return false;
  return true;
}

struct ResCase {
  const char* name;
  TreeConfig cfg;
  const char* board;
  const char* oop;
  const char* ip;
  bool iso;
  int lanes, threads;
};

std::vector<ResCase> cases() {
  return {
      {"turn narrow", turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, false, 4, 256},
      {"turn narrow iso", turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, true, 2, 128},
      {"deep turn wide (S2-like)", deep_turn_config(), "QsJh2h8d", kWideOop, kWideIp, false, 0, 0},
      {"turn raked", raked(turn_config(), 0.05, 15), "Ks7s2s5h", kTurnOop, kTurnIp, true, 4, 256},
      {"flop", flop_config(), "QsJh2d", kTurnOop, kTurnIp, false, 4, 256},
      {"flop iso", flop_config(), "QsJh2h", kTurnOop, kTurnIp, true, 1, 512},
  };
}

}  // namespace

// ---------------------------------------------------------------------------
// Bitwise: the CUDA hybrid at gpu_fraction 1 runs the same river kernel on every board, CpuEngine's upper streets
// and the same f64 sums (one slot per turn, boards in order), so the two solvers agree bit for bit in training
// and in device evaluation.
// ---------------------------------------------------------------------------

TEST(cuda_resident_equals_hybrid_at_fraction_1) {
  for (const ResCase& c : cases()) {
    const auto board = cards(c.board);
    const ActionTree tree(c.cfg);
    const auto hands = hands_for(c.oop, c.ip, board);
    HybridSolverOptions ho = hyb_opts(c.iso, 1.0, 4, c.lanes, c.threads);
    ho.gpu_memory_budget = kTestBudget;
    CudaHybrid h(tree, board, hands, ho);
    ResidentSolver r(tree, board, hands, res_opts(ho));
    CHECK(h.gpu_fraction() == 1.0);
    CHECK_EQ(r.gpu_lanes(), h.gpu_lanes());
    for (const int n : {1, 2, 7}) {
      h.iterate(n);
      r.iterate(n);
      const bool arrays = same_strategy_arrays(r, r.arena(), h.arena());
      const double eh = h.exploitability(), er = r.exploitability();
      const bool rv = same_root_values(r.root_values(), h.root_values());
      std::printf("    %-26s it %2u: arrays %s, exploitability %.9g vs hybrid %.9g, root values %s\n", c.name,
                  r.iterations(), arrays ? "equal" : "DIFFER", er, eh, rv ? "equal" : "DIFFER");
      CHECK(arrays);
      CHECK(er == eh);
      CHECK(rv);
    }
    const auto ch = h.current_values(), cr = r.current_values();
    CHECK(ch[0] == cr[0] && ch[1] == cr[1]);
    // Values under the average profile at every flop / turn instance (one evaluation traversal).
    std::vector<std::vector<float>> vh, vr;
    h.average_cfv(0, [&](NodeRef, const float* v) { vh.emplace_back(v, v + h.num_hands(0)); });
    r.average_cfv(0, [&](NodeRef, const float* v) { vr.emplace_back(v, v + r.num_hands(0)); });
    CHECK(vh == vr);
  }
}

// ---------------------------------------------------------------------------
// Against CpuSolver: the hybrid suite with the resident engine (same tolerances as every device)
// ---------------------------------------------------------------------------

TEST(cuda_resident_first_iterations_match_cpu) { first_iterations_match_cpu<ResidentSolver>(MakeResident{}); }
TEST(cuda_resident_converged_values_match_cpu) { converged_values_match_cpu<ResidentSolver>(MakeResident{}); }
TEST(cuda_resident_deterministic) { deterministic<ResidentSolver>(MakeResident{}); }
TEST(cuda_resident_reproducible_wide_ranges) { reproducible_wide_ranges<ResidentSolver>(MakeResident{}); }
TEST(cuda_resident_isomorphism_equivalence) { isomorphism_equivalence<ResidentSolver>(MakeResident{}); }
TEST(cuda_resident_matches_pfs_S2_turn) { matches_pfs<ResidentSolver>("S2", 1000, true, MakeResident{}); }
TEST(cuda_resident_rake_first_iteration_matches_cpu) {
  rake_first_iteration_matches_cpu<ResidentSolver>(MakeResident{});
}
TEST(cuda_resident_rake_reproducible_and_converges_like_cpu) {
  rake_reproducible_and_converges_like_cpu<ResidentSolver>(MakeResident{});
}
TEST(cuda_resident_rake_matches_pfs_R2_turn) { rake_matches_pfs_R2<ResidentSolver>(MakeResident{}); }

TEST(cuda_resident_convergence_curve_matches_cpu) {
  // The exploitability curve of a resident solve follows CpuSolver's. The trajectories differ only by the river
  // terminal sums' last bits, but regret matching amplifies them where hands tie (first_iterations_match_cpu),
  // so the bound is per spot (measured worst on the RTX 5070 in brackets; the CUDA hybrid at its default
  // fraction 0.9 deviates from the CPU by the same order, eng_gpu_resident.md §6): the S2-like turn within a
  // factor 1.05 at every checkpoint [1.019], the tie-heavy narrow-range flop 1.3 [1.219], the wide-range flop 1.15
  // [1.104] (or within 1e-3% of the pot). The bounds were set just above the measured worst, so this is a coarse
  // guard (a shared-kernel change that moves a curve by a few percent passes it); the exact check is that the
  // CUDA hybrid at fraction 1 follows the same curve bit for bit at every checkpoint, here through 250. The
  // factor bound stops at 200: late in DCFR's averaging window [64, 256) (gamma's weight restarts at powers of
  // 4) the tie-heavy narrow flop's curve drifts from the CPU's (factor 1.93 at 250, printed; the other two
  // spots stay within 1.02 / 1.11), and the hybrid at fraction 1 shows the same values. Root game values within
  // 1e-3 x pot.
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    double factor;  // allowed max(er / ec, ec / er)
  };
  const Spot spots[] = {{deep_turn_config(), "QsJh2h8d", kWideOop, kWideIp, 1.05},
                        {flop_config(), "QsJh2d", kTurnOop, kTurnIp, 1.3},
                        {flop_config(), "Ks7s2h", kWideOop, kWideIp, 1.15}};
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    const double pot = sp.cfg.starting_pot;
    CpuSolver c(tree, board, hands, cpu_opts(true, 0));
    HybridSolverOptions ho = hyb_opts(true, 1.0);
    ho.gpu_memory_budget = kTestBudget;
    auto r = MakeResident{}(tree, board, hands, ho);
    CudaHybrid h(tree, board, hands, ho);
    int done = 0;
    double worst = 1;
    for (const int at : {5, 10, 25, 50, 100, 150, 200, 250}) {
      c.iterate(at - done);
      r->iterate(at - done);
      h.iterate(at - done);
      done = at;
      const double ec = c.exploitability_pct(), er = r->exploitability_pct(), eh = h.exploitability_pct();
      const double f = std::max(er / ec, ec / er);
      std::printf("    %s it %3d: exploitability resident %.6f%% (hybrid at fraction 1: %s) vs cpu %.6f%% pot "
                  "(factor %.4f)\n",
                  sp.board, at, er, eh == er ? "same" : "DIFFERS", ec, f);
      CHECK(eh == er);
      if (at <= 200 && std::fabs(er - ec) > 1e-3) {
        worst = std::max(worst, f);
        CHECK(f <= sp.factor);
      }
    }
    const RootValues rc = c.root_values(), rr = r->root_values();
    for (int p = 0; p < 2; ++p) CHECK_NEAR(rr.game_value[p], rc.game_value[p], 1e-3 * pot);
    std::printf("    %s: worst factor %.4f (bound %.2f)\n", sp.board, worst, sp.factor);
  }
}

// ---------------------------------------------------------------------------
// Graph replay, continuation, determinism
// ---------------------------------------------------------------------------

TEST(cuda_resident_graph_equals_direct_launches) {
  // The graph replays the launches the direct path issues, so every bit is the same; and iterate(a) + iterate(b)
  // equals iterate(a + b) (the factor-table window persists across calls; the device counter indexes it).
  for (const ResCase& c : {cases()[2], cases()[5]}) {
    const auto board = cards(c.board);
    const ActionTree tree(c.cfg);
    const auto hands = hands_for(c.oop, c.ip, board);
    const HybridSolverOptions ho = hyb_opts(c.iso, 1.0, 4, c.lanes, c.threads);
    ResidentSolver g(tree, board, hands, res_opts(ho, true));
    ResidentSolver d(tree, board, hands, res_opts(ho, false));
    CHECK(g.cuda_graph() && !d.cuda_graph());
    g.iterate(12);
    for (const int n : {1, 4, 7}) d.iterate(n);
    CHECK_EQ(g.iterations(), 12u);
    CHECK_EQ(d.iterations(), 12u);
    CHECK(same_strategy_arrays(g, g.arena(), d.arena()));
    CHECK(g.exploitability() == d.exploitability());
    std::printf("    %s: %d launches per iteration, %d river blocks, %.1f MiB on the device\n", c.name,
                g.launches_per_iteration(), g.gpu_blocks(), double(g.gpu_buffer_bytes()) / double(1 << 20));
  }
}

TEST(cuda_resident_long_runs_chunk_the_factor_table) {
  // The device factor table holds 1024 iterations from a window base; the window moves when an iteration falls
  // outside it. Checked across the crossing at 1024 against references whose windows differ: the CUDA hybrid at
  // fraction 1 (factors computed on the host each iteration, bitwise the resident engine) at 1030 iterations,
  // and a solver continued from iteration 1000 through state_arena() (window base 1000, no crossing before 1500).
  // A wrong crossing (counter not reset, window rebuilt at the wrong base) reads other factors in one of them.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(turn_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  HybridSolverOptions ho = hyb_opts(true, 1.0);
  ho.gpu_memory_budget = kTestBudget;
  ResidentSolver a(tree, board, hands, res_opts(ho));
  ResidentSolver b(tree, board, hands, res_opts(ho));
  {
    CudaHybrid h(tree, board, hands, ho);
    h.iterate(1030);
    a.iterate(1030);  // crosses 1024 inside the call
    const bool eq = same_strategy_arrays(a, a.arena(), h.arena());
    std::printf("    1030 it: arrays %s the hybrid's at fraction 1\n", eq ? "equal" : "DIFFER from");
    CHECK(eq);
  }
  a.iterate(470);
  for (int k = 0; k < 3; ++k) b.iterate(500);  // crosses 1024 inside the third call
  CHECK(same_strategy_arrays(a, a.arena(), b.arena()));
  // Continued from iteration 1000 in a new solver: its window starts at 1000.
  ResidentSolver d(tree, board, hands, res_opts(ho));
  d.iterate(1000);
  ResidentSolver c(tree, board, hands, res_opts(ho));
  {
    const Arena& src = d.arena();
    Arena& dst = c.state_arena();
    const TreeLayout& L = d.layout();
    for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
      std::memcpy(dst.at<std::byte>(L.region_offset(k)), src.at<std::byte>(L.region_offset(k)), L.region_bytes(k));
  }
  c.set_iterations(1000);
  c.iterate(500);
  CHECK_EQ(c.iterations(), 1500u);
  const bool eq = same_strategy_arrays(a, a.arena(), c.arena());
  std::printf("    1500 it: continued from 1000 %s; exploitability %.6f%% pot\n", eq ? "equal" : "DIFFERS",
              a.exploitability_pct());
  CHECK(eq);
  CHECK(a.exploitability_pct() < 0.5);
}

TEST(cuda_resident_uploads_land_before_kernels) {
  // Host-to-device copies (setup's tables, state_arena() loads, set_average_strategy rows) are waited for before
  // any kernel reads them: the solver's streams are non-blocking and a pageable copy on the legacy stream may
  // return before its DMA lands. A race would show as run-to-run differences, so this repeats the paths whose
  // first kernel reads a just-uploaded buffer (direct launches read the root weights right after setup; a whole
  // flop arena is loaded and iterated at once) against one reference. It cannot prove the absence of the race,
  // only exercise it; the ordering itself is in to_device() and setup().
  const auto board = cards("QsJh2d");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const HybridSolverOptions ho = hyb_opts(false, 1.0);
  ResidentSolver ref(tree, board, hands, res_opts(ho, false));
  ref.iterate(3);
  const Arena& ra = ref.arena();
  ResidentSolver src(tree, board, hands, res_opts(ho));
  src.iterate(2);
  for (int rep = 0; rep < 4; ++rep) {
    ResidentSolver d(tree, board, hands, res_opts(ho, false));  // first kernel after setup: the root copy
    d.iterate(3);
    CHECK(same_strategy_arrays(d, d.arena(), ra));
    ResidentSolver c(tree, board, hands, res_opts(ho, rep % 2 == 0));
    Arena& dst = c.state_arena();
    std::memcpy(dst.data(), src.arena().data(), dst.size());  // the whole arena, scratch included
    c.set_iterations(2);
    c.iterate(1);  // uploads the arena, then the first kernel at once
    CHECK(same_strategy_arrays(c, c.arena(), ra));
  }
  // A row written with set_average_strategy, read by the evaluation that follows at once.
  std::vector<std::array<double, 2>> brs;
  for (int rep = 0; rep < 3; ++rep) {
    ResidentSolver r(tree, board, hands, res_opts(ho));
    r.iterate(1);
    load_pseudo_random_profile(r, 5);
    brs.push_back(r.best_response_values());
    CHECK(brs.back() == brs.front());
  }
}

TEST(cuda_resident_continuation_and_state_arena) {
  // State written through state_arena() (a Full save loaded back) continues bitwise.
  const auto board = cards("QsJh2h8d");
  const ActionTree tree(deep_turn_config());
  const auto hands = hands_for(kWideOop, kWideIp, board);
  ResidentSolver a(tree, board, hands, res_opts(hyb_opts(false)));
  a.iterate(20);
  ResidentSolver b(tree, board, hands, res_opts(hyb_opts(false)));
  b.iterate(10);
  ResidentSolver c(tree, board, hands, res_opts(hyb_opts(false)));
  const Arena& src = b.arena();
  Arena& dst = c.state_arena();
  const TreeLayout& L = b.layout();
  for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
    std::memcpy(dst.at<std::byte>(L.region_offset(k)), src.at<std::byte>(L.region_offset(k)), L.region_bytes(k));
  c.set_iterations(10);
  c.iterate(10);
  CHECK(same_strategy_arrays(a, a.arena(), c.arena()));
}

TEST(cuda_resident_strategies_and_fixed_profiles) {
  // Strategy reads copy their row from the device: equal to the hybrid's at fraction 1. A loaded profile
  // (set_average_strategy) evaluates as the CPU's within the device evaluation tolerance (1e-5 x pot for best
  // responses, 5e-5 x pot per hand; eng_gpu_br.md) and bitwise as the hybrid's device evaluation.
  const auto board = cards("QsJh2d");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const double pot = tree.config().starting_pot;
  HybridSolverOptions ho = hyb_opts(false, 1.0);
  ho.gpu_memory_budget = kTestBudget;
  CudaHybrid h(tree, board, hands, ho);
  ResidentSolver r(tree, board, hands, res_opts(ho));
  h.iterate(5);
  r.iterate(5);
  int checked = 0;
  for (const NodeRef at : r.decision_instances()) {
    if (at.board % 7) continue;
    const std::vector<float> ar = r.average_strategy(at), ah = h.average_strategy(at);
    std::vector<float> cr(ar.size()), chh(ar.size());
    r.current_strategy(at, cr.data());
    h.current_strategy(at, chh.data());
    CHECK(ar == ah);
    CHECK(cr == chh);
    ++checked;
  }
  CHECK(checked > 10);
  CpuSolver c(tree, board, hands, cpu_opts(false));
  load_pseudo_random_profile(c, 5);
  load_pseudo_random_profile(r, 5);
  load_pseudo_random_profile(h, 5);
  const auto bc = c.best_response_values(), br = r.best_response_values(), bh = h.best_response_values();
  CHECK(br[0] == bh[0] && br[1] == bh[1]);
  for (int p = 0; p < 2; ++p) CHECK_NEAR(br[size_t(p)], bc[size_t(p)], 1e-5 * pot);
  const RootValues rr = r.root_values(), rc = c.root_values();
  std::printf("    fixed profile: best response %.9f / %.9f vs cpu %.9f / %.9f, max ev diff %.2e\n", br[0], br[1], bc[0],
              bc[1], max_ev_diff(rr, rc));
  CHECK(max_ev_diff(rr, rc) < 5e-5 * pot);
}

TEST(cuda_resident_refusals_and_fit_check) {
  // A river root is refused (std::invalid_argument); a tree that does not fit the budget throws
  // std::runtime_error before allocating (callers fall back to the hybrid), and gpu_bytes_needed is the figure
  // the check compares.
  const auto rb = cards("Ks7s2s5h3d");
  TreeConfig rc;
  rc.initial_street = Street::kRiver;
  rc.starting_pot = 100;
  rc.effective_stack = 400;
  rc.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", ""));
  const ActionTree rt(rc);
  bool threw = false;
  try {
    ResidentSolver r(rt, rb, hands_for(kTurnOop, kTurnIp, rb), res_opts(hyb_opts(false)));
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  const auto board = cards("QsJh2h8d");
  const ActionTree tree(deep_turn_config());
  const auto hands = hands_for(kWideOop, kWideIp, board);
  ResidentSolver ok(tree, board, hands, res_opts(hyb_opts(false)));
  const size_t need = ok.gpu_bytes_needed();
  CHECK(need > ok.arena_bytes());
  CHECK(ok.gpu_buffer_bytes() <= need);
  std::printf("    deep turn: arena %.2f MiB, device %.2f MiB (needed %.2f MiB)\n", double(ok.arena_bytes()) / 1048576.0,
              double(ok.gpu_buffer_bytes()) / 1048576.0, double(need) / 1048576.0);
  ResidentSolverOptions small = res_opts(hyb_opts(false));
  small.gpu_memory_budget = need - 1;
  threw = false;
  try {
    ResidentSolver r(tree, board, hands, small);
  } catch (const std::runtime_error& e) {
    threw = true;
    std::printf("    budget %zu bytes: %s\n", need - 1, e.what());
  }
  CHECK(threw);
  small.gpu_memory_budget = need;
  ResidentSolver fits(tree, board, hands, small);
  fits.iterate(2);
  CHECK(fits.iterations() == 2u);
}
