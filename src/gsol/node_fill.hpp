// C5 value fields of a NodeView from E2's ValueEvaluator, shared by the live HU backend (session::HuBackend)
// and loaded gs.sol/1 solutions (E7b: a loaded solution answers per-node values like a stopped solve, not only
// the root as in v0.1).
#pragma once

#include <array>
#include <cstdint>
#include <functional>

#include "gpusolver/api/types.hpp"
#include "gpusolver/node_values.hpp"
#include "gpusolver/solver.hpp"
#include "nav/navigator.hpp"

namespace gs::solfile {

// Fills the C5 value fields of `v` (ev, equity, action_ev, seat_ev, seat_equity, action_ev_avg, matchups;
// values_iteration / values_stale) for the solved instance `at` (fields: api::Fields bits). Per-hand data goes
// to the 1326 order in display suits: display combo d reads the solver's combo permute_suit(d, suit_perm).
// With allow_stale false, `run_pass` runs first when values are missing or stale; with allow_stale true and no
// pass yet the EV fields stay empty (nodeview.md §6). Equity and matchups need no pass (current reach).
void fill_node_values(Solver& solver, ValueEvaluator& values, NodeRef at, uint32_t fields, bool allow_stale,
                      api::NodeView& v, const std::array<uint8_t, 4>& suit_perm, const std::function<void()>& run_pass);

// nav::ValueSource over fill_node_values (plus EQR where EV and equity were filled).
class EvaluatorValueSource final : public nav::ValueSource {
 public:
  EvaluatorValueSource(Solver& solver, ValueEvaluator& values, std::function<void()> run_pass)
      : solver_(solver), values_(values), run_pass_(std::move(run_pass)) {}
  uint32_t values_iteration() const override { return values_.has_values() ? values_.values_iteration() : 0; }
  bool values(NodeRef, nav::InstanceValues&) override { return false; }
  bool fill(NodeRef at, const std::array<uint8_t, 4>& perm, const api::NodeQuery& q, api::NodeView& v) override;

 private:
  Solver& solver_;
  ValueEvaluator& values_;
  std::function<void()> run_pass_;
};

}  // namespace gs::solfile
