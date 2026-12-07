// Node-locking test helpers (E10): lock sets over a solver's instances and the exactness check, shared by
// tests/test_node_lock.cpp and the hybrid suite (tests/hybrid_suite.hpp).
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <vector>

#include "gpusolver/solver.hpp"
#include "test_framework.hpp"

namespace gs::test {

// Deterministic, hand-dependent strategy rows (k x nh, action-major). Every `pure_every`-th hand (0 = none) is
// pure (one action 1, the rest 0); the others mix with positive, unnormalized weights.
inline std::vector<float> lock_strategy(int k, int nh, uint64_t seed, int pure_every = 0) {
  uint64_t x = seed * 0x9E3779B97F4A7C15ULL + 1;
  auto next = [&x] {
    x = x * 6364136223846793005ULL + 1442695040888963407ULL;
    return float(0.05 + double(x >> 40) / double(1ULL << 24));
  };
  std::vector<float> s(size_t(k) * size_t(nh), 0.f);
  for (int i = 0; i < nh; ++i) {
    if (pure_every > 0 && i % pure_every == 0) {
      s[size_t(i % k) * size_t(nh) + size_t(i)] = 1.f;
      continue;
    }
    for (int a = 0; a < k; ++a) s[size_t(a) * size_t(nh) + size_t(i)] = next();
  }
  return s;
}

// Every instance of every decision node that `pick` accepts, locked with lock_strategy(seed + node) and the
// hand flags `hands(node, nh)` (empty = all hands).
inline std::vector<Solver::NodeLock> make_locks(const Solver& s, const std::function<bool(uint32_t node)>& pick,
                                                const std::function<std::vector<uint8_t>(uint32_t, int)>& hands,
                                                uint64_t seed, int pure_every = 3) {
  std::vector<Solver::NodeLock> out;
  for (const NodeRef r : s.decision_instances()) {
    if (!pick(r.node)) continue;
    const TreeNode& n = s.tree().node(r.node);
    const int nh = s.num_hands(n.player);
    out.push_back({r, lock_strategy(n.num_children, nh, seed + r.node * 131 + uint64_t(r.board), pure_every),
                   hands ? hands(r.node, nh) : std::vector<uint8_t>{}});
  }
  return out;
}

// Every other hand.
inline std::vector<uint8_t> alternate_hands(uint32_t node, int nh) {
  std::vector<uint8_t> h(size_t(nh), 0);
  for (int i = int(node % 2); i < nh; i += 2) h[size_t(i)] = 1;
  return h;
}

// The locked rows' average and current strategies (locked hands only, in lock order).
struct LockedView {
  std::vector<float> avg, cur;
};
inline LockedView locked_view(const Solver& s, const std::vector<Solver::NodeLock>& locks, bool current = true) {
  LockedView v;
  for (const Solver::NodeLock& lk : locks) {
    const TreeNode& n = s.tree().node(lk.at.node);
    const int nh = s.num_hands(n.player), k = n.num_children;
    const std::vector<float> a = s.average_strategy(lk.at);
    std::vector<float> c(a.size());
    if (current) s.current_strategy(lk.at, c.data());
    const BoardInstance& bi = s.layout().board(n.street, lk.at.board);
    CardMask bm = 0;
    for (int j = 0; j < bi.num_cards; ++j) bm |= card_bit(bi.cards[j]);
    for (int i = 0; i < nh; ++i) {
      if (!lk.hands.empty() && !lk.hands[size_t(i)]) continue;
      if (s.hands(n.player)[size_t(i)].mask() & bm) continue;
      for (int a2 = 0; a2 < k; ++a2) {
        v.avg.push_back(a[size_t(a2) * size_t(nh) + size_t(i)]);
        if (current) v.cur.push_back(c[size_t(a2) * size_t(nh) + size_t(i)]);
      }
    }
  }
  return v;
}

// Largest |locked strategy - input row normalized| over the locked rows.
inline double lock_input_diff(const Solver& s, const std::vector<Solver::NodeLock>& locks) {
  double worst = 0;
  for (const Solver::NodeLock& lk : locks) {
    const TreeNode& n = s.tree().node(lk.at.node);
    const int nh = s.num_hands(n.player), k = n.num_children;
    const std::vector<float> a = s.average_strategy(lk.at);
    const BoardInstance& bi = s.layout().board(n.street, lk.at.board);
    CardMask bm = 0;
    for (int j = 0; j < bi.num_cards; ++j) bm |= card_bit(bi.cards[j]);
    for (int i = 0; i < nh; ++i) {
      if (!lk.hands.empty() && !lk.hands[size_t(i)]) continue;
      if (s.hands(n.player)[size_t(i)].mask() & bm) continue;
      double sum = 0;
      for (int a2 = 0; a2 < k; ++a2) sum += lk.strategy[size_t(a2) * size_t(nh) + size_t(i)];
      for (int a2 = 0; a2 < k; ++a2)
        worst = std::max(worst, std::fabs(double(a[size_t(a2) * size_t(nh) + size_t(i)]) -
                                          lk.strategy[size_t(a2) * size_t(nh) + size_t(i)] / sum));
    }
  }
  return worst;
}

inline bool same_floats(const std::vector<float>& a, const std::vector<float>& b) {
  return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0);
}

}  // namespace gs::test
