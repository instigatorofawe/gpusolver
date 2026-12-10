// MC7: the gate's preflop browser steps (gate_mc7.cpp; docs/design/mc7.md §5).
#pragma once

#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>

#include "gate_nav.hpp"

namespace isolver {

// After the U7 steps: opens the default preflop preset (6-max 100bb) in a new window on the synthetic preflop
// engine, checks the setup tab (presets, fields, rules, the metric's unit), builds and solves it, then the
// Browser's spot selector (seat chips in action order, a chip click selects the grid seat, Spots ▾ and a
// spot), the absence of legacy-format node ids, and a push / fold preset; screenshots of both tabs.
void add_mc7_steps(const GateHooks& h);
// MC7b: saved preflop solutions from disk. Two files made in-process with the real engines (a 6-max preflop
// solution, flops paid at equity, and an MC10 HU blueprint over synthetic buckets; one iteration each, the test
// equity tables) are opened through File ▸ Open's path: each opens as a preflop window at once, browses the
// preflop grid and Spots ▾ (6-max), and a postflop node of the blueprint.
void add_mc7b_steps(const GateHooks& h);
// UA1 (docs/design/ua1.md, Stage 2): the unified browser on blueprints. A 6-max blueprint (one size a street,
// synthetic buckets) opens preflop; at the BTN-vs-BB flop root the strip's Choose flop… opens the three-slot
// picker, three clicks deal Q♠J♥2♥; the flop node has the board and suit rows, two seat panels, the ≈ abstracted
// badge and runouts; Random Flop and Last Flop; the turn deal's street. Then a HU blueprint whose abstraction file
// is missing: the flop root says so, and Find abstraction file… reopens it with a chosen file.
void add_ua1_steps(const GateHooks& h);
// UA2 (docs/design/ua2.md; gate_ua2.cpp): Solve This Flop Exactly. A heads-up blueprint's flop solved in a linked
// heads-up window (the stub engine) that saves itself; its root values side by side, From Blueprint at a
// translated turn node, Compare with Blueprint…, and the saved solve found again (also from an isomorphic flop).
void add_ua2_steps(const GateHooks& h);
// UA3 (docs/design/ua3.md; gate_ua3.cpp): one way to start any solve. File ▸ New's game chooser (⌘N, a click,
// Return, ↑, Escape) opens each game with a valid spot; the next launch preselects the kind used last and Return
// opens it; files, a restored session, --no-restore and --new-game skip the chooser; the preflop setup tab's
// Postflop section edits the spot and shows the abstraction's cache state; that blueprint solves briefly on the real
// engine and browses into a flop.
void add_ua3_steps(const GateHooks& h);
// UA5 (docs/design/ua5.md; gate_ua5.cpp): custom rake structures. A preflop window's Rake ▸ Custom... opens the rake
// editor sheet; a structure with two tiers is typed in (Add tier clicked), saved to the library (its file) and Used:
// game.rake with cap_tiers, one undo step. A heads-up window's "from structure" row fills Rake % and Rake cap for six
// and three players dealt in; its Edit structures… link opens the library, where Delete removes the structure.
void add_ua5_steps(const GateHooks& h);
// One iteration of `spot_file` (a gs.spotdoc/2 example) with its own engine and `extra` merged into its options,
// `edit` applied to its spot, saved Standard to `out`. Empty on success, else what failed. Blocking.
std::string make_gate_solution(const std::filesystem::path& spot_file, const nlohmann::json& extra,
                               const std::filesystem::path& out,
                               const std::function<void(nlohmann::json&)>& edit = {});

}  // namespace isolver
