// Internal: node locking by regret fix-up (E10; docs/design/v02_e10.md, research_engine_api.md §2.8). Not
// installed.
//
// Every backend derives its strategies from the TreeLayout arena: the current strategy by regret matching
// max(r, 0) / sum over the regret rows, the average strategy by normalizing the cumulative-strategy rows. A
// LockTable holds the locked (instance, hand) rows, renormalized, and writes them into both halves:
//   * at set_locks (write_all), so the next traversal already plays them;
//   * after each training traversal of player p (write(p)): p's traversal is the only one that changes p's
//     regrets and cumulative strategy, so one fix-up per traversal keeps both halves equal to the lock bit for
//     bit. Regret matching of a non-negative row with a positive sum returns the row normalized, so the
//     opponent's pushes and p's own bottom-up values use the lock; the cumulative strategy is the lock itself.
// The kernels (CPU, Metal, CUDA) change nowhere; devices with their own memory rewrite their copies of the
// locked rows (gpu_device.hpp, the optional locked-row hooks).
//
// Best responses in the constrained game: at a locked row of the best-responding player the value is the
// lock's expectation, not the maximum (best_response()).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "gpusolver/arena.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/tree_layout.hpp"
#include "solver_common.hpp"

namespace gs::detail {

class LockTable {
 public:
  struct Entry {
    uint32_t node = 0;
    int32_t board = 0;
    uint8_t player = 0, k = 0;
    uint32_t stride = 0;              // floats per action row
    uint32_t average_stride = 0;      // != 0: compact_average rows (u16 per action row, no last action)
    size_t reg_off = 0, cum_off = 0;  // arena bytes of the instance's first action row
    uint32_t h0 = 0, h1 = 0;          // locked hands: hands_[h0, h1), ascending
    size_t vals = 0;                  // vals_[vals + a * (h1 - h0) + j]: action a of hand hands_[h0 + j]
  };

  // Builds the table (replacing the previous one) without touching the arena. `regrets`: the layout has a
  // regret region of its own (false for a browse-only layout, whose regrets alias the cumulative strategy:
  // only the cumulative half is written). When `unlocked_out` is non-null, rows whose final entry in `locks`
  // has `locked == false` are collected there for a one-shot write (with power-of-2 CFV-scaled regrets) rather
  // than kept as persistent locks. Throws std::invalid_argument as Solver::set_locks, or std::bad_alloc; on
  // any exception neither `*this` nor `*unlocked_out` changes.
  void build(const TreeLayout& L, const SpotData& sd, const std::vector<Solver::NodeLock>& locks, bool regrets = true,
             LockTable* unlocked_out = nullptr);
  void clear();

  bool empty() const { return entries_.empty(); }
  size_t rows() const { return hands_.size(); }
  const std::vector<Entry>& entries() const { return entries_; }

  // Writes the locked rows of `player` (both halves) / of every player.
  void write(Arena& arena, int player) const;
  void write_all(Arena& arena) const;

  // Entry index of an instance, or -1. O(1).
  int32_t find(uint32_t node, int board) const {
    if (node >= at_.size() || at_[node].empty()) return -1;
    return at_[node][size_t(board)];
  }
  const Entry& entry(int32_t e) const { return entries_[size_t(e)]; }

  // Best response at a locked instance of the traverser: out[h] = sum_a sigma_a(h) cfv_a[h] for every locked
  // hand h, sigma = the lock as the average strategy reads it (cumulative row / its sum, in action order;
  // CpuSolver's kAverage arithmetic). The other hands keep the maximum already in `out`.
  void best_response(const Entry& e, const float* const* cfv, float* out) const;

  // Arena byte ranges [offset, offset + bytes) of an entry's locked values: per half and action, one range per
  // run of consecutive locked hands. Appended to `out`; with `values`, the floats write() puts there (bytes / 4
  // per range, in range order) are appended to it.
  void ranges(const Entry& e, std::vector<std::pair<size_t, size_t>>& out, std::vector<float>* values = nullptr) const;

 private:
  std::vector<Entry> entries_;  // ascending (node, board)
  std::vector<uint16_t> hands_;
  std::vector<float> vals_;
  std::array<std::vector<uint32_t>, 2> by_player_;
  std::vector<std::vector<int32_t>> at_;  // [node][board] -> entry, only for locked nodes
  bool regrets_ = true;
  float reg_scale_ = 1.0f;  // power-of-2 regret scale (1.0 for persistent locks; CFV-scale for one-shot unlocked writes)
};

}  // namespace gs::detail
