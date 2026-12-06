// Batched river terminal evaluation: the CUDA port of src/metal/shaders/terminal_eval.metal (see
// include/gpusolver/terminal_eval.hpp for the math and cuda/kernels.h for the buffer layout).
//
// One block evaluates L terminals (L = 1, 2, 4 lanes) of one batch row (board).
//
// showdown_scan: each warp owns a contiguous section of the concat array and walks it in 32-wide strips,
// gathering reach straight from global memory and writing exclusive prefixes to shared memory
// (lane-consecutive). Section totals are scanned by warp 0 and added back in a fix-up pass; each per-hand
// lookup is then one shared-memory read. fold_scan: one thread per card sums that card's list (threads 0-51
// of the first two warps), the two warps' totals give the grand total.
#include "cuda/common.cuh"
#include "cuda/launch.h"

namespace gs::cuda {

namespace {

using namespace dev;

template <int L>
__device__ __forceinline__ Lanes<L> gather_lanes(const float* r, size_t step, uint32_t j) {
  Lanes<L> x;
#pragma unroll
  for (int l = 0; l < L; ++l) x.v[l] = r[size_t(l) * step + j];
  return x;
}
template <int L>
__device__ __forceinline__ void store_lanes(float* o, size_t step, uint32_t i, Lanes<L> x) {
#pragma unroll
  for (int l = 0; l < L; ++l) o[size_t(l) * step + i] = x.v[l];
}
template <int L>
__device__ __forceinline__ Lanes<L> load_payoff(const float* p, uint32_t t0) {
  Lanes<L> x;
#pragma unroll
  for (int l = 0; l < L; ++l) x.v[l] = p[t0 + uint32_t(l)];
  return x;
}

template <int L>
__global__ void __launch_bounds__(1024) showdown_scan_kernel(GsTerminalParams p, GsTerminalArgs a) {
  using V = Lanes<L>;
  V* P = reinterpret_cast<V*>(g_dyn_smem);  // len + 1 entries
  __shared__ V off[kMaxWarps + 1];
  __shared__ uint16_t seg[kSegCount];
  const uint32_t tid = threadIdx.x, tg_size = blockDim.x;
  const uint32_t lane = tid & 31u, sg = tid >> 5, n_sg = tg_size >> 5;

  const uint32_t b = blockIdx.x, t0 = blockIdx.y * uint32_t(L);
  const uint32_t gb = a.board_index[p.board_offset + b];  // table board of this row
  const size_t rstep = size_t(p.n_boards) * p.opp_stride;
  const float* r = a.reach + (size_t(t0) * p.n_boards + b) * p.opp_stride;
  const uint16_t* order = a.concat_order + size_t(gb) * p.concat_stride;

  // len < n_sg * sec, so position `len` (the grand total) lies inside some section.
  const uint16_t* gseg = a.segments + size_t(gb) * kSegCount;
  const uint32_t len = gseg[kSegCount - 1];
  const uint32_t sec = ((len + n_sg) / n_sg + 31u) & ~31u;  // multiple of 32; len < n_sg * sec
  if (tid < kSegCount) seg[tid] = gseg[tid];

  // Fused gather + per-section exclusive scan (offsets between sections fixed up afterwards).
  const uint32_t lo = sg * sec, hi = min(lo + sec, len + 1);
  V carry = splat<L>(0.f);
  for (uint32_t base = lo; base < hi; base += 32) {
    const uint32_t k = base + lane;
    const V x = (p.mode & 2u) ? splat<L>(0.001f)
                : k < min(hi, len) ? gather_lanes<L>(r, rstep, order[k])
                                   : splat<L>(0.f);
    const V incl = warp_inclusive_scan(x, lane);
    if (k < hi) P[k] = carry + incl - x;
    carry += warp_broadcast(incl, 31);
  }
  if (lane == 0) off[sg] = carry;
  __syncthreads();
  if (sg == 0) {  // exclusive scan of the section totals
    const V t = lane < n_sg ? off[lane] : splat<L>(0.f);
    const V e = warp_exclusive_scan(t, lane);
    if (lane < n_sg) off[lane] = e;
  }
  __syncthreads();
  if (sg > 0) {  // fix-up: add the section offset in place
    const V o = off[sg];
    for (uint32_t k = lo + lane; k < hi; k += 32) P[k] += o;
  }
  __syncthreads();

  if (p.mode & 1u) {
    if (tid == 0)
      store_lanes<L>(a.out + (size_t(t0) * p.n_boards + b) * p.trav_stride, size_t(p.n_boards) * p.trav_stride, 0,
                     P[len]);
    return;
  }
  const V pay = load_payoff<L>(a.payoff, t0);
  const V total = P[len / 3];  // end of the global segment = n_valid
  const GsTravLookup* lk = a.lookups + size_t(gb) * p.n_trav;
  const size_t ostep = size_t(p.n_boards) * p.trav_stride;
  float* o = a.out + (size_t(t0) * p.n_boards + b) * p.trav_stride;
  for (uint32_t i = tid; i < p.n_trav; i += tg_size) {
    const GsTravLookup Lk = lk[i];
    V v = splat<L>(0.f);
    if (Lk.valid) {
      const V s1 = P[seg[1 + Lk.c1]], e1 = P[seg[2 + Lk.c1]];
      const V s2 = P[seg[1 + Lk.c2]], e2 = P[seg[2 + Lk.c2]];
      const V win = P[Lk.g_lt] - (P[Lk.c1_lt] - s1) - (P[Lk.c2_lt] - s2);
      const V lose = (total - P[Lk.g_le]) - (e1 - P[Lk.c1_le]) - (e2 - P[Lk.c2_le]);
      v = pay * (win - lose);
    }
    store_lanes<L>(o, ostep, i, v);
  }
}

template <int L>
__global__ void __launch_bounds__(1024) fold_scan_kernel(GsTerminalParams p, GsTerminalArgs a) {
  using V = Lanes<L>;
  __shared__ V csum[52];
  __shared__ V sg_tot[2];
  const uint32_t tid = threadIdx.x, tg_size = blockDim.x;
  const uint32_t lane = tid & 31u, sg = tid >> 5;

  const uint32_t b = blockIdx.x, t0 = blockIdx.y * uint32_t(L);
  const uint32_t gb = a.board_index[p.board_offset + b];
  const size_t rstep = size_t(p.n_boards) * p.opp_stride;
  const float* r = a.reach + (size_t(t0) * p.n_boards + b) * p.opp_stride;
  const uint16_t* order = a.concat_order + size_t(gb) * p.concat_stride;
  const uint16_t* seg = a.segments + size_t(gb) * kSegCount;

  V s = splat<L>(0.f);
  if (tid < 64) {  // the first two warps: one thread per card
    if (tid < 52) {
      const uint32_t lo = seg[1 + tid], hi = seg[2 + tid];
      for (uint32_t k = lo; k < hi; ++k) s += gather_lanes<L>(r, rstep, order[k]);
      csum[tid] = s;
    }
    const V sg_s = warp_sum(s);
    if (lane == 0) sg_tot[sg] = sg_s;
  }
  __syncthreads();
  const V total = 0.5f * (sg_tot[0] + sg_tot[1]);

  const V pay = load_payoff<L>(a.payoff, t0);
  const GsTravLookup* lk = a.lookups + size_t(gb) * p.n_trav;
  const size_t ostep = size_t(p.n_boards) * p.trav_stride;
  float* o = a.out + (size_t(t0) * p.n_boards + b) * p.trav_stride;
  for (uint32_t i = tid; i < p.n_trav; i += tg_size) {
    const GsTravLookup Lk = lk[i];
    V v = splat<L>(0.f);
    if (Lk.valid) {
      const int16_t sh = a.same_hand[i];
      const V same = sh >= 0 ? gather_lanes<L>(r, rstep, uint32_t(sh)) : splat<L>(0.f);
      v = pay * (total - csum[Lk.c1] - csum[Lk.c2] + same);
    }
    store_lanes<L>(o, ostep, i, v);
  }
}

bool valid_batch(int lanes, int threads, const GsTerminalParams& p) {
  return detail::valid_lanes(lanes) && detail::valid_threads(threads) && p.n_terminals % uint32_t(lanes) == 0 &&
         p.n_terminals / uint32_t(lanes) <= 65535u && p.concat_stride <= 0xFFFFu;
}

template <int L>
cudaError_t showdown_l(int threads, const GsTerminalParams& p, const GsTerminalArgs& a, cudaStream_t s) {
  static std::atomic<size_t> limit{0};
  const size_t smem = detail::prefix_bytes(p.concat_stride, L);
  if (const cudaError_t e = detail::allow_dynamic_smem((const void*)showdown_scan_kernel<L>, smem, &limit))
    return e;
  showdown_scan_kernel<L><<<dim3(p.n_boards, p.n_terminals / L), unsigned(threads), smem, s>>>(p, a);
  return cudaGetLastError();
}

template <int L>
cudaError_t fold_l(int threads, const GsTerminalParams& p, const GsTerminalArgs& a, cudaStream_t s) {
  fold_scan_kernel<L><<<dim3(p.n_boards, p.n_terminals / L), unsigned(threads), 0, s>>>(p, a);
  return cudaGetLastError();
}

}  // namespace

size_t showdown_smem_bytes(uint32_t concat_stride, int lanes) { return detail::prefix_bytes(concat_stride, lanes); }

cudaError_t launch_showdown_scan(int lanes, int threads, const GsTerminalParams& p, const GsTerminalArgs& a,
                                 cudaStream_t stream) {
  if (!valid_batch(lanes, threads, p)) return cudaErrorInvalidValue;
  if (p.n_boards == 0 || p.n_terminals == 0) return cudaSuccess;
  switch (lanes) {
    case 1: return showdown_l<1>(threads, p, a, stream);
    case 2: return showdown_l<2>(threads, p, a, stream);
    default: return showdown_l<4>(threads, p, a, stream);
  }
}

cudaError_t launch_fold_scan(int lanes, int threads, const GsTerminalParams& p, const GsTerminalArgs& a,
                             cudaStream_t stream) {
  if (!valid_batch(lanes, threads, p)) return cudaErrorInvalidValue;
  if (p.n_boards == 0 || p.n_terminals == 0) return cudaSuccess;
  switch (lanes) {
    case 1: return fold_l<1>(threads, p, a, stream);
    case 2: return fold_l<2>(threads, p, a, stream);
    default: return fold_l<4>(threads, p, a, stream);
  }
}

}  // namespace gs::cuda
