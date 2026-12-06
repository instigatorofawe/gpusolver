// The S0 Slint feature gate (gui.md R3.4): multiple windows, menu bar, keyboard shortcuts, table views and
// text input, exercised in the running prototype through Slint's public event-dispatch API. Results are
// printed as "GATE <feature> PASS|FAIL|INFO <detail>" lines (docs/design/gui_s0.md §4 records them).
#pragma once

#include <memory>
#include <string>

#include "controller.hpp"

namespace isolver {

// Starts the gate once the first grid is on screen; quits the event loop when done. `dir` receives
// gate_spot.png and gate_shortcuts.png. The returned counter holds the number of failed checks once the
// event loop has returned (-1 if the gate never ran).
std::shared_ptr<int> run_gate(SpotController& c, const std::string& dir, const std::string& report_file);

}  // namespace isolver
