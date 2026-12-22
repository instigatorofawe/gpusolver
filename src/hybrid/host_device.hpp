// HostDevice: a test-only GpuDevice that runs the river training program (river_program.hpp) on one CPU
// thread, so HybridSolver<Device>'s orchestration is tested on every platform (tests/test_hybrid_host.cpp).
//
// * Asynchronous like a GPU: submit() queues the part for a worker thread, which runs its items in order,
//   then signals the part (poll) and records its completion in the CompletionLog.
// * The program's arithmetic is CpuSolver's: regret matching, DCFR updates and opponent sums element by
//   element as in solver_cpu.cpp (no contraction), the terminals with the CPU's showdown_scan<4> /
//   fold_scan<4> / showdown_scan_raked<4> on the program's 4-lane groups. So with every river board offloaded
//   (gpu_fraction 1) a solve is bitwise CpuSolver's with one river segment.
// * Evaluation modes (gpu_device.hpp, kEvaluationModes; RiverParams::mode): best response and average values
//   with CpuSolver's kBestResponse / kAverage arithmetic, so with every river board offloaded an evaluation is
//   bitwise CpuSolver's too. An evaluation reads the device's cumulative strategies and leaves the host's
//   copies as they are (resident: not poisoned).
// * Memory models (template parameter):
//   - BasicHostDevice<false> (HostDevice): zero-copy, like Metal: the program runs on the arena in place.
//   - BasicHostDevice<true> (ResidentHostDevice): GPU-resident shards exactly as CudaDevice lays them out
//     (§5.2, src/hybrid/resident_layout.hpp): the offloaded boards' regrets / cumulative strategies packed by
//     slot (copied at upload_tables / sync_shards_to_device), per-traverser reach rows (the part's rows that
//     the reach ranges of each submit() cover, copied at submit), and the program tables rebased onto them.
//     Its buffers are NaN wherever nothing was copied. While the device owns the shards, the host's copies
//     are NaN too, until sync_shards_to_host() (per half: a half that was not synced stays NaN; per row with
//     sync_rows_to_host(): only those rows). So a missing
//     shard or reach range, a wrong rebasing, or a host read without a sync (or of the wrong half), turns the
//     results into NaN instead of passing silently.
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
  static constexpr bool kEvaluationModes = true;
  static constexpr bool kSkipAverage = true;

  explicit BasicHostDevice(CompletionLog& log);
  ~BasicHostDevice();  // drains the queue
  BasicHostDevice(const BasicHostDevice&) = delete;
  BasicHostDevice& operator=(const BasicHostDevice&) = delete;

  std::string name() const { return Resident ? "host (resident shards)" : "host"; }
  // Apple GPUs' threadgroup memory (the same lane choice); resident: no memory limit of its own (only
  // HybridSolverOptions::gpu_memory_budget applies) unless memory_capacity is set.
  DeviceLimits limits() const;
  int load_kernel(int lanes, bool raked);
  void allocate_shards(Arena& arena, const ShardMap& shards);
  void upload_tables(const RiverTables& tables);
  double submit(int part, int p, const RiverParams& prm, std::span<const ByteRange> reach);
  // Public chance sampling (gpu_device.hpp, active list): copied; training submits with RiverParams::active
  // run its entries (resident: the reach rows of their turns are copied at submit, the output rows back per
  // item).
  void set_active_items(std::span<const ActiveItem> list);
  void settle() {}
  bool poll(int part) const;
  const float* out_rows() const;
  void sync_shards_to_host() { sync_shards_to_host(kShardsAll); }
  void sync_shards_to_device() { sync_shards_to_device(kShardsAll); }
  void sync_shards_to_host(ShardHalves halves);  // per half (gpu_device.hpp)
  void sync_shards_to_device(ShardHalves halves);
  // Row syncs (gpu_device.hpp): resident, copies these arena ranges (each inside one shard segment) back and
  // keeps them current on the host until the next training submit poisons them again; zero-copy, counts only.
  void sync_rows_to_host(std::span<const ByteRange> rows);
  size_t buffer_bytes() const;
  // Node locking (gpu_device.hpp, E10): resident, the locked rows' copies in the packed storage are rewritten
  // from the values given to set_locked_rows() (modelled as CudaDevice's table and values: they count in
  // buffer_bytes() and the ledger, against the budget, and honour the ledger's fail_after); zero-copy, no-ops (the
  // engine writes the arena itself).
  void set_locked_rows(std::span<const ByteRange> rows, std::span<const float> values, size_t budget);
  void apply_locked_rows();
  static inline std::atomic<int64_t> locked_row_applies{0};  // apply_locked_rows calls with rows (tests)

  // Test hooks (process-wide). fail_after: >= 0 makes the part submitted after that many more submissions
  // fail (recorded as failed, never signalled), and every later one; < 0 (default) never.
  static inline std::atomic<int> fail_after{-1};
  // Resident: a modelled device memory of this many bytes shared by the process's resident devices (0 = no
  // limit): memory_available = capacity - DeviceMemoryLedger::in_use() at construction, as CudaDevice reads
  // its free memory. The device takes the ledger's setup gate like CudaDevice and honours its
  // fail_after hook (src/hybrid/device_memory.hpp).
  static inline std::atomic<size_t> memory_capacity{0};
  static inline std::atomic<int64_t> shard_syncs_to_host{0}, shard_syncs_to_device{0};
  // Resident: bytes the syncs copied, per direction.
  static inline std::atomic<int64_t> shard_bytes_to_host{0}, shard_bytes_to_device{0};
  // sync_rows_to_host: calls, ranges and bytes (bytes: resident only; not in the shard_* counters).
  static inline std::atomic<int64_t> row_syncs_to_host{0}, rows_to_host{0}, row_bytes_to_host{0};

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
