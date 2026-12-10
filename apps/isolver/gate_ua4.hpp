// UA4: the gate's 3-way postflop steps (gate_ua4.cpp; docs/design/ua4.md §4).
#pragma once

#include "gate_nav.hpp"

namespace isolver {

// A three-handed blueprint (SB, BB, BTN at 20bb, the 6-max rules, synthetic buckets, one iteration) made on a helper
// thread and opened from its file: its 3-way flop shows three seat panels with equity, the ≈ abstracted and 3-way
// pot badge, and the heads-up-only views (runouts, node locking, Solve This Flop Exactly) off with "(heads-up pots
// only)". Then File ▸ New ▸ NLHE 3-way postflop through the game chooser: the 3-way setup tab, a range edited, the
// synthetic abstraction, Build and Go for two iterations on nlhe_mccfr, and the Browser at its root (three panels,
// the badge, 3-way equity) and after a fold (the folded seat marked).
void add_ua4_steps(const GateHooks& h);

}  // namespace isolver
