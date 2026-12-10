// MC18 (GUI part): the gate's preflop node locking steps (gate_mc18.cpp; docs/design/mc18.md §8).
#pragma once

#include "gate_nav.hpp"

namespace isolver {

// After the UA2 steps: a heads-up push / fold window on the real nlhe_mccfr (exact metrics), solved; Node Locking at
// the root (seat-aware, class mode): a class cell locked all-in, the rest moved to 30 % pushes by the slider and
// locked, applied; the preflop tab's gains, exploit values and Stop on a seat's gain; the solve against the lock;
// the browser's lock marks; the locks saved (Full) and shown read-only from the opened file.
void add_mc18_steps(const GateHooks& h);

}  // namespace isolver
