// C3' app core: class aggregation and range summaries over a node's 1326 arrays (gui.md D6, §2.6;
// semantics docs/design/nodeview.md, C5). Microseconds per node, so a view or filter change never waits for
// the solver. Port of the SwiftUI app's SuiteCore/HandMath.swift.
//
// Weights (C5): strategy mixes and frequencies weight combos by reach alone; value aggregates (EV, equity,
// EQR, per-action EV) weight combo c of seat s by reach[s][c] x matchups[s][c], where matchups is the
// opponent's reach over the combos compatible with c and the board. When the NodeView carries no
// `matchups`, they are computed here (inclusion-exclusion, O(1326)).
#pragma once

#include <optional>
#include <vector>

#include "app/cards.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// Row `row` of a rows x 1326 array, or nullptr when the array does not hold that row.
const float* hand_row(const gs::api::FloatVec& v, int row);
bool present_at(const gs::api::NodeView& n, int seat, int combo);

// matchups[c] = sum of the opponent's reach over combos sharing no card with c (0 for board-blocked c).
std::vector<double> matchups(const float* opponent_reach, CardMask board);

// One of the 169 cells, aggregated over its combos.
struct ClassAggregate {
  int cls = 0;
  int live_combos = 0;            // combos not blocked by the board (0 = fully blocked: hatched)
  int present_combos = 0;         // combos in range with non-zero reach
  double combos = 0;              // weighted combos at the node (sum of reach)
  double weight = 0;              // 0..1: combos / initial weight of the live combos (or / live_combos)
  std::vector<double> mix;        // actor only: reach-weighted strategy per action (engine order)
  std::vector<double> action_ev;  // actor only, with action values
  std::optional<double> ev, equity, eqr;
  bool blocked() const { return live_combos == 0; }
  bool in_range() const { return present_combos > 0 && combos > 0; }
};

// 169 aggregates (grid order) for `seat`. `initial_weights` (1326, e.g. the root reach) makes `weight`
// relative to the starting range.
std::vector<ClassAggregate> class_grid(const gs::api::NodeView& n, int seat,
                                       const std::vector<float>* initial_weights = nullptr);

// Range-level numbers of one seat at a node (C5 §4-5); equal to the engine's NodeView aggregates.
struct RangeSummary {
  double combos = 0;
  std::optional<double> ev, equity, eqr;
  std::vector<double> action_freq, action_combos, action_ev;  // actor only (engine order)
};
// `mask` (1326 bytes, non-zero = keep) restricts the summary (v0.2 filters); nullptr = all.
RangeSummary range_summary(const gs::api::NodeView& n, int seat, const std::vector<uint8_t>* mask = nullptr);

// Combo detail of one class (gui.md §2.6): one row per combo, plus the class aggregate.
struct ComboRow {
  enum class State : uint8_t { kPresent, kNotInRange, kBoardBlocked };
  int combo = 0;
  State state = State::kNotInRange;
  int blocker = -1;  // kBoardBlocked: the board card
  double reach = 0;
  std::vector<double> strategy, action_ev;  // actor only
  std::optional<double> ev, equity, eqr;
};
struct ClassDetail {
  int cls = 0, seat = 0;
  std::vector<ComboRow> rows;
  ClassAggregate aggregate;
};
ClassDetail class_detail(const gs::api::NodeView& n, int seat, int cls);

}  // namespace gs::app
