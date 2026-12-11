// MC11c step 2 (docs/design/mc11c.md §10; work unit U4 owns this facade): the full-width blueprint trainer, the
// preflop class CFR (FwPreflopCfr, U1) coupled at every heads-up flop root with a postflop to MC11b's T0
// (TiedRootValues, U2) over the engines of fw_engines.hpp (U3). Games (a) and (b) (no postflop): the preflop alone.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "mccfr_engine/fw_coupling.hpp"
#include "mccfr_engine/fw_preflop.hpp"
#include "mccfr_engine/nlhe_game.hpp"

namespace gs::mccfr::nlhe {

struct FwOptions {
  FwPreflopOptions preflop;
  FwPostflopOptions postflop;
};

class FullWidthTrainer {
 public:
  // `tree`: compiled heads-up tree (must outlive the trainer); `settings`: the game ES trains (blueprint and
  // buckets, or none; flops); `tables`: the class tables of its preflop terminals (load_equity_tables for the full
  // deck, flop_set_class_tables for game (c)). Throws std::invalid_argument for what it cannot train.
  FullWidthTrainer(const rules::PreflopTree& tree, GameSettings settings, pushfold::ClassTables tables,
                   FwOptions options = {});
  ~FullWidthTrainer();
  FullWidthTrainer(const FullWidthTrainer&) = delete;
  FullWidthTrainer& operator=(const FullWidthTrainer&) = delete;

  void iterate(int64_t n = 1);
  int64_t iterations() const;
  std::vector<double> average_profile() const;
  const std::vector<double>& current_profile() const;
  bool has_postflop() const;
  std::vector<float> average_postflop() const;  // TablePolicy rows (empty without postflop)
  std::vector<float> current_postflop() const;
  std::array<double, 2> current_values();       // chips per hand, the trainer's own computation
  const pushfold::ClassGame& class_game() const;
  const TiedRootValues* postflop() const;       // null without postflop
  uint64_t memory_bytes() const;
  double preflop_seconds() const;               // time in the class game (FwPreflopCfr::preflop_seconds)

 private:
  GameSettings settings_;
  pushfold::ClassTables tables_;
  std::unique_ptr<pushfold::ClassGame> cg_;
  std::unique_ptr<TiedRootValues> post_;
  std::unique_ptr<FwPreflopCfr> pre_;
};

}  // namespace gs::mccfr::nlhe
