// MC11c step 2 (docs/design/mc11c.md §10, work unit U3): the exact engines the full-width blueprint trainer builds
// per (flop root, flop): CpuSolver (the reference and the Mac path) or the build's HybridSolver (CUDA on the box;
// Metal untested), or a caller's factory (tests: HybridSolver<HostDevice>).
#pragma once

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver.hpp"

namespace gs::mccfr::nlhe {

struct FwEngineOptions {
  // "cpu" (CpuSolver) or "hybrid" (gs::HybridSolver: the build's native GPU device); make_solver overrides both.
  std::string backend = "cpu";
  std::function<std::unique_ptr<Solver>(const ActionTree& tree, std::vector<Card> board,
                                        std::array<PrivateHands, 2> hands)>
      make_solver;
  int threads = 0;            // each engine's pool (<= 0: the hardware threads)
  double gpu_fraction = -1;   // hybrid: share of each turn's river boards on the device (< 0: the device default)
  // hybrid: device budget in GiB over all engines, split evenly. 0: each engine's default (the free device memory
  // at its own construction, so the first engines can take it all); TiedRootValues replaces 0 by the device's free
  // memory before building any engine (gs::spot::gpu_limits(); devices with their own memory, i.e. CUDA).
  double gpu_memory_gb = 0;
};

// True if `backend` can be built here ("cpu" always; "hybrid" when the build has a GPU device).
bool fw_backend_available(const std::string& backend);

// One engine over `tree` on `board` with `hands` (use_isomorphism off, as T0 requires). `engines_total`: how many
// engines share the device (the budget split). Throws std::invalid_argument for an unknown or unavailable backend,
// std::runtime_error from HybridSolver without a device.
std::unique_ptr<Solver> make_fw_engine(const FwEngineOptions& o, const ActionTree& tree, std::vector<Card> board,
                                       std::array<PrivateHands, 2> hands, int engines_total);

}  // namespace gs::mccfr::nlhe
