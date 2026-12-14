// C3' app core: Workspace, the model of one Spot window (gui.md §2.2-§2.5, §2.12, §3.5; Appendix F U1-4,
// U1-5, U1-8). Port of AppShell Workspace.swift + WindowCloseGuard.swift (b845c16).
//
// It ties the window's document (DocumentModel: the .ispot, undo, autosave), its calculation (JobModel),
// its browser (BrowserModel on the QueryWorker) and, in browse mode, the opened .isol (SolutionLoader)
// together, and answers every menu command by id: can(id) (enabled), is_on(id) (check mark) and
// perform(id). Toolkit-free; UI thread only. The shell owns the window, the dialogs and the timer.
//
// Dialogs are asynchronous in Slint, so a command that needs one does not block: perform() returns an
// Outcome that asks the shell for a confirmation (Outcome::prompt) or a file name (Outcome::save_kind).
// The shell shows it and calls answer() / save_to() / cancel_pending(); the pending action continues
// there. One action can be pending at a time.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "app/browser_model.hpp"
#include "app/exact_solves.hpp"
#include "app/job_model.hpp"
#include "app/library.hpp"
#include "app/node_lock.hpp"
#include "app/settings.hpp"
#include "app/solution_loader.hpp"
#include "app/spot_document.hpp"
#include "app/view_state.hpp"

namespace gs::app {

// A confirmation the shell shows (sheet / modal dialog). Buttons are in display order; the first is the
// default.
enum class Answer : uint8_t { kSave, kStopAndSave, kDiscard, kCancel, kOpenAnyway, kBuildAnyway };
std::string_view answer_title(Answer a);  // "Save…", "Stop and Save…", "Discard", "Cancel", "Open Anyway", "Build Anyway"

struct Prompt {
  enum class Kind : uint8_t {
    kRebuildUnsaved,    // Build / Reset over an unsaved solve: Save… / Cancel / Discard and Rebuild (U1-5)
    kCloseUnsaved,      // Close with an unsaved solve or unsaved edits: Save… / Cancel / Discard (D25)
    kCloseRunning,      // Close while solving: Stop and Save… / Cancel / Discard (U1-5)
    kOpenLarge,         // the .isol does not fit in RAM (gui.md §3.7): Open Anyway / Cancel
    kBuildLargeMemory,  // Build estimate > memory_warning (default 70%) and <= 95% of available RAM (gui.md §3.7)
  };
  Kind kind = Kind::kCloseUnsaved;
  std::string title;    // "Save the solve of “QsJh2h” before rebuilding?"
  std::string message;  // "The solution (it 412, 0.27% pot) is not saved and will be lost."
  std::vector<Answer> buttons;
  std::string discard_title;  // the destructive button's text ("Discard and Rebuild", "Discard")
};

enum class SaveKind : uint8_t { kNone, kSpot, kSolution };

struct Outcome {
  enum class Kind : uint8_t {
    kDone,          // performed (status may still carry an engine error)
    kUnhandled,     // not a window command (app-level: file.new, file.open, app.*, help.*) or unknown
    kDisabled,      // can(id) is false
    kPrompt,        // show `prompt`, then answer()
    kNeedsPath,     // ask for a file (Save dialog) proposing `proposed`, then save_to() / cancel_pending()
    kClose,         // the window may close now (after Close and its questions)
  };
  Kind kind = Kind::kDone;
  gs::api::Status status;
  Prompt prompt;
  SaveKind save_kind = SaveKind::kNone;
  std::filesystem::path proposed;
  bool ok() const { return kind == Kind::kDone && status.ok(); }
};

// Whether `id` is a catalog command a Workspace performs. The others are the app's (AppModel / shell): app.*,
// help.*, New / Open / Open Recent / templates, ranges, the clipboard (Cut / Copy / Paste / Select All, Copy /
// Paste Config), Edit Spot as New (opens spot_as_new() in a new window), Show Folded Hands (a setting), and
// the browser-local keys the shell's components own (nav.clear / Esc, Go to Node focus, Choose Card).
bool is_window_command(std::string_view id);

// What a Workspace needs from the app (AppModel fills it).
struct WorkspaceEnv {
  std::string engine_id = "hu_postflop";
  UiPoster post_to_ui;                // the QueryWorker posts answers through it (BrowserModel)
  std::filesystem::path library_root;  // Settings ▸ Files (library.hpp)
  std::filesystem::path recovery_dir;  // recovery_dir() (paths.hpp); empty: no crash-recovery copies
  // Called after a solution or spot file was written or opened (File ▸ Open Recent, favorites' file hint).
  std::function<void(const std::filesystem::path&)> on_file_used;
  // Launch overrides (the shell's --engine, --backend, --threads, --target, --max-iters, --measure): applied
  // over the document and the settings to the options of every Build and the targets of every Go. With
  // force_engine_id the job uses engine_id even when the document names another engine.
  std::function<void(gs::api::EngineOptions&)> adjust_options;
  std::function<void(gs::api::Targets&)> adjust_targets;
  bool force_engine_id = false;
  // MC7: the engine of preflop-rooted spots (spot_v2.md §2), whatever engine_id / force_engine_id say
  // (engine_id runs the HU postflop spots). Empty = default_preflop_engine(engine_id) (preflop.hpp): the
  // synthetic nlhe_mccfr_stub next to a stub HU engine, else nlhe_mccfr once the registry lists it (MC6).
  std::string preflop_engine_id;
  // Optional override for Build's memory preflight (gui.md §3.7). When empty, Build uses the cached
  // Estimate or gs::api::estimate() for real engines (skipped for synthetic stub engines).
  std::function<gs::api::Estimate(const std::string& spot_json, const gs::api::EngineOptions&)> preflight_estimate;
};

class Workspace {
 public:
  Workspace(WorkspaceEnv env, const Settings& settings, SpotDocument doc = {}, std::filesystem::path file = {});
  ~Workspace();
  Workspace(const Workspace&) = delete;
  Workspace& operator=(const Workspace&) = delete;

  // ---- Parts.
  DocumentModel& document() { return document_; }
  const DocumentModel& document() const { return document_; }
  JobModel& job() { return *job_; }
  const JobModel& job() const { return *job_; }
  BrowserModel& browser() { return *browser_; }
  const BrowserModel& browser() const { return *browser_; }
  const SolutionLoader& loader() const { return loader_; }

  // ---- Browse mode (gui.md §2.2): the window shows a saved .isol; no Build / Go until Edit Spot as New
  // or (for a Full save, U5) Continue Solving.
  // Browse `file`. `probed`: its header, already read (AppModel::open reads it before the window exists, so
  // preflop() and seat_count() are right from the first frame; MC7b).
  gs::api::Status open_solution(const std::filesystem::path& file,
                                std::optional<gs::api::SolutionProbe> probed = std::nullopt);
  bool browse_mode() const { return browse_mode_; }
  const std::filesystem::path& solution_file() const { return solution_file_; }
  std::string solution_id() const;  // of the shown solution: the opened .isol's, else the last save's
  // U5 (E7b / E7c): continue solving a Full save (from the current browse window or directly from a path).
  bool can_continue_solution() const;
  Outcome continue_solution();
  // Continue Solving runs Build's memory preflight first (gui.md §3.7): the probe's open_bytes (the training
  // arena) against available memory; > 95% is refused, > memory_warning asks (kBuildLargeMemory, Open Anyway)
  // before the browse arena is unloaded.
  Outcome continue_from_file(const std::filesystem::path& file, std::string known_spot_json = {},
                             bool confirmed_memory = false);
  // U5 (gui.md §3.7): arena accounting and parking (SolverRegistry).
  uint64_t arena_bytes() const;
  uint64_t parked_bytes() const { return parked_bytes_; }
  bool parked() const { return parked_; }
  bool parking() const { return parking_; }
  bool parked_reloaded() const { return parked_reloaded_; }
  bool has_unsaved_solve() const { return job_->has_unsaved_solve() || parked_unsaved_; }
  bool can_park() const;
  gs::api::Status park(const std::filesystem::path& cache_dir);
  gs::api::Status unpark();
  // File ▸ Edit Spot as New…: a new untitled document with this window's spot (the AppModel opens it).
  SpotDocument spot_as_new() const;

  // ---- MC7: the spot's shape. A preflop-rooted spot (the document's, or in browse mode the opened file's)
  // runs on the preflop engine (WorkspaceEnv::preflop_engine_id) and shows the preflop setup tab, the spot
  // selector and the seat list; a postflop spot keeps the HU screens.
  bool preflop() const;
  // UA4: a 3-way postflop spot (three seats, starting on the flop, turn or river; three_way.hpp). It runs on nlhe_mccfr
  // with the document's engine options and shows the 3-way setup tab; heads-up-only views say why they are off.
  bool three_way() const;
  // PL7a: an Omaha spot (game.variant plo4 / plo5 / plo6): postflop routes to hu_postflop_omaha, preflop to nlhe_mccfr.
  bool omaha() const;
  int seat_count() const;  // the spot's seats (2 for HU postflop spots)
  // The spot those answer for: the opened file's in browse mode, else the document's.
  std::string active_spot_json() const;
  // The engine a Build would run now, and its primary metric for display (status line, calculation column).
  std::string engine_id() const { return job_engine_id(); }
  // The capabilities of the shown solution (live or opened); nullopt before there is one. The UI enables and
  // hides by capability, never by engine id (gui_contracts.md §4.14).
  std::optional<gs::api::Capabilities> capabilities() const;
  // `wanted` if the live solution can save it, else Standard (autosave and Close ▸ Save with a Full default).
  gs::api::SaveMode supported_save_mode(gs::api::SaveMode wanted) const;

  // ---- Window state.
  Tab tab() const { return browser_->view().tab; }
  void set_tab(Tab t);
  // View ▸ Panels (L2: Graph, Combo Tiles, Right Column of the Browser). `log` is kept for the stored window
  // state of older builds; since L2 the log is always on the Tree tab and Solver ▸ Show Log switches to it.
  // U8 (gui.md §2.10): panel visibility and tabs persist separately per active layout (Large vs Small).
  struct Panels {
    bool node = true, combo = true, dock = true, log = true;
    bool operator==(const Panels&) const = default;
  };
  ActiveBrowserLayout active_layout() const { return active_layout_; }
  void set_active_layout(ActiveBrowserLayout layout);
  const Panels& panels() const { return panels_for(active_layout_); }
  void set_panels(const Panels& p);
  const Panels& panels_for(ActiveBrowserLayout layout) const {
    return layout == ActiveBrowserLayout::kSmall ? small_panels_ : panels_;
  }
  void set_panels_for(ActiveBrowserLayout layout, const Panels& p);
  int small_main_tab() const { return small_main_tab_; }
  void set_small_main_tab(int tab) { small_main_tab_ = (tab == 1) ? 1 : 0; }
  int dock_tab_for(ActiveBrowserLayout layout) const {
    return layout == ActiveBrowserLayout::kSmall ? small_dock_tab_ : large_dock_tab_;
  }
  void set_dock_tab_for(ActiveBrowserLayout layout, int tab) {
    const int clamped = (tab == 1) ? 1 : 0;
    if (layout == ActiveBrowserLayout::kSmall)
      small_dock_tab_ = clamped;
    else
      large_dock_tab_ = clamped;
  }
  static std::string encode_panels(const Panels& p);  // "node,combo,dock,log" (the ones shown)
  static Panels decode_panels(std::string_view s);    // "" = the defaults
  int zoom() const { return zoom_; }  // -3 .. +3 steps (gui.md §2.13 "Zoom"); 0 = 100 %
  // U1-4: while a text field has focus, bare keys (⌫, 1-9, Esc, Space) are the field's, not commands.
  void set_text_input_active(bool on) { text_input_active_ = on; }
  bool text_input_active() const { return text_input_active_; }
  std::string window_title() const;  // "QsJh2h — Edited", "QsJh2h.isol" in browse mode

  // ---- Commands (catalog ids, commands.hpp).
  // Besides the catalog: "view.data:<what>[:<seat>]", the Browser's "Select data to display" buttons
  // (views.hpp data_buttons()): mode and grid seat in one step (any seat: the preflop seat strip uses them).
  bool can(std::string_view id) const;
  bool is_on(std::string_view id) const;
  Outcome perform(std::string_view id);
  // Take action n (1..9, the nav.action key family): in the browser, the n-th action in display order.
  Outcome take_action_key(int n);

  // ---- Continuing a pending action.
  Outcome answer(Answer a);
  Outcome save_to(const std::filesystem::path& file);  // after kNeedsPath
  void cancel_pending();
  bool has_pending() const { return pending_ != Pending::kNone; }
  // U5: default save mode from settings, and mode-explicit save from the Save Solution sheet.
  gs::api::SaveMode default_save_mode() const { return settings_.files.default_save_mode; }
  Outcome perform_save_solution(gs::api::SaveMode mode);
  // A save started from a prompt (or Stop and Save) will continue the pending action in tick(): Close,
  // Rebuild or Reset. The shell keeps a Close or Quit waiting while this is true.
  bool awaiting_save() const { return after_save_ != Pending::kNone || !pending_solution_path_.empty(); }
  bool saving_solution() const { return job_->saving() || loader_.saving() || awaiting_save(); }
  // The targets of the next Go (document, settings, launch overrides) and the Build options.
  gs::api::Targets go_targets() const;
  // S2 U3: the EngineOptions Build would use now (the Tree block's estimate).
  gs::api::EngineOptions build_options() const { return engine_options(); }
  // U9 (gui_contracts.md §4.1): whether the document's active engine reports Capabilities.tree_editing.
  bool supports_tree_editing() const;
  // U10 (gui_contracts.md §4.1): whether the active solution reports Capabilities.runouts. UA1 (§4.15): in a preflop
  // document also whether the shown node's flags allow them (a blueprint's turn and river, not its preflop).
  bool supports_runouts() const;
  // PL7b: capability-based reason why runouts are unavailable at the current node ("" when supported).
  std::string runouts_disabled_reason() const;
  // UA1 ("Find abstraction file…", unified_app.md §3.4): reopens the browsed solution with `file` as its gs.abs/1
  // abstraction (gs::api::OpenOptions), back at the current node. kInvalidArgument outside browse mode, kBusy while
  // the window opens or is parked. The browser lets go of the old solution first (no double memory). The file stays
  // with the window: unpark() and Continue Solving use it too.
  gs::api::Status reopen_with_abstraction(const std::filesystem::path& file);
  const std::filesystem::path& abstraction_file() const { return abstraction_file_; }
  void set_flop_seed(uint64_t seed) { flop_seed_ = seed; }  // nav.random_flop's next draw (tests, the gate)

  // ---- UA2 (unified_app.md §3.5): an exact heads-up solve of a blueprint flop's projection. AppModel sets the link
  // when it opens the window (Solve This Flop Exactly, a cache hit, the back link); a window that opened such a
  // solve from a file reads it from the solution's provenance.derived_from (gsol_format.md §3.1).
  void set_exact_link(ExactLink link) { exact_link_ = std::move(link); }
  // The link as set, else the shown solution's derived_from (identity suit map, no blueprint window); nullopt for
  // any other window.
  std::optional<ExactLink> exact_link() const;
  ExactLink* exact_link_state() { return exact_link_ ? &*exact_link_ : nullptr; }
  bool is_exact_solve() const { return exact_link().has_value(); }
  void forget_blueprint(const Workspace* blueprint);  // AppModel: that blueprint window closed
  // A finished solve of this window is saved to the library whatever Settings ▸ Files ▸ autosave says (an exact
  // solve made by the command is saved automatically, so it can be found again by its spot key).
  void set_exact_autosave(bool on) { exact_autosave_ = on; }
  bool exact_autosave() const { return exact_autosave_; }
  // Build, then Go once the job is Ready (the exact solve starts on its own); Continue Solving a Full save, then Go.
  // The outcome is Build's (or Continue's): a memory question goes to the shell as usual.
  Outcome build_and_go();
  Outcome continue_and_go();
  bool go_when_ready() const { return go_when_ready_; }
  // Shares the Tree tab's latest estimate so Build can run its memory preflight without re-estimating.
  void note_estimate(const std::string& spot_json, const gs::api::EngineOptions& opts, const gs::api::Estimate& est);
  bool has_cached_estimate(const std::string& spot_json, const gs::api::EngineOptions& opts) const;
  // PL7a (plo_ui.md §3.3): exact-solve block reason for Omaha spots (SRP flop refusal / > 0.8x RAM).
  std::string plo_solve_block_reason() const;

  // ---- Close guard (D25, U1-5). close_prompt() is what Close would ask now (nullopt: close freely).
  std::optional<Prompt> close_prompt() const;
  Outcome request_close();  // = perform("file.close")

  // ---- Edits of the spot (the Tree tab; S2 fills its UI). One undo step each.
  bool edit_spot(const std::string& label, const std::string& new_spot_json);
  // Settings changes (U1-8): applies presentation values (palette, band order, fill) to the browser only
  // when they differ. Returns whether anything visible changed.
  bool apply_settings(const Settings& s);

  // ---- Timer (the shell calls it at job().poll_interval_s()).
  struct Tick {
    JobModel::Update job;
    bool loader_changed = false;  // loader().phase() moved (browse mode open finished / failed / asks)
    bool loader_saved = false;    // Solution::save (Save As of an opened .isol) finished
    bool loader_save_failed = false;
    bool park_changed = false;    // async live-solve parking finished or failed
    bool autosaved = false;       // a crash-recovery copy was written
    bool solution_autosaved = false;
    std::optional<Prompt> prompt;  // a question to show now (kOpenLarge; the next close question)
    bool close = false;            // a Close continued after its save: the window may close now
    std::optional<Outcome> next;   // the outcome of a pending action that continued here
    bool locks_changed = false;    // U11: locks were restored or auto-reapplied after a rebuild
    bool reapply_offer = false;    // U11: a rebuild dropped previous locks; reapply_offer() is ready
  };
  Tick tick(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

  // ---- Node locking & Compare Nodes (U11 / E10 / E10b; ui_layout_plan.md §3.6).
  const LockDoc& locks_doc() const { return locks_doc_; }
  // Bumps whenever the engine's locks change (apply / clear): the strategy moves without a new iteration, so
  // caches keyed by progress (runout reports) add it to their key (v02_e10_integration.md §6 item 12).
  uint64_t locks_generation() const { return locks_generation_; }
  std::string locks_json() const;
  // Why Node Locking opens read-only here ("" when it can lock).
  std::string lock_read_only_reason() const;
  bool can_lock_nodes() const;  // live job with Capabilities::node_locking
  // MC18 (gui_contracts.md §4.15): whether Node Locking opens on `node`, and whether it can edit there. Heads-up
  // documents: every decision, editable with the capability (as before UA1). Preflop documents follow the node's
  // flags: editable where `flags.locks` (a live nlhe_mccfr job's preflop decisions), read-only where the locks in
  // effect hold rows of the node (an opened file, a parked solve; Solution::locks_json), else closed.
  struct NodeLockAccess {
    bool enabled = false;   // the menu entry and the grid's Lock Strategy… open the window
    bool editable = false;  // the window edits and applies (else read-only, with `reason`)
    std::string reason;     // why it is read-only or closed ("" when editable)
  };
  NodeLockAccess node_lock_access(const gs::api::NodeView& node) const;
  // MC18: the exploit's value (mc18.md §5 question 2, §8.6). The per-seat values (ev_seat<s>) the job reported
  // before its first lock; the preflop tab shows the locked solve's values against them. The rule: a baseline is
  // only ever taken from a profile that has never been locked since the last build. remember_unlocked_values()
  // takes it just before an apply, and only while no lock has held since the build (`locked_since_build_`); it
  // is kept across Clear Locks and later applies (after a Clear the averages still hold what the lock taught the
  // other seats, so the job's values then are not unlocked ones), and dropped only by a rebuild. An apply that
  // locks nothing on a never-locked job, or a check that fails before the apply (forget_unapplied_unlocked_values),
  // drops it so the next apply measures again. A continued locked file has none (not persisted yet).
  struct UnlockedValues {
    std::vector<std::optional<double>> ev;  // per seat, in the ev_seat<s> metric's unit
    uint32_t iteration = 0;                 // the iteration the values were measured at (JobModel::metric_iteration)
  };
  const std::optional<UnlockedValues>& unlocked_values() const { return unlocked_values_; }
  void remember_unlocked_values();
  // After a lock check or apply that locked nothing (errors, conflicts the user cancelled, a refused apply): drop a
  // baseline taken for it unless a lock has held since the build.
  void forget_unapplied_unlocked_values();
  bool locked_since_build() const { return locked_since_build_; }
  gs::api::LockResult check_locks(const std::string& json);
  gs::api::LockResult apply_locks(const std::string& json, const gs::api::NodeView* before_snapshot = nullptr);
  // Applies the UI-thread workspace updates for a lock operation executed off-thread via JobModel::job_handle().
  void on_locks_applied(const gs::api::LockResult& r, const std::string& applied_locks_json,
                        const gs::api::NodeView* before_snapshot = nullptr, bool notify_job = true);
  gs::api::Status clear_locks();
  void on_locks_cleared(const gs::api::Status& st, bool notify_job = true);
  // Turns isomorphism off in document options, remembers `pending_locks_json`, and triggers a rebuild.
  Outcome rebuild_without_isomorphism(const std::string& pending_locks_json);

  struct ReapplyOffer {
    int total_locks = 0;
    int valid_locks = 0;
    bool use_apply_to_class = false;
    std::vector<std::string> vanished_paths;
    std::vector<std::string> conflict_paths;
    std::vector<int32_t> bad_indices;
    std::string message;
  };
  const std::optional<ReapplyOffer>& reapply_offer() const { return reapply_offer_; }
  gs::api::LockResult accept_reapply_locks();
  void discard_reapply_locks();

  bool has_compare() const { return compare_before_.has_value(); }
  const std::optional<gs::api::NodeView>& compare_before() const { return compare_before_; }
  const std::optional<gs::api::NodeView>& compare_after() const { return compare_after_; }
  void set_compare_after(const gs::api::NodeView& v) { compare_after_ = v; }
  void capture_compare_after_if_matching(const gs::api::NodeView& v);

  // ---- Status line (gui.md §2.2): errors from commands and saves; cleared by the next success.
  const std::string& status_message() const { return status_; }

  // ---- UI-state restoration (§3.8): last node and view, kept in the document (not an edit).
  void remember_ui_state();
  std::string favorite_title() const;  // "QsJh2h  X/B18"

 private:
  std::optional<ViewState> data_view(std::string_view id) const;  // "view.data:…" at the shown node
  bool data_view_on(std::string_view id) const;                   // data_button_on at the shown node
  enum class Pending : uint8_t {
    kNone, kRebuild, kReset, kClose, kSaveSpot, kSaveSolution, kOpenLarge, kBuildMemory, kContinueMemory
  };
  Outcome build(bool confirmed_unsaved, bool confirmed_memory = false);
  Outcome go();
  Outcome close(bool confirmed);
  void cleanup_parked_cache();
  void cancel_parking();
  Outcome ask_save_solution(Pending then, std::optional<gs::api::SaveMode> mode = std::nullopt);
  Outcome ask_save_spot(Pending then);
  Outcome continue_pending();
  Prompt rebuild_prompt() const;
  std::optional<gs::api::Estimate> preflight_estimate(const std::string& spot_json,
                                                      const gs::api::EngineOptions& opts) const;
  void set_status(const gs::api::Status& st, const std::string& what);
  void attach_source(const SolutionRef& s, const std::string& path);
  gs::api::EngineOptions engine_options() const;
  std::string job_engine_id() const;
  std::unique_ptr<JobModel> new_job(std::string engine_id) const;  // with the spot's primary metric (UA4)
  std::filesystem::path proposed_solution() const;
  std::filesystem::path proposed_spot() const;
  void set_backend(const std::string& backend);
  void record_saved_solution(const gs::api::SaveResult& r);

  WorkspaceEnv env_;
  Settings settings_;
  DocumentModel document_;
  std::unique_ptr<JobModel> job_;
  std::unique_ptr<BrowserModel> browser_;
  SolutionLoader loader_;
  bool browse_mode_ = false;
  std::filesystem::path solution_file_;
  Panels panels_;                                            // Large layout panels
  Panels small_panels_;                                      // U8: Small layout panels (independent)
  ActiveBrowserLayout active_layout_ = ActiveBrowserLayout::kLarge;
  int small_main_tab_ = 0;                                   // U8: 0 = Grid, 1 = Explorer
  int large_dock_tab_ = 0;                                   // U8: Large layout Range Explorer / Combos tab
  int small_dock_tab_ = 0;                                   // U8: Small layout Range Explorer / Combos tab
  int zoom_ = 0;
  bool text_input_active_ = false;
  gs::api::Performance perf_;
  uint64_t built_spot_revision_ = 0;
  uint32_t shown_iteration_ = 0;
  uint32_t shown_values_iteration_ = 0;
  void sync_value_refresh();
  void sync_prefetch();
  std::string status_;
  Pending pending_ = Pending::kNone;
  Pending after_save_ = Pending::kNone;  // what a save started from a prompt continues with
  SaveKind pending_save_ = SaveKind::kNone;
  gs::api::SaveMode pending_save_mode_ = gs::api::SaveMode::kStandard;
  std::filesystem::path pending_solution_path_;  // Stop and Save: saved once the solve has stopped
  bool finished_seen_ = false;
  std::string requested_backend_;                // backend requested by the last Build (for cpu-fallback notice)
  std::string cached_est_key_;
  std::optional<gs::api::Estimate> cached_est_;
  struct ParkTask {
    std::mutex mu;
    std::filesystem::path target;
    uint64_t prev_bytes = 0;
    bool unsaved = false;
    std::string status_line;
    gs::api::SaveResult result;
    bool abandoned = false;
    std::atomic<bool> done{false};
  };
  bool parked_ = false;
  bool parking_ = false;
  bool parked_reloaded_ = false;
  bool parked_unsaved_ = false;
  bool parked_is_cache_ = false;
  uint64_t parked_bytes_ = 0;
  std::filesystem::path parked_file_;
  // UA1: the gs.abs/1 file the user found for this window's blueprint (Find Abstraction File). Every later open of
  // the same solution passes it: the reload after parking, and Continue Solving (its engine options).
  std::filesystem::path abstraction_file_;
  uint64_t flop_seed_ = std::random_device{}();  // UA1: nav.random_flop's draws
  // UA2: the exact solve's link (set by AppModel), its forced autosave, Go after Build, and the provenance link of
  // the shown solution read once per source.
  std::optional<ExactLink> exact_link_;
  bool exact_autosave_ = false;
  bool go_when_ready_ = false;
  mutable const void* provenance_source_ = nullptr;
  mutable std::string provenance_link_;
  std::string parked_status_line_;
  std::string parked_solution_id_;
  std::shared_ptr<ParkTask> park_task_;
  std::thread park_thread_;
  std::filesystem::path continued_from_;
  bool sync_spot_from_solution_ = false;
  // U11: active locks, rebuild re-apply, and Compare Nodes snapshots.
  LockDoc locks_doc_;
  uint64_t locks_generation_ = 0;
  std::optional<UnlockedValues> unlocked_values_;  // MC18
  bool locked_since_build_ = false;                // MC18: any lock held on this build (the baseline rule)
  std::string saved_locks_json_;
  std::string pending_reapply_locks_json_;
  bool iso_edit_pending_ = false;  // Rebuild Without Isomorphism's engine edit, undone if the build never starts
  Outcome finish_iso_rebuild(Outcome o);
  void undo_iso_edit();
  std::filesystem::path pending_continue_file_;  // Continue Solving waiting for the memory prompt's answer
  std::string pending_continue_spot_;
  std::optional<ReapplyOffer> reapply_offer_;
  std::optional<gs::api::NodeView> compare_before_;
  std::optional<gs::api::NodeView> compare_after_;
  bool capture_after_next_ = false;
  void sync_locks_from_source(const gs::api::LockResult* hint = nullptr);
  void resolve_lock_entry_paths(LockDoc& doc, const gs::api::LockResult* hint = nullptr) const;
};

}  // namespace gs::app
