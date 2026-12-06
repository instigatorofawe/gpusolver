// The hybrid backend before anything is built (spot.hpp): the resident-device prediction for estimate() and
// the automatic backend choice (docs/design/eng_followups.md §1, §2).

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "gpusolver/terminal_eval.hpp"  // TravLookup
#include "spot/spot.hpp"

namespace gs::spot {

namespace {
// Mirrors of the orchestration's constants (src/hybrid: river_program.hpp's RiverItem, the per-part counter,
// the pinned staging buffer of the shard syncs, the lane choice's threadgroup memory headroom).
constexpr uint64_t kItemBytes = 16, kCounterBytes = 256, kStageMax = uint64_t(64) << 20, kTgHeadroom = 4096;
constexpr uint64_t kSegments = 64;  // RiverTerminalIndex::segments() per board: an upper bound
constexpr uint64_t round_up(uint64_t x, uint64_t m) { return (x + m - 1) / m * m; }
}  // namespace

HybridPlan plan_resident_hybrid(const ActionTree& tree, std::array<int, 2> nh,
                                const std::array<int64_t, kNumStreets>& boards, const GpuLimits& gpu,
                                uint64_t budget, double requested) {
  HybridPlan plan;
  const int64_t turns = boards[1], rivers = boards[2];
  if (tree.config().initial_street == Street::kRiver || turns <= 0 || rivers <= 0 || !(requested > 0))
    return plan;
  const bool raked = tree.config().raked();
  const MemoryEstimate m = estimate_memory(tree, nh, boards, engine_layout(true));
  const uint64_t out_stride = round_up(uint64_t(std::max(nh[0], nh[1])), 16);
  const uint64_t ss = uint64_t(m.scratch_stride);

  // Per offloaded board: regrets + cumulative strategies of every river decision node; per river subtree root
  // an item and an output row. Workspace rows: the largest river subtree's nodes, plus a second row for its
  // folds (and raked showdowns), a zero and a junk row (an upper bound on build_river_program's count).
  uint64_t per_board = 0, max_rows = 0, n_roots = 0;
  for (uint32_t n = 0; n < uint32_t(tree.size()); ++n) {
    const TreeNode& N = tree.node(n);
    if (N.street != Street::kRiver) continue;
    if (N.kind == NodeKind::kDecision)
      per_board +=
          2 * uint64_t(N.num_children) * uint64_t(m.strategy_stride[size_t(N.player)]) * sizeof(float);
    if (N.parent >= 0 && tree.node(uint32_t(N.parent)).street == Street::kRiver) continue;
    ++n_roots;  // a river subtree root
    uint64_t rows = 2;
    std::vector<uint32_t> stack{n};
    while (!stack.empty()) {
      const uint32_t x = stack.back();
      stack.pop_back();
      const TreeNode& X = tree.node(x);
      rows += 1 + uint64_t(X.kind == NodeKind::kFold || (raked && X.kind == NodeKind::kShowdown));
      for (uint32_t c : tree.children(x)) stack.push_back(c);
    }
    max_rows = std::max(max_rows, rows);
  }
  per_board += n_roots * (kItemBytes + out_stride * sizeof(float));

  // Lanes and threadgroups as setup_gpu chooses them.
  const uint32_t concat = uint32_t(3 * std::max(nh[0], nh[1]));
  auto tg_bytes = [&](int l) { return round_up(uint64_t(concat + 1) * uint64_t(l) * sizeof(float), 16); };
  const uint64_t tg_max = gpu.max_threadgroup_memory;
  const int lanes = tg_max == 0 || tg_bytes(4) + kTgHeadroom <= tg_max ? 4
                    : tg_bytes(2) + kTgHeadroom <= tg_max              ? 2
                                                                       : 1;
  int n_tg = gpu.threadgroups ? gpu.threadgroups(lanes, raked, concat) : 0;
  if (n_tg <= 0) n_tg = 128;
  const uint64_t parts =
      uint64_t(std::clamp<int64_t>(gpu.default_parts > 0 ? gpu.default_parts : 4, 1, turns));

  // Fixed: workspaces and counters, both traversers' reach rows of every turn board, the terminal tables (per
  // traverser and river board: concatenated order, segments, lookups), programs (small: 1 MiB allowance).
  uint64_t fixed = parts * (uint64_t(n_tg) * max_rows * ss * sizeof(float) + kCounterBytes);
  fixed += 2 * uint64_t(turns) * n_roots * out_stride * sizeof(float);
  for (int p = 0; p < 2; ++p)
    fixed += uint64_t(rivers) * (uint64_t(3 * nh[size_t(1 - p)]) * 2 + kSegments * 2 +
                                 uint64_t(nh[size_t(p)]) * sizeof(TravLookup)) +
             uint64_t(nh[size_t(p)]) * 2;
  fixed += uint64_t(rivers) * 2 + (uint64_t(1) << 20);
  plan.per_board_bytes = per_board;
  plan.fixed_bytes = fixed;

  // The requested share rounds to the nearest board (HybridSolver rounds per turn board, so the two may
  // differ by a board per turn); a budget caps it at the boards that fit.
  const int64_t g_req =
      std::clamp<int64_t>(std::llround(std::min(1.0, requested) * double(rivers)), 0, rivers);
  plan.gpu_boards = g_req;
  if (budget > 0) {
    int64_t fit = rivers;
    if (budget <= fixed)
      fit = 0;
    else if (per_board > 0)
      fit = int64_t(std::min<uint64_t>((budget - fixed) / per_board, uint64_t(rivers)));
    if (fit < g_req) {
      plan.gpu_boards = fit;
      plan.limited_by_budget = true;
    }
  }
  plan.fits = plan.gpu_boards > 0;
  if (!plan.fits) return plan;
  plan.fraction = double(plan.gpu_boards) / double(rivers);
  const uint64_t g = uint64_t(plan.gpu_boards);
  plan.device_bytes = fixed + g * per_board;
  const uint64_t strat = g * (per_board - n_roots * (kItemBytes + out_stride * sizeof(float)));
  plan.host_pinned_bytes = std::min(strat, kStageMax) + g * n_roots * out_stride * sizeof(float) +
                           2 * uint64_t(turns) * n_roots * out_stride * sizeof(float);
  return plan;
}

AutoBackend auto_backend(uint64_t arena_bytes, std::array<int, 2> nh, uint64_t cache_bytes,
                         const GpuLimits& gpu) {
  AutoBackend a;
  char buf[200];
  const int hands = std::min(nh[0], nh[1]);
  if (gpu.min_arena_per_cache > 0 && cache_bytes > 0 &&
      double(arena_bytes) <= gpu.min_arena_per_cache * double(cache_bytes)) {
    std::snprintf(buf, sizeof buf,
                  "the arena, %.0f MB, is at most %g x the CPU's %.0f MB of last-level cache",
                  double(arena_bytes) / 1e6, gpu.min_arena_per_cache, double(cache_bytes) / 1e6);
    a.hybrid = false;
  } else if (gpu.min_hands > 0 && hands < gpu.min_hands) {
    std::snprintf(buf, sizeof buf,
                  "a range has %d hands, fewer than the %d a GPU threadgroup needs to pay off", hands,
                  gpu.min_hands);
    a.hybrid = false;
  }
  if (!a.hybrid) a.reason = buf;
  return a;
}

}  // namespace gs::spot
