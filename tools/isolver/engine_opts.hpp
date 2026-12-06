// isolver: solve settings (engine options, targets, save mode) from defaults, an .ispot document and flags.
#pragma once

#include <string>

#include "gpusolver/api/types.hpp"

namespace isolver {

struct SolveSettings {
  std::string engine_id = "hu_postflop";
  std::string backend = "hybrid";  // HU engine options (EngineInfo::options_schema_json): "hybrid" | "cpu"
  bool isomorphism = true;
  int32_t threads = 0;  // 0 = all cores
  gs::api::Performance perf = gs::api::Performance::kBalanced;
  gs::api::Targets targets;  // target 0.3 % pot, no iteration or time limit
  gs::api::SaveMode save_mode = gs::api::SaveMode::kStandard;
};

// A gs.spotdoc/1 (.ispot) carries engine options and targets: they become the defaults that flags override.
// Anything else (a plain gs.spot/1, or text that is not JSON) leaves `s` unchanged.
void apply_spotdoc_defaults(const std::string& text, SolveSettings& s);

std::string parse_backend(const std::string& command, const std::string& v);              // UsageError
gs::api::Performance parse_perf(const std::string& command, const std::string& v);        // UsageError
gs::api::SaveMode parse_save_mode(const std::string& command, const std::string& v);      // UsageError
const char* save_mode_name(gs::api::SaveMode m);
const char* perf_name(gs::api::Performance p);

gs::api::EngineOptions engine_options(const SolveSettings& s);

}  // namespace isolver
