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
#include <vector>

namespace isolver {

class App;

// S3b (I1 measurements): the scenario on a given spot. With `spot` (a gs.spotdoc/1 .ispot or a gs.spot/1
// .json, e.g. schemas/examples/S4_QsJh2h.ispot) it solves that spot instead of the small flop, to each of
// `targets` in turn (Go to the first; when it finishes, Tab 1's accuracy is set to the next and Go continues
// the same solve), with no time limit on the solve; every target's iterations, exploitability, engine time
// and wall time go to e2e_result.json. A flop without an isomorphic turn card (rainbow) browses a plain one.
struct E2EOptions {
  std::filesystem::path spot;   // empty: the built-in small flop (target 0.1% pot)
  std::vector<double> targets;  // % pot; empty: 0.1 for the small flop, 1, 0.5, 0.3 for a given spot
};

// Writes the scenario's spot (<dir>/docs/e2e_flop.ispot, or <dir>/docs/<spot's stem>.ispot) and returns it.
std::filesystem::path prepare_e2e(const std::string& dir, const E2EOptions& opts = {});

// Starts the app and the scenario; quits the event loop when done. The counter holds the number of failed
// checks once the event loop has returned (-1 if the scenario never finished).
std::shared_ptr<int> run_e2e(App& app, const std::string& dir, const E2EOptions& opts = {});

}  // namespace isolver
