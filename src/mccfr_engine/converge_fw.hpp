// MC11c step 2 (work unit U4): the full-width blueprint trainer as an mc11c_converge trainer (converge.hpp §4.2;
// `--trainer fw`).
#pragma once

#include <cstdint>
#include <memory>

#include "mccfr_engine/converge.hpp"
#include "mccfr_engine/fw_trainer.hpp"

namespace gs::mccfr::nlhe::converge {

// One step = `per_step` full-width iterations. `game` (the same tree and settings, for the postflop rows as a
// TablePolicy) may be null without postflop; `tree` and `game` must outlive the trainer. proxy_mbb() is NaN.
std::unique_ptr<ConvergeTrainer> make_fw_trainer(const rules::PreflopTree& tree, GameSettings settings,
                                                 pushfold::ClassTables tables, FwOptions options, int64_t per_step,
                                                 const PreflopGame* game);

}  // namespace gs::mccfr::nlhe::converge
