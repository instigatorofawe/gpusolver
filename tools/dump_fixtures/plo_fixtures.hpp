// PL6w (docs/design/pl6.md §10): the C7 hand-table fixtures of PLO4
// (tests/fixtures/plo/api/query_hands_plo4_*.json), shared by dump_fixtures --plo (writes them) and
// api_pl6w_fixtures (regenerates and compares within a tolerance: real-engine floats are not byte-stable
// across compilers).
#pragma once

#include <string>
#include <vector>

#include "gpusolver/api/engine.hpp"

namespace gs::api::plo_fixtures {

struct Page {
  std::string file;  // file name in tests/fixtures/plo/api
  HandTableQuery query;
  HandTablePage page;
};

// Solves the three PLO4 spots (river, turn and flop roots, narrow ranges) on hu_postflop_omaha jobs for a
// fixed number of iterations (the engine's results do not depend on the thread count) and answers the fixture
// queries. Empty with `error` set on failure.
std::vector<Page> make(std::string& error);

}  // namespace gs::api::plo_fixtures
