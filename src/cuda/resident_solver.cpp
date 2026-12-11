#include "cuda/resident_solver.hpp"

#include <cuda_runtime_api.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include "core/cpu_engine.hpp"
#include "core/solver_common.hpp"
#include "cuda/cuda_device.hpp"  // memory_reserve
#include "cuda/kernels.h"
#include "cuda/launch.h"
#include "cuda/resident.h"
#include "hybrid/device_memory.hpp"
#include "hybrid/program_builder.hpp"

namespace gs::cuda {

namespace {

[[noreturn]] void fail(cudaError_t e, const std::string& what) {
  throw std::runtime_error("ResidentSolver (CUDA): " + what + ": " + cudaGetErrorName(e) + " (" + cudaGetErrorString(e) +
                           ")");
}
void check(cudaError_t e, const char* what) {
  if (e != cudaSuccess) fail(e, what);
}
std::string mib(size_t b) { return std::to_string((b + (size_t(1) << 20) - 1) >> 20) + " MiB"; }

struct DevMem {
  std::byte* p = nullptr;
  size_t n = 0;
  DevMem() = default;
  DevMem(const DevMem&) = delete;
  DevMem& operator=(const DevMem&) = delete;
  ~DevMem() {
    if (p) cudaFree(p);
  }
  void alloc(size_t bytes, size_t& total) {
    if (!bytes) return;
    if (const cudaError_t e = cudaMalloc(reinterpret_cast<void**>(&p), bytes)) {
      (void)cudaGetLastError();
      fail(e, "allocating " + mib(bytes) + " of device memory");
    }
    n = bytes;
    total += bytes;
  }
  template <class T>
  T* as() const {
    return reinterpret_cast<T*>(p);
  }
};

template <class T>
void upload(DevMem& m, const std::vector<T>& v, size_t& total) {
  static_assert(std::is_trivially_copyable_v<T>);
  m.alloc(v.size() * sizeof(T), total);
  if (!v.empty()) check(cudaMemcpy(m.p, v.data(), v.size() * sizeof(T), cudaMemcpyHostToDevice), "uploading tables");
}

constexpr uint32_t kTableIterations = 1024;  // DCFR factors uploaded per chunk of iterations

detail::CpuEngine make_engine(const ActionTree& t, std::vector<Card> board, std::array<PrivateHands, 2> hands,
                              const ResidentSolverOptions& o) {
  CpuSolverOptions c;
  c.use_isomorphism = o.use_isomorphism;
  c.dcfr = o.dcfr;
  c.num_threads = 1;  // the host engine only lays out the arena and the schedules; it never traverses
  return detail::CpuEngine(t, std::move(board), std::move(hands), c, "ResidentSolver");
}

}  // namespace

struct ResidentSolver::Impl {
  ResidentSolverOptions opts;
  detail::CpuEngine eng;
  DeviceInfo info;
  std::unique_lock<std::mutex> gate;  // the process-wide setup gate (hybrid/device_memory.hpp)
  size_t bytes = 0, needed = 0;
  int lanes = 0, threads = 256, blocks = 0;
  bool raked = false;
  uint32_t out_stride = 0, ws_floats = 0;
  size_t n_items = 0;
  uint32_t iteration = 0;
  bool host_newer = false;  // state_arena() handed out the host arena: copy it to the device before use
  bool table_valid = false;  // the device factor table holds [table_base, table_base + kTableIterations)
  uint32_t table_base = 0;

  // Reports the device memory as freed to the process ledger once every DevMem below has freed it (members are
  // destroyed in reverse order, so this one goes last).
  struct LedgerRelease {
    size_t n = 0;
    ~LedgerRelease() {
      if (n) hybrid::DeviceMemoryLedger::process().freed(n);
    }
  } counted;
  // Device buffers.
  DevMem arena, out, ws, counter, table, cur, ctr, board_index, items, grp_begin, grp_list;
  std::array<DevMem, 2> progs, decs, childs, terms, t_order, t_seg, t_lookups, t_same;
  std::array<DevMem, 2> ops, child_off, perm, opp_cards, opp_mask, trav_cards, trav_mask, same, card_begin, card_hands,
      weights;  // weights[p]: the opponent's initial weights (traverser p's root reach)
  std::array<uint32_t, 2> concat_stride{};
  struct Level {
    uint32_t begin = 0, end = 0;
  };
  std::array<std::vector<Level>, 2> top, bot;  // [traverser]: top-down levels (in order), bottom-up (in order)
  std::array<Level, 2> chance;                 // [traverser]: the river chance sums
  std::array<Level, 2> folds;                  // [traverser]: every fold of the upper streets (one launch)
  cudaStream_t stream = nullptr;
  cudaStream_t side = nullptr;                      // the folds run here, beside the river kernel
  cudaEvent_t fork_ev = nullptr, join_ev = nullptr;
  cudaGraph_t graph = nullptr;
  cudaGraphExec_t exec = nullptr;
  int launches = 0;
  std::array<std::vector<float>, 2> root_cfv, equity;
  std::vector<float> host_table;

  Impl(const ActionTree& t, std::vector<Card> board, std::array<PrivateHands, 2> hands, ResidentSolverOptions o)
      : opts(o), eng(make_engine(t, std::move(board), std::move(hands), o)) {
    if (eng.river_root) throw std::invalid_argument("ResidentSolver: river roots are not supported (use cpu)");
    threads = opts.gpu_threads ? opts.gpu_threads : 256;
    if (threads % 32 || threads < 64 || threads > 1024)
      throw std::invalid_argument("ResidentSolver: gpu_threads must be a multiple of 32 in [64, 1024]");
    if (opts.gpu_lanes != 0 && opts.gpu_lanes != 1 && opts.gpu_lanes != 2 && opts.gpu_lanes != 4)
      throw std::invalid_argument("ResidentSolver: gpu_lanes must be 0, 1, 2 or 4");
    if (opts.gpu_blocks < 0) throw std::invalid_argument("ResidentSolver: gpu_blocks must be >= 0");
    for (const TreeNode& N : eng.tree->nodes())
      if (N.kind == NodeKind::kDecision && N.num_children > kMaxActions)
        throw std::logic_error("ResidentSolver: too many actions");
    if (eng.gmax > 8) throw std::logic_error("ResidentSolver: too many isomorphic groups");
    for (int p = 0; p < 2; ++p) root_cfv[size_t(p)].assign(size_t(eng.nh[size_t(p)]), 0.f);
    if (device_count() < 1) throw std::runtime_error("ResidentSolver: no CUDA device");
    gate = hybrid::DeviceMemoryLedger::process().setup();
    check(device_info(0, &info), "querying the device");
    setup();
    hybrid::DeviceMemoryLedger::process().allocated(bytes);
    counted.n = bytes;
    gate.unlock();
  }
  ~Impl() {
    if (stream) cudaStreamSynchronize(stream);
    if (exec) cudaGraphExecDestroy(exec);
    if (graph) cudaGraphDestroy(graph);
    if (side) cudaStreamSynchronize(side);
    if (fork_ev) cudaEventDestroy(fork_ev);
    if (join_ev) cudaEventDestroy(join_ev);
    if (side) cudaStreamDestroy(side);
    if (stream) cudaStreamDestroy(stream);
  }

  void setup();
  void build_upper(int p, std::vector<UpOp>& O, std::vector<uint64_t>& C);
  size_t scr(uint32_t n, int b, int row) const {
    return eng.scr_off[n] + size_t(b) * eng.scr_bs[n] + size_t(row) * eng.ss * sizeof(float);
  }
  size_t reach_row(int p, uint32_t n, int b) const { return scr(eng.owner[size_t(p)][n], b, 0); }
  size_t cfv_row_of(uint32_t n, int b) const { return scr(n, b, cfv_row(eng.tree->node(n))); }

  UpArgs up_args(int p) const;
  void enqueue_traversal(int p, int mode);
  void enqueue_iteration();
  void ensure_graph();
  void upload_if_host_newer();
  void download_all() const;
  void root_row(int p);
  // Copies [off, off + n) of the device arena into the host arena (or back). On the working stream and waited
  // for: the streams are non-blocking (they do not wait for the legacy default stream), and a cudaMemcpy from
  // pageable memory may return before its DMA has landed, so a kernel queued next could read stale rows (as
  // CudaDevice's locked-row upload, cuda_device.cpp). On the stream, a copy back also follows every queued kernel.
  void to_host(size_t off, size_t n) const {
    check(cudaMemcpyAsync(const_cast<std::byte*>(eng.arena.data()) + off, arena.p + off, n, cudaMemcpyDeviceToHost,
                          stream),
          "copying rows to the host");
    check(cudaStreamSynchronize(stream), "copying rows to the host");
  }
  void to_device(size_t off, size_t n) {
    check(cudaMemcpyAsync(arena.p + off, eng.arena.data() + off, n, cudaMemcpyHostToDevice, stream),
          "copying rows to the device");
    check(cudaStreamSynchronize(stream), "copying rows to the device");
  }
};

void ResidentSolver::Impl::build_upper(int p, std::vector<UpOp>& O, std::vector<uint64_t>& C) {
  const ActionTree& tree = *eng.tree;
  const TreeLayout& L = eng.layout;
  const int o = 1 - p;
  // Top-down levels (CpuEngine::top_item), in depth order.
  for (const auto& level : eng.top[size_t(p)]) {
    Level lv{uint32_t(O.size()), 0};
    for (const detail::CpuEngine::Item& it : level) {
      const uint32_t n = it.node;
      const int b = it.board;
      const TreeNode& N = tree.node(n);
      UpOp op;
      op.kind = kUpTop;
      op.row = scr(n, b, 0);
      if (N.parent >= 0 && tree.node(uint32_t(N.parent)).kind == NodeKind::kChance) {
        const uint32_t pn = uint32_t(N.parent);
        const TreeNode& P = tree.node(pn);
        op.flags |= kUpPull;
        op.scale = 1.0f / float(kNumCards - (3 + street_index(P.street)) - 4);
        op.pull_src = reach_row(p, pn, L.parent_board(N.street, b));
      }
      if (N.kind == NodeKind::kDecision && N.player == o) {
        op.flags |= kUpPush;
        op.reach = reach_row(p, n, b);
        if ((op.flags & kUpPull) && op.reach != op.row) throw std::logic_error("ResidentSolver: pull / push rows");
        op.reg = eng.reg_off[n] + size_t(b) * eng.strat_bs[n];
        op.cum = eng.cum_off[n] + size_t(b) * eng.strat_bs[n];
        op.k = uint32_t(N.num_children);
        op.u = 1.0f / float(N.num_children);
        op.st = uint32_t(L.strategy_stride(o));
        op.child = uint32_t(C.size());
        for (const uint32_t c : tree.children(n)) C.push_back(scr(c, b, 0));
      }
      if (op.flags) O.push_back(op);
    }
    lv.end = uint32_t(O.size());
    if (lv.end > lv.begin) top[size_t(p)].push_back(lv);
  }
  // River chance sums (CpuEngine::offload_task + reduce_item with every river board on the device: one slot,
  // f64 in board order): one op per (subtree root, turn board).
  const int nt = L.num_boards(Street::kTurn);
  const int n_river = L.num_boards(Street::kRiver);
  chance[size_t(p)].begin = uint32_t(O.size());
  size_t item_base = 0;
  for (int t = 0; t < nt; ++t) {
    const auto [c0, c1] = eng.turn_rivers(t);
    for (int r = 0; r < eng.n_roots; ++r) {
      UpOp op;
      op.kind = kUpChance;
      op.flags = kUpSrcOutRows;
      op.src = (item_base + size_t(r)) * out_stride * sizeof(float);
      op.src_stride = size_t(eng.n_roots) * out_stride * sizeof(float);
      op.c0 = uint32_t(c0);
      op.c1 = uint32_t(c1);
      op.grp = uint32_t(c0);  // river section of the group CSR
      const auto& pid = eng.grp_perm[1][size_t(t)];
      op.n_groups = uint32_t(pid.size());
      for (size_t g = 0; g < pid.size(); ++g) op.perm[g] = pid[g];
      op.row = scr(uint32_t(eng.all_root_parent[size_t(r)]), t, 1);
      O.push_back(op);
    }
    item_base += size_t(c1 - c0) * size_t(eng.n_roots);
  }
  chance[size_t(p)].end = uint32_t(O.size());
  // Bottom-up levels (CpuEngine::bot_item), deepest first. A fold reads only its reach row (complete after
  // the top-down levels; its owner's row is overwritten only later, by the owner's own bottom-up op) and writes
  // only its own row (read only by its parent), so every fold of the traversal goes into one level of its own
  // that runs beside the river kernel: one serial f64 chain of latency instead of one per depth.
  std::vector<UpOp> fold_ops;
  std::vector<std::vector<UpOp>> bot_ops;
  const auto& bl = eng.bot[size_t(p)];
  for (auto lvl = bl.rbegin(); lvl != bl.rend(); ++lvl) {
    std::vector<UpOp>& LO = bot_ops.emplace_back();
    for (const detail::CpuEngine::Item& it : *lvl) {
      const uint32_t n = it.node;
      const int b = it.board;
      const TreeNode& N = tree.node(n);
      UpOp op;
      switch (N.kind) {
        case NodeKind::kShowdown: continue;  // only on the river
        case NodeKind::kFold:
          op.kind = kUpFold;
          op.reach = reach_row(p, n, b);
          op.row = scr(n, b, 0);
          op.payoff = eng.spot.payoff_d[size_t(p)][n];
          op.mask = eng.mask[size_t(street_index(N.street))][size_t(b)];
          fold_ops.push_back(op);
          continue;
        case NodeKind::kChance: {  // flop chance node: f64 over the turn boards, isomorphic groups
          const uint32_t child = tree.children(n)[0];
          const auto [c0, c1] = L.child_boards(N.street, b);
          op.kind = kUpChance;
          op.src = cfv_row_of(child, c0);
          op.src_stride = eng.scr_bs[child];
          op.c0 = uint32_t(c0);
          op.c1 = uint32_t(c1);
          op.grp = uint32_t(n_river + c0);  // turn section of the group CSR
          const auto& pid = eng.grp_perm[size_t(street_index(N.street))][size_t(b)];
          op.n_groups = uint32_t(pid.size());
          for (size_t g = 0; g < pid.size(); ++g) op.perm[g] = pid[g];
          op.row = scr(n, b, 1);
          break;
        }
        case NodeKind::kDecision: {
          op.kind = N.player == p ? kUpTrav : kUpOpp;
          op.row = scr(n, b, 0);
          op.reg = eng.reg_off[n] + size_t(b) * eng.strat_bs[n];
          op.cum = eng.cum_off[n] + size_t(b) * eng.strat_bs[n];
          op.k = uint32_t(N.num_children);
          op.u = 1.0f / float(N.num_children);
          op.st = uint32_t(L.strategy_stride(N.player));
          op.child = uint32_t(C.size());
          for (const uint32_t c : tree.children(n)) C.push_back(cfv_row_of(c, b));
          break;
        }
      }
      LO.push_back(op);
    }
  }
  folds[size_t(p)].begin = uint32_t(O.size());
  O.insert(O.end(), fold_ops.begin(), fold_ops.end());
  folds[size_t(p)].end = uint32_t(O.size());
  for (const std::vector<UpOp>& LO : bot_ops) {
    if (LO.empty()) continue;
    const Level lv{uint32_t(O.size()), uint32_t(O.size() + LO.size())};
    O.insert(O.end(), LO.begin(), LO.end());
    bot[size_t(p)].push_back(lv);
  }
}

void ResidentSolver::Impl::setup() {
  check(cudaSetDevice(0), "cudaSetDevice");
  const TreeLayout& L = eng.layout;
  raked = eng.spot.raked;

  // Lanes (as HybridSolver::setup_gpu): the most that fit in shared memory.
  auto tg_bytes = [&](int p, int l) {
    return (size_t(eng.rix[size_t(p)].concat_stride() + 1) * size_t(l) * sizeof(float) + 15) / 16 * 16;
  };
  auto fits = [&](int l) {
    return tg_bytes(0, l) + 4096 <= info.max_smem_per_block && tg_bytes(1, l) + 4096 <= info.max_smem_per_block;
  };
  lanes = opts.gpu_lanes ? opts.gpu_lanes : fits(4) ? 4 : fits(2) ? 2 : 1;
  if (!fits(lanes)) throw std::runtime_error("ResidentSolver: shared memory exceeds the device limit (fewer gpu_lanes)");
  int max_threads = 0;
  check(river_max_threads(lanes, raked, &max_threads), "querying the river kernel");
  if (threads > max_threads)
    throw std::invalid_argument("ResidentSolver: gpu_threads exceeds the kernel's limit (" + std::to_string(max_threads) +
                                ")");
  const uint32_t cs = uint32_t(std::max(eng.rix[0].concat_stride(), eng.rix[1].concat_stride()));
  int per_sm = 0;  // also raises the training kernel's shared memory limit before any graph capture
  check(river_blocks_per_sm(lanes, raked, threads, cs, &per_sm), "querying the river kernel's occupancy");
  blocks = opts.gpu_blocks ? opts.gpu_blocks : std::max(1, per_sm * info.multiprocessors);

  // River programs (the hybrid's builder), items, output rows.
  hybrid::RiverTables T;
  uint32_t max_rows = 0;
  for (int p = 0; p < 2; ++p) hybrid::build_river_program(eng, p, lanes, T, max_rows);
  out_stride = uint32_t(round_up(size_t(std::max(eng.nh[0], eng.nh[1])), 16));
  ws_floats = max_rows * uint32_t(eng.ss);
  const int nt = L.num_boards(Street::kTurn);
  std::vector<hybrid::RiverItem> it;
  for (int t = 0; t < nt; ++t)
    for (int rb = eng.turn_rivers(t).first; rb < eng.turn_rivers(t).second; ++rb)
      for (int r = 0; r < eng.n_roots; ++r) it.push_back({uint32_t(rb), uint32_t(t), uint32_t(r), uint32_t(rb)});
  n_items = it.size();
  const std::vector<uint16_t> bidx = L.river_board_index();

  // Upper programs.
  std::array<std::vector<UpOp>, 2> O;
  std::array<std::vector<uint64_t>, 2> C;
  for (int p = 0; p < 2; ++p) build_upper(p, O[size_t(p)], C[size_t(p)]);
  // Group CSR: river boards (turn -> river isomorphism), then turn boards (flop -> turn).
  std::vector<uint32_t> gb{0};
  std::vector<uint8_t> gl;
  const int n_river = L.num_boards(Street::kRiver);
  for (int c = 1; c >= 0; --c) {
    const int n = L.num_boards(Street(c + 1));
    const auto& cg = eng.child_grps[size_t(c)];
    for (int x = 0; x < n; ++x) {
      if (size_t(x) < cg.size())
        for (const uint8_t g : cg[size_t(x)]) gl.push_back(g);
      gb.push_back(uint32_t(gl.size()));
    }
  }
  if (gb.size() != size_t(n_river) + size_t(nt) + 1) throw std::logic_error("ResidentSolver: group CSR");
  // Hands for the folds; per-card lists of the opponent's hands.
  std::array<std::vector<uint8_t>, 2> cards;
  std::array<std::vector<uint64_t>, 2> masks;
  std::array<std::vector<uint32_t>, 2> cbeg;
  std::array<std::vector<uint16_t>, 2> chands;
  for (int q = 0; q < 2; ++q) {
    const auto& h = eng.spot.hands[size_t(q)];
    for (const Hole& x : h) {
      cards[size_t(q)].push_back(uint8_t(x.c1));
      cards[size_t(q)].push_back(uint8_t(x.c2));
    }
    masks[size_t(q)] = eng.spot.hand_mask[size_t(q)];
    cbeg[size_t(q)].assign(1, 0);
    for (int c = 0; c < kNumCards; ++c) {
      for (size_t j = 0; j < h.size(); ++j)
        if (h[j].c1 == c || h[j].c2 == c) chands[size_t(q)].push_back(uint16_t(j));
      cbeg[size_t(q)].push_back(uint32_t(chands[size_t(q)].size()));
    }
  }

  // The fits-in-VRAM check: every allocation below, before any of them.
  auto vbytes = [](const auto& v) { return v.size() * sizeof(v[0]); };
  needed = eng.arena.size() + n_items * out_stride * sizeof(float) + size_t(blocks) * ws_floats * sizeof(float) +
           vbytes(it) + vbytes(bidx) + vbytes(gb) + vbytes(gl) + kTableIterations * 4 * sizeof(float) + 1024;
  for (int p = 0; p < 2; ++p) {
    const size_t q = size_t(p);
    const RiverTerminalIndex& ix = eng.rix[q];
    needed += vbytes(T.progs[q]) + vbytes(T.decs[q]) + vbytes(T.child_rows[q]) + vbytes(T.terms[q]) +
              vbytes(ix.concat_order()) + vbytes(ix.segments()) + vbytes(ix.lookups()) + vbytes(ix.same_hand()) +
              vbytes(O[q]) + vbytes(C[q]) + vbytes(eng.perms.perm[q]) + vbytes(cards[0]) + vbytes(cards[1]) +
              vbytes(masks[0]) + vbytes(masks[1]) +
              vbytes(cbeg[q]) + vbytes(chands[q]) + vbytes(eng.spot.same_hand[q]) + vbytes(eng.spot.weights[q]);
  }
  size_t free_b = 0, total_b = 0;
  check(cudaMemGetInfo(&free_b, &total_b), "cudaMemGetInfo");
  const size_t reserve = CudaDevice::memory_reserve(total_b);
  size_t budget = free_b > reserve ? free_b - reserve : 0;
  if (opts.gpu_memory_budget && opts.gpu_memory_budget < budget) budget = opts.gpu_memory_budget;
  if (needed > budget)
    throw std::runtime_error("ResidentSolver: the tree needs " + mib(needed) + " of device memory, " + mib(budget) +
                             " available");

  // Allocations and uploads.
  arena.alloc(eng.arena.size(), bytes);
  check(cudaMemset(arena.p, 0, arena.n), "clearing the arena");  // = the host arena (zero, never written)
  out.alloc(n_items * out_stride * sizeof(float), bytes);
  ws.alloc(size_t(blocks) * ws_floats * sizeof(float), bytes);
  check(cudaMemset(ws.p, 0, ws.n), "clearing workspaces");  // zero rows stay zero
  counter.alloc(256, bytes);
  ctr.alloc(256, bytes);
  cur.alloc(256, bytes);
  table.alloc(kTableIterations * 4 * sizeof(float), bytes);
  upload(board_index, bidx, bytes);
  upload(items, it, bytes);
  upload(grp_begin, gb, bytes);
  upload(grp_list, gl.empty() ? std::vector<uint8_t>{0} : gl, bytes);
  for (int p = 0; p < 2; ++p) {
    const size_t q = size_t(p), o = size_t(1 - p);
    upload(progs[q], T.progs[q], bytes);
    upload(decs[q], T.decs[q], bytes);
    upload(childs[q], T.child_rows[q], bytes);
    upload(terms[q], T.terms[q], bytes);
    const RiverTerminalIndex& ix = eng.rix[q];
    upload(t_order[q], ix.concat_order(), bytes);
    upload(t_seg[q], ix.segments(), bytes);
    upload(t_lookups[q], ix.lookups(), bytes);
    upload(t_same[q], ix.same_hand(), bytes);
    concat_stride[q] = uint32_t(ix.concat_stride());
    upload(ops[q], O[q], bytes);
    upload(child_off[q], C[q].empty() ? std::vector<uint64_t>{0} : C[q], bytes);
    upload(perm[q], eng.perms.perm[q], bytes);
    upload(opp_cards[q], cards[o], bytes);
    upload(opp_mask[q], masks[o], bytes);
    upload(trav_cards[q], cards[q], bytes);
    upload(trav_mask[q], masks[q], bytes);
    upload(same[q], eng.spot.same_hand[q], bytes);
    upload(card_begin[q], cbeg[o], bytes);
    upload(card_hands[q], chands[o], bytes);
    upload(weights[q], eng.spot.weights[o], bytes);
  }
  check(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking), "creating a stream");
  check(cudaStreamCreateWithFlags(&side, cudaStreamNonBlocking), "creating a stream");
  check(cudaEventCreateWithFlags(&fork_ev, cudaEventDisableTiming), "creating an event");
  check(cudaEventCreateWithFlags(&join_ev, cudaEventDisableTiming), "creating an event");
  // The uploads and memsets above ran on the legacy default stream, which the non-blocking streams do not wait
  // for, and a pageable cudaMemcpy may return before its DMA lands: wait for all of them before any kernel.
  check(cudaDeviceSynchronize(), "finishing the uploads");
  // Launches per training iteration: begin + per traversal (root copy, top levels, counter memset, river, folds,
  // chance, bottom levels).
  launches = 1;
  for (int p = 0; p < 2; ++p)
    launches += 1 + int(top[size_t(p)].size()) + 2 + int(folds[size_t(p)].end > folds[size_t(p)].begin) + 1 +
                int(bot[size_t(p)].size());
}

UpArgs ResidentSolver::Impl::up_args(int p) const {
  const size_t q = size_t(p);
  UpArgs a;
  a.arena = arena.as<char>();
  a.out_rows = out.as<float>();
  a.ops = ops[q].as<UpOp>();
  a.child_off = child_off[q].as<uint64_t>();
  a.grp_begin = grp_begin.as<uint32_t>();
  a.grp_list = grp_list.as<uint8_t>();
  a.perm = perm[q].as<uint16_t>();
  a.perm_stride = uint32_t(eng.perms.stride);
  a.n_trav = uint32_t(eng.nh[q]);
  a.n_opp = uint32_t(eng.nh[1 - q]);
  a.opp_cards = opp_cards[q].as<uint8_t>();
  a.opp_mask = opp_mask[q].as<uint64_t>();
  a.trav_cards = trav_cards[q].as<uint8_t>();
  a.trav_mask = trav_mask[q].as<uint64_t>();
  a.same_hand = same[q].as<int16_t>();
  a.card_begin = card_begin[q].as<uint32_t>();
  a.card_hands = card_hands[q].as<uint16_t>();
  a.factors = cur.as<float>();
  return a;
}

void ResidentSolver::Impl::enqueue_traversal(int p, int mode) {
  const size_t q = size_t(p);
  // Root reach: the opponent's initial weights (CpuEngine::traverse).
  check(cudaMemcpyAsync(arena.p + scr(0, 0, 0), weights[q].p, size_t(eng.nh[1 - q]) * sizeof(float),
                        cudaMemcpyDeviceToDevice, stream),
        "copying the root reach");
  UpArgs a = up_args(p);
  for (const Level& lv : top[q]) {
    a.op_begin = lv.begin;
    a.op_end = lv.end;
    check(launch_up_level(mode, a, stream), "launching a top-down level");
  }
  GsRiverParams prm{};
  prm.n_trav = uint32_t(eng.nh[q]);
  prm.n_opp = uint32_t(eng.nh[1 - q]);
  prm.ss = uint32_t(eng.ss);
  prm.concat_stride = concat_stride[q];
  prm.item_begin = 0;
  prm.item_end = uint32_t(n_items);
  prm.out_stride = out_stride;
  prm.ws_floats = ws_floats;
  prm.root_scale = 1.0f / float(kNumCards - 4 - 4);
  prm.mode = uint32_t(mode);
  GsRiverArgs r{};
  r.reach_base = arena.as<const char>();
  r.strat_base = arena.as<char>();
  r.progs = progs[q].as<GsSubtreeProg>();
  r.decs = decs[q].as<GsDecOp>();
  r.child_rows = childs[q].as<uint32_t>();
  r.terms = terms[q].as<GsTermGroup>();
  r.items = items.as<GsRiverItem>();
  r.out = out.as<float>();
  r.workspace = ws.as<float>();
  r.counter = counter.as<uint32_t>();
  r.concat_order = t_order[q].as<uint16_t>();
  r.segments = t_seg[q].as<uint16_t>();
  r.lookups = t_lookups[q].as<GsTravLookup>();
  r.same_hand = t_same[q].as<int16_t>();
  r.board_index = board_index.as<uint16_t>();
  r.factors = mode == kResTrain ? cur.as<float>() : nullptr;
  // The folds on the side stream, concurrent with the river kernel (fork / join; in a capture these become
  // parallel graph branches).
  const bool fork = folds[q].end > folds[q].begin;
  if (fork) {
    check(cudaEventRecord(fork_ev, stream), "forking");
    check(cudaStreamWaitEvent(side, fork_ev, 0), "forking");
    a.op_begin = folds[q].begin;
    a.op_end = folds[q].end;
    check(launch_up_level(mode, a, side), "launching the folds");
    check(cudaEventRecord(join_ev, side), "joining");
  }
  check(launch_river_train(lanes, raked, threads, blocks, prm, r, stream), "launching river_train");
  if (fork) check(cudaStreamWaitEvent(stream, join_ev, 0), "joining");
  a.op_begin = chance[q].begin;
  a.op_end = chance[q].end;
  check(launch_up_level(mode, a, stream), "launching the chance sums");
  for (const Level& lv : bot[q]) {
    a.op_begin = lv.begin;
    a.op_end = lv.end;
    check(launch_up_level(mode, a, stream), "launching a bottom-up level");
  }
}

void ResidentSolver::Impl::enqueue_iteration() {
  check(launch_begin_iteration(table.as<float>(), ctr.as<uint32_t>(), cur.as<float>(), stream),
        "launching the iteration step");
  for (int p = 0; p < 2; ++p) enqueue_traversal(p, kResTrain);
}

void ResidentSolver::Impl::ensure_graph() {
  if (exec) return;
  check(cudaStreamBeginCapture(stream, cudaStreamCaptureModeThreadLocal), "starting a graph capture");
  try {
    enqueue_iteration();
  } catch (...) {
    cudaGraph_t g = nullptr;
    cudaStreamEndCapture(stream, &g);
    if (g) cudaGraphDestroy(g);
    (void)cudaGetLastError();
    throw;
  }
  cudaGraph_t g = nullptr;
  if (const cudaError_t e = cudaStreamEndCapture(stream, &g)) {
    if (g) cudaGraphDestroy(g);
    (void)cudaGetLastError();
    fail(e, "ending the graph capture");
  }
  if (const cudaError_t e = cudaGraphInstantiate(&exec, g, 0)) {
    cudaGraphDestroy(g);  // a retry captures again; nothing is kept from this one
    exec = nullptr;
    (void)cudaGetLastError();
    fail(e, "instantiating the graph");
  }
  graph = g;
}

void ResidentSolver::Impl::upload_if_host_newer() {
  if (!host_newer) return;
  to_device(0, eng.arena.size());
  host_newer = false;
}

void ResidentSolver::Impl::download_all() const { to_host(0, eng.arena.size()); }

void ResidentSolver::Impl::root_row(int p) {
  check(cudaStreamSynchronize(stream), "running a traversal");
  check(cudaMemcpyAsync(root_cfv[size_t(p)].data(), arena.p + cfv_row_of(0, 0),
                        size_t(eng.nh[size_t(p)]) * sizeof(float), cudaMemcpyDeviceToHost, stream),
        "copying the root values");
  check(cudaStreamSynchronize(stream), "copying the root values");
}

// ---------------------------------------------------------------------------------------------------------

ResidentSolver::ResidentSolver(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
                               ResidentSolverOptions opts)
    : impl_(std::make_unique<Impl>(tree, std::move(board), std::move(hands), opts)) {}

ResidentSolver::~ResidentSolver() = default;

void ResidentSolver::iterate(int n) {
  Impl& m = *impl_;
  if (n <= 0) return;
  check(cudaSetDevice(0), "cudaSetDevice");
  m.upload_if_host_newer();
  if (m.opts.cuda_graph) m.ensure_graph();
  while (n > 0) {
    // The factor table holds iterations [table_base, table_base + kTableIterations); the device counter is
    // iteration - table_base. A new window is uploaded (on the stream, after every queued iteration) when the
    // next iteration falls outside it: once per 1024 iterations, so iterate(1) costs one graph launch and one
    // synchronization.
    if (!m.table_valid || m.iteration < m.table_base || m.iteration >= m.table_base + kTableIterations) {
      check(cudaStreamSynchronize(m.stream), "running iterations");  // queued iterations read the old window
      m.table_base = m.iteration;
      m.host_table.assign(size_t(kTableIterations) * 4, 0.f);
      for (uint32_t k = 0; k < kTableIterations; ++k) {
        const DiscountFactors d = discount_factors(m.opts.dcfr, m.table_base + k);
        m.host_table[4 * k] = d.alpha;
        m.host_table[4 * k + 1] = d.beta;
        m.host_table[4 * k + 2] = d.gamma;
      }
      check(cudaMemcpyAsync(m.table.p, m.host_table.data(), m.host_table.size() * sizeof(float),
                            cudaMemcpyHostToDevice, m.stream),
            "uploading the discount factors");
      check(cudaMemsetAsync(m.ctr.p, 0, sizeof(uint32_t), m.stream), "resetting the iteration counter");
      m.table_valid = true;
    }
    const uint32_t c = std::min<uint32_t>(uint32_t(n), m.table_base + kTableIterations - m.iteration);
    for (uint32_t k = 0; k < c; ++k) {
      if (m.exec)
        check(cudaGraphLaunch(m.exec, m.stream), "launching the iteration graph");
      else
        m.enqueue_iteration();
    }
    m.iteration += c;
    n -= int(c);
  }
  check(cudaStreamSynchronize(m.stream), "running iterations");
}

uint32_t ResidentSolver::iterations() const { return impl_->iteration; }

std::array<double, 2> ResidentSolver::best_response_values() {
  Impl& m = *impl_;
  m.upload_if_host_newer();
  std::array<double, 2> br{};
  for (int p = 0; p < 2; ++p) {
    m.enqueue_traversal(p, kResBestResponse);
    m.root_row(p);
    for (int i = 0; i < m.eng.nh[size_t(p)]; ++i)
      br[size_t(p)] += double(m.eng.spot.weights[size_t(p)][size_t(i)]) * double(m.root_cfv[size_t(p)][size_t(i)]);
  }
  return br;
}

std::array<double, 2> ResidentSolver::current_values() {
  Impl& m = *impl_;
  m.upload_if_host_newer();
  std::array<double, 2> ev{};
  for (int p = 0; p < 2; ++p) {
    m.enqueue_traversal(p, kResAverage);
    m.root_row(p);
    for (int i = 0; i < m.eng.nh[size_t(p)]; ++i)
      ev[size_t(p)] += double(m.eng.spot.weights[size_t(p)][size_t(i)]) * double(m.root_cfv[size_t(p)][size_t(i)]);
  }
  return ev;
}

RootValues ResidentSolver::root_values() {
  Impl& m = *impl_;
  m.upload_if_host_newer();
  if (m.equity[0].empty()) m.equity = detail::root_equities(m.eng.spot, m.eng.root_board);
  for (int p = 0; p < 2; ++p) {
    m.enqueue_traversal(p, kResAverage);
    m.root_row(p);
  }
  return detail::make_root_values(m.eng.spot, m.root_cfv, m.equity, m.eng.tree->config().starting_pot);
}

bool ResidentSolver::average_cfv(int p, const CfvSink& sink) {
  Impl& m = *impl_;
  m.upload_if_host_newer();
  m.enqueue_traversal(p, kResAverage);
  check(cudaStreamSynchronize(m.stream), "running a traversal");
  const TreeLayout& L = m.eng.layout;
  m.to_host(L.region_offset(ArrayKind::kScratch), L.region_bytes(ArrayKind::kScratch));
  for (uint32_t n = 0; n < m.eng.tree->size(); ++n) {
    const TreeNode& N = m.eng.tree->node(n);
    if (N.street == Street::kRiver) continue;
    for (int b = 0; b < L.num_boards(N.street); ++b) sink(NodeRef{n, b}, m.eng.upper_cfv(n, b));
  }
  return true;
}

const ActionTree& ResidentSolver::tree() const { return *impl_->eng.tree; }
const TreeLayout& ResidentSolver::layout() const { return impl_->eng.layout; }
const std::vector<Hole>& ResidentSolver::hands(int p) const { return impl_->eng.spot.hands[size_t(p)]; }
const std::vector<float>& ResidentSolver::initial_weights(int p) const { return impl_->eng.spot.weights[size_t(p)]; }
double ResidentSolver::num_combinations() const { return impl_->eng.spot.num_combinations; }

namespace {
// The arena bytes of a decision instance's rows of `kind` (k action rows of the actor's stride).
std::pair<size_t, size_t> instance_rows(const TreeLayout& L, ArrayKind kind, NodeRef at) {
  const TreeNode& n = L.tree().node(at.node);
  if (n.kind != NodeKind::kDecision) throw std::invalid_argument("ResidentSolver: not a decision node");
  return {L.offset(kind, at.node, at.board), size_t(n.num_children) * size_t(L.strategy_stride(n.player)) * sizeof(float)};
}
}  // namespace

void ResidentSolver::average_strategy(NodeRef at, float* out) const {
  Impl& m = *impl_;
  const TreeLayout& L = m.eng.layout;
  if (!m.host_newer) {
    const auto [off, n] = instance_rows(L, ArrayKind::kCumStrategy, at);
    m.to_host(off, n);
  }
  detail::arena_average_strategy(L, m.eng.arena, m.eng.nh[size_t(L.tree().node(at.node).player)], at, out);
}

void ResidentSolver::current_strategy(NodeRef at, float* out) const {
  Impl& m = *impl_;
  const TreeLayout& L = m.eng.layout;
  if (!m.host_newer) {
    const auto [off, n] = instance_rows(L, ArrayKind::kRegret, at);
    m.to_host(off, n);
  }
  detail::arena_current_strategy(L, m.eng.arena, m.eng.nh[size_t(L.tree().node(at.node).player)], at, out);
}

void ResidentSolver::set_average_strategy(NodeRef at, const float* strategy) {
  Impl& m = *impl_;
  const TreeLayout& L = m.eng.layout;
  const auto [off, n] = instance_rows(L, ArrayKind::kCumStrategy, at);
  if (!m.host_newer) m.to_host(off, n);  // the row's padding as on the device
  detail::arena_set_average_strategy(L, m.eng.arena, m.eng.spot, at, strategy);
  if (!m.host_newer) m.to_device(off, n);
}

size_t ResidentSolver::arena_bytes() const { return impl_->eng.arena.size(); }
size_t ResidentSolver::memory_bytes() const { return impl_->eng.memory_bytes(); }

const Arena& ResidentSolver::arena() const {
  if (!impl_->host_newer) impl_->download_all();
  return impl_->eng.arena;
}
Arena& ResidentSolver::state_arena() {
  if (!impl_->host_newer) impl_->download_all();
  impl_->host_newer = true;
  return impl_->eng.arena;
}
void ResidentSolver::set_iterations(uint32_t t) {
  impl_->iteration = t;
  impl_->table_valid = false;  // the device counter follows the window it was set for
}

std::string ResidentSolver::gpu_device() const { return impl_->info.name; }
size_t ResidentSolver::gpu_buffer_bytes() const { return impl_->bytes; }
int ResidentSolver::gpu_lanes() const { return impl_->lanes; }
int ResidentSolver::gpu_blocks() const { return impl_->blocks; }
bool ResidentSolver::cuda_graph() const { return impl_->opts.cuda_graph; }
int ResidentSolver::launches_per_iteration() const { return impl_->launches; }
size_t ResidentSolver::gpu_bytes_needed() const { return impl_->needed; }

}  // namespace gs::cuda
