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

#include "app/exact_solves.hpp"
#include "app/library.hpp"
#include "app/library_model.hpp"  // StoreRef
#include "app/plo_compare.hpp"    // PL7e-3
#include "app/query_worker.hpp"
#include "app/abstraction_builds.hpp"   // UA7
#include "app/abstraction_library.hpp"  // UA7
#include "app/rake_library.hpp"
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
  std::filesystem::path rake_file;      // UA5: the user's rake structures (rake_structures.json)
  std::filesystem::path abstraction_file;  // UA7: names of card abstractions (abstractions.json)
  // settings_dir() / {settings.json, recent.json, state.json, Recovery, rake_structures.json}; templates_dir stays
  // empty.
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
  RakeLibrary& rake_library() { return rake_library_; }  // UA5: built-in and user rake structures
  // UA7 (ua7.md §2.4): the card-abstraction library and the app's background builds, shared by every window.
  AbstractionLibrary& abstraction_library() { return abstraction_library_; }
  AbstractionBuilds& abstraction_builds() { return abstraction_builds_; }
  // Records the tasks that ended since the last call in the library (names, settings) and returns them; every
  // window's poll calls it, so a build that ends is recorded by whichever window polls first.
  std::vector<AbstractionTaskSnapshot> poll_abstractions();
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

  // ---- UA2: Solve This Flop Exactly (unified_app.md §3.5, docs/design/ua2.md). A blueprint window at a heads-up
  // flop node projects it (Solution::project, gui_contracts.md §4.16) and opens the exact solve of the projection in
  // a heads-up window linked both ways: an open window or a saved solve of the same spot key (this session's table,
  // then the library by spot_key, a suit-isomorphic flop with its suit map), else a new window that builds and
  // solves the projection to the default target and saves itself to the library when it finishes. The blocking
  // parts (the projection, the blueprint's root values, the library query) run on a helper thread; `done` runs on
  // the UI thread through the poster, after a check that the windows involved are still open.
  struct ExactResult {
    gs::api::Status status;
    Workspace* window = nullptr;  // the window to show: the exact solve's (or, for the back link, the blueprint's)
    bool created = false;         // a new window: the shell adds its document
    bool solving = false;         // a new exact solve was started (Build, then Go once Ready)
    Outcome outcome;              // that Build's outcome (a memory question for the shell to show)
    std::string path;             // the node the window shows, translated
    std::string message;          // for the status line of the window the command came from
  };
  using ExactDone = std::function<void(const ExactResult&)>;
  void solve_flop_exactly(Workspace& blueprint, ExactDone done);
  // From Blueprint: the blueprint at the exact window's node (path translation): its window when open (the one it
  // was opened from, else one showing the blueprint's solution id), else its file found by solution id.
  void open_blueprint_of(Workspace& exact, ExactDone done);
  // Solve Further: a saved exact solve less accurate than the target continues (a Full save, in its window) or is
  // solved again in a new linked window (a Standard save cannot continue).
  void solve_further(Workspace& exact, ExactDone done);

  // What the blueprint window's link bar says at its flop: the projection's key and the solve found for it.
  struct ExactAvailability {
    gs::api::Status status;  // the projection's (kUnsupported: no postflop tree here, ...)
    std::string root_path;   // the flop decision it is for
    std::string spot_key;
    std::optional<ExactSolveRecord> hit;  // the best open or saved solve
    bool solving = false;                 // `hit` is a window still building or solving
  };
  // Looks up the blueprint window's current flop once per flop: `done` when a new lookup is answered (nothing when
  // the flop is known or being looked up; availability() reads it).
  void exact_availability(Workspace& blueprint, std::function<void(const ExactAvailability&)> done = {});
  // The last known availability at the window's current flop (the session's windows re-checked), nullopt when not
  // looked up yet.
  std::optional<ExactAvailability> availability(const Workspace& blueprint) const;
  // The link bar of `w` (blueprint at a heads-up flop node, or an exact solve's window); `visible` false otherwise.
  LinkBar link_bar(const Workspace& w) const;

  // Root values side by side: the exact solve's root (and the blueprint's flop decision when the blueprint is open
  // and the link has none yet), into the window's link. exact_root_due: the link's exact values are older than the
  // window's solve and no query is out.
  bool exact_root_due(const Workspace& exact) const;
  void refresh_exact_root(Workspace& exact, std::function<void()> done = {});

  // Compare Nodes across the two solutions: the blueprint node at the translated path (2-seat [OOP, IP] or 3-seat
  // [OOP, MID, IP] form) as Before, the exact node as After, its combos carried to the blueprint's suits. Needs the
  // blueprint open.
  struct CrossCompare {
    gs::api::Status status;
    gs::api::NodeView before, after;
    std::string before_label, after_label;
    // PL7e-3 (pl7e.md §4): a K-card hand space (PLO). Per-combo grids do not exist there: both sides answered
    // query_hands with `plo_query` (the top level of the hand view's chain), at before_path / after_path for the
    // actor. The sources, paths and suit map let the Compare window query again for another seat.
    bool plo = false;
    PloCompareQuery plo_query;
    PloComparePages plo_pages;
    SolutionRef before_source, after_source;
    std::string before_path, after_path;
    SuitPerm suit_map{0, 1, 2, 3};  // blueprint suit -> the exact solve's suit
    // The solution seat of each row [OOP, IP] on each side (the blueprint's through the link's seat ids).
    std::vector<int> before_seats, after_seats;
  };
  void compare_with_blueprint(Workspace& exact, std::function<void(const CrossCompare&)> done);
  // PL7e-3: the same for a PLO exact solve with the hand view's chain, scope and filter (the one-argument form uses
  // the node's default chain). For a hold'em window it is compare_with_blueprint(exact, done).
  void compare_with_blueprint(Workspace& exact, const PloCompareQuery& query,
                              std::function<void(const CrossCompare&)> done);

  // The session's exact solves (open windows and the ones saved and closed), refreshed from their windows.
  std::vector<ExactSolveRecord> exact_session() const;
  // The library the lookups query: the shell's Library window store when it has one (null: AppModel opens its own
  // under library_root() on the helper thread and scans it once).
  std::function<StoreRef()> library_store;
  // The exploitability target an exact solve runs to (Settings ▸ Solver accuracy, launch overrides), % pot.
  double exact_target_pct() const;
  bool exact_idle() const { return exact_worker_.idle(); }

 private:
  WorkspaceEnv env();
  void compare_impl(Workspace& exact, const PloCompareQuery* plo, std::function<void(const CrossCompare&)> done);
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
  RakeLibrary rake_library_;  // UA5
  AbstractionLibrary abstraction_library_;  // UA7
  uint64_t abstraction_seen_ = 0;           // UA7: the last ended task recorded
  SolverRegistry registry_;
  std::vector<std::unique_ptr<Workspace>> windows_;
  std::vector<std::string> load_errors_;
  std::string error_;
  int settings_token_ = 0;
  bool favorites_loaded_ = false;

  // UA2.
  struct ExactLookup;
  void exact_lookup(Workspace& blueprint, const std::string& path, std::function<void(ExactLookup&)> then);
  bool alive(const Workspace* w) const;
  Workspace* window_with_solution(const std::string& solution_id) const;
  ExactSolveRecord synced(const ExactSolveRecord& e) const;
  std::optional<ExactSolveRecord> session_hit(const std::string& spot_key) const;
  void note_exact(ExactSolveRecord r);
  Workspace* start_exact_solve(const std::string& spot_json, const std::string& name, const std::string& path,
                               ExactLink link, Outcome* outcome, bool prefer_c16 = false);
  ExactLink link_for(const ExactLookup& l, const ExactSolveRecord* hit, Workspace& blueprint) const;
  std::vector<ExactSolveRecord> exact_session_;
  // The files of solutions closed this session by solution id (the back link reopens a closed blueprint without
  // the library's index).
  std::vector<std::pair<std::string, std::filesystem::path>> closed_files_;
  struct Availability {
    ExactAvailability a;  // hit / solving re-checked against the session on read
    std::vector<ExactSolveRecord> library;
  };
  std::vector<std::pair<const Workspace*, Availability>> availability_;
  std::vector<const Workspace*> root_queries_;  // refresh_exact_root in flight
  struct OwnStore;
  std::shared_ptr<OwnStore> own_store_;
  std::shared_ptr<bool> exact_alive_ = std::make_shared<bool>(true);
  AbstractionBuilds abstraction_builds_;  // UA7: its worker uses nothing else here (cancelled and joined at the end)
  QueryWorker exact_worker_;  // last: joined first, while the rest is still alive
};

}  // namespace gs::app
