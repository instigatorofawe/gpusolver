// C3' app core: the render model of the 13 x 13 strategy grid and the action summary (gui.md §2.6, C6
// §5-6). Built once per snapshot, view or filter change (on the query thread when it follows a query), then
// handed to the UI, which only draws it: the Slint StrategyGrid (C10', apps/isolver/ui/strategy_grid.slint)
// takes the cells and the flattened bands below as its `cells` / `bands` models.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "app/filter_set.hpp"
#include "app/format.hpp"
#include "app/hand_math.hpp"
#include "app/palette.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// What a cell shows (gui.md §2.5 view buttons; v0.2 modes are listed so the codec is stable).
enum class ViewMode : uint8_t { kStrategy, kStrategyEv, kEv, kEquity, kEqr, kRange, kCompareEv };

enum class CellState : uint8_t {
  kInRange,     // bands (strategy modes) or a heat colour (value modes)
  kNotInRange,  // dark grey with the label (Pio)
  kBlocked,     // every combo touches the board: hatched
};

struct GridBand {        // one vertical action stripe of one cell, display order left to right
  int32_t cell = 0;      // class index 0..168 (grid order)
  int32_t action = 0;    // engine action index
  float x0 = 0, x1 = 0;  // fractions of the cell width, x0 < x1
  Rgb color;
};

struct GridCell {
  int32_t cls = 0;
  std::string label;  // "AKs"
  CellState state = CellState::kNotInRange;
  float fill = 1;      // height fraction of the coloured part (range-height fill), 1 = full cell
  Rgb background;      // value modes: heat colour; strategy modes: unused
  Rgb text_color;      // legible on the cell's dominant colour
  std::string corner;  // value overlay (Strategy+EV: class EV; value modes: the number), may be empty
  double combos = 0;
  // Strategy views at the acting seat: one line per action in display order, "Bet 18 0.52" (frequency in
  // the class mix); the grid prints them in cells wide enough (C6 §5, ux_tokens.md cell anatomy).
  std::string numbers;
  // The grid grey behind the cell (not in range, or above an in-range cell's weight) is the lighter shade:
  // Pio's pairs on the NLHE matrix. The hand space decides; the UI only picks the shade.
  bool light_backdrop = false;
  // U7: the hand filter leaves none of the cell's combos (it draws as not in range: grid grey, label only).
  bool filtered = false;
};

struct ActionChip {    // action summary (gui.md §2.6), display order
  int32_t action = 0;  // engine index
  std::string label;   // "Bet 18 (32.7%)": sized_action_label(), the size in % of the pot
  Rgb color;
  double freq = 0, combos = 0;
  std::optional<double> ev;
  std::optional<double> freq_real;  // matchup-weighted ("real") frequency: NodeView::action_freq_real
};
// The line that replaces the mix bar while the pointer is on a box (the reference product's action-box hover):
// "Bet 18 (32.7%)  99.6 combos (47.80%)  ·  real 48.00%"; without a real frequency the part after "·" is left
// out.
std::string action_hover_text(const ActionChip& c);

struct GridOptions {
  ViewMode mode = ViewMode::kStrategy;
  int seat = -1;  // -1 = the actor (gui.md §2.5 "Grid player"), else a seat index
  BandOrder band_order = BandOrder::kAggressiveFirst;
  bool fill_by_weight = true;  // v0.1 default "fill height"; false = Pio's full cell
  float min_band = 0.004f;     // bands narrower than this are dropped (sub-pixel)
  ActionPalette palette;
  NumberFormat format;
  // U7: the hand filter (Range Explorer picks, typed expression, suit rows); null or inactive = every hand.
  std::shared_ptr<const HandFilter> filter;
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
};

GridModel build_grid(const gs::api::NodeView& node, const GridOptions& options);

// The action boxes of the node's actor (display order, the palette's colours): the strategy of the actor's
// range, restricted to `mask` (the hand filter, a hovered explorer row) and scaled by `weights` (an action
// selection's frequencies), each optional. Empty without a decision. build_grid() fills GridModel::actions
// with the filter's mask; the Browser recomputes them for a selection or a hovered row (U7). The engine's real
// (matchup-weighted) frequency is the whole range's, so a chip has `freq_real` only without mask and weights.
std::vector<ActionChip> action_chips(const gs::api::NodeView& node, const GridOptions& options,
                                     const std::vector<uint8_t>* mask = nullptr,
                                     const std::vector<double>* weights = nullptr);

// S2 (U4b): the heat scale of a value view (C6 §3), shared by build_grid() and value_scale() (pk_grid.hpp).
// `values` are the in-range classes' values of `mode`; `range_ev` the seat's range EV (the EV centre, U2-6);
// `pot` the node's pot. Standard palette: Range sequential 0..1, EV diverging around the range EV, Equity
// around 50%, EQR around 1, each fitted to the node. Red–green heat (palette.heat == kRedGreen): red ->
// yellow -> green on fixed scales, EV 0..pot, Equity 0..100%, EQR 0..200% (Pio's EV view, gui_presentation.md
// §7 item 4), and Range on the grey -> yellow range scale (kYellowRange, L2).
HeatScale value_heat_scale(ViewMode mode, const std::vector<double>& values, double range_ev, double pot,
                           HeatScale::Palette palette);
bool shows_heat_map(ViewMode mode);  // EV, Equity, EQR, Range: heat maps without bands
// U8 (Double Grid): the mode shown for `seat` under the single data selection `mode`. Value modes apply
// to every seat; Strategy / Strategy+EV apply to the acting seat while non-acting seats show their Range.
ViewMode double_grid_seat_mode(ViewMode mode, int seat, int actor);

}  // namespace gs::app
