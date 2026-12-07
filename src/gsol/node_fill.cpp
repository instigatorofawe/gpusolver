#include "gsol/node_fill.hpp"

#include <vector>

#include "gpusolver/combos.hpp"

namespace gs::solfile {

namespace {

std::array<uint8_t, 4> inverse(const std::array<uint8_t, 4>& p) {
  std::array<uint8_t, 4> q{};
  for (uint8_t s = 0; s < 4; ++s) q[p[s]] = s;
  return q;
}

// Solver hand h -> display combo index.
std::vector<int> display_combos(const std::vector<Hole>& hands, const std::array<uint8_t, 4>& suit_perm) {
  const auto inv = inverse(suit_perm);
  std::vector<int> out(hands.size());
  for (size_t h = 0; h < hands.size(); ++h) out[h] = combo_index(permute_suit(hands[h], inv));
  return out;
}

}  // namespace

bool EvaluatorValueSource::fill(NodeRef at, const std::array<uint8_t, 4>& perm, const api::NodeQuery& q,
                                api::NodeView& v) {
  v.values_iteration = values_iteration();
  v.values_stale = v.values_iteration > 0 && v.values_iteration < solver_.iterations();
  fill_node_values(solver_, values_, at, q.fields, q.allow_stale_values, v, perm, run_pass_);
  // EQR (nodeview.md §5) where both EV and equity were filled and values are fresh (stale EV comes from the
  // last pass while equity comes from current reach, so their ratio matches neither profile).
  const double pot = double(v.header.pot);
  if (!v.values_stale && pot > 0) {
    if (!v.ev.empty() && v.ev.size() == v.equity.size()) {
      v.eqr.assign(v.ev.size(), 0.f);
      for (size_t i = 0; i < v.eqr.size(); ++i)
        v.eqr[i] = v.equity[i] > 0 ? float(v.ev[i] / (double(v.equity[i]) * pot)) : 0.f;
    }
    if (v.seat_ev.size() == 2 && v.seat_equity.size() == 2)
      for (int s = 0; s < 2; ++s)
        v.seat_eqr.push_back(v.seat_equity[size_t(s)] > 0 ? v.seat_ev[size_t(s)] / (v.seat_equity[size_t(s)] * pot)
                                                          : 0);
  }
  return true;
}

void fill_node_values(Solver& solver, ValueEvaluator& values, NodeRef at, uint32_t fields, bool allow_stale,
                      api::NodeView& v, const std::array<uint8_t, 4>& suit_perm, const std::function<void()>& run_pass) {
  bool want_values = fields & (api::kValues | api::kActionValues);
  const bool want_eq = fields & api::kEquity, want_m = fields & api::kMatchups;
  if (want_values && !allow_stale && (!values.has_values() || values.values_iteration() < solver.iterations())) {
    if (run_pass) run_pass();
    else values.value_pass();
  }
  // No pass yet (and stale values allowed): the EV vectors stay empty (nodeview.md §6). Equity and
  // matchups depend only on reach and are always current.
  if (!values.has_values()) {
    want_values = false;
    fields &= ~uint32_t(api::kValues | api::kActionValues);
  }
  if (!want_values && !want_eq && !want_m) return;
  const ActionTree& tree = solver.tree();
  const TreeNode& N = tree.node(at.node);
  const bool river = N.street == Street::kRiver;
  const uint32_t vit = values.has_values() ? values.values_iteration() : 0;
  // River instances are evaluated now from the current profile; flop / turn ones come from the last pass.
  v.values_iteration = river && want_values ? solver.iterations() : vit;
  v.values_stale = v.values_iteration > 0 && v.values_iteration < solver.iterations();
  v.values_estimated = false;
  unsigned what = (fields & api::kValues ? ValueEvaluator::kValues : 0u) |
                  (fields & api::kActionValues ? ValueEvaluator::kActionValues : 0u) |
                  (want_eq ? ValueEvaluator::kEquity : 0u);
  const size_t C = api::kNumCombos;
  if (fields & api::kValues) v.ev.assign(2 * C, 0.f);
  if (want_eq) v.equity.assign(2 * C, 0.f);
  if (want_m) v.matchups.assign(2 * C, 0.f);
  if (fields & api::kValues) v.seat_ev.assign(2, 0.0);
  if (want_eq) v.seat_equity.assign(2, 0.0);
  for (int s = 0; s < 2; ++s) {
    const bool actor = N.kind == NodeKind::kDecision && N.player == s;
    const NodeValues nv = values.node_values(at, s, actor ? what : (what & ~unsigned(ValueEvaluator::kActionValues)));
    const std::vector<int> d = display_combos(solver.hands(s), suit_perm);
    const size_t n = d.size();
    for (size_t h = 0; h < n; ++h) {
      const size_t c = size_t(s) * C + size_t(d[h]);
      if (!nv.ev.empty()) v.ev[c] = nv.ev[h];
      if (!nv.equity.empty()) v.equity[c] = nv.equity[h];
      if (want_m) v.matchups[c] = float(nv.matchups[h]);
    }
    const RangeValues rv = range_values(nv);
    if (fields & api::kValues) v.seat_ev[size_t(s)] = rv.ev;
    if (want_eq) v.seat_equity[size_t(s)] = rv.equity;
    if (actor && !nv.action_ev.empty()) {
      // Weights of the values' own profile (the pass's at flop / turn nodes), so a stale read averages the
      // pass's action EVs with the pass's frequencies.
      const int k = N.num_children;
      v.action_ev.assign(size_t(k) * C, 0.f);
      v.action_ev_avg.assign(size_t(k), 0.0);
      for (int a = 0; a < k; ++a) {
        double num = 0, den = 0;
        for (size_t h = 0; h < n; ++h) {
          const float e = nv.action_ev[size_t(a) * n + h];
          v.action_ev[size_t(a) * C + size_t(d[h])] = e;
          const double w = nv.action_weight[size_t(a) * n + h];
          num += w * e;
          den += w;
        }
        v.action_ev_avg[size_t(a)] = den > 0 ? num / den : 0.0;
      }
    }
  }
}

}  // namespace gs::solfile
