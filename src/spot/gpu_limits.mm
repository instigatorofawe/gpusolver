// GPU limits for estimate() (hybrid backend): the arena is one MTLBuffer, so it must fit maxBufferLength.
#include "spot/spot.hpp"

#if GPUSOLVER_HAS_METAL
#import <Metal/Metal.h>
#endif

namespace gs::spot {

uint64_t gpu_max_buffer_bytes() {
#if GPUSOLVER_HAS_METAL
  static const uint64_t cached = [] {
    @autoreleasepool {
      id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
      return dev ? uint64_t(dev.maxBufferLength) : uint64_t{0};
    }
  }();
  return cached;
#else
  return 0;
#endif
}

}  // namespace gs::spot
