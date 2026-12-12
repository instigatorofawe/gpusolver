// One document window (gui.md §2.2, R3.3): the Slint DocumentWindow of one gs::app::Workspace (the app
// core's model of a Spot window: document, JobModel, BrowserModel, the .isol loader in browse mode, the
// close guard and every window command's can / is_on / perform). This class is the toolkit side only:
// the window and its models (the C10' component feeds), the menu bar, the poll timer, the log pane, the
// clipboard, the dialogs the Workspace asks for (Outcome::kPrompt / kNeedsPath / kClose) and the items the
// core leaves to the shell (clipboard, Copy / Paste Config, Tree ▸ Templates, Revert, window items).
// All methods run on the Slint event-loop thread.
//
// Lifetime: the Workspace belongs to the AppModel. Once the window closes, App::document_closed drops the
// Workspace and ws_ becomes null; every callback checks it (a late Slint or timer callback is a no-op).
#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app.h"
#include "browser_views.hpp"
#include "app/game_chooser.hpp"
#include "app/pk_combo.hpp"
#include "app/pk_grid.hpp"
#include "app/ui_state.hpp"
#include "app/workspace.hpp"
#include "component_adapters.hpp"
#include "frame_probe.hpp"
#include "menus.hpp"

namespace isolver {

class App;
class TreeTabController;  // S2 U3: Tab 1 (tree_tab.hpp)
class TreeEditorController;     // U9: tree_editor_controller.hpp
class PreflopTreeEditorController;  // MC21b: preflop_tree_editor_controller.hpp
class RunoutsController;        // U10: runouts_controller.hpp
class PreflopTabController;     // MC7: Tab 1 of a preflop document (preflop_tab.hpp)
class ThreeWayTabController;    // UA4: Tab 1 of a 3-way postflop document (threeway_tab.hpp)
class NavController;            // S2 U4a: browser_nav.hpp
class SolutionFilesController;  // S2 U4a: solution_files.hpp
class NodeLockController;       // U11: node_lock_controller.hpp
class CompareNodesController;   // U11: compare_nodes_controller.hpp
class RakeEditorController;     // UA5: rake_editor_controller.hpp
class AbstractionController;    // UA7: abstraction_controller.hpp

class Document {
 public:
  Document(App& app, gs::app::Workspace& ws, int serial);
  ~Document();
  Document(const Document&) = delete;
  Document& operator=(const Document&) = delete;

  // Shows the window at `frame` (logical pixels; invalid = the preferred size, placed by the system).
  void show(const std::optional<gs::app::WindowFrame>& frame);
  int serial() const { return serial_; }
  gs::app::Workspace* workspace() const { return ws_; }  // nullptr once closed
  // The document's file: the .ispot / .json, or the .isol in browse mode; empty when untitled.
  std::filesystem::path file() const;
  bool browse_mode() const { return ws_ && ws_->browse_mode(); }
  std::string display_name() const;  // the window list's title (the Workspace's, without "Edited")
  slint::ComponentHandle<DocumentWindow>& window() { return window_; }
  gs::app::JobModel& job() { return ws_->job(); }
  gs::app::BrowserModel& browser() { return ws_->browser(); }
  gs::app::Tab tab() const { return ws_ ? ws_->tab() : gs::app::Tab::kTree; }
  bool dirty() const { return ws_ && ws_->document().edited(); }
  bool has_source() const { return ws_ && ws_->browser().source() != nullptr; }
  std::string node_id() const;  // the current node in the Settings form (Pio / canonical), "" without one
  const gs::app::GridInteraction& interaction() const { return views_.interaction(); }
  const gs::app::ActionFilter& filter() const { return views_.filter(); }
  BrowserViews& views() { return views_; }  // S2 U4b: the browser's content views
  // A sheet, dialog or picker opened inside the window over the control under the pointer: the window gets no
  // pointer event, so that control keeps its hover and its tooltip stays up over the sheet until the pointer
  // moves. This sends a pointer exit on the next turn of the event loop (never inside the handler that opened
  // the sheet); the next pointer move hovers what is under the pointer, the sheet.
  void drop_hover();

  // ---- Commands (menu bar, status bar, tab strip, keys; gui.md §2.12). App-level ids are forwarded to the App.
  void command(std::string_view id);
  MenuState menu_state(std::string_view id) const;
  void refresh_menus();
  void set_dynamic_menus(const std::vector<DynamicItem>& templates, const std::vector<DynamicItem>& recent,
                         const std::vector<DynamicItem>& ranges, const std::vector<DynamicItem>& favorites,
                         const std::vector<DynamicItem>& windows);
  MenuAdapter& menus() { return menus_; }

  // ---- Closing (D25). request_close runs the Workspace's close guard (its prompts and save dialogs);
  // `done(true)` once the window is closed, `done(false)` when the user cancelled or a save failed.
  void request_close(std::function<void(bool)> done = {});
  // Closes at once without questions (auto-quit, the end of a gate run): the solve stops, nothing is saved.
  void close_now();
  bool closing() const { return closing_; }
  gs::app::WindowFrame current_frame() const;
  const gs::app::WindowFrame& frame_at_close() const { return frame_at_close_; }

  // ---- Settings changed (AppModel pushed them to the Workspace): redraw what depends on them.
  void apply_settings();
  void apply_theme();  // U11: propagate ThemeState / DataColors to auxiliary windows (Node Locking, Compare Nodes)
  // Linux Settings ▸ Theme's radio items from the setting (also after a click that changed nothing: Slint
  // toggles a clicked checkable item itself).
  void apply_theme_menu();

  bool has_unsaved_solve() const { return ws_ && ws_->has_unsaved_solve(); }
  bool solving() const;  // Building, Running or Stopping
  bool saving_solution() const { return ws_ && ws_->saving_solution(); }
  void continue_solving();  // U5: BrowseBanner "Continue Solving" button
  void refresh_parked_view();  // U5: SolverRegistry parked/unparked this window

  // ---- Instrumentation (gate, --measure).
  std::function<void()> on_first_grid;
  std::function<void(const std::string&)> on_event;  // every command / callback
  // After a new browser snapshot is on the window (the grid and views applied; S3b's latency probe).
  std::function<void(const gs::app::BrowserSnapshot&)> on_snapshot_applied;
  int grid_updates() const { return grid_updates_; }
  FrameProbe& probe() { return probe_; }
  void start_autostart();  // Build, then Go when Ready (--measure / gate / CLI flags)
  void set_status(const std::string& message);
  TreeTabController* tree_tab() { return tree_.get(); }  // S2 U3; null once closed and for preflop documents
  PreflopTabController* preflop_tab() { return pf_.get(); }  // MC7; null for HU documents and once closed
  RakeEditorController* rake_editor() { return rake_.get(); }  // UA5: the rake editor sheet, the tree tab's row
  AbstractionController* abstractions() { return abs_.get(); }  // UA7: the card-abstraction sheet and builds
  ThreeWayTabController* three_way_tab() { return tw_.get(); }  // UA4; null for other documents and once closed
  TreeEditorController* tree_editor() { return tree_editor_.get(); }  // U9; null once closed
  // MC21b: a preflop document's Preflop Tree Editor; null for other documents and once closed.
  PreflopTreeEditorController* preflop_tree_editor() { return pf_editor_.get(); }
  RunoutsController* runouts() { return runouts_.get(); }  // U10; null once closed
  void open_node_locking(std::vector<int> preselect = {});  // U11
  void open_compare_nodes();                                // U11
  // UA1 (unified_app.md §3.4): File ▸ Find Abstraction File… (a dialog), and its result (the gate calls it directly).
  void find_abstraction_file();
  void use_abstraction_file(const std::filesystem::path& file);
  NodeLockController* node_lock() { return node_lock_.get(); }
  CompareNodesController* compare_nodes() { return compare_nodes_.get(); }
  // L1: where the tab strip drew a tab (window coordinates; the gate clicks it), nullopt before layout.
  struct TabGeometry {
    float x = 0, y = 0, width = 0, height = 0;
  };
  std::optional<TabGeometry> tab_geometry(gs::app::Tab t) const;
  // UA2: where the link bar drew the button of command `id` (window coordinates; the gate clicks it), nullopt
  // while the bar or the button is not shown; the bar's current text.
  std::optional<TabGeometry> link_button_geometry(std::string_view id) const;
  const gs::app::LinkBar& link_bar() const { return link_bar_; }
  void sync_link_bar();  // the bar from AppModel::link_bar (each tick; cheap when nothing changed)
  std::string connection() const;  // the status bar's "Connected: ..." text
  // ---- UA3 (unified_app.md §3.6): File ▸ New's game chooser, a sheet over this window. `launch_window`: the window
  // was opened for the chooser (the launch, or File ▸ New with no window): while it stays pristine, another game
  // replaces it instead of opening beside it. Return opens the selected game (App::game_chosen), Escape closes it.
  void show_game_chooser(gs::app::GameKind preselect, bool launch_window);
  void close_game_chooser();
  bool game_chooser_open() const { return chooser_.has_value(); }
  const gs::app::GameChooser* game_chooser() const { return chooser_ ? &*chooser_ : nullptr; }
  bool launch_window() const { return launch_window_; }
  // Where the sheet drew row `index` (>= 0) or a button (-1 Open, -2 Cancel), window coordinates; the gate clicks.
  std::optional<TabGeometry> game_chooser_geometry(int index) const;
  // Untitled, unedited, nothing built or opened: a window that may give way to another game.
  bool pristine() const;
  gs::app::GameKind game_kind() const;  // preflop / blueprint or heads-up postflop (the window's setup tab)
  // A Workspace outcome produced outside this window's own commands (App: Library ▸ Continue's memory question).
  void handle_outcome(const gs::app::Outcome& o) { handle(o); }

 private:
  friend class NavController;            // S2 U4a
  friend class SolutionFilesController;  // S2 U4a
  friend class RunoutsController;        // U10
  void tick();
  void emit(const std::string& e);
  void bind_window();
  // The Workspace's answers: prompts, save dialogs, closing.
  void handle(const gs::app::Outcome& o);
  void show_prompt(const gs::app::Prompt& p);
  void show_reapply_offer();  // U11: offer to re-apply locks after a rebuild dropped them
  void ask_path(gs::app::SaveKind kind, const std::filesystem::path& proposed);
  void close_confirmed();  // after Outcome::kClose
  void settle_close();     // a close in progress that can no longer complete reports done(false)
  bool close_quits_with_build();  // UA7: the last window, a build running: the app asks Quit instead (true)
  void sync_status();      // the Workspace's status line into the status bar and the log
  // Views.
  void apply_view();
  void sync_window_layout(float width = -1.0f, float height = -1.0f, bool force = false);  // U8: Auto/Large/Small resolution
  void apply_browser();
  void apply_browser_now();
  void apply_grid();
  void apply_combo();
  void apply_spot_summary();
  void refresh_job_view(bool update_menus = true);
  bool passive_live_query() const { return passive_live_query_; }
  void update_title();
  void append_log(const std::string& line);
  void flush_pending_logs();
  void copy_text(const std::string& text, const std::string& what);
  // Shell items.
  bool shell_command(std::string_view id);  // true when handled here
  void paste_config();
  void export_node_csv();   // U7: File ▸ Export ▸ Node as CSV…
  void export_grid_image(); // U15: File ▸ Export ▸ Grid Image…
  void apply_tree_template(size_t index);
  void revert();
  void measure_tick();
  void finish_measurement();

  App& app_;
  gs::app::Workspace* ws_;
  int serial_;
  slint::ComponentHandle<DocumentWindow> window_;
  MenuAdapter menus_;
  pk::LineFeed line_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> log_;
  std::shared_ptr<slint::VectorModel<InfoRow>> stats_rows_;
  slint::Timer poll_timer_;
  slint::Timer measure_timer_, offscreen_timer_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

  // S2 U4b: the grid, NODE / VIEW columns, action summary and filter, combo detail and dock, with the grid
  // interaction (hover / pin / focus / selection / ⌥ freeze) and the combo sort (browser_views.hpp).
  BrowserViews views_;

  // Closing and dialogs.
  std::function<void(bool)> close_done_;  // a close in progress (request_close)
  bool close_deferred_ = false;           // a close came while another question was open
  bool asking_ = false;                   // a prompt or file dialog of this window is open
  bool closing_ = false;
  bool fullscreen_ = false;
  float last_win_w_ = 0.0f, last_win_h_ = 0.0f;  // U8: last reported logical window size
  bool layout_synced_ = false;                   // U8: avoid redundant apply_layout() on idle ticks
  gs::app::WindowFrame frame_at_close_;

  bool went_ = false, autostart_ = false;
  bool pending_go_after_stop_ = false;  // U5 (m3): wait for other solve to stop before issuing solver.go
  uint64_t focus_token_ = 0;            // U5 (B3): native window activation observer token
  bool was_window_active_ = false;      // U5 (B3): rising-edge fallback check in tick()
  bool first_grid_ = false, measuring_done_ = false, running_seen_ = false;
  int grid_updates_ = 0;
  std::string shown_path_, shown_status_, summary_for_;
  const gs::app::BrowserSnapshot* applied_ = nullptr;
  std::chrono::steady_clock::time_point running_since_{};
  FrameProbe probe_;
  int log_tick_ = 0;
  bool text_focused_ = false;
  bool shown_heat_ = false;  // the last view mode was a value view (its snapshot re-applies on a change)
  bool pending_live_browser_ = false;  // deferred background live-refresh snapshot, coalesced into tick()
  bool in_live_tick_ = false;          // true while Document::tick() is running ws_->tick()
  bool passive_live_query_ = false;    // latest BrowserModel query was a passive live refresh while Running
  uint64_t last_queries_sent_ = 0;     // BrowserModel::queries_sent() last seen by apply_browser()
  bool tree_job_dirty_ = false;        // stats_rows / calc_spark skipped while on Browser tab
  std::vector<std::string> pending_logs_;  // job log lines buffered until the next 100 ms tick (≤ 10 Hz)
  gs::app::ViewState shown_view_;
  struct SparkKey {
    size_t n = 0;
    double last_x = 0, last_y = 0, target = -1;
    float aspect = -1;
    bool valid = false;
    bool operator==(const SparkKey&) const = default;
  };
  SparkKey status_spark_key_, calc_spark_key_;
  // L1: the tab strip's model and geometry, the Linux Settings ▸ Theme submenu.
  std::shared_ptr<slint::VectorModel<TabEntry>> tabs_;
  std::vector<TabGeometry> tab_geometry_;
  // UA2: the link bar as shown and its buttons' geometry.
  gs::app::LinkBar link_bar_;
  std::shared_ptr<slint::VectorModel<MenuEntry>> link_buttons_;
  std::vector<TabGeometry> link_geometry_;
  void compare_with_blueprint();
  std::shared_ptr<slint::VectorModel<MenuEntry>> theme_menu_;
  // UA3: the game chooser's state while the sheet is up, and its rows' / buttons' geometry.
  void bind_game_chooser();
  void push_game_chooser();
  void accept_game_chooser();
  std::optional<gs::app::GameChooser> chooser_;
  bool launch_window_ = false;
  std::vector<TabGeometry> chooser_rows_geometry_;
  std::optional<TabGeometry> chooser_open_geometry_, chooser_cancel_geometry_;
  std::unique_ptr<TreeTabController> tree_;  // S2 U3: Tab 1's spot editor (last: goes first)
  std::unique_ptr<TreeEditorController> tree_editor_;  // U9: per-document Tree Editor window
  std::unique_ptr<PreflopTreeEditorController> pf_editor_;  // MC21b: a preflop document's tree editor window
  std::unique_ptr<RunoutsController> runouts_;         // U10: per-document Runouts window, Box #2, Strip, Picker colouring
  std::unique_ptr<PreflopTabController> pf_;           // MC7: a preflop document's Tab 1 and spot selector (no tree_)
  std::unique_ptr<ThreeWayTabController> tw_;          // UA4: a 3-way postflop document's Tab 1 (no tree_)
  // ---- S2 U4a: browser navigation (history, card picker, typing, busy rule) and the solution-file panels.
  std::unique_ptr<NavController> nav_;
  std::unique_ptr<SolutionFilesController> files_;
  // ---- end U4a
  std::unique_ptr<NodeLockController> node_lock_;  // U11
  std::unique_ptr<CompareNodesController> compare_nodes_;  // U11
  std::unique_ptr<RakeEditorController> rake_;  // UA5
  std::unique_ptr<AbstractionController> abs_;  // UA7
};

}  // namespace isolver
