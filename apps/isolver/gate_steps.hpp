// The GUI gate's step sets (iSolver --gate; docs/design/gui_contracts.md §3.5). Every gate file registers its own
// steps: at namespace scope of gate_<pkg>.cpp,
//
//   const GateStepRegistration kGateSteps(2400, "ua7", add_ua7_steps);
//
// and the gate (gate.cpp) adds the registered sets in the order of their keys right after app.start() has opened
// the first document; the steps themselves start ticking once that document shows its grid. So add_<pkg>_steps
// only adds steps: read the document's window or grid inside a step, not while adding them. A new package adds its
// file and edits nothing shared. The keys are fixed numbers (not link or
// initialisation order), so the step order is the same on every platform and build; two sets with one key stop
// the gate at start. List the keys in use with `grep -n GateStepRegistration apps/isolver/*.cpp`.
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "app.h"
#include "app/commands.hpp"

namespace isolver {

class App;
class Document;
namespace gate_core {
struct Gate;
}

// What a step set gets from the gate: the app, the solved first document and the gate's step and record calls.
struct GateHooks {
  App* app = nullptr;
  Document* doc = nullptr;  // the solved stub document (S3_QsJh2h)
  std::filesystem::path docs;  // the gate's document folder
  std::string dir;  // the gate directory (screenshots, docs/)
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
  std::vector<std::string>* events = nullptr;  // the app's events since the last clear_events
  gate_core::Gate* gate = nullptr;  // the gate itself: its own step sets (gate_core.hpp) only
};

using GateStepsFn = void (*)(const GateHooks&);

struct GateStepSet {
  int order = 0;            // the set's place in the gate: ascending
  const char* name = "";    // the package ("u7", "ua6")
  GateStepsFn add = nullptr;
};

// Registers a step set at static initialisation (an object at namespace scope of the set's gate file).
struct GateStepRegistration {
  GateStepRegistration(int order, const char* name, GateStepsFn add);
};

// The registered sets, ascending by key. Two sets with the same key are a programming error: the gate prints both
// and aborts before its first step.
std::vector<GateStepSet> gate_step_sets();

}  // namespace isolver
