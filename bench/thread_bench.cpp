// Threading-layer benchmark (M4/M6): gs::ThreadPool against GCD dispatch_apply and a classic
// mutex + condition-variable pool, on the work shapes of the CPU solver.
//
//   1. per-call overhead: empty parallel_for (warm: back-to-back calls; cold: after the workers fell asleep),
//      team barriers;
//   2. (a) regret-matching-like Eigen kernel, 500 hands x 3 actions, arena-like [board][action][hand] blocks,
//      over 2,000 boards: one big level, a grain sweep, and many small levels separated by barriers;
//   3. (b) the CPU terminal kernels showdown_scan<8> / fold_scan<8> over all 1,176 river boards x 64
//      terminals of the QsJh2h spot (the same data as terminal_bench);
//   4. P-cores vs E-cores (QoS), and the M6 case: a GPU-feeder thread that must wake on time while the pool
//      is saturated.
//
// Timings are min-of-N with backends interleaved round by round. The machine may be shared: indicative.
//
// Usage: thread_bench [--quick] [--section N] [--pool-qos QOS] [ranges-file]
//   QOS: user-interactive (default) | user-initiated | utility: pool workers and master
//   sections: 1 overhead, 2 regret matching, 3 levels, 4 terminal kernels, 5 QoS, 6 M6 feeder; 0 = all
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/qos.h>

#include <Eigen/Core>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/terminal_eval.hpp"
#include "gpusolver/thread_pool.hpp"

namespace {

using Clock = std::chrono::steady_clock;
double secs_since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

bool g_quick = false;
// QoS of the pool's threads and of the master (--pool-qos); sections 5 and 6 set their own.
gs::ThreadQos g_pool_qos = gs::ThreadQos::kUserInteractive;
int g_section = 0;  // 0 = all

// ---------------------------------------------------------------------------------------------------------
// Backends behind one interface: pfor(n, grain, body(b, e, worker)).
// ---------------------------------------------------------------------------------------------------------

struct Backend {
  virtual ~Backend() = default;
  virtual const char* name() const = 0;
  virtual int threads() const = 0;
  // body(b, e, w) through a plain function pointer + context (no allocation, same cost for all backends).
  virtual void pfor_raw(std::size_t n, std::size_t grain, void (*fn)(void*, std::size_t, std::size_t, int),
                        void* ctx) = 0;
  template <class F>
  void pfor(std::size_t n, std::size_t grain, F&& f) {
    using Fn = std::remove_reference_t<F>;
    pfor_raw(
        n, grain, [](void* c, std::size_t b, std::size_t e, int w) { (*static_cast<Fn*>(c))(b, e, w); },
        const_cast<void*>(static_cast<const void*>(&f)));
  }
};

struct PoolBackend final : Backend {
  gs::ThreadPool pool;
  std::string label;
  PoolBackend(int n, std::int64_t spin_ns, gs::ThreadQos qos = g_pool_qos, const char* tag = nullptr)
      : pool([&] {
          gs::ThreadPoolOptions o;
          o.num_threads = n;
          o.spin_ns = spin_ns;
          o.qos = qos;
          o.scratch_bytes = 64 * 1024;
          return o;
        }()) {
    label = tag ? tag : (spin_ns > 0 ? "pool spin" : "pool block");
  }
  const char* name() const override { return label.c_str(); }
  int threads() const override { return pool.num_threads(); }
  void pfor_raw(std::size_t n, std::size_t grain, void (*fn)(void*, std::size_t, std::size_t, int),
                void* ctx) override {
    pool.parallel_for(0, n, grain, [&](std::size_t b, std::size_t e, int w) { fn(ctx, b, e, w); });
  }
};

// dispatch_apply over `threads` participants on the USER_INTERACTIVE global queue; each participant claims
// chunks from a shared counter, and its iteration index is the worker index (for scratch).
struct GcdBackend final : Backend {
  int n;
  explicit GcdBackend(int threads) : n(threads) {}
  const char* name() const override { return "GCD apply"; }
  int threads() const override { return n; }
  struct Ctx {
    void (*fn)(void*, std::size_t, std::size_t, int);
    void* ctx;
    std::size_t n, grain, nchunks;
    alignas(128) std::atomic<std::size_t> next{0};
  };
  void pfor_raw(std::size_t total, std::size_t grain, void (*fn)(void*, std::size_t, std::size_t, int),
                void* ctx) override {
    if (!grain) grain = std::max<std::size_t>(1, total / (std::size_t(n) * 8));
    Ctx c{fn, ctx, total, grain, (total + grain - 1) / grain};
    dispatch_apply_f(std::size_t(n), dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &c,
                     [](void* p, std::size_t w) {
                       auto* c = static_cast<Ctx*>(p);
                       for (;;) {
                         const std::size_t k = c->next.fetch_add(1, std::memory_order_relaxed);
                         if (k >= c->nchunks) return;
                         const std::size_t b = k * c->grain;
                         c->fn(c->ctx, b, std::min(c->n, b + c->grain), int(w));
                       }
                     });
  }
};

// Textbook pool: workers sleep on a condition variable; the master waits on a second one.
struct CvBackend final : Backend {
  int n;
  std::vector<std::thread> threads_;
  std::mutex m;
  std::condition_variable start_cv, done_cv;
  unsigned gen = 0;
  int remaining = 0;
  bool stop = false;
  void (*fn)(void*, std::size_t, std::size_t, int) = nullptr;
  void* ctx = nullptr;
  std::size_t total = 0, grain = 1, nchunks = 0;
  alignas(128) std::atomic<std::size_t> next{0};

  explicit CvBackend(int threads) : n(threads) {
    for (int w = 1; w < n; ++w)
      threads_.emplace_back([this, w] {
        gs::set_current_thread_qos(gs::ThreadQos::kUserInteractive);
        unsigned seen = 0;
        for (;;) {
          {
            std::unique_lock lk(m);
            start_cv.wait(lk, [&] { return stop || gen != seen; });
            if (stop) return;
            seen = gen;
          }
          work(w);
          std::lock_guard lk(m);
          if (--remaining == 0) done_cv.notify_one();
        }
      });
  }
  ~CvBackend() override {
    {
      std::lock_guard lk(m);
      stop = true;
    }
    start_cv.notify_all();
    for (auto& t : threads_) t.join();
  }
  const char* name() const override { return "condvar pool"; }
  int threads() const override { return n; }
  void work(int w) {
    for (;;) {
      const std::size_t k = next.fetch_add(1, std::memory_order_relaxed);
      if (k >= nchunks) return;
      const std::size_t b = k * grain;
      fn(ctx, b, std::min(total, b + grain), w);
    }
  }
  void pfor_raw(std::size_t t, std::size_t g, void (*f)(void*, std::size_t, std::size_t, int),
                void* c) override {
    if (!g) g = std::max<std::size_t>(1, t / (std::size_t(n) * 8));
    {
      std::lock_guard lk(m);
      fn = f, ctx = c, total = t, grain = g, nchunks = (t + g - 1) / g;
      next.store(0);
      remaining = n - 1;
      ++gen;
    }
    start_cv.notify_all();
    work(0);
    std::unique_lock lk(m);
    done_cv.wait(lk, [&] { return remaining == 0; });
  }
};

std::vector<std::unique_ptr<Backend>> make_backends(int n) {
  std::vector<std::unique_ptr<Backend>> v;
  v.push_back(std::make_unique<PoolBackend>(n, 100'000));
  v.push_back(std::make_unique<PoolBackend>(n, 0));
  v.push_back(std::make_unique<GcdBackend>(n));
  v.push_back(std::make_unique<CvBackend>(n));
  return v;
}

// Interleaved min-of-N: rounds x backends, each sample = f(backend) seconds.
std::vector<double> interleaved(std::vector<std::unique_ptr<Backend>>& bs, int rounds,
                                const std::function<double(Backend&)>& f) {
  std::vector<double> best(bs.size(), 1e30);
  for (int r = 0; r < rounds; ++r)
    for (std::size_t i = 0; i < bs.size(); ++i) best[i] = std::min(best[i], f(*bs[i]));
  return best;
}

// ---------------------------------------------------------------------------------------------------------
// 1. Overhead
// ---------------------------------------------------------------------------------------------------------

void bench_overhead(const std::vector<int>& counts) {
  std::printf("\n== 1. Per-call overhead, empty body (us per call; min over interleaved rounds)\n");
  std::printf("  %-8s %-14s %12s %12s %12s\n", "threads", "backend", "n=threads", "n=2000 auto",
              "cold n=thr");
  const int calls = g_quick ? 2000 : 20000;
  for (int n : counts) {
    auto bs = make_backends(n);
    auto empty = [](std::size_t, std::size_t, int) {};
    auto warm = [&](std::size_t items) {
      return interleaved(bs, g_quick ? 3 : 7, [&](Backend& b) {
        for (int i = 0; i < 100; ++i) b.pfor(items, 1, empty);
        const auto t0 = Clock::now();
        for (int i = 0; i < calls; ++i) b.pfor(items, items == 2000 ? 0 : 1, empty);
        return secs_since(t0) / calls;
      });
    };
    const auto w1 = warm(std::size_t(n));
    const auto w2 = warm(2000);
    // Cold: wait 3 ms (pool workers stop spinning after 0.1 ms and block), then time one call.
    std::vector<std::vector<double>> cold(bs.size());
    for (int r = 0; r < (g_quick ? 20 : 100); ++r)
      for (std::size_t i = 0; i < bs.size(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        const auto t0 = Clock::now();
        bs[i]->pfor(std::size_t(n), 1, empty);
        cold[i].push_back(secs_since(t0));
      }
    for (std::size_t i = 0; i < bs.size(); ++i) {
      std::sort(cold[i].begin(), cold[i].end());
      std::printf("  %-8d %-14s %12.2f %12.2f %12.2f (median)\n", n, bs[i]->name(), w1[i] * 1e6, w2[i] * 1e6,
                  cold[i][cold[i].size() / 2] * 1e6);
    }
  }
  // Team barrier cost.
  std::printf("\n  team barrier (spinning pool): us per barrier / per empty for_each\n");
  for (int n : counts) {
    if (n == 1) continue;
    gs::ThreadPoolOptions o;
    o.num_threads = n;
    gs::ThreadPool pool(o);
    const int L = g_quick ? 2000 : 20000;
    double bar = 1e30, fe = 1e30;
    for (int r = 0; r < 5; ++r) {
      auto t0 = Clock::now();
      pool.team([&](gs::Team& t) {
        for (int l = 0; l < L; ++l) t.barrier();
      });
      bar = std::min(bar, secs_since(t0) / L);
      t0 = Clock::now();
      pool.team([&](gs::Team& t) {
        for (int l = 0; l < L; ++l) t.for_each(0, std::size_t(n), 1, [](std::size_t, int) {});
      });
      fe = std::min(fe, secs_since(t0) / L);
    }
    std::printf("  %-8d %-14s %12.2f %12.2f\n", n, "pool team", bar * 1e6, fe * 1e6);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 2. (a) Regret matching + reach propagation, Eigen over arena-like blocks.
// ---------------------------------------------------------------------------------------------------------

constexpr int kHands = 500, kStride = 512, kActions = 3;

struct RmData {
  int boards;
  float* regret;  // [board][action][kStride]
  float* reach;   // [board][kStride]
  float* child;   // [board][action][kStride]
  std::unique_ptr<float[], void (*)(void*)> mem{nullptr, std::free};
  explicit RmData(int B) : boards(B) {
    const std::size_t nr = std::size_t(B) * kActions * kStride, np = std::size_t(B) * kStride;
    mem.reset(static_cast<float*>(std::aligned_alloc(16384, (2 * nr + np) * sizeof(float))));
    regret = mem.get();
    child = regret + nr;
    reach = child + nr;
    std::mt19937 rng(7);
    std::normal_distribution<float> nd(0.f, 1.f);
    for (std::size_t i = 0; i < nr; ++i) regret[i] = nd(rng);
    for (std::size_t i = 0; i < np; ++i) reach[i] = std::abs(nd(rng));
    std::memset(child, 0, nr * sizeof(float));
  }
  double bytes_per_board() const { return double(kActions * 2 + 1) * kHands * sizeof(float); }
};

// sigma_a = max(r_a, 0) / sum_b max(r_b, 0) (uniform if the sum is 0); child_a = reach * sigma_a.
// `tmp` is per-worker scratch (kStride floats).
inline void regret_match_board(const RmData& d, int b, float* tmp) {
  using CMap = Eigen::Map<const Eigen::ArrayXf, Eigen::Aligned64>;
  using Map = Eigen::Map<Eigen::ArrayXf, Eigen::Aligned64>;
  const float* r = d.regret + std::size_t(b) * kActions * kStride;
  float* c = d.child + std::size_t(b) * kActions * kStride;
  CMap r0(r, kHands), r1(r + kStride, kHands), r2(r + 2 * kStride, kHands);
  CMap p(d.reach + std::size_t(b) * kStride, kHands);
  Map inv(tmp, kHands);
  inv = r0.max(0.f) + r1.max(0.f) + r2.max(0.f);
  inv = (inv > 0.f).select(inv.inverse(), 0.f);
  const auto uniform = (inv == 0.f).cast<float>() * (1.f / kActions);
  Map(c, kHands) = (r0.max(0.f) * inv + uniform) * p;
  Map(c + kStride, kHands) = (r1.max(0.f) * inv + uniform) * p;
  Map(c + 2 * kStride, kHands) = (r2.max(0.f) * inv + uniform) * p;
}

void bench_regret_matching(const std::vector<int>& counts) {
  const int B = 2000;
  RmData d(B);
  std::vector<float> serial_tmp(kStride);
  const int rounds = g_quick ? 5 : 15;

  // Serial reference (no pool at all).
  double t1 = 1e30;
  for (int r = 0; r < rounds; ++r) {
    const auto t0 = Clock::now();
    for (int b = 0; b < B; ++b) regret_match_board(d, b, serial_tmp.data());
    t1 = std::min(t1, secs_since(t0));
  }
  std::printf("\n== 2. Regret matching + reach x sigma (Eigen), %d hands x %d actions, %d boards per level\n",
              kHands, kActions, B);
  std::printf("  serial loop: %.1f us per level (%.0f ns per board, %.1f GB/s)\n", t1 * 1e6, t1 / B * 1e9,
              d.bytes_per_board() * B / t1 / 1e9);
  std::printf("  %-8s %-14s %12s %10s %10s %10s\n", "threads", "backend", "us/level", "ns/board", "speedup",
              "GB/s");
  auto level = [&](Backend& bk, std::size_t grain) {
    const auto t0 = Clock::now();
    bk.pfor(std::size_t(B), grain, [&](std::size_t b0, std::size_t e, int) {
      alignas(64) float tmp[kStride];  // same for every backend (the pool's scratch is used in the team test)
      for (std::size_t b = b0; b < e; ++b) regret_match_board(d, int(b), tmp);
    });
    return secs_since(t0);
  };
  for (int n : counts) {
    auto bs = make_backends(n);
    const auto best = interleaved(bs, rounds, [&](Backend& bk) {
      level(bk, 0);
      return level(bk, 0);
    });
    for (std::size_t i = 0; i < bs.size(); ++i)
      std::printf("  %-8d %-14s %12.1f %10.0f %10.2f %10.1f\n", n, bs[i]->name(), best[i] * 1e6,
                  best[i] / B * 1e9, t1 / best[i], d.bytes_per_board() * B / best[i] / 1e9);
  }

  // Grain sweep at 12 threads (pool spin).
  {
    std::printf("\n  grain sweep, pool spin, %d threads (us per level):", counts.back());
    std::vector<std::unique_ptr<Backend>> bs;
    bs.push_back(std::make_unique<PoolBackend>(counts.back(), 100'000));
    for (std::size_t g : {std::size_t(1), std::size_t(4), std::size_t(16), std::size_t(0), std::size_t(64),
                          std::size_t(167)}) {
      const auto best = interleaved(bs, rounds, [&](Backend& bk) { return level(bk, g); });
      std::printf("  g=%s%zu: %.0f", g ? "" : "auto ",
                  g ? g : std::size_t(B) / (std::size_t(counts.back()) * 8), best[0] * 1e6);
    }
    std::printf("\n");
  }
}

void bench_levels(const std::vector<int>& counts) {
  const int B = 2000;
  RmData d(B);
  std::vector<float> serial_tmp(kStride);
  const int rounds = g_quick ? 5 : 15;
  // Many small levels with barriers: M4's turn levels are ~10-50 nodes x 49 boards, river levels in a
  // 4-turn chunk ~100 nodes x 192 boards. Work items of ~1 us here.
  std::printf(
      "\n== 3. Levels: 200 levels of W items (1 item = 1 board above); us per level and "
      "efficiency vs serial\n");
  std::printf("  %-8s %-24s", "threads", "variant");
  const std::vector<int> widths = {12, 48, 192, 768};
  for (int w : widths) std::printf(" %9s%-4d", "W=", w);
  std::printf("\n");
  const int L = 200;
  std::vector<double> serial_level(widths.size());
  for (std::size_t k = 0; k < widths.size(); ++k) {
    double best = 1e30;
    for (int r = 0; r < rounds; ++r) {
      const auto t0 = Clock::now();
      for (int l = 0; l < L; ++l)
        for (int b = 0; b < widths[k]; ++b) regret_match_board(d, (l * 7 + b) % B, serial_tmp.data());
      best = std::min(best, secs_since(t0) / L);
    }
    serial_level[k] = best;
  }
  std::printf("  %-8d %-24s", 1, "serial");
  for (double s : serial_level) std::printf(" %8.1f      ", s * 1e6);
  std::printf("\n");
  for (int n : counts) {
    if (n == 1) continue;
    auto bs = make_backends(n);
    gs::ThreadPoolOptions o;
    o.num_threads = n;
    o.scratch_bytes = kStride * sizeof(float);
    gs::ThreadPool team_pool(o);
    std::vector<std::vector<double>> res(bs.size() + 1, std::vector<double>(widths.size(), 1e30));
    for (int r = 0; r < rounds; ++r) {
      for (std::size_t k = 0; k < widths.size(); ++k) {
        const std::size_t W = std::size_t(widths[k]);
        for (std::size_t i = 0; i < bs.size(); ++i) {
          const auto t0 = Clock::now();
          for (int l = 0; l < L; ++l)
            bs[i]->pfor(W, 0, [&](std::size_t b0, std::size_t e, int) {
              alignas(64) float tmp[kStride];
              for (std::size_t b = b0; b < e; ++b) regret_match_board(d, int((l * 7 + b) % B), tmp);
            });
          res[i][k] = std::min(res[i][k], secs_since(t0) / L);
        }
        const auto t0 = Clock::now();
        team_pool.team([&](gs::Team& t) {
          for (int l = 0; l < L; ++l)
            t.for_each(0, W, 0, [&](std::size_t b0, std::size_t e, int w) {
              float* tmp = team_pool.scratch_as<float>(w);
              for (std::size_t b = b0; b < e; ++b) regret_match_board(d, int((l * 7 + b) % B), tmp);
            });
        });
        res[bs.size()][k] = std::min(res[bs.size()][k], secs_since(t0) / L);
      }
    }
    for (std::size_t i = 0; i <= bs.size(); ++i) {
      std::string nm = i < bs.size() ? std::string(bs[i]->name()) + " per level" : "pool team for_each";
      std::printf("  %-8d %-24s", n, nm.c_str());
      for (std::size_t k = 0; k < widths.size(); ++k)
        std::printf(" %8.1f (%2.0f%%)", res[i][k] * 1e6, 100.0 * serial_level[k] / (res[i][k] * n));
      std::printf("\n");
    }
  }
}

// ---------------------------------------------------------------------------------------------------------
// 3. (b) Terminal kernels.
// ---------------------------------------------------------------------------------------------------------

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

struct TermData {
  const gs::RiverTerminalIndex& ix;
  int K, B, nt, no;
  std::vector<float> reach, out, payoff;  // [K][B][no], [K][B][nt], [K]
  TermData(const gs::RiverTerminalIndex& index, int k) : ix(index), K(k), B(index.n_boards()) {
    nt = ix.n_trav(), no = ix.n_opp();
    reach.resize(std::size_t(K) * B * no);
    out.resize(std::size_t(K) * B * nt);
    payoff.resize(std::size_t(K));
    std::mt19937 rng(1);
    std::uniform_real_distribution<float> u(0.f, 1.f);
    for (int t = 0; t < K; ++t) {
      payoff[std::size_t(t)] = 0.5f + 4.f * u(rng);
      for (int b = 0; b < B; ++b) {
        float* r = reach_at(t, b);
        for (int j = 0; j < no; ++j) r[j] = (ix.opp_rank(b, j) == 0 || u(rng) < 0.15f) ? 0.f : u(rng);
      }
    }
  }
  float* reach_at(int k, int b) { return reach.data() + (std::size_t(k) * B + b) * no; }
  float* out_at(int k, int b) { return out.data() + (std::size_t(k) * B + b) * nt; }
  void board(int b, bool fold) {
    for (int k0 = 0; k0 < K; k0 += 8) {
      const float* r[8];
      float* o[8];
      for (int w = 0; w < 8; ++w) r[w] = reach_at(k0 + w, b), o[w] = out_at(k0 + w, b);
      if (fold)
        gs::fold_scan<8>(ix, b, r, payoff.data() + k0, o);
      else
        gs::showdown_scan<8>(ix, b, r, payoff.data() + k0, o);
    }
  }
};

double term_pass(Backend& bk, TermData& td, bool fold) {
  const auto t0 = Clock::now();
  bk.pfor(std::size_t(td.B), 1, [&](std::size_t b0, std::size_t e, int) {
    for (std::size_t b = b0; b < e; ++b) td.board(int(b), fold);
  });
  return secs_since(t0);
}

void bench_terminals(const std::vector<int>& counts, TermData& td) {
  const double terms = double(td.K) * td.B;
  const int rounds = g_quick ? 2 : 5;
  std::printf(
      "\n== 4. Terminal kernels (showdown_scan<8> / fold_scan<8>), %d boards x %d terminals, "
      "OOP traverses (%d / %d hands); grain 1 board\n",
      td.B, td.K, td.nt, td.no);
  double s1 = 1e30, f1 = 1e30;
  for (int r = 0; r < rounds; ++r) {
    auto t0 = Clock::now();
    for (int b = 0; b < td.B; ++b) td.board(b, false);
    s1 = std::min(s1, secs_since(t0));
    t0 = Clock::now();
    for (int b = 0; b < td.B; ++b) td.board(b, true);
    f1 = std::min(f1, secs_since(t0));
  }
  std::printf("  serial: showdown %.1f ns/terminal, fold %.1f ns/terminal\n", s1 / terms * 1e9,
              f1 / terms * 1e9);
  std::printf("  %-8s %-14s %16s %9s %16s %9s\n", "threads", "backend", "showdown ns/term", "speedup",
              "fold ns/term", "speedup");
  for (int n : counts) {
    auto bs = make_backends(n);
    const auto sd = interleaved(bs, rounds, [&](Backend& bk) { return term_pass(bk, td, false); });
    const auto fd = interleaved(bs, rounds, [&](Backend& bk) { return term_pass(bk, td, true); });
    for (std::size_t i = 0; i < bs.size(); ++i)
      std::printf("  %-8d %-14s %16.1f %9.2f %16.1f %9.2f\n", n, bs[i]->name(), sd[i] / terms * 1e9,
                  s1 / sd[i], fd[i] / terms * 1e9, f1 / fd[i]);
  }
}

// ---------------------------------------------------------------------------------------------------------
// 4. P vs E cores, and the M6 feeder thread.
// ---------------------------------------------------------------------------------------------------------

void bench_qos(TermData& td) {
  const double terms = double(td.K) * td.B;
  std::printf("\n== 5. Core types via QoS (4 pool threads incl. master; master QoS set to match)\n");
  struct Q {
    const char* name;
    gs::ThreadQos q;
  };
  for (Q q : {Q{"user-interactive (P)", gs::ThreadQos::kUserInteractive},
              Q{"utility", gs::ThreadQos::kUtility}, Q{"background (E only)", gs::ThreadQos::kBackground}}) {
    double best = 1e30;
    std::thread t([&] {
      gs::set_current_thread_qos(q.q);
      PoolBackend pb(4, 100'000, q.q);
      for (int r = 0; r < (g_quick ? 2 : 3); ++r) best = std::min(best, term_pass(pb, td, false));
    });
    t.join();
    std::printf("  %-22s showdown %.1f ns/terminal (%.0f ns per terminal per thread)\n", q.name,
                best / terms * 1e9, best / terms * 1e9 * 4);
  }
}

// A feeder thread wakes every `period` (absolute deadlines, mach_wait_until), does `busy` of work, and
// records how late it woke. Meanwhile the pool runs terminal passes back to back.
void bench_feeder(TermData& td, int total_cores) {
  std::printf(
      "\n== 6. M6 feeder: a thread waking every 250 us (absolute deadlines) for 20 us of work while the pool "
      "runs showdown passes back to back\n");
  std::printf("  %-28s %16s %12s %12s %12s %14s %10s\n", "pool threads + feeder", "showdown ns/term",
              "wake p50 us", "p99 us", "max us", "done p99 us", "wakeups");
  const double terms = double(td.K) * td.B;
  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  auto to_ticks = [&](double us) { return std::uint64_t(us * 1e3 * tb.denom / tb.numer); };
  auto to_us = [&](std::uint64_t ticks) { return double(ticks) * tb.numer / tb.denom / 1e3; };
  // Calibrate ~20 us of work.
  int spin_iters = 1000;
  {
    volatile double sink = 0;
    double best = 1e30;
    for (int r = 0; r < 50; ++r) {
      const auto t0 = Clock::now();
      for (int k = 0; k < spin_iters; ++k) sink = sink + 1.0;
      best = std::min(best, secs_since(t0));
    }
    spin_iters = int(spin_iters * 20e-6 / best);
  }
  enum Feeder { kNone, kQos, kRealtime };
  const char* names[] = {"", " + QoS-UI feeder", " + real-time feeder"};
  for (int n : {total_cores, total_cores - 1, total_cores - 4}) {
    for (Feeder kind : {kNone, kQos, kRealtime}) {
      PoolBackend pb(n, 100'000);
      std::atomic<bool> stop{false};
      std::vector<double> late, done_late;
      late.reserve(100000);
      done_late.reserve(100000);
      bool rt_ok = true;
      std::atomic<bool> started{false};
      std::thread f;
      if (kind != kNone)
        f = std::thread([&] {
          gs::set_current_thread_qos(gs::ThreadQos::kUserInteractive);
          if (kind == kRealtime) rt_ok = gs::set_current_thread_time_constraint(250'000, 50'000, 100'000);
          started.store(true);
          std::uint64_t next = mach_absolute_time() + to_ticks(250);
          volatile double sink = 0;
          while (!stop.load(std::memory_order_relaxed)) {
            mach_wait_until(next);
            const std::uint64_t now = mach_absolute_time();
            late.push_back(to_us(now - next));
            // A fixed amount (~20 us) of CPU work, so preemption shows up as late completion.
            for (int k = 0; k < spin_iters; ++k) sink = sink + 1.0;
            done_late.push_back(to_us(mach_absolute_time() - next));
            next += to_ticks(250);
            if (next < mach_absolute_time()) next = mach_absolute_time() + to_ticks(250);
          }
        });
      while (kind != kNone && !started.load()) std::this_thread::yield();  // M6 starts the feeder first
      double best = 1e30;
      for (int r = 0; r < (g_quick ? 3 : 8); ++r) best = std::min(best, term_pass(pb, td, false));
      stop.store(true);
      if (f.joinable()) f.join();
      char label[64];
      std::snprintf(label, sizeof label, "%d%s%s", n, names[kind], rt_ok ? "" : " (policy FAILED)");
      if (kind != kNone && !late.empty()) {
        std::sort(late.begin(), late.end());
        std::sort(done_late.begin(), done_late.end());
        std::printf("  %-28s %16.1f %12.1f %12.1f %12.1f %14.1f %10zu\n", label, best / terms * 1e9,
                    late[late.size() / 2], late[late.size() * 99 / 100], late.back(),
                    done_late[done_late.size() * 99 / 100], late.size());
      } else {
        std::printf("  %-28s %16.1f\n", label, best / terms * 1e9);
      }
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::string path = GPUSOLVER_SOURCE_DIR "/bench/data/srp_btn_bb_QsJh2h.txt";
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--quick"))
      g_quick = true;
    else if (!std::strcmp(argv[i], "--section") && i + 1 < argc)
      g_section = std::atoi(argv[++i]);
    else if (!std::strcmp(argv[i], "--pool-qos") && i + 1 < argc) {
      const char* q = argv[++i];
      g_pool_qos = !std::strcmp(q, "utility")          ? gs::ThreadQos::kUtility
                   : !std::strcmp(q, "user-initiated") ? gs::ThreadQos::kUserInitiated
                                                       : gs::ThreadQos::kUserInteractive;
    } else
      path = argv[i];
  }
  gs::set_current_thread_qos(g_pool_qos);  // the master is a participant
  const gs::CpuTopology topo = gs::cpu_topology();
  std::printf("CPU: %d P-cores + %d E-cores (%d logical); default pool threads %d; pool and master QoS %s\n",
              topo.performance_cores, topo.efficiency_cores, topo.logical_cpus, gs::default_thread_count(),
              g_pool_qos == gs::ThreadQos::kUtility         ? "utility"
              : g_pool_qos == gs::ThreadQos::kUserInitiated ? "user-initiated"
                                                            : "user-interactive");
  const int all = topo.logical_cpus;
  std::vector<int> counts = {1, 4, 8};
  if (all > 8) counts.push_back(all - 2), counts.push_back(all);

  auto want = [](int k) { return g_section == 0 || g_section == k; };
  if (want(1)) bench_overhead({4, 8, all});
  if (want(2)) bench_regret_matching(counts);
  if (want(3)) bench_levels(counts);
  if (g_section != 0 && g_section < 4) return 0;

  Spot spot = load_spot(path);
  std::vector<std::array<gs::Card, 5>> boards;
  const gs::CardMask fm = gs::mask_of(spot.flop);
  for (int t = 0; t < 52; ++t)
    for (int r = t + 1; r < 52; ++r)
      if (!(fm & (gs::card_bit(gs::Card(t)) | gs::card_bit(gs::Card(r)))))
        boards.push_back({spot.flop[0], spot.flop[1], spot.flop[2], gs::Card(t), gs::Card(r)});
  gs::RiverTerminalIndex ix(spot.oop, spot.ip, boards);
  TermData td(ix, 64);
  if (want(4)) bench_terminals(counts, td);
  if (want(5)) bench_qos(td);
  if (want(6)) bench_feeder(td, all);
  return 0;
}
