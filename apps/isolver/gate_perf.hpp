// S3b (I1 measurements, gui.md §3.6 and the Performance row of §3.10): the responsiveness scenario
// (iSolver --perf DIR). One spot (S3 / S4 from schemas/examples) is built and solved with the real engine
// (no accuracy stop) on the performance profile and backend of the launch flags, through the window's input
// path as the e2e scenario does. While it solves:
//   * frame probe: the window redraws every frame (the S0 probe's animated strip); frame interval and render
//     CPU time per frame, over a window of `window_s` seconds;
//   * scripted browsing: one navigation per second (number key, Backspace, a turn node through the history
//     path, ⌘↓ on the turn card, ⌥⌘↑ to the root) plus continuous hover over the grid (a pointer move every
//     16 ms); each navigation's latency from the key press to the answer applied on the window, and to the
//     first frame drawn after it ("end to end"); no value refresh is ever requested;
//   * solver throughput over the window (iterations per wall second, and the engine's ms per iteration);
//   * bursts of ten ⌘↓ (⌘↑) presses 30 ms apart at a turn node: settle time after the last press.
// Then Stop, and the same navigations and bursts on the stopped solve ("paused"). Results: "GATE perf-*"
// lines (INFO; FAIL only when the scenario itself breaks: a navigation that never arrives, no frames) and
// perf_result.json in DIR, with every latency sample. The acceptance limits are applied by the reader
// (docs/design/gui_s3b.md).
#pragma once

#include <filesystem>
#include <memory>
#include <string>

namespace isolver {

class App;

struct PerfOptions {
  std::filesystem::path spot;  // gs.spotdoc/2 or gs.spot/2; empty: the bundled S3_QsJh2h template
  double window_s = 30;        // the measurement window while solving
  double warmup_s = 3;         // after the solve is Running (GPU warm-up done) and before the window
  int bursts = 6;              // ⌘↓ / ⌘↑ bursts while running, and as many paused
  int view_switches = 10;      // alternating Equity / Strategy+EV switches while running
  int paused_navigations = 36;
  bool idle = false;           // --perf-idle: no frame-probe strip, no hover, no navigation (measure idle redraws + throughput)
  bool tree_tab = false;       // --perf-tab tree: stay on Tab 1 instead of switching to Browser
};

// Writes the spot to <dir>/docs/<stem>.ispot with no accuracy stop and returns it.
std::filesystem::path prepare_perf(const std::string& dir, const PerfOptions& opts);

// Starts the app and the scenario; quits the event loop when done. The counter holds the number of failed
// checks once the event loop has returned (-1 if the scenario never finished).
std::shared_ptr<int> run_perf(App& app, const std::string& dir, const PerfOptions& opts);

}  // namespace isolver
