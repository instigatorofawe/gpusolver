// C3' app core (U15): Strategy+React computation (gui.md §6.3 U15, ui_layout_plan.md §4).
//
// For each action `a` of the acting seat whose child node is an opponent decision, computes the opponent's
// response frequency distribution conditioned on each of hero's 1,326 combos with exact card removal
// (O(1326) per opponent reaction via inclusion-exclusion matchups()). Microseconds per node; toolkit-free.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "app/format.hpp"
#include "app/palette.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

struct ReactActionInfo {
  int react_action = 0;      // opponent's engine action index
  std::string label;         // formatted label ("Raise to 54 (100%)", "Call", "Fold")
  std::string short_label;   // compact label ("R54", "Call", "Fold")
  Rgb color;                 // opponent action colour
  double aggregate_prob = 0; // range-level opponent reaction probability (card-removal weighted)
};

struct ReactBranch {
  int hero_action = 0;
  bool has_react = false;                 // true iff child is an opponent decision with valid strategy & reach
  int opponent = -1;                      // opponent seat index at the child node
  std::vector<ReactActionInfo> reactions; // display order (band_order)
  // Per reaction (same order as `reactions`), 1326 floats: P(opp takes reaction r | hero holds combo c & takes a).
  std::vector<std::vector<float>> combo_prob;
  // Per combo c (1326): total compatible opponent reach mass (for matchup-weighted class averaging).
  std::vector<double> combo_mass;
  std::string summary;                    // e.g. "opp R54 12% · Call 54% · Fold 34%"
};

struct ReactData {
  int actor = -1;
  std::vector<ReactBranch> branches;  // indexed by hero's engine action index (0..actions.size()-1)
  bool empty() const {
    for (const auto& b : branches)
      if (b.has_react) return false;
    return true;
  }
};

// Computes Strategy+React from the parent decision node `node` and its child snapshots `children`
// (indexed by engine action index; entries may be null or non-decision nodes).
ReactData compute_strategy_react(const gs::api::NodeView& node,
                                 const std::vector<std::shared_ptr<const gs::api::NodeView>>& children,
                                 const ActionPalette& palette, BandOrder band_order, const NumberFormat& format);

}  // namespace gs::app
