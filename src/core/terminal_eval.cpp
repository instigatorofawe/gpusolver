#include "gpusolver/terminal_eval.hpp"

#include "gpusolver/platform.hpp"

#include <omp/HandEvaluator.h>

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <stdexcept>

namespace gs {

namespace {

inline bool conflicts(const Hole& a, const Hole& b) { return (a.mask() & b.mask()) != 0; }

inline constexpr int kMaxConcat = 3 * kNumCombos;

}  // namespace

RiverTerminalIndex::RiverTerminalIndex(std::vector<Hole> trav, std::vector<Hole> opp,
                                       std::vector<std::array<Card, 5>> boards)
    : trav_(std::move(trav)), opp_(std::move(opp)), boards_(std::move(boards)) {
  const int nt = n_trav(), no = n_opp(), nb = n_boards();
  if (nt > kNumCombos || no > kNumCombos) throw std::invalid_argument("too many hands");
  concat_stride_ = 3 * no;
  trav_rank_.assign(size_t(nb) * nt, 0);
  opp_rank_.assign(size_t(nb) * no, 0);
  n_valid_opp_.assign(nb, 0);
  n_valid_trav_.assign(nb, 0);
  concat_order_.assign(size_t(nb) * concat_stride_, 0);
  seg_.assign(size_t(nb) * kSegCount, 0);
  lookup_.assign(size_t(nb) * nt, TravLookup{});
  trav_sorted_.assign(size_t(nb) * nt, 0);

  same_hand_.assign(nt, -1);
  for (int i = 0; i < nt; ++i)
    for (int j = 0; j < no; ++j)
      if (trav_[i].mask() == opp_[j].mask()) same_hand_[i] = int16_t(j);

  static const omp::HandEvaluator eval;
  std::vector<uint16_t> sorted_opp, sorted_rank;
  std::array<std::vector<uint16_t>, kNumCards> card_lists;   // opp indices, rank-ascending
  std::array<std::vector<uint16_t>, kNumCards> card_ranks;

  for (int b = 0; b < nb; ++b) {
    const auto& bc = boards_[b];
    omp::Hand bh = omp::Hand::empty();
    CardMask bm = 0;
    for (Card c : bc) {
      bh += omp::Hand(c);
      bm |= card_bit(c);
    }
    auto rank_of_hole = [&](const Hole& h) -> uint16_t {
      if (h.mask() & bm) return 0;
      return eval.evaluate(bh + omp::Hand(h.c1) + omp::Hand(h.c2));  // always >= 4096
    };
    uint16_t* tr = &trav_rank_[size_t(b) * nt];
    uint16_t* orank = &opp_rank_[size_t(b) * no];
    for (int i = 0; i < nt; ++i) tr[i] = rank_of_hole(trav_[i]);
    for (int j = 0; j < no; ++j) orank[j] = rank_of_hole(opp_[j]);

    // Global segment: valid opponent hands, rank ascending.
    sorted_opp.clear();
    for (int j = 0; j < no; ++j)
      if (orank[j]) sorted_opp.push_back(uint16_t(j));
    std::stable_sort(sorted_opp.begin(), sorted_opp.end(),
                     [&](uint16_t a, uint16_t c) { return orank[a] < orank[c]; });
    const int nv = int(sorted_opp.size());
    n_valid_opp_[b] = uint16_t(nv);
    sorted_rank.resize(nv);
    for (int k = 0; k < nv; ++k) sorted_rank[k] = orank[sorted_opp[k]];

    for (auto& l : card_lists) l.clear();
    for (auto& l : card_ranks) l.clear();
    for (uint16_t j : sorted_opp) {
      for (Card c : {opp_[j].c1, opp_[j].c2}) {
        card_lists[c].push_back(j);
        card_ranks[c].push_back(orank[j]);
      }
    }

    uint16_t* order = &concat_order_[size_t(b) * concat_stride_];
    uint16_t* seg = &seg_[size_t(b) * kSegCount];
    int pos = 0;
    seg[0] = 0;
    for (int k = 0; k < nv; ++k) order[pos++] = sorted_opp[k];
    for (int c = 0; c < kNumCards; ++c) {
      seg[1 + c] = uint16_t(pos);
      for (uint16_t j : card_lists[c]) order[pos++] = j;
    }
    seg[kSegCount - 1] = uint16_t(pos);
    assert(pos == 3 * nv);

    TravLookup* lk = &lookup_[size_t(b) * nt];
    uint16_t* ts = &trav_sorted_[size_t(b) * nt];
    int ntv = 0;
    for (int i = 0; i < nt; ++i) {
      TravLookup& L = lk[i];
      L.c1 = trav_[i].c1;
      L.c2 = trav_[i].c2;
      const uint16_t r = tr[i];
      if (!r) continue;  // valid = 0
      L.valid = 1;
      ts[ntv++] = uint16_t(i);
      auto lo = [](const std::vector<uint16_t>& v, uint16_t x) {
        return uint16_t(std::lower_bound(v.begin(), v.end(), x) - v.begin());
      };
      auto hi = [](const std::vector<uint16_t>& v, uint16_t x) {
        return uint16_t(std::upper_bound(v.begin(), v.end(), x) - v.begin());
      };
      L.g_lt = lo(sorted_rank, r);
      L.g_le = hi(sorted_rank, r);
      L.c1_lt = uint16_t(seg[1 + L.c1] + lo(card_ranks[L.c1], r));
      L.c1_le = uint16_t(seg[1 + L.c1] + hi(card_ranks[L.c1], r));
      L.c2_lt = uint16_t(seg[1 + L.c2] + lo(card_ranks[L.c2], r));
      L.c2_le = uint16_t(seg[1 + L.c2] + hi(card_ranks[L.c2], r));
    }
    std::stable_sort(ts, ts + ntv, [&](uint16_t a, uint16_t c) { return tr[a] < tr[c]; });
    n_valid_trav_[b] = uint16_t(ntv);
  }
}

// ---------------------------------------------------------------------------
// Reference kernels
// ---------------------------------------------------------------------------

void showdown_naive(const RiverTerminalIndex& ix, int b, const float* reach, float payoff, float* out) {
  const auto& T = ix.trav_holes();
  const auto& O = ix.opp_holes();
  for (int i = 0; i < ix.n_trav(); ++i) {
    const uint16_t ri = ix.trav_rank(b, i);
    double v = 0;
    if (ri) {
      for (int j = 0; j < ix.n_opp(); ++j) {
        const uint16_t rj = ix.opp_rank(b, j);
        if (!rj || conflicts(T[i], O[j])) continue;
        v += (ri > rj) ? reach[j] : (ri < rj) ? -double(reach[j]) : 0.0;
      }
    }
    out[i] = float(payoff * v);
  }
}

void fold_naive(const RiverTerminalIndex& ix, int b, const float* reach, float payoff, float* out) {
  const auto& T = ix.trav_holes();
  const auto& O = ix.opp_holes();
  for (int i = 0; i < ix.n_trav(); ++i) {
    double v = 0;
    if (ix.trav_rank(b, i)) {
      for (int j = 0; j < ix.n_opp(); ++j)
        if (ix.opp_rank(b, j) && !conflicts(T[i], O[j])) v += reach[j];
    }
    out[i] = float(payoff * v);
  }
}

// ---------------------------------------------------------------------------
// Sweep (f64 running sums with per-card bins)
// ---------------------------------------------------------------------------

void showdown_sweep_f64(const RiverTerminalIndex& ix, int b, const float* reach, float payoff, float* out) {
  const int nt = ix.n_trav(), nv = ix.n_valid_opp(b), ntv = ix.n_valid_trav(b);
  const uint16_t* opp_sorted = &ix.concat_order()[size_t(b) * ix.concat_stride()];  // global segment
  const uint16_t* ts = &ix.trav_sorted()[size_t(b) * nt];
  const auto& O = ix.opp_holes();
  const auto& T = ix.trav_holes();
  std::fill(out, out + nt, 0.f);

  std::array<double, kNumCards> bins{};
  double sum = 0;
  int j = 0;
  for (int k = 0; k < ntv; ++k) {  // wins: ascending
    const int i = ts[k];
    const uint16_t r = ix.trav_rank(b, i);
    while (j < nv && ix.opp_rank(b, opp_sorted[j]) < r) {
      const int o = opp_sorted[j++];
      const double p = reach[o];
      if (p != 0) {
        sum += p;
        bins[O[o].c1] += p;
        bins[O[o].c2] += p;
      }
    }
    out[i] = float(payoff * (sum - bins[T[i].c1] - bins[T[i].c2]));
  }
  bins.fill(0);
  sum = 0;
  j = nv - 1;
  for (int k = ntv - 1; k >= 0; --k) {  // losses: descending
    const int i = ts[k];
    const uint16_t r = ix.trav_rank(b, i);
    while (j >= 0 && ix.opp_rank(b, opp_sorted[j]) > r) {
      const int o = opp_sorted[j--];
      const double p = reach[o];
      if (p != 0) {
        sum += p;
        bins[O[o].c1] += p;
        bins[O[o].c2] += p;
      }
    }
    out[i] -= float(payoff * (sum - bins[T[i].c1] - bins[T[i].c2]));
  }
}

void fold_bins_f64(const RiverTerminalIndex& ix, int b, const float* reach, float payoff, float* out) {
  const int nt = ix.n_trav(), nv = ix.n_valid_opp(b);
  const uint16_t* opp_sorted = &ix.concat_order()[size_t(b) * ix.concat_stride()];
  const auto& O = ix.opp_holes();
  const auto& T = ix.trav_holes();
  const auto& same = ix.same_hand();
  std::array<double, kNumCards> bins{};
  double sum = 0;
  for (int k = 0; k < nv; ++k) {
    const int o = opp_sorted[k];
    const double p = reach[o];
    if (p != 0) {
      sum += p;
      bins[O[o].c1] += p;
      bins[O[o].c2] += p;
    }
  }
  for (int i = 0; i < nt; ++i) {
    if (!ix.trav_rank(b, i)) {
      out[i] = 0.f;
      continue;
    }
    const double s = same[i] >= 0 ? reach[same[i]] : 0.0;
    out[i] = float(payoff * (sum - bins[T[i].c1] - bins[T[i].c2] + s));
  }
}

// ---------------------------------------------------------------------------
// Prefix-scan formulation
// ---------------------------------------------------------------------------
//
// W = 1: one terminal per pass, scalar gathers straight from the reach row.
//
// W = 4Q (4, 8, 16): Q NEON quads of lanes, one terminal per lane, in three phases:
//   1. interleave: transpose the W reach rows into R[j] = {reach[0][j], ..., reach[W-1][j]} (4x4 register
//      transposes, sequential loads), plus a zero entry R[n_opp] for "no same hand";
//   2. scan / card sums over the board's concat order, one W-lane vector load per entry;
//   3. outputs for 4 traverser hands at a time, transposed back in registers so that every row gets one
//      contiguous 4-float store.
// Phase 1 reads every reach row completely before anything is written, so the kernels may run in place
// (out[w] == reach[w]), including folds.

namespace {

using V4 = float __attribute__((ext_vector_type(4)));
using U4 = uint32_t __attribute__((ext_vector_type(4)));
typedef float V4u __attribute__((ext_vector_type(4), aligned(4)));  // unaligned 4-float access

inline V4 load4u(const float* p) { return *reinterpret_cast<const V4u*>(p); }
inline void store4u(float* p, V4 v) { *reinterpret_cast<V4u*>(p) = v; }

// In-register 4x4 transpose (trn1/trn2 + zip1/zip2 on NEON).
inline void transpose4(V4& a, V4& b, V4& c, V4& d) {
  const V4 t0 = __builtin_shufflevector(a, b, 0, 4, 2, 6);
  const V4 t1 = __builtin_shufflevector(a, b, 1, 5, 3, 7);
  const V4 t2 = __builtin_shufflevector(c, d, 0, 4, 2, 6);
  const V4 t3 = __builtin_shufflevector(c, d, 1, 5, 3, 7);
  a = __builtin_shufflevector(t0, t2, 0, 1, 4, 5);
  b = __builtin_shufflevector(t1, t3, 0, 1, 4, 5);
  c = __builtin_shufflevector(t0, t2, 2, 3, 6, 7);
  d = __builtin_shufflevector(t1, t3, 2, 3, 6, 7);
}

// W = 4Q lanes as Q quads (loops over g have constant trip counts and unroll).
template <int Q>
struct Lane {
  V4 q[Q];
};

template <int Q>
inline Lane<Q> zero_lane() {
  Lane<Q> r;
  for (int g = 0; g < Q; ++g) r.q[g] = V4(0.f);
  return r;
}

template <int Q>
inline Lane<Q> load_payoff(const float* payoff) {
  Lane<Q> r;
  for (int g = 0; g < Q; ++g) r.q[g] = load4u(payoff + 4 * g);
  return r;
}

// Lane-interleaved arrays are stored as Q planes of V4 ("SoA by quad"): plane g holds lanes 4g..4g+3 of
// every entry, so an entry of plane g is one `ldr q, [plane, idx, lsl #4]` with no address arithmetic.
template <int Q>
struct Planes {
  V4* p[Q];
  Planes(V4* base, int stride) {
    for (int g = 0; g < Q; ++g) p[g] = base + size_t(g) * size_t(stride);
  }
};

// Plane stride (in V4) for n entries: a multiple of 4 V4 (64 bytes), odd in cache lines so that planes do not
// alias the same L1 sets.
constexpr int plane_stride(int n) { return ((n + 3) & ~3) | 4; }

// R.p[g][j] = lanes 4g..4g+3 of opponent hand j for j < n; R.p[g][n] = 0.
template <int Q>
void interleave(const float* const* reach, int n, const Planes<Q>& R) {
  int j = 0;
  for (; j + 4 <= n; j += 4) {
    for (int g = 0; g < Q; ++g) {
      V4 a = load4u(reach[4 * g] + j), b = load4u(reach[4 * g + 1] + j);
      V4 c = load4u(reach[4 * g + 2] + j), d = load4u(reach[4 * g + 3] + j);
      transpose4(a, b, c, d);
      V4* r = R.p[g] + j;
      r[0] = a;
      r[1] = b;
      r[2] = c;
      r[3] = d;
    }
  }
  for (; j < n; ++j)
    for (int g = 0; g < Q; ++g)
      R.p[g][j] = V4{reach[4 * g][j], reach[4 * g + 1][j], reach[4 * g + 2][j], reach[4 * g + 3][j]};
  for (int g = 0; g < Q; ++g) R.p[g][n] = V4(0.f);
}

// Writes x[0..3] (traverser hands i..i+3) to the W output rows, one 4-float store per row.
template <int Q>
inline void store_block(float* const* out, int i, Lane<Q> (&x)[4]) {
  for (int g = 0; g < Q; ++g) {
    V4 a = x[0].q[g], b = x[1].q[g], c = x[2].q[g], d = x[3].q[g];
    transpose4(a, b, c, d);
    store4u(out[4 * g] + i, a);
    store4u(out[4 * g + 1] + i, b);
    store4u(out[4 * g + 2] + i, c);
    store4u(out[4 * g + 3] + i, d);
  }
}

template <int Q>
inline void store_one(float* const* out, int i, const Lane<Q>& x) {
  for (int g = 0; g < Q; ++g)
    for (int l = 0; l < 4; ++l) out[4 * g + l][i] = x.q[g][l];
}

// A TravLookup read as two 64-bit words, fields extracted with shifts: one load instead of eight (the
// output loops are load-bound).
struct LookupFields {
  uint64_t lo, hi;
  explicit LookupFields(const TravLookup& L) {
    std::memcpy(&lo, &L, 8);
    std::memcpy(&hi, reinterpret_cast<const char*>(&L) + 8, 8);
  }
  uint32_t g_lt() const { return uint32_t(lo) & 0xFFFF; }
  uint32_t g_le() const { return uint32_t(lo >> 16) & 0xFFFF; }
  uint32_t c1_lt() const { return uint32_t(lo >> 32) & 0xFFFF; }
  uint32_t c1_le() const { return uint32_t(lo >> 48); }
  uint32_t c2_lt() const { return uint32_t(hi) & 0xFFFF; }
  uint32_t c2_le() const { return uint32_t(hi >> 16) & 0xFFFF; }
  uint32_t c1() const { return uint32_t(hi >> 32) & 0xFF; }
  uint32_t c2() const { return uint32_t(hi >> 40) & 0xFF; }
  uint32_t valid() const { return uint32_t(hi >> 48); }
};
static_assert(offsetof(TravLookup, c1_le) == 6 && offsetof(TravLookup, c2_lt) == 8 && offsetof(TravLookup, c1) == 12 &&
              offsetof(TravLookup, valid) == 14);
static_assert(std::endian::native == std::endian::little);

template <int Q>
inline Lane<Q> masked_scale(const Lane<Q>& x, const Lane<Q>& pay, uint16_t valid) {
  const U4 m = U4(0u - uint32_t(valid != 0));
  Lane<Q> r;
  for (int g = 0; g < Q; ++g) r.q[g] = V4(U4(x.q[g] * pay.q[g]) & m);
  return r;
}

// Per-thread scratch, sized for the largest W (16 lanes = 4 quads); planes are packed with runtime strides.
inline constexpr int kMaxQuads = 4;
struct alignas(platform::PlatformTraits::kVectorAlign) ScanScratch {
  V4 R[plane_stride(kNumCombos + 1) * kMaxQuads];
  V4 P[plane_stride(kMaxConcat + 1) * kMaxQuads];
  V4 A[plane_stride(kNumCards) * kMaxQuads];
  V4 B[plane_stride(kNumCards) * kMaxQuads];  // raked showdowns: per-card opponent reach - total / 2
};
ScanScratch& scan_scratch() {
  thread_local static ScanScratch s;
  return s;
}

// Raked = true (raked showdowns): out = payoff * (win - lose) + rake * (compatible opponent reach), the
// second term from per-card sums of the same prefix array: total - csum[c1] - csum[c2] + reach[same hand].
template <int Q, bool Raked>
void showdown_lanes(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
                    const float* rake, float* const* out) {
  ScanScratch& S = scan_scratch();
  const int nt = ix.n_trav(), no = ix.n_opp(), nv = ix.n_valid_opp(b);
  const uint16_t* order = &ix.concat_order()[size_t(b) * ix.concat_stride()];
  const uint16_t* seg = &ix.segments()[size_t(b) * kSegCount];
  const TravLookup* lk = &ix.lookups()[size_t(b) * nt];
  const int len = seg[kSegCount - 1];
  const Planes<Q> R(S.R, plane_stride(no + 1)), P(S.P, plane_stride(len + 1)), A(S.A, plane_stride(kNumCards));

  interleave<Q>(reach, no, R);

  // Exclusive prefix over the concat order. Two accumulators (even / odd entries) halve the loop-carried
  // add latency, which otherwise bounds this loop: P[k] = a + c.
  Lane<Q> a = zero_lane<Q>(), c = zero_lane<Q>();
  int k = 0;
  for (; k + 2 <= len; k += 2) {
    const int j0 = order[k], j1 = order[k + 1];
    for (int g = 0; g < Q; ++g) {
      P.p[g][k] = a.q[g] + c.q[g];
      a.q[g] += R.p[g][j0];
      P.p[g][k + 1] = a.q[g] + c.q[g];
      c.q[g] += R.p[g][j1];
    }
  }
  for (; k <= len; ++k) {
    for (int g = 0; g < Q; ++g) P.p[g][k] = a.q[g] + c.q[g];
    if (k < len)
      for (int g = 0; g < Q; ++g) a.q[g] += R.p[g][order[k]];
  }

  // win - lose = P[g_lt] + P[g_le] - total - sum_c (P[c_lt] + P[c_le]) + sum_c (P[s_c] + P[e_c]) over the
  // hand's two cards c; A[c] = P[s_c] + P[e_c] - total / 2.
  for (int g = 0; g < Q; ++g) {
    const V4 half_total = 0.5f * P.p[g][nv];
    for (int cc = 0; cc < kNumCards; ++cc) A.p[g][cc] = P.p[g][seg[1 + cc]] + P.p[g][seg[2 + cc]] - half_total;
  }
  [[maybe_unused]] const int16_t* same = ix.same_hand().data();
  [[maybe_unused]] const Planes<Q> B(S.B, plane_stride(kNumCards));
  if constexpr (Raked) {
    for (int g = 0; g < Q; ++g) {
      const V4 half_total = 0.5f * P.p[g][nv];
      for (int cc = 0; cc < kNumCards; ++cc)
        B.p[g][cc] = (P.p[g][seg[2 + cc]] - P.p[g][seg[1 + cc]]) - half_total;
    }
  }

  const Lane<Q> pay = load_payoff<Q>(payoff);
  [[maybe_unused]] const Lane<Q> rk = Raked ? load_payoff<Q>(rake) : zero_lane<Q>();
  auto hand = [&](int i) {
    const LookupFields L(lk[i]);
    Lane<Q> x;
    for (int g = 0; g < Q; ++g) {
      const V4* Pg = P.p[g];
      x.q[g] = (Pg[L.g_lt()] + Pg[L.g_le()]) - (Pg[L.c1_lt()] + Pg[L.c1_le()]) - (Pg[L.c2_lt()] + Pg[L.c2_le()]) +
               (A.p[g][L.c1()] + A.p[g][L.c2()]);
    }
    if constexpr (Raked) {
      const int sh = same[i] >= 0 ? same[i] : no;  // R[no] is zero
      const U4 m = U4(0u - uint32_t(L.valid() != 0));
      Lane<Q> r;
      for (int g = 0; g < Q; ++g) {
        const V4 total = R.p[g][sh] - (B.p[g][L.c1()] + B.p[g][L.c2()]);
        r.q[g] = V4(U4(x.q[g] * pay.q[g] + total * rk.q[g]) & m);
      }
      return r;
    } else {
      return masked_scale<Q>(x, pay, L.valid());
    }
  };
  int i = 0;
  for (; i + 4 <= nt; i += 4) {
    Lane<Q> x[4] = {hand(i), hand(i + 1), hand(i + 2), hand(i + 3)};
    store_block<Q>(out, i, x);
  }
  for (; i < nt; ++i) store_one<Q>(out, i, hand(i));
}

template <int Q>
void fold_lanes(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
                float* const* out) {
  ScanScratch& S = scan_scratch();
  const int nt = ix.n_trav(), no = ix.n_opp();
  const uint16_t* order = &ix.concat_order()[size_t(b) * ix.concat_stride()];
  const uint16_t* seg = &ix.segments()[size_t(b) * kSegCount];
  const TravLookup* lk = &ix.lookups()[size_t(b) * nt];
  const int16_t* same = ix.same_hand().data();
  const Planes<Q> R(S.R, plane_stride(no + 1)), A(S.A, plane_stride(kNumCards));

  interleave<Q>(reach, no, R);

  // Per-card opponent reach; each valid opponent hand is in exactly two card lists. Two accumulators per
  // card halve the add-latency chain.
  Lane<Q> total2 = zero_lane<Q>();
  for (int cc = 0; cc < kNumCards; ++cc) {
    Lane<Q> s0 = zero_lane<Q>(), s1 = zero_lane<Q>();
    int k = seg[1 + cc];
    const int e = seg[2 + cc];
    for (; k + 2 <= e; k += 2) {
      const int j0 = order[k], j1 = order[k + 1];
      for (int g = 0; g < Q; ++g) {
        s0.q[g] += R.p[g][j0];
        s1.q[g] += R.p[g][j1];
      }
    }
    if (k < e)
      for (int g = 0; g < Q; ++g) s0.q[g] += R.p[g][order[k]];
    for (int g = 0; g < Q; ++g) {
      const V4 cs = s0.q[g] + s1.q[g];
      A.p[g][cc] = cs;
      total2.q[g] += cs;
    }
  }

  // value = total - csum[c1] - csum[c2] + reach[same hand]  (A[c] = csum[c] - total / 2)
  for (int g = 0; g < Q; ++g) {
    const V4 quarter = 0.25f * total2.q[g];
    for (int cc = 0; cc < kNumCards; ++cc) A.p[g][cc] -= quarter;
  }

  const Lane<Q> pay = load_payoff<Q>(payoff);
  auto hand = [&](int i) {
    const LookupFields L(lk[i]);
    const int sh = same[i] >= 0 ? same[i] : no;  // R[no] is zero
    Lane<Q> x;
    for (int g = 0; g < Q; ++g) x.q[g] = R.p[g][sh] - (A.p[g][L.c1()] + A.p[g][L.c2()]);
    return masked_scale<Q>(x, pay, L.valid());
  };
  int i = 0;
  for (; i + 4 <= nt; i += 4) {
    Lane<Q> x[4] = {hand(i), hand(i + 1), hand(i + 2), hand(i + 3)};
    store_block<Q>(out, i, x);
  }
  for (; i < nt; ++i) store_one<Q>(out, i, hand(i));
}

// Raked (rake != 0): adds rake * (compatible opponent reach); the same-hand reach is staged first, so out may
// alias reach as in the unraked kernel.
void showdown_scan1(const RiverTerminalIndex& ix, int b, const float* reach, float payoff, float* out,
                    float rake = 0.f) {
  thread_local static float P[kMaxConcat + 1];  // exclusive prefix over concat order
  const int nt = ix.n_trav(), nv = ix.n_valid_opp(b);
  const uint16_t* order = &ix.concat_order()[size_t(b) * ix.concat_stride()];
  const uint16_t* seg = &ix.segments()[size_t(b) * kSegCount];
  const TravLookup* lk = &ix.lookups()[size_t(b) * nt];
  const int len = seg[kSegCount - 1];
  float acc = 0;
  for (int k = 0; k < len; ++k) {
    P[k] = acc;
    acc += reach[order[k]];
  }
  P[len] = acc;
  const float total = P[nv];
  if (rake != 0.f) {
    thread_local static float sv[kNumCombos];
    const auto& same = ix.same_hand();
    for (int i = 0; i < nt; ++i) sv[i] = same[i] >= 0 ? reach[same[i]] : 0.f;
    for (int i = 0; i < nt; ++i) {
      const TravLookup L = lk[i];
      float v = 0;
      if (L.valid) {
        const int s1 = seg[1 + L.c1], e1 = seg[2 + L.c1];
        const int s2 = seg[1 + L.c2], e2 = seg[2 + L.c2];
        const float win = P[L.g_lt] - (P[L.c1_lt] - P[s1]) - (P[L.c2_lt] - P[s2]);
        const float lose = (total - P[L.g_le]) - (P[e1] - P[L.c1_le]) - (P[e2] - P[L.c2_le]);
        const float all = total - (P[e1] - P[s1]) - (P[e2] - P[s2]) + sv[i];
        v = payoff * (win - lose) + rake * all;
      }
      out[i] = v;
    }
    return;
  }
  for (int i = 0; i < nt; ++i) {
    const TravLookup L = lk[i];
    float v = 0;
    if (L.valid) {
      const int s1 = seg[1 + L.c1], e1 = seg[2 + L.c1];
      const int s2 = seg[1 + L.c2], e2 = seg[2 + L.c2];
      const float win = P[L.g_lt] - (P[L.c1_lt] - P[s1]) - (P[L.c2_lt] - P[s2]);
      const float lose = (total - P[L.g_le]) - (P[e1] - P[L.c1_le]) - (P[e2] - P[L.c2_le]);
      v = payoff * (win - lose);
    }
    out[i] = v;
  }
}

void fold_scan1(const RiverTerminalIndex& ix, int b, const float* reach, float payoff, float* out) {
  std::array<float, kNumCards> csum;
  const int nt = ix.n_trav();
  const uint16_t* order = &ix.concat_order()[size_t(b) * ix.concat_stride()];
  const uint16_t* seg = &ix.segments()[size_t(b) * kSegCount];
  const TravLookup* lk = &ix.lookups()[size_t(b) * nt];
  const auto& same = ix.same_hand();
  float total2 = 0;
  for (int c = 0; c < kNumCards; ++c) {
    float s = 0;
    for (int k = seg[1 + c]; k < seg[2 + c]; ++k) s += reach[order[k]];
    csum[c] = s;
    total2 += s;
  }
  const float total = 0.5f * total2;
  // Read reach[same[i]] for every hand before writing, so out may alias reach.
  thread_local static float sv[kNumCombos];
  for (int i = 0; i < nt; ++i) sv[i] = same[i] >= 0 ? reach[same[i]] : 0.f;
  for (int i = 0; i < nt; ++i) {
    const TravLookup L = lk[i];
    out[i] = L.valid ? payoff * (total - csum[L.c1] - csum[L.c2] + sv[i]) : 0.f;
  }
}

}  // namespace

template <int W>
void showdown_scan(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
                   float* const* out) {
  if constexpr (W == 1) showdown_scan1(ix, b, reach[0], payoff[0], out[0]);
  else showdown_lanes<W / 4, false>(ix, b, reach, payoff, nullptr, out);
}

template <int W>
void showdown_scan_raked(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
                         const float* rake, float* const* out) {
  if constexpr (W == 1) showdown_scan1(ix, b, reach[0], payoff[0], out[0], rake[0]);
  else showdown_lanes<W / 4, true>(ix, b, reach, payoff, rake, out);
}

template <int W>
void fold_scan(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
               float* const* out) {
  if constexpr (W == 1) fold_scan1(ix, b, reach[0], payoff[0], out[0]);
  else fold_lanes<W / 4>(ix, b, reach, payoff, out);
}

#define GS_INSTANTIATE_SCAN(W)                                                                              \
  template void showdown_scan<W>(const RiverTerminalIndex&, int, const float* const*, const float*,       \
                                 float* const*);                                                          \
  template void fold_scan<W>(const RiverTerminalIndex&, int, const float* const*, const float*, float* const*); \
  template void showdown_scan_raked<W>(const RiverTerminalIndex&, int, const float* const*, const float*,     \
                                       const float*, float* const*);
GS_INSTANTIATE_SCAN(1)
GS_INSTANTIATE_SCAN(4)
GS_INSTANTIATE_SCAN(8)
GS_INSTANTIATE_SCAN(16)
#undef GS_INSTANTIATE_SCAN

}  // namespace gs
