// HostDevice: a test-only GpuDevice that runs the river training program (river_program.hpp) on one CPU
// thread, so HybridSolver<Device>'s orchestration is tested on every platform (tests/test_hybrid_host.cpp).
//
// * Asynchronous like a GPU: submit() queues the part for a worker thread, which runs its items in order,
//   then signals the part (poll) and records its completion in the CompletionLog.
// * The program's arithmetic is CpuSolver's: regret matching, DCFR updates and opponent sums element by
//   element as in solver_cpu.cpp (no contraction), the terminals with the CPU's showdown_scan<4> /
//   fold_scan<4> / showdown_scan_raked<4> on the program's 4-lane groups. So with every river board offloaded
//   (gpu_fraction 1) a solve is bitwise CpuSolver's with one river segment.
// * Memory models (template parameter):
//   - BasicHostDevice<false> (HostDevice): zero-copy, like Metal: the program runs on the arena in place.
//   - BasicHostDevice<true> (ResidentHostDevice): GPU-resident shards exactly as CudaDevice lays them out
//     (§5.2, src/hybrid/resident_layout.hpp): the offloaded boards' regrets / cumulative strategies packed by
//     slot (copied at upload_tables / sync_shards_to_device), per-traverser reach rows (the part's rows that
//     the reach ranges of each submit() cover, copied at submit), and the program tables rebased onto them.
//     Its buffers are NaN wherever nothing was copied. While the device owns the shards, the host's copies
//     are NaN too, until sync_shards_to_host(). So a missing shard or reach range, a wrong rebasing, or a host
//     read without a sync, turns the results into NaN instead of passing silently.
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <span>
#include <string>

#include "gpusolver/solver_hybrid.hpp"
#include "hybrid/gpu_device.hpp"

namespace gs::hybrid {

template <bool Resident>
class BasicHostDevice {
 public:
  static constexpr size_t kArenaAlignment = 64;

  explicit BasicHostDevice(CompletionLog& log);
  ~BasicHostDevice();  // drains the queue
  BasicHostDevice(const BasicHostDevice&) = delete;
  BasicHostDevice& operator=(const BasicHostDevice&) = delete;

  std::string name() const { return Resident ? "host (resident shards)" : "host"; }
  // Apple GPUs' threadgroup memory (the same lane choice); resident: no memory limit of its own (only
  // HybridSolverOptions::gpu_memory_budget applies).
  DeviceLimits limits() const { return {32768, Resident, 0}; }
  int load_kernel(int lanes, bool raked);
  void allocate_shards(Arena& arena, const ShardMap& shards);
  void upload_tables(const RiverTables& tables);
  double submit(int part, int p, const RiverParams& prm, std::span<const ByteRange> reach);
  void settle() {}
  bool poll(int part) const;
  const float* out_rows() const;
  void sync_shards_to_host();
  void sync_shards_to_device();
  size_t buffer_bytes() const;

  // Test hooks (process-wide). fail_after: >= 0 makes the part submitted after that many more submissions
  // fail (recorded as failed, never signalled), and every later one; < 0 (default) never.
  static inline std::atomic<int> fail_after{-1};
  static inline std::atomic<int64_t> shard_syncs_to_host{0}, shard_syncs_to_device{0};

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

using HostDevice = BasicHostDevice<false>;
using ResidentHostDevice = BasicHostDevice<true>;

// Instantiated in host_device.cpp.
extern template class HybridSolver<HostDevice>;
extern template class HybridSolver<ResidentHostDevice>;

}  // namespace gs::hybrid
