// Default SolveBackend::hand_row implementation (TR1, docs/design/trainer.md §7.1).
// Slices a single hold'em combo (0..1325) from node(); backends override for O(1) lookup without
// building 1,326-wide NodeView arrays.
#include "session/solve_backend.hpp"

#include <cstddef>

namespace gs::session {

api::HandRow SolveBackend::hand_row(const std::string& path, int32_t combo, bool want_values) {
  api::HandRow out;
  out.path = path;
  out.combo = combo;
  if (combo < 0 || combo >= api::kNumCombos) {
    out.status = {api::Code::kInvalidArgument, "combo out of range (expected 0..1325)", path};
    return out;
  }

  api::NodeQuery q;
  q.path = path;
  q.fields = api::kStrategy | api::kReach | (want_values ? (api::kValues | api::kActionValues) : 0u);
  q.epoch = 0;
  q.allow_stale_values = true;
  q.with_line = false;

  const api::NodeView nv = node(q);
  if (!nv.status.ok()) {
    out.status = nv.status;
    return out;
  }
  out.path = nv.header.path;
  if (nv.header.kind != api::NodeKind::kDecision) {
    out.status = {api::Code::kInvalidArgument, "not a decision node", nv.header.path};
    return out;
  }

  const int32_t actor = nv.header.actor;
  out.actor = actor;
  out.actions = nv.header.actions;
  out.values_estimated = nv.values_estimated;

  const size_t n_act = out.actions.size();
  const size_t c = size_t(combo);
  const size_t n_combos = size_t(api::kNumCombos);

  out.probs.assign(n_act, 0.0f);
  if (nv.strategy.size() >= n_act * n_combos) {
    for (size_t a = 0; a < n_act; ++a) out.probs[a] = nv.strategy[a * n_combos + c];
  }

  if (actor >= 0) {
    const size_t seat_idx = size_t(actor) * n_combos + c;
    if (seat_idx < nv.present.size()) out.present = nv.present[seat_idx] != 0;
    if (seat_idx < nv.reach.size()) out.reach = nv.reach[seat_idx];
    if (seat_idx < nv.ev.size()) {
      out.ev = nv.ev[seat_idx];
      out.has_ev = true;
      if (seat_idx < nv.ev_se.size()) out.ev_se = nv.ev_se[seat_idx];
    }
  }

  if (n_act > 0 && nv.action_ev.size() >= n_act * n_combos) {
    out.action_ev.resize(n_act, 0.0f);
    for (size_t a = 0; a < n_act; ++a) out.action_ev[a] = nv.action_ev[a * n_combos + c];
    out.has_action_ev = true;
    if (nv.action_ev_se.size() >= n_act * n_combos) {
      out.action_ev_se.resize(n_act, 0.0f);
      for (size_t a = 0; a < n_act; ++a) out.action_ev_se[a] = nv.action_ev_se[a * n_combos + c];
    }
  }

  if (c < nv.bucket.size()) {
    out.bucket = nv.bucket[c] == 0xFFFFu ? -1 : int32_t(nv.bucket[c]);
  }
  return out;
}

}  // namespace gs::session
