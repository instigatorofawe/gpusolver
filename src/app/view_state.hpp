// C3' app core: the browser's view state (gui.md §5.1 `ViewState`): tab, view mode, grid selection, units and
// (U7) the hand filter (FilterSet: "picks=made:top_pair,!draw:no_draw", "expr=<typed>", "suits=2,0"; the values
// percent-encoded; empty parts are left out).
// Encoded as a compact query string, the form .ispot documents store in `ui.view`
// ("tab=browser&mode=strategy&grid=actor&units=chips"). The grid selection is `actor`, `all` or a seat
// index, never "OOP"/"IP". Unknown keys are kept verbatim so a newer app's state survives a round trip.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/filter_set.hpp"
#include "app/format.hpp"
#include "app/grid_model.hpp"
#include "app/size_group.hpp"

namespace gs::app {

enum class Tab : uint8_t { kTree, kBrowser };

struct GridSelection {
  enum class Kind : uint8_t { kActor, kAll, kSeat };
  Kind kind = Kind::kActor;
  int seat = 0;  // kSeat
  bool operator==(const GridSelection&) const = default;
  // The seat to show at a node whose actor is `actor` (-1 at chance / terminal: seat 0); kAll shows the
  // actor in the single-grid layout.
  int resolve(int actor) const { return kind == Kind::kSeat ? seat : actor >= 0 ? actor : 0; }
};

struct ViewState {
  Tab tab = Tab::kTree;
  ViewMode mode = ViewMode::kStrategy;
  GridSelection grid;
  Units units = Units::kChips;
  FilterSet filter;  // U7: the Range Explorer's picks, a typed expression and the suit rows
  std::vector<std::pair<std::string, std::string>> extra;  // unknown keys, in order
  bool line_freq_overlay = false;  // U10: View ▸ Line Frequency Overlay
  bool runout_strip = false;       // U10: View ▸ Runout Strip
  bool double_grid = false;        // U8: View ▸ Double Grid (⌥⌘G): two grids side by side, one data selection
  bool is_double_grid() const { return double_grid || grid.kind == GridSelection::Kind::kAll; }
  SizeGrouping size_grouping = SizeGrouping::kAll;  // U15: All / Bucket / Simple
  bool operator==(const ViewState&) const = default;

  std::string encode() const;
  // Lenient: unknown values fall back to the defaults, unknown keys go to `extra`.
  static ViewState decode(std::string_view query);
};

std::string_view mode_name(
    ViewMode m);  // "strategy", "strategy_ev", "ev", "equity", "eqr", "range", "compare_ev", "strategy_react"
std::optional<ViewMode> mode_from_name(std::string_view s);

}  // namespace gs::app
