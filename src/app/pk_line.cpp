#include "app/pk_line.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace gs::app {

std::vector<SparkPoint> sparkline_points(const std::vector<double>& xs, const std::vector<double>& ys,
                                         bool log_scale) {
  const size_t n = std::min(xs.size(), ys.size());
  std::vector<SparkPoint> out;
  if (n == 0) return out;
  const bool use_log = log_scale && std::all_of(ys.begin(), ys.begin() + std::ptrdiff_t(n), [](double y) { return y > 0; });
  std::vector<double> ty(n);
  for (size_t i = 0; i < n; ++i) ty[i] = use_log ? std::log10(ys[i]) : ys[i];
  const auto [x0, x1] = std::minmax_element(xs.begin(), xs.begin() + std::ptrdiff_t(n));
  const auto [y0, y1] = std::minmax_element(ty.begin(), ty.end());
  out.reserve(n);
  for (size_t i = 0; i < n; ++i)
    out.push_back({*x1 > *x0 ? (xs[i] - *x0) / (*x1 - *x0) : 0.5, *y1 > *y0 ? (ty[i] - *y0) / (*y1 - *y0) : 0.5});
  return out;
}

SparklinePath sparkline_path(const std::vector<double>& xs, const std::vector<double>& ys, bool log_scale,
                             const double* target, double aspect) {
  SparklinePath p;
  p.view_width = 100.0 * (aspect > 0.01 ? aspect : 1.0);
  const size_t n = std::min(xs.size(), ys.size());
  if (n == 0) {
    p.description = "No data";
    return p;
  }
  std::vector<double> sx(xs.begin(), xs.begin() + std::ptrdiff_t(n)), sy(ys.begin(), ys.begin() + std::ptrdiff_t(n));
  if (target) {  // one scale for the series and the target line
    sx.push_back(sx.back());
    sy.push_back(*target);
  }
  const std::vector<SparkPoint> pts = sparkline_points(sx, sy, log_scale);
  const double w = p.view_width;
  auto vx = [w](double x) { return x * w; };
  auto vy = [](double y) { return (1.0 - y) * 98.0 + 1.0; };  // 1 px of air at the top and bottom
  char buf[64];
  for (size_t i = 0; i < n; ++i) {
    std::snprintf(buf, sizeof buf, "%s%.2f %.2f ", i == 0 ? "M " : "L ", vx(pts[i].x), vy(pts[i].y));
    p.commands += buf;
  }
  if (n == 1) {  // a single point: a short flat stroke so the path is not empty
    std::snprintf(buf, sizeof buf, "L %.2f %.2f ", vx(pts[0].x) + 0.5, vy(pts[0].y));
    p.commands += buf;
  }
  if (!p.commands.empty()) p.commands.pop_back();
  p.last_x = vx(pts[n - 1].x);
  p.last_y = vy(pts[n - 1].y);
  if (target) p.target_y = vy(pts.back().y);
  std::snprintf(buf, sizeof buf, "%.3g", ys[n - 1]);
  p.description = std::string("Trend, latest ") + buf;
  return p;
}

}  // namespace gs::app
