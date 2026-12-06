// The S1 shell gate (docs/design/gui_s1_shell.md §5): the S0 Slint feature checks ported to the document
// window plus the shell's own (tabs, menus and their shortcuts, the native macOS menu's key equivalents,
// the text-field shortcut hand-off, file dialogs, window-state restore, Settings, About, the close guard,
// tooltip, context menu, clipboard), exercised in the running app through Slint's public event-dispatch
// API. Results are "GATE <feature> PASS|FAIL|INFO <detail>" lines; screenshots go to the gate directory.
#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace isolver {

class App;

// Copies the example spots into <dir>/docs (the gate saves and edits them there) and returns the one the
// gate opens first.
std::filesystem::path prepare_gate(const std::string& dir);

// Starts the app (app.start()) and the gate once the first document shows a grid; quits the event loop when
// done. The returned counter holds the number of failed checks once the event loop has returned (-1 if the
// gate never finished).
std::shared_ptr<int> run_gate(App& app, const std::string& dir);

}  // namespace isolver
