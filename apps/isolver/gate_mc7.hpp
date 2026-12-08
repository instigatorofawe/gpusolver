// MC7: the gate's preflop browser steps (gate_mc7.cpp; docs/design/mc7.md §5).
#pragma once

#include "gate_nav.hpp"

namespace isolver {

// After the U7 steps: opens the default preflop preset (6-max 100bb) in a new window on the synthetic preflop
// engine, checks the setup tab (presets, fields, rules, the metric's unit), builds and solves it, then the
// Browser's spot selector (seat chips in action order, a chip click selects the grid seat, Spots ▾ and a
// spot), the absence of legacy-format node ids, and a push / fold preset; screenshots of both tabs.
void add_mc7_steps(const GateHooks& h);

}  // namespace isolver
