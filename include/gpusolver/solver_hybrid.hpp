// hybrid: the CPU + GPU backend (M6). CpuSolver's engine (docs/design/m4.md) with a fixed share of the
// river work of every training traversal on a GPU device: for each turn board, the first `gpu_fraction` of
// its river boards are solved whole (regret matching, terminals, DCFR updates of the river nodes) by the
// device while the CPU solves the others; the CPU then sums the device's per-(river board, subtree) root
// values in f64 in board order like its own (docs/design/m6.md).
//
// * Same semantics as CpuSolver. The GPU's node arithmetic is the CPU's operation for operation; its terminal
//   sums round differently in the last bits (PLAN §5: equivalent within 1e-4 relative on the first
//   iterations and on fixed profiles, compared on converged values beyond).
// * Deterministic for a given configuration: which boards go to the GPU depends only on gpu_fraction and the
//   tree, never on timing or the thread count.
// * Best response, exploitability and the average profile's values (current_values, root_values,
//   average_cfv): on Metal they run on the CPU (CpuSolver's code), so for a fixed profile they are exactly
//   CpuSolver's. On CUDA (a device that keeps the shards in its own memory) the device solves its river boards
//   in these traversals too (gpu_evaluation, docs/design/eng_gpu_br.md), so no shard is copied back; the values
//   then differ from CpuSolver's in the last bits like the training's (terminal sums).
// * A river-root spot, or a fraction that rounds to no board, runs CPU-only (no device object is created).
// * iterate() creates no device object other than the per-part submissions (Metal: one command buffer +
//   encoder per part and traversal), and does not allocate on our side.
//
// Structure (docs/design/multiplatform.md §5.4, §11.3): hybrid::HybridSolver<Device> is the portable host
// orchestration (src/hybrid/hybrid_solver_impl.hpp) over a GpuDevice (src/hybrid/gpu_device.hpp). Each
// build has at most one native device: Metal on macOS (GPUSOLVER_HAS_METAL), CUDA with GPUSOLVER_ENABLE_CUDA
// (GPUSOLVER_HAS_CUDA; the device keeps the offloaded boards' storage resident in its own memory, §5.2).
// GPUSOLVER_HAS_GPU_DEVICE / gs::kHasGpuDevice say whether there is one; then gs::HybridSolver is
// HybridSolver<NativeDevice>. Tests also instantiate it over hybrid::HostDevice (a CPU stand-in).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/solver_cpu.hpp"  // ChanceSampling
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/tree_layout.hpp"

namespace gs {

struct HybridSolverOptions {
  bool use_isomorphism = false;
  DcfrParams dcfr;
  int num_threads = 0;  // CPU pool participants including the caller (as CpuSolverOptions::num_threads)
  // Pool workers (the caller's QoS is not changed). User-interactive, as CpuSolver: nothing on the critical
  // path waits for a Metal thread (a participant commits, participants poll the shared event; completion
  // handlers only record statistics), and on a loaded machine utility workers lose 30-50% of their
  // throughput (docs/design/m6.md §4; threading.md §5.2 assumed completion-handler-driven feeding).
  ThreadQos qos = ThreadQos::kUserInteractive;
  int batch_rows = 0, river_segments = 0;  // CPU river tasks (CpuSolverOptions)
  // Share of each turn board's river boards solved on the GPU, in [0, 1]; < 0 = the device's default
  // (Metal: kDefaultGpuFraction; CUDA: kDefaultCudaGpuFraction).
  double gpu_fraction = -1;
  // Command buffers (CUDA: streams) per traversal (contiguous turn ranges), at most 64; 0 = 4 (Metal), 8 (CUDA).
  int gpu_parts = 0;
  // Persistent threadgroups per command buffer; 0 = 128 (Metal), one wave of resident blocks (CUDA:
  // multiprocessors x blocks per multiprocessor). Neither this nor gpu_parts changes any value.
  int gpu_threadgroups = 0;
  int gpu_threads = 0;       // threads per threadgroup (multiple of 32, 64..1024); 0 = 256
  int gpu_lanes = 0;         // terminals evaluated together (1, 2, 4); 0 = the most that fit in threadgroup memory
  // Devices with their own memory (CUDA): bytes of device memory the hybrid may use (offloaded boards'
  // storage, programs, items, outputs, workspaces). gpu_fraction is lowered to the largest share that fits
  // (gpu_fraction() reports it); if not even one river board fits, the constructor throws std::runtime_error.
  // 0 = the device's free memory at construction less a reserve (CudaDevice: max(256 MiB, 5% of the total)),
  // which depends on what else runs on the GPU: set it for a reproducible board split. A budget above the free
  // memory is capped to it. Ignored by Metal (unified memory: the arena is the GPU's buffer).
  size_t gpu_memory_budget = 0;
  // Evaluations under the average profile (best_response_values, current_values, root_values, average_cfv)
  // run the GPU's river boards on the device when it can (CUDA: from the resident shards, so nothing is copied
  // back; docs/design/eng_gpu_br.md); false, or a device without evaluation kernels (Metal), runs them on the
  // CPU after syncing the shards' cumulative strategies back. Changes values only in the last bits
  // (set_gpu_evaluation switches it between calls).
  bool gpu_evaluation = true;
  // As CpuSolverOptions::average_start. Needs a device whose kernel can skip the average (CUDA; Metal:
  // throws).
  uint32_t average_start = 0;
  bool pair_average = false;  // as CpuSolverOptions::pair_average; same devices as average_start
  // As CpuSolverOptions::compact_average (also a third less device memory per board); same devices as
  // average_start. set_locks throws std::logic_error if it locks rows on the device's boards.
  bool compact_average = false;
  // Public chance sampling of training iterations (CpuSolverOptions::sampling; docs/design/mc15a.md,
  // mc15b.md): each iteration trains the drawn turn / river boards only, the device's share of them on the
  // device (its resident shards stay as at full width; only the drawn boards' items run). Requires
  // use_isomorphism = false. Default off: the full-width hybrid, unchanged.
  ChanceSampling sampling;
};
// Default share of the river boards on the GPU: Metal (unified memory; CPU and GPU share the SoC, m6.md §5),
// and CUDA (a discrete GPU several times faster than the CPU on river subtrees; mp_p4b_tuning.md).
inline constexpr double kDefaultGpuFraction = 0.35;
inline constexpr double kDefaultCudaGpuFraction = 0.9;

// Cumulative statistics of training traversals that used the GPU (reset_stats() clears them).
struct HybridStats {
  int64_t traversals = 0;     // training traversals with GPU work
  int participants = 0;       // CPU pool size
  double river_wall_s = 0;    // wall time of the river level (from the GPU submission to its last task)
  double cpu_river_s = 0;     // participant time in CPU river tasks
  double cpu_offload_s = 0;   // participant time in the f64 sums of GPU results, waiting included
  double cpu_wait_s = 0;      // participant time blocked waiting for GPU parts
  // Command buffers: Metal's; CUDA's are the parts' stream work between two events (reach copy, kernel; the
  // kernel writes the output rows to host memory), timed in host time through a calibrated clock
  // (src/cuda/cuda_device.hpp).
  double gpu_exec_s = 0;      // sum over command buffers of GPU execution time (GPUEndTime - GPUStartTime)
  double gpu_busy_s = 0;      // sum over traversals of the union of their command buffers' execution intervals
  // Per traversal: host commit of its first command buffer -> the earliest GPU start of its command buffers;
  // includes the wait for the GPU (queueing, other processes' time slices).
  double gpu_start_latency_max_s = 0, gpu_start_latency_sum_s = 0;
  int64_t command_buffers = 0;
  double submit_s = 0;        // CPU time inside submission (encode + commit)
  int64_t gpu_boards = 0, total_boards = 0;  // river boards per traversal on the GPU / in total
};

namespace hybrid {

template <class Device>
class HybridSolver final : public Solver {
 public:
  // Same arguments as CpuSolver. Throws std::invalid_argument on inconsistent inputs and std::runtime_error
  // if the device is unavailable or cannot hold the arena / shards (Metal: the device's maximum buffer
  // length; CUDA: gpu_memory_budget or the free device memory holds no river board, or an allocation fails).
  HybridSolver(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
               HybridSolverOptions opts = {});
  HybridSolver(ActionTree&&, std::vector<Card>, std::array<PrivateHands, 2>, HybridSolverOptions = {}) = delete;
  ~HybridSolver() override;

  const char* backend() const override { return "hybrid"; }
  int num_threads() const override;

  void iterate(int n = 1) override;  // returns once all GPU work of the iterations has completed
  uint32_t iterations() const override;

  std::array<double, 2> best_response_values() override;
  std::array<double, 2> current_values() override;
  RootValues root_values() override;
  void set_num_threads(int n) override;  // the CPU pool (rebuilt between iterations)
  void set_qos(ThreadQos qos) override;   // the CPU pool's workers
  bool average_cfv(int player, const CfvSink& sink) override;  // on the CPU, like root_values()

  const ActionTree& tree() const override;
  const TreeLayout& layout() const override;
  const std::vector<Hole>& hands(int p) const override;
  const std::vector<float>& initial_weights(int p) const override;
  double num_combinations() const override;

  using Solver::average_strategy;
  void average_strategy(NodeRef at, float* out) const override;
  void current_strategy(NodeRef at, float* out) const override;
  void set_average_strategy(NodeRef at, const float* strategy) override;
  // Solver::set_locks (E10): the engine's regret fix-up on the host arena (Metal works on it in place); a device
  // with its own memory (CUDA) rewrites its copies of the locked rows on its boards after every training
  // traversal. Best responses with locked rows on such a device's boards run on the CPU. The device's copies
  // count against the device memory budget (gpu_memory_budget, at most the device's available memory); when
  // they do not fit, set_locks throws std::bad_alloc and nothing changes.
  void set_locks(const std::vector<NodeLock>& locks) override;
  size_t locked_rows() const override;
  // Bucket-tied training (gpusolver/solver_tied.hpp): the device trains its river boards in the traversals.
  TiedAccess* tied_access() override;

  size_t arena_bytes() const override;
  // Host memory: arena + CPU tables / workspaces + the GPU device's host buffers (gpu_host_buffer_bytes()).
  size_t memory_bytes() const override;

  // ---- Solver state (gs.sol/2 Full saves and continuing them, E7c; as CpuSolver's) ----
  // The whole training state is the arena's kRegret and kCumStrategy regions (layout() offsets, f32 rows) plus
  // the iteration counter. state_arena() returns the host arena for writing: current (a device with its own
  // memory first copies its shards back, so a partial write keeps the rest) and marked as written, so the next
  // iterate() or device evaluation sends the shards to the device first (Metal works on the arena in place).
  // Write both regions through it, then set_iterations(t): the next iterate() continues as if the solve had
  // never stopped (DCFR's discounts follow the counter; scratch rows are rewritten by every traversal), so a
  // hybrid continuation equals the hybrid run that never stopped bitwise for the same configuration (board
  // split, i.e. gpu_fraction and gpu_memory_budget). Between iterate calls; call state_arena() again after any
  // iterate() before writing.
  Arena& state_arena();
  void set_iterations(uint32_t t);
  bool average_ahead() const;  // as CpuSolver's
  void set_average_ahead(bool ahead);
  // As CpuSolver::advance_iterations (public chance sampling over several solvers; between iterate calls).
  void advance_iterations(uint32_t t);

  // ---- Introspection (tests, benchmarks) ----
  // The arena, current: with a device that keeps shards in its own memory, arena() and evaluations on the CPU
  // first copy them back (sync_shards_to_host; Metal works in place). Strategy reads (average_strategy,
  // current_strategy) copy back only the row of the instance they read, once per iteration, and after
  // kRowSyncLimit rows of a half in one iteration (a walk over every instance: saves) the whole half
  // (docs/design/eng_hybrid_query_copy.md).
  const Arena& arena() const;
  static constexpr int kRowSyncLimit = 1024;
  bool gpu_enabled() const;  // false: CPU-only (river root, or no board on the GPU)
  double gpu_fraction() const;  // effective: GPU river boards / all river boards
  int gpu_lanes() const;        // effective terminal lanes (0 if CPU-only)
  // Evaluations on the device (HybridSolverOptions::gpu_evaluation): effective (false without a GPU or on a
  // device without evaluation kernels); the setter applies from the next evaluation.
  bool gpu_evaluation() const;
  void set_gpu_evaluation(bool on);
  HybridStats stats() const;
  void reset_stats();
  // GPU buffers we allocate (programs, items, outputs, workspaces, tables; CUDA: also the resident shards and
  // reach rows): host memory on Metal (unified), device memory (VRAM) on CUDA.
  size_t gpu_buffer_bytes() const;
  // The part of the GPU device's allocations that is host memory, counted by memory_bytes(): all of
  // gpu_buffer_bytes() on unified memory (Metal); on CUDA the pinned staging and output buffers.
  size_t gpu_host_buffer_bytes() const;
  std::string gpu_device() const;   // the device's name ("" if CPU-only)

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace hybrid

namespace metal {
class MetalDevice;
}
namespace cuda {
class CudaDevice;
}

// The build's native GPU device; its instantiation lives in the device's library (gpusolver_metal,
// gpusolver_cuda_hybrid; CMake: link gpusolver_gpu). Metal and CUDA are never both on (CUDA is not supported
// on macOS).
#if defined(GPUSOLVER_HAS_METAL) && GPUSOLVER_HAS_METAL
using NativeDevice = metal::MetalDevice;
#define GPUSOLVER_HAS_GPU_DEVICE 1
#elif defined(GPUSOLVER_HAS_CUDA) && GPUSOLVER_HAS_CUDA
using NativeDevice = cuda::CudaDevice;
#define GPUSOLVER_HAS_GPU_DEVICE 1
#else
#define GPUSOLVER_HAS_GPU_DEVICE 0
#endif
// True if the build has a native GPU device (gs::HybridSolver exists). Whether the machine has one is known
// only at run time: HybridSolver's constructor throws std::runtime_error without it (callers fall back to cpu).
inline constexpr bool kHasGpuDevice = GPUSOLVER_HAS_GPU_DEVICE != 0;

#if GPUSOLVER_HAS_GPU_DEVICE
extern template class hybrid::HybridSolver<NativeDevice>;
using HybridSolver = hybrid::HybridSolver<NativeDevice>;
#endif

}  // namespace gs
