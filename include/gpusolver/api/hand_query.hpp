// gs::api: grouped and paged hand tables for K-card games (PLO package PL6; contract docs/design/plo.md §6.3,
// notes docs/design/pl6.md §2). C1 additive: std headers and types.hpp / poker.hpp only.
//
// A K-card node holds up to 211,876 (PLO4 flop) to millions of hands, so views never read dense per-hand
// arrays: they ask for rows grouped by a chain of keys, filtered and sorted engine-side, one page at a time.
// An engine that serves them fills gs::HandQueryView (gpusolver/hand_query.hpp) and calls gs::query_hands;
// this header is what the app sees.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::api {

// Bits of HandTableQuery::fields and HandTablePage::available.
enum class HandTableField : uint32_t {
  kFreq = 1,
  kEv = 2,
  kActionEv = 4,
  kEquity = 8,
  kEqr = 16,
  kBucket = 32,
  kFeatures = 64,       // PL6x (plo_ui.md §7.2): leaf made_category, draw_class, draw_flags
  kNutRank = 128,       // PL6x: leaf nut_rank (0 = the nuts)
  kStraightOuts = 256,  // PL6x: leaf straight_outs
  kBlocks = 512         // PL6x: leaf opponent range blocker share
};

// PL6x (plo_ui.md §7.2): a user-defined hand group for group keys "custom" (overlapping) and "custom1" (exclusive).
struct CustomHandGroup {
  std::string name;
  std::string expr;  // PLO filter expression (same grammar as HandTableQuery::filter)
};
using CustomHandGroupVec = std::vector<CustomHandGroup>;

// PL6x (plo_ui.md §7.2): structured hand filter specification (alternative/complement to bare `filter` string).
struct HandFilterPick {
  std::string id;
  bool negated = false;
};
using HandFilterPickVec = std::vector<HandFilterPick>;

struct HandFilterSpec {
  std::string expr;                  // PL2 or outer-grammar filter text
  HandFilterPickVec picks;           // explorer picks (OR within group, AND across groups)
  uint32_t suit_classes = 0;         // SuitClass bitmask (0 = all)
  int32_t action_filter = -1;        // -1 = none
  CustomHandGroupVec custom_groups;  // user custom groups
};

struct HandTableQuery {
  std::string path;    // node path (node_paths.md); resolved by the engine
  int32_t seat = -1;   // -1 = the node's actor; resolved by the engine
  StringVec group_by;  // outermost first; rows group by group_by[0] (or innermost of 2-key chain when flatten);
                       // empty = one row per hand. Keys: pair, high, top2, top2s, suits, iso, hand, custom,
                       // custom1, bucket, eq:<e1,e2,...>, ev:<e1,e2,...>, eqq:<n> (any node with the required
                       // data); made, draw, flag, iso_board (postflop). Unknown: kInvalidArgument at "group_by/<i>"
                       // PL7e: holds (any hand space, hold'em included): one row per card the hands hold
                       // (overlapping; key "holds:Ah", label "A♥", order = card index 4 x rank + suit; board
                       // cards give no row); only as the single key of a chain, else kInvalidArgument
  std::string within;  // a row key of an earlier page: only the hands below it ("" = top level)
  std::string filter;  // the PLO filter grammar (pl6.md §3.4; check_hand_filter); "" = all
  std::string sort_key =
      "reach";  // label | hands | combos | reach | freq:<i> | ev | action_ev:<i> | equity | eqr
  bool descending = true;
  uint32_t offset = 0, limit = 200;  // limit 1..5,000
  uint32_t fields = 0;               // HandTableField bits
  uint64_t epoch = 0;                // PL6w: cancellation epoch, as NodeQuery::epoch (0 = never cancelled)
  // PL6x additions (plo_ui.md §7.2)
  bool flatten = false;              // return the innermost level of a 2-key chain (e.g. ["made","draw"]) in one page
  CustomHandGroupVec custom_groups;  // definitions for group keys "custom" and "custom1"
  HandFilterSpec filter_spec;        // optional structured filter (used when `filter` is empty)
  // PL7e (pl7e.md §3, runout group focus): a node path whose hands `within`, `filter` / `filter_spec` (and the
  // custom groups they name) select, evaluated on that node's board and values; the rows aggregate the selected
  // hands still present at `path` (e.g. the turn's "Top set · Nut FD" hands at each river). "" = `path`. The
  // node must hold the same hand list (any node of the same solution); `seat` resolves at `path`. An engine
  // that cannot evaluate at another node: kUnsupported at "within_at"; a bad path: its navigate status.
  std::string within_at;
};

struct HandTableRow {
  std::string
      key;  // "pair:one_pair/suits:double_suited": stable within (node, seat, chain); a `within` value
  std::string label;    // display text ("Double-suited", "AxAyKxKy", "AsAhKsKh")
  uint32_t hands = 0;   // present hands in the row
  double combos = 0;    // sum of initial weights
  double reach = 0;     // sum of reach along the path
  DoubleVec freq;       // per action: reach-weighted strategy (kFreq; actor only)
  DoubleVec action_ev;  // per action: mean EV of the hands taking it, weighted by matchups x reach x strategy
  double ev = 0, equity = 0, eqr = 0;  // matchup-weighted means (nodeview.md §5); eqr = ev / (equity x pot)
  int32_t bucket = -1;                 // blueprints: the shared bucket; -1 for exact engines or mixed rows
  bool leaf = false;                   // a single hand
  uint64_t order = 0;  // PL6: natural order of the row's value (category id, rank, class id, ...)
  // PL6x additions (plo_ui.md §7.2)
  uint64_t order2 = 0;           // secondary natural order for flattened 2-key chains (lossless 64-bit)
  uint8_t made_category = 0xFF;  // kFeatures: PloMade id (0xFF = unavailable / non-leaf)
  uint8_t draw_class = 0;        // kFeatures: PloDrawClass id
  uint16_t draw_flags = 0;       // kFeatures: PloDrawFlag bits
  int32_t nut_rank = -1;         // kNutRank: distinct stronger values on board (0 = the nuts, -1 = unavailable)
  int32_t straight_outs = -1;    // kStraightOuts: unseen cards completing a straight (-1 = unavailable)
  double blocks = -1.0;          // kBlocks: share of opponent range sharing a card [0, 1] (-1 = unavailable)
  DoubleVec blocks_per_seat;     // kBlocks: per-seat opponent blocker share (for 3+ seat tooltips)
};
using HandTableRowVec = std::vector<HandTableRow>;

struct HandTablePage {
  Status status;
  uint64_t total_rows = 0;  // rows at this level (all pages)
  HandTableRowVec rows;     // [offset, offset + limit) of the sorted rows
  StringVec actions;        // the actor's actions (empty when the seat is not to act)
  HandSpace space;
  // PL6 additions
  HandTableRow totals;     // the aggregate of every hand the query selects (filter and `within` applied)
  uint32_t available = 0;  // HandTableField bits that carry data (asked for and provided by the engine)
  // PL6w (pl6.md §10.2): the iteration of the EV columns (0: the page carries no EV; at least 1 when it does,
  // also on a job built but not yet run, as NodeView's). Solution::query_hands computes a node's values when
  // asked, so they are never stale.
  uint32_t values_iteration = 0;
  // PL6x (plo_ui.md §7.2): true when rows may overlap ("flag", "custom"; PL7e "holds"), so row counts do not sum
  // to totals.
  bool overlapping = false;
};

// Parse-only check of a filter for the filter field (diagnostics on every keystroke; plo_ui.md §6.2). The
// same parser as query_hands. `whole_pl2`: the text was read as one PL2 hand expression (plo_ui.md §6.1).
// `normalized`: the text with every PL2 part normalized. Errors: kParseError, location = the byte offset as
// decimal text, the diagnostic in `diagnostics`; "nlhe" or an unknown variant: kInvalidArgument. An empty
// text is ok.
struct HandFilterCheck {
  Status status;
  bool whole_pl2 = false;
  std::string normalized;
  HandRangeDiagnosticVec diagnostics;
  uint32_t reads = 0;  // what the filter reads: 1 categories (made / draw / flag), 2 equity, 4 EV
};
HandFilterCheck check_hand_filter(const std::string& variant, const std::string& text) noexcept;

// The group keys query_hands accepts, in documentation order.
StringVec hand_group_keys() noexcept;

}  // namespace gs::api
