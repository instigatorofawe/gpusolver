// The HU engine's view of a spot: what HuBackend::build needs from gs.spot/2 (schemas/gs.spot.v2.json) and
// from EngineOptions::engine_json.
//
// compile_hu_spot is the real spot adapter (E4, src/spot) seen through this struct.
#pragma once

#include <array>
#include <functional>
#include <string>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/tree_config.hpp"

namespace gs::session {

struct HuSpot {
  TreeConfig config;
  std::vector<Card> board;                  // root board (3, 4 or 5 cards)
  std::array<std::string, 2> range_text;    // seat 0 = OOP, 1 = IP
  std::array<std::string, 2> seat_ids{"OOP", "IP"};
  std::array<std::string, 2> roles{"OOP", "IP"};
  std::array<double, 2> start_committed{};  // seats[].committed per seat (default: half the pot each)
  std::string spot_json;                    // the normalized gs.spot/2 text
  std::string spot_key;                     // its key, version 3 (spot_v2.md §7); empty from a test compiler
  std::vector<std::string> warnings;        // check_spot warnings ("<pointer>: message")
};

// Throws std::invalid_argument ("<JSON pointer>: message") for the first error check_spot reports; its
// warnings are kept in `warnings`.
using HuSpotCompiler = std::function<HuSpot(const std::string& spot_json)>;
HuSpot compile_hu_spot(const std::string& spot_json);

// EngineOptions::engine_json of the HU engine (EngineInfo::options_schema_json).
struct HuEngineOptions {
  std::string backend = "hybrid";  // "hybrid" | "cpu"
  bool isomorphism = true;
  double gpu_fraction = -1;        // hybrid: < 0 = default
  bool test_fail_hybrid = false;   // "_test_fail_hybrid": tests of the hybrid -> cpu fallback
  // "_resume_file" (internal, set by Job::build_from_file, gui_contracts.md §4.5): continue the Full save at this
  // path instead of starting from zero; the file's spot and isomorphism win over the request's.
  std::string resume_file;
};
HuEngineOptions parse_hu_engine_options(const std::string& engine_json);

}  // namespace gs::session
