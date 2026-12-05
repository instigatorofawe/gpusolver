#include "gpusolver/solver_cpu.hpp"

#include <Eigen/Core>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include "gpusolver/isomorphism.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "solver_common.hpp"

// Same rounding as RefSolver / postflop-solver: no fused multiply-add in our own expressions.
#pragma clang fp contract(off)

namespace gs {

namespace {

enum class Mode { kTrain, kAverage, kBestResponse };

using ArrF = Eigen::Array<float, Eigen::Dynamic, 1>;
using ArrD = Eigen::Array<double, Eigen::Dynamic, 1>;
using MapF = Eigen::Map<ArrF, Eigen::Aligned64>;
using CMapF = Eigen::Map<const ArrF, Eigen::Aligned64>;
using MapD = Eigen::Map<ArrD, Eigen::Aligned64>;

constexpr int kDefaultBatchRows = 256;
constexpr int kMaxRootsPerBatch = 32;
// Automatic river segmentation aims for at least this many river tasks per traversal. A constant (not the
// thread count), so the f64 summation order and therefore the results never depend on the thread count.
constexpr int kMinRiverTasks = 192;

// ---- Node operations ----
// Fused single-pass loops over 4 hands at a time (clang vector extensions), with exactly RefSolver's
// per-element arithmetic (normalize_rows + the update in RefSolver::decision): x = max(r, 0) (train) or the
// cumulative strategy (average / best response), D = sum_a x_a in action order, sigma_a = D == +0 ? 1/k :
// x_a / D (a true division, as pfs), then sigma * reach / sum sigma * cfv / the DCFR updates. The scalar tail
// repeats the same operations. K is the action count when known at compile time (0 = runtime k).

using V4 = float __attribute__((ext_vector_type(4)));
using I4 = int32_t __attribute__((ext_vector_type(4)));

inline V4 ld4(const float* p) {
  V4 v;
  std::memcpy(&v, p, sizeof v);
  return v;
}
inline void st4(float* p, V4 v) { std::memcpy(p, &v, sizeof v); }
inline V4 sel(I4 m, V4 a, V4 b) { return (V4)(((I4)a & m) | ((I4)b & ~m)); }
inline V4 pos(V4 x) { return (V4)((I4)x & (x > 0.f)); }  // x > 0 ? x : +0
inline float pos(float x) { return x > 0.f ? x : 0.f; }

// Opponent decision node, top-down: child_a = sigma_a * reach.
template <bool Clamp, int K>
inline void push_opp_k(const float* src, size_t st, int k, int no, const float* reach, float* const* child) {
  constexpr int kCap = K ? K : kMaxActions;
  const int kk = K ? K : k;
  const float u = 1.0f / float(kk);
  const V4 uv = u;
  int i = 0;
  for (; i + 4 <= no; i += 4) {
    V4 x[kCap];
    V4 D;
    for (int a = 0; a < kk; ++a) {
      const V4 v = ld4(src + size_t(a) * st + i);
      x[a] = Clamp ? pos(v) : v;
      D = a == 0 ? x[a] : D + x[a];
    }
    const I4 z = (I4)D == 0;  // +0 only (RefSolver: bit_cast(denom) == 0)
    const V4 r = ld4(reach + i);
    for (int a = 0; a < kk; ++a) st4(child[a] + i, sel(z, uv, x[a] / D) * r);
  }
  for (; i < no; ++i) {
    float x[kCap];
    float D = 0;
    for (int a = 0; a < kk; ++a) {
      const float v = src[size_t(a) * st + i];
      x[a] = Clamp ? pos(v) : v;
      D = a == 0 ? x[a] : D + x[a];
    }
    for (int a = 0; a < kk; ++a) child[a][i] = (std::bit_cast<uint32_t>(D) == 0 ? u : x[a] / D) * reach[i];
  }
}

template <Mode M>
inline void push_opp(const float* src, size_t st, int k, int no, const float* reach, float* const* child) {
  constexpr bool c = M == Mode::kTrain;
  switch (k) {
    case 2: return push_opp_k<c, 2>(src, st, k, no, reach, child);
    case 3: return push_opp_k<c, 3>(src, st, k, no, reach, child);
    case 4: return push_opp_k<c, 4>(src, st, k, no, reach, child);
    case 5: return push_opp_k<c, 5>(src, st, k, no, reach, child);
    default: return push_opp_k<c, 0>(src, st, k, no, reach, child);
  }
}

// Traverser decision node, bottom-up (train / average). Train: cfv = sum sigma_a cfv_a,
// cum = cum * gamma + sigma, regret = regret * (signbit(regret) ? beta : alpha) + cfv_a - cfv.
template <bool Train, int K>
inline void trav_k(float* reg, float* cum, size_t st, int k, int nt, const float* const* cfv, float* out,
                   const DiscountFactors& df) {
  constexpr int kCap = K ? K : kMaxActions;
  const int kk = K ? K : k;
  const float u = 1.0f / float(kk);
  const float alpha = df.alpha, beta = df.beta, gamma = df.gamma;
  const bool keep = gamma != 0.f;  // cum * 0 + sigma == sigma exactly (cum is finite and >= 0)
  const float* src = Train ? reg : cum;
  const V4 uv = u, av = alpha, bv = beta;
  int i = 0;
  for (; i + 4 <= nt; i += 4) {
    V4 r[kCap], s[kCap];
    V4 D;
    for (int a = 0; a < kk; ++a) {
      r[a] = ld4(src + size_t(a) * st + i);
      s[a] = Train ? pos(r[a]) : r[a];
      D = a == 0 ? s[a] : D + s[a];
    }
    const I4 z = (I4)D == 0;  // +0 only (RefSolver: bit_cast(denom) == 0)
    for (int a = 0; a < kk; ++a) s[a] = sel(z, uv, s[a] / D);
    V4 O;
    for (int a = 0; a < kk; ++a) {
      const V4 c = ld4(cfv[a] + i);
      O = a == 0 ? s[a] * c : O + s[a] * c;
    }
    st4(out + i, O);
    if constexpr (Train) {
      for (int a = 0; a < kk; ++a) {
        float* cp = cum + size_t(a) * st + i;
        st4(cp, keep ? ld4(cp) * gamma + s[a] : s[a]);
        const V4 c = ld4(cfv[a] + i);
        st4(reg + size_t(a) * st + i, (r[a] * sel((I4)r[a] < 0, bv, av) + c) - O);  // coef by sign bit
      }
    }
  }
  for (; i < nt; ++i) {
    float r[kCap], s[kCap];
    float D = 0;
    for (int a = 0; a < kk; ++a) {
      r[a] = src[size_t(a) * st + i];
      s[a] = Train ? pos(r[a]) : r[a];
      D = a == 0 ? s[a] : D + s[a];
    }
    for (int a = 0; a < kk; ++a) s[a] = std::bit_cast<uint32_t>(D) == 0 ? u : s[a] / D;
    float O = 0;
    for (int a = 0; a < kk; ++a) O = a == 0 ? s[a] * cfv[a][i] : O + s[a] * cfv[a][i];
    out[i] = O;
    if constexpr (Train) {
      for (int a = 0; a < kk; ++a) {
        float& cv = cum[size_t(a) * st + i];
        cv = keep ? cv * gamma + s[a] : s[a];
        reg[size_t(a) * st + i] = ((std::signbit(r[a]) ? r[a] * beta : r[a] * alpha) + cfv[a][i]) - O;
      }
    }
  }
}

template <Mode M>
inline void trav_update(float* reg, float* cum, size_t st, int k, int nt, const float* const* cfv, float* out,
                        const DiscountFactors& df) {
  if constexpr (M == Mode::kBestResponse) {
    MapF O(out, nt);
    O = CMapF(cfv[0], nt);
    for (int a = 1; a < k; ++a) {
      const CMapF C(cfv[a], nt);
      O = (O > C).select(O, C);
    }
  } else {
    constexpr bool t = M == Mode::kTrain;
    switch (k) {
      case 2: return trav_k<t, 2>(reg, cum, st, k, nt, cfv, out, df);
      case 3: return trav_k<t, 3>(reg, cum, st, k, nt, cfv, out, df);
      case 4: return trav_k<t, 4>(reg, cum, st, k, nt, cfv, out, df);
      case 5: return trav_k<t, 5>(reg, cum, st, k, nt, cfv, out, df);
      default: return trav_k<t, 0>(reg, cum, st, k, nt, cfv, out, df);
    }
  }
}

// Opponent decision node, bottom-up: cfv = sum_a cfv_a (in action order).
inline void opp_sum(int k, int nt, const float* const* cfv, float* out) {
  MapF O(out, nt);
  O = CMapF(cfv[0], nt);
  for (int a = 1; a < k; ++a) O += CMapF(cfv[a], nt);
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------------------------------------

struct CpuSolver::Impl {
  struct Item {
    uint32_t node;
    int32_t board;
  };
  // River terminals of one kind in a batch, for one traverser: lane groups of W terminals; padding lanes read
  // the workspace's zero row and write its junk row, with payoff 0.
  struct Lanes {
    std::vector<uint32_t> in, out;  // workspace slots (reach, cfv)
    std::vector<float> pay;         // payoff / N
    std::vector<std::pair<int, uint32_t>> groups;  // (W, first index)
  };
  struct Batch {
    std::vector<uint32_t> roots;       // river subtree roots (parent: a turn chance node, or none)
    std::vector<int32_t> root_parent;  // chance node or -1
    std::vector<uint32_t> root_index;  // index over all batches' roots (partial sums)
    std::vector<uint32_t> dec;         // decision nodes, ascending id (= depth order)
    std::array<Lanes, 2> sd, fd;       // [traverser]: showdowns, folds
    int rows = 0;
  };
  struct Task {
    uint32_t batch;
    uint32_t seg;
    int32_t turn;  // turn board (-1 for a river-root spot)
  };
  // Per pool participant: river rows (max_rows + zero row + junk row), fold staging, f64 chance sums.
  struct Workspace {
    float* rows;
    float* stage;
    double* acc;
  };

  const ActionTree* tree;
  CpuSolverOptions opts;
  std::vector<Card> root_board;
  detail::SpotData spot;
  TreeLayout layout;
  Arena arena;
  std::vector<RiverTerminalIndex> rix;  // [traverser], over layout.unique_river_boards()
  HandPermutations perms;
  std::unique_ptr<ThreadPool> pool;

  size_t ss = 0;  // floats per scratch / workspace row
  Street s0 = Street::kFlop;
  bool river_root = false;
  std::array<int, 2> nh{};

  // Per node.
  std::vector<size_t> reg_off, cum_off, strat_bs;  // decision nodes: board 0 offset, bytes per board
  std::vector<size_t> scr_off, scr_bs;             // flop / turn nodes
  std::array<std::vector<uint32_t>, 2> owner;      // [trav]: flop / turn: node holding the reach row;
                                                   // river: workspace slot holding the reach
  std::vector<uint32_t> slot;                      // river nodes: workspace slot (own cfv row)
  std::vector<uint32_t> batch_of;                  // river nodes: batch index
  std::array<std::vector<CardMask>, kNumStreets> mask;  // board masks of flop / turn boards

  // Flop / turn levels, by depth: [trav][depth] items.
  std::array<std::vector<std::vector<Item>>, 2> top, bot;

  // River.
  std::vector<Batch> batches;
  std::vector<int32_t> all_root_parent;  // by root_index
  int max_rows = 0, max_roots = 0, n_roots = 0, segments = 1;
  std::vector<Task> tasks;
  std::vector<Item> reduce_items;  // (root_index, turn board) when segments > 1
  std::vector<double> partial;     // [turn][seg][root_index][1 + gmax][ss]

  // Isomorphism: for chance street c (0: flop -> turn, 1: turn -> river): perm ids of the isomorphic-card
  // groups below each board of street c, and per child board the groups that it represents.
  std::array<std::vector<std::vector<uint8_t>>, 2> grp_perm;
  std::array<std::vector<std::vector<uint8_t>>, 2> child_grps;
  int gmax = 0;

  // Workspace layout (per pool participant, offsets in bytes).
  size_t ws_rows = 0, ws_stage = 0, ws_acc = 0, ws_bytes = 0;

  std::array<std::vector<float>, 2> root_cfv;
  DiscountFactors df;
  uint32_t iteration = 0;
  std::array<std::vector<float>, 2> equity;

  Impl(const ActionTree& t, std::vector<Card> board, std::array<PrivateHands, 2> hands, CpuSolverOptions o);

  static LayoutOptions layout_options(const CpuSolverOptions& o) {
    LayoutOptions l;
    l.chunk_size = 0;
    l.scratch_ring = 0;
    l.use_isomorphism = o.use_isomorphism;
    l.terminal_lanes = 1;
    l.river_scratch = false;
    return l;
  }

  // ---- Addressing ----
  float* scr(uint32_t n, int b, int row) {
    return arena.at<float>(scr_off[n] + size_t(b) * scr_bs[n] + size_t(row) * ss * sizeof(float));
  }
  float* reg(uint32_t n, int b) { return arena.at<float>(reg_off[n] + size_t(b) * strat_bs[n]); }
  float* cum(uint32_t n, int b) { return arena.at<float>(cum_off[n] + size_t(b) * strat_bs[n]); }
  // Reach of an upper (flop / turn) node instance for traverser p.
  float* upper_reach(int p, uint32_t n, int b) { return scr(owner[p][n], b, 0); }
  float* upper_cfv(uint32_t n, int b) { return scr(n, b, cfv_row(tree->node(n))); }
  Workspace workspace(int w) const {
    std::byte* base = pool->scratch(w).data();
    return {reinterpret_cast<float*>(base + ws_rows), reinterpret_cast<float*>(base + ws_stage),
            reinterpret_cast<double*>(base + ws_acc)};
  }

  // ---- Setup ----
  void build_upper_schedule();
  void build_batches();
  void build_iso_groups();
  void build_tasks();

  // ---- Traversal ----
  template <Mode M>
  void traverse(int p);
  template <Mode M>
  void top_item(int p, const Item& it, const Workspace& ws);
  template <Mode M>
  void bot_item(int p, const Item& it, const Workspace& ws);
  template <Mode M>
  void river_task(int p, const Task& task, const Workspace& ws);
  template <Mode M>
  void river_board(int p, const Batch& B, int rb, int turn, const Workspace& ws);
  void reduce_item(int p, const Item& it);
  // out[i] = float(acc[0][i] + sum_g acc[1 + g][perm_g[i]]) over the groups of `perm_ids`.
  void finalize_chance(int p, const double* acc, const std::vector<uint8_t>& perm_ids, float* out) const;
};

CpuSolver::Impl::Impl(const ActionTree& t, std::vector<Card> board, std::array<PrivateHands, 2> hands,
                      CpuSolverOptions o)
    : tree(&t),
      opts(o),
      root_board(std::move(board)),
      spot(t, std::move(hands), "CpuSolver"),
      layout(t, root_board, spot.hands, layout_options(o), isomorphic_outcomes, spot.weights),
      arena(layout.arena_bytes()) {
  if (opts.batch_rows < 0 || opts.river_segments < 0)
    throw std::invalid_argument("CpuSolver: batch_rows and river_segments must be >= 0");
  for (int p = 0; p < 2; ++p) rix.emplace_back(spot.hands[p], spot.hands[1 - p], layout.unique_river_boards());
  perms = hand_permutations(spot.hands);
  ss = size_t(layout.scratch_stride());
  s0 = t.config().initial_street;
  river_root = s0 == Street::kRiver;
  for (int p = 0; p < 2; ++p) nh[p] = spot.num_hands(p);

  const size_t n_nodes = t.size();
  reg_off.assign(n_nodes, 0);
  cum_off.assign(n_nodes, 0);
  strat_bs.assign(n_nodes, 0);
  scr_off.assign(n_nodes, 0);
  scr_bs.assign(n_nodes, 0);
  for (uint32_t n = 0; n < n_nodes; ++n) {
    const TreeNode& N = t.node(n);
    if (N.kind == NodeKind::kDecision) {
      const TreeLayout::Block r = layout.block(ArrayKind::kRegret, n, 0);
      const TreeLayout::Block c = layout.block(ArrayKind::kCumStrategy, n, 0);
      reg_off[n] = r.offset;
      cum_off[n] = c.offset;
      strat_bs[n] = r.board_stride;
    }
    if (N.street != Street::kRiver) {
      const TreeLayout::Block s = layout.block(ArrayKind::kScratch, n, 0);
      scr_off[n] = s.offset;
      scr_bs[n] = s.board_stride;
    }
  }
  for (int s = 0; s < kNumStreets; ++s) {
    if (Street(s) == Street::kRiver) break;
    mask[s].resize(size_t(layout.num_boards(Street(s))));
    for (int b = 0; b < layout.num_boards(Street(s)); ++b) mask[s][b] = detail::board_mask(layout, Street(s), b);
  }

  // Reach-row owners: a child of the traverser's own decision node has the parent's reach, so it reads the
  // parent's row instead of a copy (in the workspace: the parent's slot).
  build_batches();  // assigns river slots
  for (int p = 0; p < 2; ++p) {
    owner[p].assign(n_nodes, 0);
    for (uint32_t n = 0; n < n_nodes; ++n) {
      const TreeNode& N = t.node(n);
      const bool river = N.street == Street::kRiver;
      const uint32_t own = river ? slot[n] : n;
      if (N.parent < 0) {
        owner[p][n] = own;
        continue;
      }
      const TreeNode& P = t.node(uint32_t(N.parent));
      const bool alias = P.kind == NodeKind::kDecision && P.player == p;
      owner[p][n] = alias ? owner[p][uint32_t(N.parent)] : own;
    }
  }
  build_iso_groups();
  build_upper_schedule();
  build_tasks();

  // Batch lane tables (need owners): each batch's river terminals in id order, in lane groups of 8
  // (showdowns) / 16 (folds); a tail of at most 4 (8) uses the 4- (8-) lane kernel, padded.
  for (int p = 0; p < 2; ++p) {
    for (int kind = 0; kind < 2; ++kind) {
      const NodeKind nk = kind == 0 ? NodeKind::kShowdown : NodeKind::kFold;
      std::vector<std::vector<uint32_t>> per_batch(batches.size());
      for (uint32_t n = 0; n < n_nodes; ++n)
        if (t.node(n).street == Street::kRiver && t.node(n).kind == nk) per_batch[batch_of[n]].push_back(n);
      const int wmax = kind == 0 ? 8 : 16;
      const uint32_t zero = uint32_t(max_rows), junk = uint32_t(max_rows + 1);
      for (size_t g = 0; g < batches.size(); ++g) {
        Lanes& L = kind == 0 ? batches[g].sd[p] : batches[g].fd[p];
        const std::vector<uint32_t>& mine = per_batch[g];
        for (size_t i = 0; i < mine.size();) {
          const size_t left = mine.size() - i;
          const int w = left <= 4 ? 4 : left <= 8 ? 8 : wmax;
          L.groups.push_back({w, uint32_t(L.in.size())});
          for (int l = 0; l < w; ++l, ++i) {
            const bool real = i < mine.size();
            L.in.push_back(real ? owner[p][mine[i]] : zero);
            L.out.push_back(real ? slot[mine[i]] : junk);
            L.pay.push_back(real ? spot.payoff[p][mine[i]] : 0.f);
          }
        }
      }
    }
  }

  // Workspace.
  auto align = [](size_t b) { return round_up(b, kCacheLine); };
  ws_rows = 0;
  ws_stage = ws_rows + align(size_t(max_rows + 2) * ss * sizeof(float));
  ws_acc = ws_stage + align(ss * sizeof(float));
  ws_bytes = ws_acc + align(size_t(std::max(max_roots, 1)) * size_t(1 + gmax) * ss * sizeof(double));

  // Pool size: the requested count, capped by the widest level of the traversal. A spot with one river task
  // and no wider upper level (a river root, a tiny turn tree) gains nothing from a team, and idle
  // participants would only pay wake-up and barrier costs per level. The work decomposition above does not
  // depend on the pool size, so neither do the results.
  size_t width = std::max(tasks.size(), reduce_items.size());
  for (int p = 0; p < 2; ++p)
    for (const auto* levels : {&top[p], &bot[p]})
      for (const auto& level : *levels) width = std::max(width, level.size());
  const int requested = opts.num_threads > 0 ? opts.num_threads : default_thread_count();
  ThreadPoolOptions po;
  po.num_threads = int(std::min(size_t(requested), std::max(width, size_t(1))));
  po.scratch_bytes = ws_bytes;
  po.qos = opts.qos;
  pool = std::make_unique<ThreadPool>(po);

  for (int p = 0; p < 2; ++p) root_cfv[p].assign(size_t(nh[p]), 0.f);
}

void CpuSolver::Impl::build_batches() {
  const size_t n_nodes = tree->size();
  slot.assign(n_nodes, UINT32_MAX);
  batch_of.assign(n_nodes, UINT32_MAX);
  // River subtree roots, ascending id.
  std::vector<uint32_t> roots;
  for (uint32_t n = 0; n < n_nodes; ++n) {
    const TreeNode& N = tree->node(n);
    if (N.street != Street::kRiver) continue;
    if (N.parent < 0 || tree->node(uint32_t(N.parent)).street != Street::kRiver) roots.push_back(n);
  }
  // Subtree sizes.
  std::vector<uint32_t> stack;
  auto subtree = [&](uint32_t r, std::vector<uint32_t>& out) {
    stack.assign(1, r);
    while (!stack.empty()) {
      const uint32_t n = stack.back();
      stack.pop_back();
      out.push_back(n);
      for (uint32_t c : tree->children(n)) stack.push_back(c);
    }
  };
  const int target = opts.batch_rows > 0 ? opts.batch_rows : kDefaultBatchRows;
  std::vector<uint32_t> members, nodes;
  Batch cur;
  auto flush = [&] {
    if (cur.roots.empty()) return;
    std::sort(members.begin(), members.end());
    for (uint32_t i = 0; i < members.size(); ++i) {
      slot[members[i]] = i;
      batch_of[members[i]] = uint32_t(batches.size());
    }
    cur.rows = int(members.size());
    for (uint32_t n : members)
      if (tree->node(n).kind == NodeKind::kDecision) cur.dec.push_back(n);
    max_rows = std::max(max_rows, cur.rows);
    max_roots = std::max(max_roots, int(cur.roots.size()));
    batches.push_back(std::move(cur));
    cur = Batch();
    members.clear();
  };
  for (uint32_t r : roots) {
    nodes.clear();
    subtree(r, nodes);
    if (!cur.roots.empty() &&
        (members.size() + nodes.size() > size_t(target) || int(cur.roots.size()) >= kMaxRootsPerBatch))
      flush();
    cur.roots.push_back(r);
    const int32_t parent = tree->node(r).parent;
    cur.root_parent.push_back(parent);
    cur.root_index.push_back(uint32_t(n_roots++));
    all_root_parent.push_back(parent);
    members.insert(members.end(), nodes.begin(), nodes.end());
  }
  flush();
}

void CpuSolver::Impl::build_iso_groups() {
  for (int c = 0; c < 2; ++c) {
    const Street s = Street(c);
    if (s < s0) continue;
    const int nb = layout.num_boards(s);
    grp_perm[c].assign(size_t(nb), {});
    child_grps[c].assign(size_t(layout.num_boards(Street(c + 1))), {});
    for (int b = 0; b < nb; ++b) {
      const ChanceOutcomes& oc = layout.outcomes(s, b);
      const int first = layout.child_boards(s, b).first;
      for (const IsoChild& iso : oc.iso) {
        auto& g = grp_perm[c][b];
        auto it = std::find(g.begin(), g.end(), iso.perm_id);
        const uint8_t gi = uint8_t(it - g.begin());
        if (it == g.end()) g.push_back(iso.perm_id);
        child_grps[c][size_t(first + iso.rep)].push_back(gi);
      }
      gmax = std::max(gmax, int(grp_perm[c][b].size()));
    }
  }
}

void CpuSolver::Impl::build_upper_schedule() {
  const size_t n_nodes = tree->size();
  int maxd = -1;
  for (uint32_t n = 0; n < n_nodes; ++n)
    if (tree->node(n).street != Street::kRiver) maxd = std::max(maxd, int(tree->node(n).depth));
  for (int p = 0; p < 2; ++p) {
    top[p].assign(size_t(maxd + 1), {});
    bot[p].assign(size_t(maxd + 1), {});
    for (uint32_t n = 0; n < n_nodes; ++n) {
      const TreeNode& N = tree->node(n);
      if (N.street == Street::kRiver) continue;
      const bool pull = N.parent >= 0 && tree->node(uint32_t(N.parent)).kind == NodeKind::kChance;
      const bool push = N.kind == NodeKind::kDecision && N.player != p;
      // Turn chance nodes get their values from the river tasks.
      const bool up = N.kind != NodeKind::kChance || N.street == Street::kFlop;
      for (int b = 0; b < layout.num_boards(N.street); ++b) {
        if (pull || push) top[p][N.depth].push_back({n, b});
        if (up) bot[p][N.depth].push_back({n, b});
      }
    }
  }
}

void CpuSolver::Impl::build_tasks() {
  // Bigger batches first, so the dynamic schedule ends on small tasks.
  std::vector<uint32_t> order(batches.size());
  for (uint32_t g = 0; g < order.size(); ++g) order[g] = g;
  std::stable_sort(order.begin(), order.end(),
                   [&](uint32_t a, uint32_t b) { return batches[a].rows > batches[b].rows; });
  if (river_root) {
    segments = 1;
    for (uint32_t g : order) tasks.push_back({g, 0, -1});
    return;
  }
  const int nt = layout.num_boards(Street::kTurn);
  int min_rivers = 1 << 30;
  for (int t = 0; t < nt; ++t) {
    const auto [c0, c1] = layout.child_boards(Street::kTurn, t);
    min_rivers = std::min(min_rivers, c1 - c0);
  }
  const int nb = int(batches.size());
  int S = opts.river_segments;
  if (S == 0) S = std::max(1, (kMinRiverTasks + nt * nb - 1) / (nt * nb));
  segments = std::max(1, std::min(S, min_rivers));
  for (uint32_t g : order)
    for (int t = 0; t < nt; ++t)
      for (int s = 0; s < segments; ++s) tasks.push_back({g, uint32_t(s), t});
  if (segments > 1) {
    partial.assign(size_t(nt) * size_t(segments) * size_t(n_roots) * size_t(1 + gmax) * ss, 0.0);
    for (int r = 0; r < n_roots; ++r)
      for (int t = 0; t < nt; ++t) reduce_items.push_back({uint32_t(r), t});
  }
}

// ---------------------------------------------------------------------------------------------------------
// Traversal
// ---------------------------------------------------------------------------------------------------------

void CpuSolver::Impl::finalize_chance(int p, const double* acc, const std::vector<uint8_t>& perm_ids,
                                      float* out) const {
  const int nt = nh[p];
  if (perm_ids.empty()) {
    for (int i = 0; i < nt; ++i) out[i] = float(acc[i]);
    return;
  }
  for (int i = 0; i < nt; ++i) {
    double v = acc[i];
    for (size_t g = 0; g < perm_ids.size(); ++g) v += acc[(1 + g) * ss + perms.get(p, perm_ids[g])[i]];
    out[i] = float(v);
  }
}

template <Mode M>
void CpuSolver::Impl::top_item(int p, const Item& it, const Workspace& ws) {
  const uint32_t n = it.node;
  const int b = it.board;
  const TreeNode& N = tree->node(n);
  const int o = 1 - p, no = nh[o];
  if (N.parent >= 0 && tree->node(uint32_t(N.parent)).kind == NodeKind::kChance) {
    // Child of a chance node: the parent's reach scaled by 1 / (cards that can still come).
    const uint32_t pn = uint32_t(N.parent);
    const TreeNode& P = tree->node(pn);
    const float scale = 1.0f / float(kNumCards - (3 + street_index(P.street)) - 4);
    const CMapF src(upper_reach(p, pn, layout.parent_board(N.street, b)), no);
    MapF(scr(n, b, 0), no) = src * scale;
  }
  if (N.kind == NodeKind::kDecision && N.player == o) {
    const auto kids = tree->children(n);
    float* child[kMaxActions];
    for (int a = 0; a < N.num_children; ++a) child[a] = scr(kids[a], b, 0);
    const float* src = M == Mode::kTrain ? reg(n, b) : cum(n, b);
    push_opp<M>(src, size_t(layout.strategy_stride(o)), N.num_children, no, upper_reach(p, n, b), child);
  }
}

template <Mode M>
void CpuSolver::Impl::bot_item(int p, const Item& it, const Workspace& ws) {
  const uint32_t n = it.node;
  const int b = it.board;
  const TreeNode& N = tree->node(n);
  const int nt = nh[p];
  switch (N.kind) {
    case NodeKind::kFold:  // flop / turn fold: f64 inclusion-exclusion (rare; RefSolver's rounding)
      detail::fold_f64(spot, p, mask[street_index(N.street)][size_t(b)], upper_reach(p, n, b),
                       spot.payoff_d[p][n], scr(n, b, 0), ws.stage);
      return;
    case NodeKind::kShowdown:
      return;  // only on the river
    case NodeKind::kChance: {  // flop chance node: sum over the turn cards in order, plus isomorphic cards
      const uint32_t child = tree->children(n)[0];
      const auto [c0, c1] = layout.child_boards(N.street, b);
      const auto& perm_ids = grp_perm[street_index(N.street)][size_t(b)];
      const size_t rows = 1 + perm_ids.size();
      double* acc = ws.acc;
      for (size_t r = 0; r < rows; ++r) MapD(acc + r * ss, nt).setZero();
      const auto& cg = child_grps[street_index(N.street)];
      for (int cb = c0; cb < c1; ++cb) {
        const auto v = CMapF(upper_cfv(child, cb), nt).cast<double>();
        MapD(acc, nt) += v;
        for (uint8_t g : cg[size_t(cb)]) MapD(acc + (1 + g) * ss, nt) += v;
      }
      finalize_chance(p, acc, perm_ids, scr(n, b, 1));
      return;
    }
    case NodeKind::kDecision: {
      const auto kids = tree->children(n);
      const float* cfv[kMaxActions];
      for (int a = 0; a < N.num_children; ++a) cfv[a] = upper_cfv(kids[a], b);
      float* out = scr(n, b, 0);
      if (N.player == p)
        trav_update<M>(reg(n, b), cum(n, b), size_t(layout.strategy_stride(p)), N.num_children, nt, cfv, out, df);
      else
        opp_sum(N.num_children, nt, cfv, out);
      return;
    }
  }
}

template <Mode M>
void CpuSolver::Impl::river_board(int p, const Batch& B, int rb, int turn, const Workspace& ws) {
  const int o = 1 - p, nt = nh[p], no = nh[o];
  float* rows = ws.rows;
  auto row = [&](uint32_t s) { return rows + size_t(s) * ss; };

  // Roots: reach from the turn chance node (scaled by 1/44), or the opponent's initial weights.
  for (size_t j = 0; j < B.roots.size(); ++j) {
    float* dst = row(slot[B.roots[j]]);
    const int32_t parent = B.root_parent[j];
    if (parent >= 0) {
      const float scale = 1.0f / float(kNumCards - 4 - 4);
      MapF(dst, no) = CMapF(upper_reach(p, uint32_t(parent), turn), no) * scale;
    } else {
      std::memcpy(dst, spot.weights[o].data(), size_t(no) * sizeof(float));
    }
  }

  // Top-down: the opponent's nodes push sigma * reach to their children.
  const size_t st_o = size_t(layout.strategy_stride(o));
  for (const uint32_t n : B.dec) {
    const TreeNode& N = tree->node(n);
    if (N.player != o) continue;
    const auto kids = tree->children(n);
    float* child[kMaxActions];
    for (int a = 0; a < N.num_children; ++a) child[a] = row(slot[kids[a]]);
    const float* src = M == Mode::kTrain ? reg(n, rb) : cum(n, rb);
    push_opp<M>(src, st_o, N.num_children, no, row(owner[p][n]), child);
  }

  // Terminals: lanes across the batch's showdowns / folds on this board.
  const int ub = layout.river_unique_index(rb);
  const RiverTerminalIndex& ix = rix[size_t(p)];
  {
    const Lanes& L = B.sd[p];
    const float* in[16];
    float* out[16];
    for (const auto& [w, first] : L.groups) {
      for (int l = 0; l < w; ++l) {
        in[l] = row(L.in[first + l]);
        out[l] = row(L.out[first + l]);
      }
      if (w == 8) showdown_scan<8>(ix, ub, in, &L.pay[first], out);
      else showdown_scan<4>(ix, ub, in, &L.pay[first], out);
    }
  }
  {
    const Lanes& L = B.fd[p];
    const float* in[16];
    float* out[16];
    for (const auto& [w, first] : L.groups) {
      for (int l = 0; l < w; ++l) {
        in[l] = row(L.in[first + l]);
        out[l] = row(L.out[first + l]);
      }
      if (w == 16) fold_scan<16>(ix, ub, in, &L.pay[first], out);
      else if (w == 8) fold_scan<8>(ix, ub, in, &L.pay[first], out);
      else fold_scan<4>(ix, ub, in, &L.pay[first], out);
    }
  }

  // Bottom-up.
  const size_t st_p = size_t(layout.strategy_stride(p));
  for (auto it = B.dec.rbegin(); it != B.dec.rend(); ++it) {
    const uint32_t n = *it;
    const TreeNode& N = tree->node(n);
    const auto kids = tree->children(n);
    const float* cfv[kMaxActions];
    for (int a = 0; a < N.num_children; ++a) cfv[a] = row(slot[kids[a]]);
    float* out = row(slot[n]);
    if (N.player == p)
      trav_update<M>(reg(n, rb), cum(n, rb), st_p, N.num_children, nt, cfv, out, df);
    else
      opp_sum(N.num_children, nt, cfv, out);
  }
}

template <Mode M>
void CpuSolver::Impl::river_task(int p, const Task& task, const Workspace& ws) {
  const Batch& B = batches[task.batch];
  const int nt = nh[p];
  if (river_root) {  // single board, single root (node 0)
    river_board<M>(p, B, 0, -1, ws);
    std::memcpy(root_cfv[p].data(), ws.rows + size_t(slot[0]) * ss, size_t(nt) * sizeof(float));
    return;
  }
  const int t = task.turn;
  const auto [c0, c1] = layout.child_boards(Street::kTurn, t);
  const int len = c1 - c0;
  const int rb0 = c0 + int(int64_t(len) * task.seg / segments), rb1 = c0 + int(int64_t(len) * (task.seg + 1) / segments);
  const auto& perm_ids = grp_perm[1][size_t(t)];
  const size_t groups = 1 + perm_ids.size();
  const size_t root_stride = size_t(1 + gmax) * ss;  // doubles per root in ws.acc
  for (size_t j = 0; j < B.roots.size(); ++j)
    for (size_t g = 0; g < groups; ++g) MapD(ws.acc + j * root_stride + g * ss, nt).setZero();
  const auto& cg = child_grps[1];
  for (int rb = rb0; rb < rb1; ++rb) {
    river_board<M>(p, B, rb, t, ws);
    for (size_t j = 0; j < B.roots.size(); ++j) {
      const auto v = CMapF(ws.rows + size_t(slot[B.roots[j]]) * ss, nt).cast<double>();
      double* acc = ws.acc + j * root_stride;
      MapD(acc, nt) += v;
      for (uint8_t g : cg[size_t(rb)]) MapD(acc + (1 + g) * ss, nt) += v;
    }
  }
  for (size_t j = 0; j < B.roots.size(); ++j) {
    const double* acc = ws.acc + j * root_stride;
    if (segments == 1) {
      finalize_chance(p, acc, perm_ids, scr(uint32_t(B.root_parent[j]), t, 1));
    } else {
      double* dst = partial.data() +
                    ((size_t(t) * size_t(segments) + task.seg) * size_t(n_roots) + B.root_index[j]) * root_stride;
      for (size_t g = 0; g < groups; ++g) std::memcpy(dst + g * ss, acc + g * ss, size_t(nt) * sizeof(double));
    }
  }
}

void CpuSolver::Impl::reduce_item(int p, const Item& it) {
  // Sum of the segments' partial sums in segment order, then the isomorphic groups.
  const uint32_t r = it.node;
  const int t = it.board;
  const int nt = nh[p];
  const auto& perm_ids = grp_perm[1][size_t(t)];
  const size_t groups = 1 + perm_ids.size();
  const size_t root_stride = size_t(1 + gmax) * ss;
  double* first = partial.data() + (size_t(t) * size_t(segments) * size_t(n_roots) + r) * root_stride;
  for (int s = 1; s < segments; ++s) {
    const double* src = partial.data() + ((size_t(t) * size_t(segments) + size_t(s)) * size_t(n_roots) + r) * root_stride;
    for (size_t g = 0; g < groups; ++g)
      for (int i = 0; i < nt; ++i) first[g * ss + i] += src[g * ss + i];
  }
  finalize_chance(p, first, perm_ids, scr(uint32_t(all_root_parent[r]), t, 1));
}

template <Mode M>
void CpuSolver::Impl::traverse(int p) {
  const int o = 1 - p;
  if (!river_root) {
    float* r = scr(0, 0, 0);
    std::memcpy(r, spot.weights[o].data(), size_t(nh[o]) * sizeof(float));
  }
  const auto& tp = top[p];
  const auto& bp = bot[p];
  pool->team([&](Team& team) {
    for (const auto& level : tp) {
      if (level.empty()) continue;
      team.for_each(0, level.size(), 0, [&](size_t b, size_t e, int w) {
        const Workspace ws = workspace(w);
        for (size_t i = b; i < e; ++i) top_item<M>(p, level[i], ws);
      });
    }
    team.for_each(0, tasks.size(), 1, [&](size_t i, int w) { river_task<M>(p, tasks[i], workspace(w)); });
    if (!reduce_items.empty())
      team.for_each(0, reduce_items.size(), 0, [&](size_t i, int) { reduce_item(p, reduce_items[i]); });
    for (auto lv = bp.rbegin(); lv != bp.rend(); ++lv) {
      const auto& level = *lv;
      if (level.empty()) continue;
      team.for_each(0, level.size(), 0, [&](size_t b, size_t e, int w) {
        const Workspace ws = workspace(w);
        for (size_t i = b; i < e; ++i) bot_item<M>(p, level[i], ws);
      });
    }
  });
  if (!river_root) std::memcpy(root_cfv[p].data(), upper_cfv(0, 0), size_t(nh[p]) * sizeof(float));
}

// ---------------------------------------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------------------------------------

CpuSolver::CpuSolver(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
                     CpuSolverOptions opts)
    : impl_(std::make_unique<Impl>(tree, std::move(board), std::move(hands), opts)) {}

CpuSolver::~CpuSolver() = default;

int CpuSolver::num_threads() const { return impl_->pool->num_threads(); }
uint32_t CpuSolver::iterations() const { return impl_->iteration; }

void CpuSolver::iterate(int n) {
  Impl& s = *impl_;
  for (int k = 0; k < n; ++k) {
    s.df = discount_factors(s.opts.dcfr, s.iteration);
    s.traverse<Mode::kTrain>(0);
    s.traverse<Mode::kTrain>(1);
    ++s.iteration;
  }
}

std::array<double, 2> CpuSolver::best_response_values() {
  Impl& s = *impl_;
  std::array<double, 2> br{};
  for (int p = 0; p < 2; ++p) {
    s.traverse<Mode::kBestResponse>(p);
    for (int i = 0; i < s.nh[p]; ++i) br[p] += double(s.spot.weights[p][i]) * double(s.root_cfv[p][i]);
  }
  return br;
}

RootValues CpuSolver::root_values() {
  Impl& s = *impl_;
  if (s.equity[0].empty()) s.equity = detail::root_equities(s.spot, s.root_board);
  for (int p = 0; p < 2; ++p) s.traverse<Mode::kAverage>(p);
  return detail::make_root_values(s.spot, s.root_cfv, s.equity, s.tree->config().starting_pot);
}

const ActionTree& CpuSolver::tree() const { return *impl_->tree; }
const TreeLayout& CpuSolver::layout() const { return impl_->layout; }
const std::vector<Hole>& CpuSolver::hands(int p) const { return impl_->spot.hands[p]; }
const std::vector<float>& CpuSolver::initial_weights(int p) const { return impl_->spot.weights[p]; }
double CpuSolver::num_combinations() const { return impl_->spot.num_combinations; }

void CpuSolver::average_strategy(NodeRef at, float* out) const {
  detail::arena_average_strategy(impl_->layout, impl_->arena, num_hands(tree().node(at.node).player), at, out);
}
void CpuSolver::current_strategy(NodeRef at, float* out) const {
  detail::arena_current_strategy(impl_->layout, impl_->arena, num_hands(tree().node(at.node).player), at, out);
}
void CpuSolver::set_average_strategy(NodeRef at, const float* strategy) {
  detail::arena_set_average_strategy(impl_->layout, impl_->arena, impl_->spot, at, strategy);
}

size_t CpuSolver::arena_bytes() const { return impl_->arena.size(); }
size_t CpuSolver::memory_bytes() const {
  const Impl& s = *impl_;
  size_t b = s.arena.size() + s.partial.size() * sizeof(double) + size_t(s.pool->num_threads()) * s.ws_bytes;
  for (const RiverTerminalIndex& ix : s.rix)
    b += ix.concat_order().size() * 2 + ix.segments().size() * 2 + ix.lookups().size() * sizeof(TravLookup);
  return b;
}

const Arena& CpuSolver::arena() const { return impl_->arena; }
int CpuSolver::num_river_batches() const { return int(impl_->batches.size()); }
int CpuSolver::river_segments() const { return impl_->segments; }
int CpuSolver::num_river_tasks() const { return int(impl_->tasks.size()); }

}  // namespace gs
