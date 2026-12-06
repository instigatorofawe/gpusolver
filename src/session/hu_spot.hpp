// The HU engine's view of a spot: what HuBackend::build needs from gs.spot/1 (schemas/gs.spot.v1.json) and
// from EngineOptions::engine_json.
//
// E1 ships an INTERIM compiler (compile_hu_spot_interim): board, pot, stacks, seats, ranges, per street and
// seat bet / raise sizes in Pio or engine syntax, donk sizes, the engine thresholds and raise_cap. Pio's other
// global options (allin_threshold_pct_stack, add_allin, dont_3bet, force_flop, min_bet,
// one_size_after_raise, cap_mode "nl") are reported as warnings and ignored. E4 replaces it with the real
// adapter (check_spot diagnostics, normalization, the full Pio size grammar and options) by passing its own
// HuSpotCompiler to HuBackend; nothing else here changes.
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
  std::array<double, 2> start_committed{};  // start.committed per seat (default: half the pot each)
  std::string spot_json;                    // the gs.spot/1 text (E4: the normalized form)
  std::vector<std::string> warnings;        // options the compiler ignored
};

// Throws std::invalid_argument (message names the field) for anything it cannot use.
using HuSpotCompiler = std::function<HuSpot(const std::string& spot_json)>;
HuSpot compile_hu_spot_interim(const std::string& spot_json);

// Pio size list -> engine size list (tree_config.hpp syntax): a bare number is % of the pot, other forms
// (`20c`, `3x`, `e`, `2e`, `a`, engine forms) pass through. Exposed for tests.
std::string pio_sizes_to_engine(const std::string& sizes);

// EngineOptions::engine_json of the HU engine (EngineInfo::options_schema_json).
struct HuEngineOptions {
  std::string backend = "hybrid";  // "hybrid" | "cpu"
  bool isomorphism = true;
  double gpu_fraction = -1;        // hybrid: < 0 = default
  bool test_fail_hybrid = false;   // "_test_fail_hybrid": tests of the hybrid -> cpu fallback
};
HuEngineOptions parse_hu_engine_options(const std::string& engine_json);

}  // namespace gs::session
