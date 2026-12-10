// UA6 (docs/design/ua6.md; unified_app.md §3.9): the gate's "stable layout while solving" steps (gate_ua6.cpp).
#pragma once

#include "gate_nav.hpp"

namespace isolver {

// A heads-up stub solve and a preflop stub solve, each watched for a few seconds on its setup tab (Run details
// open; the preflop one with its Node locks section) and on the Browser: on every tick the geometry of the live
// widgets (LiveLayout probes: the status bar's fields, the tabs' columns, metric lines, rows, sparkline and log)
// and of every probed control (TreeState, ViewsBridge) is sampled, and the step fails if any rectangle moves or
// resizes, or appears or goes, while only the values change. The values must change meanwhile, in length too (the
// iteration, the metric or the time gains a digit), so the check is not vacuous.
void add_ua6_steps(const GateHooks& h);

}  // namespace isolver
