// OmahaSolver's batched river pass for a terminal backend (PL4g, docs/design/pl4g.md §3.2): the plan of each
// offloaded subtree and the pass's host rows. Internal to solver_omaha.cpp and solver_omaha_offload.cpp.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "gpusolver/solver_omaha.hpp"

namespace gs {

// One river subtree: the whole tree of a river root, or the child of one river-deal chance node of a turn root.
struct OmahaSolver::OffloadPlan {
  uint32_t root = 0;
  std::vector<uint32_t> order;                // subtree nodes in pre-order (children in action order)
  std::array<std::vector<int32_t>, 2> reach;  // [trav][node]: reach row in the board's block (-1 outside)
  std::vector<int32_t> out;                   // [node]: terminal row (terminals) or decision row (decisions)
  std::vector<uint32_t> terminals;            // in terminal-row order: showdowns first, then folds (pre-order)
  int reach_rows = 1, terms = 0, decs = 0, max_k = 1;
};

struct OmahaSolver::OffloadState {
  std::vector<OffloadPlan> plans;
  std::vector<int32_t> plan_of;  // [node]: plan of a river-deal chance node's child subtree, or of the root (0)
  int batch = 1;                 // river boards per batch
  std::vector<float> dec;        // [board][decs][row]: decision output rows
  std::vector<float> sigma;      // [board][max_k][row]
  std::vector<float> denom;      // [board][row]
  std::vector<OmahaTerminalTask> tasks;
};

}  // namespace gs
