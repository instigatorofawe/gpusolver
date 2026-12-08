// Hybrid backend (M6): whole river subtrees of a training traversal on the GPU (docs/design/m6.md).
//
// One item = (river board rb, river subtree root r) for traverser p. A threadgroup claims items from an
// atomic counter (persistent threadgroups) and runs CpuSolver's river_board() for one subtree on one board:
//   1. root reach = reach row of the turn chance node (arena) x 1/44;
//   2. top-down over the subtree's decision nodes in id order: opponent nodes push sigma_a * reach (regret
//      matching on the regrets in the arena);
//   3. every showdown and fold terminal (the scan formulation of terminal_eval.metal, L terminals of the
//      subtree at once as vector lanes);
//   4. bottom-up in reverse id order: traverser nodes cfv = sum sigma_a cfv_a and the DCFR update of their
//      regrets and cumulative strategy in the arena; opponent nodes cfv = sum_a cfv_a;
//   5. the root's cfv row goes to out[item]; the CPU sums the items over river boards in f64.
// Rows live in a per-(part, threadgroup) workspace in device memory (reused for every item, so it stays in
// the GPU caches; parts may run concurrently). Thread t owns hands t, t + T, ... in every per-hand loop, so
// per-hand steps need no barrier; only the terminals read rows across hands (so a device barrier separates
// top-down from the terminals, and the terminals from bottom-up).
//
// Arithmetic: exactly CpuSolver's per-element operations (x = max(r, 0), D = sum_a x_a in action order,
// sigma = D == +0 ? 1/k : x / D, ...), IEEE (safe) math and no contraction, so node operations round
// like the CPU's. Terminal values differ from the CPU kernels in the last bits (different summation order
// in the scans), as GPU and CPU terminal kernels always have.
#include <metal_stdlib>
using namespace metal;

#pragma METAL fp math_mode(safe)
#pragma METAL fp contract(off)

#ifndef GS_METAL_TRAV_LOOKUP  // shared with the other shaders; guarded for the runtime-compiled bundle
#define GS_METAL_TRAV_LOOKUP
struct TravLookup {  // must match gs::TravLookup (16 bytes)
  ushort g_lt, g_le, c1_lt, c1_le, c2_lt, c2_le;
  uchar c1, c2;
  ushort valid;
};
#endif  // GS_METAL_TRAV_LOOKUP

// Must match gs::hybrid::RiverParams (src/hybrid/river_program.hpp).
struct RiverParams {
  uint n_trav, n_opp;
  uint ss;             // floats per workspace row
  uint concat_stride;  // RiverTerminalIndex::concat_stride() of this direction
  uint item_begin, item_end;
  uint out_stride;     // floats per output row
  uint ws_floats;      // floats per threadgroup workspace
  float alpha, beta, gamma;
  uint keep;           // gamma != 0: cum = cum * gamma + sigma, else cum = sigma
  float root_scale;    // 1 / 44
  uint pad0;           // the evaluation mode on devices that have one (Metal runs training only)
  uint active;         // 1: [item_begin, item_end) index the active list (public chance sampling, MC15b)
  uint pad2;
};

struct ActiveItem {  // must match gs::hybrid::ActiveItem: an item and its board's DCFR factors this iteration
  uint item;
  float alpha, beta, gamma;
};

struct SubtreeProg {  // per river subtree root, per traverser
  uint dec_begin, dec_end;  // decision ops, id order
  uint sd_begin, sd_end;    // showdown lane groups
  uint fd_begin, fd_end;    // fold lane groups
  uint root_row;            // row that receives the root's reach
  uint out_row;             // row that holds the root's cfv at the end
  ulong parent_off;         // arena bytes: reach row of the parent turn chance node at turn board 0
  ulong parent_bs;          // arena bytes per turn board
};

struct DecOp {
  uint opp;        // 1: the opponent acts (push / sum), 0: the traverser (DCFR update)
  uint k;          // actions
  uint reach_row;  // row holding the node's reach (opponent nodes push from it)
  uint out_row;    // row receiving the node's cfv
  uint child;      // first entry in child_rows: (reach row to push into, cfv row) per action
  uint st;         // floats per action row of the regrets / cumulative strategy
  float u;         // 1 / k
  uint pad;
  ulong reg_off, cum_off;  // arena bytes at river board 0
  ulong bs;                // arena bytes per river board
};

struct TermGroup {  // up to 4 terminals of one kind (lanes); padding lanes read a zero row, write a junk row
  uint in[4];
  uint out[4];
  float pay[4];
  float rk[4];  // raked showdowns: -rake / 2 / N (0 otherwise)
};

#ifndef GS_METAL_SEG_COUNT  // shared with the other shaders; guarded for the runtime-compiled bundle
#define GS_METAL_SEG_COUNT
constant constexpr uint kSegCount = 54;
#endif  // GS_METAL_SEG_COUNT
#ifndef GS_METAL_MAX_SIMD_GROUPS  // shared with the other shaders; guarded for the runtime-compiled bundle
#define GS_METAL_MAX_SIMD_GROUPS
constant constexpr uint kMaxSimdGroups = 32;
#endif  // GS_METAL_MAX_SIMD_GROUPS

#ifndef GS_METAL_LANE_T  // shared with the other shaders; guarded for the runtime-compiled bundle
#define GS_METAL_LANE_T
template <int L> struct LaneT { typedef vec<float, L> T; };
template <> struct LaneT<1> { typedef float T; };
#endif  // GS_METAL_LANE_T

template <int L> inline typename LaneT<L>::T gather(device const float* W, uint ss, thread const uint* in, uint j);
template <> inline float gather<1>(device const float* W, uint ss, thread const uint* in, uint j) {
  return W[in[0] * ss + j];
}
template <> inline float2 gather<2>(device const float* W, uint ss, thread const uint* in, uint j) {
  return float2(W[in[0] * ss + j], W[in[1] * ss + j]);
}
template <> inline float4 gather<4>(device const float* W, uint ss, thread const uint* in, uint j) {
  return float4(W[in[0] * ss + j], W[in[1] * ss + j], W[in[2] * ss + j], W[in[3] * ss + j]);
}
template <int L> inline void scatter(device float* W, uint ss, thread const uint* out, uint i, typename LaneT<L>::T v);
template <> inline void scatter<1>(device float* W, uint ss, thread const uint* out, uint i, float v) {
  W[out[0] * ss + i] = v;
}
template <> inline void scatter<2>(device float* W, uint ss, thread const uint* out, uint i, float2 v) {
  W[out[0] * ss + i] = v.x;
  W[out[1] * ss + i] = v.y;
}
template <> inline void scatter<4>(device float* W, uint ss, thread const uint* out, uint i, float4 v) {
  W[out[0] * ss + i] = v.x;
  W[out[1] * ss + i] = v.y;
  W[out[2] * ss + i] = v.z;
  W[out[3] * ss + i] = v.w;
}
template <int L> inline typename LaneT<L>::T lane_pay(thread const float* p);
template <> inline float lane_pay<1>(thread const float* p) { return p[0]; }
template <> inline float2 lane_pay<2>(thread const float* p) { return float2(p[0], p[1]); }
template <> inline float4 lane_pay<4>(thread const float* p) { return float4(p[0], p[1], p[2], p[3]); }

inline float pos(float x) { return x > 0.0f ? x : 0.0f; }

// Raked (docs/design/rake.md): showdowns add rk x (compatible opponent reach); a separate pipeline
// (river_train_rk_l<L>), so the unraked kernel carries no rake code.
template <int L, bool Raked>
kernel void river_train(device char* arena [[buffer(0)]],
                        device const SubtreeProg* progs [[buffer(1)]],
                        device const DecOp* decs [[buffer(2)]],
                        device const uint2* child_rows [[buffer(3)]],
                        device const TermGroup* terms [[buffer(4)]],
                        device const uint4* items [[buffer(5)]],
                        device float* out [[buffer(6)]],
                        device float* workspace [[buffer(7)]],
                        device atomic_uint* counter [[buffer(8)]],
                        constant RiverParams& prm [[buffer(9)]],
                        device const ushort* concat_order [[buffer(10)]],
                        device const ushort* segments [[buffer(11)]],
                        device const TravLookup* lookups [[buffer(12)]],
                        device const short* same_hand [[buffer(13)]],
                        device const ushort* board_index [[buffer(14)]],
                        device const ActiveItem* active [[buffer(15)]],
                        threadgroup typename LaneT<L>::T* P [[threadgroup(0)]],  // concat_stride + 1 entries
                        uint tg [[threadgroup_position_in_grid]],
                        uint tid [[thread_index_in_threadgroup]],
                        uint T [[threads_per_threadgroup]],
                        uint lane [[thread_index_in_simdgroup]],
                        uint sg [[simdgroup_index_in_threadgroup]],
                        uint n_sg [[simdgroups_per_threadgroup]]) {
  typedef typename LaneT<L>::T V;
  threadgroup uint item_sh;
  threadgroup V off[kMaxSimdGroups + 1];
  threadgroup ushort seg[kSegCount];
  threadgroup V csum[52];
  threadgroup V sg_tot[2];

  const uint ss = prm.ss, no = prm.n_opp, nt = prm.n_trav;
  device float* W = workspace + ulong(tg) * prm.ws_floats;

  for (;;) {
    if (tid == 0) item_sh = prm.item_begin + atomic_fetch_add_explicit(counter, 1u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup | mem_flags::mem_device);
    const uint it = item_sh;
    if (it >= prm.item_end) break;
    // Sampled traversals (prm.active): entry it of the active list names the item and its DCFR factors.
    uint id = it;
    float alpha = prm.alpha, beta = prm.beta, gamma = prm.gamma;
    bool keep = prm.keep != 0u;
    if (prm.active != 0u) {
      const ActiveItem e = active[it];
      id = e.item;
      alpha = e.alpha;
      beta = e.beta;
      gamma = e.gamma;
      keep = gamma != 0.0f;
    }
    const uint4 I = items[id];
    const uint rb = I.x, turn = I.y;
    const SubtreeProg pg = progs[I.z];

    // 1. Root reach.
    {
      device const float* src = (device const float*)(arena + pg.parent_off + ulong(turn) * pg.parent_bs);
      device float* dst = W + pg.root_row * ss;
      for (uint j = tid; j < no; j += T) dst[j] = src[j] * prm.root_scale;
    }
    // 2. Top-down: opponent nodes push sigma * reach into their children.
    for (uint d = pg.dec_begin; d < pg.dec_end; ++d) {
      const DecOp op = decs[d];
      if (!op.opp) continue;
      device const float* R = (device const float*)(arena + op.reg_off + ulong(rb) * op.bs);
      device const float* reach = W + op.reach_row * ss;
      for (uint j = tid; j < no; j += T) {
        float D = 0.0f;
        for (uint a = 0; a < op.k; ++a) {
          const float x = pos(R[a * op.st + j]);
          D = a == 0 ? x : D + x;
        }
        const bool z = as_type<uint>(D) == 0u;
        const float rj = reach[j];
        for (uint a = 0; a < op.k; ++a) {
          const float x = pos(R[a * op.st + j]);
          W[child_rows[op.child + a].x * ss + j] = (z ? op.u : x / D) * rj;
        }
      }
    }
    threadgroup_barrier(mem_flags::mem_device);

    // 3. Terminals of this board.
    const uint gb = board_index[rb];
    device const ushort* order = concat_order + ulong(gb) * prm.concat_stride;
    device const ushort* gseg = segments + gb * kSegCount;
    device const TravLookup* lk = lookups + ulong(gb) * nt;
    const uint len = gseg[kSegCount - 1];
    for (uint g = pg.sd_begin; g < pg.sd_end; ++g) {
      const TermGroup tgp = terms[g];
      threadgroup_barrier(mem_flags::mem_threadgroup);  // P, off, seg free again
      if (tid < kSegCount) seg[tid] = gseg[tid];
      const uint sec = ((len + n_sg) / n_sg + 31) & ~31u;  // multiple of 32; len < n_sg * sec
      const uint lo = sg * sec, hi = min(lo + sec, len + 1);
      V carry = V(0.f);
      for (uint base = lo; base < hi; base += 32) {
        const uint k = base + lane;
        const V x = k < min(hi, len) ? gather<L>(W, ss, tgp.in, order[k]) : V(0.f);
        const V incl = simd_prefix_inclusive_sum(x);
        if (k < hi) P[k] = carry + incl - x;
        carry += simd_broadcast(incl, 31);
      }
      if (lane == 0) off[sg] = carry;
      threadgroup_barrier(mem_flags::mem_threadgroup);
      if (sg == 0) {
        const V t = lane < n_sg ? off[lane] : V(0.f);
        const V e = simd_prefix_exclusive_sum(t);
        if (lane < n_sg) off[lane] = e;
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);
      if (sg > 0) {
        const V o = off[sg];
        for (uint k = lo + lane; k < hi; k += 32) P[k] += o;
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);
      const V pay = lane_pay<L>(tgp.pay);
      const V total = P[len / 3];
      if (Raked) {
        // Raked: pay x (win - lose) + rk x (all compatible opponent reach: total - per-card sums + same hand).
        // Reads the same hand's reach (another thread's entry), so raked showdowns never run in place.
        const V rk = lane_pay<L>(tgp.rk);
        for (uint i = tid; i < nt; i += T) {
          const TravLookup Lk = lk[i];
          V v = V(0.f);
          if (Lk.valid) {
            const V s1 = P[seg[1 + Lk.c1]], e1 = P[seg[2 + Lk.c1]];
            const V s2 = P[seg[1 + Lk.c2]], e2 = P[seg[2 + Lk.c2]];
            const V win = P[Lk.g_lt] - (P[Lk.c1_lt] - s1) - (P[Lk.c2_lt] - s2);
            const V lose = (total - P[Lk.g_le]) - (e1 - P[Lk.c1_le]) - (e2 - P[Lk.c2_le]);
            const short sh = same_hand[i];
            const V same = sh >= 0 ? gather<L>(W, ss, tgp.in, uint(sh)) : V(0.f);
            const V all = total - (e1 - s1) - (e2 - s2) + same;
            v = pay * (win - lose) + rk * all;
          }
          scatter<L>(W, ss, tgp.out, i, v);
        }
        continue;
      }
      for (uint i = tid; i < nt; i += T) {
        const TravLookup Lk = lk[i];
        V v = V(0.f);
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
    for (uint g = pg.fd_begin; g < pg.fd_end; ++g) {
      const TermGroup tgp = terms[g];
      threadgroup_barrier(mem_flags::mem_threadgroup);  // csum, sg_tot free again
      if (tid < 64) {  // first two simdgroups: one thread per card
        V s = V(0.f);
        if (tid < 52) {
          const uint lo = gseg[1 + tid], hi = gseg[2 + tid];
          for (uint k = lo; k < hi; ++k) s += gather<L>(W, ss, tgp.in, order[k]);
          csum[tid] = s;
        }
        const V sg_s = simd_sum(s);
        if (lane == 0) sg_tot[sg] = sg_s;
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);
      const V total = 0.5f * (sg_tot[0] + sg_tot[1]);
      const V pay = lane_pay<L>(tgp.pay);
      for (uint i = tid; i < nt; i += T) {
        const TravLookup Lk = lk[i];
        V v = V(0.f);
        if (Lk.valid) {
          const short sh = same_hand[i];
          const V same = sh >= 0 ? gather<L>(W, ss, tgp.in, uint(sh)) : V(0.f);
          v = pay * (total - csum[Lk.c1] - csum[Lk.c2] + same);
        }
        scatter<L>(W, ss, tgp.out, i, v);  // fold output rows never alias input rows
      }
    }
    // The fold step above reads the opponent reach of the same hand
    // (same_hand[i]), which belongs to another thread. Bottom-up may write a
    // decision node's cfv into that very row (a traverser fold's input row is
    // its parent's own row), so every thread must finish reading before any
    // thread starts step 4.
    threadgroup_barrier(mem_flags::mem_device);

    // 4. Bottom-up (per hand: thread t reads only cfv entries it wrote itself).
    for (uint d = pg.dec_end; d-- > pg.dec_begin;) {
      const DecOp op = decs[d];
      device float* O = W + op.out_row * ss;
      if (op.opp) {
        for (uint i = tid; i < nt; i += T) {
          float o = W[child_rows[op.child].y * ss + i];
          for (uint a = 1; a < op.k; ++a) o = o + W[child_rows[op.child + a].y * ss + i];
          O[i] = o;
        }
        continue;
      }
      device float* R = (device float*)(arena + op.reg_off + ulong(rb) * op.bs);
      device float* C = (device float*)(arena + op.cum_off + ulong(rb) * op.bs);
      for (uint i = tid; i < nt; i += T) {
        float D = 0.0f;
        for (uint a = 0; a < op.k; ++a) {
          const float x = pos(R[a * op.st + i]);
          D = a == 0 ? x : D + x;
        }
        const bool z = as_type<uint>(D) == 0u;
        float o = 0.0f;
        for (uint a = 0; a < op.k; ++a) {
          const float s = z ? op.u : pos(R[a * op.st + i]) / D;
          const float c = W[child_rows[op.child + a].y * ss + i];
          o = a == 0 ? s * c : o + s * c;
        }
        O[i] = o;
        for (uint a = 0; a < op.k; ++a) {
          const float r = R[a * op.st + i];
          const float s = z ? op.u : pos(r) / D;
          const float c = W[child_rows[op.child + a].y * ss + i];
          const float cv = C[a * op.st + i];
          C[a * op.st + i] = keep ? cv * gamma + s : s;
          R[a * op.st + i] = (r * (signbit(r) ? beta : alpha) + c) - o;
        }
      }
    }

    // 5. Root cfv out.
    {
      device const float* src = W + pg.out_row * ss;
      device float* dst = out + ulong(id) * prm.out_stride;
      for (uint i = tid; i < nt; i += T) dst[i] = src[i];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup | mem_flags::mem_device);  // item_sh is reused
  }
}

#define GS_INSTANTIATE_RIVER_(L, RK, NAME)                                                                  \
  template [[host_name(NAME)]] kernel void river_train<L, RK>(                                               \
      device char*, device const SubtreeProg*, device const DecOp*, device const uint2*, device const TermGroup*, \
      device const uint4*, device float*, device float*, device atomic_uint*, constant RiverParams&,         \
      device const ushort*, device const ushort*, device const TravLookup*, device const short*,             \
      device const ushort*, device const ActiveItem*, threadgroup typename LaneT<L>::T*, uint, uint, uint, uint, \
      uint, uint);
#define GS_INSTANTIATE_RIVER(L)                       \
  GS_INSTANTIATE_RIVER_(L, false, "river_train_l" #L) \
  GS_INSTANTIATE_RIVER_(L, true, "river_train_rk_l" #L)
GS_INSTANTIATE_RIVER(1)
GS_INSTANTIATE_RIVER(2)
GS_INSTANTIATE_RIVER(4)
