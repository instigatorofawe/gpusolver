// C3' app core: the render model of the 13 x 13 strategy grid and the action summary (gui.md §2.6, C6
// §5-6). Built once per snapshot, view or filter change (on the query thread when it follows a query), then
// handed to the UI, which only draws it: the Slint StrategyGrid (C10', apps/isolver/ui/strategy_grid.slint)
// takes the cells and the flattened bands below as its `cells` / `bands` models.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "app/filter_set.hpp"
#include "app/format.hpp"
#include "app/hand_math.hpp"
#include "app/palette.hpp"
#include "app/size_group.hpp"
#include "app/strategy_react.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// What a cell shows (gui.md §2.5 view buttons; v0.2 modes are listed so the codec is stable).
enum class ViewMode : uint8_t { kStrategy, kStrategyEv, kEv, kEquity, kEqr, kRange, kCompareEv, kStrategyReact };

// Cell fill geometry (gui.md §2.13, §6.3 U15).
enum class CellFill : uint8_t { kRangeHeight, kFull, kOpacity, kSquareSize, kBarWidth };

// Displayed action frequency weighting (v02_e2b.md, gui.md §2.5 / §6.3 U15).
enum class FrequencyMode : uint8_t { kCombo, kReal };

enum class CellState : uint8_t {
  kInRange,     // bands (strategy modes) or a heat colour (value modes)
  kNotInRange,  // dark grey with the label
  kBlocked,     // every combo touches the board: hatched
};

struct GridBand {        // one action stripe (or Strategy+React sub-rect) of one cell, display order left to right
  int32_t cell = 0;      // class index 0..168 (grid order)
  int32_t action = 0;    // engine action index (or group representative)
  float x0 = 0, x1 = 0;  // fractions of the cell width, x0 < x1
  Rgb color;
  float y0 = 0, y1 = 1;  // fractions of the cell fill height, y0 < y1 (Strategy+React vertical split)
};

struct GridCell {
  int32_t cls = 0;
  std::string label;  // "AKs"
  CellState state = CellState::kNotInRange;
  float fill = 1;      // height fraction of the coloured part (range-height fill), 1 = full cell (synced with fill_h)
  Rgb background;      // value modes: heat colour; strategy modes: unused
  Rgb text_color;      // legible on the cell's dominant colour
  std::string corner;  // value overlay (Strategy+EV: class EV; value modes: the number), may be empty
  double combos = 0;
  // Strategy views at the acting seat: one line per action in display order, "Bet 18 0.52" (frequency in
  // the class mix); the grid prints them in cells wide enough (C6 §5, ux_tokens.md cell anatomy).
  std::string numbers;
  // The grid grey behind the cell (not in range, or above an in-range cell's weight) is the lighter shade:
  // pairs on the NLHE matrix. The hand space decides; the UI only picks the shade.
  bool light_backdrop = false;
  // U7: the hand filter leaves none of the cell's combos (it draws as not in range: grid grey, label only).
  bool filtered = false;
  // U15: generalized fill rect within the cell [0..1] and opacity (supports all CellFill modes).
  float fill_x = 0, fill_y = 0, fill_w = 1, fill_h = 1, fill_alpha = 1;
  // MC19 (gui_contracts.md §4.17): the class EV shown (EV view, Strategy+EV corner) has a standard error above
  // NumberFormat::kEvUncertainBb: the EV view greys the heat colour and the corner starts with "~".
  bool uncertain = false;
  std::string ev_se;  // the class EV's standard error ("±0.05 bb") when the node serves one; tooltips
};

struct ActionChip {    // action summary (gui.md §2.6), display order
  int32_t action = 0;  // engine index (representative when grouped)
  std::string label;   // "Bet 18 (32.7%)": sized_action_label(), the size in % of the pot
  Rgb color;
  double freq = 0, combos = 0;
  std::optional<double> ev;
  std::optional<double> freq_real;  // matchup-weighted ("real") frequency (E2b / U7-b7)
  std::vector<int> group_actions;   // member engine action indices ({action} when ungrouped)
  bool show_real = false;           // FrequencyMode::kReal: show real frequency as primary
  std::string react_note;           // Strategy+React: opponent response summary
};
// The line that replaces the mix bar while the pointer is on a box (action-box hover):
// "Bet 18 (32.7%)  99.6 combos (47.80%)  ·  real 48.00%"; without a real frequency the part after "·" is left
// out.
std::string action_hover_text(const ActionChip& c, std::string_view hand_noun = "combos");

struct GridOptions {
  ViewMode mode = ViewMode::kStrategy;
  int seat = -1;  // -1 = the actor (gui.md §2.5 "Grid player"), else a seat index
  BandOrder band_order = BandOrder::kAggressiveFirst;
  bool fill_by_weight = true;  // legacy default "fill height"; overridden when `cell_fill` is set
  float min_band = 0.004f;     // bands narrower than this are dropped (sub-pixel)
  ActionPalette palette;
  NumberFormat format;
  // U7: the hand filter (Range Explorer picks, typed expression, suit rows); null or inactive = every hand.
  std::shared_ptr<const HandFilter> filter;
  // U11: optional shared heat scale (e.g. Compare Nodes EV mode comparing two grids on one scale).
  std::optional<HeatScale> scale_override;
  // U15: browser extras.
  std::optional<CellFill> cell_fill;
  bool normalize_weights = false;
  FrequencyMode frequency_mode = FrequencyMode::kCombo;
  SizeGrouping size_grouping = SizeGrouping::kAll;
  std::vector<double> bucket_edges = default_bucket_edges();
  int compare_a = -1, compare_b = -1;      // Compare view: engine action indices (-1 = auto top 2)
  std::shared_ptr<const ReactData> react;  // Strategy+React child response data

  CellFill effective_cell_fill() const {
    return cell_fill ? *cell_fill : (fill_by_weight ? CellFill::kRangeHeight : CellFill::kFull);
  }
};

struct GridModel {
  std::vector<GridCell> cells;  // 169, grid order (empty = no node)
  int columns = 0;              // cells per row (the NLHE class matrix: kGridSize); 0 = no node
  std::vector<GridBand> bands;  // flattened, grouped by cell in grid order
  std::vector<ActionChip> actions;  // the actor's, whichever seat the grid shows (empty: no decision)
  // The per-action numbers at their widest, one line per action ("Bet 18 0.00\nCheck 0.00"; empty without
  // numbers): the grid measures it to show the numbers only where every cell's fit.
  std::string numbers_sample;
  int seat = -1;             // the seat shown
  bool actor_shown = false;  // the shown seat acts here (strategy bands exist)
  uint32_t iteration = 0;
  std::string title;  // "OOP (BB) to act   Strategy   287.3 of 412.0 combos"
  double combos = 0;
  int compare_a = -1, compare_b = -1;  // resolved Compare view engine action indices (-1 if unused)
  // PL7b: optional axis label strips (Made x draw) and per-cell drill-down keys/tooltips; empty for NLHE.
  std::vector<std::string> row_labels;
  std::vector<std::string> col_labels;
  std::vector<std::string> cell_keys;
  std::vector<std::string> cell_tips;
};

// Resolve the two engine action indices compared in Compare view (A - B). Picks the user's valid pair or
// defaults to the two highest-frequency actions in band order; {-1, -1} if fewer than 2 actions exist.
std::pair<int, int> resolve_compare_actions(const gs::api::NodeView& node, const GridOptions& options);

// Signed EV difference string ("+12.35", "-4.10", "0.00") in the given units.
std::string signed_ev_text(const NumberFormat& format, double chips, double pot);

GridModel build_grid(const gs::api::NodeView& node, const GridOptions& options);

// The action boxes of the node's actor (display order, the palette's colours): the strategy of the actor's
// range, restricted to `mask` (the hand filter, a hovered explorer row) and scaled by `weights` (an action
// selection's frequencies), each optional. Empty without a decision. build_grid() fills GridModel::actions
// with the filter's mask; the Browser recomputes them for a selection or a hovered row (U7). Includes
// matchup-weighted real frequency for both whole and filtered/weighted ranges (E2b / U7-b7).
std::vector<ActionChip> action_chips(const gs::api::NodeView& node, const GridOptions& options,
                                     const std::vector<uint8_t>* mask = nullptr,
                                     const std::vector<double>* weights = nullptr);

// S2 (U4b) + U15: the heat scale of a value view (C6 §3), shared by build_grid() and value_scale() (pk_grid.hpp).
HeatScale value_heat_scale(ViewMode mode, const std::vector<double>& values, double range_ev, double pot,
                           HeatScale::Palette palette);
bool shows_heat_map(ViewMode mode);  // EV, Equity, EQR, Range, Compare: heat maps without bands
// U8 (Double Grid): the mode shown for `seat` under the single data selection `mode`. Value modes apply
// to every seat; Strategy / Strategy+EV / Strategy+React apply to the acting seat while non-acting seats show
// their Range.
ViewMode double_grid_seat_mode(ViewMode mode, int seat, int actor);

}  // namespace gs::app
