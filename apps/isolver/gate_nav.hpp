// S2 U4a: the gate's browser-navigation and solution-file checks (iSolver --gate; gui.md §2.5, §2.8, §3.6,
// §3.7, §3.8). Driven through the window's real input path: key events (⌘ / ⇧⌘ arrows, ⌘[ ⌘], Backspace,
// ⌥⌘↑, typed cards, Escape), pointer clicks (a chance box of the line view, a card of the picker, Back, the
// Save Solution sheet's Save…) and the menu commands' shortcuts. gate.cpp builds a GateHooks from its Gate
// and calls add_u4a_steps at the end of its step list (the solved, saved first document A is still open).
#pragma once

#include <filesystem>
#include <functional>
#include <string>

#include "app.h"
#include "app/commands.hpp"

namespace isolver {

class App;
class Document;

struct GateHooks {
  App* app = nullptr;
  Document* doc = nullptr;  // the solved stub document (S3_QsJh2h)
  std::filesystem::path docs;  // the gate's document folder
  std::function<void(std::string, std::function<bool()>, int)> add;  // name, step, max ticks
  std::function<void(const std::string&, bool, const std::string&)> record;
  std::function<void(const std::string&, const std::string&)> info;
  std::function<bool(const slint::Window&, const std::string&)> shot;
  std::function<bool(const std::string&)> saw, saw_prefix;
  std::function<void()> clear_events;
  std::function<int()> waited;  // ticks the current step has waited
  std::function<void(slint::Window&, const gs::app::Shortcut&)> chord;
  std::function<void(std::filesystem::path)> answer_dialog;  // the next file dialog's answer (scripted)
  // Window snapshots: grab(w, slot) keeps one; differ(w, a, b, x0, y0, x1, y1) counts the pixels of the
  // logical rectangle that differ between snapshots a and b (-1 when one is missing).
  std::function<void(const slint::Window&, int)> grab;
  std::function<int(const slint::Window&, int, int, float, float, float, float)> differ;
};

void add_u4a_steps(const GateHooks& h);

// The S1 save-solution step: File ▸ Save Solution… now shows the sheet first; Save… it (the sheet's
// accepted callback, as its button and Return do).
void accept_save_sheet(Document& d);

}  // namespace isolver
