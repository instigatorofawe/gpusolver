// C3' app core, PL7e-3 (docs/design/pl7e.md §4): Compare with Blueprint for K-card hand spaces (PLO).
//
// Compare Nodes builds its grids from 1,326 per-combo arrays, which PLO node views do not carry. For a PLO exact
// solve linked to its PLO4 blueprint, both sides answer gs::api::query_hands with the same chain, `within` and
// filter (the exact window's hand view), and PloCompareModel joins the rows of the chain's top level by group key:
// Hand · %Rng (before / after) · per action freq before -> after with the change in points · EV before / after /
// change. The change columns use the diverging heat of CompareMode::kEvDiff; the default order is the largest
// absolute strategy shift first (the meaning of CompareMode::kStrategyDiff, per group row). The range-level summary
// (seat and action deltas) stays CompareNodesModel's.
//
// Toolkit-free; pure C++ over gs::api and src/app. fetch_plo_compare runs the two queries (any thread: it only
// reads the solutions); the model is a plain value owned by one thread.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "app/format.hpp"
#include "app/palette.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// Why Compare Nodes (analysis.compare_nodes) is off in a PLO document: its only source is the snapshot taken before
// node locks apply, and no PLO engine has node locks (pl7e.md §4).
inline constexpr const char* kPloCompareNodesReason =
    "Compare Nodes compares a node before and after node locks; this engine does not support node locks.";

// Compare with Blueprint (analysis.compare_blueprint) applies to a window with an exact link; for a K-card hand
// space also only when the solution serves hand tables.
inline bool plo_compare_blueprint_applies(bool has_exact_link, bool omaha, bool hand_tables) {
  return has_exact_link && (!omaha || hand_tables);
}

// What both sides answer: the exact window's hand view (chain, drill-down scope, compiled filter, custom groups).
struct PloCompareQuery {
  std::vector<std::string> chain{"made", "draw", "hand"};  // the top level (chain[0]) is compared
  std::string within;  // the hand view's root_within ("" = the whole node)
  // The compiled query filter (plo_filter_text(...).text), sent to both sides as is. Group keys and suit-free PL2
  // parts ("AA**", "$ds") mean the same hands on both sides; a part naming suited cards ("Ah***") is read in each
  // side's own suits, so under a non-identity link suit map the two sides select different hands (a known limit:
  // the filter grammar has no suit translation yet).
  std::string filter;
  gs::api::CustomHandGroupVec custom_groups;
  bool operator==(const PloCompareQuery& o) const {
    if (chain != o.chain || within != o.within || filter != o.filter ||
        custom_groups.size() != o.custom_groups.size())
      return false;
    for (size_t i = 0; i < custom_groups.size(); ++i)
      if (custom_groups[i].name != o.custom_groups[i].name || custom_groups[i].expr != o.custom_groups[i].expr)
        return false;
    return true;
  }
};

// The rows of one side, at most this many (the top level of a chain; one query_hands page).
inline constexpr uint32_t kPloCompareRowLimit = 5000;

// The query of one side: the top level of q.chain within q.within at `path` for solution seat `seat` (-1 = actor),
// with strategy and EV.
gs::api::HandTableQuery plo_compare_hand_query(const std::string& path, int seat, const PloCompareQuery& q);

// Both pages of a comparison.
struct PloComparePages {
  gs::api::Status status;  // the first failure of either side
  gs::api::HandTablePage before, after;
};

// Runs the two queries: `before` (the blueprint) at before_path for solution seat before_seat, `after` (the exact
// solve) at after_path for after_seat. Any thread.
PloComparePages fetch_plo_compare(const gs::api::Solution& before, const std::string& before_path, int before_seat,
                                  const gs::api::Solution& after, const std::string& after_path, int after_seat,
                                  const PloCompareQuery& q);

// A range-level node for a side whose navigate fails at `path` (a blueprint that serves hand tables but not node
// views there): `shape`'s header, seats and live seats (the other side's node, in the same two-seat form) with
// `path`; action_freq from the actor's totals, seat_ev / seat_equity / seat_combos from each seat's totals (one
// query_hands per seat with q's filter); flags.abstracted and values_estimated set. Status kept from the queries.
gs::api::NodeView plo_range_node(const gs::api::Solution& sol, const std::string& path,
                                 const gs::api::NodeView& shape, const PloCompareQuery& q);

// One action column (the union of both sides' actions, joined by token; the before side's order first).
struct PloCompareColumn {
  std::string token;
  std::string label;  // sized_action_label
  Rgb color, ink;
  int before_action = -1, after_action = -1;  // the action's index on each side (-1: that side has no such action)
};

// One before -> after value with its change.
struct PloCompareCell {
  std::string before, after;  // "45%" / "1.25 bb"; "–" when that side has no value
  std::string delta;          // "+15.0" points (actions) or "+0.40 bb" (EV); "–" when either side is missing
  double delta_value = 0;     // after − before: points for actions, chips for EV
  bool has_delta = false;
  Rgb heat, ink;  // the diverging heat of delta_value (has_delta only)
};

struct PloCompareRow {
  std::string key;    // the join key (the before side's row key when both have it)
  std::string label;  // "Top set"
  bool in_before = false, in_after = false;
  std::string range_before, range_after;  // %Rng of each side ("12.3%"; "–" when absent)
  double range_before_value = 0, range_after_value = 0;
  std::vector<PloCompareCell> actions;  // per column()
  PloCompareCell ev;
  double shift = 0;  // the largest absolute frequency change (0..1)
  std::string shift_text;  // "15%"
};

class PloCompareModel {
 public:
  // The blueprint's caption (the hand view's wording for buckets).
  static constexpr const char* kBlueprintCaption = "The blueprint's hands in a bucket share a strategy (≈)";

  PloCompareModel() = default;

  // before / after: the range-level nodes (for actions, pot and flags; as CompareNodesModel gets them).
  // `before_to_after_suits`: blueprint suit -> exact suit (ExactLink::suit_map); leaf rows ("hand" level) of the
  // after side are carried back to the blueprint's suits before the join.
  void set_pages(const gs::api::NodeView& before, const gs::api::NodeView& after, const PloComparePages& pages,
                 std::string before_label = "Blueprint", std::string after_label = "Exact",
                 const std::array<uint8_t, 4>& before_to_after_suits = {0, 1, 2, 3});
  void clear();
  bool valid() const { return valid_; }
  const gs::api::Status& status() const { return status_; }

  void set_appearance(const ActionPalette& palette, BandOrder band_order, const NumberFormat& format);

  // Sort keys: "shift" (default, descending), "label", "range" (the after side's %Rng), "ev" (the EV change),
  // "freq:<column>" (that action's change). Sorting the active key again flips the direction.
  void sort_by(const std::string& key);
  void set_sort(const std::string& key, bool descending);
  const std::string& sort_key() const { return sort_key_; }
  bool sort_descending() const { return sort_desc_; }

  const std::vector<PloCompareColumn>& columns() const { return columns_; }
  const std::vector<PloCompareRow>& rows() const { return rows_; }
  const std::string& before_label() const { return before_label_; }
  const std::string& after_label() const { return after_label_; }
  // The blueprint caption when the before side is bucketed, else "".
  std::string caption() const;
  // "Made hands · 14 groups" style heading of the table.
  std::string heading() const;
  // The diverging scales of the change columns (CompareMode::kEvDiff's kind, symmetric around 0).
  const HeatScale& freq_scale() const { return freq_scale_; }
  const HeatScale& ev_scale() const { return ev_scale_; }
  // The rows as TSV (Copy): header line, then one line per row.
  std::string tsv() const;

 private:
  void rebuild();
  void resort();

  bool valid_ = false;
  gs::api::Status status_;
  gs::api::NodeView before_, after_;
  PloComparePages pages_;
  std::array<uint8_t, 4> suits_{0, 1, 2, 3};
  std::string before_label_ = "Blueprint", after_label_ = "Exact";
  ActionPalette palette_;
  BandOrder band_order_ = BandOrder::kAggressiveFirst;
  NumberFormat format_;
  std::string sort_key_ = "shift";
  bool sort_desc_ = true;
  std::vector<PloCompareColumn> columns_;
  std::vector<PloCompareRow> rows_;
  HeatScale freq_scale_, ev_scale_;
};

}  // namespace gs::app
