// Device-resident engine: upper-street levels, chance sums and iteration bookkeeping (cuda/resident.h;
// docs/design/eng_gpu_resident.md). Per element exactly CpuEngine's operations (src/core/solver_cpu.cpp:
// push_opp, trav_update, opp_sum, bot_item, finalize_chance; detail::fold_f64), IEEE, -fmad=false.
#include "cuda/common.cuh"
#include "cuda/resident.h"

namespace gs::cuda {

namespace {

using dev::is_pos_zero;
using dev::pos;
using dev::sign_bit;

constexpr int kMaxCombos = 1328;  // >= kNumCombos (1326), a multiple of 16

__device__ __forceinline__ float* frow(char* arena, uint64_t off) { return reinterpret_cast<float*>(arena + off); }

// Top-down, opponent hand j: pull (row = parent reach x scale) and / or push (children = sigma x reach).
template <int M>
__device__ __forceinline__ void top_op(const UpArgs& a, const UpOp& op, uint32_t j) {
  if (j >= a.n_opp) return;
  char* A = a.arena;
  if (op.flags & kUpPull) frow(A, op.row)[j] = frow(A, op.pull_src)[j] * op.scale;
  if (!(op.flags & kUpPush)) return;
  const float r = frow(A, op.reach)[j];  // = row after a pull (the host checks reach == row then)
  const float* R = frow(A, M == kResTrain ? op.reg : op.cum);
  float D = 0.0f;
  for (uint32_t k = 0; k < op.k; ++k) {
    const float x = M == kResTrain ? pos(R[size_t(k) * op.st + j]) : R[size_t(k) * op.st + j];
    D = k == 0 ? x : D + x;
  }
  const bool z = is_pos_zero(D);
  for (uint32_t k = 0; k < op.k; ++k) {
    const float x = M == kResTrain ? pos(R[size_t(k) * op.st + j]) : R[size_t(k) * op.st + j];
    frow(A, a.child_off[op.child + k])[j] = (z ? op.u : x / D) * r;
  }
}

// Traverser decision node, hand i (trav_k / trav_update).
template <int M>
__device__ __forceinline__ void trav_op(const UpArgs& a, const UpOp& op, uint32_t i) {
  if (i >= a.n_trav) return;
  char* A = a.arena;
  float* O = frow(A, op.row);
  auto cfv = [&](uint32_t k) { return frow(A, a.child_off[op.child + k])[i]; };
  if constexpr (M == kResBestResponse) {  // O > C ? O : C in action order
    float o = cfv(0);
    for (uint32_t k = 1; k < op.k; ++k) {
      const float c = cfv(k);
      o = o > c ? o : c;
    }
    O[i] = o;
    return;
  } else {
    float* R = frow(A, op.reg);
    float* C = frow(A, op.cum);
    const float* src = M == kResTrain ? R : C;
    float D = 0.0f;
    for (uint32_t k = 0; k < op.k; ++k) {
      const float x = M == kResTrain ? pos(src[size_t(k) * op.st + i]) : src[size_t(k) * op.st + i];
      D = k == 0 ? x : D + x;
    }
    const bool z = is_pos_zero(D);
    float o = 0.0f;
    for (uint32_t k = 0; k < op.k; ++k) {
      const float x = M == kResTrain ? pos(src[size_t(k) * op.st + i]) : src[size_t(k) * op.st + i];
      const float s = z ? op.u : x / D;
      o = k == 0 ? s * cfv(k) : o + s * cfv(k);
    }
    O[i] = o;
    if constexpr (M == kResTrain) {
      const float alpha = a.factors[0], beta = a.factors[1], gamma = a.factors[2];
      const bool keep = gamma != 0.0f;
      for (uint32_t k = 0; k < op.k; ++k) {
        const float r = R[size_t(k) * op.st + i];
        const float s = z ? op.u : pos(r) / D;
        const float cv = C[size_t(k) * op.st + i];
        C[size_t(k) * op.st + i] = keep ? cv * gamma + s : s;
        R[size_t(k) * op.st + i] = (r * (sign_bit(r) ? beta : alpha) + cfv(k)) - o;
      }
    }
  }
}

// Opponent decision node, hand i: sum over the actions in order (opp_sum).
__device__ __forceinline__ void opp_op(const UpArgs& a, const UpOp& op, uint32_t i) {
  if (i >= a.n_trav) return;
  char* A = a.arena;
  float o = frow(A, a.child_off[op.child])[i];
  for (uint32_t k = 1; k < op.k; ++k) o = o + frow(A, a.child_off[op.child + k])[i];
  frow(A, op.row)[i] = o;
}

// Chance sums, hand i (offload_task + reduce_item + finalize_chance; bot_item's flop chance node): f64 over the
// child boards in order, each isomorphic group's sum at the permuted hand, then float.
__device__ __forceinline__ void chance_op(const UpArgs& a, const UpOp& op, uint32_t i) {
  if (i >= a.n_trav) return;
  const char* base = (op.flags & kUpSrcOutRows) ? reinterpret_cast<const char*>(a.out_rows) : a.arena;
  auto row = [&](uint32_t cb) {
    return reinterpret_cast<const float*>(base + op.src + uint64_t(cb - op.c0) * op.src_stride);
  };
  double acc = 0.0;
  for (uint32_t cb = op.c0; cb < op.c1; ++cb) acc += double(row(cb)[i]);
  double v = acc;
  for (uint32_t g = 0; g < op.n_groups; ++g) {
    const uint32_t j = a.perm[size_t(op.perm[g]) * a.perm_stride + i];
    double s = 0.0;
    for (uint32_t cb = op.c0; cb < op.c1; ++cb) {
      const uint32_t x = op.grp + (cb - op.c0);
      for (uint32_t e = a.grp_begin[x]; e < a.grp_begin[x + 1]; ++e)
        if (a.grp_list[e] == g) s += double(row(cb)[j]);
    }
    v += s;
  }
  frow(a.arena, op.row)[i] = float(v);
}

// Fold off the river (detail::fold_f64), the whole op in one block: the reach row is staged in shared memory
// first, so the output may alias it.
__device__ void fold_op(const UpArgs& a, const UpOp& op) {
  __shared__ float raw[kMaxCombos];
  __shared__ double csum[52];
  __shared__ double total;
  const uint32_t tid = threadIdx.x, T = blockDim.x;
  const float* reach = frow(a.arena, op.reach);
  // Stage the reach with blocked hands zeroed. The CPU skips blocked and zero-reach hands; adding +0.0 to a
  // sum of non-negative terms (which is never -0) leaves it unchanged, so the branch-free chains below give
  // the CPU's bits while the loads stay off the dependency chain. A traverser hand's same-cards opponent hand
  // is blocked exactly when the traverser hand is, so the staged value also serves `same`.
  for (uint32_t j = tid; j < a.n_opp; j += T) raw[j] = (a.opp_mask[j] & op.mask) ? 0.0f : reach[j];
  __syncthreads();
  // Per card: the opponent hands holding it in index order (the CPU's csum[c] gets them in that order);
  // the total over every hand in index order.
  if (tid < 52) {
    double s = 0.0;
    const uint32_t e1 = a.card_begin[tid + 1];
#pragma unroll 4
    for (uint32_t e = a.card_begin[tid]; e < e1; ++e) s += double(raw[a.card_hands[e]]);
    csum[tid] = s;
  } else if (tid == 64) {
    double s = 0.0;
    const uint32_t n = a.n_opp;
#pragma unroll 16
    for (uint32_t j = 0; j < n; ++j) s += double(raw[j]);
    total = s;
  }
  __syncthreads();
  float* out = frow(a.arena, op.row);
  for (uint32_t i = tid; i < a.n_trav; i += T) {
    if (a.trav_mask[i] & op.mask) {
      out[i] = 0.0f;
      continue;
    }
    const int16_t sh = a.same_hand[i];
    const float st = sh >= 0 ? raw[sh] : 0.0f;
    out[i] = float(op.payoff * (total + double(st) - csum[a.trav_cards[2 * i]] - csum[a.trav_cards[2 * i + 1]]));
  }
}

template <int M>
__global__ void __launch_bounds__(kUpThreads) up_level_kernel(UpArgs a) {
  const UpOp& op = a.ops[a.op_begin + blockIdx.x];
  const uint32_t h = blockIdx.y * blockDim.x + threadIdx.x;
  switch (op.kind) {
    case kUpTop: return top_op<M>(a, op, h);
    case kUpFold:
      if (blockIdx.y == 0) fold_op(a, op);
      return;
    case kUpTrav: return trav_op<M>(a, op, h);
    case kUpOpp: return opp_op(a, op, h);
    case kUpChance: return chance_op(a, op, h);
    default: return;
  }
}

__global__ void begin_iteration_kernel(const float* table, uint32_t* counter, float* cur) {
  const uint32_t c = *counter;
  for (int k = 0; k < 4; ++k) cur[k] = table[4 * size_t(c) + k];
  *counter = c + 1;
}

}  // namespace

cudaError_t launch_up_level(int mode, const UpArgs& a, cudaStream_t s) {
  if (a.op_end <= a.op_begin) return cudaSuccess;
  if (!a.arena || !a.ops || a.n_trav > uint32_t(kMaxCombos) || a.n_opp > uint32_t(kMaxCombos))
    return cudaErrorInvalidValue;
  if (mode == kResTrain && !a.factors) return cudaErrorInvalidValue;
  const uint32_t n = a.n_trav > a.n_opp ? a.n_trav : a.n_opp;
  const dim3 grid(a.op_end - a.op_begin, (n + kUpThreads - 1) / kUpThreads);
  switch (mode) {
    case kResTrain: up_level_kernel<kResTrain><<<grid, kUpThreads, 0, s>>>(a); break;
    case kResAverage: up_level_kernel<kResAverage><<<grid, kUpThreads, 0, s>>>(a); break;
    case kResBestResponse: up_level_kernel<kResBestResponse><<<grid, kUpThreads, 0, s>>>(a); break;
    default: return cudaErrorInvalidValue;
  }
  return cudaGetLastError();
}

cudaError_t launch_begin_iteration(const float* table, uint32_t* counter, float* cur, cudaStream_t s) {
  if (!table || !counter || !cur) return cudaErrorInvalidValue;
  begin_iteration_kernel<<<1, 1, 0, s>>>(table, counter, cur);
  return cudaGetLastError();
}

}  // namespace gs::cuda
