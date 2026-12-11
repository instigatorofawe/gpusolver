// The training side of nlhe_mccfr for Omaha spots (PL8 second slice; docs/design/pl8.md §10): the variant game
// (variant_game.hpp), MC4's trainer and a thread pool behind one non-template interface, the twin of nlhe::Engine
// (nlhe_engine.hpp) for VariantGame, plus sampled root values. A separate class, so the hold'em engine's object
// code does not change (pl8.md §7 decision 2).
//
// Kept in gpusolver_mccfr with everything that instantiates the trainer (floating-point contraction off).
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/variant_game.hpp"

namespace gs::mccfr::variant {

// A class-level profile: decision d (PreflopTree::decision_nodes order) with k actions, class c:
// profile[classes * action_offset(d) + c * k + a] (nlhe::Profile's layout with the variant's class count).
using Profile = std::vector<double>;

class Engine {
 public:
  // The tree is owned by the engine (the game points into it). Throws std::invalid_argument for options or settings
  // the trainer or the game refuse.
  Engine(rules::PreflopTree tree, GameSettings settings, TrainerOptions options, int threads,
         ThreadQos qos = ThreadQos::kUserInitiated);
  ~Engine();
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  const rules::PreflopTree& tree() const;
  const VariantGame& game() const;
  const TrainerOptions& options() const;
  ThreadPool& pool();
  uint32_t classes() const { return game().classes().count(); }

  void run_rounds(uint64_t n);
  void set_threads(int threads, ThreadQos qos = ThreadQos::kUserInitiated);  // between rounds
  int threads() const;
  uint64_t iteration() const;
  uint64_t rounds() const;
  std::vector<double> avg_pos_regret() const;  // per seat, chips per hand
  uint64_t swa_multiparty_nodes() const;
  uint64_t store_bytes() const;
  uint64_t store_hash() const;
  uint64_t infoset_actions() const;
  TrainerStats stats() const;

  // The preflop average strategy as a profile (rows normalized; uniform where never reached).
  Profile average_profile() const;
  void average_strategy(uint32_t node, uint32_t cls, double* out) const;
  // The trainer's postflop averages (valid while the engine lives; read between rounds).
  const nlhe::PostflopPolicy& postflop_policy() const;

  // Checkpoint state: the store's tables in store order (every decision node of the public tree).
  TrainerState state() const;
  void export_tables(std::vector<float>& regrets, std::vector<double>& averages) const;
  void restore(const TrainerState& s, std::span<const float> regrets, std::span<const double> averages);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// The seats' expected utility at the root: preflop actions enumerated with each actor's class row, postflop actions
// sampled from `postflop` (null: a game without postflop), over `deals` deals from (seed, purpose kValuePass).
// Bitwise reproducible for any thread count; `pool` may be null.
nlhe::SampledValues root_values(const VariantGame& game, std::span<const double> profile,
                                const nlhe::PostflopPolicy* postflop, int64_t deals, uint64_t seed, ThreadPool* pool);

}  // namespace gs::mccfr::variant
