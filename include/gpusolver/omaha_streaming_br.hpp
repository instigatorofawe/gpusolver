// Streaming exact best response for K-card heads-up postflop trees (PLO package PL10a).
//
// Evaluates any thread-safe strategy provider (exact OmahaSolver, lifted bucketed TiedTables, or a blueprint
// PostflopPolicy) in the real unabstracted game with O(threads * depth * max_hands) traversal memory instead of
// OmahaSolver's per-(node, board, hand) strategy arena. Supports river, turn, and flop roots, raked and unraked
// trees, PL4k k_terminals batching, optional O(n_hands) streaming river ranks (max_rank_table_bytes = 0), and
// bitwise determinism across thread counts.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/omaha_terminal.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "gpusolver/solver_tied.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/variant.hpp"

namespace gs {

// Thread-safe strategy provider: fills `out` (action-major: num_actions x num_hands(actor),
// row stride = num_hands(actor)) with normalized action probabilities for every live hand of `actor`
// at template decision `node` on `board` (3, 4, or 5 cards in street order).
// Hands blocked by `board` may receive arbitrary values. Must be re-entrant across worker threads.
using OmahaStrategyProvider =
    std::function<void(uint32_t node, std::span<const Card> board, int actor, float* out)>;

// Bucket function for K-card hands on a board: writes out[i] in [0, num_buckets(street)) or kNoTiedBucket
// for every hand i in `hands` (hands blocked by `board` may get any value and are masked to kNoTiedBucket).
// Must be thread-safe.
using OmahaBucketFn =
    std::function<void(Street street, std::span<const Card> board, const HandSet& hands, uint32_t* out)>;

struct OmahaStreamingBrOptions {
  int num_threads = 0;  // <= 0: default_thread_count(); capped by parallel width
  ThreadQos qos = ThreadQos::kUserInteractive;
  bool batch_terminals = true;  // PL4k k_terminals batching (bitwise equal to unbatched)
  // Precompute OmahaRiverRanks for all unique river boards if estimated rank-table bytes <= limit;
  // otherwise compute single-board OmahaRiverRanks on the fly per worker (strict O(n_hands) memory).
  // Set to 0 to force strict streaming ranks on every root.
  size_t max_rank_table_bytes = size_t(1) << 30;  // 1 GiB (fits full PLO4 flop ~498 MB; streams PLO5/6)
};

struct OmahaBrResult {
  std::array<double, 2> br_values{};         // chips, relative to half starting pot (OmahaSolver convention)
  std::array<double, 2> ev_values{};         // populated when compute_ev || tree.config().raked()
  double exploitability = 0.0;               // chips: (br[0]+br[1])/2 unraked, ((br0-ev0)+(br1-ev1))/2 raked
  double exploitability_pct = 0.0;           // 100 * exploitability / starting_pot
  std::array<std::vector<float>, 2> br_root_cfv;  // per-hand root BR cfv (engine units)
  std::array<std::vector<float>, 2> ev_root_cfv;  // per-hand root EV cfv (when compute_ev || raked)
  double seconds = 0.0;
  uint64_t strategy_calls = 0;
  uint64_t terminal_evals = 0;
};

class OmahaStreamingBr {
 public:
  OmahaStreamingBr(const ActionTree& tree, std::vector<Card> board, std::array<HandSet, 2> hands, Variant variant,
                   OmahaStreamingBrOptions opts = {});
  OmahaStreamingBr(ActionTree&&, std::vector<Card>, std::array<HandSet, 2>, Variant,
                   OmahaStreamingBrOptions = {}) = delete;
  ~OmahaStreamingBr();
  OmahaStreamingBr(const OmahaStreamingBr&) = delete;
  OmahaStreamingBr& operator=(const OmahaStreamingBr&) = delete;

  OmahaBrResult evaluate(const OmahaStrategyProvider& provider, bool compute_ev = false);
  std::array<double, 2> best_response_values(const OmahaStrategyProvider& provider);
  std::array<double, 2> current_values(const OmahaStrategyProvider& provider);
  double exploitability(const OmahaStrategyProvider& provider);
  double exploitability_pct(const OmahaStrategyProvider& provider);
  OmahaRootValues root_values(const OmahaStrategyProvider& provider);

  // Spot & memory introspection
  const ActionTree& tree() const;
  Variant variant() const;
  const HandSet& hands(int p) const;
  int num_hands(int p) const;
  double num_combinations() const;
  const std::vector<Card>& root_board() const;
  int num_threads() const;
  size_t memory_bytes() const;  // O(threads * depth * max_hands) + subsets + optional ranks
  bool streaming_ranks() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Built-in providers (gpusolver_core only):
// 1. Wraps an OmahaSolver's average_strategy() (or current_strategy() when use_current=true).
//    Maps (street, ordered board cards) -> OmahaSolver board index in O(1) via packed uint64 key.
OmahaStrategyProvider make_solver_strategy_provider(const OmahaSolver& solver, bool use_current = false);

// 2. Lifts any TiedTables strategy (cumulative sums when is_cumulative=true, else normalized probs)
//    via `bucket_fn` with a thread-local 1-board-per-street bucket cache so multi-node subtrees on
//    the same turn/river board call `bucket_fn` only ONCE per board instead of per decision node.
OmahaStrategyProvider make_tied_strategy_provider(const ActionTree& tree, const std::array<HandSet, 2>& hands,
                                                  const TiedTables& tables, std::span<const double> table_values,
                                                  bool is_cumulative, OmahaBucketFn bucket_fn);

}  // namespace gs
