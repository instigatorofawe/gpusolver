// GPU limits for estimate() (hybrid backend) on CUDA (spot.hpp, GpuLimits): the hybrid keeps the offloaded
// boards resident in device memory, so what matters is the free memory (less CudaDevice's reserve) and the
// launch shape that sizes the workspaces. Read fresh on every call (the free memory changes); the first call
// initializes the CUDA runtime (a context on device 0, ~0.1-0.3 s).
#include <atomic>

#include "cuda/cuda_device.hpp"
#include "cuda/launch.h"
#include "gpusolver/solver_hybrid.hpp"
#include "spot/spot.hpp"

namespace gs::spot {

namespace {
std::atomic<int> g_multiprocessors{0};  // set by gpu_limits() before `threadgroups` can be called

// CudaDevice::default_threadgroups for the default 256 threads: one wave of resident blocks.
int cuda_threadgroups(int lanes, bool raked, uint32_t concat_stride) {
  int per_sm = 0;
  if (cuda::river_blocks_per_sm(lanes, raked, 256, concat_stride, &per_sm) != cudaSuccess) {
    (void)cudaGetLastError();
    return 0;
  }
  return per_sm * g_multiprocessors;
}
}  // namespace

GpuLimits gpu_limits() {
  GpuLimits g;
  if (cuda::device_count() == 0) return g;
  cuda::DeviceInfo info;
  if (cuda::device_info(0, &info) != cudaSuccess) {
    (void)cudaGetLastError();
    return g;
  }
  g.device = info.name;
  g.resident = true;
  g.memory_total = info.total_bytes;
  g.memory_available = cuda::CudaDevice::available_for_hybrid(info.free_bytes, info.total_bytes);
  g.default_fraction = cuda::CudaDevice::kDefaultGpuFraction;
  g.default_parts = cuda::CudaDevice::kDefaultGpuParts;
  g.max_threadgroup_memory = info.max_smem_per_block;
  g_multiprocessors = info.multiprocessors;
  g.threadgroups = cuda_threadgroups;
  // The automatic backend rule (eng_followups.md §2; RTX 5070 + Ryzen 9700X, 32 MB of L3): the hybrid lost on
  // a 10 MB turn spot (0.54x) and won on 57 MB (2.2x) and 87 MB (3.4x) ones (mp_p4b_tuning.md). The
  // narrow-range rule is not measured on CUDA yet: off.
  g.min_arena_per_cache = 1;
  g.min_hands = 0;
  return g;
}

uint64_t gpu_max_buffer_bytes() { return 0; }  // no single-buffer limit: the shards are copies

}  // namespace gs::spot
