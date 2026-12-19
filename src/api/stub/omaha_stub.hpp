// Synthetic heads-up PLO postflop backend ("hu_postflop_omaha_stub", PL6x / plo_ui.md §7.3):
// uses PL2's real HandSet, taxonomy and OmahaBoardClassifier via gs::query_hands over deterministic
// synthetic strategies and values, without allocating a full OmahaSolver arena.
#pragma once

#include <memory>

#include "session/solve_backend.hpp"

namespace gs::api::stub {

struct OmahaStubOptions {
  bool blueprint = false;  // when true: sets card_abstraction/sampled/abstracted + synthetic buckets
  uint32_t ms_per_iter = 2;
  // PL7e-3 (tests): navigate / node answer kUnsupported below the root while query_hands answers everywhere, as a
  // PLO4 blueprint's postflop (engine option "root_node_views_only": true).
  bool root_node_views_only = false;
};

std::unique_ptr<session::SolveBackend> make_omaha_stub_backend(OmahaStubOptions opts = {});

}  // namespace gs::api::stub
