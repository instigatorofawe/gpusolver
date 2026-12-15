// TR4 (docs/design/trainer.md §7.4, Decision 10): deterministic texture-stratified canonical flop subsets
// (25, 49, 95, 184, and all 1,755 canonical flops) with calibrated weights summing to 1.0.
#pragma once

#include <string>

#include "gpusolver/api/practice.hpp"

namespace gs::practice {

// Returns all preset flop subsets ("25", "49", "95", "184", "all").
api::FlopSubsetPresetVec build_flop_subset_presets();

// Returns one preset by id ("25", "49", "95", "184", "all"). Sets `out` to kInvalidArgument if unknown.
api::FlopSubsetPreset get_flop_subset_preset(const std::string& id, api::Status& out);

}  // namespace gs::practice
