// C3' app core, U7: the Range Explorer (the Browser's right column, first tab; docs/design/ui_u7.md §1.1): the
// node's ranges split into groups of rows (made hands, draws, equity buckets, EV buckets, custom groups), each
// row a bar per seat with its combos (or its share of the range), the acting seat's bar split by action.
// Clicking rows builds the hand filter (filter_set.hpp). Toolkit-free display model the Slint
// RangeExplorerPanel only draws; microseconds per node (one pass over seats x 1326 combos), on the UI thread.
//
// Counts follow the reference product (user decision Q3, final): under a filter every group counts the hands
// that pass the whole filter, the clicked row's own group included, so rows outside the selection read 0.0c
// and the other groups show the selection's composition (not faceted). Row visibility comes from the
// unfiltered range: a row that is empty for every seat is left out, and a row that only the filter empties
// stays at 0.0c so the list does not jump. An action selection (the action boxes) weights the acting seat's
// combos by the selected actions' frequency and leaves the other seats' side blank.
//
// Seats come from the NodeView (a row has one cell per seat); the made / draw groups need the node's
// categories (kCategories) and are left out without them (no board: preflop later); the bucket groups need
// the per-combo equity / EV.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "app/filter_set.hpp"
#include "app/format.hpp"
#include "app/palette.hpp"
#include "app/pk_grid.hpp"
#include "app/size_group.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// Settings ▸ Data presentation ▸ Range Explorer (Settings::Data::explorer, schema 5), and the header's
// full bars / c-% boxes.
struct ExplorerSettings {
  bool show_eq = true, show_ev = true;
  std::vector<double> eq_edges{25, 50, 75};       // percent, ascending; rows printed high -> low
  std::vector<double> ev_edges{25, 50, 75, 100};  // percent of the node's pot, ascending
  CustomGroups custom;                            // NLHE Customize… ("Name; expression" lines)
  CustomGroups plo_custom = default_plo_custom_groups();  // PL7c: per-family PLO custom groups (plo_ui.md §6.1)
  bool full_bars = false, percent = false;
  bool operator==(const ExplorerSettings&) const = default;
};
// "25, 50, 75" -> {25, 50, 75} (sorted, duplicates dropped); nullopt when an item is not a number in 0..1000.
std::optional<std::vector<double>> parse_edges(std::string_view text);
std::string edges_text(const std::vector<double>& edges);  // {25, 50, 75} -> "25, 50, 75"

struct ExplorerSegment {  // one action's part of the acting seat's bar, fractions of the bar
  int action = 0;         // engine index
  float x0 = 0, x1 = 0;
  Rgb color;
  bool operator==(const ExplorerSegment&) const = default;
};
struct ExplorerCell {
  double combos = 0;  // weighted combos counted (reach x pass x action weight)
  double share = 0;   // of the seat's counted range, 0..1
  std::string text;   // "6.0c" or "15.4%" (c / %); "" when blank
  float bar = 0;      // track length 0..1
  bool blank = false;  // an action selection blanks the seats that do not act
  bool split = false;  // the acting seat: `segments` colour the bar; else the bar is grey
  std::vector<ExplorerSegment> segments;
  bool operator==(const ExplorerCell&) const = default;
};
struct ExplorerRow {
  std::string id;     // the pick id ("made:top_pair", "eq:75-", "custom:TRASH"; filter_set.hpp RowPick)
  std::string label;  // "Top pair", "Equity 75+", "TRASH"
  std::string tip;    // "top_pair: click to select, right-click to exclude"
  int pick = 0;       // 0 none, 1 selected (green outline), 2 negated (red outline)
  std::vector<ExplorerCell> seats;  // node seat order
  bool operator==(const ExplorerRow&) const = default;
};
struct ExplorerGroup {
  std::string id, title;  // "made" / "Made hands", "draw", "eq", "ev", "custom"
  std::vector<ExplorerRow> rows;
  bool operator==(const ExplorerGroup&) const = default;
};
struct RangeExplorer {
  std::vector<ExplorerGroup> groups;
  std::vector<std::string> seat_names;  // "OOP", "IP" (the node's roles)
  int actor = -1;
  bool weighted = false;                // an action selection weights the actor's rows
  bool filtered = false;                // a hand filter is active
  std::vector<std::string> footer;      // per seat: "34.1c (12.0%)", or "-" without a filter
  // The footer line: with two seats "OOP: 3.0c (0.8%)   Filtered   IP: 9.0c (1.9%)" (the label stays without a
  // filter, the amounts read "-"); with another seat count "Filtered   S0: …   S1: …   S2: …".
  std::string footer_line;
  std::string empty_text;               // "No node" / "No hands at this node"
  size_t row_count() const;
  bool operator==(const RangeExplorer&) const = default;
};

struct ExplorerInput {
  const HandFilter* filter = nullptr;               // the active hand filter (nullptr = none)
  const FilterSet* state = nullptr;                 // its picks (outlines)
  const std::vector<double>* action_weights = nullptr;  // the actor's per-combo selection weight (1326)
  ExplorerSettings settings;
  ActionPalette palette;
  BandOrder band_order = BandOrder::kAggressiveFirst;
  SizeGrouping size_grouping = SizeGrouping::kAll;
  std::vector<double> bucket_edges = default_bucket_edges();
};
RangeExplorer range_explorer(const gs::api::NodeView* node, const ExplorerInput& in);

// The combos of one explorer row for `seat` (1326 bytes, 1 = in the row), e.g. the hovered row's preview;
// empty for an unknown id.
std::vector<uint8_t> explorer_row_mask(const gs::api::NodeView& node, int seat, std::string_view row_id,
                                       const CustomGroups& custom);

// ---- PL7c: PLO Range Explorer (`plo/1` categories, Flags, Equity/EV, per-family Custom groups) -------------

// Convert app-core CustomGroups to gs::api::CustomHandGroupVec for HandTableQuery::custom_groups.
gs::api::CustomHandGroupVec to_api_custom_groups(const CustomGroups& groups);

// Convert a PLO Range Explorer row id ("made:top_set", "draw:wrap", "flag:nuts", "eq:75-", "custom:AAxx", ...)
// into a PLO filter expression accepted by query_hands (used for hovered-row DistributionGraph markers).
std::string plo_explorer_row_filter(std::string_view row_id, const CustomGroups& custom,
                                    const std::string& variant = "plo4");

// Per-seat HandTablePage results powering the PLO Range Explorer.
struct PloExplorerData {
  std::vector<gs::api::HandTablePage> made;
  std::vector<gs::api::HandTablePage> draw;
  std::vector<gs::api::HandTablePage> flag;
  std::vector<gs::api::HandTablePage> pair;
  std::vector<gs::api::HandTablePage> suits;
  std::vector<gs::api::HandTablePage> eq;
  std::vector<gs::api::HandTablePage> ev;
  std::vector<gs::api::HandTablePage> custom;
  // Unfiltered base pages (optional; when present, keeps rows from the unfiltered range visible at 0 under filter).
  std::vector<gs::api::HandTablePage> base_made;
  std::vector<gs::api::HandTablePage> base_draw;
  std::vector<gs::api::HandTablePage> base_flag;
  std::vector<gs::api::HandTablePage> base_pair;
  std::vector<gs::api::HandTablePage> base_suits;
  std::vector<gs::api::HandTablePage> base_eq;
  std::vector<gs::api::HandTablePage> base_ev;
  std::vector<double> seat_total_reach;  // unfiltered reach per seat (for filtered footer %)
};

struct PloExplorerInput {
  const FilterSet* state = nullptr;
  bool filtered = false;
  bool using_last_valid = false;
  ActionFilter action_filter;
  ExplorerSettings settings;
  ActionPalette palette;
  BandOrder band_order = BandOrder::kAggressiveFirst;
  SizeGrouping size_grouping = SizeGrouping::kAll;
  std::vector<double> bucket_edges = default_bucket_edges();
};

// Build the PLO Range Explorer display model from query_hands pages (never loops over 1326 combos).
RangeExplorer plo_range_explorer(const gs::api::NodeView* node, const PloExplorerData& data,
                                 const PloExplorerInput& in);

struct PloExplorerQuerySpec {
  enum class Group : uint8_t { kMade, kDraw, kFlag, kPair, kSuits, kEq, kEv, kCustom };
  Group group = Group::kMade;
  int seat = 0;
  bool base = false;  // true = unfiltered base query for row visibility & totals
  gs::api::HandTableQuery query;
};

// Build the list of query_hands requests needed to populate PloExplorerData for `node`.
std::vector<PloExplorerQuerySpec> plo_explorer_queries(const gs::api::NodeView& node, const std::string& filter_text,
                                                       const ExplorerSettings& settings, uint64_t epoch = 0);

// Synchronous helper (for tests and non-async callers): executes plo_explorer_queries against `sol`.
PloExplorerData query_plo_explorer(const gs::api::Solution& sol, const gs::api::NodeView& node,
                                   const std::string& filter_text, const ExplorerSettings& settings,
                                   uint64_t epoch = 0);

}  // namespace gs::app
