// U8 gate steps: Double Grid (View ▸ Double Grid ⌥⌘G, two side-by-side grids with one data selection per
// player), persistent draggable splitters (Large & Small layouts), Small compact layout ([Grid | Explorer],
// compact data strip, collapsible Combo Tiles, per-layout panel persistence), Auto layout switching, and
// View ▸ Layout ▸ Auto / Large / Small synced with Settings, plus light & dark screenshots.
#pragma once

#include "gate_nav.hpp"

namespace isolver {

void add_u8_steps(const GateHooks& h);

}  // namespace isolver
