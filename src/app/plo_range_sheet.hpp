// C3' app core, PL7d (docs/design/plo_ui.md §6.2-§6.4, §10.2): PLO Range Editor (RangeSheet).
//
// Text is the source of truth (plo_ui.md §6.4):
//   * 13 x 13 `top2s` painting grid (upper right: top card suited; lower left: top card unsuited; diagonal:
//     paired top rank). Painting cells appends one PL2 term per touched cell with the active suit-class chip
//     clause and `@weight`; PL2's last-matching-term-wins union rule makes appending exact paint-over.
//   * Class tree view (Pairs > Suits > Top two) in Range mode with mean weight and per-row weight editing.
//   * Live 3-count readout (matched hands / % of all hands / live on board) + inline byte-safe error spans +
//     suit-symbol normalization + "Interpreted as" normalized form.
//   * Top-X% / From–To ranking slider & picker using gs::api::rankings(variant) with sampling-noise note
//     (and disabled reason for variants without rankings).
//   * Explicit Simplify button (replaces text with parser's normalized form), Store as weights option past
//     50 terms / 2,000 chars (`iso_f32_b64`, 65,728 B for PLO4), and read-only notice for dense node-derived
//     weights (`hands_u16_zstd_b64`).
//   * Text-based Undo / Redo and Swap with the other seat; preserves the user's exact typed text in the
//     document (spot key is computed from the normalized form by check_spot).
//
// Toolkit-free; obeys gpusolver_app_include_check (std, gs::api, nlohmann/json, app/* only).
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "app/cards.hpp"
#include "app/filter_set.hpp"
#include "app/query_worker.hpp"
#include "app/spot_setup.hpp"
#include "app/undo.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

// ---- PL2 macro help & top2s cell patterns ------------------------------------------------------------------

struct PloMacroHelp {
  std::string macro;
  std::string expansion;
  std::string description;
};

const std::vector<PloMacroHelp>& plo_macro_help();
std::string plo_range_syntax_help();

// 13 x 13 `top2s` grid labels ("AA", "AK" in both halves — never hold'em "AKs"), tooltips, and exact PL2
// patterns matching each cell's partition of the K-card hand space.
std::string top2s_cell_label(int cls);
std::string top2s_cell_tip(int cls);
std::string top2s_cell_pattern(int cls, std::string_view variant = "plo4");

// Count top-level comma-separated union terms in a PL2 expression (ignoring commas inside (...) or [...]).
int count_plo_range_terms(std::string_view text);

// RFC 4648 standard base64 with '=' padding (used for `iso_f32_b64` range weights).
std::string base64_encode(std::span<const uint8_t> raw);
std::optional<std::vector<uint8_t>> base64_decode(std::string_view b64);

// ---- Class tree & grid cell display models -----------------------------------------------------------------

struct PloGridCell {
  int cls = 0;
  std::string label;
  std::string tip;
  float weight = 0.0f;  // mean weight 0..1 across live hands in this cell
  bool blocked = false;
  std::string text;  // "1.00", "0.50", ""
  std::string description;
};

struct PloClassTreeRow {
  std::string key;
  std::string label;
  std::string pattern;  // valid PL2 pattern for appending `(<pattern>)@<w>`
  int depth = 0;
  bool expandable = false;
  bool expanded = false;
  uint32_t total_hands = 0;
  double weighted_hands = 0.0;
  float mean_weight = 0.0f;  // 0..1
  double share_pct = 0.0;    // % of current weighted range
};

// ---- PloRangeSheet -----------------------------------------------------------------------------------------

class PloRangeSheet {
 public:
  static constexpr int kStoreWeightsTermThreshold = 50;
  static constexpr size_t kStoreWeightsCharThreshold = 2000;
  static constexpr size_t kPlo4IsoClasses = 16432;
  using Clock = std::chrono::steady_clock;

  PloRangeSheet(int seat, std::string title, std::string variant, const std::string& text,
                std::vector<int32_t> board, const std::string& other_text = {}, std::string other_label = {},
                bool read_only_node_weights = false, std::string read_only_reason = {});
  ~PloRangeSheet();
  PloRangeSheet(const PloRangeSheet&) = delete;
  PloRangeSheet& operator=(const PloRangeSheet&) = delete;

  // Enable off-thread debounced counting (150 ms debounce, 300 ms "counting…" readout; plo_ui.md §6.3).
  void enable_async(UiPoster post, std::function<void()> on_changed = {});
  bool tick(Clock::time_point now = Clock::now());
  bool counting() const { return count_dirty_ || count_pending_; }
  void flush_eval();

  int seat() const { return seat_; }
  const std::string& title() const { return title_; }
  const std::string& variant() const { return variant_; }
  const std::vector<int32_t>& board() const { return board_; }
  CardMask board_mask() const { return board_mask_; }

  // ---- Top-two 13 x 13 painting (click / drag / Alt-erase / Shift-rectangle). One stroke = one undo step.
  bool press(int cls, bool erase, bool rect);
  bool drag(int cls);
  bool release();
  bool key_paint(int cls, bool erase);
  const std::array<PloGridCell, kNumClasses>& grid_cells() const { return cells_; }
  bool show_weights() const { return show_weights_; }
  void toggle_show_weights() { show_weights_ = !show_weights_; }

  // ---- Suit-class chips (limits what a painting stroke writes).
  uint8_t suit_classes() const { return suit_classes_; }
  void toggle_suit_class(PloSuitChip chip, bool solo = false);
  void reset_suit_classes() { suit_classes_ = 0; }

  // ---- Brush weight (0..1; field, +/- step, slider, 0/25/50/75/100 presets).
  float brush() const { return brush_; }
  void set_brush(float w);
  bool brush_preset(int index);
  void step_brush(int direction);
  bool set_brush_text(const std::string& text);
  std::string brush_field_text() const;

  // ---- Class tree (Pairs > Suits > Top two) in Range mode.
  const std::vector<PloClassTreeRow>& class_rows() const { return class_rows_; }
  bool toggle_class_expand(int row);
  // Appends `(<row.pattern>)@<w%>` (or `(<row.pattern>)` at 100%) to text, as one undo step.
  bool set_class_row_weight(int row, float w);

  // ---- Text box & inline diagnostics.
  FieldCheck set_text(const std::string& text);
  void end_text();
  const std::string& text() const { return text_; }
  const std::string& normalized() const { return normalized_; }
  const FieldCheck& text_check() const { return text_check_; }
  std::string error_prefix() const { return error_prefix_; }
  std::string error_span() const { return error_span_; }
  const gs::api::HandRangeDiagnosticVec& warnings() const { return warnings_; }
  bool converted_suits() const { return converted_suits_; }
  uint32_t text_revision() const { return text_rev_; }

  // ---- Live 3-count readout (pre-board combos / % of all hands / live on board) & "Interpreted as".
  uint64_t hands_matched() const { return hands_matched_; }
  double hands_weighted() const { return hands_weighted_; }
  double hands_pct() const { return hands_pct_; }
  uint64_t live_hands() const { return live_hands_; }
  double live_weighted() const { return live_weighted_; }
  std::string counts_readout() const;
  std::string interpreted_as() const;
  std::string caption() const { return counts_readout(); }

  // ---- Top-X% / From–To ranking slider & picker (gs::api::rankings(variant)).
  const gs::api::RankingInfoVec& rankings() const { return rankings_; }
  bool ranking_available() const { return !rankings_.empty(); }
  std::string ranking_disabled_reason() const;
  int ranking_index() const { return ranking_index_; }
  bool set_ranking_index(int index);
  std::string ranking_noise_note() const;
  bool from_to_mode() const { return from_to_mode_; }
  void set_from_to_mode(bool on);
  double top_from() const { return top_from_; }
  double top_to() const { return top_to_; }
  std::string top_from_text() const;
  std::string top_to_text() const;
  void set_top_range(double from_pct, double to_pct, bool coalesce = false);
  void end_slider();
  void step_top(bool is_from, int direction);
  bool set_top_text(bool is_from, const std::string& text);

  // ---- Simplify, Store as weights (`iso_f32_b64`), and Read-only node weights.
  bool can_simplify() const;
  bool simplify();
  int term_count() const;
  bool offer_store_as_weights() const;
  bool stored_as_weights() const { return stored_as_weights_; }
  const std::string& weights_b64() const { return weights_b64_; }
  bool store_as_weights();
  bool read_only_node_weights() const { return read_only_node_weights_; }
  std::string weights_notice() const;

  // ---- Buttons & Swap.
  bool select_all();
  bool clear();
  bool invert();
  FieldCheck replace_text(const std::string& text, const std::string& label);
  bool has_other_seat() const { return !other_label_.empty(); }
  const std::string& other_label() const { return other_label_; }
  bool swap_with_other();
  bool other_changed() const { return other_text_ != other_opened_; }
  std::string other_result() const { return other_text_; }

  // ---- Undo / Redo.
  bool undo();
  bool redo();
  bool can_undo() const { return undo_.can_undo(); }
  bool can_redo() const { return undo_.can_redo(); }
  std::string undo_title() const { return undo_.undo_title(); }
  std::string redo_title() const { return undo_.redo_title(); }

  // ---- Result for OK (user's exact typed text, or `iso_f32_b64` JSON if stored as weights).
  std::string result() const;
  bool changed() const;

 private:
  struct Snapshot {
    std::string text;
    std::string other_text;
    bool stored_as_weights = false;
    std::string weights_b64;
    bool read_only_node_weights = false;
    double top_from = 0.0;
    double top_to = 100.0;
    bool from_to = false;
  };
  Snapshot capture() const;
  void restore(const Snapshot& s);
  void commit_change(const Snapshot& before, const std::string& label);
  void reevaluate();
  void reevaluate_fast_and_schedule();
  void rebuild_grid_and_tree();
  std::string format_paint_term(int cls, float w) const;
  std::string format_top_expr(double from_pct, double to_pct) const;
  void update_stroke_cells(int cls);

  int seat_ = 0;
  std::string title_;
  std::string variant_ = "plo4";
  std::vector<int32_t> board_;
  CardMask board_mask_ = 0;

  std::string text_, opened_text_;
  std::string other_text_, other_opened_;
  std::string other_label_;
  std::string normalized_;
  FieldCheck text_check_;
  std::string error_prefix_, error_span_;
  gs::api::HandRangeDiagnosticVec warnings_;
  bool converted_suits_ = false;
  uint32_t text_rev_ = 0;

  // Dense PLO4 weights (270,725 floats) when variant == "plo4" and text parses; empty otherwise.
  gs::api::FloatVec dense_weights_;
  uint64_t space_size_ = 270725;
  uint64_t hands_matched_ = 0;
  double hands_weighted_ = 0.0;
  double hands_pct_ = 0.0;
  uint64_t live_hands_ = 0;
  double live_weighted_ = 0.0;

  // 13 x 13 top2s grid & stroke state.
  std::array<PloGridCell, kNumClasses> cells_{};
  bool show_weights_ = true;
  bool stroking_ = false;
  bool stroke_erase_ = false;
  bool stroke_rect_ = false;
  int stroke_anchor_ = -1;
  std::vector<int> stroke_touched_;
  float brush_ = 1.0f;
  uint8_t suit_classes_ = 0;

  // Class tree state.
  std::vector<std::string> expanded_keys_;
  std::vector<PloClassTreeRow> class_rows_;

  // Rankings & Top-X% slider.
  gs::api::RankingInfoVec rankings_;
  int ranking_index_ = 0;
  bool from_to_mode_ = false;
  double top_from_ = 0.0;
  double top_to_ = 100.0;
  std::optional<Snapshot> slider_before_;

  // Stored-as-weights (`iso_f32_b64`) and dense node-derived read-only weights.
  bool stored_as_weights_ = false;
  bool opened_stored_as_weights_ = false;
  std::string weights_b64_, opened_weights_b64_;
  bool read_only_node_weights_ = false;
  bool opened_read_only_node_weights_ = false;
  std::string read_only_reason_;

  // Off-thread debounced evaluation state (plo_ui.md §6.3).
  bool async_enabled_ = false;
  UiPoster post_;
  std::function<void()> on_changed_;
  std::unique_ptr<QueryWorker> worker_;
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
  std::shared_ptr<std::atomic<uint64_t>> eval_epoch_ = std::make_shared<std::atomic<uint64_t>>(0);
  bool count_dirty_ = false;
  bool count_pending_ = false;
  bool counting_shown_ = false;
  Clock::time_point dirty_since_{};
  Clock::time_point submitted_at_{};
  std::string pending_eval_text_;

  // Text burst undo coalescing.
  UndoStack undo_;
  std::optional<Snapshot> text_before_;
};

}  // namespace gs::app
