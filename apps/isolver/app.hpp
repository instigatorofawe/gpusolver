// The iSolver application shell (gui.md §2.2, R3.3; port of the Swift Scenes / Documents / ISolverCommands,
// b845c16 apps/mac/Packages/SuiteKit/Sources/AppShell): one DocumentWindow per gs::app::Workspace of the
// app core's AppModel (which owns the settings, Open Recent, the UI-state store, the windows' models and
// the quit review), the app-wide windows (Settings, About, Keyboard Shortcuts, What the Numbers Mean), the
// file dialogs, the confirmation dialog and Quit with the close guard (D25) over every document.
// Event-loop thread only.
#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app.h"
#include "app/app_model.hpp"
#include "app/deep_link.hpp"
#include "app/game_chooser.hpp"
#include "app/library.hpp"
#include "app/paths.hpp"
#include "app/settings.hpp"
#include "file_dialog.hpp"

namespace isolver {

class Document;
class LibraryController;
class TrainerController;

struct LaunchOptions {
  std::vector<std::filesystem::path> files;  // documents to open (.ispot / .json / .isol)
  std::vector<std::string> urls;             // U5: isolver:// deep links on the command line
  std::string engine_id = "hu_postflop";
  std::string preflop_engine_id;  // MC7 --preflop-engine: preflop documents' engine ("" = by --engine)
  std::optional<std::string> backend;  // overrides the document's engine options
  int32_t threads = 0;
  std::optional<gs::api::Performance> perf;  // --profile: overrides the document's performance profile
  std::optional<double> target;  // % pot
  uint32_t max_iters = 0;
  bool autostart = false;         // Build, then Go when Ready (each opened spot)
  double measure_s = 0;           // > 0: frame probe while Running, report, quit
  double measure_delay_s = 1.0;
  double auto_quit_s = 0;         // > 0: quit (forced, no questions) after this long
  std::string snapshot;           // PNG of the first window after --measure
  std::string report;             // append the measurement / gate report here
  std::filesystem::path
      config_dir;  // settings, recents, UI state, recovery (default gs::app::settings_dir())
  std::string file_dialog = "auto";
  // A library root for a fresh config dir (the gate and the smoke run): set before the AppModel loads, so
  // they never create the default library in the user's folders.
  std::filesystem::path library_root;
  bool restore_state = true;  // restore window geometry and the last session's documents
  // No file on the command line: open an untitled spot only if the OS does not hand over documents at
  // launch (macOS: Finder / `open -a` deliver them as an Apple Event once the event loop runs).
  bool defer_untitled = true;
  // UA3 --new-game KIND: the untitled launch window is of this game, without the chooser.
  std::optional<gs::app::GameKind> new_game;
};

// UA3 (unified_app.md §3.6): what a launch opens. Its files and links; else the session to restore; then, when
// those opened nothing, the untitled window gs::app::plan_launch() asks for (the game chooser over it).
struct LaunchRequest {
  std::vector<std::filesystem::path> files;
  std::vector<std::string> urls;
  std::vector<std::filesystem::path> restore;  // the documents open at the last quit (empty: none, or --no-restore)
  bool restore_state = true;                   // false: --no-restore
  std::optional<gs::app::GameKind> game;       // --new-game
  bool defer_untitled = false;  // macOS: the untitled window waits for documents the OS hands over at launch
  // start(): the crash-recovery offer, after the files and the session. Its question is answered later; the untitled
  // window waits for the answer, and documents it restores count as restored (no untitled window, no chooser).
  bool offer_recovery = false;
};

// The shell's three-button question (ui/confirm_dialog.slint). The app core's prompts (gs::app::Prompt) map
// onto it in Document::show_prompt; DialogChoice is the button clicked (not gs::app::Answer).
struct ConfirmSpec {
  std::string title = "iSolver", message, detail;
  std::string accept = "Save…", destructive = "Don't Save", cancel = "Cancel";  // "" hides a button
};
enum class DialogChoice { kAccept = 0, kCancel = 1, kDestructive = 2 };

class App {
 public:
  App(LaunchOptions o, std::filesystem::path executable);
  ~App();
  App(const App&) = delete;
  App& operator=(const App&) = delete;

  // Opens the launch files (or the session to restore, else the untitled window on the game chooser; UA3) and starts
  // the auto-quit timer.
  void start();
  // UA3: one launch's documents (start() runs it once; the gate runs it again to check each case). Returns the plan it
  // carried out: `untitled` false when files, links or the restored session opened something.
  gs::app::LaunchPlan launch(const LaunchRequest& r);
  const gs::app::LaunchPlan& last_launch() const { return last_launch_; }
  // Runs the event loop until quit; returns the exit code.
  int run();

  // ---- Documents (each wraps one gs::app::Workspace of the AppModel).
  Document* open_path(const std::filesystem::path& p);  // brings an existing window for the file forward
  Document* new_spot();                                 // the default document (first template, untitled)
  Document* new_from_template(size_t index);
  Document* new_preflop(const std::string& preset_key);  // MC7: gs::app::preflop_presets()
  // UA3: File ▸ New by game. new_game opens an untitled window of the game (gs::app::new_game_document); with
  // `remember` it becomes the kind used last. choose_new_game shows the game chooser over `from` (else the frontmost
  // window; with no window, over a new launch-style window), preselecting the kind used last. game_chosen is the
  // chooser's answer: a new window of that game, or, in a launch window still pristine, that window itself (the same
  // game) or its replacement (another game, at the same place).
  Document* new_game(gs::app::GameKind kind, bool remember = true);
  void choose_new_game(Document* from);
  void game_chosen(Document& from, gs::app::GameKind kind, bool launch_window);
  std::optional<gs::app::GameKind> last_game() { return gs::app::last_game(model_.ui_state()); }
  Document* edit_as_new(Document& from);  // File ▸ Edit Spot as New…
  Document* open_url(std::string_view url);           // U5: isolver://open or isolver://solve
  Document* open_favorite(size_t index);              // U5: Favorites ▸ <item>
  Document* continue_solution_path(const std::filesystem::path& file,
                                   std::string known_spot_json = {});   // U5: Library Continue…
  Document* open_spot_document(gs::app::SpotDocument doc);              // U5: Library Re-solve…
  void add_node_favorite(Document& from);             // U5: ⌘D
  void add_spot_favorite(Document& from);             // U5: Favorites ▸ Add Current Spot
  void enforce_registry_budget(Document* active);     // U5: SolverRegistry parking
  // UA2 (unified_app.md §3.5): Solve This Flop Exactly, From Blueprint and Solve Further from `from`; the
  // window they open or show comes forward (answered later: the lookups run off the UI thread).
  void exact_command(std::string_view id, Document& from);
  void open_with_dialog(Document* parent);
  std::vector<Document*> documents() const;
  Document* frontmost() const;  // the last activated document window
  void note_activated(Document& d);
  // The window closed (after its Outcome::kClose or a forced close): the AppModel drops `ws` now and the
  // Document is destroyed after this event (we may be inside one of its callbacks).
  void document_closed(Document& d, gs::app::Workspace* ws);
  bool any_document_saving() const;  // a Save Solution still writing (Quit waits for it)

  // ---- Commands that are not per document (app.*, file.new / open / recent, help.*, window.doc:N).
  static bool is_app_command(std::string_view id);
  void app_command(std::string_view id, Document* from);
  // The gate's native-menu audit runs the menus in "dry run": commands are reported, not performed.
  bool dry_run = false;
  std::function<void(const std::string&)> on_event;  // every command (document and app)
  void event(const std::string& e) {
    if (on_event) on_event(e);
  }

  // ---- App windows.
  // A command from the menu bar of an app window (Settings, About, ...; macOS, ui/platform/macos): "file.close"
  // runs `close`, "window.minimize" minimizes `w`, everything else goes to app_command.
  void app_window_command(std::string_view id, slint::Window& w, const std::function<void()>& close);
  void show_settings(int tab = -1);
  void show_about();
  void show_shortcuts();
  void show_numbers();
  void show_favorites();
  void show_library();
  LibraryController* library() { return library_.get(); }
  TrainerController* open_trainer();
  TrainerController* trainer() const { return trainer_.get(); }
  slint::ComponentHandle<SettingsWindow>* settings_window() { return settings_win_ ? &*settings_win_ : nullptr; }
  slint::ComponentHandle<AboutWindow>* about_window() { return about_ ? &*about_ : nullptr; }
  slint::ComponentHandle<ShortcutsWindow>* shortcuts_window() { return shortcuts_ ? &*shortcuts_ : nullptr; }
  slint::ComponentHandle<NumbersWindow>* numbers_window() { return numbers_ ? &*numbers_ : nullptr; }
  slint::ComponentHandle<FavoritesWindow>* favorites_window() { return favorites_win_ ? &*favorites_win_ : nullptr; }
  slint::ComponentHandle<LibraryWindow>* library_window();
  void attach_library_menus(LibraryWindow& w, std::function<void()> close);
  void push_theme_to_window(LibraryWindow& w, const gs::app::Settings& s);
  void attach_tree_editor_menus(TreeEditorWindow& w, std::function<void()> close);
  void push_theme_to_window(TreeEditorWindow& w, const gs::app::Settings& s);
  void attach_preflop_tree_editor_menus(PreflopTreeEditorWindow& w, std::function<void()> close);  // MC21b
  void push_theme_to_window(PreflopTreeEditorWindow& w, const gs::app::Settings& s);
  void attach_runouts_menus(RunoutsWindow& w, std::function<void()> close);
  void push_theme_to_window(RunoutsWindow& w, const gs::app::Settings& s);
  void attach_trainer_menus(TrainerWindow& w, std::function<void()> close);
  void push_theme_to_window(TrainerWindow& w, const gs::app::Settings& s);
  void hide_app_windows();

  // A three-button question; `done` gets the answer on the event loop (closing the dialog = Cancel).
  void confirm(const ConfirmSpec& spec, std::function<void(DialogChoice)> done);
  slint::ComponentHandle<ConfirmDialog>* confirm_dialog() { return confirm_ ? &*confirm_ : nullptr; }
  void answer_confirm(DialogChoice a);  // as if the user clicked (the gate)
  bool confirm_open() const { return bool(confirm_done_); }

  // ---- Quit: asks every document in turn (D25); quit_now skips the questions (auto-quit, gate end).
  // While a question is open, request_quit only brings it forward (answer it first). Also reached from the
  // OS (macOS: the kAEQuitApplication Apple Event of the Dock's Quit and of logout; platform.hpp).
  void request_quit();
  void quit_now(int exit_code = 0);
  bool quitting() const { return quitting_; }
  // UA7: the app quits with its last document window, and quitting cancels a running card abstraction build. A
  // close of `d` that would do both goes through request_quit instead (its question; Keep Building keeps the
  // window). True when it did (the caller does not close the window).
  bool close_asks_quit(const Document& d);
  // Whether `d` is the last open document of `docs` (the others closing or none).
  static bool last_open(const Document& d, const std::vector<Document*>& docs);

  // ---- Shared state (the app core's AppModel).
  gs::app::AppModel& model() { return model_; }
  const gs::app::Settings& settings() { return model_.settings().current(); }
  void set_settings(const gs::app::Settings& s);  // AppModel::update_settings: saved, pushed to every window
  void save_ui_state();                           // U8: flush UI state (splitters, frames, tabs) to state.json
  const LaunchOptions& options() const { return opt_; }
  // --preflop-engine for the windows opened from now on (MC18's gate opens a live nlhe_mccfr window under the
  // stub engines, then restores ""). Existing windows keep the engine they were made with.
  void set_preflop_engine(std::string id) { opt_.preflop_engine_id = std::move(id); }
  FileDialogs& dialogs() { return *dialogs_; }
  // Returns the dialogs it replaces (a gate step restores them).
  std::unique_ptr<FileDialogs> set_dialogs(std::unique_ptr<FileDialogs> d) {
    std::swap(d, dialogs_);
    return d;
  }
  std::filesystem::path library_folder(gs::app::LibraryFolder which) const;
  std::filesystem::path config_dir() const { return config_dir_; }
  const std::vector<gs::app::SpotTemplate>& templates() const { return templates_; }
  // File ▸ Load Range: the range files of the library, flattened ("Folder / Name").
  struct RangeItem {
    std::string title;
    std::filesystem::path file;
  };
  const std::vector<RangeItem>& ranges() const { return ranges_; }
  void refresh_dynamic_menus();          // templates, recents, ranges, window list in every window
  void reload_library();  // re-reads the templates and ranges, then refreshes the menus (after a Save Range)
  void report(const std::string& line);  // to stdout and --report

 private:
  template <class W>
  void attach_app_menus(W& w, std::function<void()> close);
  void apply_theme_to_windows();
  void apply_settings_window();
  void fill_settings_window();
  void fill_favorites_window();
  Document* apply_route_result(const std::string& label, gs::app::Workspace* ws, bool created,
                               const gs::api::Status& st);
  Document* route_link_nonblocking(const std::string& label, const gs::app::DeepLink& link);
  void quit_next(std::vector<int> serials);
  // `at`: the window's frame (a launch window's replacement takes its place); else the last Spot window's, cascaded.
  Document* add_document(gs::app::Workspace* ws, std::optional<gs::app::WindowFrame> at = std::nullopt);
  void remember_game(gs::app::GameKind kind);  // UA3: the kind used last (state.json; not with --no-restore)
  Document* find_document(const gs::app::Workspace* ws) const;
  void reload_templates_and_ranges();
  // Asks whether to restore the crash-recovery copies (false: there are none, `then` is not called). `then(restored)`
  // runs once the question is answered: restored = at least one document was brought back.
  bool offer_recovery(std::function<void(bool restored)> then = {});
  void open_failed(const std::filesystem::path& p, const gs::api::Status& st);
  void exact_result(const gs::app::Workspace* from, const std::string& label, const gs::app::AppModel::ExactResult& r);

  LaunchOptions opt_;
  std::filesystem::path exe_, config_dir_;
  gs::app::AppModel model_;
  std::unique_ptr<FileDialogs> dialogs_;
  std::vector<gs::app::SpotTemplate> templates_;
  std::vector<RangeItem> ranges_;
  std::vector<std::unique_ptr<Document>> docs_;
  std::vector<std::unique_ptr<Document>> closing_;  // hidden, destroyed on the next event-loop turn
  int next_serial_ = 1, front_serial_ = 0;
  // The app windows' menu bar (macOS; shared by every app window): File, Open Recent, Window, the document
  // list, Help.
  using EntryModel = std::shared_ptr<slint::VectorModel<MenuEntry>>;
  EntryModel am_file_, am_recent_, am_window_, am_docs_, am_help_;
  std::optional<slint::ComponentHandle<SettingsWindow>> settings_win_;
  std::optional<slint::ComponentHandle<AboutWindow>> about_;
  std::optional<slint::ComponentHandle<ShortcutsWindow>> shortcuts_;
  std::optional<slint::ComponentHandle<NumbersWindow>> numbers_;
  std::optional<slint::ComponentHandle<FavoritesWindow>> favorites_win_;
  std::unique_ptr<LibraryController> library_;
  std::unique_ptr<TrainerController> trainer_;
  std::optional<slint::ComponentHandle<ConfirmDialog>> confirm_;
  bool quit_cancels_build_ = false;  // UA7: the user said Quit while an abstraction build ran
  bool quit_from_close_ = false;     // UA7: the next request_quit comes from closing the last window
  std::function<void(DialogChoice)> confirm_done_;
  std::vector<std::pair<ConfirmSpec, std::function<void(DialogChoice)>>> confirm_queue_;
  int sort_column_ = -1;
  bool sort_ascending_ = true, quitting_ = false, filling_settings_ = false, applying_settings_win_ = false;
  int exit_code_ = 0;
  slint::Timer auto_quit_timer_;
  std::string pending_open_error_;
  bool restoring_ = false;              // UA3: session restore opens files without making them the kind used last
  gs::app::LaunchPlan last_launch_;     // UA3: what the last launch() did
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

// The PNG of a window (Window::take_snapshot).
bool snapshot_window(const slint::Window& w, const std::string& png, std::string* error = nullptr);

}  // namespace isolver
