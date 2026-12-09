// C3' app core: class aggregation and range summaries over a node's 1326 arrays (gui.md D6, §2.6;
// semantics docs/design/nodeview.md, C5). Microseconds per node, so a view or filter change never waits for
// the solver. Port of the SwiftUI app's SuiteCore/HandMath.swift.
//
// Weights (C5): strategy mixes and frequencies weight combos by reach alone; value aggregates (EV, equity,
// EQR, per-action EV) weight combo c of seat s by reach[s][c] x matchups[s][c], where matchups is the
// opponent's reach over the combos compatible with c and the board. When the NodeView carries no
// `matchups`, they are computed here (inclusion-exclusion, O(1326)).
//
// Standard errors (MC19, gui_contracts.md §4.17): when the NodeView carries ev_se / action_ev_se, an
// aggregate's error is the same weighted mean of its combos' errors. The combos' errors are correlated (one
// estimate serves them all), so this is an upper bound of the aggregate's error (a standard deviation of a
// weighted mean is at most the weighted mean of the standard deviations), never an understatement. A combo
// without an estimate (infinite error) makes its aggregate's error infinite.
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
  int present_combos = 0;         // combos in range with non-zero reach (and passing the mask, if any)
  int filtered_combos = 0;        // U7: combos in range that the mask filters out
  double combos = 0;              // weighted combos at the node (sum of reach)
  double weight = 0;              // 0..1: combos / initial weight of the live combos (or / live_combos)
  std::vector<double> mix;        // actor only: reach-weighted strategy per action (engine order)
  // Actor only, with action values: the value-weighted EV of the combos that play the action (weights x
  // strategy); an action the class never plays, of all its combos (weights alone).
  std::vector<double> action_ev;
  std::optional<double> ev, equity, eqr;
  std::optional<double> ev_se;       // with `ev`, when the node serves ev_se
  std::vector<double> action_ev_se;  // with `action_ev`, when the node serves action_ev_se
  bool blocked() const { return live_combos == 0; }
  bool in_range() const { return present_combos > 0 && combos > 0; }
};

// 169 aggregates (grid order) for `seat`. `initial_weights` (1326, e.g. the root reach) makes `weight`
// relative to the starting range. `mask` (U7: 1326 bytes, non-zero = keep; the hand filter) aggregates only the
// combos that pass; the others count in `filtered_combos`. `real_freq` (U15: View ▸ Frequencies ▸ Real) weights
// the strategy mix by reach x matchups (card removal) instead of reach alone.
std::vector<ClassAggregate> class_grid(const gs::api::NodeView& n, int seat,
                                       const std::vector<float>* initial_weights = nullptr,
                                       const std::vector<uint8_t>* mask = nullptr,
                                       bool real_freq = false);

// U15 Compare view: per-class matchup-weighted EV(action_a) - EV(action_b) across all present passing combos
// in each class (not conditioned on which action the combo currently plays).
std::vector<std::optional<double>> class_compare_ev(const gs::api::NodeView& n, int seat, int action_a, int action_b,
                                                    const std::vector<uint8_t>* mask = nullptr);

// Range-level numbers of one seat at a node (C5 §4-5); equal to the engine's NodeView aggregates.
struct RangeSummary {
  double combos = 0;
  std::optional<double> ev, equity, eqr;
  std::optional<double> ev_se;  // with `ev`, when the node serves ev_se (an upper bound, see above)
  std::vector<double> action_freq, action_freq_real, action_combos, action_ev;  // actor only (engine order)
  std::vector<double> action_ev_se;  // with `action_ev`, when the node serves action_ev_se
};
// `mask` (1326 bytes, non-zero = keep) restricts the summary (U7: the hand filter); nullptr = all. `weights`
// (1326, U7: an action selection's per-combo frequency) scale each combo's reach; nullptr = 1.
RangeSummary range_summary(const gs::api::NodeView& n, int seat, const std::vector<uint8_t>* mask = nullptr,
                           const std::vector<double>* weights = nullptr);
// U7: the actor's per-combo frequency of `actions` (engine indices): sum of the strategy rows; empty when
// `seat` does not act at the node or no action is given.
std::vector<double> action_weights(const gs::api::NodeView& n, int seat, const std::vector<int>& actions);
// U7: value weights reach x matchups of `seat` (C5): the "real" weight of a combo (plain reach when the node
// is not heads-up or the opponent's reach is missing).
std::vector<double> matchup_weights(const gs::api::NodeView& n, int seat);

// Combo detail of one class (gui.md §2.6): one row per combo, plus the class aggregate.
struct ComboRow {
  enum class State : uint8_t { kPresent, kNotInRange, kBoardBlocked };
  int combo = 0;
  State state = State::kNotInRange;
  int blocker = -1;  // kBoardBlocked: the board card
  bool filtered = false;  // U7: in range but the hand filter leaves it out (state kNotInRange)
  double reach = 0;
  std::vector<double> strategy, action_ev;  // actor only
  std::optional<double> ev, equity, eqr;
  std::optional<double> ev_se;       // MC19: with `ev`, when the node serves ev_se
  std::vector<double> action_ev_se;  // with `action_ev`, when the node serves action_ev_se
};
struct ClassDetail {
  int cls = 0, seat = 0;
  std::vector<ComboRow> rows;
  ClassAggregate aggregate;
};
// `mask` (U7, the hand filter): a present combo that fails it is kNotInRange with `filtered` set.
ClassDetail class_detail(const gs::api::NodeView& n, int seat, int cls, const std::vector<uint8_t>* mask = nullptr);

}  // namespace gs::app
