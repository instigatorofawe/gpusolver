// MetalDevice: the hybrid backend's GpuDevice on Apple GPUs (src/hybrid/gpu_device.hpp; docs/design/m6.md).
//
// Unified memory: the river training kernel (shaders/river_solve.metal) reads the turn chance reach rows and
// reads / writes the river regrets and cumulative strategies in place in the CPU arena, through one no-copy
// buffer over the whole arena; the CPU reads the root cfv rows straight from a shared buffer. So the shards
// never leave the arena (sync_shards_to_host / _to_device are no-ops) and submit() ignores the reach ranges.
//
// Per part and traversal: one command buffer (+ compute encoder) over the part's items, signalling a shared
// event that poll() reads; completion handlers (Metal's threads) only record timings into the CompletionLog.
//
// Plain C++ header (the Metal objects live behind a pimpl in metal_device.mm).
#pragma once

#include <cstddef>
#include <memory>
#include <span>
#include <string>

#include "hybrid/gpu_device.hpp"

namespace gs::metal {

class MetalDevice {
 public:
  // newBufferWithBytesNoCopy needs a 16 KiB-aligned base (Apple Silicon's page) and length.
  static constexpr size_t kArenaAlignment = 16384;

  // Throws std::runtime_error if Metal is unavailable.
  explicit MetalDevice(hybrid::CompletionLog& log);
  ~MetalDevice();  // waits until every committed command buffer's completion handler has run
  MetalDevice(const MetalDevice&) = delete;
  MetalDevice& operator=(const MetalDevice&) = delete;

  std::string name() const;
  hybrid::DeviceLimits limits() const;
  int load_kernel(int lanes, bool raked);
  // The whole arena, zero-copy. Throws std::runtime_error beyond the device's maxBufferLength.
  void allocate_shards(Arena& arena, const hybrid::ShardMap& shards);
  void upload_tables(const hybrid::RiverTables& tables);
  double submit(int part, int p, const hybrid::RiverParams& prm, std::span<const hybrid::ByteRange> reach);
  // Public chance sampling (gpu_device.hpp, active list): written into a shared buffer the kernel reads.
  void set_active_items(std::span<const hybrid::ActiveItem> list);
  void settle();
  bool poll(int part) const;
  const float* out_rows() const { return out_; }
  void sync_shards_to_host() {}
  void sync_shards_to_device() {}
  size_t buffer_bytes() const { return bytes_; }

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  const float* out_ = nullptr;
  size_t bytes_ = 0;
};

}  // namespace gs::metal
