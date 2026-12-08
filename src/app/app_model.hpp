// C3' app core: AppModel, the application-wide state behind every window (gui.md §3.5, §3.8; D25; Appendix F
// U1-5, U1-8). Port of AppShell AppState / Documents.swift / the quit review of WindowCloseGuard.swift
// (b845c16).
//
// It owns the SettingsStore, File ▸ Open Recent, the UI-state store (window frames, splits, the last node
// and view per document, the documents open at quit), the favorites, and one Workspace per Spot window.
// Settings changes reach every open Workspace (apply_settings), and on_settings_applied tells the shell
// which windows have something new to draw. UI thread only.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "app/library.hpp"
#include "app/recent_files.hpp"
#include "app/settings.hpp"
#include "app/solver_registry.hpp"
#include "app/spot_document.hpp"
#include "app/ui_state.hpp"
#include "app/workspace.hpp"

namespace gs::app {

struct AppPaths {
  std::filesystem::path settings_file;  // settings.json
  std::filesystem::path recent_file;    // recent.json
  std::filesystem::path state_file;     // state.json (UiStateStore)
  std::filesystem::path recovery_dir;   // crash-recovery copies of edited documents
  std::filesystem::path templates_dir;  // built-in templates (schemas/examples shipped with the app)
  // settings_dir() / {settings.json, recent.json, state.json, Recovery}; templates_dir stays empty.
  static AppPaths defaults();
  // Everything under `dir` (tests, portable mode).
  static AppPaths under(const std::filesystem::path& dir);
};

class AppModel {
 public:
  AppModel(AppPaths paths, UiPoster post_to_ui, std::string engine_id = "hu_postflop");
  ~AppModel();
  AppModel(const AppModel&) = delete;
  AppModel& operator=(const AppModel&) = delete;

  // Loads settings, recents, UI state and favorites; creates the library folders. Problems go to
  // load_errors() (the app still starts with defaults).
  void load();
  const std::vector<std::string>& load_errors() const { return load_errors_; }

  SettingsStore& settings() { return settings_; }
  RecentFiles& recent() { return recent_; }
  UiStateStore& ui_state() { return ui_state_; }
  Favorites& favorites() { return favorites_; }
  SolverRegistry& registry() { return registry_; }
  const SolverRegistry& registry() const { return registry_; }
  std::filesystem::path library_root() const { return settings_.current().library_root_path(); }
  const AppPaths& paths() const { return paths_; }

  // ---- Windows. The pointers stay valid until close_window().
  Workspace* new_window(SpotDocument doc = {}, std::filesystem::path file = {});
  // File ▸ New from Template: a new untitled document from a template file.
  Workspace* new_from_template(const std::filesystem::path& template_file, gs::api::Status* error = nullptr);
  // File ▸ Open / Open Recent / a dropped file: .ispot / .json -> a Spot window; .isol -> a browse window.
  // A file that is already open returns its window. nullptr with `error` when it cannot be read.
  Workspace* open(const std::filesystem::path& file, gs::api::Status* error = nullptr);
  // U5 (DeepLinkRouter / Favorites): open a .isol at a specific node path and optional ViewState.
  Workspace* open_at(const std::filesystem::path& file, const std::string& path,
                     const std::optional<ViewState>& view = std::nullopt, gs::api::Status* error = nullptr);
  // U5 (Library Continue Solving): open a new Spot window restoring regrets/state from a Full .isol file.
  // `outcome` receives a memory-preflight prompt (kBuildLargeMemory) the window must still show.
  Workspace* continue_solution_file(const std::filesystem::path& file, gs::api::Status* error = nullptr,
                                    std::string known_spot_json = {}, Outcome* outcome = nullptr);
  Workspace* find(const std::filesystem::path& file) const;  // by document or solution file
  void close_window(Workspace* w);  // after its Outcome::kClose; remembers its UI state
  std::vector<Workspace*> windows() const;

  // File ▸ Edit Spot as New… (and the "file.edit_as_new" command): a new window with `from`'s spot.
  Workspace* edit_as_new(const Workspace& from);

  // ---- Quit (U1-5): every window that would ask on Close, in window order (minimized ones included).
  // The shell walks them: shows each window and its close_prompt(); Cancel stops the quit.
  std::vector<Workspace*> quit_review() const;
  // Before exit: remembers each window's UI state and the documents open (session restore), saves the
  // stores. Returns false when a store could not be written (load_errors-style messages in last_error()).
  bool save_state();
  // Session restore (Settings ▸ Files ▸ reopen documents): the documents open at the last quit.
  std::vector<std::filesystem::path> documents_to_reopen() const;
  // Crash recovery: copies left by edited documents (list_recoveries(paths.recovery_dir)).
  std::vector<RecoveryEntry> recoveries() const;
  // A copy that is a gs.spotdoc/1 (left by an older version) fails with kLegacySpotFileMessage and is deleted.
  Workspace* restore_recovery(const RecoveryEntry& e, gs::api::Status* error = nullptr);

  // ---- Settings (U1-8): Preferences calls this; every window gets the new value and the windows whose
  // presentation changed are reported through on_settings_applied. A new library root is created
  // (ensure_library), the favorites move to it, and every window proposes save paths under it.
  void update_settings(const Settings& s);
  std::function<void(Workspace&)> on_settings_applied;

  // File ▸ Open Recent changed (a file was opened or saved): the shell rebuilds its menus.
  std::function<void()> on_recent_changed;
  // U5: Favorites list changed (added, renamed, removed, or library root switched).
  std::function<void()> on_favorites_changed;
  // U5: A .isol solution file was saved or opened (Store::add_file hook, gui.md §3.8).
  std::function<void(const std::filesystem::path&)> on_solution_file_used;
  // Lets the shell adjust what every new Workspace gets (the launch overrides of WorkspaceEnv).
  std::function<void(WorkspaceEnv&)> customize_env;

  // ---- Favorites (D36): the current node or spot of `w` (needs a saved or opened solution: its solution_id).
  bool add_favorite(const Workspace& w);
  bool add_spot_favorite(const Workspace& w);
  bool remove_favorite(size_t index);
  bool rename_favorite(size_t index, const std::string& title);
  bool is_favorite(const Workspace& w) const;

  const std::string& last_error() const { return error_; }

 private:
  WorkspaceEnv env();
  void used(const std::filesystem::path& p);
  void restore_ui_state(Workspace& w, const std::filesystem::path& key);
  void switch_library(const std::filesystem::path& root);  // Settings ▸ Files ▸ library root changed

  AppPaths paths_;
  UiPoster post_;
  std::string engine_id_;
  SettingsStore settings_;
  RecentFiles recent_;
  UiStateStore ui_state_;
  Favorites favorites_;
  SolverRegistry registry_;
  std::vector<std::unique_ptr<Workspace>> windows_;
  std::vector<std::string> load_errors_;
  std::string error_;
  int settings_token_ = 0;
  bool favorites_loaded_ = false;
};

}  // namespace gs::app
