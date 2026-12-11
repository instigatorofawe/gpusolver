// CUDA Omaha terminal kernel (PL4g, docs/design/pl4g.md §3.1): fold and showdown evaluations of K-card hands with
// the card-removal subset table in shared memory and i64 fixed-point accumulation. The math is the CPU kernels'
// (include/gpusolver/omaha_terminal.hpp, src/core/omaha_terminal.cpp); the buffer layout is cuda/omaha_kernels.h.
//
// One item = (task, part). A persistent grid claims items from an atomic counter. Per item the block (1) finds the
// fixed-point scale from the largest live opponent reach, then (2) walks the subset bins in chunks that fit in
// shared memory: per chunk, a fold scatters every live opponent hand into the chunk's bins and gathers each
// traverser hand's signed bins; a showdown runs the CPU kernel's rank-group sweep (read phase "rank < g" for group
// g and "rank <= g - 1" for group g - 1, then group g's opponent hands are added) and the "all" query. Partial sums
// live in per-block i64 scratch (D: the value, A: the whole compatible reach for raked showdowns). (3) The outputs
// are written once. Every sum is integer, so nothing depends on the order of the shared-memory atomics.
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

__device__ __forceinline__ u64 quant(float r, double scale) {
  return u64(__double2ll_rn(double(r) * scale));
}

// sum over the hand's entries in [lo, lo + w) of sign_m tab[id_m - lo] (wrapping).
template <int K>
__device__ __forceinline__ u64 gather(const u64* tab, const uint32_t* __restrict__ id, uint32_t lo, uint32_t w) {
  u64 acc = 0;
#pragma unroll
  for (int m = 0; m < Signs<K>::M; ++m) {
    const uint32_t x = id[m] - lo;
    if (x < w) {
      if ((Signs<K>::neg >> m) & 1) acc -= tab[x];
      else acc += tab[x];
    }
  }
  return acc;
}

// Adds q to the chunk's bins of the hand's subsets. A 64-bit add in shared memory is a compare-and-swap loop on
// the GPU, so each bin is added as two native 32-bit atomics: the low word, then the high word plus the carry the
// low add produced (atomicAdd returns the exact previous value, so every wrap of a low word is counted once).
// Bins are read as u64 after a barrier (little-endian: low word first).
template <int K>
__device__ __forceinline__ void scatter(u64* tab, const uint32_t* __restrict__ id, uint32_t lo, uint32_t w, u64 q) {
  unsigned* t32 = reinterpret_cast<unsigned*>(tab);
  const unsigned qlo = unsigned(q), qhi = unsigned(q >> 32);
#pragma unroll
  for (int m = 0; m < Signs<K>::M; ++m) {
    const uint32_t x = id[m] - lo;
    if (x < w) {
      const unsigned old = atomicAdd(&t32[2 * x], qlo);
      const unsigned hi = qhi + unsigned(unsigned(old + qlo) < old);
      if (hi) atomicAdd(&t32[2 * x + 1], hi);
    }
  }
}

// First position >= start of part `part`: parts own the positions q with q % split == part (absolute, so every
// phase of an item gives a hand to the same part).
__device__ __forceinline__ uint32_t first_of(uint32_t start, uint32_t part, uint32_t split) {
  return start + (part + split - start % split) % split;
}

__device__ __forceinline__ float finish(double payoff, double rake_pay, int S, long long v, long long whole,
                                        bool raked) {
  const double x = ldexp(double(v), -S);
  if (!raked) return float(payoff * x);
  const double y = ldexp(double(whole), -S);
  const double a = payoff * x;
  const double b = rake_pay * y;
  return float(a + b);
}

template <int K>
__global__ void __launch_bounds__(1024) omaha_terminal_kernel(GsOmahaParams p, GsOmahaArgs a) {
  constexpr int M = Signs<K>::M;
  extern __shared__ u64 tab[];
  __shared__ u64 s_total;
  __shared__ unsigned s_max;
  __shared__ uint32_t s_item;
  const uint32_t tid = threadIdx.x, bd = blockDim.x;
  const GsOmahaSide& T = a.side[p.trav];
  const GsOmahaSide& O = a.side[p.trav ^ 1u];
  u64* D = reinterpret_cast<u64*>(a.scratch) + size_t(blockIdx.x) * 2 * T.n;
  u64* A = D + T.n;
  const uint32_t items = p.n_tasks * p.split;
  const uint32_t nchunks = (p.num_bins + p.chunk_bins - 1) / p.chunk_bins;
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

    // 1. Scale: the largest live opponent reach (non-negative floats order like their bit patterns).
    {
      unsigned mx = 0;
      for (uint32_t j = tid; j < O.n; j += bd) {
        const float r = reach[j];
        if (r > 0.f && live_o(j)) mx = max(mx, __float_as_uint(r));
      }
      if (mx) atomicMax(&s_max, mx);
    }
    __syncthreads();
    const float m = __uint_as_float(s_max);
    int e = 0;
    if (s_max) frexp(double(m), &e);
    const int S = 62 - L - e;
    const double scale = ldexp(1.0, S);
    const bool any = s_max != 0;
    const bool raked = tk.rake_pay != 0.0;

    if (!sd) {
      // ---- Fold ----
      for (uint32_t c = 0; any && c < nchunks; ++c) {
        const uint32_t lo = c * p.chunk_bins, w = min(p.chunk_bins, p.num_bins - lo);
        for (uint32_t x = tid; x < w; x += bd) tab[x] = 0;
        __syncthreads();
        u64 tot = 0;
        for (uint32_t j = tid; j < O.n; j += bd) {
          if (!live_o(j)) continue;
          const u64 q = quant(reach[j], scale);
          if (!q) continue;
          tot += q;
          scatter<K>(tab, O.ids + size_t(j) * M, lo, w, q);
        }
        if (c == 0 && tot) atomicAdd(&s_total, tot);
        __syncthreads();
        for (uint32_t i = part + split * tid; i < T.n; i += split * bd) {
          if (!live_t(i)) continue;
          u64 v = gather<K>(tab, T.ids + size_t(i) * M, lo, w);
          if (c == 0) {
            v += s_total;
            const int32_t sj = T.same[i];
            if (sj >= 0) {
              const u64 qs = quant(reach[sj], scale);
              if (Signs<K>::same_negative) v -= qs;
              else v += qs;
            }
            D[i] = v;
          } else {
            D[i] += v;
          }
        }
        __syncthreads();
      }
      for (uint32_t i = part + split * tid; i < T.n; i += split * bd)
        out[i] = live_t(i) ? finish(tk.payoff, 0.0, S, any ? (long long)D[i] : 0, 0, false) : 0.f;
    } else {
      // ---- Showdown ----
      const uint32_t* ordT = T.order + size_t(tk.board) * T.n;
      const uint32_t* ordO = O.order + size_t(tk.board) * O.n;
      const uint32_t* gbT = T.group_begin + size_t(tk.board) * GS_OMAHA_GROUP_STRIDE;
      const uint32_t* gbO = O.group_begin + size_t(tk.board) * GS_OMAHA_GROUP_STRIDE;
      const uint32_t G = a.num_groups[tk.board];
      const uint32_t liveT = gbT[G];
      for (uint32_t c = 0; any && c < nchunks; ++c) {
        const uint32_t lo = c * p.chunk_bins, w = min(p.chunk_bins, p.num_bins - lo);
        for (uint32_t x = tid; x < w; x += bd) tab[x] = 0;
        if (tid == 0) s_total = 0;  // the running total ("rank < g")
        __syncthreads();
        for (uint32_t g = 0; g <= G; ++g) {
          // Read phase: lt of group g (first touch in chunk 0) and le of group g - 1, one table state.
          if (g < G)
            for (uint32_t q = first_of(gbT[g], part, split) + split * tid; q < gbT[g + 1]; q += split * bd) {
              const uint32_t i = ordT[q];
              u64 v = gather<K>(tab, T.ids + size_t(i) * M, lo, w);
              if (c == 0) D[i] = v + s_total;
              else D[i] += v;
            }
          if (g > 0)
            for (uint32_t q = first_of(gbT[g - 1], part, split) + split * tid; q < gbT[g]; q += split * bd) {
              const uint32_t i = ordT[q];
              u64 v = gather<K>(tab, T.ids + size_t(i) * M, lo, w);
              if (c == 0) v += s_total;
              D[i] += v;
            }
          __syncthreads();
          if (g == G) break;
          // Add phase: group g's opponent hands.
          u64 tot = 0;
          for (uint32_t q = gbO[g] + tid; q < gbO[g + 1]; q += bd) {
            const uint32_t j = ordO[q];
            const u64 qj = quant(reach[j], scale);
            if (!qj) continue;
            tot += qj;
            scatter<K>(tab, O.ids + size_t(j) * M, lo, w, qj);
          }
          if (c == 0 && tot) atomicAdd(&s_total, tot);
          __syncthreads();
        }
        // "all": the whole table; D = lt + le - all, A = all.
        for (uint32_t q = part + split * tid; q < liveT; q += split * bd) {
          const uint32_t i = ordT[q];
          u64 v = gather<K>(tab, T.ids + size_t(i) * M, lo, w);
          if (c == 0) v += s_total;
          D[i] -= v;
          A[i] = c == 0 ? v : A[i] + v;
        }
        __syncthreads();
      }
      for (uint32_t q = part + split * tid; q < liveT; q += split * bd) {
        const uint32_t i = ordT[q];
        long long v = 0, whole = 0;
        if (any) {
          v = (long long)D[i];
          u64 wh = A[i];
          const int32_t sj = T.same[i];
          if (sj >= 0) {
            const u64 qs = quant(reach[sj], scale);
            if (Signs<K>::same_negative) wh -= qs;
            else wh += qs;
          }
          whole = (long long)wh;
        }
        out[i] = finish(tk.payoff, tk.rake_pay, S, v, whole, raked);
      }
      for (uint32_t i = part + split * tid; i < T.n; i += split * bd)
        if (gT[i] == GS_OMAHA_BLOCKED) out[i] = 0.f;
    }
    __syncthreads();  // scratch, table and s_item are reused by the next item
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

size_t omaha_smem_bytes(uint32_t chunk_bins) { return size_t(chunk_bins) * sizeof(u64); }

cudaError_t omaha_static_smem_bytes(int k, size_t* bytes) {
  const void* f = kernel_for(k);
  if (!f || !bytes) return cudaErrorInvalidValue;
  cudaFuncAttributes at{};
  const cudaError_t e = cudaFuncGetAttributes(&at, f);
  if (e == cudaSuccess) *bytes = at.sharedSizeBytes;
  return e;
}

cudaError_t omaha_blocks_per_sm(int k, int threads, uint32_t chunk_bins, int* blocks) {
  const void* f = kernel_for(k);
  if (!f || !blocks || chunk_bins == 0) return cudaErrorInvalidValue;
  const size_t smem = omaha_smem_bytes(chunk_bins);
  if (const cudaError_t e = allow_smem(k, smem)) return e;
  return cudaOccupancyMaxActiveBlocksPerMultiprocessor(blocks, f, threads, smem);
}

cudaError_t launch_omaha_terminals(int threads, int blocks, const GsOmahaParams& p, const GsOmahaArgs& a,
                                   cudaStream_t stream) {
  if (p.k < 2 || p.k > GS_OMAHA_MAX_K || threads < 64 || threads > 1024 || threads % 32 != 0 || blocks < 1 ||
      p.chunk_bins == 0 || p.chunk_bins > p.num_bins || p.split == 0 || p.trav > 1)
    return cudaErrorInvalidValue;
  if (p.n_tasks == 0) return cudaSuccess;
  const size_t smem = omaha_smem_bytes(p.chunk_bins);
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
