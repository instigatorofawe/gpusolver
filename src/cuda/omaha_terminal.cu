// CUDA Omaha terminal kernel (PL4g, docs/design/pl4g.md §3.1): fold and showdown evaluations of K-card hands with
// the card-removal subset table split between shared memory (the small subsets: many hands per bin, the hot bins)
// and a per-block table in global memory (the large subsets: a few hands per bin), and i64 fixed-point
// accumulation. The math is the CPU kernels' (include/gpusolver/omaha_terminal.hpp, src/core/omaha_terminal.cpp);
// the buffer layout is cuda/omaha_kernels.h.
//
// One item = (task, part). A persistent grid claims items from an atomic counter. Per item the block (1) finds the
// fixed-point scale from the largest live opponent reach and zeroes its table, then (2) a fold scatters every live
// opponent hand into the bins of its subsets and gathers each traverser hand's signed bins; a showdown runs the CPU
// kernel's rank-group sweep (read phase: "rank < g" for group g and "rank <= g - 1" for group g - 1, one table
// state; add phase: group g's opponent hands) and the "all" query, with the per-hand partial sums in per-block i64
// scratch; (3) the outputs are written once. Every sum is integer, so nothing depends on the order of the atomics
// or on the launch shape.
#include <cuda_runtime.h>

#include <atomic>
#include <cstdint>

#include "cuda/omaha_launch.h"

namespace gs::cuda {

namespace {

using u64 = unsigned long long;

// Sign pattern of a K-card hand's M = 2^K - 2 subset entries (sizes 1..K-1, C(K, s) entries each, size-major):
// bit m set when entry m has an odd size (sign -1).
template <int K>
struct Signs {
  static constexpr int M = (1 << K) - 2;
  static constexpr u64 neg = [] {
    u64 b = 0;
    int m = 0, c = K;
    for (int s = 1; s < K; ++s) {
      for (int j = 0; j < c; ++j, ++m)
        if (s & 1) b |= u64{1} << m;
      c = c * (K - s) / (s + 1);
    }
    return b;
  }();
  static constexpr bool same_negative = (K & 1) != 0;  // sign of the identical-hand term (-1)^K
};

// llrint(r x 2^S) for a finite r >= 0 with r x 2^S < 2^63, in integer arithmetic (the GPU's f64 rate is low):
// r = mant x 2^(ex - 150) exactly, so the product is mant shifted by ex - 150 + S, rounded half to even. The sign
// bit is dropped, so -0.0 quantizes to 0 at every scale (as llrint(-0.0 x 2^S) does).
__device__ __forceinline__ u64 quant(float r, int S) {
  const unsigned bits = __float_as_uint(r) & 0x7FFFFFFFu;
  const unsigned ex = bits >> 23;
  const unsigned frac = bits & 0x7FFFFFu;
  if (ex == 0 && frac == 0) return 0;
  const u64 mant = ex ? (frac | 0x800000u) : frac;
  const int sh = int(ex ? ex : 1u) - 150 + S;
  if (sh >= 0) return mant << sh;
  if (sh < -25) return 0;  // mant x 2^sh < 2^24 x 2^-26
  const int rs = -sh;
  const u64 q = mant >> rs, rem = mant & ((u64{1} << rs) - 1), half = u64{1} << (rs - 1);
  return q + u64(rem > half || (rem == half && (q & 1)));
}

struct Table {
  u64* sh;      // shared bins [0, ns)
  u64* gl;      // this block's global bins [ns, num_bins), at index id - ns
  uint32_t ns;  // shared_bins
};

// sum over the hand's entries of sign_m bin[id_m] (wrapping). Global bins are read at L2, where their atomics ran.
template <int K>
__device__ __forceinline__ u64 gather(const Table& t, const uint32_t* __restrict__ id) {
  u64 acc = 0;
#pragma unroll
  for (int m = 0; m < Signs<K>::M; ++m) {
    const uint32_t x = id[m];
    const u64 v = x < t.ns ? t.sh[x] : __ldcg(t.gl + (x - t.ns));
    if ((Signs<K>::neg >> m) & 1) acc -= v;
    else acc += v;
  }
  return acc;
}

// Adds q to the bins of the hand's subsets. A 64-bit add in shared memory is a compare-and-swap loop on the GPU,
// so a shared bin takes two native 32-bit atomics: the low word, then the high word plus the carry of the low add
// (atomicAdd returns the exact previous value, so every wrap of a low word is counted once); shared bins are read
// as u64 after a barrier (little-endian: low word first). A global bin takes one 64-bit atomic (native at L2).
template <int K>
__device__ __forceinline__ void scatter(const Table& t, const uint32_t* __restrict__ id, u64 q) {
  unsigned* t32 = reinterpret_cast<unsigned*>(t.sh);
  const unsigned qlo = unsigned(q), qhi = unsigned(q >> 32);
#pragma unroll
  for (int m = 0; m < Signs<K>::M; ++m) {
    const uint32_t x = id[m];
    if (x < t.ns) {
      const unsigned old = atomicAdd(&t32[2 * x], qlo);
      const unsigned hi = qhi + unsigned(unsigned(old + qlo) < old);
      if (hi) atomicAdd(&t32[2 * x + 1], hi);
    } else {
      atomicAdd(t.gl + (x - t.ns), q);
    }
  }
}

// float(payoff x ldexp(double(v), -S)) [+ rake_pay x ldexp(double(whole), -S)], with pay_s = payoff x 2^-S and
// rake_s = rake_pay x 2^-S (exact power-of-two scalings, so each product rounds once, as on the host; no FMA).
__device__ __forceinline__ float finish(double pay_s, double rake_s, long long v, long long whole, bool raked) {
  const double a = double(v) * pay_s;
  if (!raked) return float(a);
  const double b = double(whole) * rake_s;
  return float(a + b);
}

// First position >= start of part `part`: parts own the positions q with q % split == part (absolute, so every
// phase of an item gives a hand to the same part).
__device__ __forceinline__ uint32_t first_of(uint32_t start, uint32_t part, uint32_t split) {
  return start + (part + split - start % split) % split;
}

template <int K>
__global__ void __launch_bounds__(1024) omaha_terminal_kernel(GsOmahaParams p, GsOmahaArgs a) {
  constexpr int M = Signs<K>::M;
  extern __shared__ u64 shared_tab[];
  __shared__ u64 s_total;
  __shared__ unsigned s_max;
  __shared__ uint32_t s_item;
  const uint32_t tid = threadIdx.x, bd = blockDim.x;
  const GsOmahaSide T = a.side[p.trav];
  const GsOmahaSide O = a.side[p.trav ^ 1u];
  const uint32_t nmax = max(a.side[0].n, a.side[1].n);
  const uint32_t nglobal = p.num_bins - p.shared_bins;
  u64* D = reinterpret_cast<u64*>(a.scratch) + size_t(blockIdx.x) * (size_t(nmax) + nglobal);
  const Table tab{shared_tab, D + nmax, p.shared_bins};
  const uint32_t items = p.n_tasks * p.split;
  const int L = O.n <= 1 ? 0 : 32 - __clz(int(O.n - 1));

  for (;;) {
    if (tid == 0) {
      s_item = atomicAdd(a.counter, 1u);
      s_max = 0;
      s_total = 0;
    }
    __syncthreads();
    const uint32_t item = s_item;
    if (item >= items) return;
    const uint32_t part = item % p.split, split = p.split;
    const GsOmahaTask tk = a.tasks[item / p.split];
    const float* __restrict__ reach = a.reach + tk.reach_off;
    float* __restrict__ out = a.out + tk.out_off;
    const bool sd = tk.kind == GS_OMAHA_SHOWDOWN;
    const uint8_t* gO = sd ? O.groups + size_t(tk.board) * O.n : nullptr;
    const uint8_t* gT = sd ? T.groups + size_t(tk.board) * T.n : nullptr;
    auto live_o = [&](uint32_t j) { return sd ? gO[j] != GS_OMAHA_BLOCKED : (O.masks[j] & tk.board_mask) == 0; };
    auto live_t = [&](uint32_t i) { return sd ? gT[i] != GS_OMAHA_BLOCKED : (T.masks[i] & tk.board_mask) == 0; };

    // 1. Scale (non-negative floats order like their bit patterns); the table is zeroed meanwhile.
    {
      unsigned mx = 0;
      for (uint32_t j = tid; j < O.n; j += bd) {
        const float r = reach[j];
        if (r > 0.f && live_o(j)) mx = max(mx, __float_as_uint(r));
      }
      if (mx) atomicMax(&s_max, mx);
      for (uint32_t x = tid; x < p.shared_bins; x += bd) tab.sh[x] = 0;
      for (uint32_t x = tid; x < nglobal; x += bd) tab.gl[x] = 0;
    }
    __syncthreads();
    int e = 0;
    if (s_max) frexp(double(__uint_as_float(s_max)), &e);
    const int S = 62 - L - e;
    const double pay_s = ldexp(tk.payoff, -S), rake_s = ldexp(tk.rake_pay, -S);
    const bool any = s_max != 0;
    const bool raked = tk.rake_pay != 0.0;
    auto same_term = [&](uint32_t i) -> u64 {
      const int32_t sj = T.same[i];
      if (sj < 0) return 0;
      const u64 qs = quant(reach[sj], S);
      return Signs<K>::same_negative ? u64(0) - qs : qs;
    };

    if (!sd) {
      // ---- Fold ----
      if (any) {
        u64 tot = 0;
        for (uint32_t j = tid; j < O.n; j += bd) {
          if (!live_o(j)) continue;
          const u64 q = quant(reach[j], S);
          if (!q) continue;
          tot += q;
          scatter<K>(tab, O.ids + size_t(j) * M, q);
        }
        if (tot) atomicAdd(&s_total, tot);
        __syncthreads();
      }
      for (uint32_t i = part + split * tid; i < T.n; i += split * bd) {
        if (!live_t(i)) {
          out[i] = 0.f;
          continue;
        }
        const u64 v = any ? gather<K>(tab, T.ids + size_t(i) * M) + s_total + same_term(i) : 0;
        out[i] = finish(pay_s, 0.0, (long long)v, 0, false);
      }
    } else {
      // ---- Showdown ----
      const uint32_t* ordT = T.order + size_t(tk.board) * T.n;
      const uint32_t* ordO = O.order + size_t(tk.board) * O.n;
      const uint32_t* gbT = T.group_begin + size_t(tk.board) * GS_OMAHA_GROUP_STRIDE;
      const uint32_t* gbO = O.group_begin + size_t(tk.board) * GS_OMAHA_GROUP_STRIDE;
      const uint32_t G = a.num_groups[tk.board];
      const uint32_t liveT = gbT[G];
      if (any) {
        for (uint32_t g = 0;; ++g) {
          // Read phase: lt of group g (first touch of D) and le of group g - 1, one table state.
          const u64 run = s_total;
          if (g < G)
            for (uint32_t q = first_of(gbT[g], part, split) + split * tid; q < gbT[g + 1]; q += split * bd) {
              const uint32_t i = ordT[q];
              D[i] = gather<K>(tab, T.ids + size_t(i) * M) + run;
            }
          if (g > 0)
            for (uint32_t q = first_of(gbT[g - 1], part, split) + split * tid; q < gbT[g]; q += split * bd) {
              const uint32_t i = ordT[q];
              D[i] += gather<K>(tab, T.ids + size_t(i) * M) + run;
            }
          __syncthreads();
          if (g == G) break;
          // Add phase: group g's opponent hands.
          u64 tot = 0;
          for (uint32_t q = gbO[g] + tid; q < gbO[g + 1]; q += bd) {
            const uint32_t j = ordO[q];
            const u64 qj = quant(reach[j], S);
            if (!qj) continue;
            tot += qj;
            scatter<K>(tab, O.ids + size_t(j) * M, qj);
          }
          if (tot) atomicAdd(&s_total, tot);
          __syncthreads();
        }
      }
      // "all" (the whole table) and the outputs: v = lt + le - all, whole = all + the identical hand.
      for (uint32_t q = part + split * tid; q < liveT; q += split * bd) {
        const uint32_t i = ordT[q];
        long long v = 0, whole = 0;
        if (any) {
          const u64 all = gather<K>(tab, T.ids + size_t(i) * M) + s_total;
          v = (long long)(D[i] - all);
          whole = (long long)(all + same_term(i));
        }
        out[i] = finish(pay_s, rake_s, v, whole, raked);
      }
      for (uint32_t i = part + split * tid; i < T.n; i += split * bd)
        if (gT[i] == GS_OMAHA_BLOCKED) out[i] = 0.f;
    }
    __syncthreads();  // scratch, tables and s_item are reused by the next item
  }
}

template <int K>
const void* kernel_of() {
  return reinterpret_cast<const void*>(&omaha_terminal_kernel<K>);
}

const void* kernel_for(int k) {
  switch (k) {
    case 2: return kernel_of<2>();
    case 3: return kernel_of<3>();
    case 4: return kernel_of<4>();
    case 5: return kernel_of<5>();
    case 6: return kernel_of<6>();
    default: return nullptr;
  }
}

// Raises the kernel's dynamic shared memory limit once per (k, size) increase.
cudaError_t allow_smem(int k, size_t bytes) {
  static std::atomic<size_t> limit[GS_OMAHA_MAX_K + 1];
  if (bytes <= 48 * 1024) return cudaSuccess;
  std::atomic<size_t>& l = limit[k];
  if (l.load() >= bytes) return cudaSuccess;
  const cudaError_t e = cudaFuncSetAttribute(kernel_for(k), cudaFuncAttributeMaxDynamicSharedMemorySize, int(bytes));
  if (e == cudaSuccess) {
    size_t cur = l.load();
    while (cur < bytes && !l.compare_exchange_weak(cur, bytes)) {
    }
  }
  return e;
}

template <int K>
void launch_k(int threads, int blocks, size_t smem, const GsOmahaParams& p, const GsOmahaArgs& a, cudaStream_t s) {
  omaha_terminal_kernel<K><<<unsigned(blocks), unsigned(threads), smem, s>>>(p, a);
}

}  // namespace

size_t omaha_smem_bytes(uint32_t shared_bins) { return size_t(shared_bins) * sizeof(u64); }

size_t omaha_scratch_per_block(uint32_t n0, uint32_t n1, uint32_t num_bins, uint32_t shared_bins) {
  return size_t(n0 > n1 ? n0 : n1) + size_t(num_bins - shared_bins);
}

cudaError_t omaha_static_smem_bytes(int k, size_t* bytes) {
  const void* f = kernel_for(k);
  if (!f || !bytes) return cudaErrorInvalidValue;
  cudaFuncAttributes at{};
  const cudaError_t e = cudaFuncGetAttributes(&at, f);
  if (e == cudaSuccess) *bytes = at.sharedSizeBytes;
  return e;
}

cudaError_t omaha_blocks_per_sm(int k, int threads, uint32_t shared_bins, int* blocks) {
  const void* f = kernel_for(k);
  if (!f || !blocks || shared_bins == 0) return cudaErrorInvalidValue;
  const size_t smem = omaha_smem_bytes(shared_bins);
  if (const cudaError_t e = allow_smem(k, smem)) return e;
  return cudaOccupancyMaxActiveBlocksPerMultiprocessor(blocks, f, threads, smem);
}

cudaError_t launch_omaha_terminals(int threads, int blocks, const GsOmahaParams& p, const GsOmahaArgs& a,
                                   cudaStream_t stream) {
  if (p.k < 2 || p.k > GS_OMAHA_MAX_K || threads < 64 || threads > 1024 || threads % 32 != 0 || blocks < 1 ||
      p.shared_bins == 0 || p.shared_bins > p.num_bins || p.split == 0 || p.trav > 1)
    return cudaErrorInvalidValue;
  if (p.n_tasks == 0) return cudaSuccess;
  const size_t smem = omaha_smem_bytes(p.shared_bins);
  if (const cudaError_t e = allow_smem(int(p.k), smem)) return e;
  if (const cudaError_t e = cudaMemsetAsync(a.counter, 0, sizeof(uint32_t), stream)) return e;
  switch (p.k) {
    case 2: launch_k<2>(threads, blocks, smem, p, a, stream); break;
    case 3: launch_k<3>(threads, blocks, smem, p, a, stream); break;
    case 4: launch_k<4>(threads, blocks, smem, p, a, stream); break;
    case 5: launch_k<5>(threads, blocks, smem, p, a, stream); break;
    default: launch_k<6>(threads, blocks, smem, p, a, stream); break;
  }
  return cudaGetLastError();
}

}  // namespace gs::cuda
