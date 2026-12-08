// hybrid (M6) on Metal: the device-independent suite (tests/hybrid_suite.hpp: HybridSolver against CpuSolver,
// postflop-solver references, isomorphism, determinism, fallbacks; the CUDA build runs the same bodies in
// tests/cuda/test_cuda_hybrid.cpp) and Metal's resource reuse.
#import <Metal/Metal.h>

#include "alloc_counter.hpp"
#include "hybrid_suite.hpp"

using gs::test::g_allocs;
using gs::test::g_count_allocs;

using namespace gs;
using namespace gs::test;
using namespace gs::test::hybrid_suite;

// ---------------------------------------------------------------------------
// Same iterates and evaluation as CpuSolver
// ---------------------------------------------------------------------------

TEST(solver_hybrid_first_iterations_match_cpu) { first_iterations_match_cpu<HybridSolver>(); }

TEST(solver_hybrid_fixed_profile_equals_cpu) { fixed_profile_equals_cpu<HybridSolver>(); }

// Metal has no evaluation kernels: gpu_evaluation() stays false and evaluations run on the CPU (bitwise; the
// device path is tested by hybrid_host_device_evaluation_* and cuda_hybrid_device_evaluation_*).
TEST(solver_hybrid_device_evaluation_stays_on_cpu) { device_evaluation_matches_cpu_path<HybridSolver>(0); }

TEST(solver_hybrid_converged_values_match_cpu) { converged_values_match_cpu<HybridSolver>(); }

// ---------------------------------------------------------------------------
// Determinism, isomorphism, fallbacks, resources
// ---------------------------------------------------------------------------

TEST(solver_hybrid_deterministic) { deterministic<HybridSolver>(); }

TEST(solver_hybrid_reproducible_wide_ranges) { reproducible_wide_ranges<HybridSolver>(); }

TEST(solver_hybrid_isomorphism_equivalence) { isomorphism_equivalence<HybridSolver>(); }

TEST(solver_hybrid_falls_back_to_cpu) { falls_back_to_cpu<HybridSolver>(); }

// E7c: a saved state continues bitwise on hybrid; cpu and hybrid states continue on the other backend.
TEST(solver_hybrid_continuation_is_bitwise) { continuation_is_bitwise<HybridSolver>(); }
TEST(solver_hybrid_continuation_across_backends) { continuation_across_backends<HybridSolver>(); }

// Live strategy reads (docs/design/eng_hybrid_query_copy.md): unified memory, nothing to copy; reads between
// iterations change neither the solve nor the answers (the counted row syncs: hybrid_host_* and cuda_hybrid_*).
TEST(solver_hybrid_reads_between_iterations_change_nothing) { reads_between_iterations_change_nothing<HybridSolver>(); }
TEST(solver_hybrid_concurrent_strategy_reads) { concurrent_strategy_reads<HybridSolver>(); }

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

// E10: the engine's regret fix-up writes the locked rows into the shared (hazard-untracked) buffer between
// traversals; the next traversal's command buffer must read them (a stale read shows up as iteration-1 arrays and
// values off the CPU's locked solve).
TEST(solver_hybrid_lock_rows_reach_the_next_command_buffer) { locked_solve_matches_cpu<HybridSolver>(); }
TEST(solver_hybrid_unlocked_rows_apply_and_evolve) { unlocked_rows_apply_and_evolve<HybridSolver>(); }

// MC15b: public chance sampling on Metal (the active list in a shared buffer, per-item DCFR factors).
TEST(solver_hybrid_pcs_every_outcome_equals_full_width) {
  pcs_every_outcome_equals_full_width<HybridSolver>();
}
TEST(solver_hybrid_pcs_matches_cpu_pcs) { pcs_matches_cpu_pcs<HybridSolver>(); }
TEST(solver_hybrid_pcs_deterministic) { pcs_deterministic<HybridSolver>(); }
TEST(solver_hybrid_pcs_converges) { pcs_converges<HybridSolver>(); }
TEST(solver_hybrid_pcs_set_iterations_one) { pcs_set_iterations_one<HybridSolver>(); }
TEST(solver_hybrid_pcs_catch_up_matches_cpu_pcs) { pcs_catch_up_matches_cpu<HybridSolver>(); }

TEST(solver_hybrid_matches_pfs_S1_river) { matches_pfs<HybridSolver>("S1", 4000, false); }

TEST(solver_hybrid_matches_pfs_S2_turn) { matches_pfs<HybridSolver>("S2", 1000, true); }
