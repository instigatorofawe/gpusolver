// The Spot window controller of the S0 prototype: wires one SpotWindow (ui/spot_window.slint) to a JobModel
// and a BrowserModel (C3' app core). All methods run on the Slint event loop thread; the BrowserModel's
// query thread posts back through slint::invoke_from_event_loop.
#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "adapters.hpp"
#include "app.h"
#include "app/browser_model.hpp"
#include "app/job_model.hpp"
#include "app/settings.hpp"
#include "frame_probe.hpp"

namespace isolver {

struct RunOptions {
  std::string spot_file;  // .ispot document or gs.spot/1 JSON
  std::string engine_id = "hu_postflop";
  std::optional<std::string> backend;  // overrides the document's engine options
  int32_t threads = 0;
  std::optional<double> target;  // % pot
  uint32_t max_iters = 0;
  bool autostart = true;         // Build, then Go when Ready
  double measure_s = 0;          // > 0: frame probe for this long while Running, then report
  double measure_delay_s = 1.0;  // after the first grid while Running
  double auto_quit_s = 0;        // > 0: quit after this long (a safety net for scripted runs)
  std::string snapshot;          // PNG of the Spot window after the measurement / gate
  std::string report;            // write the measurement / gate report here as well (text)
  bool gate = false;             // run the Slint feature gate (gate.cpp) instead of measuring
  bool gallery = false;          // show the component gallery
};

class SpotController {
 public:
  explicit SpotController(RunOptions o);
  ~SpotController();

  void start();  // shows the window, builds (and goes) if autostart
  slint::ComponentHandle<SpotWindow>& window() { return window_; }
  gs::app::JobModel& job() { return *job_; }
  gs::app::BrowserModel& browser() { return *browser_; }
  void command(std::string_view id);
  void show_shortcuts();
  slint::ComponentHandle<ShortcutsWindow>* shortcuts() { return shortcuts_ ? &*shortcuts_ : nullptr; }
  void quit();

  // Hooks for the gate and the measurement (event loop thread).
  std::function<void()> on_first_grid;        // the first snapshot applied
  std::function<void(std::string)> on_event;  // every command / callback, for the gate's checks
  int grid_updates() const { return grid_updates_; }
  FrameProbe& probe() { return probe_; }
  const std::string& probe_error() const { return probe_error_; }

 private:
  void tick();
  void apply_browser();
  void apply_job();
  void set_hover(int cls);
  void measure_tick();
  void finish_measurement();
  gs::app::ViewState view_with_mode(gs::app::ViewMode m) const;

  RunOptions opt_;
  gs::app::Settings settings_;
  std::string spot_json_;
  gs::api::EngineOptions engine_;
  gs::api::Targets targets_;
  slint::ComponentHandle<SpotWindow> window_;
  std::optional<slint::ComponentHandle<ShortcutsWindow>> shortcuts_;
  std::unique_ptr<gs::app::JobModel> job_;
  std::unique_ptr<gs::app::BrowserModel> browser_;
  GridAdapter grid_;
  slint::Timer poll_timer_;
  slint::Timer measure_timer_;
  slint::Timer offscreen_timer_;
  int hover_ = -1, pinned_ = -1;
  bool went_ = false, first_grid_ = false, measuring_done_ = false;
  int grid_updates_ = 0;
  uint32_t shown_iteration_ = 0;
  std::string shown_path_;
  const gs::app::BrowserSnapshot* applied_ = nullptr;
  std::chrono::steady_clock::time_point running_since_{}, started_{};
  bool running_seen_ = false;
  FrameProbe probe_;
  std::string probe_error_;
  int sort_column_ = -1;
  bool sort_ascending_ = true;
};

std::string load_spot(const std::string& file, gs::api::EngineOptions& engine, gs::api::Targets& targets);
bool snapshot_window(const slint::Window& w, const std::string& png, std::string* error = nullptr);

}  // namespace isolver
