// GPU limits for estimate() in builds without a GPU backend (Linux until CUDA, docs/design/multiplatform.md).
#include "spot/spot.hpp"

namespace gs::spot {

uint64_t gpu_max_buffer_bytes() { return 0; }

}  // namespace gs::spot
