#include "node_lock.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <stdexcept>
#include <string>

// Same rounding as the solvers' node arithmetic: no fused multiply-add.
#pragma clang fp contract(off)

namespace gs::detail {

namespace {
[[noreturn]] void bad(size_t lock, const std::string& what) {
  throw std::invalid_argument("set_locks: lock " + std::to_string(lock) + ": " + what);
}
}  // namespace

void LockTable::clear() {
  entries_.clear();
  hands_.clear();
  vals_.clear();
  for (auto& v : by_player_) v.clear();
  at_.clear();
}

void LockTable::build(const TreeLayout& L, const SpotData& sd, const std::vector<Solver::NodeLock>& locks,
                      bool regrets, LockTable* unlocked_out) {
  const ActionTree& tree = L.tree();
  // Per instance: the merged lock (dense over the actor's hands), later locks overriding earlier ones
  // (both strategy values and locked vs unlocked state).
  struct Dense {
    std::vector<float> vals;        // k x nh, normalized rows
    std::vector<uint8_t> locked;    // nh: 1 = persistent lock
    std::vector<uint8_t> unlocked;  // nh: 1 = one-shot strategy write (locked == false)
  };
  std::map<std::pair<uint32_t, int32_t>, Dense> merged;
  for (size_t li = 0; li < locks.size(); ++li) {
    const Solver::NodeLock& lk = locks[li];
    if (lk.at.node >= tree.size()) bad(li, "node " + std::to_string(lk.at.node) + " is not in the tree");
    const TreeNode& n = tree.node(lk.at.node);
    if (n.kind != NodeKind::kDecision) bad(li, "node " + std::to_string(lk.at.node) + " is not a decision node");
    if (lk.at.board < 0 || lk.at.board >= L.num_boards(n.street))
      bad(li, "board " + std::to_string(lk.at.board) + " is not an instance of node " + std::to_string(lk.at.node));
    const int k = n.num_children, nh = sd.num_hands(n.player);
    if (lk.strategy.size() != size_t(k) * size_t(nh))
      bad(li, "strategy has " + std::to_string(lk.strategy.size()) + " values, expected " + std::to_string(k) + " x " +
                  std::to_string(nh));
    if (!lk.hands.empty() && lk.hands.size() != size_t(nh))
      bad(li, "hands has " + std::to_string(lk.hands.size()) + " flags, expected " + std::to_string(nh));
    Dense& d = merged[{lk.at.node, lk.at.board}];
    if (d.vals.empty()) {
      d.vals.assign(size_t(k) * size_t(nh), 0.f);
      d.locked.assign(size_t(nh), 0);
      d.unlocked.assign(size_t(nh), 0);
    }
    const CardMask bm = board_mask(L, n.street, lk.at.board);
    for (int i = 0; i < nh; ++i) {
      if (!lk.hands.empty() && !lk.hands[size_t(i)]) continue;
      if (sd.hand_mask[n.player][size_t(i)] & bm) continue;  // blocked by the board: never played
      float D = 0;
      for (int a = 0; a < k; ++a) {
        const float x = lk.strategy[size_t(a) * size_t(nh) + size_t(i)];
        if (!std::isfinite(x) || x < 0.f) bad(li, "hand " + std::to_string(i) + " has a negative or non-finite entry");
        D = a == 0 ? x : D + x;
      }
      if (!(D > 0.f) || !std::isfinite(D)) bad(li, "hand " + std::to_string(i) + " has no positive frequency");
      for (int a = 0; a < k; ++a)
        d.vals[size_t(a) * size_t(nh) + size_t(i)] = lk.strategy[size_t(a) * size_t(nh) + size_t(i)] / D;
      if (lk.locked) {
        d.locked[size_t(i)] = 1;
        d.unlocked[size_t(i)] = 0;
      } else {
        d.locked[size_t(i)] = 0;
        d.unlocked[size_t(i)] = 1;
      }
    }
  }

  // Packs either the persistent (`want_locked = true`) or one-shot unlocked (`want_locked = false`) rows.
  auto pack = [&](bool want_locked, float reg_scale) {
    LockTable t;
    t.regrets_ = regrets;
    t.reg_scale_ = reg_scale;
    for (const auto& [key, d] : merged) {
      const auto [node, board] = key;
      const TreeNode& n = tree.node(node);
      const int k = n.num_children, nh = sd.num_hands(n.player);
      const auto& mask = want_locked ? d.locked : d.unlocked;
      Entry e;
      e.node = node;
      e.board = board;
      e.player = uint8_t(n.player);
      e.k = uint8_t(k);
      e.stride = uint32_t(L.strategy_stride(n.player));
      e.average_stride = L.options().compact_average ? uint32_t(L.average_stride(n.player)) : 0;
      e.reg_off = L.offset(ArrayKind::kRegret, node, board);
      e.cum_off = L.offset(ArrayKind::kCumStrategy, node, board);
      e.h0 = uint32_t(t.hands_.size());
      for (int i = 0; i < nh; ++i)
        if (mask[size_t(i)]) t.hands_.push_back(uint16_t(i));
      e.h1 = uint32_t(t.hands_.size());
      if (e.h1 == e.h0) continue;
      e.vals = t.vals_.size();
      for (int a = 0; a < k; ++a)
        for (uint32_t j = e.h0; j < e.h1; ++j) t.vals_.push_back(d.vals[size_t(a) * size_t(nh) + t.hands_[j]]);
      if (t.at_.empty()) t.at_.resize(tree.size());
      auto& per_board = t.at_[node];
      if (per_board.empty()) per_board.assign(size_t(L.num_boards(n.street)), -1);
      per_board[size_t(board)] = int32_t(t.entries_.size());
      t.by_player_[size_t(n.player)].push_back(uint32_t(t.entries_.size()));
      t.entries_.push_back(e);
    }
    return t;
  };

  // The new table(s) are built aside and swapped in: an exception (allocation) leaves the previous state intact.
  LockTable t = pack(true, 1.0f);
  LockTable u;
  if (unlocked_out) {
    // Power-of-2 regret scale near starting_pot / num_combinations (exact exponent shift: zero mantissa
    // rounding in regret matching, so current_strategy() is bitwise identical to the set strategy while
    // regrets sit at ~1 iteration of CFV magnitude and adapt immediately on every spot size).
    const double raw = sd.num_combinations > 0 ? double(tree.config().starting_pot) / sd.num_combinations : 1.0;
    const double clamped = std::clamp(raw, 1e-7, 1.0);
    const float reg_scale = std::ldexp(1.0f, std::clamp(std::ilogb(clamped), -24, 0));
    u = pack(false, reg_scale);
  }
  *this = std::move(t);
  if (unlocked_out) *unlocked_out = std::move(u);
}

void LockTable::write(Arena& arena, int player) const {
  for (const uint32_t ei : by_player_[size_t(player)]) {
    const Entry& e = entries_[ei];
    const size_t n = e.h1 - e.h0;
    const uint16_t* h = hands_.data() + e.h0;
    float* reg = arena.at<float>(e.reg_off);
    float* cum = e.average_stride ? nullptr : arena.at<float>(e.cum_off);
    uint16_t* avg = e.average_stride ? arena.at<uint16_t>(e.cum_off) : nullptr;
    for (uint32_t a = 0; a < e.k; ++a) {
      const float* v = vals_.data() + e.vals + size_t(a) * n;
      float* r = reg + size_t(a) * e.stride;
      if (avg) {
        if (a + 1 < e.k)
          for (size_t j = 0; j < n; ++j) avg[size_t(a) * e.average_stride + h[j]] = average_u16(v[j]);
      } else {
        for (size_t j = 0; j < n; ++j) cum[size_t(a) * e.stride + h[j]] = v[j];
      }
      for (size_t j = 0; j < n; ++j) {
        if (regrets_) r[h[j]] = reg_scale_ == 1.0f ? v[j] : v[j] * reg_scale_;
      }
    }
  }
}

void LockTable::write_all(Arena& arena) const {
  write(arena, 0);
  write(arena, 1);
}

void LockTable::best_response(const Entry& e, const float* const* cfv, float* out) const {
  const size_t n = e.h1 - e.h0;
  const int k = e.k;
  const float u = 1.0f / float(k);
  for (size_t j = 0; j < n; ++j) {
    const uint16_t h = hands_[e.h0 + j];
    float s[kMaxActions];
    float D = 0;
    for (int a = 0; a < k; ++a) {
      s[a] = vals_[e.vals + size_t(a) * n + j];
      D = a == 0 ? s[a] : D + s[a];
    }
    for (int a = 0; a < k; ++a) s[a] = std::bit_cast<uint32_t>(D) == 0 ? u : s[a] / D;
    float O = 0;
    for (int a = 0; a < k; ++a) O = a == 0 ? s[a] * cfv[a][h] : O + s[a] * cfv[a][h];
    out[h] = O;
  }
}

void LockTable::ranges(const Entry& e, std::vector<std::pair<size_t, size_t>>& out, std::vector<float>* values) const {
  const size_t n = e.h1 - e.h0;
  for (int half = 0; half < 2; ++half) {
    if (half == 0 && !regrets_) continue;
    const size_t base = half == 0 ? e.reg_off : e.cum_off;
    for (uint32_t a = 0; a < e.k; ++a) {
      const size_t row = base + size_t(a) * e.stride * sizeof(float);
      for (uint32_t j = e.h0; j < e.h1;) {
        uint32_t j1 = j + 1;
        while (j1 < e.h1 && hands_[j1] == hands_[j1 - 1] + 1) ++j1;
        out.push_back({row + size_t(hands_[j]) * sizeof(float), size_t(j1 - j) * sizeof(float)});
        if (values) {
          const float* v = vals_.data() + e.vals + size_t(a) * n + (j - e.h0);
          values->insert(values->end(), v, v + (j1 - j));
        }
        j = j1;
      }
    }
  }
}

}  // namespace gs::detail
