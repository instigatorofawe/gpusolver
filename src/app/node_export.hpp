// C3' app core, U7: File ▸ Export ▸ Node as CSV… (⇧⌘E; docs/design/ui_u7.md §1.1). One row per (seat, combo)
// in range at the node: the seat, the combo, its hand class, reach, matchups, the actor's per-action strategy
// and EV, the combo's EV, equity and EQR, its made category and draw row, and whether the hand filter keeps
// it. A header of '#' lines names the node path, the iterations and the EV units. Toolkit-free.
#pragma once

#include <string>

#include "app/filter_set.hpp"
#include "app/format.hpp"
#include "app/grid_model.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

std::string node_csv(const gs::api::NodeView& node, const HandFilter* filter, const NumberFormat& format);
// Rows the CSV has below its header lines (the present combos of every seat).
int node_csv_rows(const gs::api::NodeView& node);

// Edit ▸ Copy Node Table (gui.md §2.12, §6.3 U15): tab-separated per-class summary table for the shown seat
// (hand class, combos, weight, per-action frequency, EV, equity, EQR) with a header row.
std::string node_table_tsv(const gs::api::NodeView& node, const GridOptions& options);

}  // namespace gs::app
