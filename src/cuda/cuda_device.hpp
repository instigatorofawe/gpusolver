// CudaDevice: the hybrid backend's GpuDevice on NVIDIA GPUs (src/hybrid/gpu_device.hpp; docs/design/
// multiplatform.md §5.2, mp_p4b.md). Plain C++ header; the implementation (cuda_device.cpp) is host C++ over
// the CUDA runtime and the kernels' launch API (cuda/launch.h), compiled by clang.
//
// GPU-resident shards (§5.2): a discrete GPU cannot work on the CPU arena in place, so the device keeps its own
// packed copy of the offloaded boards' river regrets and cumulative strategies (resident_layout.hpp) in device
// memory for the whole solve, and the program tables rebased onto it. Per training traversal and part:
//   host -> device  the part's reach rows (parent turn chance nodes x the part's turn boards), gathered into a
//                   pinned staging buffer and copied with one cudaMemcpyAsync;
//   kernel          river_train over the part's items (persistent blocks, its own workspace and counter);
//   device -> host  the part's root cfv rows into a pinned buffer (out_rows()), then the part's completion
//                   event, so poll(part) covers the copy.
// One stream per part. The shards come back to the arena only before the host reads it
// (sync_shards_to_host: evaluation, strategies, saving) and go forward after it wrote it
// (sync_shards_to_device: set_average_strategy), in pinned chunks of at most 64 MiB.
//
// Completion: poll(part) is cudaEventQuery on the part's end event. A completion thread waits for every
// submission in order (blocking-sync events, so it sleeps) and records its timings into the CompletionLog,
// as Metal's completion handlers do; execution times come from timing events relative to an anchor event
// recorded at the start of each traversal.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

#include "hybrid/gpu_device.hpp"

namespace gs::cuda {

class CudaDevice {
 public:
  // Nothing maps the arena (the shards are copies), so one OS page is enough.
  static constexpr size_t kArenaAlignment = 4096;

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
  // Records the arena and the shard map; the device copy is made in upload_tables (the packing needs the
  // tables). Throws std::runtime_error if an allocation fails.
  void allocate_shards(Arena& arena, const hybrid::ShardMap& shards);
  void upload_tables(const hybrid::RiverTables& tables);
  double submit(int part, int p, const hybrid::RiverParams& prm, std::span<const hybrid::ByteRange> reach);
  void settle() {}
  bool poll(int part) const;
  const float* out_rows() const { return out_; }
  void sync_shards_to_host();
  void sync_shards_to_device();
  size_t buffer_bytes() const { return bytes_; }

  // Test hooks (process-wide counters).
  static inline std::atomic<int64_t> shard_syncs_to_host{0}, shard_syncs_to_device{0};

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  const float* out_ = nullptr;
  size_t bytes_ = 0;
};

}  // namespace gs::cuda
