// C3' app core, UA7 (docs/design/ua7.md §4.1): the state of a window's "Card abstractions" sheet, over the app's
// library and background builds (both shared by every window). Two pages: Library (the entries, the selection's
// details, rename, delete, reveal, import, build, use) and New abstraction (start from a preset, buckets per street,
// Lloyd updates, seed, threads, the estimates, build). The build strip (the running or last task) is on both.
// Toolkit-free; the controller (apps/isolver/abstraction_controller.cpp) pushes it into Slint. UI thread only.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "app/abstraction_builds.hpp"
#include "app/abstraction_library.hpp"
#include "gpusolver/api/engine.hpp"

namespace gs::app {

// The blueprint store with given bucket counts, for the document the sheet was opened from (gs::api::estimate on
// its spot): nullopt when there is none (a heads-up window, a spot without postflop).
struct StoreEstimate {
  uint64_t store_bytes = 0;  // the postflop (node x bucket) store
  uint64_t job_bytes = 0;    // the whole job
};
using StoreEstimator = std::function<std::optional<StoreEstimate>(const std::array<uint32_t, 3>& buckets)>;
// gs::api::estimate of `spot_json` with the engine options naming an abstraction of these bucket counts: the postflop
// store (details_json postflop.store_bytes) and the job; nullopt when the spot has no postflop or does not estimate.
std::optional<StoreEstimate> blueprint_store_estimate(const std::string& spot_json, gs::api::EngineOptions options,
                                                      const std::array<uint32_t, 3>& buckets);

class AbstractionSheetModel {
 public:
  enum class Page : uint8_t { kLibrary = 0, kNew = 1 };
  AbstractionSheetModel(AbstractionLibrary& library, AbstractionBuilds& builds);

  // Opens on `page`; `offer_use`: a preflop document (Use, and "when built" choices); `focus`: the entry to select
  // (Library) or start from (New), "" for none.
  void open(Page page, bool offer_use, const std::string& focus = {});
  void close() { open_ = false; }
  bool is_open() const { return open_; }
  Page page() const { return page_; }
  void set_page(Page p);
  bool offer_use() const { return offer_use_; }
  void set_store_estimator(StoreEstimator e) { store_ = std::move(e); }

  // ---- Library page.
  struct Row {
    std::string title, detail, state;
    bool preset = false;
    bool problem = false;  // damaged
  };
  std::vector<Row> rows() const;
  int selected() const;  // the selected entry's index now, -1 when none
  void select(int index);  // -1: none
  const AbstractionEntry* selected_entry() const;
  struct Detail {
    std::string label, value;
  };
  std::vector<Detail> details() const;
  const std::string& name_draft() const { return name_draft_; }
  void edit_name(const std::string& text) { name_draft_ = text; message_.clear(); }
  bool can_rename() const;
  bool rename();  // false: message() says why
  bool can_delete() const;
  std::string delete_label() const;     // "Delete File" (a file), "Remove" (a custom entry without a file)
  std::string delete_question() const;  // the confirmation's text
  bool delete_selected();               // false: message() says why
  bool can_reveal() const { return selected_entry() != nullptr; }
  std::string reveal_path() const;      // the file, else the cache folder
  bool can_build_selected() const;
  uint64_t build_selected();            // 0: message() says why
  bool can_use() const;
  std::string use_blocked() const;      // why Use is off ("" when on or not offered)
  bool can_import() const { return !builds_.busy(); }
  uint64_t import_file(const std::string& path);  // 0: message() says why

  // ---- New abstraction page.
  enum Field : int { kName = 0, kFlop, kTurn, kRiver, kUpdates, kSeed, kThreads, kFieldCount };
  const std::array<std::string, kFieldCount>& texts() const { return texts_; }
  const std::array<std::string, kFieldCount>& field_messages() const { return messages_; }
  std::string placeholder(int field) const;
  int text_rev() const { return text_rev_; }  // moves when the texts are set from outside (a preset, open)
  void edit_field(int field, const std::string& text);
  std::vector<std::string> start_items() const;  // the presets' titles, then "Custom" (selected when none matches)
  int start_choice() const;
  void start_from(int index);  // a preset: its settings (the name and threads stay)
  std::optional<gs::api::AbstractionBuildSpec> spec() const;  // nullopt while a field is invalid
  struct EstimateRow {
    std::string label, value;
    bool warn = false;
  };
  std::vector<EstimateRow> estimate_rows() const;
  std::string spec_note() const;  // the settings are a preset's / already in the library
  bool can_build() const;
  std::string build_blocked() const;  // why Build is off
  uint64_t build();                   // 0: message() says why

  // ---- The build strip (both pages).
  struct Strip {
    bool shown = false, running = false, can_cancel = false, error = false;
    std::string title, phase, percent, elapsed, eta;
    double fraction = 0;
  };
  Strip strip() const;
  bool cancel_build() { return builds_.cancel(); }

  const std::string& message() const { return message_; }  // the last failed action
  AbstractionLibrary& library() { return lib_; }
  AbstractionBuilds& builds() { return builds_; }
  int default_threads() const;

 private:
  void set_texts_from(const gs::api::AbstractionBuildSpec& s);
  // The app's running build makes this entry (its settings).
  static bool app_building(const AbstractionEntry& e, const AbstractionTaskSnapshot& snap);
  bool app_building(const AbstractionEntry& e) const;
  std::string field_message(int field, const std::string& text) const;

  AbstractionLibrary& lib_;
  AbstractionBuilds& builds_;
  bool open_ = false, offer_use_ = false;
  Page page_ = Page::kLibrary;
  std::string selected_fp_;  // the selection follows its entry when the list changes
  std::string name_draft_;
  std::array<std::string, kFieldCount> texts_{}, messages_{};
  int text_rev_ = 0;
  std::string message_;
  StoreEstimator store_;
  mutable std::string est_key_;
  mutable std::vector<EstimateRow> est_rows_;
};

// "1a81b40e…945f": the fingerprint's first 8 and last 4 hex digits.
std::string short_fingerprint(const std::string& fingerprint);

}  // namespace gs::app
