// Node locking for nlhe_mccfr (MC18): see preflop_locks.hpp.
#include "mccfr_engine/preflop_locks.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <utility>

#include "gpusolver/hand_classes.hpp"
#include "session/locks_doc.hpp"

namespace gs::mccfr_engine {

namespace {

namespace ld = session::locks_doc;
constexpr int K = 169;

const std::vector<int>& class_combos(int cls) {
  static const std::vector<std::vector<int>> t = [] {
    std::vector<std::vector<int>> v(K);
    for (int c = 0; c < kNumCombos; ++c) v[size_t(hand_class_of_combo(c))].push_back(c);  // ascending
    return v;
  }();
  return t[size_t(cls)];
}

}  // namespace

PreflopLockPlan plan_preflop_locks(const std::string& doc_text, const LockResolver& resolve,
                                   std::span<const std::array<float, kNumCombos>> weights) {
  PreflopLockPlan plan;
  api::LockResult& r = plan.result;
  ld::ParsedDoc doc;
  try {
    doc = ld::parse_doc(doc_text);
  } catch (const ld::DocError& e) {
    r.status = {api::Code::kInvalidArgument, e.what(), e.pointer};
    r.errors.push_back({-1, r.status});
    return plan;
  }
  r.locks = int32_t(doc.locks.size());
  r.max_symmetry_adjustment.assign(doc.locks.size(), 0.0);

  struct Meta {
    bool valid = false;
    int32_t node = -1;
    int actor = -1;
    int k = 0;
  };
  std::vector<Meta> meta(doc.locks.size());
  // Per node and class: the last entry that sets it (index, lock state); the classes' final rows.
  struct ClassState {
    int32_t entry = -1;
    bool lock = true;
    std::vector<double> row;
  };
  std::map<int32_t, std::array<ClassState, K>> state;
  int32_t first_conflict = -1;

  for (size_t li = 0; li < doc.locks.size(); ++li) {
    ld::ParsedLock& pl = doc.locks[li];
    const std::string at = "/locks/" + std::to_string(li);
    const std::string name = "gs.locks: lock " + std::to_string(li);
    if (pl.error) {
      r.errors.push_back({int32_t(li), *pl.error});
      continue;
    }
    const LockTarget t = resolve(pl.path);
    if (!t.status.ok()) {
      r.errors.push_back({int32_t(li), {t.status.code, name + ": " + t.status.message, at + "/path"}});
      continue;
    }
    const int k = int(t.actions.size());
    if (int(pl.rows.size()) != k) {
      r.errors.push_back({int32_t(li),
                          {api::Code::kInvalidArgument,
                           name + ": strategy has " + std::to_string(pl.rows.size()) + " rows, the node has " +
                               std::to_string(k) + " actions",
                           at + "/strategy"}});
      continue;
    }
    if (!pl.actions.empty() && pl.actions != t.actions) {
      r.errors.push_back({int32_t(li), {api::Code::kInvalidArgument, name + ": actions differ from the node's", at + "/actions"}});
      continue;
    }
    if (t.actor < 0 || size_t(t.actor) >= weights.size()) {
      r.errors.push_back({int32_t(li), {api::Code::kInternal, name + ": no range for the actor", at + "/path"}});
      continue;
    }
    meta[li] = {true, t.node, t.actor, k};
    const auto& w = weights[size_t(t.actor)];
    auto in_range = [&](int c) { return w[size_t(c)] > 0; };
    auto locked = [&](int c) { return ld::locked_combo(pl, c); };
    auto norm = [&](int c, int a) {
      double s = 0;
      for (int x = 0; x < k; ++x) s += double(pl.rows[size_t(x)][size_t(c)]);
      return double(pl.rows[size_t(a)][size_t(c)]) / s;
    };

    // Class symmetry (preflop_locks.hpp): every class's in-range combos all locked or all not, rows within the
    // tolerance; then exact symmetrization of the accepted rows.
    std::string why;
    std::vector<int> combos;
    for (int cls = 0; cls < K && why.empty(); ++cls) {
      combos.clear();
      for (int c : class_combos(cls))
        if (in_range(c)) combos.push_back(c);
      if (combos.empty()) continue;
      const bool l0 = locked(combos[0]);
      for (size_t j = 1; j < combos.size() && why.empty(); ++j)
        if (locked(combos[j]) != l0)
          why = "the lock holds on some combos of " + hand_class_name(cls) + " but not on others";
      if (!why.empty() || !l0) continue;
      for (int a = 0; a < k && why.empty(); ++a) {
        double lo = 1e300, hi = -1e300;
        for (int c : combos) {
          lo = std::min(lo, norm(c, a));
          hi = std::max(hi, norm(c, a));
        }
        if (hi - lo > kClassTolerance) why = "the strategy differs between combos of " + hand_class_name(cls);
      }
    }
    if (!why.empty()) {
      api::LockConflict c;
      c.lock = int32_t(li);
      c.path = pl.path;
      c.solved_path = t.path;
      c.reason = why + ", which the preflop solve plays as one hand class";
      r.conflicts.push_back(std::move(c));
      if (first_conflict < 0) first_conflict = int32_t(li);
      continue;
    }
    double max_adj = 0;
    std::vector<double> avg(static_cast<size_t>(k));
    std::vector<float> sym(static_cast<size_t>(k));
    ClassState* cs = state[t.node].data();
    for (int cls = 0; cls < K; ++cls) {
      combos.clear();
      for (int c : class_combos(cls))
        if (in_range(c)) combos.push_back(c);
      if (combos.empty() || !locked(combos[0])) continue;
      bool exact = true;
      for (size_t j = 1; j < combos.size() && exact; ++j)
        for (int a = 0; a < k && exact; ++a)
          exact = pl.rows[size_t(a)][size_t(combos[j])] == pl.rows[size_t(a)][size_t(combos[0])];
      if (exact) {
        // The float row as given (the trainer and Engine::set_strategy normalize it in double).
        for (int a = 0; a < k; ++a) sym[size_t(a)] = pl.rows[size_t(a)][size_t(combos[0])];
      } else {
        std::fill(avg.begin(), avg.end(), 0.0);
        for (int c : combos)
          for (int a = 0; a < k; ++a) avg[size_t(a)] += norm(c, a);
        float fsum = 0;
        for (int a = 0; a < k; ++a) {
          sym[size_t(a)] = float(avg[size_t(a)] / double(combos.size()));
          fsum += sym[size_t(a)];
        }
        for (int a = 0; a < k; ++a) sym[size_t(a)] /= fsum;
        for (int c : combos)
          for (int a = 0; a < k; ++a) {
            max_adj = std::max(max_adj, std::fabs(double(sym[size_t(a)]) - norm(c, a)));
          }
        for (int c : combos)
          for (int a = 0; a < k; ++a) pl.rows[size_t(a)][size_t(c)] = sym[size_t(a)];
      }
      ClassState& s = cs[cls];
      s.entry = int32_t(li);
      s.lock = pl.lock;
      s.row.assign(sym.begin(), sym.end());
    }
    r.max_symmetry_adjustment[li] = max_adj;
  }

  // The persistent set (get_locks, saves): the lock:true entries, each with the classes a later lock:false entry
  // on the same node releases cut from its combos (dropped when nothing is left); lock:false entries are dropped.
  ld::ParsedDoc persistent;
  persistent.apply_to_class = doc.apply_to_class;
  if (r.errors.empty() && r.conflicts.empty()) {
    for (size_t i = 0; i < doc.locks.size(); ++i) {
      if (!meta[i].valid || !doc.locks[i].lock) continue;
      ld::ParsedLock kept = doc.locks[i];
      bool cut = false;
      for (size_t j = i + 1; j < doc.locks.size(); ++j) {
        if (!meta[j].valid || doc.locks[j].lock || meta[j].node != meta[i].node) continue;
        if (!cut) {
          std::vector<uint8_t> mask(size_t(kNumCombos), 0);
          for (int c = 0; c < kNumCombos; ++c) mask[size_t(c)] = ld::locked_combo(kept, c) ? 1 : 0;
          kept.combos = std::move(mask);
          cut = true;
        }
        for (int c = 0; c < kNumCombos; ++c)
          if (kept.combos[size_t(c)] && ld::locked_combo(doc.locks[j], c)) kept.combos[size_t(c)] = 0;
      }
      if (cut && std::find(kept.combos.begin(), kept.combos.end(), uint8_t(1)) == kept.combos.end()) continue;
      persistent.locks.push_back(std::move(kept));
    }
  }

  if (!r.errors.empty()) {
    // The errors-only contract (E10b): no conflicts, counts or adjustments next to document errors.
    r.status = r.errors.front().status;
    r.conflicts.clear();
    r.max_symmetry_adjustment.clear();
    return plan;
  }
  r.rebuild_offer = false;  // the classes are the engine: nothing to rebuild without
  if (!r.conflicts.empty()) {
    r.status = {api::Code::kInvalidArgument,
                std::to_string(r.conflicts.size()) +
                    " lock(s) differ between combos of one hand class: the preflop solve plays hand classes "
                    "(lock every combo of a class the same way)",
                "/locks/" + std::to_string(first_conflict) + "/path"};
    return plan;
  }
  for (const auto& [node, classes] : state) {
    bool any = false;
    for (int cls = 0; cls < K; ++cls) {
      const ClassState& s = classes[size_t(cls)];
      if (s.entry < 0) continue;
      any = true;
      const auto& w = weights[size_t(meta[size_t(s.entry)].actor)];
      int64_t n = 0;
      for (int c : class_combos(cls))
        if (w[size_t(c)] > 0) ++n;
      mccfr::InfosetLock il{uint32_t(node), uint32_t(cls), s.row};
      if (s.lock) {
        r.rows += n;
        plan.locks.push_back(std::move(il));
      } else {
        r.unlocked_rows += n;
        plan.writes.push_back(std::move(il));
      }
    }
    if (any) ++r.instances;
  }
  plan.persistent_json = persistent.locks.empty() || plan.locks.empty() ? std::string() : ld::normalized_json(persistent);
  return plan;
}

}  // namespace gs::mccfr_engine
