// Dense regret / average-strategy tables for the MCCFR core (mccfr.md §5, preflop_scope.md §3.6).
//
// No hashing: every decision node owns `num_classes` infosets laid out back to back from a u64 base offset,
// so the infoset (node, class) sits at base[node] + class * stride(k). One infoset is
//   k f32 cumulative regrets, padded to 8 bytes, then k f64 cumulative average-strategy weights,
// so a visit touches one or two cache lines: 12 bytes per infoset-action, plus 4 bytes of padding for an
// infoset with an odd action count. Nodes follow node-id order; the tables live in one Arena (zero-filled,
// lazily committed). `StoreLayout::of` gives the exact byte count before anything is allocated (D34).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "gpusolver/arena.hpp"
#include "gpusolver/mccfr/game.hpp"

namespace gs::mccfr {

constexpr uint32_t average_offset(uint32_t k) { return (4 * k + 7) / 8 * 8; }
constexpr uint32_t infoset_stride(uint32_t k) { return average_offset(k) + 8 * k; }

struct StoreLayout {
  struct Slot {
    uint64_t base = 0;     // byte offset of the node's first infoset
    uint32_t actions = 0;  // k; 0 for chance and terminal nodes
    uint32_t stride = 0;   // bytes per infoset
    uint32_t classes = 0;  // infosets of the node
  };
  std::vector<Slot> slots;  // per node id
  uint64_t bytes = 0;       // table bytes (the arena rounds up to whole pages)
  uint64_t infosets = 0;
  uint64_t infoset_actions = 0;

  static StoreLayout of(const PublicTree& tree);
};

class Store {
 public:
  Store() = default;
  explicit Store(const PublicTree& tree, ArenaAllocator alloc = default_arena_allocator());

  const StoreLayout& layout() const { return layout_; }
  uint64_t bytes() const { return layout_.bytes; }

  std::byte* infoset(uint32_t node, uint32_t cls) {
    const auto& s = layout_.slots[node];
    return arena_.data() + s.base + uint64_t(cls) * s.stride;
  }
  const std::byte* infoset(uint32_t node, uint32_t cls) const {
    const auto& s = layout_.slots[node];
    return arena_.data() + s.base + uint64_t(cls) * s.stride;
  }
  float* regrets(uint32_t node, uint32_t cls) { return reinterpret_cast<float*>(infoset(node, cls)); }
  const float* regrets(uint32_t node, uint32_t cls) const {
    return reinterpret_cast<const float*>(infoset(node, cls));
  }
  double* averages(uint32_t node, uint32_t cls) {
    return reinterpret_cast<double*>(infoset(node, cls) + average_offset(layout_.slots[node].actions));
  }
  const double* averages(uint32_t node, uint32_t cls) const {
    return reinterpret_cast<const double*>(infoset(node, cls) + average_offset(layout_.slots[node].actions));
  }
  std::byte* data() { return arena_.data(); }
  const std::byte* data() const { return arena_.data(); }

  void zero() { arena_.zero(0, arena_.size()); }

  // The tables in store order (decision nodes by id, classes, actions) without padding: what gs.sol/2 Full
  // writes as `state/regrets` and `state/averages` (gsol_format.md §8.3). Sizes = layout().infoset_actions.
  void export_regrets(std::span<float> out) const;
  void export_averages(std::span<double> out) const;
  void import_regrets(std::span<const float> in);
  void import_averages(std::span<const double> in);

  // Calls f(regrets, averages, k) for every infoset in store order.
  template <class F>
  void for_each_infoset(F&& f) {
    for (const auto& s : layout_.slots)
      for (uint32_t c = 0; c < s.classes; ++c) {
        std::byte* p = arena_.data() + s.base + uint64_t(c) * s.stride;
        f(reinterpret_cast<float*>(p), reinterpret_cast<double*>(p + average_offset(s.actions)), s.actions);
      }
  }
  template <class F>
  void for_each_infoset(F&& f) const {
    for (const auto& s : layout_.slots)
      for (uint32_t c = 0; c < s.classes; ++c) {
        const std::byte* p = arena_.data() + s.base + uint64_t(c) * s.stride;
        f(reinterpret_cast<const float*>(p), reinterpret_cast<const double*>(p + average_offset(s.actions)),
          s.actions);
      }
  }

  // FNV-1a 64 over the table bytes (padding is always zero): a cheap identity for tests and fixtures.
  uint64_t hash() const;

 private:
  StoreLayout layout_;
  Arena arena_;
};

}  // namespace gs::mccfr
