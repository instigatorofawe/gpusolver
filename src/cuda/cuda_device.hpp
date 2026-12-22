// CudaDevice: the hybrid backend's GpuDevice on NVIDIA GPUs (src/hybrid/gpu_device.hpp; docs/design/
// multiplatform.md §5.2, mp_p4b.md). Plain C++ header; the implementation (cuda_device.cpp) is host C++ over
// the CUDA runtime and the kernels' launch API (cuda/launch.h), compiled by clang.
//
// GPU-resident shards (§5.2): a discrete GPU cannot work on the CPU arena in place, so the device keeps its
// own packed copy of the offloaded boards' river regrets and cumulative strategies (resident_layout.hpp) in
// device memory for the whole solve, and the program tables rebased onto it. Per training traversal and part:
//   host -> device  the part's reach rows (parent turn chance nodes x the part's turn boards), gathered into
//   a
//                   pinned staging buffer and copied with one cudaMemcpyAsync (after the part's start event);
//   kernel          river_train over the part's items (persistent blocks, its own workspace and counter);
//                   sampled traversals (public chance sampling, MC15b): over the part's active-list entries,
//                   copied with the reach rows (16 bytes per item); only the drawn turns' reach rows are
//                   gathered, but the copy spans the part's turn range (rows of undrawn turns between drawn
//                   ones go along stale and are never read);
//   device -> host  the kernel writes the part's root cfv rows straight into pinned, mapped host memory
//                   (out_rows(); zero-copy over PCIe while it runs, no copy at the end of the part), and the
//                   part's completion event follows the kernel, so poll(part) covers the writes.
// One stream per part. Evaluation traversals (best response, values) run the same way with an evaluation
// kernel (RiverParams::mode) on the resident shards, so they move nothing but reach and output rows. The
// shards come back to the arena only before the host reads it (sync_shards_to_host: saving, evaluations with
// gpu_evaluation off; per half, so an evaluation moves only the cumulative strategies; a strategy read moves
// only the row it reads, sync_rows_to_host) and go forward after it wrote it (sync_shards_to_device:
// set_average_strategy), through 64 MiB of pinned staging in 4 parallel lanes.
//
// Completion: poll(part) is cudaEventQuery on the part's end event. A completion thread waits for every
// submission in order (blocking-sync events, so it sleeps) and records its timings into the CompletionLog,
// as Metal's completion handlers do. Timings are host steady-clock seconds: submit() returns the host time of
// the part's first enqueue, and the start / end events (the part's whole GPU work, copies included) are
// converted through a calibration event whose completion was observed on the host (renewed every second), so
// the time a part waits for the GPU (queueing, other processes' time slices) counts as start latency, as
// Metal's GPUStartTime does.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

#include "gpusolver/solver_hybrid.hpp"  // kDefaultCudaGpuFraction
#include "hybrid/gpu_device.hpp"

namespace gs::cuda {

class CudaDevice {
 public:
  // Nothing maps the arena (the shards are copies), so one OS page is enough.
  static constexpr size_t kArenaAlignment = 4096;
  // Defaults (docs/design/mp_p4b_tuning.md; RTX 5070 + Ryzen 9700X): a discrete GPU solves river boards
  // several times faster than the CPU, so most of them go to it (gs::kDefaultCudaGpuFraction); 8 parts, so
  // the CPU's sums of the first parts overlap the GPU's later ones.
  static constexpr double kDefaultGpuFraction = kDefaultCudaGpuFraction;
  static constexpr int kDefaultGpuParts = 8;
  // Best responses and average-profile values on the resident shards (gpu_device.hpp, evaluation modes): no
  // shard sync for an evaluation (docs/design/eng_gpu_br.md).
  static constexpr bool kEvaluationModes = true;
  static constexpr bool kSkipAverage = true;

  // Device 0. Throws std::runtime_error if there is no usable CUDA device.
  explicit CudaDevice(hybrid::CompletionLog& log);
  ~CudaDevice();  // waits for all submitted work and its completion records
  CudaDevice(const CudaDevice&) = delete;
  CudaDevice& operator=(const CudaDevice&) = delete;

  std::string name() const;  // "NVIDIA GeForce RTX 5070"
  // Shared memory per block (opt-in limit) for the lane choice; resident, with the free device memory at
  // construction less a reserve (max(256 MiB, 5% of the total)) as memory_available.
  hybrid::DeviceLimits limits() const;
  int load_kernel(int lanes, bool raked);
  // Persistent blocks per part when the options leave it open: one wave, i.e. as many blocks of `threads`
  // threads as fit on the GPU at once (multiprocessors x blocks per multiprocessor for the loaded kernel and
  // its shared memory); 0 if unknown.
  int default_threadgroups(int threads, uint32_t concat_stride) const;
  // Records the arena and the shard map; the device copy is made in upload_tables (the packing needs the
  // tables). Throws std::runtime_error if an allocation fails.
  void allocate_shards(Arena& arena, const hybrid::ShardMap& shards);
  void upload_tables(const hybrid::RiverTables& tables);
  double submit(int part, int p, const hybrid::RiverParams& prm, std::span<const hybrid::ByteRange> reach);
  // Public chance sampling (gpu_device.hpp, active list): written into pinned staging; each sampled part
  // copies its entries to the device with its reach rows (only the drawn turns' rows are gathered).
  void set_active_items(std::span<const hybrid::ActiveItem> list);
  void settle() {}
  bool poll(int part) const;
  const float* out_rows() const { return out_; }
  void sync_shards_to_host() { sync_shards_to_host(hybrid::kShardsAll); }
  void sync_shards_to_device() { sync_shards_to_device(hybrid::kShardsAll); }
  // Per half (gpu_device.hpp): the regrets and the cumulative strategies are one device range each
  // (resident_layout.hpp), so an evaluation that reads only average strategies moves about half the bytes.
  void sync_shards_to_host(hybrid::ShardHalves halves);
  void sync_shards_to_device(hybrid::ShardHalves halves);
  // Row syncs (gpu_device.hpp; docs/design/eng_hybrid_query_copy.md): only these arena ranges (a strategy
  // read's instance), mapped through the layout's segments and copied back through the staging buffer's first
  // lane on copy stream 0 (synchronous; every part has completed).
  void sync_rows_to_host(std::span<const hybrid::ByteRange> rows);
  // Node locking (gpu_device.hpp, E10): the locked rows on this device's boards. set_locked_rows maps the arena
  // ranges into the packed storage, uploads the locked values and a copy table once (into new buffers, swapped
  // in when both uploaded: strong guarantee; counted in buffer_bytes() and the ledger, checked against `budget`,
  // DeviceOutOfMemory when they do not fit), and writes them; apply_locked_rows (after every training
  // traversal) re-runs the copy kernel on the device (no host transfer) and waits for it, so the next submit's
  // kernels read the locked rows.
  void set_locked_rows(std::span<const hybrid::ByteRange> rows, std::span<const float> values, size_t budget);
  void apply_locked_rows();
  static inline std::atomic<int64_t> locked_row_applies{0};  // apply_locked_rows calls with rows (tests)

  // Bucket-tied hooks (gpu_device.hpp; MC11b, tied.cu): the bucket ids of p's hands on this device's boards
  // (kept as a CSR per bucket for the contraction), table expansion into the rows and their contraction. The
  // tied buffers count in buffer_bytes() but not against the memory budget (they are small next to the rows).
  void tied_set_buckets(int p, std::span<const uint32_t> ids, std::span<const uint32_t> boards, uint32_t n_hands,
                        uint32_t buckets);
  void tied_write(int p, std::span<const hybrid::TiedNode> nodes, std::span<const float> table, bool cum, float none);
  void tied_contract(int p, std::span<const hybrid::TiedNode> nodes, std::span<double> out);
  static inline std::atomic<int64_t> tied_writes{0}, tied_contracts{0};  // calls (tests)
  // Test hook: off, HybridSolver takes the generic path (shard syncs around host operations) instead.
  static inline std::atomic<bool> test_tied_hooks_off{false};
  bool tied_hooks_enabled() const { return !test_tied_hooks_off.load(); }

  size_t buffer_bytes() const { return bytes_; }            // device memory (cudaMalloc)
  size_t host_buffer_bytes() const { return host_bytes_; }  // pinned host memory: staging and output buffers

  // The reserve kept free below the device's free memory: max(256 MiB, 5% of the total).
  static constexpr size_t memory_reserve(size_t total_bytes) {
    return std::max(size_t(256) << 20, total_bytes / 20);
  }
  // limits().memory_available for a device with `free_bytes` free of `total_bytes`: the free memory less the
  // reserve (at least 1: 0 would mean "no limit"). Read once per solver, under the process-wide setup gate
  // (src/hybrid/device_memory.hpp), so the free memory already excludes the solvers set up before it.
  static size_t available_for_hybrid(size_t free_bytes, size_t total_bytes);

  // Test hooks (process-wide). Shard sync counters; and a delay (microseconds, 0 = none) each part's stream
  // spends before its start event, as if the GPU were busy with another context. test_free_bytes > 0: the
  // device behaves as if it had at most that many bytes for this process's solvers (less what they hold,
  // DeviceMemoryLedger::in_use()). Allocation failures: DeviceMemoryLedger::fail_after.
  static inline std::atomic<int64_t> shard_syncs_to_host{0}, shard_syncs_to_device{0};
  static inline std::atomic<int64_t> shard_bytes_to_host{0}, shard_bytes_to_device{0};  // bytes copied
  // sync_rows_to_host: calls, ranges and bytes (not in the shard_* counters).
  static inline std::atomic<int64_t> row_syncs_to_host{0}, rows_to_host{0}, row_bytes_to_host{0};
  static inline std::atomic<int> test_start_delay_us{0};
  static inline std::atomic<size_t> test_free_bytes{0};

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  const float* out_ = nullptr;
  size_t bytes_ = 0, host_bytes_ = 0;
};

}  // namespace gs::cuda
