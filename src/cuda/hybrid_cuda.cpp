// gs::HybridSolver on NVIDIA GPUs: the portable orchestration instantiated over CudaDevice (plain C++; the
// kernels are behind cuda/launch.h).
#include "cuda/cuda_device.hpp"
#include "hybrid/hybrid_solver_impl.hpp"

namespace gs::hybrid {
template class HybridSolver<cuda::CudaDevice>;
}  // namespace gs::hybrid
