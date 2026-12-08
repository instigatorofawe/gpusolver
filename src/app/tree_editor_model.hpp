// C3' app core, U9: model of the Tree Editor window (gui.md §2.11, §6.3 U9; ui_layout_plan.md §3.3, §4;
// E8 tree.edits + describe_tree, E8b OutlineNode::action_provenance). Toolkit-free; UI thread only.
//
// Owns a draft edit list over a spot's base parameters, runs gs::api::describe_tree() and gs::api::estimate()
// asynchronously on a QueryWorker with epoch cancellation so large flop trees never block the UI thread,
// indexes loaded outline nodes in O(1) with lazy subtree fetching when trees exceed kOutlineMaxNodes,
// projects the selected template path onto gs::app::LineBox columns (reusing the Browser's LineView), formats
// E8b bet-size provenance for the selected action, and applies add_size / remove_action / replace_sizes /
// raise_cap edits into gs.spot/2 JSON ready to commit as one DocumentModel undo step.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "app/line_view.hpp"
#include "app/query_worker.hpp"
#include "app/settings.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

enum class TreeEditKind : uint8_t { kAdd = 0, kRemove = 1, kReplace = 2, kCap = 3 };
enum class TreeEditFilter : uint8_t { kAll = 0, kAdded = 1, kRemoved = 2, kOther = 3 };

struct TreeEditEntry {
  int index = 0;         // 0-based index into tree.edits
  TreeEditKind kind = TreeEditKind::kAdd;
  std::string op;        // "add_size" | "remove_action" | "replace_sizes" | "raise_cap"
  std::string at;        // canonical template path ("-", "X/B18", "X/X/D*")
  std::string summary;   // "Add size 75 at Root", "Remove B18 at X"
  std::string detail;    // secondary details: scope, seat, streets, note
  std::string raw_json;  // canonical JSON object text for this edit
};

struct ProvenanceEntry {
  std::string source_label;  // "Flop OOP bet", "Add all-in (Flop IP)", "Edit #1 (add size)"
  std::string expr;          // entered size expression ("33", "2.8x", "e"), or ""
  std::string detail;        // "merged from 25 (merging 10%)", "clamped to min", ""
  int32_t edit_index = -1;   // 0-based index into tree.edits, or -1
};

struct SelectedActionInfo {
  bool has_action = false;
  std::string parent_path;
  std::string token;               // "B18", "R54", "A975", "X", "C", "F"
  std::string label;               // "Bet 18 (32.7%)"
  bool removable = false;          // true for B/R/A tokens
  bool provenance_known = false;
  std::string provenance_summary;  // "Added by: 33 (Flop OOP bet)"
  std::vector<ProvenanceEntry> provenance_entries;
};

struct TreeEditorStats {
  bool valid = false;
  int64_t total_nodes = 0;
  int64_t decision_nodes = 0;
  int64_t chance_nodes = 0;
  int64_t fold_nodes = 0;
  int64_t showdown_nodes = 0;
  int32_t max_depth = 0;
  gs::api::StreetCountVec streets;
  uint64_t est_bytes = 0;
  bool est_fits_ram = true;
};

// Pure helpers exposed for unit testing.
std::string format_template_path(std::string_view path);
std::string format_size_source_label(const gs::api::SizeSource& s, const gs::api::SeatVec& seats);
std::string format_provenance_summary(const gs::api::ActionProvenance& prov, const gs::api::SeatVec& seats,
                                      double chip_unit);

class TreeEditorModel {
 public:
  TreeEditorModel(UiPoster post, const Settings& settings);
  ~TreeEditorModel();
  TreeEditorModel(const TreeEditorModel&) = delete;
  TreeEditorModel& operator=(const TreeEditorModel&) = delete;

  void set_settings(const Settings& s);

  // Opens (or re-opens) the editor on a spot document's gs.spot/2 JSON and engine options.
  // Resets draft state to the spot's current tree.edits and triggers an async describe_tree + estimate.
  void open(const std::string& spot_json, const gs::api::EngineOptions& engine_opts, bool read_only = false);

  // Refresh: pulls the parent document's latest base spot parameters. Keeps unsaved draft edits on top
  // when dirty(); when clean, adopts the latest spot's edits as well. Candidate base spot is only committed
  // once describe_tree validates it; on_done(ok) runs on the UI thread if this request is not superseded.
  void refresh_base(const std::string& latest_spot_json, const gs::api::EngineOptions& engine_opts,
                    std::function<void(bool)> on_done = {});

  // Compares two gs.spot/2 JSON strings ignoring tree.edits.
  static bool same_base_spot(const std::string& a, const std::string& b);
  bool base_spot_matches(const std::string& spot_json) const;

  // ---- Navigation over the loaded template outline (O(1) in-memory lookup; lazy worker fetch when truncated).
  bool select_box(size_t box_index);
  bool take_action(size_t box_index, int action_index);
  bool click_chance(size_t box_index);
  bool navigate_to(const std::string& template_path);

  // ---- TreeEdit mutations (validated asynchronously via describe_tree before committing to draft).
  bool add_size(const std::string& size_expr, const std::string& note = {});
  bool remove_selected_action(const std::string& note = {});
  bool remove_action_at(const std::string& at_path, const std::string& action_token, const std::string& note = {});
  bool replace_sizes(const std::string& bet_sizes, const std::string& raise_sizes, bool node_scope,
                     const std::string& seat_id = {}, const std::vector<std::string>& streets = {},
                     const std::string& note = {});
  bool set_raise_cap(int cap, const std::string& note = {});
  bool set_raise_cap_text(const std::string& cap_text, const std::string& note = {});
  bool delete_edit(size_t edit_index);
  bool clear_all_edits();
  bool revert();

  // ---- Accessors for the view.
  const std::vector<LineBox>& line_boxes() const { return line_boxes_; }
  const SelectedActionInfo& selected_action() const { return selected_action_; }
  const std::vector<TreeEditEntry>& edit_entries() const { return edit_entries_; }
  std::vector<TreeEditEntry> filtered_edits(TreeEditFilter f) const;

  const std::string& current_path() const { return current_path_; }
  std::string current_node_summary() const;
  bool current_is_decision() const { return current_is_decision_; }
  bool current_is_chance() const { return current_is_chance_; }
  bool current_is_facing() const { return current_is_facing_; }
  bool can_add_size() const { return !read_only_ && current_is_decision_ && !busy_; }
  bool can_remove_selected() const { return !read_only_ && selected_action_.removable && !busy_; }
  bool can_replace_sizes() const { return !read_only_ && (current_is_decision_ || current_is_chance_) && !busy_; }
  bool can_raise_cap() const { return !read_only_ && current_is_decision_ && !busy_; }
  bool can_apply() const { return !read_only_ && !busy_ && dirty() && stats_.valid && error_text_.empty(); }

  bool dirty() const;
  bool busy() const { return busy_; }
  bool read_only() const { return read_only_; }
  bool idle() const { return !busy_ && (!worker_ || worker_->idle()); }
  bool outline_truncated() const { return outline_truncated_; }
  const std::string& error_text() const { return error_text_; }
  const std::string& status_text() const { return status_text_; }
  const TreeEditorStats& stats() const { return stats_; }
  const TreeEditorStats& base_stats() const { return base_stats_; }
  std::string stats_summary_text() const;
  std::string extra_lines_summary() const;
  std::string spot_json() const;
  const std::string& spot_key() const { return spot_key_; }
  const gs::api::SeatVec& seats() const { return seats_; }
  uint64_t revision() const { return revision_; }

  // Test hook: limits initial describe_tree outline depth to exercise lazy subtree fetching deterministically.
  void set_initial_outline_depth_for_test(int32_t depth) { initial_outline_depth_ = depth; }

  std::function<void()> on_changed;

 private:
  struct SharedState {
    std::atomic<bool> alive{true};
    std::atomic<uint64_t> epoch{0};
  };

  struct PendingRequest {
    uint64_t epoch = 0;
    std::string candidate_spot;
    std::string candidate_base_spot;
    gs::api::EngineOptions candidate_engine_opts;
    std::vector<std::string> candidate_original_edits;
    std::vector<std::string> candidate_edits;
    std::string desired_path;
    std::string success_status;
    bool commit_on_success = false;
    bool update_base_spot = false;
    bool update_original_edits = false;
    bool set_as_base = false;
    bool refresh_base_stats = false;
    bool deleting_edit = false;
    size_t deleted_index = 0;
    std::function<void(bool)> on_done;
  };

  std::string build_spot_with_edits(const std::string& base_spot, const std::vector<std::string>& edits_raw) const;
  void submit_describe(PendingRequest req);
  void apply_describe_result(const PendingRequest& req, gs::api::TreeDescription desc, gs::api::Estimate est,
                             bool has_est, std::vector<gs::api::OutlineNode> extra_nodes, TreeEditorStats new_base_stats,
                             bool has_new_base_stats);
  bool submit_subtree_fetch(const std::string& target_path, bool auto_step_chance);
  void apply_subtree_result(uint64_t epoch, const std::string& target_path, bool auto_step_chance,
                            gs::api::Status status, std::vector<gs::api::OutlineNode> nodes);
  void reset_node_cache(gs::api::TreeOutline outline, std::vector<gs::api::OutlineNode> extra_nodes);
  void merge_nodes(std::vector<gs::api::OutlineNode> nodes);
  void parse_spot_meta(const std::string& spot_json);
  void rebuild_edit_entries();
  void rebuild_line_view();
  const gs::api::OutlineNode* find_node(std::string_view path) const;
  std::string deepest_existing_ancestor(std::string_view path) const;

  UiPoster post_;
  Settings settings_;
  gs::api::EngineOptions engine_opts_;
  std::shared_ptr<SharedState> shared_ = std::make_shared<SharedState>();

  bool read_only_ = false;
  bool busy_ = false;
  uint64_t revision_ = 0;
  int32_t initial_outline_depth_ = -1;

  std::string base_spot_json_;               // spot JSON with validated base parameters (from document)
  std::vector<std::string> original_edits_;  // tree.edits when opened/refreshed (canonical raw JSON per element)
  std::vector<std::string> edits_;           // current draft tree.edits
  std::vector<TreeEditEntry> edit_entries_;

  gs::api::SeatVec seats_;
  double bb_ = 10.0;

  std::deque<gs::api::OutlineNode> cached_nodes_;
  std::unordered_map<std::string_view, size_t> node_index_;
  bool outline_truncated_ = false;
  TreeEditorStats base_stats_;
  TreeEditorStats stats_;
  std::string spot_key_;
  std::string current_path_ = "-";
  bool current_is_decision_ = false;
  bool current_is_chance_ = false;
  bool current_is_facing_ = false;

  std::vector<LineBox> line_boxes_;
  SelectedActionInfo selected_action_;
  std::string error_text_;
  std::string status_text_;

  // Declared last and reset first in ~TreeEditorModel() so the worker thread joins before any member dies.
  std::unique_ptr<QueryWorker> worker_ = std::make_unique<QueryWorker>();
};

}  // namespace gs::app
