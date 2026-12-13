// PL14: Full-width over buckets blueprint trainer for heads-up Omaha (PLO4 / K-card).
//
// Couples exact preflop CFR over Omaha preflop classes (full 16,432 for PLO4, or a narrowed class subset
// for fast tests) to arena-free bucket-tied postflop CFR (OmahaTiedTrainer from PL10b) at every heads-up
// postflop root of the blueprint:
//   - Synchronized non-restarted DCFR (alpha=1.5, beta=0.0, gamma=2.0) and reach-weighted postflop averaging
//     (TiedAverageMode::kReachWeighted, proven in MC11c) eliminate power-of-4 restart spikes and pass preflop
//     own-reach through every postflop street.
//   - Preflop fold terminals and root-offset card-removal terms are computed via O(N_hands) inclusion-exclusion
//     (SubsetIndex / k_fold), avoiding any C x C class matrix (16,432^2 = 270M entries).
//   - Preflop all-in showdowns and equity leaves evaluate exact unordered turn+river runouts per flop via
//     k_showdown / k_terminals (or PL4g's OmahaTerminalBackend when OmahaOffload is supplied), with fixed
//     16-chunk reduction for bitwise determinism across thread counts.
//   - Accepts an optional `const OmahaOffload*` seam forwarding PL4g's CUDA/CPU OmahaTerminalFactory to
//     postflop OmahaTiedTrainer instances and preflop all-in showdown batches.
//   - Produces VariantGame-compatible preflop Profiles and nlhe::PostflopPolicy objects so PL10c's
//     make_blueprint_strategy_provider / OmahaStreamingBr (T1/T3) and ES fallback share one evaluation path.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/omaha_offload.hpp"
#include "gpusolver/omaha_tied.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/solver_tied.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/variant_engine.hpp"
#include "mccfr_engine/variant_game.hpp"

namespace gs::mccfr::variant {

// PL4g terminal offload configuration forwarded to postflop OmahaTiedTrainer / OmahaTiedSolver instances
// and preflop all-in showdown evaluation. An empty `terminals` factory uses CPU PL4k k_terminals.
struct OmahaOffload {
  OmahaTerminalFactory terminals;
  int offload_boards = 16;  // river boards per offload batch
};

struct PloFwOptions {
  // Non-restarted DCFR synchronized between preflop and postflop (MC11c averaging fix).
  DcfrParams dcfr{1.5, 0.0, 2.0, false};
  TiedAverageMode postflop_avg = TiedAverageMode::kReachWeighted;
  int threads = 0;  // <= 0: default_thread_count()
  ThreadQos qos = ThreadQos::kUserInteractive;
  bool batch_terminals = true;  // PL4k k_terminals on CPU
  // Optional PL4g CUDA / CPU terminal offload seam (copied at construction; null = CPU k_terminals).
  const OmahaOffload* offload = nullptr;
  // Memory caps forwarded to OmahaTiedTrainer and preflop all-in rank tables (0 = strict streaming ranks).
  size_t max_rank_table_bytes = size_t(1) << 30;      // 1 GiB
  size_t max_bucket_cache_bytes = size_t(256) << 20;  // 256 MiB
  // Multi-flop sampling & LRU residency cap (0 = full width over all flops / all resident).
  int flops_per_iteration = 0;
  int resident = 0;
  uint64_t seed = 1;
  // Optional narrowed preflop class subset for fast tests (empty = all preflop classes of the variant,
  // e.g. 16,432 for PLO4). Compatible with GameSettings::weights (intersection is taken when both are set).
  std::vector<uint32_t> active_classes;
};

struct PloFwStats {
  double build_s = 0.0;
  double preflop_s = 0.0;
  double postflop_s = 0.0;
  double allin_s = 0.0;
  double total_s = 0.0;
  uint64_t member_traversals = 0;
  uint64_t skipped_roots = 0;
  uint64_t offload_calls = 0;
};

struct PloFwEvalResult {
  std::array<double, 2> ev{};  // chips per hand for seat 0, seat 1
  std::array<double, 2> br{};  // preflop-class BR (holding postflop fixed) in chips per hand
  double preflop_expl = 0.0;   // (br[0] + br[1]) / 2 in chips per hand (exact game expl when no postflop)
};

class PloFwTrainer {
 public:
  // `tree` must outlive the trainer. `settings` specifies the variant (e.g. PLO4), flop set (non-empty),
  // optional blueprint + CardBucketing, and optional base hand weights. Throws std::invalid_argument on
  // non-HU trees, empty flop set, rake, three-way roots, or inconsistent settings.
  PloFwTrainer(const rules::PreflopTree& tree, GameSettings settings, PloFwOptions opts = {});
  ~PloFwTrainer();
  PloFwTrainer(const PloFwTrainer&) = delete;
  PloFwTrainer& operator=(const PloFwTrainer&) = delete;

  // ---- Training ----
  void iterate(int64_t n = 1);
  int64_t iterations() const;

  // ---- Strategy extraction (VariantGame / PL10c compatible) ----
  // Full variant-class preflop profile (uniform on inactive classes when active_classes is narrowed).
  Profile average_profile() const;
  Profile current_profile() const;
  // Postflop average / current policies (valid while trainer lives; read between iterate() calls).
  const nlhe::PostflopPolicy& postflop_policy() const;
  const nlhe::PostflopPolicy& current_postflop_policy() const;

  // ---- Exact evaluation in the coupled flop-set game ----
  // Evaluates the current profile (at iteration 0: exact uniform-strategy game values, matching VariantGame).
  std::array<double, 2> current_values();
  // Evaluates the average profile (preflop + postflop) and computes preflop-class best response values.
  PloFwEvalResult evaluate_average();
  // Evaluates the current profile (preflop + postflop) and computes preflop-class best response values.
  PloFwEvalResult evaluate_current();

  // ---- Introspection ----
  uint32_t total_classes() const;
  uint32_t active_class_count() const;
  const std::vector<uint32_t>& active_classes() const;
  int num_roots() const;
  int num_flops() const;
  const OmahaTiedTrainer& root_trainer(int root_idx) const;
  const PloFwStats& stats() const;
  size_t memory_bytes() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Convenience helper: builds per-seat dense weights (hand_count(variant) floats) selecting exactly the hands
// belonging to `active_classes`, so VariantGame / ES-MCCFR plays the exact same narrowed game as PloFwTrainer.
std::vector<std::vector<float>> dense_weights_for_classes(Variant v, std::span<const uint32_t> active_classes,
                                                          int num_seats = 2);

}  // namespace gs::mccfr::variant
