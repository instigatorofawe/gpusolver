// Arena-free bucket-tied exact CFR for K-card heads-up postflop trees (PLO package PL10b / PL14).
//
// Persistent state lives solely in TiedTables (regrets R, cumulative strategy C, and optional own-reach
// accumulators in f64 per (template node, bucket, action)). Every traversal streams strategies from TiedTables
// on the fly, evaluates terminals via PL4k k_terminals (CPU) or PL4g OmahaTerminalBackend (CUDA/CPU offload),
// and scatters instantaneous regrets directly into deterministic chunked accumulators (bitwise identical
// across thread counts).
//
// Provides:
//   - OmahaTiedSolver: single-board bucket-tied CFR on a river, turn, or flop root (standalone T0 + Q1-Q5).
//   - OmahaTiedTrainer: multi-member bucket-tied CFR sharing one TiedTables across M boards with flop sampling,
//     LRU residency cap, and root-reach/root-cfv coupling hooks (PL14).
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
#include "gpusolver/omaha_offload.hpp"
#include "gpusolver/omaha_streaming_br.hpp"
#include "gpusolver/omaha_terminal.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/solver_tied.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/variant.hpp"

namespace gs {

struct OmahaTiedOptions {
  DcfrParams dcfr{1.5, 0.0, 2.0, false};  // non-restarted DCFR gamma=2 default
  TiedAverageMode average_mode = TiedAverageMode::kReachWeighted;
  int num_threads = 0;  // <= 0: default_thread_count()
  ThreadQos qos = ThreadQos::kUserInteractive;
  bool batch_terminals = true;  // PL4k k_terminals on CPU
  // PL4g CUDA / CPU terminal offload seam (river and turn roots). Empty = CPU k_terminals.
  OmahaTerminalFactory terminals;
  int offload_boards = 16;  // river boards per offload batch
  // Memory caps for precomputed per-board tables (0 forces strict on-the-fly streaming):
  size_t max_rank_table_bytes = size_t(1) << 30;    // 1 GiB
  size_t max_bucket_cache_bytes = size_t(256) << 20;  // 256 MiB (caches river & turn roots; streams full flops)
  // Multi-member (OmahaTiedTrainer / PL14) options:
  int flops_per_iteration = 0;  // 0 = full width over all members; m > 0 = sample m with replacement
  int resident = 0;             // max built member engines (0 = all)
  uint64_t seed = 1;            // counter-based flop draw seed
};

struct OmahaTiedStats {
  double build_s = 0.0, traverse_s = 0.0, apply_s = 0.0, offload_s = 0.0;
  uint64_t member_traversals = 0, builds = 0;
};

// Identity bucket helper for Omaha (tests & exact parity checks): every (board, hand) its own bucket.
// Works on river, turn, and narrow flop roots.
OmahaBucketFn make_identity_omaha_buckets(const ActionTree& tree, std::span<const Card> root_board,
                                          const std::array<HandSet, 2>& hands,
                                          std::array<uint32_t, kNumStreets>& out_num_buckets);

// Single-board bucket-tied Omaha CFR (river, turn, or flop root): PL10b Q1/Q2/Q4/Q5 & standalone T0.
class OmahaTiedSolver {
 public:
  OmahaTiedSolver(const ActionTree& tree, std::vector<Card> board, std::array<HandSet, 2> hands, Variant variant,
                  std::array<uint32_t, kNumStreets> num_buckets, OmahaBucketFn bucket_fn, OmahaTiedOptions opts = {});
  OmahaTiedSolver(ActionTree&&, std::vector<Card>, std::array<HandSet, 2>, Variant,
                  std::array<uint32_t, kNumStreets>, OmahaBucketFn, OmahaTiedOptions = {}) = delete;
  ~OmahaTiedSolver();
  OmahaTiedSolver(const OmahaTiedSolver&) = delete;
  OmahaTiedSolver& operator=(const OmahaTiedSolver&) = delete;

  // ---- Training ----
  void iterate(int n = 1);
  // Split iteration hooks (also used by PL14):
  void begin_iteration();
  void train_player(int p);
  void end_iteration();
  void evaluate_player(int p);  // traversal with current strategy, no regret/average update (updates root_cfv)
  uint32_t iterations() const;

  // ---- Root-reach / root-cfv coupling hooks (MC11c §10.2 / PL14) ----
  // Replaces player q's root reach (num_hands(q) floats, >= 0) without changing num_combinations() or payoffs.
  void set_root_reach(int q, std::span<const float> reach);
  // Player p's root counterfactual values of the last traversal of p (engine units: payoff / num_combinations).
  std::span<const float> root_cfv(int p) const;

  // ---- Exact real-game evaluation via OmahaStreamingBr ----
  OmahaStrategyProvider average_strategy_provider() const;
  OmahaStrategyProvider current_strategy_provider() const;
  OmahaBrResult evaluate_exact(bool compute_ev = false) const;
  double exploitability() const;
  double exploitability_pct() const;

  // ---- Tables & introspection ----
  const ActionTree& tree() const;
  const HandSet& hands(int p) const;
  double num_combinations() const;
  const TiedTables& tables() const;
  const std::vector<double>& regrets() const;
  const std::vector<double>& cumulative() const;
  std::vector<double> average_strategy(uint32_t node, uint32_t bucket) const;
  std::vector<double> current_strategy(uint32_t node, uint32_t bucket) const;
  const OmahaTiedStats& stats() const;
  size_t memory_bytes() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Multi-member bucket-tied Omaha CFR (PL14): one shared TiedTables (R, C) across M board members
// (e.g. K canonical flops or 1,755 flops with sampling & LRU residency cap) sharing one ActionTree.
class OmahaTiedTrainer {
 public:
  struct MemberSpec {
    std::vector<Card> board;
    std::array<HandSet, 2> hands;
    double weight = 1.0;
  };
  using MemberFactory = std::function<MemberSpec(int member)>;

  struct Hooks {
    std::function<bool(int member)> skip;
    // Sets root reaches (both opponent 1-p and own p for kReachWeighted) on the member. Returns false to skip.
    std::function<bool(int member, std::function<void(int q, std::span<const float>)> set_reach)> before;
    std::function<void(int member, double weight, std::span<const float> root_cfv)> after;
  };

  OmahaTiedTrainer(const ActionTree& tree, Variant variant, std::vector<double> weights, MemberFactory make_member,
                   std::array<uint32_t, kNumStreets> num_buckets, OmahaBucketFn bucket_fn, OmahaTiedOptions opts = {});
  OmahaTiedTrainer(ActionTree&&, Variant, std::vector<double>, MemberFactory, std::array<uint32_t, kNumStreets>,
                   OmahaBucketFn, OmahaTiedOptions = {}) = delete;
  ~OmahaTiedTrainer();
  OmahaTiedTrainer(const OmahaTiedTrainer&) = delete;
  OmahaTiedTrainer& operator=(const OmahaTiedTrainer&) = delete;

  void iterate(int n = 1);
  void begin_iteration();
  void train_player(int p, const Hooks& hooks);
  void end_iteration();
  void evaluate_player(int p, const Hooks& hooks, bool use_average = false);
  uint32_t iterations() const;

  int num_members() const;
  double weight(int member) const;
  const std::vector<int>& last_draw() const;
  const TiedTables& tables() const;
  const std::vector<double>& regrets() const;
  const std::vector<double>& cumulative() const;
  std::vector<double> average_strategy(uint32_t node, uint32_t bucket) const;
  const OmahaTiedStats& stats() const;
  size_t table_bytes() const;
  size_t memory_bytes() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gs
