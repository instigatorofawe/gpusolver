// C3' app core (U15): action size grouping (All / Bucket / Simple; gui.md §2.13, §6.3, gui_presentation.md §2).
// Groups bet/raise actions by pot-fraction bucket or into a single aggressive group for cleaner study views
// (Strategy grid, action boxes, combo tiles, Range Explorer bars) without changing the underlying tree.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/format.hpp"
#include "app/palette.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

enum class SizeGrouping : uint8_t { kAll, kBucket, kSimple };

std::string_view size_grouping_name(SizeGrouping g);  // "all", "bucket", "simple"
std::optional<SizeGrouping> size_grouping_from_name(std::string_view s);

// Default pot-fraction edges separating Small / Medium / Large / Overbet (gui_presentation.md §2).
inline std::vector<double> default_bucket_edges() { return {0.40, 0.80, 1.25}; }

// One display group of engine actions (in band order).
struct ActionGroup {
  int id = 0;                 // representative engine action index (first member)
  std::string label;          // action box label ("Bet 18 (32.7%)", "Bet Small", "Bet")
  std::string short_label;    // compact label for grid numbers and combo tiles ("Bet 18", "B Sm", "Bet")
  Rgb color;                  // display colour
  std::vector<int> actions;   // member engine action indices (non-empty)
};

// Classify a single action against `bucket_edges` (3 ascending pot fractions: small/med, med/large, large/overbet).
gs::api::SizeBucket classify_size_bucket(const gs::api::Action& a,
                                         const std::vector<double>& bucket_edges = {0.40, 0.80, 1.25});

// Build display action groups from the node's engine actions in `band_order`.
std::vector<ActionGroup> group_actions(const gs::api::ActionVec& actions, const ActionPalette& palette,
                                       BandOrder band_order, SizeGrouping grouping, const NumberFormat& format,
                                       const std::vector<double>& bucket_edges = {0.40, 0.80, 1.25});

}  // namespace gs::app
