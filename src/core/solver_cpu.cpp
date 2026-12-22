#include "gpusolver/solver_cpu.hpp"

#include <Eigen/Core>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include <chrono>

#include "cpu_engine.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "simd.hpp"
#include "solver_common.hpp"
#include "tied_ops.hpp"

// Same rounding as RefSolver / postflop-solver: no fused multiply-add in our own expressions.
#pragma clang fp contract(off)

// Diagnostic per-phase timers of training traversals (docs/design/eng_cpu_x86.md): off by default. Build with
// -DGPUSOLVER_CPU_PHASE_TIMERS=1 to print, at exit, per-participant busy time per phase (river: opponent push,
// showdowns, folds, bottom-up node updates, f64 board sums) and the master's wall time per traversal stage.
#if defined(GPUSOLVER_CPU_PHASE_TIMERS) && GPUSOLVER_CPU_PHASE_TIMERS
#include <atomic>
#include <cstdio>
namespace gs::phase {
enum : int { kTop, kPush, kShow, kFold, kNode, kAcc, kFin, kReduce, kBot, kN };
inline const char* const kName[kN] = {"top items", "river push", "river showdown", "river fold",
                                      "river node update", "river f64 sums", "river finalize", "reduce",
                                      "bottom items"};
enum : int { kWTop, kWRiver, kWReduce, kWBot, kWN };
inline const char* const kWName[kWN] = {"top levels", "river level", "reduce level", "bottom levels"};
struct alignas(128) Slot {
  int64_t ns[kN] = {};
};
struct Totals {
  Slot w[64];
  int64_t wall[kWN] = {};
  int64_t traversals = 0;
  ~Totals() {
    if (!traversals) return;
    const double it = double(traversals) / 2;
    std::fprintf(stderr, "phase timers: %lld training traversals (%.0f iterations), ms per iteration\n",
                 (long long)traversals, it);
    double busy = 0;
    for (int k = 0; k < kN; ++k) {
      double s = 0;
      for (const Slot& x : w) s += double(x.ns[k]);
      busy += s;
      std::fprintf(stderr, "  busy %-18s %9.2f (thread-ms, summed over participants)\n", kName[k], s / it / 1e6);
    }
    std::fprintf(stderr, "  busy total              %9.2f\n", busy / it / 1e6);
    double wsum = 0;
    for (int k = 0; k < kWN; ++k) {
      wsum += double(wall[k]);
      std::fprintf(stderr, "  wall %-18s %9.2f\n", kWName[k], double(wall[k]) / it / 1e6);
    }
    std::fprintf(stderr, "  wall total              %9.2f\n", wsum / it / 1e6);
  }
};
inline Totals g;
inline std::atomic<int> g_next{0};
inline Slot& mine() {
  thread_local Slot* s = &g.w[g_next.fetch_add(1) & 63];
  return *s;
}
inline int64_t now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
}  // namespace gs::phase
#define GS_PT_ON 1
#else
#define GS_PT_ON 0
namespace gs::phase {
enum : int { kTop, kPush, kShow, kFold, kNode, kAcc, kFin, kReduce, kBot, kN };
enum : int { kWTop, kWRiver, kWReduce, kWBot, kWN };
}  // namespace gs::phase
#endif
// Phase timer of a training traversal: PT_BEGIN(name) starts, PT_LAP(name, phase) adds the time since the last
// mark to `phase` and restarts. No code without GPUSOLVER_CPU_PHASE_TIMERS.
#if GS_PT_ON
#define GS_PT_BEGIN(t) int64_t t = M == Mode::kTrain ? phase::now() : 0
#define GS_PT_LAP(t, k)                                \
  do {                                                 \
    if constexpr (M == Mode::kTrain) {                 \
      const int64_t pt_now_ = phase::now();            \
      phase::mine().ns[k] += pt_now_ - t;              \
      t = pt_now_;                                     \
    }                                                  \
  } while (0)
#define GS_PT_WALL(t, k)                               \
  do {                                                 \
    if constexpr (M == Mode::kTrain) {                 \
      if (team.worker() == 0) {                        \
        const int64_t pt_now_ = phase::now();          \
        phase::g.wall[k] += pt_now_ - t;               \
        t = pt_now_;                                   \
      }                                                \
    }                                                  \
  } while (0)
#else
#define GS_PT_BEGIN(t) ((void)0)
#define GS_PT_LAP(t, k) ((void)0)
#define GS_PT_WALL(t, k) ((void)0)
#endif

namespace gs {

namespace {

using detail::Mode;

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
// Showdown lane groups: 8 terminals at 4- and 8-float vectors (as before P2b); 16 at 16-float
// vectors, which fill one AVX-512 register. GPUSOLVER_SHOWDOWN_LANES (8 or 16) overrides it (A/B runs).
constexpr int showdown_group_lanes([[maybe_unused]] int simd_width) {
#if defined(GPUSOLVER_SHOWDOWN_LANES)
  static_assert(GPUSOLVER_SHOWDOWN_LANES == 8 || GPUSOLVER_SHOWDOWN_LANES == 16);
  return GPUSOLVER_SHOWDOWN_LANES;
#else
  return simd_width >= 16 ? 16 : 8;
#endif
}

// ---- Node operations ----
// Fused single-pass loops over V hands at a time (clang vector extensions; V = the SIMD width, 4 / 8 / 16,
// src/core/simd.hpp), with exactly RefSolver's per-element arithmetic (normalize_rows + the update in
// RefSolver::decision): x = max(r, 0) (train) or the cumulative strategy (average / best response),
// D = sum_a x_a in action order, sigma_a = D == +0 ? 1/k : x_a / D (a true division, as pfs), then
// sigma * reach / sum sigma * cfv / the DCFR updates. A V > 4 loop is followed by a 4-wide loop, and the
// scalar tail repeats the same operations, so the results do not depend on V. K is the action count when
// known at compile time (0 = runtime k).

using Avg = DiscountFactors::Average;
using simd::VF;
using simd::VI;
using simd::pos;
using simd::sel;

// What a kernel reads its strategy from, with the matching normalization: regrets (regret matching), the f32
// cumulative strategy, or the compact average (LayoutOptions::compact_average).
enum class Src { kRegret, kF32, kU16, kHalf };  // kHalf: regrets as scaled half floats
using AverageRows = detail::CpuEngine::AverageRows;
using RegretRows = detail::CpuEngine::RegretRows;
constexpr bool is_regret(Src s) { return s == Src::kRegret || s == Src::kHalf; }
constexpr float kHalfMax = 65504.f;

template <int V>
inline VF<V> load_u16(const uint16_t* p) {
  using H = uint16_t __attribute__((ext_vector_type(V)));
  H h;
  std::memcpy(&h, p, sizeof h);
  return __builtin_convertvector(__builtin_convertvector(h, VI<V>), VF<V>);
}
template <int V>
inline void store_u16(uint16_t* p, VF<V> x) {  // x in [0, 65535.99]: truncates
  using H = uint16_t __attribute__((ext_vector_type(V)));
  const H h = __builtin_convertvector(__builtin_convertvector(x, VI<V>), H);
  std::memcpy(p, &h, sizeof h);
}

template <int V>
inline VF<V> load_half(const _Float16* p) {
  using H = _Float16 __attribute__((ext_vector_type(V)));
  H h;
  std::memcpy(&h, p, sizeof h);
  return __builtin_convertvector(h, VF<V>);
}
template <int V>
inline VF<V> store_half(_Float16* p, VF<V> x) {  // returns the stored values
  using H = _Float16 __attribute__((ext_vector_type(V)));
  x = __builtin_elementwise_max(__builtin_elementwise_min(x, VF<V>(kHalfMax)), VF<V>(-kHalfMax));
  const H h = __builtin_convertvector(x, H);
  std::memcpy(p, &h, sizeof h);
  return __builtin_convertvector(h, VF<V>);
}

// x_a >= 0 and D = sum_a x_a (in action order) of hands [i, i + V); r_a: the row as stored (regrets).
template <Src S, int V>
inline VF<V> load_rows(const std::byte* src, size_t st, int kk, int i, VF<V>* x,
                       [[maybe_unused]] VF<V>* r = nullptr) {
  VF<V> D;
  if constexpr (S == Src::kU16) {
    D = 0.f;
    for (int a = 0; a + 1 < kk; ++a) {
      x[a] = load_u16<V>(reinterpret_cast<const uint16_t*>(src) + size_t(a) * st + i);
      D = D + x[a];
    }
    x[kk - 1] = pos<V>(detail::kAverageOne - D);
    return D + x[kk - 1];
  } else {
    for (int a = 0; a < kk; ++a) {
      VF<V> v;
      if constexpr (S == Src::kHalf)
        v = load_half<V>(reinterpret_cast<const _Float16*>(src) + size_t(a) * st + i);
      else
        v = simd::load<V>(reinterpret_cast<const float*>(src) + size_t(a) * st + i);
      if (r) r[a] = v;
      x[a] = is_regret(S) ? pos<V>(v) : v;
      D = a == 0 ? x[a] : D + x[a];
    }
    return D;
  }
}
template <Src S>
inline float load_rows1(const std::byte* src, size_t st, int kk, int i, float* x,
                        [[maybe_unused]] float* r = nullptr) {
  float D = 0;
  if constexpr (S == Src::kU16) {
    for (int a = 0; a + 1 < kk; ++a) {
      x[a] = float(reinterpret_cast<const uint16_t*>(src)[size_t(a) * st + size_t(i)]);
      D += x[a];
    }
    x[kk - 1] = pos(detail::kAverageOne - D);
    return D + x[kk - 1];
  } else {
    for (int a = 0; a < kk; ++a) {
      float v;
      if constexpr (S == Src::kHalf)
        v = float(reinterpret_cast<const _Float16*>(src)[size_t(a) * st + size_t(i)]);
      else
        v = reinterpret_cast<const float*>(src)[size_t(a) * st + size_t(i)];
      if (r) r[a] = v;
      x[a] = is_regret(S) ? pos(v) : v;
      D = a == 0 ? x[a] : D + x[a];
    }
    return D;
  }
}

// Opponent decision node, top-down: child_a = sigma_a * reach, hands [i, no) in steps of V; returns the
// first hand not done.
template <Src S, int K, int V>
inline int push_opp_v(int i, const std::byte* src, size_t st, int kk, int no, const float* reach,
                      float* const* child) {
  constexpr int kCap = K ? K : kMaxActions;
  const VF<V> uv = 1.0f / float(kk);
  for (; i + V <= no; i += V) {
    const VF<V> r = simd::load<V>(reach + i);
    // Zero reach (+-0 in every lane): sigma_a * r == r for any finite sigma_a >= 0, so the children get r and
    // the strategy rows are not read. On a bandwidth-bound machine this skips the regret / cumulative lines of
    // hands that no longer reach the node (docs/design/eng_cpu_x86.md).
    if (__builtin_reduce_or((simd::VU<V>)r << 1) == 0) {
      for (int a = 0; a < kk; ++a) simd::store<V>(child[a] + i, r);
      continue;
    }
    VF<V> x[kCap];
    const VF<V> D = load_rows<S, V>(src, st, kk, i, x);
    const VI<V> z = (VI<V>)D == 0;  // +0 only (RefSolver: bit_cast(denom) == 0)
    for (int a = 0; a < kk; ++a) simd::store<V>(child[a] + i, sel<V>(z, uv, x[a] / D) * r);
  }
  return i;
}

template <Src S, int K, int V>
inline void push_opp_k(const std::byte* src, size_t st, int k, int no, const float* reach,
                       float* const* child) {
  constexpr int kCap = K ? K : kMaxActions;
  const int kk = K ? K : k;
  const float u = 1.0f / float(kk);
  int i = push_opp_v<S, K, V>(0, src, st, kk, no, reach, child);
  if constexpr (V > 4) i = push_opp_v<S, K, 4>(i, src, st, kk, no, reach, child);
  for (; i < no; ++i) {
    float x[kCap];
    const float D = load_rows1<S>(src, st, kk, i, x);
    for (int a = 0; a < kk; ++a) child[a][i] = (std::bit_cast<uint32_t>(D) == 0 ? u : x[a] / D) * reach[i];
  }
}

template <Mode M>
inline void push_opp(int w, const RegretRows& reg, const AverageRows& avg, int k, int no, const float* reach,
                     float* const* child) {
  auto run = [&]<Src S>(const std::byte* src, size_t s) {
    simd::dispatch(w, [&]<int V>() {
      switch (k) {
        case 2:
          return push_opp_k<S, 2, V>(src, s, k, no, reach, child);
        case 3:
          return push_opp_k<S, 3, V>(src, s, k, no, reach, child);
        case 4:
          return push_opp_k<S, 4, V>(src, s, k, no, reach, child);
        case 5:
          return push_opp_k<S, 5, V>(src, s, k, no, reach, child);
        default:
          return push_opp_k<S, 0, V>(src, s, k, no, reach, child);
      }
    });
  };
  if constexpr (M == Mode::kTrain) {
    if (reg.half)
      run.template operator()<Src::kHalf>(reg.p, reg.stride);
    else
      run.template operator()<Src::kRegret>(reg.p, reg.stride);
  } else if (avg.u16) {
    run.template operator()<Src::kU16>(avg.p, avg.stride);
  } else {
    run.template operator()<Src::kF32>(avg.p, avg.stride);
  }
}

// Traverser decision node, bottom-up (train / average). Train: cfv = sum sigma_a cfv_a,
// cum = cum * gamma + sigma, regret = regret * (signbit(regret) ? beta : alpha) + cfv_a - cfv.
// Hands [i, nt) in steps of V; returns the first hand not done.
// S: kRegret and kHalf train; the others evaluate that average. A: what training does to the average rows
// (DiscountFactors::Average); C: they are compact.
template <Src S, Avg A, bool C, int K, int V>
inline int trav_v(int i, const RegretRows& reg, const AverageRows& avg, int kk, int nt,
                  const float* const* cfv, float* out, const DiscountFactors& df) {
  constexpr bool Train = is_regret(S);
  constexpr int kCap = K ? K : kMaxActions;
  [[maybe_unused]] const float gamma = df.gamma;
  [[maybe_unused]] const bool keep =
      gamma != 0.f;  // cum * 0 + sigma == sigma exactly (cum is finite and >= 0)
  [[maybe_unused]] float* const cum = reinterpret_cast<float*>(avg.p);
  [[maybe_unused]] uint16_t* const cu = reinterpret_cast<uint16_t*>(avg.p);
  const size_t ast = avg.stride;
  const std::byte* src = Train ? reg.p : avg.p;
  const size_t st = reg.stride;
  [[maybe_unused]] const float rs = reg.scale;
  const VF<V> uv = 1.0f / float(kk), av = df.alpha, bv = df.beta;
  for (; i + V <= nt; i += V) {
    VF<V> r[kCap], s[kCap];
    const VF<V> D = load_rows<S, V>(src, Train ? st : ast, kk, i, s, r);
    const VI<V> z = (VI<V>)D == 0;  // +0 only (RefSolver: bit_cast(denom) == 0)
    for (int a = 0; a < kk; ++a) s[a] = sel<V>(z, uv, s[a] / D);
    VF<V> O;
    for (int a = 0; a < kk; ++a) {
      const VF<V> c = simd::load<V>(cfv[a] + i);
      O = a == 0 ? s[a] * c : O + s[a] * c;
    }
    simd::store<V>(out + i, O);
    if constexpr (Train) {
      VF<V> N;  // kPair: the next iteration's denominator
      for (int a = 0; a < kk; ++a) {
        if constexpr (A == Avg::kOne) {
          if constexpr (C) {
            if (a + 1 < kk) {
              uint16_t* cp = cu + size_t(a) * ast + i;
              store_u16<V>(cp, load_u16<V>(cp) * df.keep + s[a] * df.add + 0.5f);
            }
          } else {
            float* cp = cum + size_t(a) * ast + i;
            simd::store<V>(cp, keep ? simd::load<V>(cp) * gamma + s[a] : s[a]);
          }
        }
        const VF<V> c = simd::load<V>(cfv[a] + i);
        const VF<V> d = r[a] * sel<V>((VI<V>)r[a] < 0, bv, av);  // coef by sign bit
        if constexpr (S == Src::kHalf) {
          r[a] =
              store_half<V>(reinterpret_cast<_Float16*>(reg.p) + size_t(a) * st + i, (d + c * rs) - O * rs);
        } else {
          r[a] = (d + c) - O;
          simd::store<V>(reinterpret_cast<float*>(reg.p) + size_t(a) * st + i, r[a]);
        }
        if constexpr (A == Avg::kPair) {
          r[a] = pos<V>(r[a]);
          N = a == 0 ? r[a] : N + r[a];
        }
      }
      if constexpr (A == Avg::kPair) {
        const float gn = df.gamma_next;
        const VI<V> zn = (VI<V>)N == 0;
        for (int a = 0; a < (C ? kk - 1 : kk); ++a) {
          const VF<V> next = sel<V>(zn, uv, r[a] / N);
          if constexpr (C) {
            uint16_t* cp = cu + size_t(a) * ast + i;
            store_u16<V>(cp, load_u16<V>(cp) * df.keep + s[a] * df.add + next * df.add_next + 0.5f);
          } else {
            float* cp = cum + size_t(a) * ast + i;
            const VF<V> one = keep ? simd::load<V>(cp) * gamma + s[a] : s[a];
            simd::store<V>(cp, gn != 0.f ? one * gn + next : next);
          }
        }
      }
    }
  }
  return i;
}

template <Src S, Avg A, bool C, int K, int V>
inline void trav_k(const RegretRows& reg, const AverageRows& avg, int k, int nt, const float* const* cfv,
                   float* out, const DiscountFactors& df) {
  constexpr bool Train = is_regret(S);
  constexpr int kCap = K ? K : kMaxActions;
  const int kk = K ? K : k;
  const float u = 1.0f / float(kk);
  const float alpha = df.alpha, beta = df.beta;
  [[maybe_unused]] const float gamma = df.gamma;
  [[maybe_unused]] const bool keep = gamma != 0.f;
  int i = trav_v<S, A, C, K, V>(0, reg, avg, kk, nt, cfv, out, df);
  if constexpr (V > 4) i = trav_v<S, A, C, K, 4>(i, reg, avg, kk, nt, cfv, out, df);
  [[maybe_unused]] float* const cum = reinterpret_cast<float*>(avg.p);
  [[maybe_unused]] uint16_t* const cu = reinterpret_cast<uint16_t*>(avg.p);
  const size_t ast = avg.stride;
  const std::byte* src = Train ? reg.p : avg.p;
  const size_t st = reg.stride;
  [[maybe_unused]] const float rs = reg.scale;
  for (; i < nt; ++i) {
    float r[kCap], s[kCap];
    const float D = load_rows1<S>(src, Train ? st : ast, kk, i, s, r);
    for (int a = 0; a < kk; ++a) s[a] = std::bit_cast<uint32_t>(D) == 0 ? u : s[a] / D;
    float O = 0;
    for (int a = 0; a < kk; ++a) O = a == 0 ? s[a] * cfv[a][i] : O + s[a] * cfv[a][i];
    out[i] = O;
    if constexpr (Train) {
      for (int a = 0; a < kk; ++a) {
        if constexpr (A == Avg::kOne) {
          if constexpr (C) {
            if (a + 1 < kk) {
              uint16_t& cv = cu[size_t(a) * ast + size_t(i)];
              cv = uint16_t(int32_t(float(cv) * df.keep + s[a] * df.add + 0.5f));
            }
          } else {
            float& cv = cum[size_t(a) * ast + size_t(i)];
            cv = keep ? cv * gamma + s[a] : s[a];
          }
        }
        const float d = std::signbit(r[a]) ? r[a] * beta : r[a] * alpha;
        if constexpr (S == Src::kHalf) {
          const float x = (d + cfv[a][i] * rs) - O * rs;
          const _Float16 h = _Float16(std::max(std::min(x, kHalfMax), -kHalfMax));
          reinterpret_cast<_Float16*>(reg.p)[size_t(a) * st + size_t(i)] = h;
          r[a] = float(h);
        } else {
          r[a] = (d + cfv[a][i]) - O;
          reinterpret_cast<float*>(reg.p)[size_t(a) * st + size_t(i)] = r[a];
        }
      }
      if constexpr (A == Avg::kPair) {
        const float gn = df.gamma_next;
        float N = 0;
        for (int a = 0; a < kk; ++a) {
          r[a] = pos(r[a]);
          N = a == 0 ? r[a] : N + r[a];
        }
        for (int a = 0; a < (C ? kk - 1 : kk); ++a) {
          const float next = std::bit_cast<uint32_t>(N) == 0 ? u : r[a] / N;
          if constexpr (C) {
            uint16_t& cv = cu[size_t(a) * ast + size_t(i)];
            cv = uint16_t(int32_t(float(cv) * df.keep + s[a] * df.add + next * df.add_next + 0.5f));
          } else {
            float& cv = cum[size_t(a) * ast + size_t(i)];
            const float one = keep ? cv * gamma + s[a] : s[a];
            cv = gn != 0.f ? one * gn + next : next;
          }
        }
      }
    }
  }
}

template <Mode M>
inline void trav_update(int w, const RegretRows& reg, const AverageRows& avg, int k, int nt,
                        const float* const* cfv, float* out, const DiscountFactors& df) {
  if constexpr (M == Mode::kBestResponse) {
    MapF O(out, nt);
    O = CMapF(cfv[0], nt);
    for (int a = 1; a < k; ++a) {
      const CMapF C(cfv[a], nt);
      O = (O > C).select(O, C);
    }
  } else {
    auto run = [&]<Src S, Avg A, bool C>() {
      simd::dispatch(w, [&]<int V>() {
        switch (k) {
          case 2:
            return trav_k<S, A, C, 2, V>(reg, avg, k, nt, cfv, out, df);
          case 3:
            return trav_k<S, A, C, 3, V>(reg, avg, k, nt, cfv, out, df);
          case 4:
            return trav_k<S, A, C, 4, V>(reg, avg, k, nt, cfv, out, df);
          case 5:
            return trav_k<S, A, C, 5, V>(reg, avg, k, nt, cfv, out, df);
          default:
            return trav_k<S, A, C, 0, V>(reg, avg, k, nt, cfv, out, df);
        }
      });
    };
    const auto train = [&]<Src R>() {
      if (df.average == Avg::kSkip) return run.template operator()<R, Avg::kSkip, false>();
      if (df.average == Avg::kPair)
        return avg.u16 ? run.template operator()<R, Avg::kPair, true>()
                       : run.template operator()<R, Avg::kPair, false>();
      return avg.u16 ? run.template operator()<R, Avg::kOne, true>()
                     : run.template operator()<R, Avg::kOne, false>();
    };
    if constexpr (M == Mode::kTrain) {
      return reg.half ? train.template operator()<Src::kHalf>() : train.template operator()<Src::kRegret>();
    } else {
      return avg.u16 ? run.template operator()<Src::kU16, Avg::kSkip, false>()
                     : run.template operator()<Src::kF32, Avg::kSkip, false>();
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

using detail::CpuEngine;

LayoutOptions CpuEngine::layout_options(const CpuSolverOptions& o) {
  LayoutOptions l;
  l.chunk_size = 0;
  l.scratch_ring = 0;
  l.use_isomorphism = o.use_isomorphism;
  l.terminal_lanes = 1;
  l.river_scratch = false;
  l.alias_regrets = o.browse_only;
  l.compact_average = o.compact_average;
  l.compact_river = o.compact_river;
  l.half_regrets = o.half_regrets;
  return l;
}

CpuEngine::CpuEngine(const ActionTree& t, std::vector<Card> board, std::array<PrivateHands, 2> hands,
                     CpuSolverOptions o, const char* who)
    : tree(&t),
      opts(o),
      root_board(std::move(board)),
      spot(t, std::move(hands), who),
      layout(t, root_board, spot.hands, layout_options(o), isomorphic_outcomes, spot.weights),
      arena(layout.arena_bytes()) {
  if (opts.batch_rows < 0 || opts.river_segments < 0)
    throw std::invalid_argument(std::string(who) + ": batch_rows and river_segments must be >= 0");
  if (opts.simd_width != 0 && !simd::valid_width(opts.simd_width))
    throw std::invalid_argument(std::string(who) + ": simd_width must be 0, 4, 8 or 16");
  opts.simd_width = simd::resolve(opts.simd_width);
  if (!valid_average_start(opts.dcfr, opts.average_start))
    throw std::invalid_argument(std::string(who) +
                                ": average_start must be 0 or an iteration at which the average "
                                "strategy restarts (1, 4, 16, 64, ...)");
  for (int p = 0; p < 2; ++p) rix.emplace_back(spot.hands[p], spot.hands[1 - p], layout.unique_river_boards());
  perms = hand_permutations(spot.hands);
  ss = size_t(layout.scratch_stride());
  s0 = t.config().initial_street;
  river_root = s0 == Street::kRiver;
  for (int p = 0; p < 2; ++p) nh[p] = spot.num_hands(p);
  if (opts.compact_river) build_river_hands();
  if (opts.half_regrets) build_regret_scales();

  const size_t n_nodes = t.size();
  reg_off.assign(n_nodes, 0);
  cum_off.assign(n_nodes, 0);
  strat_bs.assign(n_nodes, 0);
  cum_bs.assign(n_nodes, 0);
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
      cum_bs[n] = c.board_stride;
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
  build_cpu_plan();
  build_pcs();
  if ((opts.compact_river || opts.half_regrets) && (pcs.on || opts.browse_only))
    throw std::invalid_argument(
        std::string(who) +
        ": compact_river and half_regrets do not support public chance sampling or browse-only solvers");
  if ((opts.average_start > 0 || opts.pair_average || opts.compact_average) && pcs.on)
    throw std::invalid_argument(std::string(who) +
                                ": average_start, pair_average and compact_average do not support public "
                                "chance sampling");

  // Batch lane tables (need owners): each batch's river terminals in id order, in lane groups of
  // kShowdownLanes (showdowns) / 16 (folds); a tail of at most 4 (8) uses the 4- (8-) lane kernel, padded.
  // The grouping does not change any terminal's values (terminal_eval.hpp), only the speed.
  for (int p = 0; p < 2; ++p) {
    for (int kind = 0; kind < 2; ++kind) {
      const NodeKind nk = kind == 0 ? NodeKind::kShowdown : NodeKind::kFold;
      std::vector<std::vector<uint32_t>> per_batch(batches.size());
      for (uint32_t n = 0; n < n_nodes; ++n)
        if (t.node(n).street == Street::kRiver && t.node(n).kind == nk) per_batch[batch_of[n]].push_back(n);
      const int wmax = kind == 0 ? showdown_group_lanes(opts.simd_width) : 16;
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
            if (spot.raked && nk == NodeKind::kShowdown) L.rk.push_back(real ? spot.rake_pay[mine[i]] : 0.f);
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
  size_t width = std::max(cpu_plan.tasks.size(), cpu_plan.reduce_items.size());
  for (int p = 0; p < 2; ++p)
    for (const auto* levels : {&top[p], &bot[p]})
      for (const auto& level : *levels) width = std::max(width, level.size());
  par_width = std::max(width, size_t(1));
  make_pool(opts.num_threads, opts.qos);
  if (opts.compact_average) fill_uniform_average();

  for (int p = 0; p < 2; ++p) root_cfv[p].assign(size_t(nh[p]), 0.f);
}

void CpuEngine::make_pool(int requested_threads, ThreadQos qos) {
  const int requested = requested_threads > 0 ? requested_threads : default_thread_count();
  ThreadPoolOptions po;
  po.num_threads = int(std::min(size_t(requested), par_width));
  po.scratch_bytes = ws_bytes;
  po.qos = qos;
  pool.reset();  // join the old workers before starting new ones
  pool = std::make_unique<ThreadPool>(po);
}

void CpuEngine::set_num_threads(int n) {
  const int requested = n > 0 ? n : default_thread_count();
  opts.num_threads = n;
  if (pool && pool->num_threads() == int(std::min(size_t(requested), par_width))) return;
  make_pool(n, pool ? pool->qos() : opts.qos);
  if (!wstats.empty()) {  // hybrid statistics: keep the totals, one slot per participant
    WorkerStats total;
    for (const auto& w : wstats) {
      total.river_ns += w.river_ns;
      total.offload_ns += w.offload_ns;
    }
    wstats.assign(size_t(pool->num_threads()), {});
    wstats[0] = total;
  }
}

void CpuEngine::set_qos(ThreadQos qos) {
  opts.qos = qos;
  pool->set_qos(qos);
}

void CpuEngine::build_batches() {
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
    all_root_node.push_back(r);
    members.insert(members.end(), nodes.begin(), nodes.end());
  }
  flush();
}

void CpuEngine::build_iso_groups() {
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

void CpuEngine::build_upper_schedule() {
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

void CpuEngine::alloc_partial(RiverPlan& plan) const {
  if (plan.reduce_items.empty()) return;
  const int nt = layout.num_boards(Street::kTurn);
  plan.partial.assign(size_t(nt) * size_t(plan.nslots) * size_t(n_roots) * size_t(1 + gmax) * ss, 0.0);
}

void CpuEngine::build_cpu_plan() {
  RiverPlan& plan = cpu_plan;
  // Bigger batches first, so the dynamic schedule ends on small tasks.
  std::vector<uint32_t> order(batches.size());
  for (uint32_t g = 0; g < order.size(); ++g) order[g] = g;
  std::stable_sort(order.begin(), order.end(),
                   [&](uint32_t a, uint32_t b) { return batches[a].rows > batches[b].rows; });
  if (river_root) {
    segments = 1;
    for (uint32_t g : order) plan.tasks.push_back({g, -1, 0, 1, -1});
    return;
  }
  const int nt = layout.num_boards(Street::kTurn);
  int min_rivers = 1 << 30;
  for (int t = 0; t < nt; ++t) {
    const auto [c0, c1] = turn_rivers(t);
    min_rivers = std::min(min_rivers, c1 - c0);
  }
  const int nb = int(batches.size());
  int S = opts.river_segments;
  if (S == 0) S = std::max(1, (kMinRiverTasks + nt * nb - 1) / (nt * nb));
  segments = std::max(1, std::min(S, min_rivers));
  for (uint32_t g : order)
    for (int t = 0; t < nt; ++t) {
      const auto [c0, c1] = turn_rivers(t);
      const int len = c1 - c0;
      for (int s = 0; s < segments; ++s) {
        const int rb0 = c0 + int(int64_t(len) * s / segments), rb1 = c0 + int(int64_t(len) * (s + 1) / segments);
        plan.tasks.push_back({g, t, rb0, rb1, segments == 1 ? -1 : s});
      }
    }
  plan.nslots = segments;
  if (segments > 1)
    for (int r = 0; r < n_roots; ++r)
      for (int t = 0; t < nt; ++t) plan.reduce_items.push_back({uint32_t(r), t});
  alloc_partial(plan);
}

// ---------------------------------------------------------------------------------------------------------
// Public chance sampling (CpuSolverOptions::sampling; docs/design/mc15a.md)
// ---------------------------------------------------------------------------------------------------------

namespace {
// Counter-based draws: a pure function of (seed, iteration, draw index), so a solve continued from saved state
// draws what an uninterrupted one would.
inline uint64_t splitmix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}
struct DrawStream {
  uint64_t key, n = 0;
  // Uniform in [0, m), m >= 1 (multiply-shift of 32 random bits; the bias is below 2^-26 for m <= 52).
  uint32_t below(uint32_t m) {
    return uint32_t((splitmix64(key + 0x632BE59BD9B4E019ull * ++n) >> 32) * uint64_t(m) >> 32);
  }
};
// k distinct values of [first, first + n), ascending, into out (k <= n; k == n gives every value in order).
void draw_sorted(DrawStream& rng, int first, int n, int k, std::vector<int32_t>& buf, std::vector<int32_t>& out) {
  if (k >= n) {
    for (int i = 0; i < n; ++i) out.push_back(first + i);
    return;
  }
  buf.resize(size_t(n));
  for (int i = 0; i < n; ++i) buf[size_t(i)] = first + i;
  for (int i = 0; i < k; ++i) std::swap(buf[size_t(i)], buf[size_t(i) + rng.below(uint32_t(n - i))]);
  const size_t at = out.size();
  out.insert(out.end(), buf.begin(), buf.begin() + k);
  std::sort(out.begin() + std::ptrdiff_t(at), out.end());
}
}  // namespace

void CpuEngine::build_pcs() {
  const ChanceSampling& cs = opts.sampling;
  if (cs.turn_cards < 0 || cs.river_cards < 0)
    throw std::invalid_argument("chance sampling: turn_cards and river_cards must be >= 0");
  if (!cs.enabled() || river_root) return;  // a river root has no chance node: full width is the same
  if (opts.use_isomorphism)
    throw std::invalid_argument("chance sampling requires use_isomorphism = false");
  // Draw sizes: kt turn boards (1 on a turn root), up to kr rivers below each.
  const int nt = layout.num_boards(Street::kTurn);
  const int kt = s0 == Street::kFlop && cs.turn_cards > 0 ? std::min(cs.turn_cards, nt) : nt;
  int min_rivers = 1 << 30, max_rivers = 0;
  for (int t = 0; t < nt; ++t) {
    const auto [c0, c1] = turn_rivers(t);
    min_rivers = std::min(min_rivers, c1 - c0);
    max_rivers = std::max(max_rivers, c1 - c0);
  }
  const bool every_outcome = kt == nt && (cs.river_cards == 0 || cs.river_cards >= max_rivers);
  if (every_outcome && !cs.exhaustive_path) return;  // nothing is sampled: the full-width engine
  pcs.on = true;
  const size_t n_nodes = tree->size();
  pcs.stamp_base.assign(n_nodes, 0);
  size_t total = 0;
  for (uint32_t n = 0; n < n_nodes; ++n) {
    if (tree->node(n).kind != NodeKind::kDecision) continue;
    pcs.stamp_base[n] = total;
    total += size_t(layout.num_boards(tree->node(n).street));
  }
  pcs.stamp.assign(total, 0);
  for (int s = 0; s < kNumStreets; ++s) pcs.active[s].assign(size_t(layout.num_boards(Street(s))), 0);
  pcs.batch_order.resize(batches.size());
  for (uint32_t g = 0; g < pcs.batch_order.size(); ++g) pcs.batch_order[g] = g;
  std::stable_sort(pcs.batch_order.begin(), pcs.batch_order.end(),
                   [&](uint32_t a, uint32_t b) { return batches[a].rows > batches[b].rows; });
  // River segments per drawn turn, as build_cpu_plan: enough tasks for the pool (kMinRiverTasks, a constant,
  // so the results do not depend on the thread count), at most the fewest rivers a drawn turn has. With every
  // outcome drawn this is cpu_plan's segmentation, so the f64 partial sums associate as at full width.
  const int nb = int(batches.size());
  const int kr_min = cs.river_cards > 0 ? std::min(cs.river_cards, min_rivers) : min_rivers;
  int S = opts.river_segments;
  if (S == 0) S = std::max(1, (kMinRiverTasks + kt * nb - 1) / (kt * nb));
  pcs.segments = std::max(1, std::min(S, kr_min));
  RiverPlan& plan = pcs.plan;
  plan.nslots = pcs.segments;
  plan.turn_scale.assign(size_t(nt), 1.0);
  plan.tasks.reserve(size_t(nb) * size_t(kt) * size_t(pcs.segments));
  plan.river_list.reserve(size_t(kt) * size_t(max_rivers));
  if (pcs.segments > 1) {  // partial sums of the drawn turns only: kt rows, indexed through turn_pos
    plan.turn_pos.assign(size_t(nt), 0);
    plan.reduce_items.reserve(size_t(n_roots) * size_t(kt));
    plan.partial.assign(size_t(kt) * size_t(plan.nslots) * size_t(n_roots) * size_t(1 + gmax) * ss, 0.0);
  }
  pcs.turns.reserve(size_t(kt));
  pcs.spans.reserve(size_t(kt));
  pcs.scratch.reserve(size_t(std::max(nt, max_rivers)));
  for (auto& v : pcs.log_prefix) v.reserve(4096);  // grows by doubling past 4096 iterations
  for (auto& v : pcs.zeros) v.reserve(64);
}

void CpuEngine::pcs_extend_tables(uint32_t upto) {
  // Entries 0 .. upto (inclusive).
  while (pcs.log_prefix[0].size() <= size_t(upto)) {
    const uint32_t s = uint32_t(pcs.log_prefix[0].size());
    const DiscountFactors f = discount_factors(opts.dcfr, s);
    const float v[3] = {f.alpha, f.beta, f.gamma};
    for (int k = 0; k < 3; ++k) {
      const double prev = s ? pcs.log_prefix[k].back() : 0.0;
      pcs.log_prefix[k].push_back(v[k] > 0.f ? prev + std::log(double(v[k])) : prev);
      if (!(v[k] > 0.f)) pcs.zeros[k].push_back(s);
    }
  }
}

DiscountFactors CpuEngine::pcs_factors(uint32_t n, int b) {
  return pcs_catch_up(pcs.stamp[pcs.stamp_base[n] + size_t(b)]);
}

DiscountFactors CpuEngine::pcs_catch_up(uint32_t& st) {
  const uint32_t last = st;  // 1 + the iteration that last trained (n, b); 0 = never (all rows still zero)
  st = iteration + 1;
  // Never trained, or trained in the previous iteration (last > iteration cannot happen: set_iterations
  // rewinds the stamps; treated as nothing owed).
  if (last == 0 || last >= iteration) return df;
  // Missed iterations [last, iteration - 1]: full width would have multiplied by their factors (no update).
  const uint32_t a = last, e = iteration - 1;
  auto prod = [&](int k) {
    const auto& z = pcs.zeros[k];
    const auto it = std::lower_bound(z.begin(), z.end(), a);
    if (it != z.end() && *it <= e) return 0.0;
    return std::exp(pcs.log_prefix[k][e] - pcs.log_prefix[k][a - 1]);
  };
  DiscountFactors d;
  d.alpha = float(double(df.alpha) * prod(0));
  d.beta = float(double(df.beta) * prod(1));
  d.gamma = float(double(df.gamma) * prod(2));
  return d;
}

void CpuEngine::pcs_draw() {
  const ChanceSampling& cs = opts.sampling;
  DrawStream rng{splitmix64(cs.seed ^ splitmix64(uint64_t(iteration) + 0x5851F42D4C957F2Dull))};
  if (iteration > 0) pcs_extend_tables(iteration - 1);
  // Turn boards: drawn on a flop root, the root board on a turn root.
  for (const int32_t t : pcs.turns) pcs.active[street_index(Street::kTurn)][size_t(t)] = 0;
  pcs.turns.clear();
  if (s0 == Street::kFlop) {
    const int nt = layout.num_boards(Street::kTurn);
    const int k = cs.turn_cards > 0 ? std::min(cs.turn_cards, nt) : nt;
    draw_sorted(rng, 0, nt, k, pcs.scratch, pcs.turns);
    pcs.turn_scale = double(nt) / double(k);
  } else {
    pcs.turns.push_back(0);
    pcs.turn_scale = 1.0;
  }
  for (const int32_t t : pcs.turns) pcs.active[street_index(Street::kTurn)][size_t(t)] = 1;
  if (s0 == Street::kFlop) pcs.active[street_index(Street::kFlop)].assign(1, 1);

  // River boards below each drawn turn board, and the tasks: every batch x drawn turn x segment.
  RiverPlan& plan = pcs.plan;
  plan.tasks.clear();
  plan.river_list.clear();
  auto& span = pcs.spans;  // [turn index] -> river_list range
  span.clear();
  for (const int32_t t : pcs.turns) {
    const auto [c0, c1] = turn_rivers(t);
    const int n = c1 - c0;
    const int k = cs.river_cards > 0 ? std::min(cs.river_cards, n) : n;
    const int32_t at = int32_t(plan.river_list.size());
    draw_sorted(rng, c0, n, k, pcs.scratch, plan.river_list);
    span.push_back({at, int32_t(plan.river_list.size())});
    plan.turn_scale[size_t(t)] = double(n) / double(k);
  }
  if (offload) {
    pcs_offload_plan();
  } else {
    const int S = pcs.segments;
    for (const uint32_t g : pcs.batch_order)
      for (size_t j = 0; j < pcs.turns.size(); ++j) {
        const int32_t at = span[j].first, len = span[j].second - span[j].first;
        for (int s = 0; s < S; ++s)
          plan.tasks.push_back({g, pcs.turns[j], at + int32_t(int64_t(len) * s / S),
                                at + int32_t(int64_t(len) * (s + 1) / S), S == 1 ? -1 : s});
      }
    plan.reduce_items.clear();
    if (S > 1) {
      for (size_t j = 0; j < pcs.turns.size(); ++j) plan.turn_pos[size_t(pcs.turns[j])] = int32_t(j);
      for (int r = 0; r < n_roots; ++r)
        for (const int32_t t : pcs.turns) plan.reduce_items.push_back({uint32_t(r), t});
    }
  }

  // Upper items on the drawn boards (flop and root-street boards are always in).
  auto keep = [&](const Item& it) {
    const Street s = tree->node(it.node).street;
    return s == s0 || pcs.active[street_index(s)][size_t(it.board)] != 0;
  };
  for (int p = 0; p < 2; ++p) {
    for (auto [src, dst] : {std::pair{&top[p], &pcs.top[p]}, std::pair{&bot[p], &pcs.bot[p]}}) {
      dst->resize(src->size());
      for (size_t d = 0; d < src->size(); ++d) {
        auto& out = (*dst)[d];
        out.clear();
        for (const Item& it : (*src)[d])
          if (keep(it)) out.push_back(it);
      }
    }
  }
}

void CpuEngine::pcs_offload_plan() {
  // As off_plan, restricted to the drawn boards: per drawn turn t, its drawn river boards (river_list[a, b),
  // ascending) split at gpu_end[t] into device boards [a, m) and CPU boards [m, b). The CPU boards run in
  // min(segments, b - m) segments (partial slots 1..), the device boards' sums in one offload task (slot 0);
  // reduce_item adds the slots in order and scales by n / k. With every board drawn this is off_plan's
  // schedule exactly (same tasks, slots and board ranges), so the iterates are the full-width hybrid's.
  RiverPlan& plan = pcs.plan;
  const OffloadPlan& op = oplan;
  const std::vector<int32_t>& list = plan.river_list;
  auto split = [&](size_t j) {
    const auto [a, b] = pcs.spans[j];
    const int32_t g1 = int32_t(op.gpu_end[size_t(pcs.turns[j])]);
    return int32_t(std::lower_bound(list.begin() + a, list.begin() + b, g1) - list.begin());
  };
  for (auto& sl : plan.turn_slots) sl.clear();
  std::fill(pcs.off_part_of_turn.begin(), pcs.off_part_of_turn.end(), -1);
  plan.reduce_items.clear();
  pcs.off_items.clear();
  for (const uint32_t g : pcs.batch_order)
    for (size_t j = 0; j < pcs.turns.size(); ++j) {
      const int32_t m = split(j), len = pcs.spans[j].second - m, S = std::min(segments, int(len));
      for (int s = 0; s < S; ++s)
        plan.tasks.push_back({g, pcs.turns[j], m + int32_t(int64_t(len) * s / S),
                              m + int32_t(int64_t(len) * (s + 1) / S), 1 + s});
    }
  int turns_with_device = 0;
  for (size_t j = 0; j < pcs.turns.size(); ++j) {
    const int32_t t = pcs.turns[j], a = pcs.spans[j].first, m = split(j), len = pcs.spans[j].second - m;
    auto& sl = plan.turn_slots[size_t(t)];
    if (m > a) {
      plan.tasks.push_back({kOffloadBatch, t, a, m, 0});
      sl.push_back(0);
      ++turns_with_device;
      // The device items of the drawn device boards, with each board's catch-up factors (both traversals).
      const int c0 = turn_rivers(t).first;
      for (int32_t k = a; k < m; ++k) {
        const int rb = list[size_t(k)];
        const DiscountFactors d = pcs_catch_up(pcs.board_stamp[size_t(rb)]);
        const size_t base = op.item_base[size_t(t)] + size_t(rb - c0) * size_t(n_roots);
        for (int r = 0; r < n_roots; ++r) pcs.off_items.push_back({uint32_t(base + size_t(r)), d});
      }
    }
    for (int s = 0; s < std::min(segments, int(len)); ++s) sl.push_back(uint8_t(1 + s));
  }
  for (int r = 0; r < n_roots; ++r)
    for (const int32_t t : pcs.turns) plan.reduce_items.push_back({uint32_t(r), t});
  // Device parts: contiguous ranges of whole turns with about equal item counts (as enable_offload), padded
  // with empty parts to the device's part count.
  const int parts = int(op.part_begin.size()) - 1;
  const int P = std::clamp(parts, 1, std::max(turns_with_device, 1));
  const size_t total = pcs.off_items.size();
  auto& pb = pcs.off_part_begin;
  pb.assign(1, 0);
  size_t end = 0;
  for (size_t j = 0; j < pcs.turns.size(); ++j) {
    const int32_t a = pcs.spans[j].first, m = split(j);
    if (m == a) continue;
    const int k = int(pb.size()) - 1;
    pcs.off_part_of_turn[size_t(pcs.turns[j])] = k;
    end += size_t(m - a) * size_t(n_roots);
    if (k + 1 < P && end >= total * size_t(k + 1) / size_t(P)) pb.push_back(end);
  }
  while (int(pb.size()) < parts + 1) pb.push_back(total);
}

void CpuEngine::pcs_settle_zero_factors() {
  // An instance trained before and not in this iteration owes the factors of [stamp, iteration]; a zero alpha
  // or beta among them clears the positive or negative regrets, which the strategy (regret matching) of its
  // next draw must see. pcs_factors gives that product (df = this iteration's factors). Each instance's rows
  // and stamp are its own, so the work runs over the pool in chunks of boards (elementwise: the same bits for
  // any thread count).
  const size_t n_nodes = tree->size();
  auto settle = [&](uint32_t n, int b, const DiscountFactors& d) {
    const TreeNode& N = tree->node(n);
    const int k = N.num_children, nt = nh[N.player];
    const size_t st = size_t(layout.strategy_stride(N.player));
    float* r = reg(n, b);
    float* c = cum(n, b);
    for (int a = 0; a < k; ++a)
      for (int i = 0; i < nt; ++i) {
        float& rv = r[size_t(a) * st + size_t(i)];
        rv = std::signbit(rv) ? rv * d.beta : rv * d.alpha;
        float& cv = c[size_t(a) * st + size_t(i)];
        cv = d.gamma != 0.f ? cv * d.gamma : 0.f;
      }
  };
  constexpr int kChunk = 64;  // boards per work item
  struct Work {
    uint32_t node;
    int b0, b1;
  };
  std::vector<Work> work;
  for (uint32_t n = 0; n < n_nodes; ++n) {
    if (tree->node(n).kind != NodeKind::kDecision) continue;
    const int nb = layout.num_boards(tree->node(n).street);
    for (int b0 = 0; b0 < nb; b0 += kChunk) work.push_back({n, b0, std::min(nb, b0 + kChunk)});
  }
  pool->parallel_for(0, work.size(), 1, [&](size_t w, int) {
    const Work& x = work[w];
    for (int b = x.b0; b < x.b1; ++b) {
      const uint32_t last = pcs.stamp[pcs.stamp_base[x.node] + size_t(b)];
      if (last == 0 || last == iteration + 1) continue;
      settle(x.node, b, pcs_factors(x.node, b));
    }
  });
  // The hybrid's device boards (MC15b): one stamp per board (pcs.stamp of their river instances stays 0, so
  // the pass above skips them); their rows are written on the host, between the offload's host_write_begin
  // (a resident device copies its shards back) and host_write_end (and forward again).
  if (!offload || pcs.board_stamp.empty()) return;
  std::vector<std::pair<int, DiscountFactors>> owed;
  for (int rb = 0; rb < int(pcs.board_stamp.size()); ++rb) {
    const uint32_t last = pcs.board_stamp[size_t(rb)];
    if (last != 0 && last != iteration + 1) owed.push_back({rb, pcs_catch_up(pcs.board_stamp[size_t(rb)])});
  }
  if (owed.empty()) return;
  std::vector<uint32_t> river_nodes;
  for (uint32_t n = 0; n < n_nodes; ++n)
    if (tree->node(n).kind == NodeKind::kDecision && tree->node(n).street == Street::kRiver)
      river_nodes.push_back(n);
  offload->host_write_begin();
  const size_t m = owed.size();
  pool->parallel_for(0, river_nodes.size() * m, pool->auto_grain(river_nodes.size() * m), [&](size_t i, int) {
    const auto& [b, d] = owed[i % m];
    settle(river_nodes[i / m], b, d);
  });
  if (!locks.empty())
    for (int p = 0; p < 2; ++p) locks.write(arena, p);  // locked rows stay at the lock
  offload->host_write_end();
}

void CpuEngine::pcs_advance(uint32_t t) {
  // Each skipped iteration trains nothing here, so full width's equivalent only discounts: the stamps keep
  // their values and the catch-up of the next draw folds the skipped factors in; only a zero factor needs
  // the settling now (as at the end of iterate()).
  for (; iteration < t; ++iteration) {
    if (!pcs.on) {
      iteration = t;
      break;
    }
    df = discount_factors(opts.dcfr, iteration);
    if (iteration > 0 && (df.alpha == 0.f || df.beta == 0.f)) {
      pcs_extend_tables(iteration - 1);
      pcs_settle_zero_factors();
      if (!locks.empty())
        for (int p = 0; p < 2; ++p) locks.write(arena, p);
    }
  }
}

void CpuEngine::pcs_rewind() {
  if (!pcs.on) return;
  std::fill(pcs.stamp.begin(), pcs.stamp.end(), iteration);
  if (pcs.board_stamp.empty()) return;
  // The hybrid (MC15b): each instance keeps exactly one stamp, as in a solve that never rewound. A device
  // board's river instances use its board_stamp (their pcs.stamp entries stay 0); a CPU board's river
  // instances use pcs.stamp (its board_stamp stays 0). Otherwise pcs_settle_zero_factors would settle the CPU
  // boards in its device-board pass (a stamp no draw updates) and the device boards in its instance pass too.
  const int nr = layout.num_boards(Street::kRiver);
  std::fill(pcs.board_stamp.begin(), pcs.board_stamp.end(), 0u);
  for (int rb = 0; rb < nr; ++rb)
    if (rb < oplan.gpu_end[size_t(layout.parent_board(Street::kRiver, rb))])
      pcs.board_stamp[size_t(rb)] = iteration;
  for (uint32_t n = 0; n < uint32_t(tree->size()); ++n) {
    const TreeNode& N = tree->node(n);
    if (N.kind != NodeKind::kDecision || N.street != Street::kRiver) continue;
    for (int rb = 0; rb < nr; ++rb)
      if (pcs.board_stamp[size_t(rb)] != 0) pcs.stamp[pcs.stamp_base[n] + size_t(rb)] = 0;
  }
}

void CpuEngine::enable_offload(RiverOffload* off, double fraction, int parts) {
  if (river_root || !off || !(fraction > 0)) return;
  fraction = std::min(fraction, 1.0);
  const int nt = layout.num_boards(Street::kTurn);
  OffloadPlan& op = oplan;
  op = OffloadPlan();
  op.fraction = fraction;
  op.gpu_end.assign(size_t(nt), 0);
  op.item_base.assign(size_t(nt), 0);
  op.part_of_turn.assign(size_t(nt), -1);
  int turns_with_gpu = 0;
  for (int t = 0; t < nt; ++t) {
    const auto [c0, c1] = turn_rivers(t);
    const int len = c1 - c0;
    const int g = std::clamp(int(std::lround(fraction * len)), 0, len);
    op.gpu_end[size_t(t)] = c0 + g;
    op.item_base[size_t(t)] = op.n_items;
    op.n_items += size_t(g) * size_t(n_roots);
    op.gpu_boards += g;
    op.total_boards += len;
    turns_with_gpu += g > 0;
  }
  if (op.n_items == 0) {
    op = OffloadPlan();
    return;
  }
  // Parts: contiguous turn ranges with about equal item counts.
  const int P = std::clamp(parts, 1, turns_with_gpu);
  op.part_begin.assign(1, 0);
  for (int t = 0; t < nt; ++t) {
    const size_t items = size_t(op.gpu_end[size_t(t)] - turn_rivers(t).first) * size_t(n_roots);
    if (!items) continue;
    const int k = int(op.part_begin.size()) - 1;  // current part
    op.part_of_turn[size_t(t)] = k;
    const size_t end = op.item_base[size_t(t)] + items;
    if (k + 1 < P && end >= op.n_items * size_t(k + 1) / size_t(P)) op.part_begin.push_back(end);
  }
  op.part_begin.push_back(op.n_items);

  // CPU tasks over the rest of each turn's river boards, same batches and segment count as cpu_plan; the
  // offloaded boards are partial slot 0, the CPU segments slots 1..segments.
  RiverPlan& plan = off_plan;
  plan = RiverPlan();
  plan.nslots = 1 + segments;
  plan.turn_slots.assign(size_t(nt), {});
  std::vector<uint32_t> order(batches.size());
  for (uint32_t g = 0; g < order.size(); ++g) order[g] = g;
  std::stable_sort(order.begin(), order.end(),
                   [&](uint32_t a, uint32_t b) { return batches[a].rows > batches[b].rows; });
  std::vector<int> segs(static_cast<size_t>(nt));
  for (int t = 0; t < nt; ++t) {
    const int c1 = turn_rivers(t).second, g1 = op.gpu_end[size_t(t)];
    segs[size_t(t)] = std::min(segments, c1 - g1);
    if (g1 > turn_rivers(t).first) plan.turn_slots[size_t(t)].push_back(0);
    for (int s = 0; s < segs[size_t(t)]; ++s) plan.turn_slots[size_t(t)].push_back(uint8_t(1 + s));
  }
  for (uint32_t g : order)
    for (int t = 0; t < nt; ++t) {
      const int c1 = turn_rivers(t).second, g1 = op.gpu_end[size_t(t)], len = c1 - g1, S = segs[size_t(t)];
      for (int s = 0; s < S; ++s) {
        const int rb0 = g1 + int(int64_t(len) * s / S), rb1 = g1 + int(int64_t(len) * (s + 1) / S);
        plan.tasks.push_back({g, t, rb0, rb1, 1 + s});
      }
    }
  // The offloaded boards' sums go last: participants that run out of CPU tasks pick them up and wait for
  // the device there, in part order.
  for (int t = 0; t < nt; ++t)
    if (op.gpu_end[size_t(t)] > turn_rivers(t).first)
      plan.tasks.push_back({kOffloadBatch, t, turn_rivers(t).first, op.gpu_end[size_t(t)], 0});
  for (int r = 0; r < n_roots; ++r)
    for (int t = 0; t < nt; ++t) plan.reduce_items.push_back({uint32_t(r), t});
  alloc_partial(plan);
  if (pcs.on) {  // public chance sampling on the hybrid (pcs_offload_plan): off_plan's layout over the draws
    RiverPlan& pp = pcs.plan;
    pp.nslots = plan.nslots;
    pp.turn_pos.clear();  // partial sums: one row per turn board, as off_plan's
    pp.turn_slots.assign(size_t(nt), {});
    for (auto& sl : pp.turn_slots) sl.reserve(size_t(plan.nslots));
    pp.tasks.reserve(plan.tasks.size());
    pp.reduce_items.reserve(plan.reduce_items.size());
    pp.partial.assign(plan.partial.size(), 0.0);
    pcs.off_items.reserve(op.n_items);
    pcs.off_part_begin.reserve(op.part_begin.size());
    pcs.off_part_of_turn.assign(size_t(nt), -1);
    pcs.board_stamp.assign(size_t(layout.num_boards(Street::kRiver)), 0);
  }
  wstats.assign(size_t(pool->num_threads()), {});
  offload = off;
}

// ---------------------------------------------------------------------------------------------------------
// Traversal
// ---------------------------------------------------------------------------------------------------------

void CpuEngine::finalize_chance(int p, const double* acc, const std::vector<uint8_t>& perm_ids,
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
void CpuEngine::top_item(int p, const Item& it, const Workspace& ws) {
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
    push_opp<M>(opts.simd_width, regret_rows(n, b), average_rows(n, b), N.num_children, no,
                upper_reach(p, n, b), child);
  }
}

template <Mode M>
void CpuEngine::bot_item(int p, const Item& it, const Workspace& ws) {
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
      if (M == Mode::kTrain && pcs_now) {  // the drawn turn boards (no isomorphism), times n / k
        for (const int32_t cb : pcs.turns) MapD(acc, nt) += CMapF(upper_cfv(child, cb), nt).cast<double>();
        if (pcs.turn_scale != 1.0) MapD(acc, nt) *= pcs.turn_scale;
        finalize_chance(p, acc, perm_ids, scr(n, b, 1));
        return;
      }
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
      if (N.player == p) {
        const DiscountFactors d = M == Mode::kTrain && pcs_now ? pcs_factors(n, b) : df;
        trav_update<M>(opts.simd_width, regret_rows(n, b), average_rows(n, b), N.num_children, nt, cfv, out,
                       d);
        if constexpr (M == Mode::kBestResponse)  // the constrained game: locked rows play the lock (E10)
          if (const int32_t e = locks.find(n, b); e >= 0) locks.best_response(locks.entry(e), cfv, out);
      } else
        opp_sum(N.num_children, nt, cfv, out);
      return;
    }
  }
}

template <Mode M>
void CpuEngine::river_board(int p, const Batch& B, int rb, int turn, const Workspace& ws) {
  const int o = 1 - p;
  const int ub = layout.river_unique_index(rb);
  const bool compact = opts.compact_river;
  const int nt = compact ? rhands[size_t(p)].len[size_t(ub)] : nh[p];
  const int no = compact ? rhands[size_t(o)].len[size_t(ub)] : nh[o];
  float* rows = ws.rows;
  auto row = [&](uint32_t s) { return rows + size_t(s) * ss; };
  GS_PT_BEGIN(pt);

  // Roots: reach from the turn chance node (scaled by 1/44), or the opponent's initial weights.
  for (size_t j = 0; j < B.roots.size(); ++j) {
    float* dst = row(slot[B.roots[j]]);
    const int32_t parent = B.root_parent[j];
    if (compact) {
      const float scale = parent >= 0 ? 1.0f / float(kNumCards - 4 - 4) : 1.0f;
      const float* src = parent >= 0 ? upper_reach(p, uint32_t(parent), turn) : spot.weights[o].data();
      const uint16_t* hand = &rhands[size_t(o)].hand[size_t(ub) * ss];
      const int real = rhands[size_t(o)].real[size_t(ub)];
      for (int i = 0; i < real; ++i) dst[i] = src[hand[i]] * scale;
      std::fill(dst + real, dst + no, 0.f);
    } else if (parent >= 0) {
      const float scale = 1.0f / float(kNumCards - 4 - 4);
      MapF(dst, no) = CMapF(upper_reach(p, uint32_t(parent), turn), no) * scale;
    } else {
      std::memcpy(dst, spot.weights[o].data(), size_t(no) * sizeof(float));
    }
  }

  // Top-down: the opponent's nodes push sigma * reach to their children.
  const auto average = [&](uint32_t n, int len) {
    AverageRows a = average_rows(n, rb);
    if (compact) a.stride = round_up(size_t(len), a.u16 ? 32 : 16);
    return a;
  };
  const auto regrets = [&](uint32_t n, int len) {
    RegretRows r = regret_rows(n, rb);
    if (compact) r.stride = round_up(size_t(len), r.half ? 32 : 16);
    return r;
  };
  for (const uint32_t n : B.dec) {
    const TreeNode& N = tree->node(n);
    if (N.player != o) continue;
    const auto kids = tree->children(n);
    float* child[kMaxActions];
    for (int a = 0; a < N.num_children; ++a) child[a] = row(slot[kids[a]]);
    push_opp<M>(opts.simd_width, regrets(n, no), average(n, no), N.num_children, no, row(owner[p][n]), child);
  }
  GS_PT_LAP(pt, phase::kPush);

  // Terminals: lanes across the batch's showdowns / folds on this board.
  const RiverTerminalIndex& ix = rix[size_t(p)];
  const int sw = opts.simd_width;
  {
    const Lanes& L = B.sd[p];
    const float* in[16];
    float* out[16];
    for (const auto& [w, first] : L.groups) {
      for (int l = 0; l < w; ++l) {
        in[l] = row(L.in[first + l]);
        out[l] = row(L.out[first + l]);
      }
      const float* pay = &L.pay[first];
      if (!L.rk.empty()) {  // raked (docs/design/rake.md)
        const float* rk = &L.rk[first];
        if (w == 16) showdown_scan_raked<16>(ix, ub, in, pay, rk, out, sw);
        else if (w == 8) showdown_scan_raked<8>(ix, ub, in, pay, rk, out, sw);
        else showdown_scan_raked<4>(ix, ub, in, pay, rk, out, sw);
      } else if (w == 16) {
        showdown_scan<16>(ix, ub, in, pay, out, sw);
      } else if (w == 8) {
        showdown_scan<8>(ix, ub, in, pay, out, sw);
      } else {
        showdown_scan<4>(ix, ub, in, pay, out, sw);
      }
    }
  }
  GS_PT_LAP(pt, phase::kShow);
  {
    const Lanes& L = B.fd[p];
    const float* in[16];
    float* out[16];
    for (const auto& [w, first] : L.groups) {
      for (int l = 0; l < w; ++l) {
        in[l] = row(L.in[first + l]);
        out[l] = row(L.out[first + l]);
      }
      if (w == 16) fold_scan<16>(ix, ub, in, &L.pay[first], out, sw);
      else if (w == 8) fold_scan<8>(ix, ub, in, &L.pay[first], out, sw);
      else fold_scan<4>(ix, ub, in, &L.pay[first], out, sw);
    }
  }
  GS_PT_LAP(pt, phase::kFold);

  // Bottom-up.
  for (auto it = B.dec.rbegin(); it != B.dec.rend(); ++it) {
    const uint32_t n = *it;
    const TreeNode& N = tree->node(n);
    const auto kids = tree->children(n);
    const float* cfv[kMaxActions];
    for (int a = 0; a < N.num_children; ++a) cfv[a] = row(slot[kids[a]]);
    float* out = row(slot[n]);
    if (N.player == p) {
      const DiscountFactors d = M == Mode::kTrain && pcs_now ? pcs_factors(n, rb) : df;
      trav_update<M>(opts.simd_width, regrets(n, nt), average(n, nt), N.num_children, nt, cfv, out, d);
      if constexpr (M == Mode::kBestResponse)
        if (const int32_t e = locks.find(n, rb); e >= 0) locks.best_response(locks.entry(e), cfv, out);
    } else
      opp_sum(N.num_children, nt, cfv, out);
  }
  GS_PT_LAP(pt, phase::kNode);
}

template <Mode M>
void CpuEngine::river_task(int p, const RiverPlan& plan, const Task& task, const Workspace& ws) {
  const Batch& B = batches[task.batch];
  const int nt = nh[p];
  if (river_root) {  // single board, single root (node 0)
    river_board<M>(p, B, 0, -1, ws);
    const float* row = ws.rows + size_t(slot[0]) * ss;
    if (opts.compact_river)
      expand_river(p, layout.river_unique_index(0), row, root_cfv[p].data());
    else
      std::memcpy(root_cfv[p].data(), row, size_t(nt) * sizeof(float));
    return;
  }
  const int t = task.turn;
  const auto& perm_ids = grp_perm[1][size_t(t)];
  const size_t groups = 1 + perm_ids.size();
  const size_t root_stride = size_t(1 + gmax) * ss;  // doubles per root in ws.acc
  for (size_t j = 0; j < B.roots.size(); ++j)
    for (size_t g = 0; g < groups; ++g) MapD(ws.acc + j * root_stride + g * ss, nt).setZero();
  const auto& cg = child_grps[1];
  const int32_t* list = plan.river_list.empty() ? nullptr : plan.river_list.data();  // PCS: drawn boards
  for (int k = task.rb0; k < task.rb1; ++k) {
    const int rb = list ? list[k] : k;
    river_board<M>(p, B, rb, t, ws);
    GS_PT_BEGIN(pt);
    for (size_t j = 0; j < B.roots.size(); ++j) {
      const float* row = ws.rows + size_t(slot[B.roots[j]]) * ss;
      if (opts.compact_river) {
        expand_river(p, layout.river_unique_index(rb), row, ws.stage);
        row = ws.stage;
      }
      const auto v = CMapF(row, nt).cast<double>();
      double* acc = ws.acc + j * root_stride;
      MapD(acc, nt) += v;
      for (uint8_t g : cg[size_t(rb)]) MapD(acc + (1 + g) * ss, nt) += v;
    }
    GS_PT_LAP(pt, phase::kAcc);
  }
  GS_PT_BEGIN(ptf);
  // PCS: n / k of the turn's rivers (a segmented turn, and the hybrid's partial sums: after the reduction,
  // reduce_item).
  if (task.slot < 0 && !plan.turn_scale.empty() && plan.turn_scale[size_t(t)] != 1.0)
    for (size_t j = 0; j < B.roots.size(); ++j) MapD(ws.acc + j * root_stride, nt) *= plan.turn_scale[size_t(t)];
  for (size_t j = 0; j < B.roots.size(); ++j) {
    const double* acc = ws.acc + j * root_stride;
    if (task.slot < 0) {
      finalize_chance(p, acc, perm_ids, scr(uint32_t(B.root_parent[j]), t, 1));
    } else {
      double* dst = partial_at(plan, t, task.slot, B.root_index[j]);
      for (size_t g = 0; g < groups; ++g) std::memcpy(dst + g * ss, acc + g * ss, size_t(nt) * sizeof(double));
    }
  }
  GS_PT_LAP(ptf, phase::kFin);
}

void CpuEngine::offload_task(int p, const RiverPlan& plan, const Task& task) {
  // The offloaded boards [rb0, rb1) of turn board t, every root: f64 sums in board order (as river_task),
  // into partial slot 0.
  // PCS (pcs.plan): [rb0, rb1) indexes river_list (the drawn device boards) and the part is the draw's.
  const int t = task.turn;
  const int nt = nh[p];
  const int32_t* list = plan.river_list.empty() ? nullptr : plan.river_list.data();
  offload->wait_part(list ? pcs.off_part_of_turn[size_t(t)] : oplan.part_of_turn[size_t(t)]);
  const size_t groups = 1 + grp_perm[1][size_t(t)].size();
  const auto& cg = child_grps[1];
  const size_t base = oplan.item_base[size_t(t)];
  const int c0 = turn_rivers(t).first;
  for (int r = 0; r < n_roots; ++r) {
    double* acc = partial_at(plan, t, task.slot, uint32_t(r));
    for (size_t g = 0; g < groups; ++g) MapD(acc + g * ss, nt).setZero();
    for (int k = task.rb0; k < task.rb1; ++k) {
      const int rb = list ? list[k] : k;
      const float* row = offload->item_row(base + size_t(rb - c0) * size_t(n_roots) + size_t(r));
      const auto v = Eigen::Map<const ArrF>(row, nt).cast<double>();
      MapD(acc, nt) += v;
      for (uint8_t g : cg[size_t(rb)]) MapD(acc + (1 + g) * ss, nt) += v;
    }
  }
}

void CpuEngine::reduce_item(int p, const RiverPlan& plan, const Item& it) {
  // Sum of the partial sums in slot order, then the isomorphic groups.
  const uint32_t r = it.node;
  const int t = it.board;
  const int nt = nh[p];
  const auto& perm_ids = grp_perm[1][size_t(t)];
  const size_t groups = 1 + perm_ids.size();
  const auto add = [&](double* first, const double* src) {
    for (size_t g = 0; g < groups; ++g)
      for (int i = 0; i < nt; ++i) first[g * ss + i] += src[g * ss + i];
  };
  double* first;
  if (plan.turn_slots.empty()) {
    first = partial_at(plan, t, 0, r);
    for (int s = 1; s < plan.nslots; ++s) add(first, partial_at(plan, t, s, r));
  } else {
    const auto& sl = plan.turn_slots[size_t(t)];
    first = partial_at(plan, t, sl[0], r);
    for (size_t k = 1; k < sl.size(); ++k) add(first, partial_at(plan, t, sl[k], r));
  }
  if (!plan.turn_scale.empty() && plan.turn_scale[size_t(t)] != 1.0)  // PCS: n / k of the turn's rivers
    MapD(first, nt) *= plan.turn_scale[size_t(t)];
  finalize_chance(p, first, perm_ids, scr(uint32_t(all_root_parent[r]), t, 1));
}

namespace {
inline int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
}  // namespace

void CpuEngine::build_regret_scales() {
  // A power of two that maps (the largest payoff below the node) x (the opponent's total weight) x (the
  // chance of the board) to 4-8. Counterfactual values stay below that product, and discounted sums of T of
  // them below T times it, so half floats (up to 65504) hold them for thousands of iterations; the kernels
  // clamp the rest.
  regret_scale.assign(tree->size(), 1.f);
  std::vector<double> top_pay(tree->size(), 0.0);
  for (uint32_t n = uint32_t(tree->size()); n-- > 0;) {
    if (tree->is_terminal(n))
      top_pay[n] = std::max(std::fabs(spot.payoff_d[0][n]), std::fabs(spot.payoff_d[1][n]));
    for (const uint32_t c : tree->children(n)) top_pay[n] = std::max(top_pay[n], top_pay[c]);
    const TreeNode& N = tree->node(n);
    if (N.kind != NodeKind::kDecision) continue;
    double weight = 0;
    for (const float w : spot.weights[1 - N.player]) weight += w;
    double bound = top_pay[n] * weight;
    for (int s = street_index(s0); s < street_index(N.street); ++s) bound /= double(kNumCards - 4 - 3 - s);
    if (bound > 0) regret_scale[n] = float(std::exp2(std::floor(std::log2(8.0 / bound))));
  }
}

void CpuEngine::build_river_hands() {
  constexpr uint16_t kNone = RiverTerminalIndex::kNoHand;
  const auto& boards = layout.unique_river_boards();
  const size_t nb = boards.size();
  const int root = int(root_board.size());
  std::array<std::vector<int>, 2> index;  // combo -> hand
  for (int p = 0; p < 2; ++p) {
    index[p].assign(size_t(kNumCombos), -1);
    for (int h = 0; h < nh[p]; ++h) index[p][size_t(combo_index(spot.hands[p][size_t(h)]))] = h;
    rhands[p].real.assign(nb, 0);
    rhands[p].len.assign(nb, 0);
    rhands[p].hand.assign(nb * ss, kNone);
    rhands[p].slot.assign(nb * ss, kNone);
  }
  std::array<std::vector<std::vector<uint16_t>>, 2> lists, slots;
  for (int p = 0; p < 2; ++p) lists[p].resize(nb), slots[p].resize(nb);
  for (size_t u = 0; u < nb; ++u) {
    // interchangeable_suits takes the root board first; the unique boards are sorted.
    std::vector<Card> board = root_board;
    CardMask bm = 0;
    for (Card c : boards[u]) {
      bm |= card_bit(c);
      if (std::find(root_board.begin(), root_board.end(), c) == root_board.end()) board.push_back(c);
    }
    std::array<uint8_t, 4> canon{0, 1, 2, 3};
    if (opts.use_isomorphism) canon = interchangeable_suits(board, spot.hands, spot.weights, root);
    for (int p = 0; p < 2; ++p) {
      const std::vector<Hole>& hands = spot.hands[p];
      // rep[h]: the first hand of h's class under the swaps of interchangeable suits (union-find, minimum
      // root).
      std::vector<int> rep(hands.size());
      for (size_t h = 0; h < hands.size(); ++h) rep[h] = int(h);
      const auto find = [&](int h) {
        while (rep[size_t(h)] != h) h = rep[size_t(h)];
        return h;
      };
      for (int a = 0; a < 4; ++a)
        for (int b = a + 1; b < 4; ++b) {
          if (canon[size_t(a)] != canon[size_t(b)]) continue;
          const auto perm = suit_swap(a, b);
          for (size_t h = 0; h < hands.size(); ++h) {
            if (hands[h].mask() & bm) continue;
            const int j = index[p][size_t(combo_index(permute_suit(hands[h], perm)))];
            const int x = find(int(h)), y = find(j);
            rep[size_t(std::max(x, y))] = std::min(x, y);
          }
        }
      uint16_t* hand = &rhands[p].hand[u * ss];
      uint16_t* slot_u = &rhands[p].slot[u * ss];
      int n = 0;
      for (int h = 0; h < nh[p]; ++h) {
        if (hands[size_t(h)].mask() & bm) continue;
        const int r = find(h);
        if (r == h) {
          hand[n] = uint16_t(h);
          slot_u[h] = uint16_t(n++);
        } else {
          slot_u[h] = slot_u[r];
        }
      }
      rhands[p].real[u] = n;
      rhands[p].len[u] = std::min(int(round_up(size_t(n), 16)), nh[p]);  // whole vectors where the row allows
      lists[p][u].assign(hand, hand + rhands[p].len[u]);
      slots[p][u].assign(slot_u, slot_u + nh[p]);
    }
  }
  for (int p = 0; p < 2; ++p) rix[size_t(p)].compact(lists[p], lists[1 - p], slots[1 - p]);
}

void CpuEngine::expand_river(int p, int unique_board, const float* row, float* out) const {
  const uint16_t* s = &rhands[size_t(p)].slot[size_t(unique_board) * ss];
  for (int h = 0; h < nh[p]; ++h) out[h] = s[h] == RiverTerminalIndex::kNoHand ? 0.f : row[s[h]];
}

void CpuEngine::river_strategy(NodeRef at, bool average, float* out) const {
  const TreeNode& N = tree->node(at.node);
  if (N.kind != NodeKind::kDecision) throw std::invalid_argument("river_strategy: not a decision node");
  const int p = N.player, k = N.num_children;
  const size_t u = size_t(layout.river_unique_index(at.board));
  const size_t len = size_t(rhands[size_t(p)].len[u]), n = size_t(nh[p]);
  const uint16_t* s = &rhands[size_t(p)].slot[u * ss];
  const bool u16 = average && opts.compact_average;
  const bool half = !average && opts.half_regrets;
  const size_t st = round_up(len, u16 || half ? 32 : 16);
  const std::byte* base =
      arena.at<std::byte>(average ? cum_off[at.node] + size_t(at.board) * cum_bs[at.node]
                                  : reg_off[at.node] + size_t(at.board) * strat_bs[at.node]);
  for (size_t h = 0; h < n; ++h) {
    float x[kMaxActions], sum = 0;
    for (int a = 0; a < k; ++a) {
      x[a] = 0;
      if (s[h] == RiverTerminalIndex::kNoHand) continue;
      const size_t at_a = size_t(a) * st + s[h];
      if (u16)
        x[a] = a + 1 < k ? float(reinterpret_cast<const uint16_t*>(base)[at_a])
                         : std::max(0.f, detail::kAverageOne - sum);
      else if (half)
        x[a] = std::max(0.f, float(reinterpret_cast<const _Float16*>(base)[at_a]));
      else
        x[a] = std::max(0.f, reinterpret_cast<const float*>(base)[at_a]);
      sum += x[a];
    }
    for (int a = 0; a < k; ++a) out[size_t(a) * n + h] = sum > 0 ? x[a] / sum : 1.0f / float(k);
  }
}

void CpuEngine::fill_uniform_average() {
  // Zero f32 rows read as uniform; compact rows have to say so.
  std::vector<std::pair<uint32_t, int>> work;  // (node, first board)
  constexpr int kChunk = 16;
  for (uint32_t n = 0; n < tree->size(); ++n)
    if (tree->node(n).kind == NodeKind::kDecision)
      for (int b = 0; b < layout.num_boards(tree->node(n).street); b += kChunk) work.push_back({n, b});
  pool->parallel_for(0, work.size(), 0, [&](size_t i, int) {
    const auto [n, b0] = work[i];
    const int b1 = std::min(b0 + kChunk, layout.num_boards(tree->node(n).street));
    uint16_t* u = arena.at<uint16_t>(cum_off[n] + size_t(b0) * cum_bs[n]);
    std::fill(u, u + size_t(b1 - b0) * cum_bs[n] / sizeof(uint16_t),
              detail::average_u16(1.0f / float(tree->node(n).num_children)));
  });
}

void CpuEngine::require_average() const {
  if (average_missing) throw std::logic_error("no average strategy yet: iteration average_start has not run");
}

template <Mode M>
void CpuEngine::traverse(int p) {
  if constexpr (M != Mode::kTrain) require_average();
  const int o = 1 - p;
  const bool off = offload != nullptr && (M == Mode::kTrain || offload_eval);
  constexpr bool kStats = M == Mode::kTrain;  // HybridStats cover training traversals only
  pcs_now = M == Mode::kTrain && pcs.on;  // public chance sampling: the drawn boards only
  const RiverPlan& plan = pcs_now ? pcs.plan : off ? off_plan : cpu_plan;
  if (!river_root) {
    float* r = scr(0, 0, 0);
    std::memcpy(r, spot.weights[o].data(), size_t(nh[o]) * sizeof(float));
  }
  const auto& tp = pcs_now ? pcs.top[p] : top[p];
  const auto& bp = pcs_now ? pcs.bot[p] : bot[p];
#if GS_PT_ON
  if constexpr (M == Mode::kTrain) ++phase::g.traversals;
#endif
  pool->team([&](Team& team) {
    GS_PT_BEGIN(ptw);
    for (const auto& level : tp) {
      if (level.empty()) continue;
      team.for_each(0, level.size(), 0, [&](size_t b, size_t e, int w) {
        const Workspace ws = workspace(w);
        GS_PT_BEGIN(pt);
        for (size_t i = b; i < e; ++i) top_item<M>(p, level[i], ws);
        GS_PT_LAP(pt, phase::kTop);
      });
    }
    GS_PT_WALL(ptw, phase::kWTop);
    if (off) {
      team.single([&] { offload->submit(p, M); });
      const int64_t t0 = kStats && team.worker() == 0 ? now_ns() : 0;
      // Index 0: offload->settle(); then the tasks.
      team.for_each(0, plan.tasks.size() + 1, 1, [&](size_t i, int w) {
        if (i == 0) {
          const int64_t a = kStats ? now_ns() : 0;
          offload->settle();
          if constexpr (kStats) wstats[size_t(w)].offload_ns += now_ns() - a;
          return;
        }
        const Task& task = plan.tasks[i - 1];
        const int64_t a = kStats ? now_ns() : 0;
        if (task.batch == kOffloadBatch) {
          offload_task(p, plan, task);
          if constexpr (kStats) wstats[size_t(w)].offload_ns += now_ns() - a;
        } else {
          river_task<M>(p, plan, task, workspace(w));
          if constexpr (kStats) wstats[size_t(w)].river_ns += now_ns() - a;
        }
      });
      if (kStats && team.worker() == 0) {
        river_wall_ns += now_ns() - t0;
        ++offload_traversals;
      }
    } else {
      team.for_each(0, plan.tasks.size(), 1,
                    [&](size_t i, int w) { river_task<M>(p, plan, plan.tasks[i], workspace(w)); });
    }
    GS_PT_WALL(ptw, phase::kWRiver);
    if (!plan.reduce_items.empty())
      team.for_each(0, plan.reduce_items.size(), 0, [&](size_t i, int) {
        GS_PT_BEGIN(pt);
        reduce_item(p, plan, plan.reduce_items[i]);
        GS_PT_LAP(pt, phase::kReduce);
      });
    GS_PT_WALL(ptw, phase::kWReduce);
    for (auto lv = bp.rbegin(); lv != bp.rend(); ++lv) {
      const auto& level = *lv;
      if (level.empty()) continue;
      team.for_each(0, level.size(), 0, [&](size_t b, size_t e, int w) {
        const Workspace ws = workspace(w);
        GS_PT_BEGIN(pt);
        for (size_t i = b; i < e; ++i) bot_item<M>(p, level[i], ws);
        GS_PT_LAP(pt, phase::kBot);
      });
    }
    GS_PT_WALL(ptw, phase::kWBot);
  });
  if (!river_root) std::memcpy(root_cfv[p].data(), upper_cfv(0, 0), size_t(nh[p]) * sizeof(float));
  pcs_now = false;
}

void CpuEngine::iterate(int n) {
  if (opts.browse_only) throw std::logic_error("browse-only solver: no regrets, cannot iterate");
  for (int k = 0; k < n; ++k) {
    df = discount_factors(opts.dcfr, iteration);
    average_missing = iteration < opts.average_start;
    if (average_missing || average_ahead) {
      df.average = DiscountFactors::Average::kSkip;
      average_ahead = false;
    } else if (opts.pair_average && iteration % 2 == 0) {
      df.average = DiscountFactors::Average::kPair;
      df.gamma_next = discount_factors(opts.dcfr, iteration + 1).gamma;
      average_ahead = true;
    }
    if (opts.compact_average && df.average != DiscountFactors::Average::kSkip) {
      const bool pair = df.average == DiscountFactors::Average::kPair;
      const double w0 = average_weight(opts.dcfr, iteration) * double(df.gamma), w1 = w0 + 1;
      const double g = pair ? double(df.gamma_next) : 1.0, w2 = pair ? w1 * g + 1 : w1;
      df.keep = float(w0 * g / w2);
      df.add = float(65535.0 * g / w2);
      df.add_next = pair ? float(65535.0 / w2) : 0.f;
    }
    if (pcs.on) pcs_draw();
    for (int p = 0; p < 2; ++p) {
      traverse<Mode::kTrain>(p);
      if (!locks.empty()) {  // regret fix-up (E10): p's locked rows back to the lock before the next traversal
        locks.write(arena, p);
        if (offload) offload->locks_written(p);
      }
    }
    if (pcs.on && iteration > 0 && (df.alpha == 0.f || df.beta == 0.f)) {
      pcs_settle_zero_factors();
      if (!locks.empty())
        for (int p = 0; p < 2; ++p) locks.write(arena, p);  // locked rows stay at the lock
    }
    ++iteration;
  }
}

void CpuEngine::train_traversal(int p, const DiscountFactors& d) {
  if (opts.browse_only) throw std::logic_error("browse-only solver: no regrets, cannot iterate");
  if (opts.compact_river || opts.half_regrets)
    throw std::logic_error("compact_river and half_regrets do not support bucket-tied training");
  if (opts.average_start > 0 || opts.pair_average || opts.compact_average)
    throw std::logic_error(
        "average_start, pair_average and compact_average do not support bucket-tied training");
  df = d;
  traverse<Mode::kTrain>(p);
}

CpuEngine::BuiltLocks CpuEngine::build_locks(const std::vector<Solver::NodeLock>& l) const {
  if (opts.browse_only) throw std::logic_error("browse-only solver: no regrets, cannot lock nodes");
  if ((opts.compact_river || opts.half_regrets) && !l.empty())
    throw std::logic_error("compact_river and half_regrets do not support locked nodes");
  BuiltLocks b;
  b.locked.build(layout, spot, l, /*regrets=*/true, &b.unlocked);
  return b;
}

void CpuEngine::install_locks(BuiltLocks&& b) noexcept {
  locks = std::move(b.locked);
  b.unlocked.write_all(arena);
  locks.write_all(arena);
}

void CpuEngine::set_locks(const std::vector<Solver::NodeLock>& l) { install_locks(build_locks(l)); }

std::array<double, 2> CpuEngine::best_response_values() {
  std::array<double, 2> br{};
  for (int p = 0; p < 2; ++p) {
    traverse<Mode::kBestResponse>(p);
    for (int i = 0; i < nh[p]; ++i) br[p] += double(spot.weights[p][i]) * double(root_cfv[p][i]);
  }
  return br;
}

std::array<double, 2> CpuEngine::current_values() {
  std::array<double, 2> ev{};
  for (int p = 0; p < 2; ++p) {
    traverse<Mode::kAverage>(p);
    for (int i = 0; i < nh[p]; ++i) ev[p] += double(spot.weights[p][i]) * double(root_cfv[p][i]);
  }
  return ev;
}

RootValues CpuEngine::root_values() {
  if (equity[0].empty()) equity = detail::root_equities(spot, root_board);
  for (int p = 0; p < 2; ++p) traverse<Mode::kAverage>(p);
  return detail::make_root_values(spot, root_cfv, equity, tree->config().starting_pot);
}

void CpuEngine::average_cfv(int p, const Solver::CfvSink& sink) {
  if (river_root) return;  // no flop / turn nodes
  traverse<Mode::kAverage>(p);
  for (uint32_t n = 0; n < tree->size(); ++n) {
    const TreeNode& N = tree->node(n);
    if (N.street == Street::kRiver) continue;
    for (int b = 0; b < layout.num_boards(N.street); ++b) sink(NodeRef{n, b}, upper_cfv(n, b));
  }
}

size_t CpuEngine::memory_bytes() const {
  size_t b = arena.size() +
             (cpu_plan.partial.size() + off_plan.partial.size()) * sizeof(double) +
             size_t(pool->num_threads()) * ws_bytes;
  for (const RiverTerminalIndex& ix : rix)
    b += ix.concat_order().size() * 2 + ix.segments().size() * 2 + ix.lookups().size() * sizeof(TravLookup);
  // PCS (0 at full width): stamps, the discount tables (24 bytes per iteration run so far), the draw's item
  // and task lists and its partial sums.
  const auto bytes = [](const auto& v) { return v.capacity() * sizeof(v[0]); };
  b += bytes(pcs.stamp) + bytes(pcs.stamp_base) + bytes(pcs.turns) + bytes(pcs.batch_order) +
       bytes(pcs.scratch) + bytes(pcs.spans);
  for (int k = 0; k < 3; ++k) b += bytes(pcs.log_prefix[size_t(k)]) + bytes(pcs.zeros[size_t(k)]);
  for (const auto& v : pcs.active) b += bytes(v);
  for (int p = 0; p < 2; ++p)
    for (const auto* lv : {&pcs.top[size_t(p)], &pcs.bot[size_t(p)]})
      for (const auto& l : *lv) b += bytes(l);
  const RiverPlan& pp = pcs.plan;
  b += bytes(pp.tasks) + bytes(pp.reduce_items) + bytes(pp.partial) + bytes(pp.river_list) +
       bytes(pp.turn_scale) + bytes(pp.turn_pos);
  // Hybrid (MC15b): the device boards' stamps, the active list and the draw's device parts.
  b += bytes(pcs.board_stamp) + bytes(pcs.off_items) + bytes(pcs.off_part_begin) + bytes(pcs.off_part_of_turn);
  for (const auto& sl : pp.turn_slots) b += bytes(sl);
  return b;
}

// ---------------------------------------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------------------------------------

struct CpuSolver::Impl : CpuEngine {
  using CpuEngine::CpuEngine;
  std::unique_ptr<detail::CpuTiedAccess> tied;  // bucket-tied training (MC11b), made on first use
};

CpuSolver::CpuSolver(const ActionTree& tree, std::vector<Card> board, std::array<PrivateHands, 2> hands,
                     CpuSolverOptions opts)
    : impl_(std::make_unique<Impl>(tree, std::move(board), std::move(hands), opts, "CpuSolver")) {}

CpuSolver::~CpuSolver() = default;

int CpuSolver::num_threads() const { return impl_->pool->num_threads(); }
uint32_t CpuSolver::iterations() const { return impl_->iteration; }

void CpuSolver::iterate(int n) { impl_->iterate(n); }
void CpuSolver::set_num_threads(int n) { impl_->set_num_threads(n); }
void CpuSolver::set_qos(ThreadQos qos) { impl_->set_qos(qos); }
bool CpuSolver::average_cfv(int player, const CfvSink& sink) {
  impl_->average_cfv(player, sink);
  return true;
}
std::array<double, 2> CpuSolver::best_response_values() { return impl_->best_response_values(); }
std::array<double, 2> CpuSolver::current_values() { return impl_->current_values(); }
RootValues CpuSolver::root_values() { return impl_->root_values(); }

const ActionTree& CpuSolver::tree() const { return *impl_->tree; }
const TreeLayout& CpuSolver::layout() const { return impl_->layout; }
const std::vector<Hole>& CpuSolver::hands(int p) const { return impl_->spot.hands[p]; }
const std::vector<float>& CpuSolver::initial_weights(int p) const { return impl_->spot.weights[p]; }
double CpuSolver::num_combinations() const { return impl_->spot.num_combinations; }

void CpuSolver::average_strategy(NodeRef at, float* out) const {
  impl_->require_average();
  if (impl_->opts.compact_river && tree().node(at.node).street == Street::kRiver)
    return impl_->river_strategy(at, true, out);
  detail::arena_average_strategy(impl_->layout, impl_->arena, num_hands(tree().node(at.node).player), at, out);
}
void CpuSolver::current_strategy(NodeRef at, float* out) const {
  if (impl_->opts.browse_only) throw std::logic_error("browse-only solver: no regrets, no current strategy");
  if (impl_->opts.compact_river && tree().node(at.node).street == Street::kRiver)
    return impl_->river_strategy(at, false, out);
  detail::arena_current_strategy(impl_->layout, impl_->arena, num_hands(tree().node(at.node).player), at, out);
}
void CpuSolver::set_average_strategy(NodeRef at, const float* strategy) {
  detail::arena_set_average_strategy(impl_->layout, impl_->arena, impl_->spot, at, strategy);
}
void CpuSolver::set_locks(const std::vector<NodeLock>& locks) { impl_->set_locks(locks); }
size_t CpuSolver::locked_rows() const { return impl_->locks.rows(); }
TiedAccess* CpuSolver::tied_access() {
  if (!impl_->tied) impl_->tied = std::make_unique<detail::CpuTiedAccess>(*impl_);
  return impl_->tied.get();
}

size_t CpuSolver::arena_bytes() const { return impl_->arena.size(); }
size_t CpuSolver::memory_bytes() const { return impl_->memory_bytes(); }

const Arena& CpuSolver::arena() const { return impl_->arena; }
Arena& CpuSolver::state_arena() {
  if (impl_->opts.browse_only) throw std::logic_error("browse-only solver: no training state");
  return impl_->arena;
}
void CpuSolver::set_iterations(uint32_t t) {
  impl_->average_missing = impl_->average_ahead = false;  // the caller's state is taken as whole
  impl_->iteration = t;  // also browse-only: the loaded solution's iteration, for the views
  impl_->pcs_rewind();   // PCS: the state counts as trained through iteration t - 1 (no catch-up owed)
}
bool CpuSolver::average_ahead() const { return impl_->average_ahead; }
void CpuSolver::set_average_ahead(bool ahead) { impl_->average_ahead = ahead; }
void CpuSolver::advance_iterations(uint32_t t) {
  if (impl_->opts.browse_only) throw std::logic_error("browse-only solver: no regrets, cannot iterate");
  impl_->pcs_advance(t);
}
bool CpuSolver::browse_only() const { return impl_->opts.browse_only; }
int CpuSolver::num_river_batches() const { return int(impl_->batches.size()); }
int CpuSolver::river_segments() const { return impl_->segments; }
int CpuSolver::simd_width() const { return impl_->opts.simd_width; }
int CpuSolver::num_river_tasks() const { return int(impl_->cpu_plan.tasks.size()); }
double CpuSolver::river_row_length() const {
  if (!impl_->opts.compact_river) return 0.5 * (impl_->nh[0] + impl_->nh[1]);
  double sum = 0;
  size_t n = 0;
  for (const auto& r : impl_->rhands)
    for (int len : r.len) sum += len, ++n;
  return sum / double(n);
}

}  // namespace gs
