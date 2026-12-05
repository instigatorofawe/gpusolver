// Batched river terminal evaluation (see include/gpusolver/terminal_eval.hpp for the math).
//
// One threadgroup evaluates one (terminal, board) item:
//   reach  : [terminal][board][opp_stride]   opponent reach
//   out    : [terminal][board][trav_stride]  traverser counterfactual values
//   payoff : [terminal]
// Per-board static tables (built on the CPU once): concat order, segment starts, per-hand lookups.
#include <metal_stdlib>
using namespace metal;

struct TravLookup {  // must match gs::TravLookup (16 bytes)
  ushort g_lt, g_le, c1_lt, c1_le, c2_lt, c2_le;
  uchar c1, c2;
  ushort valid;
};

struct TerminalParams {
  uint n_trav;
  uint n_opp;
  uint trav_stride;    // floats between consecutive (terminal, board) output rows
  uint opp_stride;     // floats between consecutive (terminal, board) reach rows
  uint concat_stride;  // 3 * n_opp
  uint n_boards;
  uint n_terminals;
  uint board_offset;   // first board index of this batch in the static tables
};

constant constexpr uint kSegCount = 54;
constant constexpr uint kMaxConcat = 3 * 1326;
constant constexpr uint kThreads = 256;  // threadgroup size used by the host
constant constexpr uint kSimdGroups = kThreads / 32;

// Exclusive prefix sum of P[0..len) in place, writes P[len] = total.
// Blocked layout: thread t owns a contiguous chunk.
static void tg_exclusive_scan(threadgroup float* P, uint len, uint tid, uint lane, uint sg,
                              threadgroup float* sg_tot) {
  const uint chunk = (len + kThreads - 1) / kThreads;
  const uint lo = min(tid * chunk, len), hi = min(lo + chunk, len);
  float s = 0.f;
  for (uint k = lo; k < hi; ++k) s += P[k];
  const float excl_in_sg = simd_prefix_exclusive_sum(s);
  if (lane == 31) sg_tot[sg] = excl_in_sg + s;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0) {
    const float t = lane < kSimdGroups ? sg_tot[lane] : 0.f;
    const float e = simd_prefix_exclusive_sum(t);
    if (lane < kSimdGroups) sg_tot[lane] = e;
    if (lane == kSimdGroups - 1) sg_tot[kSimdGroups] = e + t;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float run = sg_tot[sg] + excl_in_sg;
  for (uint k = lo; k < hi; ++k) {
    const float x = P[k];
    P[k] = run;
    run += x;
  }
  if (tid == 0) P[len] = sg_tot[kSimdGroups];
  threadgroup_barrier(mem_flags::mem_threadgroup);
}

kernel void showdown_scan(device const float* reach [[buffer(0)]],
                          device float* out [[buffer(1)]],
                          device const float* payoff [[buffer(2)]],
                          device const ushort* concat_order [[buffer(3)]],
                          device const ushort* segments [[buffer(4)]],
                          device const TravLookup* lookups [[buffer(5)]],
                          constant TerminalParams& p [[buffer(6)]],
                          uint2 tgpos [[threadgroup_position_in_grid]],  // x = terminal, y = board
                          uint tid [[thread_index_in_threadgroup]],
                          uint lane [[thread_index_in_simdgroup]],
                          uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float P[kMaxConcat + 1];
  threadgroup float sg_tot[kSimdGroups + 1];
  threadgroup ushort seg[kSegCount];

  const uint t = tgpos.x, b = tgpos.y;
  const uint gb = p.board_offset + b;
  const uint row = t * p.n_boards + b;
  device const float* r = reach + size_t(row) * p.opp_stride;
  device const ushort* order = concat_order + size_t(gb) * p.concat_stride;

  if (tid < kSegCount) seg[tid] = segments[gb * kSegCount + tid];
  threadgroup_barrier(mem_flags::mem_threadgroup);
  const uint len = seg[kSegCount - 1];
  for (uint k = tid; k < len; k += kThreads) P[k] = r[order[k]];
  threadgroup_barrier(mem_flags::mem_threadgroup);
  tg_exclusive_scan(P, len, tid, lane, sg, sg_tot);

  const float pay = payoff[t];
  const float total = P[len / 3];  // global segment = first n_valid = len/3 entries
  device const TravLookup* lk = lookups + size_t(gb) * p.n_trav;
  device float* o = out + size_t(row) * p.trav_stride;
  for (uint i = tid; i < p.n_trav; i += kThreads) {
    const TravLookup L = lk[i];
    float v = 0.f;
    if (L.valid) {
      const float s1 = P[seg[1 + L.c1]], e1 = P[seg[2 + L.c1]];
      const float s2 = P[seg[1 + L.c2]], e2 = P[seg[2 + L.c2]];
      const float win = P[L.g_lt] - (P[L.c1_lt] - s1) - (P[L.c2_lt] - s2);
      const float lose = (total - P[L.g_le]) - (e1 - P[L.c1_le]) - (e2 - P[L.c2_le]);
      v = pay * (win - lose);
    }
    o[i] = v;
  }
}

kernel void fold_scan(device const float* reach [[buffer(0)]],
                      device float* out [[buffer(1)]],
                      device const float* payoff [[buffer(2)]],
                      device const ushort* concat_order [[buffer(3)]],
                      device const ushort* segments [[buffer(4)]],
                      device const TravLookup* lookups [[buffer(5)]],
                      constant TerminalParams& p [[buffer(6)]],
                      device const short* same_hand [[buffer(7)]],
                      uint2 tgpos [[threadgroup_position_in_grid]],
                      uint tid [[thread_index_in_threadgroup]],
                      uint lane [[thread_index_in_simdgroup]],
                      uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float csum[52];
  threadgroup float sg_tot[kSimdGroups];

  const uint t = tgpos.x, b = tgpos.y;
  const uint gb = p.board_offset + b;
  const uint row = t * p.n_boards + b;
  device const float* r = reach + size_t(row) * p.opp_stride;
  device const ushort* order = concat_order + size_t(gb) * p.concat_stride;
  device const ushort* seg = segments + gb * kSegCount;

  // Per-card sums: one thread per card list (~2n/52 entries each).
  float s = 0.f;
  if (tid < 52) {
    const uint lo = seg[1 + tid], hi = seg[2 + tid];
    for (uint k = lo; k < hi; ++k) s += r[order[k]];
    csum[tid] = s;
  }
  const float sg_s = simd_sum(s);
  if (lane == 0) sg_tot[sg] = sg_s;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  const float total = 0.5f * (sg_tot[0] + sg_tot[1]);  // cards live in the first 2 simdgroups

  const float pay = payoff[t];
  device const TravLookup* lk = lookups + size_t(gb) * p.n_trav;
  device float* o = out + size_t(row) * p.trav_stride;
  for (uint i = tid; i < p.n_trav; i += kThreads) {
    const TravLookup L = lk[i];
    float v = 0.f;
    if (L.valid) {
      const short sh = same_hand[i];
      const float same = sh >= 0 ? r[sh] : 0.f;
      v = pay * (total - csum[L.c1] - csum[L.c2] + same);
    }
    o[i] = v;
  }
}

// ---------------------------------------------------------------------------
// 4 terminals of the same board per threadgroup (float4 lanes, like the CPU SIMD path):
// table lookups and barriers are amortized over 4 terminals. Requires n_opp <= kMaxOpp4.
// Grid: x = terminal group (terminals 4x .. 4x+3), y = board.
// ---------------------------------------------------------------------------
constant constexpr uint kMaxOpp4 = 600;

static void tg_exclusive_scan4(threadgroup float4* P, uint len, uint tid, uint lane, uint sg,
                               threadgroup float4* sg_tot) {
  const uint chunk = (len + kThreads - 1) / kThreads;
  const uint lo = min(tid * chunk, len), hi = min(lo + chunk, len);
  float4 s = 0.f;
  for (uint k = lo; k < hi; ++k) s += P[k];
  const float4 excl_in_sg = simd_prefix_exclusive_sum(s);
  if (lane == 31) sg_tot[sg] = excl_in_sg + s;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0) {
    const float4 t = lane < kSimdGroups ? sg_tot[lane] : float4(0.f);
    const float4 e = simd_prefix_exclusive_sum(t);
    if (lane < kSimdGroups) sg_tot[lane] = e;
    if (lane == kSimdGroups - 1) sg_tot[kSimdGroups] = e + t;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float4 run = sg_tot[sg] + excl_in_sg;
  for (uint k = lo; k < hi; ++k) {
    const float4 x = P[k];
    P[k] = run;
    run += x;
  }
  if (tid == 0) P[len] = sg_tot[kSimdGroups];
  threadgroup_barrier(mem_flags::mem_threadgroup);
}

kernel void showdown_scan4(device const float* reach [[buffer(0)]],
                           device float* out [[buffer(1)]],
                           device const float* payoff [[buffer(2)]],
                           device const ushort* concat_order [[buffer(3)]],
                           device const ushort* segments [[buffer(4)]],
                           device const TravLookup* lookups [[buffer(5)]],
                           constant TerminalParams& p [[buffer(6)]],
                           uint2 tgpos [[threadgroup_position_in_grid]],
                           uint tid [[thread_index_in_threadgroup]],
                           uint lane [[thread_index_in_simdgroup]],
                           uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float4 P[3 * kMaxOpp4 + 1];
  threadgroup float4 sg_tot[kSimdGroups + 1];
  threadgroup ushort seg[kSegCount];

  const uint t0 = tgpos.x * 4, b = tgpos.y;
  const uint gb = p.board_offset + b;
  const size_t rstep = size_t(p.n_boards) * p.opp_stride;  // between consecutive terminals
  device const float* r = reach + (size_t(t0) * p.n_boards + b) * p.opp_stride;
  device const ushort* order = concat_order + size_t(gb) * p.concat_stride;

  if (tid < kSegCount) seg[tid] = segments[gb * kSegCount + tid];
  threadgroup_barrier(mem_flags::mem_threadgroup);
  const uint len = seg[kSegCount - 1];
  for (uint k = tid; k < len; k += kThreads) {
    const uint j = order[k];
    P[k] = float4(r[j], r[rstep + j], r[2 * rstep + j], r[3 * rstep + j]);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  tg_exclusive_scan4(P, len, tid, lane, sg, sg_tot);

  const float4 pay = float4(payoff[t0], payoff[t0 + 1], payoff[t0 + 2], payoff[t0 + 3]);
  const float4 total = P[len / 3];
  device const TravLookup* lk = lookups + size_t(gb) * p.n_trav;
  const size_t ostep = size_t(p.n_boards) * p.trav_stride;
  device float* o = out + (size_t(t0) * p.n_boards + b) * p.trav_stride;
  for (uint i = tid; i < p.n_trav; i += kThreads) {
    const TravLookup L = lk[i];
    float4 v = 0.f;
    if (L.valid) {
      const float4 s1 = P[seg[1 + L.c1]], e1 = P[seg[2 + L.c1]];
      const float4 s2 = P[seg[1 + L.c2]], e2 = P[seg[2 + L.c2]];
      const float4 win = P[L.g_lt] - (P[L.c1_lt] - s1) - (P[L.c2_lt] - s2);
      const float4 lose = (total - P[L.g_le]) - (e1 - P[L.c1_le]) - (e2 - P[L.c2_le]);
      v = pay * (win - lose);
    }
    o[i] = v.x;
    o[ostep + i] = v.y;
    o[2 * ostep + i] = v.z;
    o[3 * ostep + i] = v.w;
  }
}

kernel void fold_scan4(device const float* reach [[buffer(0)]],
                       device float* out [[buffer(1)]],
                       device const float* payoff [[buffer(2)]],
                       device const ushort* concat_order [[buffer(3)]],
                       device const ushort* segments [[buffer(4)]],
                       device const TravLookup* lookups [[buffer(5)]],
                       constant TerminalParams& p [[buffer(6)]],
                       device const short* same_hand [[buffer(7)]],
                       uint2 tgpos [[threadgroup_position_in_grid]],
                       uint tid [[thread_index_in_threadgroup]],
                       uint lane [[thread_index_in_simdgroup]],
                       uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float4 csum[52];
  threadgroup float4 sg_tot[kSimdGroups];

  const uint t0 = tgpos.x * 4, b = tgpos.y;
  const uint gb = p.board_offset + b;
  const size_t rstep = size_t(p.n_boards) * p.opp_stride;
  device const float* r = reach + (size_t(t0) * p.n_boards + b) * p.opp_stride;
  device const ushort* order = concat_order + size_t(gb) * p.concat_stride;
  device const ushort* seg = segments + gb * kSegCount;

  float4 s = 0.f;
  if (tid < 52) {
    const uint lo = seg[1 + tid], hi = seg[2 + tid];
    for (uint k = lo; k < hi; ++k) {
      const uint j = order[k];
      s += float4(r[j], r[rstep + j], r[2 * rstep + j], r[3 * rstep + j]);
    }
    csum[tid] = s;
  }
  const float4 sg_s = simd_sum(s);
  if (lane == 0) sg_tot[sg] = sg_s;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  const float4 total = 0.5f * (sg_tot[0] + sg_tot[1]);

  const float4 pay = float4(payoff[t0], payoff[t0 + 1], payoff[t0 + 2], payoff[t0 + 3]);
  device const TravLookup* lk = lookups + size_t(gb) * p.n_trav;
  const size_t ostep = size_t(p.n_boards) * p.trav_stride;
  device float* o = out + (size_t(t0) * p.n_boards + b) * p.trav_stride;
  for (uint i = tid; i < p.n_trav; i += kThreads) {
    const TravLookup L = lk[i];
    float4 v = 0.f;
    if (L.valid) {
      const short sh = same_hand[i];
      const float4 same = sh >= 0 ? float4(r[sh], r[rstep + sh], r[2 * rstep + sh], r[3 * rstep + sh]) : float4(0.f);
      v = pay * (total - csum[L.c1] - csum[L.c2] + same);
    }
    o[i] = v.x;
    o[ostep + i] = v.y;
    o[2 * ostep + i] = v.z;
    o[3 * ostep + i] = v.w;
  }
}
