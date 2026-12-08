// U5: gate steps for Save Full, Continue Solving, Library window over Store (including
// "Made by an older version" listing), Favorites (⌘D, SolutionID-based), isolver:// deep links,
// and SolverRegistry window parking (docs/design/gui.md §6.3 U5; docs/design/ui_u5.md).
#pragma once

#include "gate_nav.hpp"

namespace isolver {

void add_u5_steps(const GateHooks& h);

}  // namespace isolver
