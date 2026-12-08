// C3' app core: the .ispot spot document (gs.spotdoc/2, contract C2: docs/design/spot_v2.md §9; gui.md §3.8) and its per-window model
// with undo, the "Edited" marker, Save / Save As and crash-recovery autosave.
//
// Port of the SwiftUI app's SpotDocument (SuiteCore/SpotSpec.swift) and SpotFile (AppShell/Documents.swift,
// b845c16). The spot itself stays JSON text: the engine (gs::api::check_spot, Job::build) is its parser, and
// keeping the text lets a document round-trip losslessly. The typed blocks (engine options, targets, saved
// solutions, UI state) are what the app reads and writes.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "app/undo.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// The open error of a gs.spot/1 or gs.spotdoc/1 file (made before gs.spot/2; preflop_scope.md §9.1 #8).
inline constexpr std::string_view kLegacySpotFileMessage =
    "This spot file was made by an older version of iSolver (gs.spot/1) and can no longer be opened. Create the "
    "spot again.";

std::string_view save_mode_name(gs::api::SaveMode m);  // "full", "standard", "no_rivers", "no_turns"
std::optional<gs::api::SaveMode> save_mode_from_name(std::string_view s);
std::string_view perf_name(gs::api::Performance p);  // "background", "balanced", "max"
std::optional<gs::api::Performance> perf_from_name(std::string_view s);

struct SavedSolution {
  std::string file;  // relative to the .ispot's folder when inside it (schema), else absolute
  std::string solution_id;
  gs::api::SaveMode mode = gs::api::SaveMode::kStandard;
  std::optional<double> metric;  // primary metric at save time
  bool operator==(const SavedSolution&) const = default;
};

struct SpotDocument {
  std::string name;       // display name; may be empty
  std::string spot_json;  // gs.spot/2 (compact JSON text)
  struct Engine {
    std::string engine_id = "hu_postflop";
    int32_t threads = 0;
    gs::api::Performance perf = gs::api::Performance::kBalanced;
    std::string options_json = "{}";  // engine_json (D37), e.g. {"backend":"hybrid","isomorphism":true}
    bool operator==(const Engine&) const = default;
  };
  std::optional<Engine> engine;
  std::optional<gs::api::Targets> targets;
  std::vector<SavedSolution> solutions;  // newest last
  std::string last_path;                 // ui.last_path ("" = absent)
  std::string view;                      // ui.view, a ViewState query string ("" = absent)
  bool operator==(const SpotDocument& o) const;

  // Parses a gs.spotdoc/2 document, or wraps a bare gs.spot/2 spot. nullopt with `error` on bad input; a
  // gs.spotdoc/1 or gs.spot/1 file is kFormat with kLegacySpotFileMessage (no converter, no back-compat).
  static std::optional<SpotDocument> parse(const std::string& text, gs::api::Status* error = nullptr);
  // Pretty JSON (2 spaces, keys sorted, trailing newline): stable diffs, as the SwiftUI app wrote.
  std::string to_json() const;

  // The document's engine block over `fallback` (Settings ▸ Solver), and its targets over `fallback`.
  gs::api::EngineOptions engine_options(const gs::api::EngineOptions& fallback) const;
  gs::api::Targets effective_targets(const gs::api::Targets& fallback) const;
  std::string board() const;  // start.board ("QsJh2h"), "" if absent
  std::string title() const;  // name, else the board, else "Untitled"
};

std::optional<SpotDocument> load_spot_document(const std::filesystem::path& file, gs::api::Status* error = nullptr);
gs::api::Status save_spot_document(const SpotDocument& doc, const std::filesystem::path& file);
// The `solutions[].file` form of `solution` for a document at `document`: relative when inside the
// document's folder, else absolute. And back: absolute for a stored entry.
std::string solution_file_ref(const std::filesystem::path& document, const std::filesystem::path& solution);
std::filesystem::path resolve_solution_file(const std::filesystem::path& document, const std::string& ref);

// The default new spot: the S3 QsJh2h template when `templates_dir` has it, else a minimal S3 spot.
SpotDocument default_spot_document(const std::filesystem::path& templates_dir = {});

// One crash-recovery copy (autosave) of an edited document.
struct RecoveryEntry {
  std::string id;              // file stem in the recovery folder
  std::filesystem::path copy;  // <dir>/<id>.ispot
  std::string original;        // the document's file ("" = untitled)
  int64_t saved_at = 0;        // seconds since the epoch
};
std::vector<RecoveryEntry> list_recoveries(const std::filesystem::path& dir);
void discard_recovery(const RecoveryEntry& e);

// The document of one Spot window: edits with undo (gui.md §2.12 "Undo covers setup, range painting and
// tree edits"), the Edited marker, Save / Save As (milliseconds: run on the UI thread) and autosave of a
// recovery copy. UI thread only.
class DocumentModel {
 public:
  explicit DocumentModel(SpotDocument doc = {}, std::filesystem::path file = {});
  ~DocumentModel();  // keeps a recovery copy only while edits are unsaved (discard_recovery() on close)

  const SpotDocument& doc() const { return doc_; }
  const std::filesystem::path& file() const { return file_; }
  bool untitled() const { return file_.empty(); }
  std::string display_name() const;  // file stem, else the document title
  std::string window_title() const;  // "S3 QsJh2h - Edited" while edits are unsaved

  // Applies `change`; when the document differs afterwards, records one undo step under `label` ("Edit
  // Range", shown as "Undo Edit Range") and notifies. Returns whether anything changed.
  bool update(const std::string& label, const std::function<void(SpotDocument&)>& change);
  // UI state (last node, view): saved with the document but neither undoable nor an edit.
  void set_ui_state(const std::string& last_path, const std::string& view);
  // Records a saved solution (D36: the document lists its solves). Not an edit and not undoable; a titled
  // document without other unsaved edits is saved right away so the list survives.
  void add_solution(const SavedSolution& s);
  // Replaces the whole document (browse mode: the spot of an opened .isol); clears undo, clean state.
  void reset(SpotDocument doc, std::filesystem::path file = {});
  UndoStack& undo_stack() { return undo_; }
  const UndoStack& undo_stack() const { return undo_; }
  bool undo();
  bool redo();

  bool edited() const;                             // unsaved edits (undo revision moved since the last save)
  uint64_t spot_revision() const { return spot_rev_; }  // bumps whenever spot_json changes (stale tree)

  gs::api::Status save();  // to file(); kInvalidArgument when untitled
  gs::api::Status save_as(const std::filesystem::path& file);

  // Autosave (crash recovery): after `interval` with unsaved edits, writes the document to
  // `recovery_dir/<id>.ispot` (+ a .json note with the original file). Saving or closing removes it.
  bool autosave_due(std::chrono::steady_clock::time_point now, std::chrono::seconds interval) const;
  gs::api::Status autosave(const std::filesystem::path& recovery_dir,
                           std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
  void discard_recovery();
  const std::string& recovery_id() const { return recovery_id_; }

  // Called after every change of doc() (edit, undo, redo, UI state, save bookkeeping); `spot_changed`
  // says whether spot_json changed (Go becomes stale, gui.md §2.2).
  std::function<void(bool spot_changed)> on_changed;

 private:
  void replace(const SpotDocument& d);
  SpotDocument doc_;
  std::filesystem::path file_;
  UndoStack undo_;
  uint64_t spot_rev_ = 0;
  std::string recovery_id_;
  std::filesystem::path recovery_dir_;
  size_t autosaved_revision_ = 0;
  std::chrono::steady_clock::time_point dirty_since_{};
};

}  // namespace gs::app
