// gs.spot/1 -> HU engine inputs (tree config, board, ranges, seats) for the gs.sol/1 load path (E7a).
//
// The real spot adapter is E4's (src/spot, built in parallel). Until E5 wires it in, `compile_hu_spot` is an
// interim adapter that covers the fields the v0.1 templates use: kind "sizes" with Pio or engine size syntax,
// donk sizes, add_allin_spr, force_allin_spr, merging and raise_cap (cap_mode "nl"). Every other non-default
// option (Pio all-in threshold, add all-in, don't 3-bet, force flop, min bet, one size after a raise, rake,
// tree edits, unequal stacks) is rejected with std::invalid_argument rather than silently ignored, and the
// loader's tree fingerprint check catches any disagreement with the tree the file was solved on.
//
// E5 replaces the adapter with one assignment: `hu_spot_compiler() = &spot::compile_for_engine;` (or similar).
#pragma once

#include <array>
#include <string>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/tree_config.hpp"
#include "gsol/json.hpp"
#include "nav/navigator.hpp"

namespace gs::solfile {

struct HuSpot {
  TreeConfig config;
  std::vector<Card> board;      // the spot (root) board
  std::array<Range, 2> ranges;  // seat 0 = OOP
  nav::SpotMeta meta;
  std::string canonical_json;   // the spot in canonical form (schemas/README.md §3)
};

// Accepts gs.spot/1 text or a gs.spotdoc/1 document (its "spot" member). Throws std::invalid_argument
// (RangeParseError for ranges, json::ParseError for malformed JSON).
HuSpot compile_hu_spot(const std::string& spot_json);
HuSpot compile_hu_spot(const json::Value& spot);

using HuSpotCompiler = HuSpot (*)(const std::string& spot_json);
HuSpotCompiler& hu_spot_compiler();  // default: compile_hu_spot

}  // namespace gs::solfile
