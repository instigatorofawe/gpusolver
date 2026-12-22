// HybridSolver<CudaDevice> (P4b, docs/design/mp_p4b.md): the device-independent hybrid suite
// (tests/hybrid_suite.hpp, the bodies Metal runs as solver_hybrid_* / rake_hybrid_*) on CUDA, and what is
// specific to a device with its own memory: the resident shards' syncs, the memory budget, resource reuse,
// statistics (timings in host time) and memory accounting. Every solver is created with gpu_memory_budget =
// 1 GiB (the tests stay under 1 GiB of device memory per process; the spots need a few MB to ~100 MB each).
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "alloc_counter.hpp"
#include "cuda/cuda_device.hpp"
#include "cuda/launch.h"
#include "cuda_test_util.hpp"
#include "hybrid/device_memory.hpp"
#include "hybrid/host_device.hpp"
#include "hybrid_suite.hpp"

using namespace gs;
using namespace gs::test;
using namespace gs::test::hybrid_suite;
using CudaHybrid = hybrid::HybridSolver<cuda::CudaDevice>;

namespace {

constexpr size_t kTestBudget = size_t(1) << 30;

struct MakeCuda {
  std::unique_ptr<CudaHybrid> operator()(const ActionTree& tree, const std::vector<Card>& board,
                                         const std::array<PrivateHands, 2>& hands, HybridSolverOptions o) const {
    if (o.gpu_memory_budget == 0) o.gpu_memory_budget = kTestBudget;
    auto h = std::make_unique<CudaHybrid>(tree, board, hands, o);
    CHECK(h->gpu_buffer_bytes() <= kTestBudget);
    return h;
  }
};

}  // namespace

// ---------------------------------------------------------------------------
// The hybrid suite (same tolerances as Metal vs CPU)
// ---------------------------------------------------------------------------

TEST(cuda_hybrid_first_iterations_match_cpu) { first_iterations_match_cpu<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_fixed_profile_equals_cpu) { fixed_profile_equals_cpu<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_converged_values_match_cpu) { converged_values_match_cpu<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_deterministic) { deterministic<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_average_start_is_bitwise) { average_start_is_bitwise<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_pair_average_is_bitwise) { pair_average_is_bitwise<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_compact_average_matches_f32) { compact_average_matches_f32<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_reproducible_wide_ranges) { reproducible_wide_ranges<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_isomorphism_equivalence) { isomorphism_equivalence<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_falls_back_to_cpu) { falls_back_to_cpu<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_continuation_is_bitwise) { continuation_is_bitwise<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_continuation_across_backends) { continuation_across_backends<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_locked_solve_matches_cpu) {
  // E10: locked rows in the resident shards are rewritten by the copy kernel after every training traversal.
  const int64_t a0 = cuda::CudaDevice::locked_row_applies.load();
  locked_solve_matches_cpu<CudaHybrid>(MakeCuda{});
  CHECK(cuda::CudaDevice::locked_row_applies.load() > a0);
}
TEST(cuda_hybrid_unlocked_rows_apply_and_evolve) {
  const int64_t a0 = cuda::CudaDevice::locked_row_applies.load();
  unlocked_rows_apply_and_evolve<CudaHybrid>(MakeCuda{});
  CHECK_EQ(cuda::CudaDevice::locked_row_applies.load(), a0);
}
TEST(cuda_hybrid_refused_locks_change_nothing) {
  // E10: a cudaMalloc failure (injected) while set_locks uploads the locked rows' table is refused as a whole
  // (std::bad_alloc); the tables are counted in buffer_bytes() and the ledger.
  auto& ledger = hybrid::DeviceMemoryLedger::process();
  refused_locks_change_nothing<CudaHybrid>(MakeCuda{}, [&] { ledger.fail_after = 0; },
                                           [&] { return ledger.in_use(); });
  CHECK_EQ(ledger.fail_after.load(), -1);
}
// MC15b: public chance sampling on CUDA (active-list entries and the drawn turns' reach rows per part).
TEST(cuda_hybrid_pcs_every_outcome_equals_full_width) {
  pcs_every_outcome_equals_full_width<CudaHybrid>(MakeCuda{});
}
TEST(cuda_hybrid_pcs_matches_cpu_pcs) { pcs_matches_cpu_pcs<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_pcs_deterministic) { pcs_deterministic<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_pcs_converges) { pcs_converges<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_pcs_set_iterations_one) { pcs_set_iterations_one<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_pcs_catch_up_matches_cpu_pcs) { pcs_catch_up_matches_cpu<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_matches_pfs_S1_river) { matches_pfs<CudaHybrid>("S1", 4000, false, MakeCuda{}); }
TEST(cuda_hybrid_matches_pfs_S2_turn) { matches_pfs<CudaHybrid>("S2", 1000, true, MakeCuda{}); }
TEST(cuda_hybrid_rake_first_iteration_matches_cpu) { rake_first_iteration_matches_cpu<CudaHybrid>(MakeCuda{}); }
TEST(cuda_hybrid_rake_reproducible_and_converges_like_cpu) {
  rake_reproducible_and_converges_like_cpu<CudaHybrid>(MakeCuda{});
}
TEST(cuda_hybrid_rake_matches_pfs_R2_turn) { rake_matches_pfs_R2<CudaHybrid>(MakeCuda{}); }
// Bucket-tied training (MC11b): the device's tied hooks (expand, contract, average on its boards).
TEST(cuda_hybrid_tied_matches_cpu) {
  const int64_t w0 = cuda::CudaDevice::tied_writes.load(), c0 = cuda::CudaDevice::tied_contracts.load();
  const int64_t s0 = cuda::CudaDevice::shard_syncs_to_device.load();
  tied_matches_cpu<CudaHybrid>(false, 1e-5, MakeCuda{});
  // The device's boards went through the hooks, not through shard syncs.
  CHECK(cuda::CudaDevice::tied_writes.load() > w0);
  CHECK(cuda::CudaDevice::tied_contracts.load() > c0);
  CHECK_EQ(cuda::CudaDevice::shard_syncs_to_device.load(), s0);
}
TEST(cuda_hybrid_tied_hooks_match_generic_path) {
  // The hooks against the generic path (regret half synced to the host and back around the host operations)
  // on the same device: the same traversals, only the contraction's f64 summation order differs (device boards
  // summed on the device, then added to the host's), so the tables agree to f64 rounding.
  const auto board = cards("Ks7s2s5h");
  const ActionTree tree(turn_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const std::array<uint32_t, kNumStreets> nb{1024, 1024, 1024};
  auto run = [&](bool hooks, int iters) {
    cuda::CudaDevice::test_tied_hooks_off = !hooks;
    TiedTrainer t(
        tree, {1.0}, [&](int) { return MakeCuda{}(tree, board, hands, hyb_opts(false, 1.0)); }, nb,
        tied_rank_buckets);
    t.iterate(iters);
    cuda::CudaDevice::test_tied_hooks_off = false;
    return std::make_tuple(t.regrets(), t.cumulative(), t.exploitability());
  };
  for (const int n : {1, 2}) {
    const int64_t s0 = cuda::CudaDevice::shard_syncs_to_device.load();
    const auto [r0, c0, e0] = run(false, n);
    CHECK(cuda::CudaDevice::shard_syncs_to_device.load() > s0);  // the generic path ran
    const auto [r1, c1, e1] = run(true, n);
    double dr = 0, mr = 0, dc = 0;
    for (size_t i = 0; i < r0.size(); ++i) {
      dr = std::max(dr, std::fabs(r0[i] - r1[i]));
      mr = std::max(mr, std::fabs(r0[i]));
      dc = std::max(dc, std::fabs(c0[i] - c1[i]));
    }
    std::printf("    %d iterations: hooks vs generic: regrets %.3g (of max %.3g), cumulative %.3g, exploitability "
                "%.9g vs %.9g\n",
                n, dr, mr, dc, e1, e0);
    CHECK(dr <= 1e-9 * mr);
    CHECK(dc <= 1e-9);
    CHECK_NEAR(e1, e0, 1e-9 * e0);
  }
}

// ---------------------------------------------------------------------------
// Evaluations on the device (gpu_evaluation; docs/design/eng_gpu_br.md)
// ---------------------------------------------------------------------------

namespace {
// Device evaluations against the CPU path of the same solver: the node arithmetic is the CPU's, the terminal
// sums round differently in the last bits (as in training), so values agree to f32 rounding of values up to the
// stack (S2: 7.8 x pot): best responses, exploitability and values within 1e-5 x pot, per-hand rows within
// 5e-5 x pot (EvalDiff::within; measured at most 1.7e-6 and 4.1e-6, on the second iteration of S2; docs/design/
// eng_gpu_br.md §3).
constexpr double kEvalTol = 1e-5;
}  // namespace

TEST(cuda_hybrid_device_evaluation_matches_cpu_path) {
  device_evaluation_matches_cpu_path<CudaHybrid>(kEvalTol, MakeCuda{});
}

TEST(cuda_hybrid_device_evaluation_refs) {
  // The reference spots S2 (turn) and R2 (raked turn) with a partial and a full offload, early, mid and late in
  // the solve: device evaluations equal the CPU path per kEvalTol, and move no shard bytes to the host. (S1 is a
  // river root: no GPU. S3 is too big for the tests' 1 GiB budget: bench/solve --compare-eval on the box.)
  using C = cuda::CudaDevice;
  for (const char* name : {"S2", "R2"}) {
    const std::string path = find_ref(name);
    if (path.empty()) {
      std::printf("    NOTE: %s.pfsref not found; skipped\n", name);
      continue;
    }
    const PfsRef ref = read_pfsref(path, false);
    const TreeConfig cfg = ref.tree_config();
    const ActionTree tree(cfg);
    std::array<PrivateHands, 2> hands;
    for (int p = 0; p < 2; ++p) hands[p] = private_hands(Range::parse(ref.range[p]), mask_of(ref.board));
    for (const double f : {0.5, 1.0}) {
      auto h = MakeCuda{}(tree, ref.board, hands, hyb_opts(false, f, 0));
      CHECK(h->gpu_enabled() && h->gpu_evaluation());
      int done = 0;
      for (const int it : {2, 30, 200}) {
        h->iterate(it - done);
        done = it;
        const int64_t b0 = C::shard_bytes_to_host.load();
        const double e = h->exploitability_pct();
        CHECK_EQ(C::shard_bytes_to_host.load(), b0);
        const EvalDiff d = compare_eval_paths(*h);
        std::printf("    %s f=%.2f it %3d: expl %.5f%% pot; device vs cpu path max |diff| / pot: br %.1e expl %.1e "
                    "cur %.1e ev %.1e cfv %.1e\n",
                    name, h->gpu_fraction(), it, e, d.br, d.expl, d.cur, d.ev, d.cfv);
        CHECK(d.within(kEvalTol));
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Resident shards (§5.2)
// ---------------------------------------------------------------------------

TEST(cuda_hybrid_resident_shards_sync) {
  // The shards live on the device during training. (1) Evaluating in between (best response, strategies,
  // arena reads: sync_shards_to_host) does not disturb training: an interrupted solve equals an uninterrupted
  // one bitwise. (2) set_average_strategy on an offloaded board reaches the device (sync_shards_to_device):
  // two solvers that write different strategies there and keep training differ at that instance, and one
  // that writes the same as the first equals it bitwise.
  const auto board = cards("QsJh2h");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const MakeCuda make;
  auto a = make(tree, board, hands, hyb_opts(true, 0.5, 4, 0, 0, 0, 3));
  auto b = make(tree, board, hands, hyb_opts(true, 0.5, 4, 0, 0, 0, 3));
  auto c = make(tree, board, hands, hyb_opts(true, 0.5, 4, 0, 0, 0, 3));
  CHECK(a->gpu_enabled());
  const int64_t to_host0 = cuda::CudaDevice::shard_syncs_to_host.load();
  const int64_t to_dev0 = cuda::CudaDevice::shard_syncs_to_device.load();
  a->iterate(3);
  const double e3 = a->exploitability();
  a->iterate(3);
  b->iterate(6);
  CHECK(e3 > 0);
  CHECK(same_strategy_arrays(*a, a->arena(), b->arena()));
  CHECK(a->exploitability() == b->exploitability());
  CHECK(cuda::CudaDevice::shard_syncs_to_host.load() > to_host0);
  CHECK(cuda::CudaDevice::shard_syncs_to_device.load() == to_dev0);

  // The first river instance (river board 0 is the first board of turn 0: offloaded).
  NodeRef river{};
  for (const NodeRef r : a->decision_instances())
    if (a->tree().node(r.node).street == Street::kRiver) {
      river = r;
      break;
    }
  CHECK_EQ(river.board, 0);
  c->iterate(6);
  const std::vector<float> before = a->average_strategy(river);
  CHECK(before == b->average_strategy(river) && before == c->average_strategy(river));
  const int k = a->tree().node(river.node).num_children;
  std::vector<float> x(before.size(), 1.0f / float(k)), y(before.size(), 0.0f);
  const size_t nh = before.size() / size_t(k);
  for (size_t i = 0; i < nh; ++i) y[i] = 1.0f;  // always the first action
  a->set_average_strategy(river, x.data());
  b->set_average_strategy(river, y.data());
  c->set_average_strategy(river, x.data());
  for (CudaHybrid* h : {a.get(), b.get(), c.get()}) h->iterate(2);
  const std::vector<float> sa = a->average_strategy(river), sb = b->average_strategy(river),
                           sc = c->average_strategy(river);
  CHECK(sa != sb);
  CHECK(sa == sc);
  CHECK(same_strategy_arrays(*a, a->arena(), c->arena()));
  CHECK(cuda::CudaDevice::shard_syncs_to_device.load() == to_dev0 + 3);
  std::printf("    shard syncs: %lld to host, %lld to device; gpu %.0f%%, %.1f MB of device memory per solver\n",
              (long long)(cuda::CudaDevice::shard_syncs_to_host.load() - to_host0),
              (long long)(cuda::CudaDevice::shard_syncs_to_device.load() - to_dev0), 100 * a->gpu_fraction(),
              double(a->gpu_buffer_bytes()) * 1e-6);
}

// Live strategy reads (docs/design/eng_hybrid_query_copy.md): only device rows come back, one row per read
// and iteration; answers and the solve are bitwise those of a forced whole sync / an unread solve.
TEST(cuda_hybrid_strategy_reads_copy_only_their_rows) {
  using C = cuda::CudaDevice;
  strategy_reads_copy_only_their_rows<CudaHybrid>(
      [] {
        return std::array<int64_t, 3>{C::shard_syncs_to_host.load(), C::rows_to_host.load(),
                                      C::row_bytes_to_host.load()};
      },
      MakeCuda{});
}
TEST(cuda_hybrid_reads_between_iterations_change_nothing) {
  reads_between_iterations_change_nothing<CudaHybrid>(MakeCuda{});
}
TEST(cuda_hybrid_concurrent_strategy_reads) { concurrent_strategy_reads<CudaHybrid>(MakeCuda{}); }

TEST(cuda_hybrid_half_syncs) {
  // Per-half shard syncs (gpu_device.hpp), with evaluations on the CPU path (gpu_evaluation off): a best
  // response brings back only the cumulative strategies, current_strategy() only the regrets row it reads,
  // arena() the regrets half; set_average_strategy() sends only the cumulative half forward. Values equal those
  // of a solver whose host copy is always whole (arena() first). With gpu_evaluation on (the default), a best
  // response moves nothing.
  const auto board = cards("QsJh2h");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const MakeCuda make;
  HybridSolverOptions o = hyb_opts(true, 0.5, 4, 0, 0, 0, 3);
  o.gpu_evaluation = false;
  auto a = make(tree, board, hands, o);
  auto b = make(tree, board, hands, o);
  auto c = make(tree, board, hands, hyb_opts(true, 0.5, 4, 0, 0, 0, 3));
  CHECK(a->gpu_enabled() && !a->gpu_evaluation() && c->gpu_evaluation());
  c->iterate(4);
  {
    const int64_t c0 = cuda::CudaDevice::shard_bytes_to_host.load();
    const double ec = c->exploitability();
    CHECK(ec > 0);
    CHECK_EQ(cuda::CudaDevice::shard_bytes_to_host.load(), c0);
  }
  a->iterate(4);
  b->iterate(4);
  using C = cuda::CudaDevice;
  (void)b->arena();  // b: everything back first
  int64_t h0 = C::shard_bytes_to_host.load();
  const double ea = a->exploitability();
  const int64_t cum = C::shard_bytes_to_host.load() - h0;
  CHECK(ea == b->exploitability());
  CHECK(cum > 0);
  NodeRef river{};
  for (const NodeRef r : a->decision_instances())
    if (a->tree().node(r.node).street == Street::kRiver) {
      river = r;
      break;
    }
  const size_t n = a->average_strategy(river).size();
  std::vector<float> ca(n), cb(n);
  h0 = C::shard_bytes_to_host.load();
  const int64_t r0 = C::row_bytes_to_host.load();
  a->current_strategy(river, ca.data());
  b->current_strategy(river, cb.data());
  CHECK(ca == cb);
  CHECK_EQ(C::shard_bytes_to_host.load(), h0);  // a's regrets row only (eng_hybrid_query_copy.md)
  CHECK_EQ(C::row_bytes_to_host.load() - r0, int64_t(a->layout().node_bytes(ArrayKind::kRegret, river.node)));
  (void)a->arena();
  CHECK_EQ(C::shard_bytes_to_host.load() - h0, cum);  // a's regrets: the same bytes as the strategies
  CHECK(same_strategy_arrays(*a, a->arena(), b->arena()));
  const int64_t d0 = C::shard_bytes_to_device.load();
  std::vector<float> uni(n, 1.0f / float(a->tree().node(river.node).num_children));
  a->set_average_strategy(river, uni.data());
  a->iterate(1);
  CHECK_EQ(C::shard_bytes_to_device.load() - d0, cum);
  std::printf("    half sync: %.2f MB of %.2f MB\n", double(cum) * 1e-6, double(2 * cum) * 1e-6);
}

TEST(cuda_hybrid_device_memory_is_shared) {
  // Process-wide device memory (src/hybrid/device_memory.hpp): solvers set up at the same time split the free
  // memory in setup order (test_free_bytes models a small device) and give it back when destroyed; an
  // allocation failure during setup throws cleanly (memory returned, gate released) and the next setup works.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  auto& ledger = hybrid::DeviceMemoryLedger::process();
  const size_t before = ledger.in_use();
  HybridSolverOptions o = hyb_opts(true, 1.0);  // budget 0: the device's free memory
  size_t full = 0;
  {
    CudaHybrid f(tree, board, hands, o);
    full = f.gpu_buffer_bytes();
    CHECK_EQ(ledger.in_use(), before + full);
  }
  CHECK_EQ(ledger.in_use(), before);
  cuda::DeviceInfo info{};
  CHECK(cuda::device_info(0, &info) == cudaSuccess);
  cuda::CudaDevice::test_free_bytes =
      before + cuda::CudaDevice::memory_reserve(info.total_bytes) + full + full / 2;
  {
    std::unique_ptr<CudaHybrid> a, b;
    std::thread ta([&] { a = std::make_unique<CudaHybrid>(tree, board, hands, o); });
    std::thread tb([&] { b = std::make_unique<CudaHybrid>(tree, board, hands, o); });
    ta.join();
    tb.join();
    std::printf("    gpu %.1f%% (%.2f MB) + %.1f%% (%.2f MB) of %.2f MB\n", 100 * a->gpu_fraction(),
                double(a->gpu_buffer_bytes()) * 1e-6, 100 * b->gpu_fraction(),
                double(b->gpu_buffer_bytes()) * 1e-6, double(full + full / 2) * 1e-6);
    CHECK(a->gpu_buffer_bytes() + b->gpu_buffer_bytes() <= full + full / 2);
    CHECK_EQ(ledger.in_use(), before + a->gpu_buffer_bytes() + b->gpu_buffer_bytes());
    CHECK(std::max(a->gpu_fraction(), b->gpu_fraction()) == 1.0);
    CHECK(std::min(a->gpu_fraction(), b->gpu_fraction()) > 0.1);
    CHECK(std::min(a->gpu_fraction(), b->gpu_fraction()) < 0.8);
    a->iterate(2);
    b->iterate(2);
  }
  cuda::CudaDevice::test_free_bytes = 0;
  CHECK_EQ(ledger.in_use(), before);
  for (int k = 0; k < 3; ++k) {  // the first, a middle and a late allocation
    ledger.fail_after = k * 4;
    std::string err;
    try {
      CudaHybrid x(tree, board, hands, o);
    } catch (const std::runtime_error& e) {
      err = e.what();
    }
    ledger.fail_after = -1;
    CHECK(err.find("test-induced failure") != std::string::npos);
    CHECK_EQ(ledger.in_use(), before);
  }
  CudaHybrid g(tree, board, hands, o);
  CHECK(g.gpu_fraction() == 1.0);
}

TEST(cuda_hybrid_memory_budget) {
  // gpu_memory_budget caps the offloaded share (§5.2's capacity rule): with half the bytes a full offload needs,
  // the fraction drops, the device memory stays within the budget and the results still match CpuSolver's
  // (iteration 1, every array: the spot has no regret ties then).
  // A budget that holds no board throws (callers fall back to cpu); one above the free memory is capped to it.
  const auto board = cards("QsJh2h");
  const ActionTree tree(brute_flop_config());
  const auto hands = hands_for(kBruteFlopOop, kBruteFlopIp, board);
  const MakeCuda make;
  // Device memory = fixed (programs, tables, workspaces, reach rows) + per offloaded board: a budget halfway
  // between a small and a full offload.
  const size_t full = make(tree, board, hands, hyb_opts(true, 1.0))->gpu_buffer_bytes();
  const size_t small = make(tree, board, hands, hyb_opts(true, 0.1))->gpu_buffer_bytes();
  HybridSolverOptions o = hyb_opts(true, 1.0);
  o.gpu_memory_budget = (full + small) / 2;
  auto h = make(tree, board, hands, o);
  std::printf("    offload 10%%: %.2f MB, full: %.2f MB; budget %.2f MB: gpu %.1f%%, %.2f MB\n", double(small) * 1e-6,
              double(full) * 1e-6, double(o.gpu_memory_budget) * 1e-6, 100 * h->gpu_fraction(),
              double(h->gpu_buffer_bytes()) * 1e-6);
  CHECK(h->gpu_enabled());
  CHECK(h->gpu_fraction() > 0.2 && h->gpu_fraction() < 0.8);
  CHECK(h->gpu_buffer_bytes() <= o.gpu_memory_budget);
  CpuSolver cpu(tree, board, hands, cpu_opts(true));
  cpu.iterate(1);
  h->iterate(1);
  CHECK(max_rel_diff(h->arena(), cpu.arena(), cpu, ArrayKind::kRegret) < 1e-4);
  CHECK(max_rel_diff(h->arena(), cpu.arena(), cpu, ArrayKind::kCumStrategy) < 1e-4);

  o.gpu_memory_budget = 64 << 10;
  std::string err;
  try {
    CudaHybrid tiny(tree, board, hands, o);
  } catch (const std::runtime_error& e) {
    err = e.what();
  }
  std::printf("    64 KiB budget: %s\n", err.c_str());
  CHECK(err.find("budget") != std::string::npos);

  o.gpu_memory_budget = size_t(1) << 50;  // capped to the free memory
  CudaHybrid big(tree, board, hands, o);
  CHECK(big.gpu_fraction() == 1.0);
}

TEST(cuda_hybrid_defaults) {
  // The CUDA defaults (docs/design/mp_p4b_tuning.md): gpu_fraction < 0 is kDefaultCudaGpuFraction, 8 parts (one
  // stream each, if there are as many turns with offloaded boards), and one wave of persistent blocks per part.
  // Parts and blocks change no value: the default solver equals one with the same fraction on 1 part of 7 blocks
  // bitwise (the kernel writes the output rows to mapped host memory in both).
  const auto board = cards("QsJh2d");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  const MakeCuda make;
  auto d = make(tree, board, hands, hyb_opts(true, -1, 4));
  auto e = make(tree, board, hands, hyb_opts(true, kDefaultCudaGpuFraction, 3, 0, 0, 7, 1));
  CHECK(d->gpu_enabled() && e->gpu_enabled());
  CHECK_NEAR(d->gpu_fraction(), kDefaultCudaGpuFraction, 0.03);
  CHECK(d->gpu_fraction() == e->gpu_fraction());
  for (CudaHybrid* s : {d.get(), e.get()}) s->iterate(6);
  const HybridStats st = d->stats();
  std::printf("    default: f = %.4f, %lld submissions for %lld traversals\n", d->gpu_fraction(),
              (long long)st.command_buffers, (long long)st.traversals);
  CHECK_EQ(st.command_buffers, int64_t(cuda::CudaDevice::kDefaultGpuParts) * st.traversals);
  CHECK(same_strategy_arrays(*d, d->arena(), e->arena()));
  CHECK(d->exploitability() == e->exploitability());
}

TEST(cuda_hybrid_iterate_reuses_resources_and_stats) {
  // After a warm-up iteration, iterate() allocates nothing on the host (operator new) and no device memory;
  // the statistics count one submission per part and traversal, with sane timings.
  const auto board = cards("QsJh2d");
  const ActionTree tree(flop_config());
  const MakeCuda make;
  for (const int parts : {1, 4}) {
    auto h = make(tree, board, hands_for(kTurnOop, kTurnIp, board), hyb_opts(true, 0.5, 4, 0, 0, 0, parts));
    CHECK(h->gpu_enabled());
    h->iterate(1);
    h->exploitability();
    h->reset_stats();
    const size_t bytes = h->gpu_buffer_bytes();
    g_allocs = 0;
    g_count_allocs = true;
    h->iterate(5);
    g_count_allocs = false;
    const long allocs = g_allocs.load();
    const HybridStats st = h->stats();
    std::printf("    parts=%d: %lld submissions for %lld traversals, %ld operator-new calls; GPU exec %.2f ms, busy "
                "%.2f ms, start latency avg %.0f us max %.0f us, CPU wait %.2f ms\n",
                parts, (long long)st.command_buffers, (long long)st.traversals, allocs, st.gpu_exec_s * 1e3,
                st.gpu_busy_s * 1e3, st.traversals ? 1e6 * st.gpu_start_latency_sum_s / double(st.traversals) : 0.0,
                1e6 * st.gpu_start_latency_max_s, st.cpu_wait_s * 1e3);
    CHECK_EQ(allocs, 0L);
    CHECK_EQ(h->gpu_buffer_bytes(), bytes);
    CHECK_EQ(st.traversals, 10);
    CHECK_EQ(st.command_buffers, 10 * int64_t(parts));
    CHECK(st.gpu_exec_s > 0 && st.gpu_busy_s > 0 && st.gpu_busy_s <= st.gpu_exec_s + 1e-6);
    CHECK(h->gpu_device().find("NVIDIA") != std::string::npos || !h->gpu_device().empty());
    // Evaluations on the device are not training: the statistics do not change.
    (void)h->exploitability();
    (void)h->root_values();
    const HybridStats st2 = h->stats();
    CHECK_EQ(st2.traversals, st.traversals);
    CHECK_EQ(st2.command_buffers, st.command_buffers);
    CHECK(st2.gpu_exec_s == st.gpu_exec_s && st2.gpu_busy_s == st.gpu_busy_s);
    CHECK(st2.cpu_wait_s == st.cpu_wait_s);  // the evaluations' waits for the GPU are not training's
  }
}

TEST(cuda_hybrid_start_latency_counts_the_wait_for_the_gpu) {
  // HybridStats::gpu_start_latency_* is host commit -> GPU start, whatever holds the GPU back. A test hook makes
  // every part's stream wait 20 ms before its work (a host function, as if another process had the GPU): each
  // traversal's latency is then at least 20 ms (less the clock calibration's error, well under 1 ms), and the
  // part's execution (exec) excludes the wait. Lower bounds only: a loaded machine makes them hold more easily.
  const auto board = cards("QsJh2d");
  const ActionTree tree(flop_config());
  auto h = MakeCuda{}(tree, board, hands_for(kTurnOop, kTurnIp, board), hyb_opts(true, 0.5, 4, 0, 0, 0, 2));
  CHECK(h->gpu_enabled());
  h->iterate(1);
  constexpr int kDelayUs = 20000;
  h->reset_stats();
  cuda::CudaDevice::test_start_delay_us = kDelayUs;
  const auto t0 = std::chrono::steady_clock::now();
  h->iterate(2);
  const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  cuda::CudaDevice::test_start_delay_us = 0;
  const HybridStats st = h->stats();
  std::printf("    20 ms stream delay: start latency avg %.2f ms max %.2f ms; GPU exec %.2f ms over %lld parts; "
              "iterate %.0f ms\n",
              1e3 * st.gpu_start_latency_sum_s / double(st.traversals), 1e3 * st.gpu_start_latency_max_s,
              1e3 * st.gpu_exec_s, (long long)st.command_buffers, 1e3 * wall);
  CHECK_EQ(st.traversals, 4);
  CHECK(st.gpu_start_latency_sum_s >= 4 * (kDelayUs * 1e-6 - 1e-3));
  CHECK(st.gpu_start_latency_max_s <= wall);
  CHECK(st.gpu_exec_s > 0 && st.gpu_exec_s < double(st.command_buffers) * wall);
  CHECK(wall >= 4 * kDelayUs * 1e-6);
}

TEST(cuda_hybrid_memory_bytes_is_host_memory) {
  // memory_bytes() is host memory: the engine plus CudaDevice's pinned staging and output buffers
  // (gpu_host_buffer_bytes()), not its device memory (gpu_buffer_bytes()). The engine is the one
  // ResidentHostDevice runs under (same resident layout; its "device" buffers are host memory, all counted).
  const auto board = cards("QsJh2h");
  const ActionTree tree(flop_config());
  const auto hands = hands_for(kTurnOop, kTurnIp, board);
  HybridSolverOptions o = hyb_opts(true, 0.5);
  o.gpu_memory_budget = kTestBudget;
  auto c = MakeCuda{}(tree, board, hands, o);
  hybrid::HybridSolver<hybrid::ResidentHostDevice> r(tree, board, hands, o);
  std::printf("    CUDA: memory %.2f MB (pinned %.2f MB), device %.2f MB; ResidentHostDevice: memory %.2f MB, "
              "device %.2f MB\n",
              double(c->memory_bytes()) * 1e-6, double(c->gpu_host_buffer_bytes()) * 1e-6,
              double(c->gpu_buffer_bytes()) * 1e-6, double(r.memory_bytes()) * 1e-6,
              double(r.gpu_buffer_bytes()) * 1e-6);
  CHECK(c->gpu_enabled() && r.gpu_enabled());
  CHECK(c->gpu_fraction() == r.gpu_fraction());
  CHECK(c->gpu_host_buffer_bytes() > 0 && c->gpu_host_buffer_bytes() < c->gpu_buffer_bytes());
  CHECK_EQ(r.gpu_host_buffer_bytes(), r.gpu_buffer_bytes());
  CHECK_EQ(c->memory_bytes() - c->gpu_host_buffer_bytes(), r.memory_bytes() - r.gpu_host_buffer_bytes());
  CHECK(c->memory_bytes() >= c->arena_bytes() + c->gpu_host_buffer_bytes());
}
