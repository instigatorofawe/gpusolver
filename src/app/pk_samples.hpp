// C3' app core, PokerUI port (S1 components): deterministic synthetic nodes for the component gallery and
// tests, covering what the C7 fixtures do not (they all have two actions): up to 8 actions, boards that
// block whole classes, and an empty range. Not used by the app itself.
#pragma once

#include <cstdint>
#include <span>

#include "gpusolver/api/types.hpp"

namespace gs::app {

struct SampleNodeOptions {
  int actions = 3;            // 1..8: Check, Bet 25 / 33 / 50 / 75 / 100 / 150 % of the pot, All-in
  bool facing_bet = false;    // Fold, Call, Raise to ... instead (actions 2..8)
  uint32_t seed = 1;
  double range_share = 0.6;   // share of classes in range (0 = empty range)
  bool with_values = true;    // ev, equity, eqr, action_ev
};

// A decision node of seat 0 ("OOP", "BB") against seat 1 ("IP", "BTN") at pot 100, stacks 1000.
// `board` are display cards (3..5). Same options and board -> same node.
gs::api::NodeView sample_node(std::span<const int32_t> board, const SampleNodeOptions& options);

}  // namespace gs::app
