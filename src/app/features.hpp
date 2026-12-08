// C3' app core: single availability switch per unbuilt UI feature (gui.md §2.12, user decision 2026-12-07).
//
// Unbuilt features are hidden from menus, dialogs, tabs and shortcuts rather than shown disabled. Each later
// package (U5, U6, U8, U9, U10, U11, U15, and v0.3 packages) makes its UI visible by flipping its feature's
// `available` entry to `true` in kFeatureSpecs below (one place, grouped by package to avoid merge conflicts).
// No item is deleted from the command catalog or layouts.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace gs::app {

enum class Feature : uint8_t {
  kAlways = 0,
  // U5: Library, Full saves, Favorites
  kSaveFull,
  kFavorites,
  kLibraryWindow,
  // U6: Full range editor
  kRangePresets,
  kRangeArithmetic,
  kRangeSuits,
  kRangeHandOrders,
  kRangeSwap,
  // U8: Double grid and adaptive layout
  kDoubleGrid,
  kAdaptiveLayout,
  // U9: Tree editor
  kTreeEditor,
  // U10: Runouts and line frequency overlay
  kRunouts,
  kLineFreqOverlay,
  // U11: Node locking
  kNodeLocking,
  // U15: Browser extras
  kEqrView,
  kCompareView,
  kStrategyReact,
  kRealFrequency,
  kWeightModes,
  kGridImageExport,
  kCopyNodeTable,
  // v0.3 and later
  kSmallSaves,
  kBlockersView,
  kSubtreeSolve,
  kRoundStrategies,
  kConsole,
  kJobQueue,
  kTemplateChooser,
  kVerticalBrowsingCtrl,
  kCount,
};

struct FeatureSpec {
  Feature feature;
  std::string_view id;
  std::string_view owner;
  bool available;
};

// Single switch table: flip `available` to true when the owning package lands.
inline constexpr std::array<FeatureSpec, size_t(Feature::kCount)> kFeatureSpecs = {{
    {Feature::kAlways, "always", "v0.1", true},

    // U5: Library, Full saves, Favorites
    {Feature::kSaveFull, "u5.save_full", "U5", false},
    {Feature::kFavorites, "u5.favorites", "U5", false},
    {Feature::kLibraryWindow, "u5.library", "U5", false},

    // U6: Full range editor
    {Feature::kRangePresets, "u6.range_presets", "U6", false},
    {Feature::kRangeArithmetic, "u6.range_arithmetic", "U6", false},
    {Feature::kRangeSuits, "u6.range_suits", "U6", false},
    {Feature::kRangeHandOrders, "u6.range_hand_orders", "U6", false},
    {Feature::kRangeSwap, "u6.range_swap", "U6", false},

    // U8: Double grid and adaptive layout
    {Feature::kDoubleGrid, "u8.double_grid", "U8", false},
    {Feature::kAdaptiveLayout, "u8.adaptive_layout", "U8", false},

    // U9: Tree editor
    {Feature::kTreeEditor, "u9.tree_editor", "U9", false},

    // U10: Runouts and line frequency overlay
    {Feature::kRunouts, "u10.runouts", "U10", false},
    {Feature::kLineFreqOverlay, "u10.line_freq_overlay", "U10", false},

    // U11: Node locking
    {Feature::kNodeLocking, "u11.node_locking", "U11", false},

    // U15: Browser extras
    {Feature::kEqrView, "u15.eqr_view", "U15", false},
    {Feature::kCompareView, "u15.compare_view", "U15", false},
    {Feature::kStrategyReact, "u15.strategy_react", "U15", false},
    {Feature::kRealFrequency, "u15.real_frequency", "U15", false},
    {Feature::kWeightModes, "u15.weight_modes", "U15", false},
    {Feature::kGridImageExport, "u15.grid_image_export", "U15", false},
    {Feature::kCopyNodeTable, "u15.copy_node_table", "U15", false},

    // v0.3 and later
    {Feature::kSmallSaves, "v03.small_saves", "v0.3", false},
    {Feature::kBlockersView, "v03.blockers_view", "v0.3", false},
    {Feature::kSubtreeSolve, "v03.subtree_solve", "v0.3", false},
    {Feature::kRoundStrategies, "v03.round_strategies", "v0.3", false},
    {Feature::kConsole, "v03.console", "v0.3", false},
    {Feature::kJobQueue, "v03.job_queue", "v0.3", false},
    {Feature::kTemplateChooser, "v03.template_chooser", "v0.3", false},
    {Feature::kVerticalBrowsingCtrl, "v03.vertical_browsing_ctrl", "v0.3", false},
}};

namespace detail {
constexpr bool feature_specs_aligned() {
  for (size_t i = 0; i < kFeatureSpecs.size(); ++i)
    if (size_t(kFeatureSpecs[i].feature) != i) return false;
  return true;
}
static_assert(feature_specs_aligned(), "kFeatureSpecs must match Feature enum order");

inline std::array<int8_t, size_t(Feature::kCount)>& feature_overrides() {
  static std::array<int8_t, size_t(Feature::kCount)> overrides{};  // 0 = default, 1 = on, -1 = off
  return overrides;
}
}  // namespace detail

inline std::span<const FeatureSpec> feature_specs() { return kFeatureSpecs; }

inline const FeatureSpec& feature_spec(Feature f) {
  const size_t i = size_t(f);
  return i < kFeatureSpecs.size() ? kFeatureSpecs[i] : kFeatureSpecs[0];
}

inline bool feature_available(Feature f) {
  const size_t i = size_t(f);
  if (i >= kFeatureSpecs.size()) return false;
  const int8_t ov = detail::feature_overrides()[i];
  if (ov != 0) return ov > 0;
  return kFeatureSpecs[i].available;
}

// RAII override for tests that verify flipping a feature switch reveals its UI items.
class ScopedFeatureOverride {
 public:
  ScopedFeatureOverride(Feature f, bool available) : f_(f) {
    if (size_t(f_) < kFeatureSpecs.size()) {
      prev_ = detail::feature_overrides()[size_t(f_)];
      detail::feature_overrides()[size_t(f_)] = available ? 1 : -1;
    }
  }
  ~ScopedFeatureOverride() {
    if (size_t(f_) < kFeatureSpecs.size()) detail::feature_overrides()[size_t(f_)] = prev_;
  }
  ScopedFeatureOverride(const ScopedFeatureOverride&) = delete;
  ScopedFeatureOverride& operator=(const ScopedFeatureOverride&) = delete;

 private:
  Feature f_;
  int8_t prev_ = 0;
};

}  // namespace gs::app
