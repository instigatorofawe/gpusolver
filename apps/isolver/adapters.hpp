// Adapters between the C3' app core (src/app, toolkit-free) and Slint (C10' component inputs).
// UI thread only. The models are kept and updated in place, so a 10 Hz grid update while solving changes
// rows (set_row_data) rather than replacing models, and Slint re-evaluates only the changed bindings.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "app.h"  // generated from ui/app.slint
#include "app/browser_model.hpp"
#include "app/commands.hpp"
#include "app/grid_model.hpp"

namespace isolver {

slint::Color to_slint(const gs::app::Rgb& c);
slint::SharedString to_ss(const std::string& s);

// Strategy grid + action summary models for one StrategyGrid / ActionSummary pair.
class GridAdapter {
 public:
  GridAdapter();
  // Returns the number of cell / band rows written (for the frame probe's update-cost readout).
  size_t apply(const gs::app::GridModel& g);
  std::shared_ptr<slint::VectorModel<GridCellData>> cells;
  std::shared_ptr<slint::VectorModel<GridBandData>> bands;
  std::shared_ptr<slint::VectorModel<ActionChipData>> actions;
  std::shared_ptr<slint::VectorModel<GridBandData>> mix;

 private:
  std::vector<GridBandData> band_buf_;
};

// The command catalog as per-menu, per-section MenuEntry models (MenuBar in spot_window.slint).
struct MenuModels {
  using Section = std::shared_ptr<slint::Model<MenuEntry>>;
  using Menu = std::shared_ptr<slint::VectorModel<Section>>;
  Menu file, edit, view, navigate, tree, solver, help;
};
MenuModels make_menu_models();

// Rows of the shortcuts table: Menu | Command | Shortcut (platform glyphs), filtered by a substring.
std::shared_ptr<slint::Model<std::shared_ptr<slint::Model<slint::StandardListViewItem>>>> shortcut_rows(
    const std::string& filter, int sort_column, bool ascending);

// Rows of the action table (Action | Freq | Combos | EV) from the grid model's chips.
std::shared_ptr<slint::Model<std::shared_ptr<slint::Model<slint::StandardListViewItem>>>> action_rows(
    const gs::app::GridModel& g);

// Combo detail of class `cls` for the grid's seat.
void combo_detail(const gs::api::NodeView& node, const gs::app::GridModel& g,
                  const gs::app::ActionPalette& palette, int cls, std::string& title,
                  std::shared_ptr<slint::Model<ComboRowData>>& rows,
                  std::shared_ptr<slint::Model<slint::SharedString>>& columns);

}  // namespace isolver
