// C3' app core, PokerUI port (S1 components): data of the Sparkline component (exploitability trace,
// gui.md §2.3). Port of the SwiftUI app's PokerUI SparklineGeometry (git show
// b845c16:apps/mac/Packages/SuiteKit/Sources/PokerUI/...). The LineView component's data is the app core's
// one line model, gs::app::LineBox (line_view.hpp: build_line, BrowserModel::line_boxes).
#pragma once

#include <string>
#include <vector>

namespace gs::app {

// ---- Sparkline -------------------------------------------------------------------------------------------

struct SparkPoint {
  double x = 0, y = 0;
};
// Points of a series in the unit square (x 0..1 left to right, y 0..1 bottom to top). Log y when `log_scale`
// and every value is positive (exploitability spans decades). Empty input -> empty output.
std::vector<SparkPoint> sparkline_points(const std::vector<double>& xs, const std::vector<double>& ys,
                                         bool log_scale);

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
