// MC7: what the preflop gate files share (gate_mc7.cpp; docs/design/mc7.md §5). The step sets register themselves
// (gate_steps.hpp).
#pragma once

#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>

#include "gate_nav.hpp"

namespace isolver {

// One iteration of `spot_file` (a gs.spotdoc/2 example) with its own engine and `extra` merged into its options,
// `edit` applied to its spot, saved Standard to `out`. Empty on success, else what failed. Blocking.
std::string make_gate_solution(const std::filesystem::path& spot_file, const nlohmann::json& extra,
                               const std::filesystem::path& out,
                               const std::function<void(nlohmann::json&)>& edit = {});

}  // namespace isolver
