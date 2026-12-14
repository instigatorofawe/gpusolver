// Adapters from the C3' app core's PokerUI logic (src/app/pk_*.hpp) to the S1 inputs of the C10' Slint
// components (apps/isolver/ui/components). UI thread only. Each feed owns its models, creates them once and
// updates rows in place (gui_contracts.md §3.1 rule 1), so a host binds them to a component once:
//
//   StrategyGridFeed grid;  grid.apply(model, filter_view(model, filter));
//   w->set_grid_cells(grid.cells); w->set_grid_bands(grid.bands); w->set_grid_descriptions(grid.descriptions);
//
// The generated header defaults to "app.h" (isolver_gui); a target that compiles another .slint file
// (isolver_components compiles gallery.slint) defines ISOLVER_UI_HEADER.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#ifndef ISOLVER_UI_HEADER
#define ISOLVER_UI_HEADER "app.h"
#endif
#include ISOLVER_UI_HEADER

#include "app/grid_model.hpp"
#include "app/line_view.hpp"
#include "app/pk_cards.hpp"
#include "app/pk_combo.hpp"
#include "app/pk_grid.hpp"
#include "app/pk_line.hpp"
#include "app/pk_range.hpp"

namespace isolver::pk {

template <class T>
using Vec = std::shared_ptr<slint::VectorModel<T>>;

slint::Color color(const gs::app::Rgb& c, float alpha = 1.0f);
slint::SharedString str(const std::string& s);

// Replaces the contents of `m` with `v`, writing only changed rows when the length is unchanged. Returns
// the number of rows written.
template <class T>
size_t sync(slint::VectorModel<T>& m, const std::vector<T>& v) {
  if (m.row_count() != v.size()) {
    m.set_vector(v);
    return v.size();
  }
  size_t n = 0;
  for (size_t i = 0; i < v.size(); ++i)
    if (!(m.row_data(i) == v[i])) m.set_row_data(i, v[i]), ++n;
  return n;
}

// StrategyGrid: cells and flattened bands (the S0 GridAdapter's conversion) with the action filter drawn as
// 25% alpha (C6 §5), the accessibility texts, and the multi-selection.
struct StrategyGridFeed {
  StrategyGridFeed();
  // Returns the number of cell and band rows written.
  size_t apply(const gs::app::GridModel& g, const gs::app::FilterView& filter = {});
  void set_selection(const std::vector<int>& classes);
  Vec<GridCellData> cells;
  Vec<GridBandData> bands;
  Vec<slint::SharedString> descriptions;
  Vec<int> selected;
  Vec<slint::SharedString> row_labels;
  Vec<slint::SharedString> col_labels;
};

// ActionSummary: chips (display order), the range mix bar, the filter (engine indices), per-chip states and
// descriptions.
struct ActionSummaryFeed {
  ActionSummaryFeed();
  void apply(const gs::app::GridModel& g, const gs::app::FilterView& filter, const gs::app::ActionFilter& selected,
             std::string_view hand_noun = "combos");
  Vec<ActionChipData> actions;
  Vec<GridBandData> mix;
  Vec<int> selected;
  Vec<int> chip_states;
  Vec<slint::SharedString> descriptions;
};

// HeatLegend inputs.
struct HeatLegendFeed {
  HeatLegendFeed();
  void apply(const gs::app::HeatLegend& l);
  Vec<slint::Color> stops;
  std::string low, mid, high, description;
};

// RangeGrid display models for 1326 weights on a board.
struct RangeGridFeed {
  RangeGridFeed();
  void apply(std::span<const float> weights, gs::app::CardMask board);
  Vec<float> weights;
  Vec<slint::SharedString> labels, texts, descriptions;
  Vec<bool> blocked;
  std::string caption;
};
// Label colour on a (nearly) full fill of `fill`: black or white, whichever reads.
slint::Color fill_text_color(const gs::app::Rgb& fill);

// The range editor's input loop: the RangeGrid's stroke / key callbacks -> gs::app::RangeStroke -> weights
// -> the feed. `on_undo` receives one step per stroke (or key paint) that changed the range.
class RangeEditor {
 public:
  explicit RangeEditor(gs::app::CardMask board = 0, std::vector<float> weights = {});
  void stroke_started(int cls, bool erase, bool rect);
  void stroke_moved(int cls);
  void stroke_finished();
  void key_painted(int cls, bool erase);
  void brush_preset(int index);
  void set_brush(float w);
  float brush() const { return brush_; }
  std::string brush_text() const;  // "50%"
  const std::vector<float>& weights() const { return weights_; }
  void set_weights(std::vector<float> w);
  RangeGridFeed feed;
  std::function<void(const gs::app::RangeStroke::Undo&)> on_undo;
  std::function<void()> on_brush_changed;

 private:
  void refresh();
  gs::app::CardMask board_;
  std::vector<float> weights_;
  float brush_ = 1.0f;
  gs::app::RangeStroke stroke_;
};

// CardPicker inputs (52 cards, card-index order) and the suit colours of a two- or four-colour deck.
struct CardPickerFeed {
  CardPickerFeed();
  void apply(const std::vector<gs::app::PickerCard>& cards, bool four_color);
  Vec<CardData> cards;
  Vec<slint::SharedString> descriptions;
  Vec<slint::Color> suit_colors;         // on the light card faces
};

struct BoardFeed {
  BoardFeed();
  void apply(std::span<const int32_t> board, int slot_count, bool four_color);
  Vec<CardData> slots;
  Vec<slint::SharedString> descriptions;
  Vec<slint::Color> suit_colors;
  std::string description;  // the whole board ("Board Q♠ J♥ 2♥")
};

// ComboDetail inputs from a gs::app::ComboTable.
struct ComboDetailFeed {
  ComboDetailFeed();
  // Returns true when any property or model changed (lets the host skip re-setting unchanged ComboRowData).
  bool apply(const gs::app::ComboTable& t, gs::app::ComboSort sort, bool descending);
  Vec<ComboRowData> rows;
  Vec<slint::SharedString> columns, statuses, descriptions, matrix_rows, matrix_columns;
  Vec<int> matrix;
  ComboRowData class_row{};
  std::string title, caption, empty_text;
  int sort_column = -1;  // the ComboDetail's sort-column for (sort, descending)
  bool descending = true;
  bool initialized = false;
};

// LineView boxes (the app core's line model: BrowserModel::line_boxes() / build_line).
struct LineFeed {
  LineFeed();
  void apply(const std::vector<gs::app::LineBox>& boxes, bool four_color);
  Vec<LineBoxData> boxes;
  std::string widest_label;  // B7: longest action chip label across the current line
  std::vector<gs::app::LineBox> last_input;
  bool last_four_color = false;
  bool initialized = false;
};

}  // namespace isolver::pk
