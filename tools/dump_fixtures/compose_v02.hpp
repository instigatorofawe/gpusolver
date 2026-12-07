// Reference compositions of the v0.2 queries (W1, docs/design/gui_contracts.md §4.3-§4.4) from v0.1 queries
// on a Solution: runouts() from one navigate() per card, line_freq from one navigate() per line node, the
// template outline from a walk over navigate() / chance(). They write the C7 v0.2 seeds on the stub engine
// before E9 exists, and they are E9's oracle: Solution::runouts / outline and kLineFreq must agree with them
// (exactly in structure, within float tolerance in numbers). Slow on purpose (no caching); tools and tests only.
#pragma once

#include <string>

#include "gpusolver/api/engine.hpp"

namespace gs::api::compose {

// The runout report of `path_template` (one "D*"), with `fields` as Solution::runouts.
RunoutReport runouts(Solution& sol, const std::string& path_template, uint32_t fields);

// navigate(q) with every header's line_freq filled (the line and the node's own header).
NavResult navigate_with_line_freq(Solution& sol, NodeQuery q);

// The template outline from `from_path` (a template or concrete path) down `depth` levels (< 0: all).
TreeOutline outline(Solution& sol, const std::string& from_path, int32_t depth);

}  // namespace gs::api::compose
