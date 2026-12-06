// C3' app core, PokerUI port (S1 components): the logic behind the strategy grid, the action summary and
// the heat legend that the Slint components (C10', apps/isolver/ui/components) only draw and report input
// for. Port of the SwiftUI app's PokerUI GridInteraction, ActionSummary.toggled, the action-filter part of
// GridRenderModel and HeatLegend (git show b845c16:apps/mac/Packages/SuiteKit/Sources/PokerUI/...).
//
// Everything here works on the C3' GridModel (grid_model.hpp) and gs::api values; nothing depends on Slint.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "app/grid_model.hpp"
#include "app/palette.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// ---- Grid navigation -------------------------------------------------------------------------------------

// The class `drow` rows and `dcol` columns away from `cls`, clamped to the 13 x 13 grid. cls < 0 starts at
// the top-left cell (AA), as the first arrow key press on an unfocused grid does.
int grid_step(int cls, int drow, int dcol);

// ---- Hover, pin, selection, keyboard focus (gui.md §2.6 "Interaction", §2.12 Esc) ------------------------
//
// State of one grid, owned by the window controller. The component reports pointer and key input; the
// controller feeds it here and writes `pinned`, `focused` and `selection` back to the StrategyGrid's
// `pinned-cell`, `focus-cell` and `selected-cells`.
struct GridInteraction {
  int hovered = -1;            // class under the pointer, -1 = none
  int pinned = -1;             // clicked class: the detail panels show it while nothing is hovered
  int focused = -1;            // keyboard focus cell (arrow keys)
  std::vector<int> selection;  // ⇧/⌘-click multi-selection, ascending class indices
  bool frozen = false;         // ⌥ held: hover changes are ignored, so the combo detail stays put

  // The class the combo detail shows: hover, then keyboard focus, then the pin; -1 = none.
  int detail_class() const;
  // Pointer moved onto `cls` (-1 = left the grid). Ignored while frozen. Returns whether `hovered` changed.
  bool hover(int cls);
  // Plain click: pin `cls`, or unpin it when it is already pinned; clears the selection.
  // Additive (⇧ or ⌘ / Ctrl held): toggles `cls` in the selection and keeps the pin.
  void click(int cls, bool additive);
  // Return / double-click on `cls`: pins it (never toggles off).
  void activate(int cls);
  // Arrow keys: moves the focus cell from `focused` (or the pin, or AA) by (drow, dcol); returns the new cell.
  int move_focus(int drow, int dcol);
  // Esc (gui.md §2.12): unpin and drop the focus cell first, then clear the selection. Returns false when
  // there was nothing to clear, so the key can go on to the next handler (the action filter).
  bool clear();
  bool is_selected(int cls) const;
};

// ---- Action filter (gui.md §2.6 "Action summary"; v0.1 cut-list item 1) -----------------------------------

// The filter is the set of engine action indices the grid is filtered to, ascending; empty = no filter.
using ActionFilter = std::vector<int>;

// A chip click: plain = filter to this action alone, or clear it when it already is the only one;
// additive (⌘ / Ctrl-click) = add or remove this action.
ActionFilter toggled(const ActionFilter& filter, int action, bool additive);

// Opacity of filtered-out parts (C6 §5 "filtered out = 25% opacity").
inline constexpr float kFilteredAlpha = 0.25f;

// What the filter dims, for drawing. Bands of actions outside the filter are dimmed; a cell whose
// filtered actions together take less than `min_share` of its mix is dimmed as a whole. Chips: 0 normal,
// 1 selected (in the filter), 2 dimmed (a filter is active and the chip is not in it).
struct FilterView {
  std::vector<uint8_t> cell_dimmed;  // 169 (empty when the grid is empty)
  std::vector<uint8_t> band_dimmed;  // one per GridModel::bands entry
  std::vector<uint8_t> chip_state;   // one per GridModel::actions entry (display order)
  bool active = false;
};
FilterView filter_view(const GridModel& grid, const ActionFilter& filter, double min_share = 0.005);

// ---- Accessibility -----------------------------------------------------------------------------------------

// One description per cell for screen readers (gui.md §2.6 "Accessibility"), e.g.
// "AKs: Bet 18 62.0%, Check 38.0%, 3.5 combos", "QQ: not in range", "AA: blocked by the board",
// "AQo: EV 24.60, 11.2 combos". 169 entries, empty when the grid is empty.
std::vector<std::string> cell_descriptions(const GridModel& grid);

// ---- Heat legend (gui.md §2.13 "Value heat maps", C6 §3) ---------------------------------------------------

// The heat scale build_grid() uses for a value mode (EV: diverging around the seat's range EV; Equity:
// around 50%; EQR: around 1; Range: sequential 0..1). Not a value mode: a Range scale.
HeatScale value_scale(const gs::api::NodeView& node, const GridOptions& options);

struct HeatLegend {
  std::vector<Rgb> stops;      // kLegendStops colours, low to high
  std::string low, mid, high;  // formatted ends and (diverging) centre; mid is empty for sequential
  std::string description;     // "Scale from 12.40 to 48.10"
};
inline constexpr int kLegendStops = 9;
// Labels in the mode's own units: EV through `format` (chips / % pot / bb of `pot`), Equity and EQR as
// percentages, Range as weights.
HeatLegend heat_legend(const HeatScale& scale, ViewMode mode, const NumberFormat& format, double pot);

}  // namespace gs::app
