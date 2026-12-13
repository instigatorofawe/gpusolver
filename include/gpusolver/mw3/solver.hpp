// Exact 3-way NLHE postflop solver (Phase 1: multithreaded CPU DCFR for river, turn, and flop roots).
//
// Runs 3-player alternating Discounted CFR over gs::spot::MultiwayTree with exact card-removal terminals
// (O(52 * n + 52^3) folds, 2-way showdowns with folded blocker, and 3-way showdowns with side pots, ties,
// odd chips, and rake) and exact 3-seat best response / NashConv evaluation.
//
// Note: in 3-player games, CFR has no theoretical Nash equilibrium guarantee and equilibria are not unique,
// so NashConv (sum of the 3 seats' exact best-response gains) is measured directly to verify convergence.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/mw3/layout.hpp"
#include "gpusolver/mw3/terminal.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/thread_pool.hpp"
#include "spot/multiway_tree.hpp"

namespace gs::mw3 {

struct Mw3SolverOptions {
  bool use_isomorphism = true;
  bool compressed_16bit = false;  // opt-in c16 block-floating-point arena (~2x smaller RAM)
  DcfrParams dcfr;                // defaults: alpha=1.5, beta=0, gamma=3, reset_at_powers_of_4=true
  RakeRule rake;                  // optional rake (default: unraked)
  Chips odd_chip_unit = 1;
  int num_threads = 0;            // <= 0: all cores (capped by parallel width)
  ThreadQos qos = ThreadQos::kUserInteractive;
};

struct Mw3EvalResult {
  std::array<double, kPlayers> current_values{};        // chips per seat under average profile (sum = pot - rake)
  std::array<double, kPlayers> best_response_values{};  // chips per seat when best-responding to other 2 seats
  std::array<double, kPlayers> gains{};                 // best_response_values[p] - current_values[p] (>= 0)
  double nash_conv = 0.0;                               // sum of gains (chips)
  double nash_conv_pct = 0.0;                           // 100 * nash_conv / starting_pot
  double mean_gain_pct = 0.0;                           // 100 * (nash_conv / 3) / starting_pot
};

struct Mw3RootValues {
  std::array<std::vector<float>, kPlayers> ev;  // per hand, chips (0 if no compatible opponent pair)
  std::array<double, kPlayers> game_value{};    // weighted mean EV per seat (sums to starting_pot - expected_rake)
};

class Mw3Solver {
 public:
  // `tree` must outlive the solver. Throws std::invalid_argument on invalid inputs (wrong player count != 3,
  // bad board length, empty ranges, or zero compatible 3-hand triples).
  Mw3Solver(const spot::MultiwayTree& tree, std::vector<Card> board, std::array<PrivateHands, kPlayers> hands,
            Mw3SolverOptions opts = {});
  Mw3Solver(spot::MultiwayTree&&, std::vector<Card>, std::array<PrivateHands, kPlayers>,
            Mw3SolverOptions = {}) = delete;
  ~Mw3Solver();
  Mw3Solver(const Mw3Solver&) = delete;
  Mw3Solver& operator=(const Mw3Solver&) = delete;

  // ---- Solving ----
  void iterate(int n = 1);  // n alternating 3-player DCFR iterations (seats 0, 1, 2)
  uint32_t iterations() const;
  int num_threads() const;
  void set_num_threads(int threads, ThreadQos qos);
  bool compressed_16bit() const;

  // ---- Evaluation (average strategy profile) ----
  std::array<double, kPlayers> current_values();
  std::array<double, kPlayers> best_response_values();
  Mw3EvalResult evaluate();  // current + best response + per-seat gains + NashConv
  Mw3RootValues root_values();

  // ---- Strategies ----
  // Normalized average / current strategy at decision instance (node, board):
  // num_actions x num_hands(actor) floats, action-major.
  void average_strategy(uint32_t node, int board, float* out) const;
  std::vector<float> average_strategy(uint32_t node, int board) const;
  void current_strategy(uint32_t node, int board, float* out) const;
  void set_average_strategy(uint32_t node, int board, const float* strategy);

  // ---- Introspection ----
  const spot::MultiwayTree& tree() const;
  const Mw3Layout& layout() const;
  const std::vector<Hole>& hands(int p) const;
  const std::vector<float>& initial_weights(int p) const;
  double num_combinations() const;
  int num_hands(int p) const { return int(hands(p).size()); }
  size_t arena_bytes() const;
  size_t memory_bytes() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gs::mw3
