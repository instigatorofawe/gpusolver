// C3' app core, U11: Node Locking (gui.md §2.11, ui_layout_plan.md §3.6, E10 / E10b gui_contracts.md §4.13).
//
// Toolkit-free model for:
//  * gs.locks/1 document parsing, formatting, merging, and Browser lock-mark queries (line chip padlock,
//    subtree lock indicator, node info locked-combo summary, locked grid classes);
//  * the slider-based Node Locking window (NodeLockModel): presentation modes (adjusted / original strategy,
//    equity, EV, EV mistakes), highlight checkboxes (selected / locked / unlocked), selection block (locked /
//    unlocked / all criterion, mini range grid, filter expression via FilterSet, Range Explorer mask import,
//    clear, filtered combo count), combo tile click-to-select, per-action slider rows via
//    gs::api::adjust_lock_strategy, preview + EV loss / gain, Lock / Unlock / Revert / Lock All / Unlock All,
//    change strategy without locking ("lock": false), Copy / Paste strategy, all-runouts toggle, mixing
//    threshold setting, and read-only mode for opened solutions.
//
// No Slint headers; pure C++ over gs::api and src/app. UI thread only.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/filter_set.hpp"
#include "app/format.hpp"
#include "app/grid_model.hpp"
#include "app/palette.hpp"
#include "app/pk_combo.hpp"
#include "app/pk_grid.hpp"
#include "app/range_explorer.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// ---- gs.locks/1 document model & Browser lock-mark helpers -------------------------------------------------

struct LockEntry {
  std::string path;                // canonical path (or with D* when all_runouts)
  std::string resolved_path;       // transient (not serialized): solved instance path under suit isomorphism
  bool all_runouts = false;
  bool lock = true;                // false = E10b write strategy once without locking
  std::vector<std::string> actions;
  std::vector<float> strategy;     // actions.size() x 1326, action-major, display suits
  std::vector<uint8_t> combos;     // 1326 flags (0/1); empty = every combo with positive strategy row
};

struct LockDoc {
  std::string isomorphism = "reject";  // "reject" | "apply_to_class"
  std::vector<LockEntry> locks;
  bool empty() const { return locks.empty(); }
};

// Parses a gs.locks/1 JSON string ("" -> empty LockDoc). Returns nullopt on parse failure.
std::optional<LockDoc> parse_locks_json(std::string_view json_text, std::string* error = nullptr);
// Serializes `doc` to compact gs.locks/1 JSON.
std::string format_locks_json(const LockDoc& doc);

// Replaces every concrete deal step ("D8d", "DQsJh2h") in a canonical path with "D*".
std::string canonical_template_path(std::string_view canonical_path);
// True when `canonical_path` contains at least one deal step ("D...").
bool path_has_deal_step(std::string_view canonical_path);

// Whether lock entry `e` (with e.lock == true) applies to the concrete node at `node_path` (or its
// isomorphic `node_resolved_path` when `apply_to_class` is true).
bool lock_entry_matches_path(const LockEntry& e, std::string_view node_path,
                             std::string_view node_resolved_path = {}, bool apply_to_class = false);

struct LineBoxLockState {
  bool locked_here = false;      // a persistent lock entry applies directly to this node
  bool subtree_locked = false;   // a persistent lock entry applies to a strict descendant of this node
};
LineBoxLockState line_box_lock_state(const LockDoc& doc, std::string_view box_path,
                                     std::string_view box_resolved_path = {});

struct NodeLockSummary {
  std::vector<uint8_t> locked_mask;  // 1326 flags (1 = combo locked at this node)
  std::vector<int> locked_classes;   // ascending 0..168 classes with >= 1 locked in-range combo
  double locked_combos = 0;          // reach-weighted locked combos
  double total_combos = 0;           // reach-weighted in-range combos of the actor
  bool any_locked = false;
  bool all_locked = false;
  bool all_runouts = false;          // true if any matching lock entry has all_runouts == true
  std::string note;                  // "", "Locked: all hands", "Locked: 34.0 / 287.3 combos"
};
NodeLockSummary summarize_node_locks(const LockDoc& doc, const gs::api::NodeView& node);

// Filters out lock entries whose indices appear in `bad_indices`, returning a cleaned LockDoc.
LockDoc remove_lock_entries(const LockDoc& doc, const std::vector<int32_t>& bad_indices);

// What the conflict sheet shows for a check_locks answer with conflicts (E10b suit isomorphism; MC18 hand classes).
// `cls_check` is the same document checked with "apply_to_class". Preflop (class_mode) conflicts name the hand
// class in each row's reason and offer neither Apply to Whole Class nor a rebuild (the engine's rebuild_offer is
// false: there is no build without classes).
struct LockConflictSheet {
  struct Row {
    std::string path, runouts, reason;
  };
  std::string title;  // "Suit Isomorphism Conflict" / "Hand Class Conflict"
  std::string intro;
  std::vector<Row> rows;
  std::string note;         // all-runouts hint ("" when none)
  std::string memory_text;  // the rebuild's memory change ("" without a rebuild offer)
  std::string rebuild_label;
  bool can_apply_class = false;
  bool can_rebuild = false;
  bool class_mode = false;
};
LockConflictSheet lock_conflict_sheet(const gs::api::LockResult& r, const gs::api::LockResult& cls_check,
                                      bool class_mode, bool all_runouts);

// ---- Node Locking window model (slider-based) --------------------------------------------------------------

enum class LockPresentation : uint8_t {
  kAdjusted = 0,    // adjusted strategy (local edit buffer)
  kOriginal = 1,    // original strategy (before editing)
  kEquity = 2,      // actor's per-combo equity heat map
  kEv = 3,          // actor's per-combo EV heat map
  kEvMistakes = 4,  // max_a EV_a - sum_a s_a EV_a of the adjusted strategy
};

enum class LockSelectCriterion : uint8_t {
  kAll = 0,       // any in-range hand
  kUnlocked = 1,  // only unlocked in-range hands
  kLocked = 2,    // only locked in-range hands
};

struct LockSliderRow {
  int engine_action = 0;
  std::string label;     // sized_action_label
  Rgb color;
  Rgb ink;
  double pct = 0;        // 0..100 (achieved frequency over selection)
  bool dont_touch = false;
};

struct LockTileView {
  ComboTiles tiles;
  std::vector<int> combos;      // parallel to tiles.tiles (combo index 0..1325)
  std::vector<uint8_t> selected;
  std::vector<uint8_t> locked;
};

class NodeLockModel {
 public:
  NodeLockModel() = default;

  // Opens the editor on a decision node. Returns false if `node` is not a decision node or lacks strategy/reach.
  bool open(const gs::api::NodeView& node, const LockDoc& existing_doc, bool read_only, bool solving,
            const CustomGroups& custom_groups, const ActionPalette& palette, BandOrder band_order,
            const NumberFormat& format, const std::vector<int>& preselect_classes = {});
  bool open(const gs::api::NodeView& node, const std::string& existing_locks_json, bool read_only, bool solving,
            const CustomGroups& custom_groups, const ActionPalette& palette, BandOrder band_order,
            const NumberFormat& format, const std::vector<int>& preselect_classes = {});

  bool is_open() const { return open_; }
  void close() { open_ = false; }

  // ---- Node & status metadata
  const gs::api::NodeView& node() const { return node_; }
  std::string node_path() const { return node_.header.path; }
  std::string actor_label() const;  // "OOP (BB)"; a preflop node's actor, any seat of N: "BTN"
  // MC18: a preflop node (no board). The engine locks per hand class (the actor's infoset is its class of 169),
  // so the editor selects, locks and edits whole classes: a combo click, a filter or a pasted strategy act on
  // every combo of its class, slider moves are averaged over each class, and the document writes each class's
  // row into all its combos (mc18.md §2, gui_contracts.md §4.13.1).
  bool class_mode() const { return class_mode_; }
  // "BTN to act · seat 6 of 6 · locks hold per hand class" (preflop); "" for heads-up nodes. Seats count in the
  // engine's order (6-max: SB, BB, UTG, HJ, CO, BTN; heads-up: BB, SB, so the small blind reads "seat 2 of 2").
  std::string seat_note() const;
  bool read_only() const { return read_only_; }
  bool solving() const { return solving_; }
  void set_solving(bool s) { solving_ = s; }
  bool can_edit() const { return open_ && !read_only_; }
  bool can_save() const { return open_ && !read_only_ && !solving_; }
  // Any lock, unlock, strategy or all-runouts change since open().
  bool has_edits() const;
  bool can_all_runouts() const { return open_ && path_has_deal_step(node_.header.path); }
  bool all_runouts() const { return all_runouts_; }
  void set_all_runouts(bool on);
  double mixing_threshold_pct() const { return mixing_threshold_pct_; }
  void set_mixing_threshold_pct(double pct);  // % of pot, clamped >= 0

  // ---- Presentation & highlights
  LockPresentation presentation() const { return presentation_; }
  void set_presentation(LockPresentation p) { presentation_ = p; }
  bool highlight_selected() const { return hl_selected_; }
  bool highlight_locked() const { return hl_locked_; }
  bool highlight_unlocked() const { return hl_unlocked_; }
  void set_highlights(bool selected, bool locked, bool unlocked);
  bool fill_by_weight() const { return fill_by_weight_; }
  void set_fill_by_weight(bool on) { fill_by_weight_ = on; }
  bool show_numbers() const { return show_numbers_; }
  void set_show_numbers(bool on) { show_numbers_ = on; }

  // ---- Selection block
  LockSelectCriterion criterion() const { return criterion_; }
  void set_criterion(LockSelectCriterion c);
  void select_all();
  void clear_selection();
  void invert_selection();
  void select_locked();
  void select_unlocked();
  void click_class(int cls, bool toggle);
  void toggle_mini_class(int cls);
  void toggle_combo(int combo);
  // Applies a FilterSet expression (from the selection expression box); returns "" on success, else error text.
  std::string apply_expression(const std::string& expr);
  const std::string& expression() const { return expr_text_; }
  const std::string& expression_error() const { return expr_error_; }
  // Applies a 1326-combo mask (e.g. from Range Explorer row click or Browser filter), intersected with criterion.
  void apply_mask(const std::vector<uint8_t>& mask);

  const std::vector<uint8_t>& selection_mask() const { return selected_; }
  const std::vector<uint8_t>& locked_mask() const { return locked_; }
  double selected_combos() const;
  double total_combos() const;
  double locked_combos() const;
  int unlocked_modified_combos() const;
  std::string selection_summary() const;  // "34.2 / 287.3 combos (11.9%)"
  std::string status_summary() const;     // "Locked: 34.2c · Changed (unlocked): 0 combos"

  // ---- Sliders (gs::api::adjust_lock_strategy) & actions
  std::vector<LockSliderRow> slider_rows() const;
  bool set_dont_touch(int display_index, bool on);
  bool move_slider(int display_index, double pct_0_to_100);
  void set_selection_to_action(int engine_action);

  void lock_selected();
  void unlock_selected();
  void revert_selected();
  void revert_all();
  void lock_all();
  void unlock_all();

  double last_ev_loss() const { return ev_loss_; }
  double last_ev_gain() const { return ev_gain_; }
  std::string ev_cost_text() const;  // "EV cost: -0.14 chips (loss 0.14, gain 0.00)"
  bool has_action_ev() const { return !node_.action_ev.empty(); }

  // ---- Copy / Paste strategy
  std::string copy_strategy_json() const;
  // Accepts gs.locks/1 JSON or whitespace-separated strategy floats (k x 1326). Returns "" on ok.
  std::string paste_strategy(std::string_view text);

  // ---- Build gs.locks/1 document for Job::check_locks / apply_locks
  const std::string& existing_isomorphism() const { return existing_doc_.isomorphism; }
  // Why Save cannot write this edit ("" when it can): "This card" unlocking combos an all-runouts lock holds.
  std::string save_problem() const;
  LockDoc build_locks_doc(std::string_view isomorphism_policy = "reject") const;
  std::string build_locks_json(std::string_view isomorphism_policy = "reject") const;
  // Builds a gs.locks/1 document containing only this node's entries (used to test whether this node alone
  // introduces a new suit-isomorphism conflict when prior nodes already accepted apply_to_class).
  std::string build_current_node_locks_json(std::string_view isomorphism_policy = "reject") const;
  // Synthetic NodeView with `adjusted_` as its strategy (for Compare Nodes preview & grid rendering).
  gs::api::NodeView adjusted_node_view() const;

  // ---- Derived render models
  GridModel build_grid() const;
  HeatScale active_heat_scale() const;
  HeatLegend active_heat_legend(const NumberFormat& format) const;
  bool shows_heat() const;
  std::vector<int> selected_classes() const;
  std::vector<int> locked_classes() const;
  std::vector<int> unlocked_classes() const;
  std::vector<float> mini_grid_weights() const;  // 169 floats (fraction of in-range combos selected in class)
  std::vector<ActionChip> whole_range_chips() const;
  std::vector<ActionChip> selection_preview_chips() const;
  LockTileView combo_tiles(int cls) const;
  RangeExplorer explorer_for_selection(const ExplorerSettings& settings) const;

  // Appearance updates (e.g. theme / units change while window is open).
  void set_appearance(const ActionPalette& palette, BandOrder band_order, const NumberFormat& format);
  void update_node_values(const gs::api::NodeView& refreshed);

 private:
  int num_actions() const { return int(node_.header.actions.size()); }
  bool in_range(int c) const;
  bool passes_criterion(int c) const;
  bool combo_modified(int c) const;
  // Class mode: every in-range combo of a class with one selected (or locked) combo.
  void expand_to_classes(std::vector<uint8_t>& mask) const;
  // Class mode: each class's in-range rows replaced by their mean (normalized), so all its combos agree.
  void symmetrize_classes(std::vector<float>& rows) const;
  // Class mode: the row of each class with a masked combo written into every combo of the class, all masked.
  void write_whole_classes(std::vector<float>& rows, std::vector<uint8_t>& mask) const;
  int class_count(const std::vector<uint8_t>& mask) const;  // classes with an in-range combo in `mask`
  void reset_slider_base();
  void recompute_targets_from_selection();
  std::vector<float> ev_mistakes() const;

  bool open_ = false;
  bool class_mode_ = false;
  bool read_only_ = false;
  bool solving_ = false;
  gs::api::NodeView node_;
  LockDoc existing_doc_;
  CustomGroups custom_groups_;
  ActionPalette palette_;
  BandOrder band_order_ = BandOrder::kAggressiveFirst;
  NumberFormat format_;

  LockPresentation presentation_ = LockPresentation::kAdjusted;
  LockSelectCriterion criterion_ = LockSelectCriterion::kAll;
  bool hl_selected_ = true, hl_locked_ = true, hl_unlocked_ = false;
  bool fill_by_weight_ = true, show_numbers_ = true;
  // All runouts: rows and mask bits for combos not live on this runout (kept from the existing all-runouts lock,
  // or the suit twin of a combo holding a card dealt on this path). Returns how many it added.
  int extend_all_runouts_rows(std::vector<float>& rows, std::vector<uint8_t>& mask) const;
  bool all_runouts_ = false;
  bool initial_all_runouts_ = false;
  std::vector<uint8_t> initial_locked_;  // locked_ at open(): has_edits()
  double mixing_threshold_pct_ = 1.0;  // 1% of pot (default)

  std::vector<int> display_order_;     // display index -> engine action index
  std::vector<float> original_;        // k x 1326
  std::vector<float> adjusted_;        // k x 1326
  std::vector<float> slider_base_;     // k x 1326 (baseline for current slider edit)
  std::vector<uint8_t> locked_;        // 1326
  std::vector<uint8_t> selected_;      // 1326
  std::vector<uint8_t> dont_touch_;    // k (engine order)
  std::vector<float> target_freq_;     // k (engine order, 0..1 over selection)
  std::vector<float> achieved_freq_;   // k (engine order, 0..1 over selection)
  double ev_loss_ = 0, ev_gain_ = 0;
  std::string expr_text_, expr_error_;
};

}  // namespace gs::app
