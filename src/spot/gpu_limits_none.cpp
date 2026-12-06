// GPU limits for estimate() in builds without a GPU backend (spot.hpp, GpuLimits): no device.
#include "spot/spot.hpp"

namespace gs::spot {

GpuLimits gpu_limits() { return {}; }

uint64_t gpu_max_buffer_bytes() { return 0; }

}  // namespace gs::spot
