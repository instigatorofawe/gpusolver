// The iSolver application shell (gui.md §2.2, R3.3; port of the Swift Scenes / Documents / ISolverCommands,
// b845c16 apps/mac/Packages/SuiteKit/Sources/AppShell): one DocumentWindow per document, the app-wide
// windows (Settings, About, Keyboard Shortcuts, What the Numbers Mean), the recent-files list, the
// templates, the window-state store, the file dialogs and Quit with the close guard (D25) over every
// document. Event-loop thread only.
#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app.h"
#include "app/settings.hpp"
#include "file_dialog.hpp"
#include "shell_store.hpp"

namespace isolver {

class Document;
struct DocumentSource;

struct LaunchOptions {
  std::vector<std::filesystem::path> files;  // documents to open (.ispot / .json / .isol)
  std::string engine_id = "hu_postflop";
  std::optional<std::string> backend;  // overrides the document's engine options
  int32_t threads = 0;
  std::optional<double> target;  // % pot
  uint32_t max_iters = 0;
  bool autostart = false;         // Build, then Go when Ready (each opened spot)
  double measure_s = 0;           // > 0: frame probe while Running, report, quit
  double measure_delay_s = 1.0;
  double auto_quit_s = 0;         // > 0: quit (forced, no questions) after this long
  std::string snapshot;           // PNG of the first window after --measure
  std::string report;             // append the measurement / gate report here
  std::filesystem::path config_dir;  // settings, recents, window state (default gs::app::settings_dir())
  std::string file_dialog = "auto";
  bool restore_state = true;      // restore window geometry / tab / view / node
  // No file on the command line: open an untitled spot only if the OS does not hand over documents at
  // launch (macOS: Finder / `open -a` deliver them as an Apple Event once the event loop runs).
  bool defer_untitled = true;
};

struct ConfirmSpec {
  std::string title = "iSolver", message, detail;
  std::string accept = "Save...", destructive = "Don't Save", cancel = "Cancel";  // "" hides a button
};
enum class Answer { kAccept = 0, kCancel = 1, kDestructive = 2 };

class App {
 public:
  App(LaunchOptions o, std::filesystem::path executable);
  ~App();
  App(const App&) = delete;
  App& operator=(const App&) = delete;

  // Opens the launch files (or one untitled spot from the first template) and starts the auto-quit timer.
  void start();
  // Runs the event loop until quit; returns the exit code.
  int run();

  // ---- Documents.
  Document* open_document(DocumentSource src);  // nullptr when it failed (reported in the status / log)
  Document* open_path(const std::filesystem::path& p);  // brings an existing window for the file forward
  Document* new_spot();                                  // from the first template ("Untitled")
  Document* new_from_template(size_t index);
  void open_with_dialog(Document* parent);
  std::vector<Document*> documents() const;
  Document* frontmost() const;  // the last activated document window
  void note_activated(Document& d);
  void document_closed(Document& d);  // the window is hidden: destroy the document after this event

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
  slint::ComponentHandle<SettingsWindow>* settings_window() { return settings_win_ ? &*settings_win_ : nullptr; }
  slint::ComponentHandle<AboutWindow>* about_window() { return about_ ? &*about_ : nullptr; }
  slint::ComponentHandle<ShortcutsWindow>* shortcuts_window() { return shortcuts_ ? &*shortcuts_ : nullptr; }
  slint::ComponentHandle<NumbersWindow>* numbers_window() { return numbers_ ? &*numbers_ : nullptr; }
  void hide_app_windows();

  // A three-button question; `done` gets the answer on the event loop (closing the dialog = Cancel).
  void confirm(const ConfirmSpec& spec, std::function<void(Answer)> done);
  slint::ComponentHandle<ConfirmDialog>* confirm_dialog() { return confirm_ ? &*confirm_ : nullptr; }
  void answer_confirm(Answer a);  // as if the user clicked (the gate)

  // ---- Quit: asks every document in turn (D25); quit_now skips the questions (auto-quit, gate end).
  // While a question is open, request_quit only brings it forward (answer it first). Also reached from the
  // OS (macOS: the kAEQuitApplication Apple Event of the Dock's Quit and of logout; platform.hpp).
  void request_quit();
  void quit_now(int exit_code = 0);
  bool quitting() const { return quitting_; }

  // ---- Shared state.
  const gs::app::Settings& settings() const { return settings_; }
  void set_settings(const gs::app::Settings& s);  // saves and pushes to every window
  const LaunchOptions& options() const { return opt_; }
  FileDialogs& dialogs() { return *dialogs_; }
  void set_dialogs(std::unique_ptr<FileDialogs> d) { dialogs_ = std::move(d); }
  std::filesystem::path library_folder(int which) const;  // gs::app::LibraryFolder
  std::filesystem::path config_dir() const { return config_dir_; }
  RecentFiles& recents() { return recents_; }
  WindowStateStore& window_states() { return states_; }
  const std::vector<Template>& templates() const { return templates_; }
  void note_saved(const std::filesystem::path& p);  // recent files + window menus
  void refresh_dynamic_menus();                      // templates, recents, window list in every window
  void report(const std::string& line);              // to stdout and --report

 private:
  template <class W>
  void attach_app_menus(W& w, std::function<void()> close);
  void apply_settings_window();
  void fill_settings_window();
  void quit_next(std::vector<int> serials);

  LaunchOptions opt_;
  std::filesystem::path exe_, config_dir_;
  gs::app::Settings settings_;
  std::unique_ptr<FileDialogs> dialogs_;
  RecentFiles recents_;
  WindowStateStore states_;
  std::vector<Template> templates_;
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
  std::optional<slint::ComponentHandle<ConfirmDialog>> confirm_;
  std::function<void(Answer)> confirm_done_;
  std::vector<std::pair<ConfirmSpec, std::function<void(Answer)>>> confirm_queue_;
  int sort_column_ = -1;
  bool sort_ascending_ = true, quitting_ = false, filling_settings_ = false;
  int exit_code_ = 0;
  slint::Timer auto_quit_timer_;
};

// The PNG of a window (Window::take_snapshot).
bool snapshot_window(const slint::Window& w, const std::string& png, std::string* error = nullptr);

}  // namespace isolver
