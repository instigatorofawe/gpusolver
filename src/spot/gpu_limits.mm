// GPU limits for estimate() (hybrid backend) on Metal: unified memory, so the arena itself is the GPU's
// buffer and must fit maxBufferLength (spot.hpp, GpuLimits).
#include "gpusolver/solver_hybrid.hpp"  // kDefaultGpuFraction
#include "spot/spot.hpp"

#if GPUSOLVER_HAS_METAL
#import <Metal/Metal.h>
#endif

namespace gs::spot {

GpuLimits gpu_limits() {
#if GPUSOLVER_HAS_METAL
  static const GpuLimits cached = [] {
    GpuLimits g;
    @autoreleasepool {
      id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
      if (!dev) return g;
      g.device = dev.name.UTF8String ? dev.name.UTF8String : "Metal GPU";
      g.max_buffer_bytes = uint64_t(dev.maxBufferLength);
      g.max_threadgroup_memory = uint64_t(dev.maxThreadgroupMemoryLength);
      g.default_fraction = kDefaultGpuFraction;
      g.default_parts = 4;
      // The automatic backend rule (eng_followups.md §2; M4 Pro, 36 MB of last-level cache): the hybrid
      // (f = 0.35) lost on every turn spot up to 93 MB and on flops of 0.16-0.27 GB, broke even near 0.3-0.7
      // GB and won from 0.8 GB with >= 119 hands per range; with 43 / 19 hands it lost at 1.8 GB.
      g.min_arena_per_cache = 16;
      g.min_hands = 64;
    }
    return g;
  }();
  return cached;
#else
  return {};
#endif
}

uint64_t gpu_max_buffer_bytes() { return gpu_limits().max_buffer_bytes; }

}  // namespace gs::spot
