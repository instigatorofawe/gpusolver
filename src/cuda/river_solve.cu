// Hybrid backend: whole river subtrees of a training traversal on the GPU. The CUDA port of
// src/metal/shaders/river_solve.metal (docs/design/m6.md; buffer layout in cuda/kernels.h).
//
// One item = (river board, turn board, river subtree root, storage slot) for traverser p. A block claims items
// from an atomic counter (persistent blocks) and runs CpuSolver's river_board() for one subtree on one board:
//   1. root reach = reach row of the parent turn chance node x 1/44;
//   2. top-down over the subtree's decision nodes in id order: opponent nodes push sigma_a * reach (regret
//      matching on the regrets in storage);
//   3. every showdown and fold terminal (terminal_eval.cu's scan formulation, L terminals of the subtree at
//      once as lanes);
//   4. bottom-up in reverse id order: traverser nodes cfv = sum sigma_a cfv_a and the DCFR update of their
//      regrets and cumulative strategy in storage; opponent nodes cfv = sum_a cfv_a;
//   5. the root's cfv row goes to out[item]; the host sums the items over river boards in f64.
// Evaluation modes (template parameter M = GsRiverParams::mode; docs/design/eng_gpu_br.md): the same steps under
// the average profile for best responses and values: 2. pushes the normalized cumulative strategy (no clamp);
// 4. traverser nodes take max_a cfv_a (best response: CpuSolver's `O > C ? O : C`) or sum sigma_a cfv_a with
// sigma from the cumulative strategy (average), and update nothing. The training instantiation (M = 0) is the
// code as before.
// Rows live in a per-(launch, block) workspace in global memory, reused for every item. Thread t owns hands
// t, t + T, ... in every per-hand loop, so per-hand steps need no barrier; only the terminals read rows across
// hands, so a block barrier separates top-down from the terminals, and the terminals from bottom-up.
//
// Arithmetic: exactly CpuSolver's per-element operations (x = max(r, 0), D = sum_a x_a in action order,
// sigma = D == +0 ? 1/k : x / D, ...), IEEE division and no FMA contraction (-fmad=false), so node operations
// round like the CPU's. Terminal values differ from the CPU kernels in the last bits.
#include "cuda/common.cuh"
#include "cuda/launch.h"

namespace gs::cuda {

namespace {

using namespace dev;

template <int L>
__device__ __forceinline__ Lanes<L> gather(const float* W, uint32_t ss, const uint32_t* in, uint32_t j) {
  Lanes<L> x;
#pragma unroll
  for (int l = 0; l < L; ++l) x.v[l] = W[size_t(in[l]) * ss + j];
  return x;
}
template <int L>
__device__ __forceinline__ void scatter(float* W, uint32_t ss, const uint32_t* out, uint32_t i, Lanes<L> x) {
#pragma unroll
  for (int l = 0; l < L; ++l) W[size_t(out[l]) * ss + i] = x.v[l];
}
template <int L>
__device__ __forceinline__ Lanes<L> lane_pay(const float* p) {
  Lanes<L> x;
#pragma unroll
  for (int l = 0; l < L; ++l) x.v[l] = p[l];
  return x;
}

// Compact averages (GsDecOp::ast): the node's u16 rows, and hand i's total weight with the last action's
// (CpuSolver's load_rows<Src::kU16>: exact in f32).
constexpr uint32_t kMaxCompactActions = 16;  // = gs::kMaxActions
__device__ __forceinline__ uint16_t* compact_average(const GsRiverArgs& a, const GsDecOp& op, uint32_t slot) {
  return reinterpret_cast<uint16_t*>(a.strat_base + op.cum_off +
                                     uint64_t(slot) * (uint64_t(op.k - 1u) * op.ast * 2u));
}
__device__ __forceinline__ float compact_sum(const uint16_t* U, const GsDecOp& op, uint32_t i, float& last) {
  float s = 0.0f;
  for (uint32_t k = 0; k + 1 < op.k; ++k) s = s + float(U[size_t(k) * op.ast + i]);
  last = pos(65535.0f - s);
  return s + last;
}

// Raked (docs/design/rake.md): showdowns add rk x (compatible opponent reach); a separate instantiation, so the
// unraked kernel carries no rake code. M: GS_CUDA_RIVER_TRAIN / _AVERAGE / _BEST_RESPONSE (one instantiation
// each).
template <int L, bool Raked, int M>
__global__ void __launch_bounds__(1024) river_train_kernel(GsRiverParams prm, GsRiverArgs a) {
  constexpr bool kTrain = M == GS_CUDA_RIVER_TRAIN;
  using V = Lanes<L>;
  V* P = reinterpret_cast<V*>(g_dyn_smem);  // concat_stride + 1 entries
  __shared__ uint32_t item_sh;
  __shared__ V off[kMaxWarps + 1];
  __shared__ uint16_t seg[kSegCount];
  __shared__ V csum[52];
  __shared__ V sg_tot[2];

  const uint32_t tid = threadIdx.x, T = blockDim.x;
  const uint32_t lane = tid & 31u, sg = tid >> 5, n_sg = T >> 5;
  const uint32_t ss = prm.ss, no = prm.n_opp, nt = prm.n_trav;
  float* W = a.workspace + size_t(blockIdx.x) * prm.ws_floats;
  const uint32_t* child_rows = a.child_rows;

  for (;;) {
    if (tid == 0) item_sh = prm.item_begin + atomicAdd(a.counter, 1u);
    __syncthreads();
    const uint32_t it = item_sh;
    if (it >= prm.item_end) break;
    // Sampled training traversals (prm.active): entry it of the active list names the item and its DCFR
    // factors.
    uint32_t id = it;
    float alpha = prm.alpha, beta = prm.beta, gamma = prm.gamma;
    bool keep = prm.gamma != 0.0f;
    const bool skip_cum = prm.keep == 2u;  // before average_start: the cumulative rows are not touched
    if (kTrain && a.factors) {  // device-resident engine: this iteration's factors from device memory
      alpha = a.factors[0];
      beta = a.factors[1];
      gamma = a.factors[2];
      keep = gamma != 0.0f;
    }
    if (kTrain && prm.active) {
      const GsActiveItem e = a.active[it];
      id = e.item;
      alpha = e.alpha;
      beta = e.beta;
      gamma = e.gamma;
      keep = gamma != 0.0f;
    }
    const GsRiverItem I = a.items[id];
    const GsSubtreeProg pg = a.progs[I.root];

    // 1. Root reach.
    {
      const float* src = reinterpret_cast<const float*>(a.reach_base + pg.parent_off + uint64_t(I.turn) * pg.parent_bs);
      float* dst = W + size_t(pg.root_row) * ss;
      for (uint32_t j = tid; j < no; j += T) dst[j] = src[j] * prm.root_scale;
    }
    // 2. Top-down: opponent nodes push sigma * reach into their children.
    for (uint32_t d = pg.dec_begin; d < pg.dec_end; ++d) {
      const GsDecOp op = a.decs[d];
      if (!op.opp) continue;
      // Training: regret matching on the regrets; evaluation: the cumulative strategy as it is.
      const float* R =
          reinterpret_cast<const float*>(a.strat_base + (kTrain ? op.reg_off : op.cum_off) + uint64_t(I.slot) * op.bs);
      const float* reach = W + size_t(op.reach_row) * ss;
      if (!kTrain && op.ast) {
        const uint16_t* U = compact_average(a, op, I.slot);
        for (uint32_t j = tid; j < no; j += T) {
          float last;
          const float D = compact_sum(U, op, j, last);
          const float rj = reach[j];
          for (uint32_t k = 0; k < op.k; ++k) {
            const float x = k + 1 < op.k ? float(U[size_t(k) * op.ast + j]) : last;
            W[size_t(child_rows[2 * (op.child + k)]) * ss + j] = x / D * rj;
          }
        }
        continue;
      }
      for (uint32_t j = tid; j < no; j += T) {
        float D = 0.0f;
        for (uint32_t k = 0; k < op.k; ++k) {
          const float x = kTrain ? pos(R[size_t(k) * op.st + j]) : R[size_t(k) * op.st + j];
          D = k == 0 ? x : D + x;
        }
        const bool z = is_pos_zero(D);
        const float rj = reach[j];
        for (uint32_t k = 0; k < op.k; ++k) {
          const float x = kTrain ? pos(R[size_t(k) * op.st + j]) : R[size_t(k) * op.st + j];
          W[size_t(child_rows[2 * (op.child + k)]) * ss + j] = (z ? op.u : x / D) * rj;
        }
      }
    }
    __syncthreads();

    // 3. Terminals of this board.
    const uint32_t gb = a.board_index[I.river_board];
    const uint16_t* order = a.concat_order + size_t(gb) * prm.concat_stride;
    const uint16_t* gseg = a.segments + size_t(gb) * kSegCount;
    const GsTravLookup* lk = a.lookups + size_t(gb) * nt;
    const uint32_t len = gseg[kSegCount - 1];
    for (uint32_t g = pg.sd_begin; g < pg.sd_end; ++g) {
      const GsTermGroup tgp = a.terms[g];
      __syncthreads();  // P, off, seg free again
      if (tid < kSegCount) seg[tid] = gseg[tid];
      const uint32_t sec = ((len + n_sg) / n_sg + 31u) & ~31u;  // multiple of 32; len < n_sg * sec
      const uint32_t lo = sg * sec, hi = min(lo + sec, len + 1);
      V carry = splat<L>(0.f);
      for (uint32_t base = lo; base < hi; base += 32) {
        const uint32_t k = base + lane;
        const V x = k < min(hi, len) ? gather<L>(W, ss, tgp.in, order[k]) : splat<L>(0.f);
        const V incl = warp_inclusive_scan(x, lane);
        if (k < hi) P[k] = carry + incl - x;
        carry += warp_broadcast(incl, 31);
      }
      if (lane == 0) off[sg] = carry;
      __syncthreads();
      if (sg == 0) {
        const V t = lane < n_sg ? off[lane] : splat<L>(0.f);
        const V e = warp_exclusive_scan(t, lane);
        if (lane < n_sg) off[lane] = e;
      }
      __syncthreads();
      if (sg > 0) {
        const V o = off[sg];
        for (uint32_t k = lo + lane; k < hi; k += 32) P[k] += o;
      }
      __syncthreads();
      const V pay = lane_pay<L>(tgp.pay);
      const V total = P[len / 3];
      if constexpr (Raked) {
        // pay x (win - lose) + rk x (all compatible opponent reach: total - per-card sums + same hand). Reads
        // the same hand's reach (another thread's entry), so raked showdowns never run in place.
        const V rk = lane_pay<L>(tgp.rk);
        for (uint32_t i = tid; i < nt; i += T) {
          const GsTravLookup Lk = lk[i];
          V v = splat<L>(0.f);
          if (Lk.valid) {
            const V s1 = P[seg[1 + Lk.c1]], e1 = P[seg[2 + Lk.c1]];
            const V s2 = P[seg[1 + Lk.c2]], e2 = P[seg[2 + Lk.c2]];
            const V win = P[Lk.g_lt] - (P[Lk.c1_lt] - s1) - (P[Lk.c2_lt] - s2);
            const V lose = (total - P[Lk.g_le]) - (e1 - P[Lk.c1_le]) - (e2 - P[Lk.c2_le]);
            const int16_t sh = a.same_hand[i];
            const V same = sh >= 0 ? gather<L>(W, ss, tgp.in, uint32_t(sh)) : splat<L>(0.f);
            const V all = total - (e1 - s1) - (e2 - s2) + same;
            v = pay * (win - lose) + rk * all;
          }
          scatter<L>(W, ss, tgp.out, i, v);
        }
      } else {
        for (uint32_t i = tid; i < nt; i += T) {
          const GsTravLookup Lk = lk[i];
          V v = splat<L>(0.f);
          if (Lk.valid) {
            const V s1 = P[seg[1 + Lk.c1]], e1 = P[seg[2 + Lk.c1]];
            const V s2 = P[seg[1 + Lk.c2]], e2 = P[seg[2 + Lk.c2]];
            const V win = P[Lk.g_lt] - (P[Lk.c1_lt] - s1) - (P[Lk.c2_lt] - s2);
            const V lose = (total - P[Lk.g_le]) - (e1 - P[Lk.c1_le]) - (e2 - P[Lk.c2_le]);
            v = pay * (win - lose);
          }
          scatter<L>(W, ss, tgp.out, i, v);
        }
      }
    }
    for (uint32_t g = pg.fd_begin; g < pg.fd_end; ++g) {
      const GsTermGroup tgp = a.terms[g];
      __syncthreads();  // csum, sg_tot free again
      if (tid < 64) {   // the first two warps: one thread per card
        V s = splat<L>(0.f);
        if (tid < 52) {
          const uint32_t lo = gseg[1 + tid], hi = gseg[2 + tid];
          for (uint32_t k = lo; k < hi; ++k) s += gather<L>(W, ss, tgp.in, order[k]);
          csum[tid] = s;
        }
        const V sg_s = warp_sum(s);
        if (lane == 0) sg_tot[sg] = sg_s;
      }
      __syncthreads();
      const V total = 0.5f * (sg_tot[0] + sg_tot[1]);
      const V pay = lane_pay<L>(tgp.pay);
      for (uint32_t i = tid; i < nt; i += T) {
        const GsTravLookup Lk = lk[i];
        V v = splat<L>(0.f);
        if (Lk.valid) {
          const int16_t sh = a.same_hand[i];
          const V same = sh >= 0 ? gather<L>(W, ss, tgp.in, uint32_t(sh)) : splat<L>(0.f);
          v = pay * (total - csum[Lk.c1] - csum[Lk.c2] + same);
        }
        scatter<L>(W, ss, tgp.out, i, v);  // fold output rows never alias input rows
      }
    }
    // The fold step reads the opponent reach of the same hand (same_hand[i]), which belongs to another thread.
    // Bottom-up may write a decision node's cfv into that very row (a traverser fold's input row is its
    // parent's own row), so every thread must finish reading before any thread starts step 4.
    __syncthreads();

    // 4. Bottom-up (per hand: thread t reads only cfv entries it wrote itself).
    for (uint32_t d = pg.dec_end; d-- > pg.dec_begin;) {
      const GsDecOp op = a.decs[d];
      float* O = W + size_t(op.out_row) * ss;
      if (op.opp) {
        for (uint32_t i = tid; i < nt; i += T) {
          float o = W[size_t(child_rows[2 * op.child + 1]) * ss + i];
          for (uint32_t k = 1; k < op.k; ++k) o = o + W[size_t(child_rows[2 * (op.child + k) + 1]) * ss + i];
          O[i] = o;
        }
        continue;
      }
      if constexpr (M == GS_CUDA_RIVER_BEST_RESPONSE) {  // max over the actions, in action order
        for (uint32_t i = tid; i < nt; i += T) {
          float o = W[size_t(child_rows[2 * op.child + 1]) * ss + i];
          for (uint32_t k = 1; k < op.k; ++k) {
            const float c = W[size_t(child_rows[2 * (op.child + k) + 1]) * ss + i];
            o = o > c ? o : c;
          }
          O[i] = o;
        }
        continue;
      } else if constexpr (M == GS_CUDA_RIVER_AVERAGE) {  // the average strategy's values
        if (op.ast) {
          const uint16_t* U = compact_average(a, op, I.slot);
          for (uint32_t i = tid; i < nt; i += T) {
            float last;
            const float D = compact_sum(U, op, i, last);
            float o = 0.0f;
            for (uint32_t k = 0; k < op.k; ++k) {
              const float s = (k + 1 < op.k ? float(U[size_t(k) * op.ast + i]) : last) / D;
              const float c = W[size_t(child_rows[2 * (op.child + k) + 1]) * ss + i];
              o = k == 0 ? s * c : o + s * c;
            }
            O[i] = o;
          }
          continue;
        }
        const float* C = reinterpret_cast<const float*>(a.strat_base + op.cum_off + uint64_t(I.slot) * op.bs);
        for (uint32_t i = tid; i < nt; i += T) {
          float D = 0.0f;
          for (uint32_t k = 0; k < op.k; ++k) {
            const float x = C[size_t(k) * op.st + i];
            D = k == 0 ? x : D + x;
          }
          const bool z = is_pos_zero(D);
          float o = 0.0f;
          for (uint32_t k = 0; k < op.k; ++k) {
            const float s = z ? op.u : C[size_t(k) * op.st + i] / D;
            const float c = W[size_t(child_rows[2 * (op.child + k) + 1]) * ss + i];
            o = k == 0 ? s * c : o + s * c;
          }
          O[i] = o;
        }
        continue;
      }
      float* R = reinterpret_cast<float*>(a.strat_base + op.reg_off + uint64_t(I.slot) * op.bs);
      float* C = reinterpret_cast<float*>(a.strat_base + op.cum_off + uint64_t(I.slot) * op.bs);
      uint16_t* U = compact_average(a, op, I.slot);
      const bool u16_cum = !skip_cum && op.ast != 0u, f32_cum = !skip_cum && op.ast == 0u;
      for (uint32_t i = tid; i < nt; i += T) {
        float D = 0.0f;
        for (uint32_t k = 0; k < op.k; ++k) {
          const float x = pos(R[size_t(k) * op.st + i]);
          D = k == 0 ? x : D + x;
        }
        const bool z = is_pos_zero(D);
        float o = 0.0f;
        for (uint32_t k = 0; k < op.k; ++k) {
          const float s = z ? op.u : pos(R[size_t(k) * op.st + i]) / D;
          const float c = W[size_t(child_rows[2 * (op.child + k) + 1]) * ss + i];
          o = k == 0 ? s * c : o + s * c;
        }
        O[i] = o;
        float part[kMaxCompactActions];
        for (uint32_t k = 0; k < op.k; ++k) {
          const float r = R[size_t(k) * op.st + i];
          const float s = z ? op.u : pos(r) / D;
          const float c = W[size_t(child_rows[2 * (op.child + k) + 1]) * ss + i];
          if (u16_cum && k + 1 < op.k) {  // a pair's second half is added below, before rounding
            const float v = float(U[size_t(k) * op.ast + i]) * prm.avg_keep + s * prm.avg_add;
            if (prm.keep == 3u) {
              part[k] = v;
            } else {
              U[size_t(k) * op.ast + i] = uint16_t(int32_t(v + 0.5f));
            }
          }
          if (f32_cum) {
            const float cv = C[size_t(k) * op.st + i];
            C[size_t(k) * op.st + i] = keep ? cv * gamma + s : s;
          }
          R[size_t(k) * op.st + i] = (r * (sign_bit(r) ? beta : alpha) + c) - o;
        }
        if (prm.keep == 3u) {  // pair: also the next iteration's strategy, from the regrets just written
          float N = 0.0f;
          for (uint32_t k = 0; k < op.k; ++k) {
            const float x = pos(R[size_t(k) * op.st + i]);
            N = k == 0 ? x : N + x;
          }
          const bool zn = is_pos_zero(N);
          for (uint32_t k = 0; k < op.k; ++k) {
            const float s = zn ? op.u : pos(R[size_t(k) * op.st + i]) / N;
            if (u16_cum) {
              if (k + 1 < op.k)
                U[size_t(k) * op.ast + i] = uint16_t(int32_t(part[k] + s * prm.avg_add_next + 0.5f));
              continue;
            }
            const float cv = C[size_t(k) * op.st + i];
            C[size_t(k) * op.st + i] = prm.gamma_next != 0.0f ? cv * prm.gamma_next + s : s;
          }
        }
      }
    }

    // 5. Root cfv out.
    {
      const float* src = W + size_t(pg.out_row) * ss;
      float* dst = a.out + size_t(id) * prm.out_stride;
      for (uint32_t i = tid; i < nt; i += T) dst[i] = src[i];
    }
    __syncthreads();  // item_sh is reused
  }
}

// The variant's current dynamic shared memory limit (allow_dynamic_smem's cache; only grows).
template <int L, bool Raked, int M>
std::atomic<size_t>& river_smem_limit() {
  static std::atomic<size_t> limit{0};
  return limit;
}

template <int L, bool Raked, int M>
cudaError_t river_l(int threads, int blocks, const GsRiverParams& prm, const GsRiverArgs& a, cudaStream_t s) {
  const size_t smem = detail::prefix_bytes(prm.concat_stride, L);
  if (const cudaError_t e = detail::allow_dynamic_smem((const void*)river_train_kernel<L, Raked, M>, smem,
                                                       &river_smem_limit<L, Raked, M>()))
    return e;
  river_train_kernel<L, Raked, M><<<unsigned(blocks), unsigned(threads), smem, s>>>(prm, a);
  return cudaGetLastError();
}

template <int M>
cudaError_t river_launch_m(int lanes, bool raked, int threads, int blocks, const GsRiverParams& prm,
                           const GsRiverArgs& a, cudaStream_t s) {
  switch (lanes * 2 + int(raked)) {
    case 2: return river_l<1, false, M>(threads, blocks, prm, a, s);
    case 3: return river_l<1, true, M>(threads, blocks, prm, a, s);
    case 4: return river_l<2, false, M>(threads, blocks, prm, a, s);
    case 5: return river_l<2, true, M>(threads, blocks, prm, a, s);
    case 8: return river_l<4, false, M>(threads, blocks, prm, a, s);
    default: return river_l<4, true, M>(threads, blocks, prm, a, s);
  }
}

// Occupancy and attributes: the training variant's (it uses the most registers; an evaluation launch with the
// same number of persistent blocks runs the blocks that do not fit later, and they find no items left).
template <int L, bool Raked>
cudaError_t river_blocks_l(int threads, size_t smem, int* blocks) {
  // The occupancy calculator counts dynamic shared memory only up to the kernel's current limit: raise it
  // first, through the launch path's cache.
  const void* k = (const void*)river_train_kernel<L, Raked, GS_CUDA_RIVER_TRAIN>;
  if (const cudaError_t e = detail::allow_dynamic_smem(k, smem, &river_smem_limit<L, Raked, GS_CUDA_RIVER_TRAIN>()))
    return e;
  return cudaOccupancyMaxActiveBlocksPerMultiprocessor(blocks, k, threads, smem);
}

}  // namespace

size_t river_smem_bytes(uint32_t concat_stride, int lanes) { return detail::prefix_bytes(concat_stride, lanes); }

namespace {

template <int M>
const void* river_kernel_m(int lanes, bool raked) {
  return lanes == 1   ? (raked ? (const void*)river_train_kernel<1, true, M> : (const void*)river_train_kernel<1, false, M>)
         : lanes == 2 ? (raked ? (const void*)river_train_kernel<2, true, M> : (const void*)river_train_kernel<2, false, M>)
                      : (raked ? (const void*)river_train_kernel<4, true, M> : (const void*)river_train_kernel<4, false, M>);
}
const void* river_kernel(int lanes, bool raked) { return river_kernel_m<GS_CUDA_RIVER_TRAIN>(lanes, raked); }

}  // namespace

cudaError_t river_static_smem_bytes(int lanes, bool raked, size_t* bytes) {
  if (!detail::valid_lanes(lanes) || !bytes) return cudaErrorInvalidValue;
  cudaFuncAttributes attr;
  const cudaError_t e = cudaFuncGetAttributes(&attr, river_kernel(lanes, raked));
  *bytes = e == cudaSuccess ? attr.sharedSizeBytes : 0;
  return e;
}

cudaError_t river_blocks_per_sm(int lanes, bool raked, int threads, uint32_t concat_stride, int* blocks) {
  if (!detail::valid_lanes(lanes) || !detail::valid_threads(threads) || !blocks || concat_stride > 0xFFFFu)
    return cudaErrorInvalidValue;
  *blocks = 0;
  const size_t smem = detail::prefix_bytes(concat_stride, lanes);
  switch (lanes * 2 + int(raked)) {
    case 2: return river_blocks_l<1, false>(threads, smem, blocks);
    case 3: return river_blocks_l<1, true>(threads, smem, blocks);
    case 4: return river_blocks_l<2, false>(threads, smem, blocks);
    case 5: return river_blocks_l<2, true>(threads, smem, blocks);
    case 8: return river_blocks_l<4, false>(threads, smem, blocks);
    default: return river_blocks_l<4, true>(threads, smem, blocks);
  }
}

cudaError_t river_max_threads(int lanes, bool raked, int* threads) {
  if (!detail::valid_lanes(lanes) || !threads) return cudaErrorInvalidValue;
  // The least over the modes: a solver launches every mode with the same block size.
  int least = 1024;
  for (const void* k : {river_kernel_m<GS_CUDA_RIVER_TRAIN>(lanes, raked),
                        river_kernel_m<GS_CUDA_RIVER_AVERAGE>(lanes, raked),
                        river_kernel_m<GS_CUDA_RIVER_BEST_RESPONSE>(lanes, raked)}) {
    cudaFuncAttributes attr;
    if (const cudaError_t e = cudaFuncGetAttributes(&attr, k)) {
      *threads = 0;
      return e;
    }
    least = least < attr.maxThreadsPerBlock ? least : attr.maxThreadsPerBlock;
  }
  *threads = least;
  return cudaSuccess;
}

namespace {
// Node locking (E10): one block per entry (grid-stride), threads over its floats.
__global__ void copy_rows_kernel(const uint64_t* table, uint32_t n, const float* vals, float* strat) {
  for (uint32_t e = blockIdx.x; e < n; e += gridDim.x) {
    const uint64_t dst = table[3 * size_t(e)], src = table[3 * size_t(e) + 1], cnt = table[3 * size_t(e) + 2];
    for (uint64_t i = threadIdx.x; i < cnt; i += blockDim.x) strat[dst + i] = vals[src + i];
  }
}
}  // namespace

cudaError_t launch_copy_rows(const uint64_t* table, uint32_t n, const float* vals, float* strat, cudaStream_t stream) {
  if (n == 0) return cudaSuccess;
  if (!table || !vals || !strat) return cudaErrorInvalidValue;
  const uint32_t blocks = n < 4096u ? n : 4096u;
  copy_rows_kernel<<<blocks, 128, 0, stream>>>(table, n, vals, strat);
  return cudaGetLastError();
}

cudaError_t launch_river_train(int lanes, bool raked, int threads, int blocks, const GsRiverParams& prm,
                               const GsRiverArgs& a, cudaStream_t stream) {
  if (!detail::valid_lanes(lanes) || !detail::valid_threads(threads) || blocks < 1 || !a.counter ||
      prm.concat_stride > 0xFFFFu)
    return cudaErrorInvalidValue;
  if (prm.mode > GS_CUDA_RIVER_BEST_RESPONSE) return cudaErrorInvalidValue;
  if (prm.active && (prm.mode != GS_CUDA_RIVER_TRAIN || !a.active)) return cudaErrorInvalidValue;
  if (a.factors && (prm.mode != GS_CUDA_RIVER_TRAIN || prm.active)) return cudaErrorInvalidValue;
  if (const cudaError_t e = cudaMemsetAsync(a.counter, 0, sizeof(uint32_t), stream)) return e;
  if (prm.item_end <= prm.item_begin) return cudaSuccess;
  switch (prm.mode) {
    case GS_CUDA_RIVER_TRAIN: return river_launch_m<GS_CUDA_RIVER_TRAIN>(lanes, raked, threads, blocks, prm, a, stream);
    case GS_CUDA_RIVER_AVERAGE:
      return river_launch_m<GS_CUDA_RIVER_AVERAGE>(lanes, raked, threads, blocks, prm, a, stream);
    default: return river_launch_m<GS_CUDA_RIVER_BEST_RESPONSE>(lanes, raked, threads, blocks, prm, a, stream);
  }
}

}  // namespace gs::cuda
