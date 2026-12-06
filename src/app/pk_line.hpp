// C3' app core, PokerUI port (S1 components): data of the LineView (Pio's tree strip, gui.md §2.5 "Line
// view") and the Sparkline (exploitability trace, §2.3) components. Port of the SwiftUI app's PokerUI
// LineView.swift and SparklineGeometry (git show b845c16:apps/mac/Packages/SuiteKit/Sources/PokerUI/...).
#pragma once

#include <string>
#include <vector>

#include "app/format.hpp"
#include "app/palette.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// ---- LineView ------------------------------------------------------------------------------------------

// Action label in the chosen units (View ▸ Units): "Bet 18" / "Bet 33%" / "Bet 9 bb"; "Raise to 54" /
// "Raise to 98%"; check, call and fold unchanged. Bets are % of the pot before, raises % after calling.
std::string unit_action_label(const gs::api::Action& a, const NumberFormat& format, double pot);

struct LineEntry {
  int action = 0;          // engine index (what action-clicked reports)
  std::string label;       // "Bet 18"
  std::string freq_text;   // "52.1%" (range frequency at that node, D16), "" when unknown
  float freq = 0;
  Rgb color;               // the action's palette colour (a thin swatch)
  bool taken = false;      // the action taken on this line ('>' in gui.md's sketch)
};

struct LineBox {
  enum class Kind : uint8_t { kDecision, kChance, kTerminal };
  Kind kind = Kind::kDecision;
  std::string path;         // the node's canonical path ("-" = root)
  std::string title;        // "OOP 55" (actor and pot before acting) / "TURN" / "RIVER" / "SHOWDOWN"
  std::vector<LineEntry> entries;  // decision boxes, display order
  std::string card;         // chance boxes: the dealt card "8♦" (display suit), "" when not dealt yet
  int card_index = -1;      // that card (cards.hpp numbering), -1 when not dealt yet
  bool isomorphic = false;  // the card was solved through another one ("~", gui.md §2.5)
  std::string description;  // "OOP 55: Check 61%, Bet 18 27% (taken)"; chance: "Turn 8♦, solved as 8♣"
  bool current = false;     // the last box (the node shown)
};

// The boxes of a line (NavResult::line, root .. current node). `resolved_path` is the solved instance of
// the current node (NodeView::resolved_path): a dealt card whose token differs there was solved through an
// isomorphic card. Actions are shown in band order, coloured by `palette`.
std::vector<LineBox> line_boxes(const gs::api::NodeHeaderVec& line, const gs::api::SeatVec& seats,
                                const std::string& resolved_path, const ActionPalette& palette,
                                BandOrder order, const NumberFormat& format);

// ---- Sparkline -------------------------------------------------------------------------------------------

struct Point {
  double x = 0, y = 0;
};
// Points of a series in the unit square (x 0..1 left to right, y 0..1 bottom to top). Log y when `log_scale`
// and every value is positive (exploitability spans decades). Empty input -> empty output.
std::vector<Point> sparkline_points(const std::vector<double>& xs, const std::vector<double>& ys, bool log_scale);

struct SparklinePath {
  // SVG path commands in a view_width x 100 viewbox (y down), for a Slint Path element. A Path keeps the
  // viewbox's aspect ratio, so view_width = 100 x the component's width / height.
  std::string commands;
  double view_width = 100;
  double last_x = -1, last_y = -1;   // the last point in the viewbox (a dot), -1 = none
  double target_y = -1;              // the target line in the viewbox, -1 = none (outside the range)
  std::string description;           // "Trend, latest 0.512"
};
// The series and an optional reference line (the accuracy target) on one scale, as the Swift Sparkline.
// `aspect` = the component's width / height.
SparklinePath sparkline_path(const std::vector<double>& xs, const std::vector<double>& ys, bool log_scale,
                             const double* target = nullptr, double aspect = 1.0);

}  // namespace gs::app
