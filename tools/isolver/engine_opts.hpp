// isolver: solve settings (engine options, targets, save mode) from defaults, an .ispot document and flags.
#pragma once

#include <string>

#include "gpusolver/api/poker.hpp"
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
  // MC6: the engine-specific options. `doc_options`: the .ispot's engine.options object (JSON text, "" = none);
  // `engine_json`: --engine-json, whose members replace the document's. For hu_postflop, backend and
  // isomorphism above come first and these members are merged on top.
  std::string doc_options, engine_json;  // hu_postflop keeps the document's derived_from (MC11)
  bool engine_given = false;  // --engine or the document's engine.engine_id
  bool target_given = false;  // --target or the document's targets.target_metric
  // Autosave (user decision 2026-12-08: on by default for preflop solves only). nlhe_mccfr writes its Full
  // checkpoint to `autosave_default` unless the options name a checkpoint_file; `no_autosave` (--no-autosave)
  // clears checkpoint_file, the document's and --engine-json's included. Other engines have no autosave.
  std::string autosave_default;
  bool no_autosave = false;
};

// A gs.spotdoc/2 (.ispot) carries engine options and targets: they become the defaults that flags override.
// Anything else (a plain gs.spot/2, or text that is not JSON) leaves `s` unchanged. Returns an error
// (severity 2, with its JSON pointer) for each threads / perf / targets value isolver cannot use as given:
// out of range for the API's integer types, negative, or of the wrong type. check_spot only warns about the
// envelope, so solve and check treat these as errors of the document.
gs::api::DiagnosticVec apply_spotdoc_defaults(const std::string& text, SolveSettings& s);

std::string parse_backend(const std::string& command, const std::string& v);              // UsageError
gs::api::Performance parse_perf(const std::string& command, const std::string& v);        // UsageError
gs::api::SaveMode parse_save_mode(const std::string& command, const std::string& v);      // UsageError
const char* save_mode_name(gs::api::SaveMode m);
const char* perf_name(gs::api::Performance p);

// Throws Failure for --engine-json text that is not a JSON object. Applies the autosave settings above.
gs::api::EngineOptions engine_options(const SolveSettings& s);
// The checkpoint file engine_options gives the engine ("" = no autosave).
std::string autosave_file(const gs::api::EngineOptions& o);
// The engine a spot is solved with when neither --engine nor the document names one: nlhe_mccfr for a
// preflop-rooted spot (the normalized spot's start.street "preflop") or a postflop spot of three seats,
// hu_postflop_omaha for a heads-up postflop PLO spot (PL4b), else hu_postflop.
std::string default_engine_for(const std::string& normalized_spot_json);

}  // namespace isolver
