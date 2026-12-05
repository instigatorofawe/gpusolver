// Terminal-evaluation study (M5): cost per showdown / fold terminal for each implementation,
// on real ranges and all river runouts of a flop.
//
// Usage: terminal_bench [ranges-file] [--terminals K] [--gemm-boards N] [--reps N] [--cpu-only]
//                       [--threads N] [--thread-sweep] [--boards N] [--hot-rows] [--in-place]
//   ranges-file defaults to bench/data/srp_btn_bb_QsJh2h.txt (lines: "flop <cards>", "oop <holes...>",
//   "ip <holes...>").
//   --reps N        timing rounds; CPU variants are timed in interleaved rounds, min over rounds (default 5)
//   --cpu-only      skip the GPU kernels and the GEMM experiments
//   --gemm-boards 0 skip the GEMM experiments
//   --threads N     CPU "machine" runs use a pool of N threads (default: GCD dispatch_apply, all cores)
//   --thread-sweep  also time the best CPU kernels under GCD and pools of 4 / 8 / 10 / 12 threads
//   --hot-rows      CPU only: each worker thread reuses its own reach/out rows of 2 boards (~0.4 MB per
//                   thread), so rows stay in cache and only the per-board tables stream; errors are not
//                   checked in this mode; not combinable with --in-place
//   --in-place      showdowns only, evaluated in place (output over the reach row, rows padded to 16 floats)
//                   as the solver's scratch layout does, on CPU and GPU; values are restored before the
//                   validated run only
//   --boards N      use N evenly spaced river boards instead of all 1176: with N ~ 96 the reach/out rows
//                   (~21 MB at 64 terminals) stay in the caches between rounds, modelling a pipelined chunk
//                   whose rows were just written; the default streams ~260 MB per kind from DRAM
#import <Accelerate/Accelerate.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#include <dispatch/dispatch.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/terminal_eval.hpp"
#include "legacy_scan.hpp"
#include "metal/context.h"
#include "metal/terminal_kernels.h"

namespace {

using Clock = std::chrono::steady_clock;
double secs_since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

template <class F>
double best_of(int reps, F&& f) {
  double best = 1e30;
  for (int r = 0; r < reps; ++r) {
    auto t0 = Clock::now();
    f();
    best = std::min(best, secs_since(t0));
  }
  return best;
}

struct Spot {
  std::vector<gs::Card> flop;
  std::vector<gs::Hole> oop, ip;
};

Spot load_spot(const std::string& path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open " + path);
  Spot s;
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    std::string tag, tok;
    ls >> tag;
    if (tag == "flop") {
      ls >> tok;
      s.flop = *gs::parse_cards(tok);
    } else {
      auto& dst = tag == "oop" ? s.oop : s.ip;
      while (ls >> tok) {
        auto cs = gs::parse_cards(tok);
        dst.push_back({(*cs)[0], (*cs)[1]});
      }
    }
  }
  return s;
}

// Hot-rows mode: a small id per thread (first come, first served), so each thread gets its own rows.
int hot_slot() {
  static std::atomic<int> next{0};
  thread_local const int slot = next.fetch_add(1);
  return slot;
}

struct Batch {
  int K = 0, B = 0, nt = 0, no = 0;
  int hot = 0;             // CPU only: > 0 = board b uses row slot b % hot of the calling thread's own `hot`
                           // slots (cache-resident rows, never shared between threads running concurrently)
  bool in_place = false;   // showdowns write their output over the reach row (as in the solver's scratch)
  int rs = 0, os = 0;      // reach / output row strides (floats)
  id<MTLBuffer> reach, out, payoff;  // shared memory: [K][B][rs], [K][B][os] (unused in place), [K]
  std::vector<float> ref;            // in place: pristine copy of `reach`
  size_t row(int k, int b) const {
    return size_t(k) * B + (hot ? size_t(hot_slot() % (B / hot) * hot + b % hot) : size_t(b));
  }
  float* reach_at(int k, int b) const { return (float*)reach.contents + row(k, b) * rs; }
  float* out_at(int k, int b) const {
    return in_place ? reach_at(k, b) : (float*)out.contents + row(k, b) * os;
  }
  const float* ref_at(int k, int b) const { return in_place ? ref.data() + row(k, b) * rs : reach_at(k, b); }
  const float* pay() const { return (const float*)payoff.contents; }
};

// Validates `out` for a sample of (terminal, board) items against the naive reference.
double validate(const gs::RiverTerminalIndex& ix, const Batch& bt, bool fold, int samples = 24) {
  std::mt19937 rng(3);
  std::vector<float> ref(bt.nt);
  double worst = 0;
  for (int s = 0; s < samples; ++s) {
    const int k = int(rng() % bt.K), b = int(rng() % bt.B);
    const float* r = bt.ref_at(k, b);
    if (fold) gs::fold_naive(ix, b, r, bt.pay()[k], ref.data());
    else gs::showdown_naive(ix, b, r, bt.pay()[k], ref.data());
    double scale = 0;
    for (int j = 0; j < bt.no; ++j) scale += r[j];
    scale *= std::fabs(bt.pay()[k]);
    const float* o = bt.out_at(k, b);
    for (int i = 0; i < bt.nt; ++i) worst = std::max(worst, std::fabs(double(o[i]) - ref[i]) / scale);
  }
  return worst;
}

// Before a validated run: NaN-fill the outputs, or in place restore the reach rows.
void clear_out(const Batch& bt) {
  if (bt.in_place) std::memcpy(bt.reach.contents, bt.ref.data(), bt.ref.size() * sizeof(float));
  else std::memset(bt.out.contents, 0xFF, bt.out.length);
}

// Persistent worker pool at user-interactive QoS (the scheduler's strongest hint towards P-cores; macOS
// has no hard affinity). parallel_for hands out indices with an atomic counter; the caller also works.
class Pool {
 public:
  explicit Pool(int n_threads) {
    for (int t = 1; t < n_threads; ++t)
      workers_.emplace_back([this] {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        uint64_t seen = 0;
        for (;;) {
          {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&] { return stop_ || gen_ != seen; });
            if (stop_) return;
            seen = gen_;
          }
          work();
          if (--active_ == 0) {
            std::lock_guard<std::mutex> lk(mu_);
            done_cv_.notify_one();
          }
        }
      });
  }
  ~Pool() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      stop_ = true;
    }
    cv_.notify_all();
    for (auto& w : workers_) w.join();
  }
  int size() const { return int(workers_.size()) + 1; }
  void parallel_for(int n, const std::function<void(int)>& f) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      fn_ = &f;
      n_ = n;
      next_ = 0;
      active_ = int(workers_.size());
      ++gen_;
    }
    cv_.notify_all();
    work();
    std::unique_lock<std::mutex> lk(mu_);
    done_cv_.wait(lk, [&] { return active_ == 0; });
  }

 private:
  void work() {
    for (int i; (i = next_.fetch_add(1)) < n_;) (*fn_)(i);
  }
  std::vector<std::thread> workers_;
  std::mutex mu_;
  std::condition_variable cv_, done_cv_;
  bool stop_ = false;
  uint64_t gen_ = 0;
  const std::function<void(int)>* fn_ = nullptr;
  int n_ = 0;
  std::atomic<int> next_{0}, active_{0};
};

// How "machine" CPU runs spread boards over cores.
struct Runner {
  std::string name;
  Pool* pool = nullptr;            // null: GCD dispatch_apply
  qos_class_t qos = QOS_CLASS_USER_INITIATED;
  void operator()(int nb, const std::function<void(int)>& per_board) const {
    if (pool) return pool->parallel_for(nb, per_board);
    dispatch_apply(size_t(nb), dispatch_get_global_queue(qos, 0), ^(size_t b) { per_board(int(b)); });
  }
};

void serial(int nb, const std::function<void(int)>& per_board) {
  for (int b = 0; b < nb; ++b) per_board(b);
}

template <int W, bool kLegacy = false>
void run_scan(const gs::RiverTerminalIndex& ix, const Batch& bt, int b, bool fold) {
  for (int k0 = 0; k0 < bt.K; k0 += W) {
    const float* r[W];
    float* o[W];
    for (int w = 0; w < W; ++w) {
      r[w] = bt.reach_at(k0 + w, b);
      o[w] = bt.out_at(k0 + w, b);
    }
    if constexpr (kLegacy) {
      if (fold) gs::legacy::fold_scan<W>(ix, b, r, bt.pay() + k0, o);
      else gs::legacy::showdown_scan<W>(ix, b, r, bt.pay() + k0, o);
    } else {
      if (fold) gs::fold_scan<W>(ix, b, r, bt.pay() + k0, o);
      else gs::showdown_scan<W>(ix, b, r, bt.pay() + k0, o);
    }
  }
}

struct Row {
  std::string name;
  double ns_1t = NAN;    // single-thread CPU-ns per terminal
  double ns_wall = NAN;  // wall ns per terminal using the whole machine (all cores or GPU)
  double err = NAN;
};

void print_rows(const char* title, const std::vector<Row>& rows) {
  std::printf("\n  %s\n  %-40s %16s %16s %12s\n", title, "implementation", "1-thread ns/term",
              "machine ns/term", "max rel err");
  for (const auto& r : rows) {
    auto f = [](double v) {
      char buf[32];
      if (std::isnan(v)) std::snprintf(buf, sizeof buf, "%16s", "-");
      else std::snprintf(buf, sizeof buf, "%16.1f", v);
      return std::string(buf);
    };
    std::printf("  %-40s %s %s %12.1e\n", r.name.c_str(), f(r.ns_1t).c_str(), f(r.ns_wall).c_str(), r.err);
  }
}

struct Results {
  std::vector<Row> showdown, fold;
};

struct Options {
  int K = 64, gemm_boards = 96, reps = 5, threads = 0, boards = 0;
  bool cpu_only = false, thread_sweep = false, hot_rows = false, in_place = false;
};

void bench_direction(gs::metal::Context& ctx, const char* label, std::vector<gs::Hole> trav,
                     std::vector<gs::Hole> opp, const std::vector<std::array<gs::Card, 5>>& boards,
                     const Options& opt, const Runner& runner, Results& res, bool first) {
  const int K = opt.K;
  auto t0 = Clock::now();
  gs::RiverTerminalIndex ix(std::move(trav), std::move(opp), boards);
  const double build_s = secs_since(t0);
  const int B = ix.n_boards(), nt = ix.n_trav(), no = ix.n_opp();
  std::printf("\n== %s: traverser %d hands, opponent %d hands, %d boards x %d terminals (index build %.0f ms)\n",
              label, nt, no, B, K, build_s * 1e3);

  Batch bt;
  bt.K = K, bt.B = B, bt.nt = nt, bt.no = no;
  bt.in_place = opt.in_place;
  bt.rs = opt.in_place ? (std::max(nt, no) + 15) / 16 * 16 : no;  // in place: scratch-like 64-byte rows
  bt.os = nt;
  bt.reach = ctx.shared_buffer(size_t(K) * B * bt.rs * sizeof(float));
  bt.out = ctx.shared_buffer(opt.in_place ? 16 : size_t(K) * B * nt * sizeof(float));
  bt.payoff = ctx.shared_buffer(size_t(K) * sizeof(float));
  std::mt19937 rng(1);
  std::uniform_real_distribution<float> u(0.f, 1.f);
  for (int k = 0; k < K; ++k) {
    ((float*)bt.payoff.contents)[k] = 0.5f + 4.f * u(rng);
    for (int b = 0; b < B; ++b) {
      float* r = bt.reach_at(k, b);
      for (int j = 0; j < no; ++j) r[j] = (ix.opp_rank(b, j) == 0 || u(rng) < 0.15f) ? 0.f : u(rng);
    }
  }
  if (opt.in_place) bt.ref.assign((const float*)bt.reach.contents, (const float*)bt.reach.contents + bt.reach.length / 4);
  if (opt.hot_rows) bt.hot = std::min(2, B);
  const double terms_all = double(K) * B;
  const int b1 = std::min(B, 48);  // boards used for single-thread timing
  const double terms_1t = double(K) * b1;

  // ---------------- CPU ----------------
  // Variants are timed in interleaved rounds (min over rounds) so that load from other processes hits them
  // alike: 1 thread over b1 boards, then the whole machine over all boards.
  struct Variant {
    std::string name;
    bool fold;
    std::function<void(int)> per_board;
  };
  std::vector<Variant> vars = {
      {"CPU sweep f64 (postflop-solver style)", false,
       [&](int b) {
         for (int k = 0; k < K; ++k) gs::showdown_sweep_f64(ix, b, bt.reach_at(k, b), bt.pay()[k], bt.out_at(k, b));
       }},
      {"CPU scan f32, 8 lanes, M5 first pass", false, [&](int b) { run_scan<8, true>(ix, bt, b, false); }},
      {"CPU scan f32, 1 terminal/pass", false, [&](int b) { run_scan<1>(ix, bt, b, false); }},
      {"CPU scan f32, 4 lanes (NEON)", false, [&](int b) { run_scan<4>(ix, bt, b, false); }},
      {"CPU scan f32, 8 lanes (NEON)", false, [&](int b) { run_scan<8>(ix, bt, b, false); }},
      {"CPU scan f32, 16 lanes (NEON)", false, [&](int b) { run_scan<16>(ix, bt, b, false); }},
      {"CPU bins f64 (postflop-solver style)", true,
       [&](int b) {
         for (int k = 0; k < K; ++k) gs::fold_bins_f64(ix, b, bt.reach_at(k, b), bt.pay()[k], bt.out_at(k, b));
       }},
      {"CPU card-sum f32, 8 lanes, M5 first pass", true, [&](int b) { run_scan<8, true>(ix, bt, b, true); }},
      {"CPU card-sum f32, 1 terminal/pass", true, [&](int b) { run_scan<1>(ix, bt, b, true); }},
      {"CPU card-sum f32, 4 lanes (NEON)", true, [&](int b) { run_scan<4>(ix, bt, b, true); }},
      {"CPU card-sum f32, 8 lanes (NEON)", true, [&](int b) { run_scan<8>(ix, bt, b, true); }},
      {"CPU card-sum f32, 16 lanes (NEON)", true, [&](int b) { run_scan<16>(ix, bt, b, true); }},
  };
  if (opt.in_place)
    vars.erase(std::remove_if(vars.begin(), vars.end(),
                              [](const Variant& v) { return v.fold || v.name.starts_with("CPU sweep"); }),
               vars.end());  // the f64 sweep reads reach while writing, so it cannot run in place
  std::vector<Row> rows(vars.size());
  for (size_t v = 0; v < vars.size(); ++v) rows[v].name = vars[v].name, rows[v].ns_1t = rows[v].ns_wall = 1e30;
  for (int rep = 0; rep < opt.reps; ++rep)
    for (size_t v = 0; v < vars.size(); ++v) {
      if (bt.in_place) clear_out(bt);  // untimed: restore the reach rows
      rows[v].ns_1t = std::min(rows[v].ns_1t, best_of(1, [&] { serial(b1, vars[v].per_board); }) / terms_1t * 1e9);
      if (bt.in_place) clear_out(bt);
      rows[v].ns_wall =
          std::min(rows[v].ns_wall, best_of(1, [&] { runner(B, vars[v].per_board); }) / terms_all * 1e9);
    }
  std::vector<Row> sd, fd;
  for (size_t v = 0; v < vars.size(); ++v) {
    if (!bt.hot) {
      clear_out(bt);
      runner(B, vars[v].per_board);
      rows[v].err = validate(ix, bt, vars[v].fold);
    }
    (vars[v].fold ? fd : sd).push_back(rows[v]);
  }

  if (opt.thread_sweep && !opt.in_place) {  // thread placement for the best kernels: wall ns per terminal, min over rounds
    std::vector<std::unique_ptr<Pool>> pools;
    std::vector<Runner> runners = {{"GCD user-initiated"}, {"GCD user-interactive", nullptr, QOS_CLASS_USER_INTERACTIVE}};
    for (int n : {4, 8, 10, 12}) {
      pools.push_back(std::make_unique<Pool>(n));
      runners.push_back({"pool " + std::to_string(n), pools.back().get()});
    }
    const int pick[4] = {4, 5, 10, 11};  // showdown 8 / 16 lanes, fold 8 / 16 lanes
    std::vector<std::vector<double>> t(runners.size(), std::vector<double>(4, 1e30));
    for (int rep = 0; rep < opt.reps; ++rep)
      for (size_t r = 0; r < runners.size(); ++r)
        for (int v = 0; v < 4; ++v)
          t[r][v] = std::min(t[r][v], best_of(1, [&] { runners[r](B, vars[pick[v]].per_board); }) / terms_all * 1e9);
    std::printf("\n  Thread placement (machine ns/terminal)      showdown x8  showdown x16  fold x8  fold x16\n");
    for (size_t r = 0; r < runners.size(); ++r)
      std::printf("  %-42s %11.1f %13.1f %8.1f %9.1f\n", runners[r].name.c_str(), t[r][0], t[r][1], t[r][2], t[r][3]);
  }

  if (opt.cpu_only) {
    print_rows("Showdown", sd);
    print_rows("Fold", fd);
    auto acc = [&](std::vector<Row>& dst, const std::vector<Row>& src) {
      if (first) return void(dst = src);
      for (size_t i = 0; i < src.size(); ++i) {
        dst[i].ns_1t = 0.5 * (dst[i].ns_1t + src[i].ns_1t);
        dst[i].ns_wall = 0.5 * (dst[i].ns_wall + src[i].ns_wall);
        dst[i].err = std::max(dst[i].err, src[i].err);
      }
    };
    acc(res.showdown, sd);
    acc(res.fold, fd);
    return;
  }

  // ---------------- GPU (custom kernels) ----------------
  id<MTLBuffer> order = ctx.shared_buffer(ix.concat_order().size() * 2);
  std::memcpy(order.contents, ix.concat_order().data(), order.length);
  id<MTLBuffer> segs = ctx.shared_buffer(ix.segments().size() * 2);
  std::memcpy(segs.contents, ix.segments().data(), segs.length);
  id<MTLBuffer> lks = ctx.shared_buffer(ix.lookups().size() * sizeof(gs::TravLookup));
  std::memcpy(lks.contents, ix.lookups().data(), lks.length);
  id<MTLBuffer> same = ctx.shared_buffer(ix.same_hand().size() * 2);
  std::memcpy(same.contents, ix.same_hand().data(), same.length);
  id<MTLBuffer> board_index = ctx.shared_buffer(size_t(B) * 2);  // identity: tables are in row order
  for (int b = 0; b < B; ++b) ((uint16_t*)board_index.contents)[b] = uint16_t(b);
  gs::metal::TerminalParams params;
  params.n_trav = uint32_t(nt);
  params.n_opp = uint32_t(no);
  params.opp_stride = uint32_t(bt.rs);
  params.trav_stride = uint32_t(opt.in_place ? bt.rs : bt.os);
  params.concat_stride = uint32_t(ix.concat_stride());
  params.n_boards = uint32_t(B);
  params.n_terminals = uint32_t(K);

  id<MTLBuffer> ref_buf = nil;  // in place: pristine reach rows for GPU-side restores
  if (bt.in_place) {
    ref_buf = ctx.shared_buffer(bt.reach.length);
    std::memcpy(ref_buf.contents, bt.ref.data(), bt.reach.length);
  }
  // Times one GPU kernel configuration over the whole batch; returns best GPU ns per terminal.
  // tg_mem: threadgroup(0) bytes (prefix array for the showdown kernel).
  auto gpu_time = [&](const std::string& kernel, bool fold, int lanes, int tg, size_t tg_mem) {
    id<MTLComputePipelineState> pso = ctx.pipeline(kernel);
    if (NSUInteger(tg) > pso.maxTotalThreadsPerThreadgroup) return std::numeric_limits<double>::quiet_NaN();
    double best = 1e30;
    for (int rep = 0; rep < 6; ++rep) {  // first rep warms up clocks/caches
      if (bt.in_place) {  // untimed: restore the reach rows with a GPU blit, so the GPU does not idle (and
                          // clock down) between reps as it would during a CPU memcpy
        id<MTLCommandBuffer> rb = [ctx.queue() commandBuffer];
        id<MTLBlitCommandEncoder> blit = [rb blitCommandEncoder];
        [blit copyFromBuffer:ref_buf sourceOffset:0 toBuffer:bt.reach destinationOffset:0 size:bt.reach.length];
        [blit endEncoding];
        [rb commit];
      }
      id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
      id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
      [enc setComputePipelineState:pso];
      [enc setBuffer:bt.reach offset:0 atIndex:0];
      [enc setBuffer:(opt.in_place ? bt.reach : bt.out) offset:0 atIndex:1];
      [enc setBuffer:bt.payoff offset:0 atIndex:2];
      [enc setBuffer:order offset:0 atIndex:3];
      [enc setBuffer:segs offset:0 atIndex:4];
      [enc setBuffer:lks offset:0 atIndex:5];
      [enc setBytes:&params length:sizeof(params) atIndex:6];
      [enc setBuffer:same offset:0 atIndex:7];
      [enc setBuffer:board_index offset:0 atIndex:gs::metal::kTermBoardIndex];
      if (tg_mem) [enc setThreadgroupMemoryLength:(tg_mem + 15) / 16 * 16 atIndex:0];
      [enc dispatchThreadgroups:MTLSizeMake(K / lanes, B, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
      [enc endEncoding];
      [cb commit];
      [cb waitUntilCompleted];
      if (cb.error) throw std::runtime_error(cb.error.localizedDescription.UTF8String);
      if (rep > 0) best = std::min(best, cb.GPUEndTime - cb.GPUStartTime);
    }
    return best / terms_all * 1e9;
  };
  auto gpu_row = [&](std::vector<Row>& rows, const std::string& label, const std::string& kernel, bool fold,
                     int lanes, int tg, size_t tg_mem) {
    clear_out(bt);
    Row row{label};
    row.ns_wall = gpu_time(kernel, fold, lanes, tg, tg_mem);
    row.err = validate(ix, bt, fold);
    rows.push_back(row);
  };
  // Sweep: lanes (terminals per threadgroup) x threadgroup size.
  for (bool fold : {false, true}) {
    if (fold && opt.in_place) continue;  // the GPU fold kernel cannot run in place
    std::printf("  GPU %s sweep (GPU ns/terminal):", fold ? "fold" : "showdown");
    double best = 1e30;
    int best_l = 0, best_tg = 0;
    for (int lanes : {1, 2, 4}) {
      for (int tg : {64, 128, 256, 512}) {
        const size_t mem = fold ? 0 : size_t(ix.concat_stride() + 1) * lanes * sizeof(float);
        if (mem > 32768) continue;
        const std::string k = std::string(fold ? "fold_scan_l" : "showdown_scan_l") + std::to_string(lanes);
        const double ns = gpu_time(k, fold, lanes, tg, mem);
        std::printf(" L%d/%d=%.1f", lanes, tg, ns);
        if (ns < best) best = ns, best_l = lanes, best_tg = tg;
      }
    }
    std::printf("\n");
    if (!fold) {  // ablation at the best config: where does the time go?
      const size_t m = size_t(ix.concat_stride() + 1) * best_l * sizeof(float);
      const std::string k = "showdown_scan_l" + std::to_string(best_l);
      double t[4];
      for (uint32_t mode = 0; mode < 4; ++mode) {
        params.mode = mode;
        t[mode] = gpu_time(k, false, best_l, best_tg, m);
      }
      params.mode = 0;
      std::printf("  ablation (L%d/%d): full %.1f | no outputs %.1f | no gather %.1f | scan only (no gather, no outputs) %.1f ns\n",
                  best_l, best_tg, t[0], t[1], t[2], t[3]);
    }
    const size_t mem = fold ? 0 : size_t(ix.concat_stride() + 1) * best_l * sizeof(float);
    const std::string k = std::string(fold ? "fold_scan_l" : "showdown_scan_l") + std::to_string(best_l);
    gpu_row(fold ? fd : sd,
            "GPU scan, best: " + std::to_string(best_l) + " terms/TG, " + std::to_string(best_tg) + " thr", k, fold,
            best_l, best_tg, mem);
  }

  // Board indirection (isomorphic layouts): the same rows with tables in a shuffled board order, reached
  // through a non-identity board_index, at the default production configuration (L4; 512 / 64 threads).
  {
    std::vector<int> perm(static_cast<size_t>(B));  // table position of row b
    for (int b = 0; b < B; ++b) perm[size_t(b)] = b;
    std::shuffle(perm.begin(), perm.end(), std::mt19937(9));
    std::vector<std::array<gs::Card, 5>> shuffled(static_cast<size_t>(B));
    for (int b = 0; b < B; ++b) shuffled[size_t(perm[size_t(b)])] = boards[size_t(b)];
    const gs::RiverTerminalIndex ix2(ix.trav_holes(), ix.opp_holes(), shuffled);
    auto upload = [&](const void* p, size_t n) {
      id<MTLBuffer> buf = ctx.shared_buffer(std::max<size_t>(n, 16));
      std::memcpy(buf.contents, p, n);
      return buf;
    };
    id<MTLBuffer> keep[4] = {order, segs, lks, board_index};
    for (int shuffled_tables = 0; shuffled_tables < 2; ++shuffled_tables) {
      if (shuffled_tables) {
        std::vector<uint16_t> bi(static_cast<size_t>(B));
        for (int b = 0; b < B; ++b) bi[size_t(b)] = uint16_t(perm[size_t(b)]);
        order = upload(ix2.concat_order().data(), ix2.concat_order().size() * 2);
        segs = upload(ix2.segments().data(), ix2.segments().size() * 2);
        lks = upload(ix2.lookups().data(), ix2.lookups().size() * sizeof(gs::TravLookup));
        board_index = upload(bi.data(), bi.size() * 2);
      }
      const std::string tag = shuffled_tables ? "shuffled board index" : "identity board index";
      gpu_row(sd, "GPU scan L4/512, " + tag, "showdown_scan_l4", false, 4, 512,
              size_t(ix.concat_stride() + 1) * 4 * sizeof(float));
      if (!opt.in_place) gpu_row(fd, "GPU scan L4/64, " + tag, "fold_scan_l4", true, 4, 64, 0);
    }
    order = keep[0], segs = keep[1], lks = keep[2], board_index = keep[3];
  }

  // ---------------- Dense GEMM: V_b = S_b (nt x no) * R_b (no x K) ----------------
  const int GB = std::min(opt.gemm_boards, B);
  if (GB > 0) {
    std::vector<float> S(size_t(GB) * nt * no), R(size_t(GB) * no * K), V(size_t(GB) * nt * K);
    const auto& T = ix.trav_holes();
    const auto& O = ix.opp_holes();
    for (int b = 0; b < GB; ++b) {
      float* s = &S[size_t(b) * nt * no];
      for (int i = 0; i < nt; ++i)
        for (int j = 0; j < no; ++j) {
          const int ri = ix.trav_rank(b, i), rj = ix.opp_rank(b, j);
          const bool ok = ri && rj && !(T[i].mask() & O[j].mask());
          s[size_t(i) * no + j] = ok ? float((ri > rj) - (ri < rj)) : 0.f;
        }
      for (int j = 0; j < no; ++j)
        for (int k = 0; k < K; ++k) R[(size_t(b) * no + j) * K + k] = bt.reach_at(k, b)[j];
    }
    auto gemm_err = [&](const float* Vp, int vstride_b) {
      // Compare V*payoff with the naive reference on a few (board, terminal) pairs.
      std::vector<float> ref(nt);
      double worst = 0;
      for (int s = 0; s < 8; ++s) {
        const int b = s * GB / 8, k = (s * 7) % K;
        gs::showdown_naive(ix, b, bt.reach_at(k, b), bt.pay()[k], ref.data());
        double scale = 0;
        for (int j = 0; j < no; ++j) scale += bt.reach_at(k, b)[j];
        scale *= bt.pay()[k];
        for (int i = 0; i < nt; ++i)
          worst = std::max(worst, std::fabs(double(Vp[size_t(b) * vstride_b + size_t(i) * K + k]) * bt.pay()[k] -
                                            ref[i]) / scale);
      }
      return worst;
    };
    const double gterms = double(GB) * K;
    {
      Row row{"Accelerate sgemm per board (BLAS threads)"};
      BLASSetThreading(BLAS_THREADING_MULTI_THREADED);
      row.ns_wall = best_of(3, [&] {
        for (int b = 0; b < GB; ++b)
          cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, nt, K, no, 1.f, &S[size_t(b) * nt * no], no,
                      &R[size_t(b) * no * K], K, 0.f, &V[size_t(b) * nt * K], K);
      }) / gterms * 1e9;
      row.err = gemm_err(V.data(), nt * K);
      sd.push_back(row);
    }
    {
      Row row{"Accelerate sgemm, 1 board/core (GCD)"};
      BLASSetThreading(BLAS_THREADING_SINGLE_THREADED);
      float* Sp = S.data();
      float* Rp = R.data();
      float* Vp = V.data();
      const size_t sstride = size_t(nt) * no, rstride = size_t(no) * K, vstride = size_t(nt) * K;
      row.ns_wall = best_of(3, [&] {
        dispatch_apply(size_t(GB), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t b) {
          cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, nt, K, no, 1.f, Sp + b * sstride, no,
                      Rp + b * rstride, K, 0.f, Vp + b * vstride, K);
        });
      }) / gterms * 1e9;
      row.err = gemm_err(V.data(), nt * K);
      BLASSetThreading(BLAS_THREADING_MULTI_THREADED);
      sd.push_back(row);
    }
    for (MPSDataType dt : {MPSDataTypeFloat32, MPSDataTypeFloat16}) {
      const size_t es = dt == MPSDataTypeFloat16 ? 2 : 4;
      id<MTLBuffer> bS = ctx.shared_buffer(S.size() * es), bR = ctx.shared_buffer(R.size() * es),
                    bV = ctx.shared_buffer(V.size() * es);
      auto fill = [&](id<MTLBuffer> buf, const std::vector<float>& src) {
        if (es == 4) std::memcpy(buf.contents, src.data(), src.size() * 4);
        else {
          auto* h = (__fp16*)buf.contents;
          for (size_t i = 0; i < src.size(); ++i) h[i] = __fp16(src[i]);
        }
      };
      fill(bS, S);
      fill(bR, R);
      auto desc = [&](int rows, int cols) {
        return [MPSMatrixDescriptor matrixDescriptorWithRows:rows
                                                     columns:cols
                                                    matrices:GB
                                                    rowBytes:cols * es
                                                 matrixBytes:size_t(rows) * cols * es
                                                    dataType:dt];
      };
      MPSMatrix* mS = [[MPSMatrix alloc] initWithBuffer:bS descriptor:desc(nt, no)];
      MPSMatrix* mR = [[MPSMatrix alloc] initWithBuffer:bR descriptor:desc(no, K)];
      MPSMatrix* mV = [[MPSMatrix alloc] initWithBuffer:bV descriptor:desc(nt, K)];
      MPSMatrixMultiplication* mm = [[MPSMatrixMultiplication alloc] initWithDevice:ctx.device()
                                                                      transposeLeft:NO
                                                                     transposeRight:NO
                                                                         resultRows:nt
                                                                      resultColumns:K
                                                                    interiorColumns:no
                                                                              alpha:1.0
                                                                               beta:0.0];
      mm.batchStart = 0;
      mm.batchSize = GB;
      double best = 1e30;
      for (int rep = 0; rep < 6; ++rep) {
        id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
        [mm encodeToCommandBuffer:cb leftMatrix:mS rightMatrix:mR resultMatrix:mV];
        [cb commit];
        [cb waitUntilCompleted];
        if (rep > 0) best = std::min(best, cb.GPUEndTime - cb.GPUStartTime);
      }
      std::vector<float> Vf(V.size());
      if (es == 4) std::memcpy(Vf.data(), bV.contents, Vf.size() * 4);
      else {
        auto* h = (const __fp16*)bV.contents;
        for (size_t i = 0; i < Vf.size(); ++i) Vf[i] = float(h[i]);
      }
      Row row{std::string("MPS batched GEMM ") + (es == 2 ? "fp16" : "fp32")};
      row.ns_wall = best / gterms * 1e9;
      row.err = gemm_err(Vf.data(), nt * K);
      sd.push_back(row);
    }
  }

  print_rows("Showdown", sd);
  print_rows("Fold", fd);
  // Accumulate (average over directions).
  auto acc = [&](std::vector<Row>& dst, const std::vector<Row>& src) {
    if (first) {
      dst = src;
      return;
    }
    for (size_t i = 0; i < src.size(); ++i) {
      dst[i].ns_1t = 0.5 * (dst[i].ns_1t + src[i].ns_1t);
      dst[i].ns_wall = 0.5 * (dst[i].ns_wall + src[i].ns_wall);
      dst[i].err = std::max(dst[i].err, src[i].err);
    }
  };
  acc(res.showdown, sd);
  acc(res.fold, fd);
}

}  // namespace

int main(int argc, char** argv) {
  @autoreleasepool {
    std::string path = GPUSOLVER_SOURCE_DIR "/bench/data/srp_btn_bb_QsJh2h.txt";
    Options opt;
    for (int i = 1; i < argc; ++i) {
      if (!std::strcmp(argv[i], "--terminals") && i + 1 < argc) opt.K = std::atoi(argv[++i]);
      else if (!std::strcmp(argv[i], "--gemm-boards") && i + 1 < argc) opt.gemm_boards = std::atoi(argv[++i]);
      else if (!std::strcmp(argv[i], "--reps") && i + 1 < argc) opt.reps = std::max(1, std::atoi(argv[++i]));
      else if (!std::strcmp(argv[i], "--threads") && i + 1 < argc) opt.threads = std::atoi(argv[++i]);
      else if (!std::strcmp(argv[i], "--boards") && i + 1 < argc) opt.boards = std::atoi(argv[++i]);
      else if (!std::strcmp(argv[i], "--cpu-only")) opt.cpu_only = true;
      else if (!std::strcmp(argv[i], "--hot-rows")) opt.hot_rows = opt.cpu_only = true;
      else if (!std::strcmp(argv[i], "--in-place")) opt.in_place = true, opt.gemm_boards = 0;
      else if (!std::strcmp(argv[i], "--thread-sweep")) opt.thread_sweep = true;
      else path = argv[i];
    }
    if (opt.hot_rows && opt.in_place) {  // in place, the shared hot rows would feed outputs back as reach
      std::fprintf(stderr, "--hot-rows cannot be combined with --in-place\n");
      return 2;
    }
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    opt.K = (opt.K + 15) / 16 * 16;  // multiple of the widest SIMD batch
    Spot spot = load_spot(path);
    std::vector<std::array<gs::Card, 5>> boards;
    const gs::CardMask fm = gs::mask_of(spot.flop);
    for (int t = 0; t < 52; ++t)
      for (int r = t + 1; r < 52; ++r)
        if (!(fm & (gs::card_bit(gs::Card(t)) | gs::card_bit(gs::Card(r)))))
          boards.push_back({spot.flop[0], spot.flop[1], spot.flop[2], gs::Card(t), gs::Card(r)});
    if (opt.boards > 0 && opt.boards < int(boards.size())) {  // evenly spaced subset
      std::vector<std::array<gs::Card, 5>> sub;
      for (int i = 0; i < opt.boards; ++i) sub.push_back(boards[size_t(i) * boards.size() / size_t(opt.boards)]);
      boards = std::move(sub);
    }

    gs::metal::Context ctx;
    std::printf("%s\nspot %s: flop", ctx.description().c_str(), path.c_str());
    for (auto c : spot.flop) std::printf(" %s", gs::card_string(c).c_str());
    std::printf(", OOP %zu hands, IP %zu hands, %zu river boards\n", spot.oop.size(), spot.ip.size(), boards.size());

    std::unique_ptr<Pool> pool;
    Runner runner{"GCD"};
    if (opt.threads > 0) {
      pool = std::make_unique<Pool>(opt.threads);
      runner = {"pool " + std::to_string(opt.threads), pool.get()};
    }
    std::printf("CPU machine runs: %s; %d interleaved rounds\n", runner.name.c_str(), opt.reps);
    Results res;
    bench_direction(ctx, "OOP traverses", spot.oop, spot.ip, boards, opt, runner, res, true);
    bench_direction(ctx, "IP traverses", spot.ip, spot.oop, boards, opt, runner, res, false);

    std::printf("\n== Average over both directions (postflop-solver measured in-solver: showdown ~1500 CPU-ns, "
                "fold ~940 CPU-ns per terminal; ~135 / ~85 wall-ns at its 11-core occupancy)\n");
    print_rows("Showdown", res.showdown);
    print_rows("Fold", res.fold);
  }
  return 0;
}
