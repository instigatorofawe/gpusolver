#include "app/browser_layout.hpp"

#include <algorithm>
#include <cmath>

#include "app/ui_state.hpp"

namespace gs::app {

namespace {

constexpr double kMinLargeGridSingle = 0.25;
constexpr double kMinLargeGridDouble = 0.36;
constexpr double kMinLargeMid = 0.18;
constexpr double kMinLargeRight = 0.18;
constexpr double kMinMidV = 0.22;
constexpr double kMaxMidV = 0.78;
constexpr double kMinSmallGridSingle = 0.35;
constexpr double kMinSmallGridDouble = 0.44;
constexpr double kMaxSmallGrid = 0.78;
constexpr double kMinSmallExplorer = 0.25;
constexpr double kMaxSmallExplorer = 0.75;

double finite_or(double v, double fallback) { return std::isfinite(v) ? v : fallback; }

}  // namespace

ActiveBrowserLayout resolve_browser_layout(BrowserLayoutMode mode, float window_width, float window_height) {
  if (mode == BrowserLayoutMode::kLarge) return ActiveBrowserLayout::kLarge;
  if (mode == BrowserLayoutMode::kSmall) return ActiveBrowserLayout::kSmall;
  if (window_width <= 0.0f || window_height <= 0.0f) return ActiveBrowserLayout::kLarge;
  return (window_width < kAutoSmallWidth || window_height < kAutoSmallHeight) ? ActiveBrowserLayout::kSmall
                                                                              : ActiveBrowserLayout::kLarge;
}

void clamp_large_splits(double& s1, double& s2, bool double_grid) {
  const BrowserSplits def;
  const double min_grid = double_grid ? kMinLargeGridDouble : kMinLargeGridSingle;
  s1 = finite_or(s1, double_grid ? def.large_double_split1 : def.large_split1);
  s2 = finite_or(s2, double_grid ? def.large_double_split2 : def.large_split2);
  s2 = std::clamp(s2, min_grid + kMinLargeMid, 1.0 - kMinLargeRight);
  s1 = std::clamp(s1, min_grid, s2 - kMinLargeMid);
}

double drag_large_split1(double start_s1, double s2, double delta_frac, bool double_grid) {
  const double min_grid = double_grid ? kMinLargeGridDouble : kMinLargeGridSingle;
  const double hi = std::max(min_grid, s2 - kMinLargeMid);
  return std::clamp(finite_or(start_s1 + delta_frac, start_s1), min_grid, hi);
}

double drag_large_split2(double s1, double start_s2, double delta_frac, bool double_grid) {
  const double min_grid = double_grid ? kMinLargeGridDouble : kMinLargeGridSingle;
  const double lo = std::max(min_grid + kMinLargeMid, s1 + kMinLargeMid);
  const double hi = std::max(lo, 1.0 - kMinLargeRight);
  return std::clamp(finite_or(start_s2 + delta_frac, start_s2), lo, hi);
}

double clamp_mid_vsplit(double v) {
  const BrowserSplits def;
  return std::clamp(finite_or(v, def.large_mid_vsplit), kMinMidV, kMaxMidV);
}

double clamp_small_grid_split(double s, bool double_grid) {
  const BrowserSplits def;
  const double lo = double_grid ? kMinSmallGridDouble : kMinSmallGridSingle;
  return std::clamp(finite_or(s, double_grid ? def.small_double_grid_split : def.small_grid_split), lo, kMaxSmallGrid);
}

double clamp_small_explorer_split(double s) {
  const BrowserSplits def;
  return std::clamp(finite_or(s, def.small_explorer_split), kMinSmallExplorer, kMaxSmallExplorer);
}

BrowserSplits load_browser_splits(const UiStateStore& store) {
  BrowserSplits s;
  s.large_split1 = store.split(kSplitLarge1, s.large_split1);
  s.large_split2 = store.split(kSplitLarge2, s.large_split2);
  clamp_large_splits(s.large_split1, s.large_split2, false);

  s.large_double_split1 = store.split(kSplitLargeDouble1, s.large_double_split1);
  s.large_double_split2 = store.split(kSplitLargeDouble2, s.large_double_split2);
  clamp_large_splits(s.large_double_split1, s.large_double_split2, true);

  s.large_mid_vsplit = clamp_mid_vsplit(store.split(kSplitLargeMidV, s.large_mid_vsplit));
  s.small_grid_split = clamp_small_grid_split(store.split(kSplitSmallGrid, s.small_grid_split), false);
  s.small_double_grid_split =
      clamp_small_grid_split(store.split(kSplitSmallDoubleGrid, s.small_double_grid_split), true);
  s.small_explorer_split = clamp_small_explorer_split(store.split(kSplitSmallExplorer, s.small_explorer_split));
  return s;
}

void save_browser_splits(UiStateStore& store, const BrowserSplits& in) {
  BrowserSplits s = in;
  clamp_large_splits(s.large_split1, s.large_split2, false);
  clamp_large_splits(s.large_double_split1, s.large_double_split2, true);
  s.large_mid_vsplit = clamp_mid_vsplit(s.large_mid_vsplit);
  s.small_grid_split = clamp_small_grid_split(s.small_grid_split, false);
  s.small_double_grid_split = clamp_small_grid_split(s.small_double_grid_split, true);
  s.small_explorer_split = clamp_small_explorer_split(s.small_explorer_split);

  store.set_split(kSplitLarge1, s.large_split1);
  store.set_split(kSplitLarge2, s.large_split2);
  store.set_split(kSplitLargeDouble1, s.large_double_split1);
  store.set_split(kSplitLargeDouble2, s.large_double_split2);
  store.set_split(kSplitLargeMidV, s.large_mid_vsplit);
  store.set_split(kSplitSmallGrid, s.small_grid_split);
  store.set_split(kSplitSmallDoubleGrid, s.small_double_grid_split);
  store.set_split(kSplitSmallExplorer, s.small_explorer_split);
}

std::string compact_data_label(std::string_view title) {
  if (title == "Strategy") return "Strat";
  if (title == "Strategy+EV") return "S+EV";
  if (title == "Range") return "Rng";
  if (title == "Compare") return "Cmp";
  if (title == "Blockers") return "Blk";
  return std::string(title);
}

}  // namespace gs::app
