// PL7b (docs/design/plo_ui.md §7.4): Slint Model binding for gs::app::HandTableModel.
//
// Virtualized, flat slint::Model<PloTableRowData> over PloBrowserState::table(). Applies incremental
// notifications from HandTableModel::take_changes() directly to Slint (row_changed / row_added /
// row_removed / reset), formatting rows on demand as ListView reads visible indices.
#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "app.h"
#include "app/grid_model.hpp"
#include "app/pk_grid.hpp"
#include "app/plo_browser.hpp"

namespace isolver {

class PloHandTableSlintModel final : public slint::Model<PloTableRowData> {
 public:
  PloHandTableSlintModel() = default;

  void attach(gs::app::PloBrowserState* state) {
    state_ = state;
    this->notify_reset();
  }
  void set_display_state(const gs::app::GridOptions& options, const gs::app::ActionFilter& action_filter,
                         const std::string& pinned_key);

  // Drain HandTableModel::take_changes() and emit incremental Slint notifications.
  void apply_changes();
  // Notify Slint that every currently-visible row's rendering changed (e.g. appearance / pin / action filter).
  void notify_all_changed();

  size_t row_count() const override;
  std::optional<PloTableRowData> row_data(size_t i) const override;

 private:
  gs::app::PloBrowserState* state_ = nullptr;
  gs::app::GridOptions options_;
  gs::app::ActionFilter action_filter_;
  std::string pinned_key_;
};

}  // namespace isolver
