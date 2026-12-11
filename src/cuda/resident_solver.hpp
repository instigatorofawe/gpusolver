// ResidentSolver: the device-resident exact HU postflop engine on CUDA (prototype; docs/design/
// eng_gpu_resident.md). The whole TreeLayout arena (regrets, cumulative strategies, the upper streets' scratch
// rows) lives in device memory; a training iteration is one fixed sequence of kernels (upper top-down levels,
// every river subtree on every river board, the f64 chance sums, upper bottom-up levels, for both players) that
// runs without the host and is replayed as a CUDA Graph. Turn and flop roots. Refused: river roots
// (std::invalid_argument), node locking (set_locks throws std::logic_error, Solver's default); public chance
// sampling and bucket-tied training have no option (tied_access() is null).
//
// Same semantics and arithmetic as CpuSolver: the upper streets and the f64 sums are CpuEngine's operations in
// CpuEngine's order (bitwise the CPU's given the same river rows); the river subtrees are the hybrid's kernel
// (src/cuda/river_solve.cu). So a ResidentSolver is bitwise the CUDA HybridSolver with gpu_fraction = 1 for the
// same kernel shape (lanes, threads per block), and agrees with CpuSolver within the hybrid's tolerances.
// Deterministic run to run (any persistent block count, graph or not).
//
// Plain C++ header (host code compiled by clang); only in CUDA builds (GPUSOLVER_HAS_CUDA). Not wired into
// HuBackend or the GUI (prototype): bench/solve --backend resident, tests/cuda/test_cuda_resident.cpp.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/tree_layout.hpp"

namespace gs::cuda {

struct ResidentSolverOptions {
  bool use_isomorphism = false;
  DcfrParams dcfr;
  int gpu_threads = 0;  // river kernel: threads per block (multiple of 32, 64..1024); 0 = 256
  int gpu_lanes = 0;    // river kernel: terminals per lane group (1, 2, 4); 0 = the most that fit
  int gpu_blocks = 0;   // river kernel: persistent blocks; 0 = one wave (SMs x resident blocks per SM)
  // Replay each training iteration as a CUDA Graph (captured once); false issues the same launches directly
  // (identical results; for A/B measurements).
  bool cuda_graph = true;
  // Device memory the engine may use; 0 = the free device memory at construction less a reserve
  // (max(256 MiB, 5% of the total), as the hybrid's). A tree that does not fit throws std::runtime_error (callers
  // fall back to the hybrid).
  size_t gpu_memory_budget = 0;
};

class ResidentSolver final : public Solver {
 public:
  // Throws std::invalid_argument on inconsistent inputs or an unsupported spot (river root), and
  // std::runtime_error when there is no CUDA device or the tree does not fit (device_bytes_needed > budget).
  ResidentSolver(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
                 ResidentSolverOptions opts = {});
  ResidentSolver(ActionTree&&, std::vector<Card>, std::array<PrivateHands, 2>, ResidentSolverOptions = {}) = delete;
  ~ResidentSolver() override;

  const char* backend() const override { return "resident"; }

  void iterate(int n = 1) override;  // returns once the device has finished the iterations
  uint32_t iterations() const override;

  // Evaluations run on the device (upper streets and rivers), only the root cfv rows come back.
  std::array<double, 2> best_response_values() override;
  std::array<double, 2> current_values() override;
  RootValues root_values() override;
  bool average_cfv(int player, const CfvSink& sink) override;  // copies the scratch rows back once

  const ActionTree& tree() const override;
  const TreeLayout& layout() const override;
  const std::vector<Hole>& hands(int p) const override;
  const std::vector<float>& initial_weights(int p) const override;
  double num_combinations() const override;

  // The strategy reads copy the instance's row into the host arena, so they are const but not safe to call
  // concurrently with each other or with any other member (single-threaded use, as bench and the tests).
  using Solver::average_strategy;
  void average_strategy(NodeRef at, float* out) const override;  // copies the instance's row from the device
  void current_strategy(NodeRef at, float* out) const override;
  void set_average_strategy(NodeRef at, const float* strategy) override;  // writes the row to the device

  size_t arena_bytes() const override;
  size_t memory_bytes() const override;  // host memory: the host copy of the arena, tables

  // ---- Solver state (as HybridSolver's) ----
  // The arena copied back from the device (whole). state_arena() also marks it as written: the next iterate()
  // or evaluation copies it to the device first. set_iterations(t): DCFR continues from iteration t.
  const Arena& arena() const;
  Arena& state_arena();
  void set_iterations(uint32_t t);

  // ---- Introspection ----
  // For the device-independent hybrid tests (tests/hybrid_suite.hpp): every river board is on the device.
  bool gpu_enabled() const { return true; }
  double gpu_fraction() const { return 1.0; }
  std::string gpu_device() const;
  size_t gpu_buffer_bytes() const;  // device memory held
  int gpu_lanes() const;
  int gpu_blocks() const;
  bool cuda_graph() const;
  int launches_per_iteration() const;  // kernels, copies and memsets of one training iteration
  // Device memory the spot needs: the figure the constructor's fits-in-VRAM check compared with the budget.
  size_t gpu_bytes_needed() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gs::cuda
