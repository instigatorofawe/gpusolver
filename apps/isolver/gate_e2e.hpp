// S2 integration: the end-to-end scenario (iSolver --e2e DIR). One small flop spot through the whole S2 path
// with the real engine (hu_postflop, unless --engine says otherwise): Tab 1's estimate, Build, Go until the
// target (or Stop after a few seconds), then the browser: the root strategy, actions taken with the number
// keys, a turn card picked in the card picker (an isomorphic one, compared with its solved representative),
// the EV and Equity views, the combo detail, the NODE values, Save Solution (Standard) through the sheet,
// and the saved .isol reopened in browse mode with the same root values. Driven through the window's input
// path (pointer clicks at measured positions, keys, menu shortcuts) like the feature gate; results are
// "GATE e2e-<step> PASS|FAIL|INFO" lines, screenshots and e2e_result.json (the root EVs, for a comparison
// with bench/solve on the same spot) go to DIR.
#pragma once

#include <filesystem>
#include <memory>
#include <string>

namespace isolver {

class App;

// Writes the scenario's spot (<dir>/docs/e2e_flop.ispot) and returns it.
std::filesystem::path prepare_e2e(const std::string& dir);

// Starts the app and the scenario; quits the event loop when done. The counter holds the number of failed
// checks once the event loop has returned (-1 if the scenario never finished).
std::shared_ptr<int> run_e2e(App& app, const std::string& dir);

}  // namespace isolver
