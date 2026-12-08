// C3' app core, U8: adaptive browser layouts (gui.md §2.10, §6.3 U8; ui_layout_plan.md §3.7, §4):
//
//  * BrowserLayoutMode: Auto / Large / Small (Settings ▸ Appearance ▸ Browser layout and View ▸ Layout);
//  * ActiveBrowserLayout: resolved layout (Large vs Small) given the setting and the window size
//    (below 1,280 x 800 logical px Auto picks Small);
//  * BrowserSplits: splitter fractions for Large (single-grid, double-grid, middle vertical) and Small
//    (Grid tab, Double-Grid tab, Explorer tab), with clamping, drag arithmetic and UiStateStore persistence;
//  * compact short labels for Small layout's data-selection bar.
//
// Toolkit-free; UI thread only.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace gs::app {

class UiStateStore;

enum class BrowserLayoutMode : uint8_t { kAuto = 0, kLarge = 1, kSmall = 2 };
enum class ActiveBrowserLayout : uint8_t { kLarge = 0, kSmall = 1 };

// Threshold below which BrowserLayoutMode::kAuto switches to the compact Small layout (gui.md §2.10).
inline constexpr float kAutoSmallWidth = 1280.0f;
inline constexpr float kAutoSmallHeight = 800.0f;

// Resolves the active layout from the user's preference and the window's logical dimensions.
// Non-positive dimensions (before the window is laid out) resolve Auto to kLarge.
ActiveBrowserLayout resolve_browser_layout(BrowserLayoutMode mode, float window_width, float window_height);

// Persisted splitter fractions (each in [0, 1]) across layouts and grid modes.
struct BrowserSplits {
  // Large layout: horizontal column divider positions (fraction of inner width).
  // Single grid: Grid 0..0.47, Middle 0.47..0.74, Right 0.74..1.00 (matches L2 defaults).
  double large_split1 = 0.47;
  double large_split2 = 0.74;
  // Double grid: wider left column for two side-by-side grids (Grids 56%, Middle 22%, Right 22%).
  double large_double_split1 = 0.56;
  double large_double_split2 = 0.78;
  // Large layout middle column vertical divider between Graph (top) and Combo Tiles (bottom).
  double large_mid_vsplit = 0.45;
  // Small layout Grid tab: horizontal divider between Grid(s) (left) and Action Summary + Detail (right).
  double small_grid_split = 0.56;
  double small_double_grid_split = 0.62;
  // Small layout Explorer tab: horizontal divider between Graph + Suits (left) and Range Explorer | Combos (right).
  double small_explorer_split = 0.45;

  bool operator==(const BrowserSplits&) const = default;
};

// UiStateStore splitter keys.
inline constexpr const char* kSplitLarge1 = "browser.large.split1";
inline constexpr const char* kSplitLarge2 = "browser.large.split2";
inline constexpr const char* kSplitLargeDouble1 = "browser.large.double.split1";
inline constexpr const char* kSplitLargeDouble2 = "browser.large.double.split2";
inline constexpr const char* kSplitLargeMidV = "browser.large.mid_vsplit";
inline constexpr const char* kSplitSmallGrid = "browser.small.grid_split";
inline constexpr const char* kSplitSmallDoubleGrid = "browser.small.double.grid_split";
inline constexpr const char* kSplitSmallExplorer = "browser.small.explorer_split";

// Clamps Large-layout horizontal dividers to keep every column usable.
void clamp_large_splits(double& s1, double& s2, bool double_grid);
double drag_large_split1(double start_s1, double s2, double delta_frac, bool double_grid);
double drag_large_split2(double s1, double start_s2, double delta_frac, bool double_grid);
double clamp_mid_vsplit(double v);
double clamp_small_grid_split(double s, bool double_grid);
double clamp_small_explorer_split(double s);

// Reads and writes all browser splitter fractions through UiStateStore (clamping malformed values).
BrowserSplits load_browser_splits(const UiStateStore& store);
void save_browser_splits(UiStateStore& store, const BrowserSplits& splits);

// Compact short label for a data button in the Small layout's top strip (full name stays in tooltip).
std::string compact_data_label(std::string_view title);

}  // namespace gs::app
