// S2 U4a: the gate's browser-navigation and solution-file checks (iSolver --gate; gui.md §2.5, §2.8, §3.6,
// §3.7, §3.8). Driven through the window's real input path: key events (⌘ / ⇧⌘ arrows, ⌘[ ⌘], Backspace,
// ⌥⌘↑, typed cards, Escape), pointer clicks (a chance box of the line view, a card of the picker, Back, the
// Save Solution sheet's Save…) and the menu commands' shortcuts. A step set (gate_steps.hpp) after the S1 and
// U3 steps, on the solved, saved first document A.
#pragma once

#include "gate_steps.hpp"

namespace isolver {

class Document;

// The S1 save-solution step: File ▸ Save Solution… now shows the sheet first; Save… it (the sheet's
// accepted callback, as its button and Return do).
void accept_save_sheet(Document& d);

}  // namespace isolver
