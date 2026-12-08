// gs.spot/2 -> HU engine inputs (tree config, board, ranges, seats) for the gs.sol/2 load path (E7a, MC0b).
//
// compile_hu_spot delegates to the real spot adapter (E4, src/spot/spot.hpp: spot::compile), so the load
// path accepts exactly what check_spot accepts, including Pio's options, rake and the chip unit; the loader's
// tree fingerprint check still catches any disagreement with the tree the file was solved on.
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

// Accepts gs.spot/2 text or a gs.spotdoc/2 document (its "spot" member). Throws std::invalid_argument
// (RangeParseError for ranges, json::ParseError for malformed JSON).
HuSpot compile_hu_spot(const std::string& spot_json);
HuSpot compile_hu_spot(const json::Value& spot);

using HuSpotCompiler = HuSpot (*)(const std::string& spot_json);
HuSpotCompiler& hu_spot_compiler();  // default: compile_hu_spot

}  // namespace gs::solfile
