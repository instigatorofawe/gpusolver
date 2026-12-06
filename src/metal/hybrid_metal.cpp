// gs::HybridSolver on Apple GPUs: the portable orchestration instantiated over MetalDevice. Plain C++ (the
// Objective-C++ is in metal_device.mm).
#include "hybrid/hybrid_solver_impl.hpp"
#include "metal/metal_device.hpp"

namespace gs::hybrid {
template class HybridSolver<metal::MetalDevice>;
}  // namespace gs::hybrid
