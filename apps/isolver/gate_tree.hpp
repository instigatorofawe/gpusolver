// S2 U3: the gate checks of Tab 1 (docs/design/gui_s2_u3.md §5), appended to the S1 gate (gate.cpp). They
// open their own copy of the S3 spot and drive the spot editor through the real input path: pointer clicks
// and drags at the probed geometry (TreeTab.probe), key presses into the focused LineEdit / TextEdit, and
// menu shortcuts through the window's key path. Results are GATE lines like the S1 gate's.
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace slint {
class Window;
}

namespace isolver {

class App;

struct TreeGateHost {
  App& app;
  std::string dir;  // the gate directory (screenshots, docs/)
  std::function<void(std::string, std::function<bool()>, int)> add;  // a step: run until it returns true
  std::function<void(const std::string&, bool, const std::string&)> record;
  std::function<void(const std::string&, const std::string&)> info;
  std::function<bool(const slint::Window&, const std::string&)> shot;
  std::function<int()> waited;  // ticks the current step has been waiting
  std::vector<std::string>* events;
};

void add_tree_tab_gate_steps(const TreeGateHost& host);

}  // namespace isolver
