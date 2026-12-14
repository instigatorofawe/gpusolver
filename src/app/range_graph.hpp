// C3' app core, U7: the graph in the Browser's middle column (docs/design/ui_u7.md §1.1): per shown seat and
// metric, the seat's range as a sorted-value curve (x = the combo's position in the seat's range, 0-100 %;
// y = its equity in %, or its EV in % of the node's pot), every combo a round marker on the line. Weights are
// the matchup weights reach x matchups (C5), so the area under an Equity curve is the seat's range equity.
//
// Markers carry the selection, the curves never re-sort: with no selection every combo has a marker (a thick
// dotted line); a hand filter draws the curve thin and marks only the passing combos on every seat; an action
// selection sizes the acting seat's markers by the combo's frequency of the selected actions (the other seats'
// curves thin); a hovered explorer row marks its combos in the highlight colour. Hovering the grid or the
// graph changes nothing. Toolkit-free; the Slint DistributionGraph only draws the paths and texts.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "app/format.hpp"
#include "app/grid_model.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// Settings ▸ Data presentation ▸ Graph (Settings::Data::graph, schema 5): the side boxes.
struct GraphSettings {
  std::vector<int> hidden_seats;  // seat indices whose "show" box is off
  bool equity = true, ev = false;
  bool operator==(const GraphSettings&) const = default;
};

struct GraphTick {
  std::string label;
  float at = 0;  // 0..1 along the axis (x: left to right; y: bottom to top)
  bool operator==(const GraphTick&) const = default;
};
struct GraphSeries {
  int seat = 0;
  bool ev = false;
  int tone = 0;         // the series colour: seat x 2 + (EV ? 1 : 0) (DataColors.series, light / dark tone)
  std::string line;     // SVG commands of the whole curve in the viewbox
  bool thin = false;    // a selection is active: a thin line, the markers carry the selection
  std::string marks;    // filled circles
  std::string hover;    // the hovered explorer row's combos (DataColors.highlight)
  int mark_count = 0, hover_count = 0;  // combos marked (before thinning overlapping circles)
  // The points in data units (x 0-100, y in % / % of the pot), ascending, and their weights (shares of the
  // seat's range summing to 1): the tests' handle.
  std::vector<double> xs, ys, ws;
  std::vector<int> combos;          // per point: the combo (set_graph_hover's handle)
  std::vector<double> mark_radius;  // per point: 0 = no marker (tests)
  bool operator==(const GraphSeries&) const = default;
};
struct GraphLegendLine {
  std::string text;  // "IP EQ: 45.42", "IP EV: 88.31" (EV in the current units)
  int tone = 0;
  std::string tip;   // "IP (BTN): 172.4 combos · EQR 95%"
  bool operator==(const GraphLegendLine&) const = default;
};
struct GraphSeatBox {
  std::string name;  // "OOP"
  int seat = 0;
  bool on = true;
  bool operator==(const GraphSeatBox&) const = default;
};
struct RangeGraph {
  double view_width = 160, view_height = 100;  // the paths' viewbox (view_width = 100 x the plot's aspect)
  float pad_x = 0, pad_y = 0;                  // the plot area's inset in the viewbox, fractions (ticks use it)
  std::vector<GraphSeries> series;             // legend order: in-position seat first, EQ before EV
  std::vector<GraphLegendLine> legend;
  std::vector<GraphTick> x_ticks, y_ticks;
  double y_max = 100;
  std::vector<GraphSeatBox> seats;
  bool equity = true, ev = false;
  std::string note;         // "No equity at this node", "No values yet: Refresh (⇧⌘R)"
  std::string description;  // one line for screen readers
  double pad = 0, hover_radius = 0;  // viewbox units: the plot's inset, a hover marker's radius
  bool operator==(const RangeGraph&) const = default;
};

struct GraphInput {
  GraphSettings settings;
  NumberFormat format;
  float plot_width = 300, plot_height = 180;  // logical px of the plot (ticks every 10 or 25, label density)
  const std::vector<std::vector<uint8_t>>* filter = nullptr;  // per seat: the hand filter's mask (active)
  const std::vector<double>* action_weights = nullptr;        // the acting seat's selection weights
  const std::vector<std::vector<uint8_t>>* hover = nullptr;   // per seat: the hovered row (∧ the filter)
  std::string refresh_shortcut = "⇧⌘R";
};
RangeGraph range_graph(const gs::api::NodeView* node, const GraphInput& in);
// Re-marks the hovered explorer row on a graph range_graph() made (`hover` as GraphInput::hover; nullptr =
// none): the hover preview without recomputing the curves, for the same node, filter and plot.
void set_graph_hover(RangeGraph& g, const std::vector<std::vector<uint8_t>>* hover);

// G5: the value of the grid's seat in a value view: "OOP Equity: 50.14", "OOP EV: 96.69" (current units),
// Range "172.4 combos · 14.66 %" (the seat's combos and their share of the combos the board leaves); "" in the
// strategy views or without the value.
std::string value_readout(const gs::api::NodeView* node, ViewMode mode, int seat, const NumberFormat& f);

// ---- PL7c: PLO DistributionGraph (`eqq:256` quantiles and hovered-group markers; plo_ui.md §4.8, §7.2) ------

struct PloGraphData {
  std::vector<gs::api::HandTablePage> eqq;           // per seat: unfiltered group_by=["eqq:256"]
  std::vector<gs::api::HandTablePage> eqq_filtered;  // optional per seat: filtered group_by=["eqq:256"]
  std::vector<gs::api::HandTablePage> eqq_hover;     // optional per seat: hovered group/row group_by=["eqq:256"]
};

gs::api::HandTableQuery plo_graph_query(const std::string& path, int seat, const std::string& filter,
                                        uint64_t epoch = 0, uint32_t bins = 256);

PloGraphData query_plo_graph(const gs::api::Solution& sol, const gs::api::NodeView& node,
                             const std::string& filter_text, const std::string& hover_filter = {},
                             uint64_t epoch = 0, uint32_t bins = 256);

RangeGraph plo_range_graph(const gs::api::NodeView* node, const PloGraphData& data, const GraphInput& in);

// PLO value readout: uses "hands" instead of "combos" (plo_ui.md D-9).
std::string plo_value_readout(const gs::api::NodeView* node, ViewMode mode, int seat, const NumberFormat& f);

}  // namespace gs::app
