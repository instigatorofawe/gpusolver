// MC11c step 2: the full-width trainer's engine factory (fw_engines.hpp; work unit U3).
#include "mccfr_engine/fw_engines.hpp"

#include <algorithm>
#include <cstdint>
#include <stdexcept>

#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"

namespace gs::mccfr::nlhe {

bool fw_backend_available(const std::string& backend) {
  if (backend == "cpu") return true;
  if (backend == "hybrid") return kHasGpuDevice;
  return false;
}

std::unique_ptr<Solver> make_fw_engine(const FwEngineOptions& o, const ActionTree& tree, std::vector<Card> board,
                                       std::array<PrivateHands, 2> hands, int engines_total) {
  if (o.make_solver) return o.make_solver(tree, std::move(board), std::move(hands));
  if (o.backend == "hybrid") {
#if GPUSOLVER_HAS_GPU_DEVICE
    HybridSolverOptions ho;
    ho.use_isomorphism = false;
    ho.num_threads = o.threads;
    ho.gpu_fraction = o.gpu_fraction;
    if (o.gpu_memory_gb > 0)
      ho.gpu_memory_budget = size_t(o.gpu_memory_gb * double(uint64_t(1) << 30) / double(std::max(engines_total, 1)));
    return std::make_unique<HybridSolver>(tree, std::move(board), std::move(hands), ho);
#else
    (void)engines_total;
    throw std::invalid_argument("full-width trainer: this build has no GPU device (backend hybrid)");
#endif
  }
  if (o.backend != "cpu") throw std::invalid_argument("full-width trainer: backend cpu or hybrid, not " + o.backend);
  CpuSolverOptions co;
  co.use_isomorphism = false;
  co.num_threads = o.threads;
  return std::make_unique<CpuSolver>(tree, std::move(board), std::move(hands), co);
}

}  // namespace gs::mccfr::nlhe
