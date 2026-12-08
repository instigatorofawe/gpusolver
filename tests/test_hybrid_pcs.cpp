// Public chance sampling on the hybrid (MC15b, docs/design/mc15b.md) over the test-only HostDevice
// (zero-copy) and ResidentHostDevice (CUDA's resident shards, NaN-poisoned): the orchestration's active
// lists, per-draw parts and reach rows, and the device's per-board catch-up factors, on every platform.
// HostDevice runs the river program with CpuSolver's arithmetic, so with every river board on the device and
// one river segment a sampled hybrid solve is CpuSolver's sampled solve bit for bit; the suite bodies
// (tests/hybrid_suite.hpp) run on Metal and CUDA too.
#include <cstring>
#include <stdexcept>

#include "gpusolver/solver_cpu.hpp"
#include "hybrid/host_device.hpp"
#include "hybrid_suite.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::test;
using namespace gs::test::hybrid_suite;
using hybrid::HostDevice;
using hybrid::ResidentHostDevice;
template <class D>
using HostHybrid = hybrid::HybridSolver<D>;

TEST(hybrid_host_pcs_full_offload_is_cpu_pcs_bitwise) {
  // gpu_fraction 1, one river segment: every drawn river board on the device, its rows summed in board order
  // into partial slot 0 and scaled by n / k there, as CpuSolver's sampled river task sums and scales them;
  // the device's boards get their catch-up factors from one stamp per board, the CPU's instances from one
  // stamp each (the same iterations). So iterates and evaluations are bitwise CpuSolver's sampled ones, on
  // both memory models, with boards that miss many iterations (3 of 48 rivers; 4 x 3 boards of a flop).
  struct Spot {
    TreeConfig cfg;
    const char* board;
    const char* oop;
    const char* ip;
    int tc, rc;
  };
  const Spot spots[] = {{turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, 0, 3},
                        {raked(turn_config(), 0.05, 3), "QsJh2h8d", kTurnOop, kTurnIp, 0, 7},
                        {brute_flop_config(), "QsJh2h", kBruteFlopOop, kBruteFlopIp, 4, 3},
                        {brute_flop_config(), "QsJh2d", kBruteFlopOop, kBruteFlopIp, 49, 2}};
  for (const Spot& sp : spots) {
    const auto board = cards(sp.board);
    const ActionTree tree(sp.cfg);
    const auto hands = hands_for(sp.oop, sp.ip, board);
    CpuSolver cpu(tree, board, hands, pcs_cpu_opts(4, sp.tc, sp.rc, 21, 1));
    HostHybrid<HostDevice> a(tree, board, hands, pcs_hyb_opts(1.0, 3, sp.tc, sp.rc, 21, 2, 1));
    HostHybrid<ResidentHostDevice> b(tree, board, hands, pcs_hyb_opts(1.0, 5, sp.tc, sp.rc, 21, 3, 1));
    CHECK(a.gpu_enabled() && b.gpu_enabled());
    bool same = true;
    for (int round = 0; round < 4; ++round) {
      cpu.iterate(9);
      a.iterate(9);
      b.iterate(9);
      const double e = cpu.exploitability(), ea = a.exploitability(), eb = b.exploitability();
      same = same && std::memcmp(&e, &ea, sizeof e) == 0 && std::memcmp(&e, &eb, sizeof e) == 0;
    }
    same = same && same_strategy_arrays(cpu, cpu.arena(), a.arena()) &&
           same_strategy_arrays(cpu, cpu.arena(), b.arena());
    const RootValues rc = cpu.root_values(), rb = b.root_values();
    for (int p = 0; p < 2; ++p) same = same && rc.ev[p] == rb.ev[p];
    std::printf("    %s %dx%d: 36 iterations, expl %.6f; hybrid(host, resident) == cpu bitwise: %d\n",
                sp.board, sp.tc, sp.rc, cpu.exploitability(), int(same));
    CHECK(same);
  }
}

TEST(hybrid_host_pcs_every_outcome_equals_full_width) {
  pcs_every_outcome_equals_full_width<HostHybrid<HostDevice>>();
  pcs_every_outcome_equals_full_width<HostHybrid<ResidentHostDevice>>();
}

TEST(hybrid_host_pcs_matches_cpu_pcs) { pcs_matches_cpu_pcs<HostHybrid<ResidentHostDevice>>(); }

TEST(hybrid_host_pcs_deterministic) {
  pcs_deterministic<HostHybrid<HostDevice>>();
  pcs_deterministic<HostHybrid<ResidentHostDevice>>();
}

TEST(hybrid_host_pcs_converges) { pcs_converges<HostHybrid<ResidentHostDevice>>(); }

TEST(hybrid_host_pcs_full_width_unchanged_and_refusals) {
  // Sampling off (the default; a seed alone does not enable it) is the full-width hybrid; sampling needs
  // use_isomorphism = false, as on the CPU. A river root has no chance node: the device is not used at all.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(turn_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  HostHybrid<ResidentHostDevice> a(tree, board, hands, pcs_hyb_opts(0.5, 3, 0, 0));
  HybridSolverOptions o = pcs_hyb_opts(0.5, 3, 0, 0, 99);
  HostHybrid<ResidentHostDevice> b(tree, board, hands, o);
  a.iterate(6);
  b.iterate(6);
  CHECK(same_strategy_arrays(a, a.arena(), b.arena()));
  o.sampling.river_cards = 4;
  o.use_isomorphism = true;
  bool threw = false;
  try {
    HostHybrid<HostDevice> s(tree, board, hands, o);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(hybrid_host_pcs_advance_iterations_is_cpu_bitwise) {
  // advance_iterations (pcs_multiflop's global flop time): the skipped iterations draw nothing here, their
  // discounts reach the instances through the catch-up of the next draw, and skipping iteration 1 (zero
  // alpha) settles the instances trained in iteration 0, the device's boards on the host. Full offload, one
  // river segment: bitwise CpuSolver's; and not set_iterations (which owes no catch-up).
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  CpuSolver cpu(tree, board, hands, pcs_cpu_opts(4, 4, 3, 5, 1));
  CpuSolver rewound(tree, board, hands, pcs_cpu_opts(4, 4, 3, 5, 1));
  HostHybrid<ResidentHostDevice> hyb(tree, board, hands, pcs_hyb_opts(1.0, 3, 4, 3, 5, 2, 1));
  for (const uint32_t to : {5u, 9u, 40u}) {
    cpu.iterate(1);
    hyb.iterate(1);
    rewound.iterate(1);
    cpu.advance_iterations(to);
    hyb.advance_iterations(to);
    rewound.set_iterations(to);
    cpu.advance_iterations(to - 1);  // backwards: no-op
  }
  cpu.iterate(3);
  hyb.iterate(3);
  rewound.iterate(3);
  const double e = cpu.exploitability(), eh = hyb.exploitability(), er = rewound.exploitability();
  const bool same =
      std::memcmp(&e, &eh, sizeof e) == 0 && same_strategy_arrays(cpu, cpu.arena(), hyb.arena());
  std::printf(
      "    4x3, iterations 0, 5, 9, 40-42: expl %.6f, hybrid == cpu bitwise: %d; set_iterations: %.6f\n", e,
      int(same), er);
  CHECK(same);
  CHECK(!same_strategy_arrays(cpu, cpu.arena(), rewound.arena()));
}

TEST(hybrid_host_pcs_set_iterations_one_settles_once) {
  pcs_set_iterations_one<HostHybrid<HostDevice>>();
  pcs_set_iterations_one<HostHybrid<ResidentHostDevice>>();
}

TEST(hybrid_host_pcs_catch_up_matches_cpu_pcs) { pcs_catch_up_matches_cpu<HostHybrid<ResidentHostDevice>>(); }
