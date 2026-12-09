// MC7: the gate's preflop browser steps (gate_mc7.cpp; docs/design/mc7.md §5).
#pragma once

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

}  // namespace isolver
