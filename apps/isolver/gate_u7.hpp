// U7: the gate's graph and Range Explorer steps (gate_u7.cpp; docs/design/ui_u7.md §3.2).
#pragma once

#include "gate_nav.hpp"

namespace isolver {

// On the solved first document (GateHooks::doc), after the follow-up steps: layout, row clicks and right
// clicks, the row hover preview, the action selection, the suit rows, typed expressions, navigation and Esc,
// ⇧⌘X, Customize…, Node as CSV and Copy, light and dark screens.
void add_u7_steps(const GateHooks& h);

}  // namespace isolver
