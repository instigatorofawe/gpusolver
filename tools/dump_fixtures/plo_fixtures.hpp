// PL6w (docs/design/pl6.md §10): the C7 hand-table fixtures of PLO4
// (tests/fixtures/plo/api/query_hands_plo4_*.json), shared by dump_fixtures --plo (writes them) and
// api_pl6w_fixtures (regenerates and compares within a tolerance: real-engine floats are not byte-stable
// across compilers).
#pragma once

#include <functional>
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

// PL7e (pl7e.md §3): the C7 runout report of exact PLO (tests/fixtures/plo/api/runouts_plo4.json): the turn
// spot of make() (Jc8d5d2s, 20 iterations), template "X/X/D*" (the river after check-check: OOP to act),
// kStrategy | kValues | kEquity. status not ok with `error` set on failure.
struct Report {
  std::string file;
  std::string path_template;
  uint32_t fields = 0;
  RunoutReport report;
};
// `inspect` (optional) sees the solved turn solution and its report before the solution is released, so a test can check the report against
// it without solving the spot again.
Report make_runouts(std::string& error, const std::function<void(Solution&, const RunoutReport&)>& inspect = {});

}  // namespace gs::api::plo_fixtures
