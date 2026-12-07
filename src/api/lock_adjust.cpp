// adjust_lock_strategy (E10; gui_contracts.md §4.11): the node-lock editor's slider move, Pio 2.0 semantics
// ("raising an action's frequency moves the hands with the smallest EV loss first, within a mixing threshold").
//
// Frequencies are reach-weighted over the selection: F_a = sum_c w_c s_a(c) / sum_c w_c. Actions whose target is
// above their frequency receive mass, the others (not marked dont_touch) give it. Each step serves the receiver
// with the largest remaining deficit: among the (combo, donor action) entries with mass left, it finds the
// smallest EV loss ev_donor(c) - ev_receiver(c); every entry within mixing_threshold of it forms the group, which
// moves the same fraction f of its mass, f limited by the receiver's deficit and each donor's remaining excess.
// So a group either empties (f = 1) or a deficit / excess reaches 0: at most (entries + 2k) steps. Without EVs
// every loss is 0 and every move is proportional over the selection. A move towards a higher-EV action (an
// unconverged solve, a dominated action) wins EV: the result reports what the moves give up (ev_loss) and what
// they win (ev_gain) separately, both >= 0; the net EV change is ev_gain - ev_loss.
#include <algorithm>
#include <cmath>
#include <vector>

#include "gpusolver/api/poker.hpp"

namespace gs::api {

LockAdjustResult adjust_lock_strategy(const LockAdjust& in) noexcept {
  LockAdjustResult r;
  try {
    const size_t n = size_t(kNumCombos);
    const size_t k = in.target.size();
    auto bad = [&](const std::string& m) {
      r.status = {Code::kInvalidArgument, m, ""};
      return r;
    };
    if (k < 1 || k > 64) return bad("target must have one entry per action");
    if (in.strategy.size() != k * n) return bad("strategy must have k x 1326 values");
    if (!in.action_ev.empty() && in.action_ev.size() != k * n) return bad("action_ev must have k x 1326 values or none");
    if (in.weights.size() != n) return bad("weights must have 1326 values");
    if (!in.selected.empty() && in.selected.size() != n) return bad("selected must have 1326 flags or none");
    if (!in.dont_touch.empty() && in.dont_touch.size() != k) return bad("dont_touch must have k flags or none");
    if (!(in.mixing_threshold >= 0)) return bad("mixing_threshold must be >= 0");
    std::vector<double> s(in.strategy.begin(), in.strategy.end());
    auto S = [&](size_t a, size_t c) -> double& { return s[a * n + c]; };
    auto ev = [&](size_t a, size_t c) { return in.action_ev.empty() ? 0.0 : double(in.action_ev[a * n + c]); };
    std::vector<size_t> sel;
    double W = 0;
    for (size_t c = 0; c < n; ++c) {
      const double w = in.weights[c];
      if (!(w > 0) || !std::isfinite(w)) continue;
      if (!in.selected.empty() && !in.selected[c]) continue;
      sel.push_back(c);
      W += w;
    }
    auto touch = [&](size_t a) { return in.dont_touch.empty() || !in.dont_touch[a]; };
    std::vector<double> F(k, 0.0);
    auto freqs = [&] {
      std::fill(F.begin(), F.end(), 0.0);
      if (W <= 0) return;
      for (size_t a = 0; a < k; ++a)
        for (size_t c : sel) F[a] += in.weights[c] * S(a, c);
      for (double& f : F) f /= W;
    };
    freqs();
    // Targets: dont_touch actions keep their frequency; the others share the rest in the given proportions.
    double fixed = 0, given = 0;
    for (size_t a = 0; a < k; ++a) {
      const double t = in.target[a];
      if (!std::isfinite(t) || t < 0) return bad("target frequencies must be finite and >= 0");
      if (touch(a)) given += t;
      else fixed += F[a];
    }
    if (!(given > 0)) return bad("the target frequencies of the movable actions must sum to a positive value");
    std::vector<double> T(k);
    for (size_t a = 0; a < k; ++a) T[a] = touch(a) ? (1.0 - fixed) * in.target[a] / given : F[a];
    // Mass in weighted units (frequency x W).
    std::vector<double> excess(k, 0.0), deficit(k, 0.0);
    for (size_t a = 0; a < k; ++a) {
      if (!touch(a)) continue;
      const double d = (T[a] - F[a]) * W;
      if (d > 0) deficit[a] = d;
      else excess[a] = -d;
    }
    const double eps = 1e-9 * std::max(W, 1e-30);
    double loss = 0, gain = 0;  // weighted EV given up / won by the moves (both >= 0)
    for (int guard = 0; guard < int(sel.size() * k + 4 * k + 16); ++guard) {
      size_t rcv = k;
      for (size_t a = 0; a < k; ++a)
        if (deficit[a] > eps && (rcv == k || deficit[a] > deficit[rcv])) rcv = a;
      if (rcv == k) break;
      double best = INFINITY;
      for (size_t c : sel)
        for (size_t d = 0; d < k; ++d)
          if (d != rcv && excess[d] > eps && S(d, c) > 0) best = std::min(best, ev(d, c) - ev(rcv, c));
      if (!std::isfinite(best)) break;  // no donor mass left
      std::vector<double> group(k, 0.0);  // mass per donor in the group
      double total = 0;
      for (size_t c : sel)
        for (size_t d = 0; d < k; ++d)
          if (d != rcv && excess[d] > eps && S(d, c) > 0 && ev(d, c) - ev(rcv, c) <= best + in.mixing_threshold) {
            const double m = in.weights[c] * S(d, c);
            group[d] += m;
            total += m;
          }
      double f = std::min(1.0, deficit[rcv] / total);
      for (size_t d = 0; d < k; ++d)
        if (group[d] > 0) f = std::min(f, excess[d] / group[d]);
      for (size_t c : sel)
        for (size_t d = 0; d < k; ++d)
          if (d != rcv && excess[d] > eps && S(d, c) > 0 && ev(d, c) - ev(rcv, c) <= best + in.mixing_threshold) {
            const double m = f * S(d, c);
            S(d, c) -= m;
            S(rcv, c) += m;
            const double dl = in.weights[c] * m * (ev(d, c) - ev(rcv, c));
            (dl > 0 ? loss : gain) += std::fabs(dl);
          }
      for (size_t d = 0; d < k; ++d) excess[d] = std::max(0.0, excess[d] - f * group[d]);
      deficit[rcv] = std::max(0.0, deficit[rcv] - f * total);
    }
    freqs();
    r.strategy.assign(s.begin(), s.end());
    r.achieved.assign(F.begin(), F.end());
    r.ev_loss = W > 0 ? loss / W : 0.0;
    r.ev_gain = W > 0 ? gain / W : 0.0;
  } catch (const std::bad_alloc&) {
    r = {};
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (...) {
    r = {};
    r.status = {Code::kInternal, "adjust_lock_strategy failed", ""};
  }
  return r;
}

}  // namespace gs::api
