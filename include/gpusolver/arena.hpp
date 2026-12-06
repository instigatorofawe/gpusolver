// Page-aligned arena for all per-node solver arrays.
//
// The arena is allocated once at setup through an ArenaAllocator hook. Its base is aligned to
// kArenaPageSize (see below; 16 KiB on macOS) and its size is a multiple of it, so the Metal
// backend can wrap it zero-copy (newBufferWithBytesNoCopy) or supply its own allocator. The core library
// does not depend on Metal: the default allocator is anonymous mmap (zero-filled, lazily committed).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "gpusolver/platform.hpp"

namespace gs {

// The native GPU device's alignment requirement for the arena (GpuDevice::kArenaAlignment,
// src/hybrid/gpu_device.hpp): MetalDevice wraps it zero-copy with newBufferWithBytesNoCopy, which needs
// 16 KiB. CudaDevice (P4b) copies shards and maps nothing (CudaDevice::kArenaAlignment = 4096: one OS page,
// which the OS page term below already gives; a later cudaHostRegister mode would need the same). The core
// cannot see the device, so the value is repeated here; HybridSolver<Device> static_asserts that
// kArenaPageSize is a multiple of Device::kArenaAlignment.
#if defined(GPUSOLVER_HAS_METAL) && GPUSOLVER_HAS_METAL
inline constexpr size_t kGpuArenaAlignment = 16384;
#else
inline constexpr size_t kGpuArenaAlignment = 0;
#endif
// Arena base alignment and size granule: max(the target's minimum OS page, the GPU backend's need).
// 16 KiB on macOS (unchanged), 4 KiB on Linux / Windows x86-64.
inline constexpr size_t kArenaPageSize = std::max(platform::PlatformTraits::kMinOsPage, kGpuArenaAlignment);
inline constexpr size_t kRowAlign = 64;  // every row / array starts on a 64-byte boundary

constexpr size_t round_up(size_t x, size_t a) { return (x + a - 1) / a * a; }

struct ArenaAllocator {
  // Must return kArenaPageSize-aligned, zero-filled memory of `bytes` (a multiple of kArenaPageSize),
  // or nullptr on failure.
  void* (*allocate)(size_t bytes, void* user) = nullptr;
  void (*deallocate)(void* ptr, size_t bytes, void* user) = nullptr;
  void* user = nullptr;
};

// mmap-based allocator (zero-filled, page-aligned).
ArenaAllocator default_arena_allocator();

class Arena {
 public:
  Arena() = default;
  // Allocates round_up(bytes, kArenaPageSize) bytes. Throws std::bad_alloc on failure.
  explicit Arena(size_t bytes, ArenaAllocator alloc = default_arena_allocator());
  ~Arena() { release(); }
  Arena(Arena&& o) noexcept { *this = static_cast<Arena&&>(o); }
  Arena& operator=(Arena&& o) noexcept;
  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;

  std::byte* data() { return data_; }
  const std::byte* data() const { return data_; }
  size_t size() const { return size_; }

  template <class T>
  T* at(size_t byte_offset) {
    return reinterpret_cast<T*>(data_ + byte_offset);
  }
  template <class T>
  const T* at(size_t byte_offset) const {
    return reinterpret_cast<const T*>(data_ + byte_offset);
  }

  // Zero [offset, offset + bytes) (e.g. to reset regrets between solves).
  void zero(size_t offset, size_t bytes);

 private:
  void release();
  std::byte* data_ = nullptr;
  size_t size_ = 0;
  ArenaAllocator alloc_{};
};

}  // namespace gs
