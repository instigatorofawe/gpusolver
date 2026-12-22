// Hybrid backend: the GPU-resident shard layout (docs/design/multiplatform.md §5.2, mp_p4b.md §2). How a
// device with its own memory (CudaDevice, and the test-only ResidentHostDevice that models it) packs the
// offloaded boards' river storage and the parts' reach rows, and its copy of the program tables rebased onto
// them.
//
// Plain C++ over the orchestration's RiverTables / ShardMap / ByteRange (gpu_device.hpp), header-only, so
// every platform's tests exercise it (tests/test_hybrid_host.cpp) although only CUDA uses it in production.
//
// * Strategy storage (one device buffer, strat_bytes): slot s = the s-th offloaded river board in ascending
//   order. Per river decision node (ascending arena offset): its regrets for every slot, then its cumulative
//   strategy for every slot, bs bytes per slot (the arena's bytes per board). A node's two halves stay
//   adjacent: putting all regrets before all cumulative strategies (one range per half) made the river
//   kernels ~4% slower on S3 (RTX 5070), so a per-half sync (gpu_device.hpp, ShardHalves) instead moves one
//   device range per node (half_ranges()). The device's DecOps point there
//   (reg_off / cum_off = the node's packed base, bs unchanged) and its items carry the slot, so the kernel's
//   `strat_base + reg_off + slot * bs` addresses the packed copy. `segments` maps it to the arena: per node
//   and run of consecutive offloaded boards (one run per turn board), one contiguous range each way; they are
//   checked against the orchestration's ShardMap (same bytes, every segment inside a shard range).
// * Reach rows (one device buffer per traverser, reach_bytes[p]): row (turn board t, subtree root r) at
//   (t * n_roots + r) * row_bytes. The device's SubtreeProgs point there (parent_off = r * row_bytes,
//   parent_bs = n_roots * row_bytes), so a part's turns [t0, t1] are one contiguous device range, uploaded
//   with one copy per part. The rows a part reads are its turns' rows of every root; each row is copied only
//   if the orchestration's reach ranges for the submit cover it (reach_rows()).
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "hybrid/gpu_device.hpp"

namespace gs::hybrid {

// Arena bytes [arena_off, arena_off + bytes) <-> device bytes [dev_off, dev_off + bytes).
struct ShardSegment {
  size_t arena_off = 0, dev_off = 0, bytes = 0;
  unsigned half = kShardsAll;  // kShardRegrets or kShardCumulative: which half of its node it holds
};

// One reach row of a submit: arena bytes [arena_off, + bytes) -> reach buffer bytes [dev_off, + bytes).
struct ReachRow {
  size_t arena_off = 0, dev_off = 0, bytes = 0;
};

struct ResidentLayout {
  // Strategy storage.
  std::vector<ShardSegment> segments;  // ascending dev_off, contiguous from 0 to strat_bytes
  std::vector<uint32_t> segments_by_arena;  // indices into segments, ascending arena_off (segment_of)
  size_t strat_bytes = 0;
  // Device ranges [begin, end) of each half, one per river decision node, ascending: [0] regrets,
  // [1] cumulative strategies. Both together are [0, strat_bytes).
  std::array<std::vector<std::pair<size_t, size_t>>, 2> half_dev;
  uint32_t slots = 0;  // offloaded river boards
  // Reach rows.
  uint32_t n_turns = 0, n_roots = 0;  // n_turns: largest item turn + 1
  size_t row_bytes = 0;               // out_stride floats (>= num_hands(opponent) floats; 64-byte multiple)
  std::array<size_t, 2> reach_bytes{};
  // The device's tables (the orchestration's, rebased as described above).
  std::array<std::vector<SubtreeProg>, 2> progs;
  std::array<std::vector<DecOp>, 2> decs;
  std::vector<RiverItem> items;
  // The arena's reach row addresses: [traverser][root] (parent_off, parent_bs).
  std::array<std::vector<std::pair<uint64_t, uint64_t>>, 2> arena_parent;

  // Device ranges [begin, end) of the halves in `halves` (ShardHalves), ascending; empty for 0.
  std::vector<std::pair<size_t, size_t>> half_ranges(unsigned halves) const {
    if ((halves & kShardsAll) == kShardsAll)
      return strat_bytes ? std::vector<std::pair<size_t, size_t>>{{0, strat_bytes}}
                         : std::vector<std::pair<size_t, size_t>>{};
    if (halves & kShardRegrets) return half_dev[0];
    if (halves & kShardCumulative) return half_dev[1];
    return {};
  }

  // The segment holding arena bytes [off, off + bytes), or null if no segment holds all of them. A river
  // instance's row (one board of one node's half: locked rows, row syncs) lies inside one segment.
  const ShardSegment* segment_of(size_t off, size_t bytes) const {
    auto it = std::upper_bound(segments_by_arena.begin(), segments_by_arena.end(), off,
                               [&](size_t o, uint32_t j) { return o < segments[j].arena_off; });
    if (it == segments_by_arena.begin()) return nullptr;
    const ShardSegment& g = segments[*(it - 1)];
    return off + bytes <= g.arena_off + g.bytes ? &g : nullptr;
  }

  // Device bytes of the reach rows of turns [t0, t1] (whole rows of every root): the range one submit uploads.
  std::pair<size_t, size_t> reach_span(uint32_t t0, uint32_t t1) const {
    return {size_t(t0) * n_roots * row_bytes, size_t(t1 + 1) * n_roots * row_bytes};
  }

  // The rows part [item_begin, item_end) of traverser p reads (n_opp floats of each root's parent reach row,
  // at every turn board of the part's items), in device order, and the turn range [t0, t1] they span. Rows
  // that `reach` (the orchestration's sorted, merged ranges for this submit) does not cover are left out and
  // counted in *uncovered. Allocates nothing if `out` has the capacity (max_reach_rows()). With `active` (a
  // sampled traversal, RiverParams::active), [item_begin, item_end) index that list and its entries name the
  // items (in turn order too).
  void reach_rows(int p, uint32_t item_begin, uint32_t item_end, uint32_t n_opp,
                  std::span<const ByteRange> reach, std::vector<ReachRow>& out, uint32_t& t0, uint32_t& t1,
                  size_t& uncovered, const ActiveItem* active = nullptr) const {
    out.clear();
    uncovered = 0;
    t0 = t1 = 0;
    if (item_end <= item_begin) return;
    auto turn_of = [&](uint32_t i) { return items[active ? active[i].item : i].turn; };
    t0 = turn_of(item_begin);
    t1 = turn_of(item_end - 1);
    const size_t bytes = size_t(n_opp) * sizeof(float);
    uint32_t last = UINT32_MAX;
    for (uint32_t i = item_begin; i < item_end; ++i) {
      const uint32_t t = turn_of(i);
      if (t == last) continue;  // items are in turn order
      last = t;
      for (uint32_t r = 0; r < n_roots; ++r) {
        const auto [off, bs] = arena_parent[size_t(p)][r];
        const ReachRow row{size_t(off + uint64_t(t) * bs), (size_t(t) * n_roots + r) * row_bytes, bytes};
        if (covered(reach, row.arena_off, row.bytes)) {
          out.push_back(row);
        } else {
          ++uncovered;
        }
      }
    }
  }
  size_t max_reach_rows() const { return size_t(n_turns) * n_roots; }

  // True if [off, off + bytes) lies inside one of the sorted, disjoint ranges.
  static bool covered(std::span<const ByteRange> ranges, size_t off, size_t bytes) {
    auto it = std::upper_bound(ranges.begin(), ranges.end(), off,
                               [](size_t o, const ByteRange& r) { return o < r.offset; });
    if (it == ranges.begin()) return false;
    --it;
    return off + bytes <= it->offset + it->bytes;
  }
};

// Builds the layout from the orchestration's tables and shard map. Throws std::logic_error if the tables'
// storage does not match the shard map (a bug in the orchestration or here).
inline ResidentLayout make_resident_layout(const RiverTables& T, const ShardMap& shards) {
  ResidentLayout L;
  // Slots: the offloaded river boards, ascending.
  std::vector<uint32_t> boards;
  boards.reserve(T.items.size());
  uint32_t max_turn = 0;
  for (const RiverItem& it : T.items) {
    boards.push_back(it.river_board);
    max_turn = std::max(max_turn, it.turn);
  }
  std::sort(boards.begin(), boards.end());
  boards.erase(std::unique(boards.begin(), boards.end()), boards.end());
  L.slots = uint32_t(boards.size());
  std::vector<uint32_t> slot_of(boards.empty() ? 0 : size_t(boards.back()) + 1, UINT32_MAX);
  for (uint32_t s = 0; s < L.slots; ++s) slot_of[boards[s]] = s;
  L.items = T.items;
  for (RiverItem& it : L.items) it.slot = slot_of[it.river_board];

  // River decision nodes (each is in both traversers' programs), by regret offset.
  struct Node {
    uint64_t reg_off, cum_off, bs, cum_bs, reg_base, cum_base;
  };
  std::vector<Node> nodes;
  for (int p = 0; p < 2; ++p)
    for (const DecOp& d : T.decs[size_t(p)])
      nodes.push_back({d.reg_off, d.cum_off, d.bs, d.average_bytes(), 0, 0});
  std::sort(nodes.begin(), nodes.end(), [](const Node& a, const Node& b) { return a.reg_off < b.reg_off; });
  nodes.erase(std::unique(nodes.begin(), nodes.end(), [](const Node& a, const Node& b) { return a.reg_off == b.reg_off; }),
              nodes.end());
  // Runs of consecutive offloaded boards.
  std::vector<std::pair<uint32_t, uint32_t>> runs;  // (first board, count)
  for (uint32_t s = 0; s < L.slots; ++s) {
    if (!runs.empty() && runs.back().first + runs.back().second == boards[s]) {
      ++runs.back().second;
    } else {
      runs.push_back({boards[s], 1});
    }
  }
  size_t cur = 0;
  for (Node& n : nodes) {
    for (const bool cum : {false, true}) {
      const uint64_t base = cur, arena0 = cum ? n.cum_off : n.reg_off, bs = cum ? n.cum_bs : n.bs;
      (cum ? n.cum_base : n.reg_base) = base;
      uint32_t slot = 0;
      for (const auto& [rb, count] : runs) {
        L.segments.push_back({size_t(arena0 + uint64_t(rb) * bs), size_t(base + uint64_t(slot) * bs),
                              size_t(uint64_t(count) * bs), cum ? kShardCumulative : kShardRegrets});
        slot += count;
      }
      cur += size_t(uint64_t(L.slots) * bs);
      if (cur > base) L.half_dev[cum ? 1 : 0].push_back({size_t(base), cur});
    }
  }
  L.strat_bytes = cur;
  L.segments_by_arena.resize(L.segments.size());
  for (uint32_t j = 0; j < uint32_t(L.segments.size()); ++j) L.segments_by_arena[j] = j;
  std::sort(L.segments_by_arena.begin(), L.segments_by_arena.end(),
            [&](uint32_t a, uint32_t b) { return L.segments[a].arena_off < L.segments[b].arena_off; });
  for (int p = 0; p < 2; ++p) {
    L.decs[size_t(p)] = T.decs[size_t(p)];
    for (DecOp& d : L.decs[size_t(p)]) {
      const auto it = std::lower_bound(nodes.begin(), nodes.end(), d.reg_off,
                                       [](const Node& n, uint64_t o) { return n.reg_off < o; });
      d.reg_off = it->reg_base;
      d.cum_off = it->cum_base;
    }
  }
  // Check against the shard map: same bytes, every segment inside one shard range.
  size_t seg_bytes = 0;
  for (const ShardSegment& g : L.segments) {
    seg_bytes += g.bytes;
    if (!ResidentLayout::covered(shards.ranges, g.arena_off, g.bytes))
      throw std::logic_error("HybridSolver: a river storage range of the program is not in the shard map");
  }
  if (seg_bytes != shards.bytes)
    throw std::logic_error("HybridSolver: the shard map does not match the program's river storage");

  // Reach rows.
  L.n_turns = T.items.empty() ? 0 : max_turn + 1;
  L.n_roots = uint32_t(T.progs[0].size());
  if (T.progs[1].size() != L.n_roots) throw std::logic_error("HybridSolver: programs of different sizes");
  L.row_bytes = size_t(T.out_stride) * sizeof(float);
  for (int p = 0; p < 2; ++p) {
    L.reach_bytes[size_t(p)] = size_t(L.n_turns) * L.n_roots * L.row_bytes;
    L.progs[size_t(p)] = T.progs[size_t(p)];
    L.arena_parent[size_t(p)].clear();
    for (uint32_t r = 0; r < L.n_roots; ++r) {
      SubtreeProg& pg = L.progs[size_t(p)][r];
      L.arena_parent[size_t(p)].push_back({pg.parent_off, pg.parent_bs});
      pg.parent_off = uint64_t(r) * L.row_bytes;
      pg.parent_bs = uint64_t(L.n_roots) * L.row_bytes;
    }
  }
  return L;
}

}  // namespace gs::hybrid
