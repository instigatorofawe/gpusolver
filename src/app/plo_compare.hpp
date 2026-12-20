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
  // The compiled query filter (plo_filter_text(...).text), in the exact solve's suits. The blueprint side gets it
  // (and the custom groups' expressions) through plo_query_in_suits: suits named in PL2 parts ("Ah***") are carried
  // to the blueprint's suits, so both sides select the same hands under a non-identity link suit map.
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

// `filter` (the filter grammar, pl6.md §3.4) with every suit named in its PL2 parts (the whole text when it is one
// PL2 expression, else the `{...}` terms) replaced by perm[suit] (c = 0, d = 1, h = 2, s = 3). Suit variables,
// macros ("$ds"), ranking names, group keys and quoted names are kept: they do not name suits. `variant`: the hand
// space's ("plo4"). The identity, an empty text or a text check_hand_filter refuses come back unchanged.
std::string plo_filter_in_suits(const std::string& filter, const std::array<uint8_t, 4>& perm,
                                const std::string& variant = "plo4");
// q with its filter and custom groups' expressions in other suits (plo_filter_in_suits); chain and `within` kept
// (group keys do not name suits).
PloCompareQuery plo_query_in_suits(const PloCompareQuery& q, const std::array<uint8_t, 4>& perm,
                                   const std::string& variant = "plo4");

// The query of one side: the top level of q.chain within q.within at `path` for solution seat `seat` (-1 = actor),
// with strategy and EV.
gs::api::HandTableQuery plo_compare_hand_query(const std::string& path, int seat, const PloCompareQuery& q);

// Both pages of a comparison.
struct PloComparePages {
  gs::api::Status status;  // the first failure of either side
  gs::api::HandTablePage before, after;
};

// Runs the two queries: `before` (the blueprint) at before_path for solution seat before_seat, `after` (the exact
// solve) at after_path for after_seat. q is in the exact solve's suits; `after_to_before_suits` (the inverse of the
// link's suit map) carries its filter to the blueprint's suits for the before side. Any thread.
PloComparePages fetch_plo_compare(const gs::api::Solution& before, const std::string& before_path, int before_seat,
                                  const gs::api::Solution& after, const std::string& after_path, int after_seat,
                                  const PloCompareQuery& q,
                                  const std::array<uint8_t, 4>& after_to_before_suits = {0, 1, 2, 3});

// The blueprint seat of each row of `shape` (the exact solve's node in its two-seat form, rows [OOP, IP]): the
// blueprint seat (index in `blueprint_spot_json`'s seats) whose id is the link's seat_ids[row], else the exact
// seat's id. Without seat ids on either side (an old link, a spot without ids) the exact seat's index. A link seat id
// the blueprint does not have: kNotFound in `out`, and an empty result.
std::vector<int> plo_blueprint_seats(const gs::api::NodeView& shape, const std::vector<std::string>& link_seat_ids,
                                     const std::string& blueprint_spot_json, gs::api::Status& out);

// A range-level node for a side whose navigate fails at `path` (a blueprint that serves hand tables but not node
// views there, as every PLO4 blueprint postflop): `shape`'s header (the other side's node, in the two-seat form)
// with `path`, its seats with Seat::index = seats[row] (the solution's own seat numbers, plo_blueprint_seats; empty
// = shape's), live_seats = those; action_freq from the actor's totals, seat_combos and, only when every seat's
// page has them, seat_ev / seat_equity from each seat's totals (one query_hands per seat over the whole range: no
// filter, no `within`, as navigate's node); flags.abstracted and values_estimated set. Status kept from the queries.
gs::api::NodeView plo_range_node(const gs::api::Solution& sol, const std::string& path,
                                 const gs::api::NodeView& shape, const std::vector<int>& seats = {});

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
  // "14 groups · Blueprint → Exact"; when a side's page was cut at kPloCompareRowLimit, "1,234 of 9,876 groups (the
  // first 5,000 by reach of each side) · ..." (truncated()).
  std::string heading() const;
  // A side has more rows than its page holds: a row the other side's page lacks is then left out (it may be
  // there, past the cut), and the heading says so.
  bool truncated() const { return truncated_; }
  uint64_t total_groups() const { return total_groups_; }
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
  bool truncated_ = false;
  uint64_t total_groups_ = 0;
  HeatScale freq_scale_, ev_scale_;
};

}  // namespace gs::app
