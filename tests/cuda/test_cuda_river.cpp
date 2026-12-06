// CUDA river kernel (src/cuda/river_solve.cu) on real spots, against CpuSolver.
//
// A test-only RiverOffload (CudaTestOffload below) plugs the kernel into the CPU engine the way the Metal
// HybridSolver does (src/metal/solver_hybrid.mm), with the simplest possible host side: the whole arena is
// copied to the device before every training traversal, the kernel reads and writes it there (reach_base =
// strat_base = arena, slot = river board), and each part's GPU boards' regrets / cumulative strategies are
// copied back when the engine waits for that part. The engine then sums the GPU items in f64 in board order
// like its own. So one engine iteration = the CPU's upper streets + the CUDA kernel on a fraction of the river
// boards, and its arrays must match CpuSolver's to f32 rounding (the GPU terminal scans sum in another
// order): the CUDA counterpart of solver_hybrid_first_iterations_match_cpu and
// rake_hybrid_first_iteration_matches_cpu. The production host side (resident shards, §5.2) is P4b; the
// program builder here is a copy of HybridSolver::Impl::build_program filling the cuda/kernels.h structs.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>

#include "core/cpu_engine.hpp"
#include "cuda/kernels.h"
#include "cuda_test_util.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "solver_test_util.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::test;

namespace {

struct GpuShape {
  int lanes = 4, threads = 256, blocks = 64;
};

// The per-traverser river program: subtree programs, decision ops, child rows, terminal lane groups.
struct RiverProgram {
  std::vector<GsSubtreeProg> progs;
  std::vector<GsDecOp> decs;
  std::vector<uint32_t> child_rows;
  std::vector<GsTermGroup> terms;
};

// HybridSolver::Impl::build_program (solver_hybrid.mm), unchanged except for the output structs.
RiverProgram build_program(const detail::CpuEngine& eng, int p, int lanes, uint32_t& max_rows) {
  RiverProgram out;
  const ActionTree& tree = *eng.tree;
  const size_t n_nodes = tree.size();
  std::vector<uint32_t> own(n_nodes, UINT32_MAX), owner(n_nodes, UINT32_MAX), cfv(n_nodes, UINT32_MAX);
  std::vector<uint32_t> nodes, stack;
  for (int r = 0; r < eng.n_roots; ++r) {
    const uint32_t root = eng.all_root_node[size_t(r)];
    const int32_t parent = eng.all_root_parent[size_t(r)];
    if (parent < 0) throw std::logic_error("river subtree without a parent chance node");
    nodes.clear();
    stack.assign(1, root);
    while (!stack.empty()) {
      const uint32_t n = stack.back();
      stack.pop_back();
      nodes.push_back(n);
      for (uint32_t c : tree.children(n)) stack.push_back(c);
    }
    std::sort(nodes.begin(), nodes.end());
    uint32_t rows = 0;
    for (uint32_t n : nodes) own[n] = rows++;
    for (uint32_t n : nodes) {
      const TreeNode& N = tree.node(n);
      const bool alias = n != root && tree.node(uint32_t(N.parent)).kind == NodeKind::kDecision &&
                         tree.node(uint32_t(N.parent)).player == p;
      owner[n] = alias ? owner[uint32_t(N.parent)] : own[n];
    }
    const bool raked = eng.spot.raked;
    for (uint32_t n : nodes) {
      const TreeNode& N = tree.node(n);
      const bool reads_same = N.kind == NodeKind::kFold || (raked && N.kind == NodeKind::kShowdown);
      cfv[n] = reads_same && owner[n] == own[n] ? rows++ : own[n];
    }
    const uint32_t zero = rows, junk = rows + 1;
    max_rows = std::max(max_rows, rows + 2);

    GsSubtreeProg pg{};
    pg.root_row = own[root];
    pg.out_row = cfv[root];
    const uint32_t po = eng.owner[size_t(p)][uint32_t(parent)];
    pg.parent_off = eng.scr_off[po];
    pg.parent_bs = eng.scr_bs[po];
    pg.dec_begin = uint32_t(out.decs.size());
    for (uint32_t n : nodes) {
      const TreeNode& N = tree.node(n);
      if (N.kind != NodeKind::kDecision) continue;
      GsDecOp op{};
      op.opp = N.player != p;
      op.k = uint32_t(N.num_children);
      op.reach_row = owner[n];
      op.out_row = own[n];
      op.child = uint32_t(out.child_rows.size() / 2);
      op.st = uint32_t(eng.layout.strategy_stride(N.player));
      op.u = 1.0f / float(N.num_children);
      op.reg_off = eng.reg_off[n];
      op.cum_off = eng.cum_off[n];
      op.bs = eng.strat_bs[n];
      for (uint32_t c : tree.children(n)) {
        out.child_rows.push_back(own[c]);
        out.child_rows.push_back(cfv[c]);
      }
      out.decs.push_back(op);
    }
    pg.dec_end = uint32_t(out.decs.size());
    for (int kind = 0; kind < 2; ++kind) {
      const NodeKind nk = kind == 0 ? NodeKind::kShowdown : NodeKind::kFold;
      (kind == 0 ? pg.sd_begin : pg.fd_begin) = uint32_t(out.terms.size());
      std::vector<uint32_t> mine;
      for (uint32_t n : nodes)
        if (tree.node(n).kind == nk) mine.push_back(n);
      for (size_t i = 0; i < mine.size(); i += size_t(lanes)) {
        GsTermGroup g{};
        for (int l = 0; l < 4; ++l) {
          const bool real = l < lanes && i + size_t(l) < mine.size();
          const uint32_t n = real ? mine[i + size_t(l)] : 0;
          g.in[l] = real ? owner[n] : zero;
          g.out[l] = real ? cfv[n] : junk;
          g.pay[l] = real ? eng.spot.payoff[size_t(p)][n] : 0.f;
          g.rk[l] = real && raked && nk == NodeKind::kShowdown ? eng.spot.rake_pay[n] : 0.f;
          if (real && (nk == NodeKind::kFold || raked) && g.in[l] == g.out[l])
            throw std::logic_error("terminal row aliasing");
        }
        out.terms.push_back(g);
      }
      (kind == 0 ? pg.sd_end : pg.fd_end) = uint32_t(out.terms.size());
    }
    out.progs.push_back(pg);
  }
  return out;
}

class CudaTestOffload final : public detail::RiverOffload {
 public:
  explicit CudaTestOffload(detail::CpuEngine& e) : eng(e) {}
  ~CudaTestOffload() override {
    for (cudaStream_t s : streams) cudaStreamDestroy(s);
    for (cudaEvent_t ev : events) cudaEventDestroy(ev);
    if (out_host) cudaFreeHost(out_host);
  }

  // After CpuEngine::enable_offload(this, ...).
  void setup(GpuShape g) {
    shape = g;
    if (!eng.offload) throw std::logic_error("offload not enabled");
    uint32_t max_rows = 0;
    for (int p = 0; p < 2; ++p) {
      const RiverProgram prog = build_program(eng, p, shape.lanes, max_rows);
      progs[p].alloc(prog.progs.size());
      progs[p].upload(prog.progs);
      decs[p].alloc(prog.decs.size());
      decs[p].upload(prog.decs);
      childs[p].alloc(prog.child_rows.size());
      childs[p].upload(prog.child_rows);
      terms[p].alloc(prog.terms.size());
      terms[p].upload(prog.terms);
      const RiverTerminalIndex& ix = eng.rix[size_t(p)];
      t_order[p].alloc(ix.concat_order().size());
      t_order[p].upload(ix.concat_order());
      t_seg[p].alloc(ix.segments().size());
      t_seg[p].upload(ix.segments());
      t_lookups[p].alloc(ix.lookups().size());
      CUDA_OK(cudaMemcpy(t_lookups[p].get(), ix.lookups().data(), ix.lookups().size() * sizeof(TravLookup),
                         cudaMemcpyHostToDevice));
      t_same[p].alloc(ix.same_hand().size());
      t_same[p].upload(ix.same_hand());
      concat_stride[p] = uint32_t(ix.concat_stride());
    }
    const std::vector<uint16_t> bidx = eng.layout.river_board_index();
    board_index.alloc(bidx.size());
    board_index.upload(bidx);

    const detail::OffloadPlan& op = eng.oplan;
    std::vector<GsRiverItem> it;
    const int nt = eng.layout.num_boards(Street::kTurn);
    for (int t = 0; t < nt; ++t)
      for (int rb = eng.turn_rivers(t).first; rb < op.gpu_end[size_t(t)]; ++rb)
        for (int r = 0; r < eng.n_roots; ++r) it.push_back({uint32_t(rb), uint32_t(t), uint32_t(r), uint32_t(rb)});
    if (it.size() != op.n_items) throw std::logic_error("item count");
    items.alloc(it.size());
    items.upload(it);
    out_stride = uint32_t((size_t(std::max(eng.nh[0], eng.nh[1])) + 15) / 16 * 16);
    out.alloc(op.n_items * out_stride);
    CUDA_OK(cudaMallocHost(reinterpret_cast<void**>(&out_host), op.n_items * out_stride * sizeof(float)));
    ws_floats = max_rows * uint32_t(eng.ss);
    parts = int(op.part_begin.size()) - 1;
    ws.alloc(size_t(parts) * size_t(shape.blocks) * ws_floats);
    ws.zero();  // the zero rows must stay zero: never written
    counters.alloc(size_t(parts) * 64);
    arena.alloc(eng.arena.size());
    streams.resize(size_t(parts));
    events.resize(size_t(parts));
    for (int k = 0; k < parts; ++k) {
      // Blocking streams: their launches wait for the arena upload (cudaMemcpy on the legacy default stream).
      CUDA_OK(cudaStreamCreate(&streams[size_t(k)]));
      CUDA_OK(cudaEventCreateWithFlags(&events[size_t(k)], cudaEventDisableTiming));
    }
    fetched = std::make_unique<std::atomic<uint64_t>[]>(size_t(parts));
    locks = std::make_unique<std::mutex[]>(size_t(parts));
    device_bytes = arena.size() + ws.size() * 4 + out.size() * 4;
  }

  size_t device_bytes = 0;
  int parts = 0;

  void submit(int p) override {
    cur_p = p;
    ++seq;
    // The engine's upper levels just wrote the turn chance reach rows; regrets of the GPU boards are current
    // on the host (copied back in the previous traversal's wait_part).
    CUDA_OK(cudaMemcpy(arena.get(), eng.arena.data(), eng.arena.size(), cudaMemcpyHostToDevice));
    const detail::OffloadPlan& op = eng.oplan;
    GsRiverParams prm{};
    prm.n_trav = uint32_t(eng.nh[size_t(p)]);
    prm.n_opp = uint32_t(eng.nh[size_t(1 - p)]);
    prm.ss = uint32_t(eng.ss);
    prm.concat_stride = concat_stride[p];
    prm.out_stride = out_stride;
    prm.ws_floats = ws_floats;
    prm.alpha = eng.df.alpha;
    prm.beta = eng.df.beta;
    prm.gamma = eng.df.gamma;
    prm.keep = eng.df.gamma != 0.f;
    prm.root_scale = 1.0f / float(kNumCards - 4 - 4);
    GsRiverArgs a{};
    a.reach_base = reinterpret_cast<const char*>(arena.get());
    a.strat_base = reinterpret_cast<char*>(arena.get());
    a.progs = progs[p].get();
    a.decs = decs[p].get();
    a.child_rows = childs[p].get();
    a.terms = terms[p].get();
    a.items = items.get();
    a.out = out.get();
    a.concat_order = t_order[p].get();
    a.segments = t_seg[p].get();
    a.lookups = t_lookups[p].get();
    a.same_hand = t_same[p].get();
    a.board_index = board_index.get();
    for (int k = 0; k < parts; ++k) {
      const cudaStream_t s = streams[size_t(k)];
      prm.item_begin = uint32_t(op.part_begin[size_t(k)]);
      prm.item_end = uint32_t(op.part_begin[size_t(k) + 1]);
      a.workspace = ws.get() + size_t(k) * size_t(shape.blocks) * ws_floats;
      a.counter = counters.get() + size_t(k) * 64;
      CUDA_OK(cuda::launch_river_train(shape.lanes, eng.spot.raked, shape.threads, shape.blocks, prm, a, s));
      const size_t first = size_t(prm.item_begin) * out_stride, n = size_t(prm.item_end - prm.item_begin) * out_stride;
      CUDA_OK(cudaMemcpyAsync(out_host + first, out.get() + first, n * sizeof(float), cudaMemcpyDeviceToHost, s));
      CUDA_OK(cudaEventRecord(events[size_t(k)], s));
    }
  }

  void wait_part(int part) override {
    if (fetched[size_t(part)].load(std::memory_order_acquire) == seq) return;
    const std::lock_guard<std::mutex> lock(locks[size_t(part)]);
    if (fetched[size_t(part)].load(std::memory_order_relaxed) == seq) return;
    CUDA_OK(cuda::wait_event(events[size_t(part)]));
    // This part's GPU boards' regrets and cumulative strategies (traverser nodes only): per (node, turn) one
    // contiguous range of river boards. The CPU tasks write other boards of the same arrays concurrently.
    const detail::OffloadPlan& op = eng.oplan;
    const cudaStream_t s = streams[size_t(part)];
    const ActionTree& tree = *eng.tree;
    for (int t = 0; t < eng.layout.num_boards(Street::kTurn); ++t) {
      if (op.part_of_turn[size_t(t)] != part) continue;
      const int c0 = eng.turn_rivers(t).first, g1 = op.gpu_end[size_t(t)];
      for (uint32_t n = 0; n < tree.size(); ++n) {
        const TreeNode& N = tree.node(n);
        if (N.kind != NodeKind::kDecision || N.street != Street::kRiver || N.player != cur_p) continue;
        for (const size_t base : {eng.reg_off[n], eng.cum_off[n]}) {
          const size_t off = base + size_t(c0) * eng.strat_bs[n], bytes = size_t(g1 - c0) * eng.strat_bs[n];
          CUDA_OK(cudaMemcpyAsync(eng.arena.data() + off, reinterpret_cast<const std::byte*>(arena.get()) + off, bytes,
                                  cudaMemcpyDeviceToHost, s));
        }
      }
    }
    CUDA_OK(cudaStreamSynchronize(s));
    fetched[size_t(part)].store(seq, std::memory_order_release);
  }

  const float* item_row(size_t item) const override { return out_host + item * out_stride; }

 private:
  detail::CpuEngine& eng;
  GpuShape shape;
  std::array<DeviceBuffer<GsSubtreeProg>, 2> progs;
  std::array<DeviceBuffer<GsDecOp>, 2> decs;
  std::array<DeviceBuffer<uint32_t>, 2> childs;
  std::array<DeviceBuffer<GsTermGroup>, 2> terms;
  std::array<DeviceBuffer<uint16_t>, 2> t_order, t_seg;
  std::array<DeviceBuffer<GsTravLookup>, 2> t_lookups;
  std::array<DeviceBuffer<int16_t>, 2> t_same;
  std::array<uint32_t, 2> concat_stride{};
  DeviceBuffer<uint16_t> board_index;
  DeviceBuffer<GsRiverItem> items;
  DeviceBuffer<float> out, ws;
  DeviceBuffer<uint32_t> counters;
  DeviceBuffer<std::byte> arena;
  float* out_host = nullptr;
  uint32_t out_stride = 0, ws_floats = 0;
  std::vector<cudaStream_t> streams;
  std::vector<cudaEvent_t> events;
  std::unique_ptr<std::atomic<uint64_t>[]> fetched;
  std::unique_ptr<std::mutex[]> locks;
  int cur_p = 0;
  uint64_t seq = 0;
};

// The CPU engine with the CUDA kernel on `fraction` of each turn's river boards.
struct CudaHybrid {
  detail::CpuEngine eng;
  CudaTestOffload off;
  CudaHybrid(const ActionTree& tree, const std::vector<Card>& board, std::array<PrivateHands, 2> hands, bool iso,
             double fraction, GpuShape g, int threads = 4, int parts = 4)
      : eng(tree, board, std::move(hands), cpu_options(iso, threads), "CudaHybrid"), off(eng) {
    eng.enable_offload(&off, fraction, parts);
    if (eng.offload) off.setup(g);
  }
  static CpuSolverOptions cpu_options(bool iso, int threads) {
    CpuSolverOptions o;
    o.use_isomorphism = iso;
    o.num_threads = threads;
    return o;
  }
  double gpu_fraction() const {
    return eng.oplan.total_boards ? double(eng.oplan.gpu_boards) / double(eng.oplan.total_boards) : 0.0;
  }
};

// Largest |a - b| / max |b| over the regrets or cumulative strategies (nodes of `player` only if 0 or 1).
double max_rel_diff(const Arena& a, const Arena& b, const Solver& s, ArrayKind kind, int player = -1) {
  const TreeLayout& L = s.layout();
  double diff = 0, scale = 0;
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& n = s.tree().node(r.node);
    if (player >= 0 && n.player != player) continue;
    const int nh = s.num_hands(n.player);
    const float* x = a.at<float>(L.offset(kind, r.node, r.board));
    const float* y = b.at<float>(L.offset(kind, r.node, r.board));
    const size_t st = size_t(L.strategy_stride(n.player));
    for (int k = 0; k < n.num_children; ++k)
      for (int i = 0; i < nh; ++i) {
        diff = std::max(diff, std::fabs(double(x[size_t(k) * st + size_t(i)]) - double(y[size_t(k) * st + size_t(i)])));
        scale = std::max(scale, std::fabs(double(y[size_t(k) * st + size_t(i)])));
      }
  }
  return scale > 0 ? diff / scale : diff;
}

bool same_strategy_arrays(const TreeLayout& L, const Arena& a, const Arena& b) {
  for (const ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
    if (std::memcmp(a.at<std::byte>(L.region_offset(k)), b.at<std::byte>(L.region_offset(k)), L.region_bytes(k)))
      return false;
  return true;
}

TreeConfig turn_config() {
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 400;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", "3x"));
  return c;
}
TreeConfig flop_config() {
  TreeConfig c;
  c.initial_street = Street::kFlop;
  c.starting_pot = 60;
  c.effective_stack = 300;
  c.set_sizes(Street::kFlop, BetSizeOptions::parse("50%", ""));
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "3x"));
  return c;
}
TreeConfig raked(TreeConfig c, double rate, double cap) {
  c.rake_rate = rate;
  c.rake_cap = cap;
  return c;
}
constexpr const char* kTurnOop = "AA,KK,AK,KQs,T9s,A5s,87s,65s:0.5";
constexpr const char* kTurnIp = "QQ-99,AQ,KJs,76s,A5s,JTs";
constexpr const char* kWideOop = "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+";
constexpr const char* kWideIp = "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s";

constexpr size_t kDeviceBudget = size_t(1) << 30;  // the tests stay under 1 GiB of device memory

struct Spot {
  TreeConfig cfg;
  const char* board;
  const char* oop;
  const char* ip;
  bool all_exact;  // no regret ties within iteration 1: IP's arrays compare too (solver_hybrid tests)
};

// Iteration 1 from scratch, then iterations 2 and 3 each from CpuSolver's arena (copied into the engine), so
// every compared iteration starts from identical regrets and isolates the kernel's own rounding. OOP traverses
// first from identical regrets: its arrays agree to f32 rounding (cumulative strategies bitwise, as sigma does
// not depend on terminal values). IP's traversal sees OOP's rounded regrets, where regret matching can jump at
// ties, so IP's arrays are compared only after iteration 1 of `all_exact` spots.
void check_against_cpu(const Spot& sp, const std::array<PrivateHands, 2>& hands, bool iso, double fraction, GpuShape g,
                       int case_no) {
  const auto board = cards(sp.board);
  const ActionTree tree(sp.cfg);
  CpuSolverOptions co;
  co.use_isomorphism = iso;
  co.num_threads = 4;
  CpuSolver cpu(tree, board, hands, co);
  CudaHybrid hyb(tree, board, hands, iso, fraction, g);
  CHECK(hyb.eng.offload != nullptr);
  if (!hyb.eng.offload) return;
  CHECK(hyb.off.device_bytes < kDeviceBudget);
  std::printf("    #%d device memory %.1f MB\n", case_no, double(hyb.off.device_bytes) * 1e-6);
  for (int it = 1; it <= 3; ++it) {
    if (it > 1) std::memcpy(hyb.eng.arena.data(), cpu.arena().data(), cpu.arena().size());
    cpu.iterate(1);
    hyb.eng.iterate(1);
    const int pl = it == 1 && sp.all_exact ? -1 : 0;
    const double dr = max_rel_diff(hyb.eng.arena, cpu.arena(), cpu, ArrayKind::kRegret, pl);
    const double dc = max_rel_diff(hyb.eng.arena, cpu.arena(), cpu, ArrayKind::kCumStrategy, pl);
    const double dc0 = max_rel_diff(hyb.eng.arena, cpu.arena(), cpu, ArrayKind::kCumStrategy, 0);
    std::printf("    #%d %s%s %d/%d hands iso=%d gpu %.0f%% (L%d, %d thr, %d blk, %d parts): it %d rel diff (%s) regrets %.2e, "
                "cum %.2e\n",
                case_no, sp.board, sp.cfg.raked() ? " raked" : "", hands[0].size(), hands[1].size(), int(iso), 100 * hyb.gpu_fraction(), g.lanes,
                g.threads, g.blocks, hyb.off.parts, it, pl < 0 ? "all" : "OOP", dr, dc);
    CHECK(dr < 1e-4);
    CHECK(dc < 1e-4);
    CHECK(dc0 == 0);  // OOP's cumulative strategy: sigma from identical regrets, bitwise
  }
  // Evaluation runs the CPU code on both sides: best-response values agree to the arrays' rounding.
  const auto bc = cpu.best_response_values(), bh = hyb.eng.best_response_values();
  const double scale = std::fabs(bc[0]) + std::fabs(bc[1]) + 1e-3 * sp.cfg.starting_pot;
  CHECK_NEAR(bh[0], bc[0], 1e-3 * scale);
  CHECK_NEAR(bh[1], bc[1], 1e-3 * scale);
}

void check_spot_against_cpu(const Spot& sp, bool iso, double fraction, GpuShape g, int case_no) {
  check_against_cpu(sp, hands_for(sp.oop, sp.ip, cards(sp.board)), iso, fraction, g, case_no);
}

}  // namespace

TEST(cuda_river_train_matches_cpu) {
  const Spot spots[] = {
      {turn_config(), "Ks7s2s5h", kTurnOop, kTurnIp, true},
      {flop_config(), "QsJh2d", kTurnOop, kTurnIp, false},
      {turn_config(), "QsJh2h8d", kWideOop, kWideIp, true},
  };
  struct Gpu {
    double fraction;
    GpuShape shape;
  };
  const Gpu gpus[] = {{0.5, {2, 512, 48}}, {1.0, {4, 128, 96}}, {0.3, {1, 64, 32}}, {0.7, {4, 1024, 20}}};
  int case_no = 0;
  for (const Spot& sp : spots)
    for (const bool iso : {false, true}) {
      const Gpu& g = gpus[size_t(case_no) % 4];
      check_spot_against_cpu(sp, iso, g.fraction, g.shape, case_no++);
    }
}

TEST(cuda_river_train_raked_matches_cpu) {
  // Raked showdowns (the river_train raked variant): OOP's arrays, as rake_hybrid_first_iteration_matches_cpu.
  const Spot spots[] = {
      {raked(turn_config(), 0.05, 15), "Ks7s2s5h", kTurnOop, kTurnIp, false},
      {raked(flop_config(), 0.05, std::numeric_limits<double>::infinity()), "QsJh2d", kTurnOop, kTurnIp, false},
  };
  const GpuShape shapes[] = {{2, 512, 40}, {4, 128, 64}, {1, 64, 16}, {4, 256, 128}};
  int case_no = 0;
  for (const Spot& sp : spots)
    for (const bool iso : {false, true}) {
      check_spot_against_cpu(sp, iso, case_no % 2 ? 0.6 : 0.5, shapes[size_t(case_no) % 4], case_no);
      ++case_no;
    }
}

TEST(cuda_river_train_wide_ranges_match_cpu) {
  // Dynamic shared memory around CUDA's 48 KiB default (static + dynamic), 4 lanes, unraked and raked: 1015
  // opponent hands need 48736 bytes of prefix, under 48 KiB alone but over it with river_train's static arrays
  // (the launch must raise the kernel's limit); 1128 (every combo on the turn board) needs more than 48 KiB of
  // dynamic memory alone. The narrow band comes first, before any launch has raised the limit.
  TreeConfig cfg;
  cfg.initial_street = Street::kTurn;
  cfg.starting_pot = 100;
  cfg.effective_stack = 150;
  cfg.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", ""));
  cfg.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", ""));
  const char* board = "Ks7s2s5h";
  const auto hands_of = [&](int n) {
    PrivateHands h = private_hands(Range::full(), mask_of(cards(board)));
    CHECK(h.size() == 1128);
    h.hands.resize(size_t(n));
    h.weights.resize(size_t(n));
    return std::array<PrivateHands, 2>{h, h};
  };
  int case_no = 0;
  for (const int n : {1015, 1128})
    for (const bool rk : {false, true}) {
      const Spot sp{rk ? raked(cfg, 0.05, 10) : cfg, board, nullptr, nullptr, false};
      check_against_cpu(sp, hands_of(n), false, 1.0, {4, 256, 64}, case_no++);
    }
}

TEST(cuda_river_train_deterministic) {
  // Each item is computed by one block in a fixed order and the CPU sums in a fixed order, so neither the block
  // count, the split into parts (launches on separate streams) nor the CPU thread count changes a bit; and the
  // same configuration run twice is bitwise identical (catches cross-thread races in the kernel, e.g. the fold
  // step reading another hand's reach row while bottom-up overwrites it). Lanes and threads per block are
  // fixed: they change the scan's summation order.
  const auto board = cards("QsJh2h");
  for (const bool rk : {false, true}) {
    const ActionTree tree(rk ? raked(flop_config(), 0.05, 20) : flop_config());
    const auto hands = hands_for(kTurnOop, kTurnIp, board);
    CudaHybrid a(tree, board, hands, true, 0.5, {2, 256, 64}, 1, 4);
    CudaHybrid b(tree, board, hands, true, 0.5, {2, 256, 7}, 6, 1);
    CudaHybrid c(tree, board, hands, true, 0.5, {2, 256, 200}, 3, 9);
    CudaHybrid d(tree, board, hands, true, 0.5, {2, 256, 64}, 1, 4);
    for (CudaHybrid* h : {&a, &b, &c, &d}) {
      CHECK(h->eng.offload != nullptr);
      if (!h->eng.offload) return;
      h->eng.iterate(6);
    }
    const size_t bytes = a.off.device_bytes + b.off.device_bytes + c.off.device_bytes + d.off.device_bytes;
    std::printf("    %s: parts %d / %d / %d, device memory %.1f MB for the four solvers\n", rk ? "raked" : "unraked",
                a.off.parts, b.off.parts, c.off.parts, double(bytes) * 1e-6);
    CHECK(bytes < kDeviceBudget);
    CHECK(b.off.parts == 1 && c.off.parts > a.off.parts);
    CHECK(same_strategy_arrays(a.eng.layout, a.eng.arena, b.eng.arena));
    CHECK(same_strategy_arrays(a.eng.layout, a.eng.arena, c.eng.arena));
    CHECK(same_strategy_arrays(a.eng.layout, a.eng.arena, d.eng.arena));
  }
}

TEST(cuda_river_train_reproducible_wide_ranges) {
  // Wide ranges (many hands per GPU thread, so threads of a block drift apart), default-like shape: two solves
  // bitwise equal.
  const auto board = cards("QsJh2h8d");
  TreeConfig cfg;
  cfg.initial_street = Street::kTurn;
  cfg.starting_pot = 120;
  cfg.effective_stack = 940;
  cfg.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", "3x"));
  cfg.set_sizes(Street::kRiver, BetSizeOptions::parse("75%", "3x"));
  const ActionTree tree(cfg);
  const auto hands = hands_for(kWideOop, kWideIp, board);
  CudaHybrid a(tree, board, hands, false, 0.5, {4, 256, 128}, 8, 4);
  CudaHybrid b(tree, board, hands, false, 0.5, {4, 256, 128}, 8, 4);
  CHECK(a.eng.offload && b.eng.offload);
  if (!a.eng.offload || !b.eng.offload) return;
  CHECK(a.off.device_bytes < kDeviceBudget);
  std::printf("    device memory %.1f MB per solver\n", double(a.off.device_bytes) * 1e-6);
  a.eng.iterate(5);
  b.eng.iterate(5);
  CHECK(same_strategy_arrays(a.eng.layout, a.eng.arena, b.eng.arena));
}
