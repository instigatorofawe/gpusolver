// Batched river terminal evaluation (see include/gpusolver/terminal_eval.hpp for the math).
//
// One threadgroup evaluates L terminals (L = 1, 2, 4 lanes) of one board:
//   reach  : [terminal][board][opp_stride]   opponent reach
//   out    : [terminal][board][trav_stride]  traverser counterfactual values
//   payoff : [terminal]
// Per-board static tables (built on the CPU once): concat order, segment starts, per-hand lookups.
// Rows and tables are decoupled by a per-row board index: row b of the batch uses table board
// board_index[board_offset + b]. With suit isomorphism, river rows are runouts while the tables only
// cover the unique boards (TreeLayout::river_board_index()); without it, pass the identity.
#include <metal_stdlib>
using namespace metal;

#ifndef GS_METAL_TRAV_LOOKUP  // shared with the other shaders; guarded for the runtime-compiled bundle
#define GS_METAL_TRAV_LOOKUP
struct TravLookup {  // must match gs::TravLookup (16 bytes)
  ushort g_lt, g_le, c1_lt, c1_le, c2_lt, c2_le;
  uchar c1, c2;
  ushort valid;
};
#endif  // GS_METAL_TRAV_LOOKUP

struct TerminalParams {
  uint n_trav;
  uint n_opp;
  uint trav_stride;    // floats between consecutive (terminal, board) output rows
  uint opp_stride;     // floats between consecutive (terminal, board) reach rows
  uint concat_stride;  // 3 * n_opp
  uint n_boards;
  uint n_terminals;
  uint board_offset;   // index of this batch's first row in board_index
  uint mode;           // benchmark ablation bits (0 = normal): 1 = skip per-hand outputs, 2 = skip reach gather
};

#ifndef GS_METAL_SEG_COUNT  // shared with the other shaders; guarded for the runtime-compiled bundle
#define GS_METAL_SEG_COUNT
constant constexpr uint kSegCount = 54;
#endif  // GS_METAL_SEG_COUNT

// ===========================================================================
// Kernels templated on lanes (terminals per threadgroup), any threadgroup size (multiple of 32,
// <= 1024), threadgroup memory sized by the host to the actual concat length.
//
// Scan: each simdgroup owns a contiguous section of the concat array and walks it in 32-wide strips,
// gathering reach straight from device memory and writing exclusive prefixes (lane-consecutive, so no
// bank conflicts). Section totals are scanned by one simdgroup and added back in a fix-up pass. Three
// barriers in total.
// ===========================================================================
#ifndef GS_METAL_LANE_T  // shared with the other shaders; guarded for the runtime-compiled bundle
#define GS_METAL_LANE_T
template <int L> struct LaneT { typedef vec<float, L> T; };
template <> struct LaneT<1> { typedef float T; };
#endif  // GS_METAL_LANE_T

template <int L> inline typename LaneT<L>::T gather_lanes(device const float* r, size_t step, uint j);
template <> inline float gather_lanes<1>(device const float* r, size_t, uint j) { return r[j]; }
template <> inline float2 gather_lanes<2>(device const float* r, size_t s, uint j) { return float2(r[j], r[s + j]); }
template <> inline float4 gather_lanes<4>(device const float* r, size_t s, uint j) {
  return float4(r[j], r[s + j], r[2 * s + j], r[3 * s + j]);
}

template <int L> inline void store_lanes(device float* o, size_t step, uint i, typename LaneT<L>::T v);
template <> inline void store_lanes<1>(device float* o, size_t, uint i, float v) { o[i] = v; }
template <> inline void store_lanes<2>(device float* o, size_t s, uint i, float2 v) { o[i] = v.x; o[s + i] = v.y; }
template <> inline void store_lanes<4>(device float* o, size_t s, uint i, float4 v) {
  o[i] = v.x; o[s + i] = v.y; o[2 * s + i] = v.z; o[3 * s + i] = v.w;
}

template <int L> inline typename LaneT<L>::T load_payoff(device const float* p, uint t0);
template <> inline float load_payoff<1>(device const float* p, uint t0) { return p[t0]; }
template <> inline float2 load_payoff<2>(device const float* p, uint t0) { return float2(p[t0], p[t0 + 1]); }
template <> inline float4 load_payoff<4>(device const float* p, uint t0) {
  return float4(p[t0], p[t0 + 1], p[t0 + 2], p[t0 + 3]);
}

#ifndef GS_METAL_MAX_SIMD_GROUPS  // shared with the other shaders; guarded for the runtime-compiled bundle
#define GS_METAL_MAX_SIMD_GROUPS
constant constexpr uint kMaxSimdGroups = 32;
#endif  // GS_METAL_MAX_SIMD_GROUPS

template <int L>
kernel void showdown_scan(device const float* reach [[buffer(0)]],
                             device float* out [[buffer(1)]],
                             device const float* payoff [[buffer(2)]],
                             device const ushort* concat_order [[buffer(3)]],
                             device const ushort* segments [[buffer(4)]],
                             device const TravLookup* lookups [[buffer(5)]],
                             constant TerminalParams& p [[buffer(6)]],
                             device const ushort* board_index [[buffer(8)]],
                             threadgroup typename LaneT<L>::T* P [[threadgroup(0)]],  // len + 1 entries
                             uint2 tgpos [[threadgroup_position_in_grid]],  // x = terminal group, y = board
                             uint tid [[thread_index_in_threadgroup]],
                             uint2 tg_size2 [[threads_per_threadgroup]],
                             uint lane [[thread_index_in_simdgroup]],
                             uint sg [[simdgroup_index_in_threadgroup]],
                             uint n_sg [[simdgroups_per_threadgroup]]) {
  typedef typename LaneT<L>::T V;
  const uint tg_size = tg_size2.x;
  threadgroup V off[kMaxSimdGroups + 1];
  threadgroup ushort seg[kSegCount];

  const uint t0 = tgpos.x * L, b = tgpos.y;
  const uint gb = board_index[p.board_offset + b];  // table board of this row
  const size_t rstep = size_t(p.n_boards) * p.opp_stride;
  device const float* r = reach + (size_t(t0) * p.n_boards + b) * p.opp_stride;
  device const ushort* order = concat_order + size_t(gb) * p.concat_stride;

  // len < n_sg * sec guaranteed, so position `len` (the grand total) lies inside some section.
  device const ushort* gseg = segments + gb * kSegCount;
  const uint len = gseg[kSegCount - 1];
  const uint sec = ((len + n_sg) / n_sg + 31) & ~31u;  // multiple of 32; len < n_sg * sec
  if (tid < kSegCount) seg[tid] = gseg[tid];

  // Fused gather + per-section exclusive scan (offsets between sections fixed up afterwards).
  const uint lo = sg * sec, hi = min(lo + sec, len + 1);
  V carry = V(0.f);
  for (uint base = lo; base < hi; base += 32) {
    const uint k = base + lane;
    const V x = (p.mode & 2) ? V(0.001f) : k < min(hi, len) ? gather_lanes<L>(r, rstep, order[k]) : V(0.f);
    const V incl = simd_prefix_inclusive_sum(x);
    if (k < hi) P[k] = carry + incl - x;
    carry += simd_broadcast(incl, 31);
  }
  if (lane == 0) off[sg] = carry;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0) {  // exclusive scan of section totals
    const V t = lane < n_sg ? off[lane] : V(0.f);
    const V e = simd_prefix_exclusive_sum(t);
    if (lane < n_sg) off[lane] = e;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  // Fix-up: add the section offset in place (lane-consecutive, conflict-free), so each lookup below is a
  // single threadgroup read.
  if (sg > 0) {
    const V o = off[sg];
    for (uint k = lo + lane; k < hi; k += 32) P[k] += o;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  auto val = [&](uint pos) -> V { return P[pos]; };
  if (p.mode & 1) {
    if (tid == 0) store_lanes<L>(out + (size_t(t0) * p.n_boards + b) * p.trav_stride, size_t(p.n_boards) * p.trav_stride, 0, val(len));
    return;
  }
  const V pay = load_payoff<L>(payoff, t0);
  const V total = val(len / 3);  // end of global segment = n_valid
  device const TravLookup* lk = lookups + size_t(gb) * p.n_trav;
  const size_t ostep = size_t(p.n_boards) * p.trav_stride;
  device float* o = out + (size_t(t0) * p.n_boards + b) * p.trav_stride;
  for (uint i = tid; i < p.n_trav; i += tg_size) {
    const TravLookup Lk = lk[i];
    V v = V(0.f);
    if (Lk.valid) {
      const V s1 = val(seg[1 + Lk.c1]), e1 = val(seg[2 + Lk.c1]);
      const V s2 = val(seg[1 + Lk.c2]), e2 = val(seg[2 + Lk.c2]);
      const V win = val(Lk.g_lt) - (val(Lk.c1_lt) - s1) - (val(Lk.c2_lt) - s2);
      const V lose = (total - val(Lk.g_le)) - (e1 - val(Lk.c1_le)) - (e2 - val(Lk.c2_le));
      v = pay * (win - lose);
    }
    store_lanes<L>(o, ostep, i, v);
  }
}

template <int L>
kernel void fold_scan(device const float* reach [[buffer(0)]],
                         device float* out [[buffer(1)]],
                         device const float* payoff [[buffer(2)]],
                         device const ushort* concat_order [[buffer(3)]],
                         device const ushort* segments [[buffer(4)]],
                         device const TravLookup* lookups [[buffer(5)]],
                         constant TerminalParams& p [[buffer(6)]],
                         device const short* same_hand [[buffer(7)]],
                         device const ushort* board_index [[buffer(8)]],
                         uint2 tgpos [[threadgroup_position_in_grid]],
                         uint tid [[thread_index_in_threadgroup]],
                         uint2 tg_size2 [[threads_per_threadgroup]],
                         uint lane [[thread_index_in_simdgroup]],
                         uint sg [[simdgroup_index_in_threadgroup]]) {
  typedef typename LaneT<L>::T V;
  const uint tg_size = tg_size2.x;
  threadgroup V csum[52];
  threadgroup V sg_tot[2];

  const uint t0 = tgpos.x * L, b = tgpos.y;
  const uint gb = board_index[p.board_offset + b];  // table board of this row
  const size_t rstep = size_t(p.n_boards) * p.opp_stride;
  device const float* r = reach + (size_t(t0) * p.n_boards + b) * p.opp_stride;
  device const ushort* order = concat_order + size_t(gb) * p.concat_stride;
  device const ushort* seg = segments + gb * kSegCount;

  V s = V(0.f);
  if (tid < 64) {  // first two simdgroups: one thread per card
    if (tid < 52) {
      const uint lo = seg[1 + tid], hi = seg[2 + tid];
      for (uint k = lo; k < hi; ++k) s += gather_lanes<L>(r, rstep, order[k]);
      csum[tid] = s;
    }
    const V sg_s = simd_sum(s);
    if (lane == 0) sg_tot[sg] = sg_s;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  const V total = 0.5f * (sg_tot[0] + sg_tot[1]);

  const V pay = load_payoff<L>(payoff, t0);
  device const TravLookup* lk = lookups + size_t(gb) * p.n_trav;
  const size_t ostep = size_t(p.n_boards) * p.trav_stride;
  device float* o = out + (size_t(t0) * p.n_boards + b) * p.trav_stride;
  for (uint i = tid; i < p.n_trav; i += tg_size) {
    const TravLookup Lk = lk[i];
    V v = V(0.f);
    if (Lk.valid) {
      const short sh = same_hand[i];
      const V same = sh >= 0 ? gather_lanes<L>(r, rstep, uint(sh)) : V(0.f);
      v = pay * (total - csum[Lk.c1] - csum[Lk.c2] + same);
    }
    store_lanes<L>(o, ostep, i, v);
  }
}

#define GS_INSTANTIATE(L)                                                                          \
  template [[host_name("showdown_scan_l" #L)]] kernel void showdown_scan<L>(                 \
      device const float*, device float*, device const float*, device const ushort*,               \
      device const ushort*, device const TravLookup*, constant TerminalParams&, device const ushort*, \
      threadgroup typename LaneT<L>::T*, uint2, uint, uint2, uint, uint, uint);                     \
  template [[host_name("fold_scan_l" #L)]] kernel void fold_scan<L>(                         \
      device const float*, device float*, device const float*, device const ushort*,               \
      device const ushort*, device const TravLookup*, constant TerminalParams&, device const short*, \
      device const ushort*, uint2, uint, uint2, uint, uint);
GS_INSTANTIATE(1)
GS_INSTANTIATE(2)
GS_INSTANTIATE(4)
