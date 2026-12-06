// One document window (gui.md §2.2, R3.3): a spot (.ispot, edit mode) or a solution (.isol, browse mode,
// D24) with its JobModel (10 Hz progress poll while active, D5) and BrowserModel (queries on the query
// thread, latest-wins). Port of the Swift Workspace / SpotWindow / SolutionWindow (b845c16
// apps/mac/Packages/SuiteKit/Sources/AppShell): tab and view state, Build / Go / Stop (D3, D34), the
// command routing of the menu bar (can / perform / is_on; items disabled, never hidden), the close guard
// for unsaved solves (D25), window-state restore, the log pane and the progress readout.
// All methods run on the Slint event-loop thread.
#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "adapters.hpp"
#include "app.h"
#include "app/browser_model.hpp"
#include "app/job_model.hpp"
#include "app/settings.hpp"
#include "app/undo.hpp"
#include "app/view_state.hpp"
#include "frame_probe.hpp"
#include "menus.hpp"
#include "shell_store.hpp"

namespace isolver {

class App;

struct DocumentSource {
  enum class Kind { kNewSpot, kSpotFile, kSolutionFile };
  Kind kind = Kind::kNewSpot;
  std::filesystem::path path;  // kSpotFile / kSolutionFile
  SpotDocument spot;           // kNewSpot
};

class Document {
 public:
  Document(App& app, int serial, DocumentSource src);  // throws std::runtime_error for unreadable spots
  ~Document();
  Document(const Document&) = delete;
  Document& operator=(const Document&) = delete;

  void show(const std::optional<WindowState>& restore);
  int serial() const { return serial_; }
  const std::filesystem::path& file() const { return file_; }
  bool browse_mode() const { return browse_; }
  std::string display_name() const;  // window title without the app name
  slint::ComponentHandle<DocumentWindow>& window() { return window_; }
  gs::app::JobModel& job() { return *job_; }
  gs::app::BrowserModel& browser() { return *browser_; }
  const SpotDocument& spot() const { return spot_; }
  gs::app::Tab tab() const { return tab_; }
  bool dirty() const { return dirty_; }
  bool has_source() const { return browser_ && browser_->source() != nullptr; }
  std::string node_id() const;  // the current node in the Settings form (Pio / canonical), "" without one

  // ---- Commands (menu bar, toolbar, keys; gui.md §2.12). App-level ids are forwarded to the App.
  void command(std::string_view id);
  MenuState menu_state(std::string_view id) const;
  void refresh_menus();
  void set_dynamic_menus(const std::vector<DynamicItem>& templates, const std::vector<DynamicItem>& recent,
                         const std::vector<DynamicItem>& windows);
  MenuAdapter& menus() { return menus_; }

  // ---- Closing (D25). request_close asks when an unsaved solve, a running solve or unsaved spot edits
  // would be lost; `done(true)` once the window is closed, `done(false)` when the user cancelled.
  bool needs_close_confirmation() const;
  void request_close(std::function<void(bool)> done = {});
  void close_now();  // records the window state, stops the job, hides the window
  WindowState current_window_state() const;

  // ---- Settings changed (Settings window): appearance, units default, node id form.
  void apply_settings(const gs::app::Settings& s);

  // ---- Saving. `done(ok)` after the file is written (or the user cancelled).
  void save_spot(bool save_as, std::function<void(bool)> done = {});
  void save_solution(std::function<void(bool)> done = {});
  bool has_unsaved_solve() const;
  bool solving() const;        // Building, Running or Stopping (menu rules: Backend, Paste Config)
  bool solve_running() const;  // Running or Stopping: closing loses the solve (the close guard, D25)
  bool saving_solution() const { return save_pending_ || saving_; }

  // ---- Instrumentation (gate, --measure).
  std::function<void()> on_first_grid;
  std::function<void(const std::string&)> on_event;  // every command / callback
  int grid_updates() const { return grid_updates_; }
  FrameProbe& probe() { return probe_; }
  void start_autostart();  // Build, then Go when Ready (--measure / gate / CLI flags)
  void set_status(const std::string& message);

 private:
  void tick();
  void emit(const std::string& e);
  void apply_job(const gs::app::JobModel::Update& u);
  void apply_browser();
  void apply_spot_summary(const std::string& spot_json, const std::string& name);
  void apply_view();
  void set_hover(int cls);
  void set_tab(gs::app::Tab t);
  void build_confirming_discard();
  void build();
  void go();
  void open_solution_async();
  void on_solution_opened(gs::app::SolutionRef sol, const gs::api::Status& st);
  void paste_config();
  void apply_tree_template(size_t index);
  void push_undo(const std::string& label, const SpotDocument& before);
  void set_spot(const SpotDocument& s);  // replaces the spot (undo / redo / edits): summary, stale tree
  void copy_text(const std::string& text, const std::string& what);
  void append_log(const std::string& line);
  void refresh_job_view();
  void close_step2(std::function<void(bool)> done);
  void continue_save();  // starts the pending save once the solve has stopped
  void finish_save(const gs::api::SaveResult& r);
  gs::api::EngineOptions engine_options() const;
  gs::api::Targets targets() const;
  void update_title();
  void measure_tick();
  void finish_measurement();
  gs::app::GridAppearance appearance() const;
  std::string node_display(const std::string& path, const std::string& pio_id) const;

  App& app_;
  int serial_;
  std::filesystem::path file_;
  bool browse_ = false;
  SpotDocument spot_;
  bool dirty_ = false;
  slint::ComponentHandle<DocumentWindow> window_;
  std::unique_ptr<gs::app::JobModel> job_;
  std::unique_ptr<gs::app::BrowserModel> browser_;
  gs::app::SolutionRef loaded_;  // browse mode: the opened .isol
  MenuAdapter menus_;
  GridAdapter grid_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> log_;
  slint::Timer poll_timer_;
  slint::Timer measure_timer_, offscreen_timer_;
  gs::app::UndoStack undo_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

  // View state (per window; restored from WindowState).
  gs::app::Tab tab_ = gs::app::Tab::kTree;
  bool show_log_ = true, panel_node_ = true, panel_detail_ = true, panel_dock_ = true;
  bool fill_by_weight_ = true, folded_hands_ = false;
  float zoom_ = 1.0f;
  gs::api::Performance perf_ = gs::api::Performance::kBalanced;
  std::string backend_ = "hybrid";
  bool text_focused_ = false;
  std::string restore_path_;  // node path to restore once a source exists

  int hover_ = -1, pinned_ = -1;
  // Save Solution: the app core's asynchronous save (core_shim.hpp). The outcome arrives in tick().
  std::filesystem::path save_file_;
  std::function<void(bool)> save_done_;
  bool save_pending_ = false, saving_ = false;
  bool solution_saved_ = false, went_ = false, autostart_ = false, opening_ = false;
  bool first_grid_ = false, measuring_done_ = false, running_seen_ = false, closing_ = false;
  int grid_updates_ = 0;
  uint32_t shown_iteration_ = 0;
  uint64_t poll_tick_ = 0;
  std::string shown_path_;
  const gs::app::BrowserSnapshot* applied_ = nullptr;
  std::chrono::steady_clock::time_point running_since_{};
  FrameProbe probe_;
  std::string status_;
  bool fullscreen_ = false;
  size_t log_seen_ = 0;          // job log lines already in log_
  int log_tick_ = 0;
  std::string spot_summary_for_;  // spot JSON the tree-tab summary shows
};

// SVG path commands (100 x 100 box) of the exploitability trace: x = seconds, y = log10(% pot), with the
// target line. Empty strings for fewer than two points.
struct SparkPaths {
  std::string line, target, caption;
};
SparkPaths sparkline_paths(const gs::api::Progress& p, double target);

}  // namespace isolver
