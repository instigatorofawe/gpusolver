#include "gpusolver/terminal_eval.hpp"

#include "gpusolver/platform.hpp"
#include "simd.hpp"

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

void RiverTerminalIndex::compact(const std::vector<std::vector<uint16_t>>& trav,
                                 const std::vector<std::vector<uint16_t>>& opp,
                                 const std::vector<std::vector<uint16_t>>& slot_of_opp) {
  const size_t nt = trav_.size(), nb = boards_.size();
  if (compacted() || trav.size() != nb || opp.size() != nb || slot_of_opp.size() != nb)
    throw std::invalid_argument("RiverTerminalIndex::compact: bad hand lists");
  std::vector<int16_t> same(nb * nt, -1);
  row_trav_.resize(nb);
  row_opp_.resize(nb);
  for (size_t b = 0; b < nb; ++b) {
    if (trav[b].size() > nt || opp[b].size() > opp_.size())
      throw std::invalid_argument("RiverTerminalIndex::compact: too many hands");
    row_trav_[b] = int(trav[b].size());
    row_opp_[b] = int(opp[b].size());
    const std::vector<uint16_t>& slot = slot_of_opp[b];
    uint16_t* order = &concat_order_[b * size_t(concat_stride_)];
    for (int k = 0; k < seg_[b * kSegCount + kSegCount - 1]; ++k) order[k] = slot[order[k]];
    // The hands of a list ascend, so moving their records down in place never overwrites one still to be
    // read.
    TravLookup* lk = &lookup_[b * nt];
    for (size_t i = 0; i < trav[b].size(); ++i) {
      const uint16_t h = trav[b][i];
      if (h == kNoHand) {
        lk[i] = TravLookup{};
        continue;
      }
      const int16_t sj = same_hand_[h];
      same[b * nt + i] = sj >= 0 && lk[h].valid ? int16_t(slot[size_t(sj)]) : int16_t(-1);
      lk[i] = lk[h];
    }
  }
  board_same_ = std::move(same);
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
// W = 4, 8, 16 terminals ("lanes", one terminal per lane), held in W / V vectors of V floats (V = the SIMD
// width, docs/design/mp_p2b.md: 4 on NEON / SSE, up to min(W, 16) on AVX-512), in three phases:
//   1. interleave: transpose the W reach rows into R[j] = {reach[0][j], ..., reach[W-1][j]} (4x4 register
//      transposes, sequential loads), plus a zero entry R[n_opp] for "no same hand";
//   2. scan / card sums over the board's concat order, one W-lane load per entry;
//   3. outputs for 4 traverser hands at a time, transposed back in registers so that every row gets one
//      contiguous 4-float store.
// Every lane does the same operations in the same order whatever V and W are, so a terminal's values do not
// depend on the width or on which terminals share its call.
// Phase 1 reads every reach row completely before anything is written, so the kernels may run in place
// (out[w] == reach[w]), including folds.

namespace {

using simd::VF;
using simd::VU;
using V4 = VF<4>;

// W lanes as N = W / V vectors of V floats (loops over n have constant trip counts and unroll).
template <int W, int V>
struct Lane {
  static constexpr int N = W / V;
  static_assert(V == 4 || V == 8 || V == 16);
  static_assert(W % V == 0);
  VF<V> v[N];
};

template <int W, int V>
inline Lane<W, V> zero_lane() {
  Lane<W, V> r;
  for (int n = 0; n < Lane<W, V>::N; ++n) r.v[n] = VF<V>(0.f);
  return r;
}

template <int W, int V>
inline Lane<W, V> load_payoff(const float* payoff) {
  Lane<W, V> r;
  for (int n = 0; n < Lane<W, V>::N; ++n) r.v[n] = simd::load<V>(payoff + V * n);
  return r;
}

// Lane-interleaved arrays are stored as N planes of V-float entries ("SoA by vector"): plane n holds lanes
// nV..nV+V-1 of every entry, so an entry of plane n is one full-width load at plane + idx * 4V bytes with no
// further address arithmetic. (V = W: a single plane, plain AoS.)
template <int W, int V>
struct Planes {
  VF<V>* p[W / V];
  Planes(float* base, int stride) {
    for (int n = 0; n < W / V; ++n) p[n] = reinterpret_cast<VF<V>*>(base + size_t(n) * size_t(stride) * V);
  }
};

// Plane stride (in V-float entries) for n entries: a multiple of 64 bytes, odd in cache lines so that planes
// do not alias the same L1 sets. (V = 4: ((n + 3) & ~3) | 4, as before P2b.)
template <int V>
constexpr int plane_stride(int n) {
  constexpr int kPerLine = 64 / (4 * V);  // entries per 64-byte line
  return (((n + kPerLine - 1) / kPerLine) | 1) * kPerLine;
}

// Floats needed by N = 16 / V planes of n entries, for any V (scratch sizing; 16 lanes at most).
constexpr size_t plane_floats(int n) {
  size_t m = 0;
  for (size_t f : {size_t(4) * plane_stride<4>(n) * 4, size_t(2) * plane_stride<8>(n) * 8,
                   size_t(1) * plane_stride<16>(n) * 16})
    m = f > m ? f : m;
  return m;
}

inline void store4u(float* p, V4 v) { simd::store<4>(p, v); }

// R.p[.][j] = lanes of opponent hand j for j < n; R.p[.][n] = 0.
template <int W, int V>
void interleave(const float* const* reach, int n, const Planes<W, V>& R) {
  constexpr int kQ = V / 4;  // quads per vector
  int j = 0;
  for (; j + 4 <= n; j += 4) {
    for (int g = 0; g < W / 4; ++g) {
      V4 a = simd::load<4>(reach[4 * g] + j), b = simd::load<4>(reach[4 * g + 1] + j);
      V4 c = simd::load<4>(reach[4 * g + 2] + j), d = simd::load<4>(reach[4 * g + 3] + j);
      simd::transpose4(a, b, c, d);
      float* r = reinterpret_cast<float*>(R.p[g / kQ] + j) + 4 * (g % kQ);
      store4u(r, a);
      store4u(r + V, b);
      store4u(r + 2 * V, c);
      store4u(r + 3 * V, d);
    }
  }
  for (; j < n; ++j)
    for (int g = 0; g < W / 4; ++g)
      store4u(reinterpret_cast<float*>(R.p[g / kQ] + j) + 4 * (g % kQ),
              V4{reach[4 * g][j], reach[4 * g + 1][j], reach[4 * g + 2][j], reach[4 * g + 3][j]});
  for (int m = 0; m < W / V; ++m) R.p[m][n] = VF<V>(0.f);
}

// Writes x[0..3] (traverser hands i..i+3) to the W output rows, one 4-float store per row.
template <int W, int V>
inline void store_block(float* const* out, int i, const Lane<W, V> (&x)[4]) {
  constexpr int kQ = V / 4;
  simd::for_each_index<W / 4>([&]<int G>() {
    V4 a = simd::quad<G % kQ>(x[0].v[G / kQ]), b = simd::quad<G % kQ>(x[1].v[G / kQ]);
    V4 c = simd::quad<G % kQ>(x[2].v[G / kQ]), d = simd::quad<G % kQ>(x[3].v[G / kQ]);
    simd::transpose4(a, b, c, d);
    store4u(out[4 * G] + i, a);
    store4u(out[4 * G + 1] + i, b);
    store4u(out[4 * G + 2] + i, c);
    store4u(out[4 * G + 3] + i, d);
  });
}

template <int W, int V>
inline void store_one(float* const* out, int i, const Lane<W, V>& x) {
  for (int l = 0; l < W; ++l) out[l][i] = x.v[l / V][l % V];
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

template <int W, int V>
inline Lane<W, V> masked_scale(const Lane<W, V>& x, const Lane<W, V>& pay, uint16_t valid) {
  const VU<V> m = VU<V>(0u - uint32_t(valid != 0));
  Lane<W, V> r;
  for (int n = 0; n < Lane<W, V>::N; ++n) r.v[n] = VF<V>(VU<V>(x.v[n] * pay.v[n]) & m);
  return r;
}

// Per-thread scratch, sized for the largest W (16 lanes) at any V; planes are packed with runtime strides.
struct alignas(platform::PlatformTraits::kVectorAlign) ScanScratch {
  float R[plane_floats(kNumCombos + 1)];
  float P[plane_floats(kMaxConcat + 1)];
  float A[plane_floats(kNumCards)];
  float B[plane_floats(kNumCards)];  // raked showdowns: per-card opponent reach - total / 2
};
ScanScratch& scan_scratch() {
  thread_local static ScanScratch s;
  return s;
}

// Raked = true (raked showdowns): out = payoff * (win - lose) + rake * (compatible opponent reach), the
// second term from per-card sums of the same prefix array: total - csum[c1] - csum[c2] + reach[same hand].
template <int W, int V, bool Raked>
void showdown_lanes(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
                    const float* rake, float* const* out) {
  constexpr int N = Lane<W, V>::N;
  using Vec = VF<V>;
  ScanScratch& S = scan_scratch();
  const int nt = ix.row_trav(b), no = ix.row_opp(b), nv = ix.n_valid_opp(b);
  const uint16_t* order = &ix.concat_order()[size_t(b) * ix.concat_stride()];
  const uint16_t* seg = &ix.segments()[size_t(b) * kSegCount];
  const TravLookup* lk = &ix.lookups()[size_t(b) * size_t(ix.n_trav())];
  const int len = seg[kSegCount - 1];
  const Planes<W, V> R(S.R, plane_stride<V>(no + 1)), P(S.P, plane_stride<V>(len + 1)),
      A(S.A, plane_stride<V>(kNumCards));

  interleave<W, V>(reach, no, R);

  // Exclusive prefix over the concat order. Two accumulators (even / odd entries) halve the loop-carried
  // add latency, which otherwise bounds this loop: P[k] = a + c.
  Lane<W, V> a = zero_lane<W, V>(), c = zero_lane<W, V>();
  int k = 0;
  for (; k + 2 <= len; k += 2) {
    const int j0 = order[k], j1 = order[k + 1];
    for (int n = 0; n < N; ++n) {
      P.p[n][k] = a.v[n] + c.v[n];
      a.v[n] += R.p[n][j0];
      P.p[n][k + 1] = a.v[n] + c.v[n];
      c.v[n] += R.p[n][j1];
    }
  }
  for (; k <= len; ++k) {
    for (int n = 0; n < N; ++n) P.p[n][k] = a.v[n] + c.v[n];
    if (k < len)
      for (int n = 0; n < N; ++n) a.v[n] += R.p[n][order[k]];
  }

  // win - lose = P[g_lt] + P[g_le] - total - sum_c (P[c_lt] + P[c_le]) + sum_c (P[s_c] + P[e_c]) over the
  // hand's two cards c; A[c] = P[s_c] + P[e_c] - total / 2.
  for (int n = 0; n < N; ++n) {
    const Vec half_total = 0.5f * P.p[n][nv];
    for (int cc = 0; cc < kNumCards; ++cc) A.p[n][cc] = P.p[n][seg[1 + cc]] + P.p[n][seg[2 + cc]] - half_total;
  }
  [[maybe_unused]] const int16_t* same = ix.row_same(b);
  [[maybe_unused]] const Planes<W, V> B(S.B, plane_stride<V>(kNumCards));
  if constexpr (Raked) {
    for (int n = 0; n < N; ++n) {
      const Vec half_total = 0.5f * P.p[n][nv];
      for (int cc = 0; cc < kNumCards; ++cc)
        B.p[n][cc] = (P.p[n][seg[2 + cc]] - P.p[n][seg[1 + cc]]) - half_total;
    }
  }

  const Lane<W, V> pay = load_payoff<W, V>(payoff);
  [[maybe_unused]] const Lane<W, V> rk = Raked ? load_payoff<W, V>(rake) : zero_lane<W, V>();
  auto hand = [&](int i) {
    const LookupFields L(lk[i]);
    Lane<W, V> x;
    for (int n = 0; n < N; ++n) {
      const Vec* Pn = P.p[n];
      x.v[n] = (Pn[L.g_lt()] + Pn[L.g_le()]) - (Pn[L.c1_lt()] + Pn[L.c1_le()]) - (Pn[L.c2_lt()] + Pn[L.c2_le()]) +
               (A.p[n][L.c1()] + A.p[n][L.c2()]);
    }
    if constexpr (Raked) {
      const int sh = same[i] >= 0 ? same[i] : no;  // R[no] is zero
      const VU<V> m = VU<V>(0u - uint32_t(L.valid() != 0));
      Lane<W, V> r;
      for (int n = 0; n < N; ++n) {
        const Vec total = R.p[n][sh] - (B.p[n][L.c1()] + B.p[n][L.c2()]);
        r.v[n] = Vec(VU<V>(x.v[n] * pay.v[n] + total * rk.v[n]) & m);
      }
      return r;
    } else {
      return masked_scale<W, V>(x, pay, L.valid());
    }
  };
  int i = 0;
  for (; i + 4 <= nt; i += 4) {
    const Lane<W, V> x[4] = {hand(i), hand(i + 1), hand(i + 2), hand(i + 3)};
    store_block<W, V>(out, i, x);
  }
  for (; i < nt; ++i) store_one<W, V>(out, i, hand(i));
}

template <int W, int V>
void fold_lanes(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
                float* const* out) {
  constexpr int N = Lane<W, V>::N;
  using Vec = VF<V>;
  ScanScratch& S = scan_scratch();
  const int nt = ix.row_trav(b), no = ix.row_opp(b);
  const uint16_t* order = &ix.concat_order()[size_t(b) * ix.concat_stride()];
  const uint16_t* seg = &ix.segments()[size_t(b) * kSegCount];
  const TravLookup* lk = &ix.lookups()[size_t(b) * size_t(ix.n_trav())];
  const int16_t* same = ix.row_same(b);
  const Planes<W, V> R(S.R, plane_stride<V>(no + 1)), A(S.A, plane_stride<V>(kNumCards));

  interleave<W, V>(reach, no, R);

  // Per-card opponent reach; each valid opponent hand is in exactly two card lists. Two accumulators per
  // card halve the add-latency chain.
  Lane<W, V> total2 = zero_lane<W, V>();
  for (int cc = 0; cc < kNumCards; ++cc) {
    Lane<W, V> s0 = zero_lane<W, V>(), s1 = zero_lane<W, V>();
    int k = seg[1 + cc];
    const int e = seg[2 + cc];
    for (; k + 2 <= e; k += 2) {
      const int j0 = order[k], j1 = order[k + 1];
      for (int n = 0; n < N; ++n) {
        s0.v[n] += R.p[n][j0];
        s1.v[n] += R.p[n][j1];
      }
    }
    if (k < e)
      for (int n = 0; n < N; ++n) s0.v[n] += R.p[n][order[k]];
    for (int n = 0; n < N; ++n) {
      const Vec cs = s0.v[n] + s1.v[n];
      A.p[n][cc] = cs;
      total2.v[n] += cs;
    }
  }

  // value = total - csum[c1] - csum[c2] + reach[same hand]  (A[c] = csum[c] - total / 2)
  for (int n = 0; n < N; ++n) {
    const Vec quarter = 0.25f * total2.v[n];
    for (int cc = 0; cc < kNumCards; ++cc) A.p[n][cc] -= quarter;
  }

  const Lane<W, V> pay = load_payoff<W, V>(payoff);
  auto hand = [&](int i) {
    const LookupFields L(lk[i]);
    const int sh = same[i] >= 0 ? same[i] : no;  // R[no] is zero
    Lane<W, V> x;
    for (int n = 0; n < N; ++n) x.v[n] = R.p[n][sh] - (A.p[n][L.c1()] + A.p[n][L.c2()]);
    return masked_scale<W, V>(x, pay, L.valid());
  };
  int i = 0;
  for (; i + 4 <= nt; i += 4) {
    const Lane<W, V> x[4] = {hand(i), hand(i + 1), hand(i + 2), hand(i + 3)};
    store_block<W, V>(out, i, x);
  }
  for (; i < nt; ++i) store_one<W, V>(out, i, hand(i));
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

int default_simd_width() { return simd::kDefaultWidth; }

template <int W>
void showdown_scan(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
                   float* const* out, int simd_width) {
  if constexpr (W == 1) showdown_scan1(ix, b, reach[0], payoff[0], out[0]);
  else
    simd::dispatch<W>(simd_width,
                      [&]<int V>() { showdown_lanes<W, V, false>(ix, b, reach, payoff, nullptr, out); });
}

template <int W>
void showdown_scan_raked(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
                         const float* rake, float* const* out, int simd_width) {
  if constexpr (W == 1) showdown_scan1(ix, b, reach[0], payoff[0], out[0], rake[0]);
  else
    simd::dispatch<W>(simd_width, [&]<int V>() { showdown_lanes<W, V, true>(ix, b, reach, payoff, rake, out); });
}

template <int W>
void fold_scan(const RiverTerminalIndex& ix, int b, const float* const* reach, const float* payoff,
               float* const* out, int simd_width) {
  if constexpr (W == 1) fold_scan1(ix, b, reach[0], payoff[0], out[0]);
  else simd::dispatch<W>(simd_width, [&]<int V>() { fold_lanes<W, V>(ix, b, reach, payoff, out); });
}

#define GS_INSTANTIATE_SCAN(W)                                                                                 \
  template void showdown_scan<W>(const RiverTerminalIndex&, int, const float* const*, const float*, float* const*, \
                                 int);                                                                         \
  template void fold_scan<W>(const RiverTerminalIndex&, int, const float* const*, const float*, float* const*,     \
                             int);                                                                             \
  template void showdown_scan_raked<W>(const RiverTerminalIndex&, int, const float* const*, const float*,        \
                                       const float*, float* const*, int);
GS_INSTANTIATE_SCAN(1)
GS_INSTANTIATE_SCAN(4)
GS_INSTANTIATE_SCAN(8)
GS_INSTANTIATE_SCAN(16)
#undef GS_INSTANTIATE_SCAN

}  // namespace gs
