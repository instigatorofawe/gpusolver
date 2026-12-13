// Sampled 3-way blueprint flop evaluator (mc14.md §7): evaluates any bucketed 3-way AbstractRootPolicy on a
// projected 3-seat postflop spot using FlopGame + SampledFlopGame + mccfr::evaluate_exact.
//
// Works on arbitrary tree/range sizes (even when exact Mw3Solver exceeds RAM). Best responses are computed per
// (node, bucket) over a fixed sample of deals: upward biased, shrinking as `deals` grows (always report `deals`).
#pragma once

#include <array>
#include <cstdint>

#include "session/solve_backend.hpp"
#include "spot/multiway_tree.hpp"
#include "spot/spot.hpp"

namespace gs::mccfr::nlhe {

struct SampledEval3Options {
  uint64_t deals = 16384;
  uint64_t seed = 1;
};

struct SampledEval3Result {
  uint64_t deals = 0;
  uint64_t seed = 0;
  double pot = 0.0;                       // starting pot in engine chips
  double bb = 0.0;                        // big blind in engine chips
  std::array<double, 3> value{};          // blueprint EV per seat (engine chips relative to root)
  std::array<double, 3> best_response{};  // sampled BR per seat (engine chips)
  std::array<double, 3> gain{};           // max(0, best_response - value) per seat (engine chips)
  std::array<double, 3> gain_pct{};       // 100 * gain / pot
  double nash_conv = 0.0;                 // sum(gain) (engine chips)
  double nash_conv_pct = 0.0;             // 100 * nash_conv / pot
  double mean_gain_pct = 0.0;             // nash_conv_pct / 3.0
  double seconds = 0.0;
};

// Verifies node-for-node parity between a compiled 3-way MultiwayTree and a 3-way AbstractRootPolicy.
// Throws std::invalid_argument on mismatch.
void check_mw3_policy_parity(const spot::MultiwayTree& tree, const session::AbstractRootPolicy& policy);

// Evaluates a 3-way blueprint AbstractRootPolicy on its projected 3-seat spot via SampledFlopGame + evaluate_exact.
// Throws std::invalid_argument on bad inputs or tree parity mismatch.
SampledEval3Result evaluate_sampled_flop3(const spot::MultiwaySpot& spot, const session::AbstractRootPolicy& policy,
                                          const SampledEval3Options& opts = {});

}  // namespace gs::mccfr::nlhe
