// Exact 3-way NLHE postflop terminal evaluation (L1-resident SIMD f64 hot path + f64 setup/oracle).
//
// Evaluates folds, 2-way showdowns (with 1 folded blocker), and 3-way showdowns (with side pots,
// 2-way / 3-way ties, odd chips, and rake) using L1-resident 52 x 56 float64 card-pair inclusion-exclusion
// matrices with symmetric contiguous-row pmat updates, per-row occupancy masks, reusable dirty-tracked tie
// scratch, and compact rank-sorted hand entries, plus exact f64 setup helpers and an O(n^3) brute-force oracle.

#include "gpusolver/mw3/terminal.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

namespace gs::mw3 {

namespace {

inline constexpr int kCards = kNumCards;
inline constexpr size_t kMatSizeF64 = size_t(kCards) * size_t(kCards);
inline constexpr size_t kMatSizeStrided = size_t(kCards) * size_t(kCardStride);
inline constexpr int kVecLanes = 4;
inline constexpr int kCardVecs = kCards / kVecLanes;  // 52 / 4 = 13 exact double4 vectors (2x NEON fmla.2d)
static_assert(kCards % kVecLanes == 0);
static_assert(kCardStride >= kCards && kCardStride % kVecLanes == 0);

inline constexpr size_t kSmallTieProd = 256;
inline constexpr size_t kSmallThreeWayTieProd = 256;
inline constexpr size_t kSparseHandCutoff = 64;

using vd4 = double __attribute__((ext_vector_type(4)));

inline vd4 load4(const double* p) {
  vd4 v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline void store4(double* p, vd4 v) {
  std::memcpy(p, &v, sizeof(v));
}

inline constexpr std::array<int, 2> other_seats(int trav) {
  if (trav == 0) return {1, 2};
  if (trav == 1) return {0, 2};
  return {0, 1};
}

inline PotInput make_pot_input(const spot::MultiwayTree& tree, uint32_t node, Chips odd_chip_unit) {
  const spot::MwNode& tn = tree.node(node);
  PotInput in;
  in.num_seats = kPlayers;
  for (int s = 0; s < kPlayers; ++s) in.committed[size_t(s)] = tn.commit[size_t(s)];
  in.dead[0] = tree.config().starting_pot;
  in.folded = SeatMask(tn.folded);
  in.saw_flop = true;
  in.players_saw_flop = kPlayers;
  in.odd_chip_unit = odd_chip_unit;
  return in;
}

inline double seat_net_root(const Settlement& res, int seat, Chips starting_pot) {
  return res.net[size_t(seat)] + (seat == 0 ? double(starting_pot) : 0.0);
}

// ---------------------------------------------------------------------------
// Exact f64 helpers for one-time startup (compute_num_combinations, compute_compat_weights).
// ---------------------------------------------------------------------------

struct F64Workspace {
  std::array<double, kMatSizeF64> ma{};
  std::array<double, kMatSizeF64> mb{};
  std::array<double, kMatSizeF64> pmat{};
  std::array<double, kCards> ca{};
  std::array<double, kCards> cb{};
  std::array<double, kCards> row_a_cb{};
  std::array<double, kCards> row_b_ca{};
  std::vector<double> accum;
};

inline double query_pair_state_f64(const std::array<double, kMatSizeF64>& ma,
                                   const std::array<double, kMatSizeF64>& mb,
                                   const std::array<double, kMatSizeF64>& pmat,
                                   const std::array<double, kCards>& ca, const std::array<double, kCards>& cb,
                                   const std::array<double, kCards>& row_a_cb,
                                   const std::array<double, kCards>& row_b_ca, double ta, double tb, double dot_c,
                                   double dot_m, int c1, int c2) {
  const size_t s1 = size_t(c1);
  const size_t s2 = size_t(c2);
  const double ma12 = ma[s1 * kCards + s2];
  const double mb12 = mb[s1 * kCards + s2];
  const double ta_p = ta - ca[s1] - ca[s2] + ma12;
  const double tb_p = tb - cb[s1] - cb[s2] + mb12;
  const double p11 = pmat[s1 * kCards + s1];
  const double p22 = pmat[s2 * kCards + s2];
  const double p12 = pmat[s1 * kCards + s2];
  const double p21 = pmat[s2 * kCards + s1];
  const double e_all = dot_c - row_a_cb[s1] - row_a_cb[s2] - row_b_ca[s1] - row_b_ca[s2] + p11 + p22 + p12 + p21;
  const double f1 = (ca[s1] - ma12) * (cb[s1] - mb12);
  const double f2 = (ca[s2] - ma12) * (cb[s2] - mb12);
  const double cross = e_all - f1 - f2;
  const double same_out = dot_m - p11 - p22 + ma12 * mb12;
  return ta_p * tb_p - cross + same_out;
}

inline void build_cross_terms_f64(const std::array<double, kMatSizeF64>& ma,
                                  const std::array<double, kMatSizeF64>& mb, const std::array<double, kCards>& ca,
                                  const std::array<double, kCards>& cb, std::array<double, kMatSizeF64>& pmat,
                                  std::array<double, kCards>& row_a_cb, std::array<double, kCards>& row_b_ca,
                                  double& dot_c, double& dot_m) {
  pmat.fill(0.0);
  dot_c = 0.0;
  dot_m = 0.0;
  for (int x = 0; x < kCards; ++x) {
    const size_t sx = size_t(x);
    dot_c += ca[sx] * cb[sx];
    const double* ma_x = &ma[sx * kCards];
    const double* mb_x = &mb[sx * kCards];
    double* p_x = &pmat[sx * kCards];
    double ra_cb = 0.0;
    double rb_ca = 0.0;
    for (int z = 0; z < kCards; ++z) {
      const size_t sz = size_t(z);
      rb_ca += mb_x[sz] * ca[sz];
      const double a_xz = ma_x[sz];
      if (a_xz != 0.0) {
        ra_cb += a_xz * cb[sz];
        const double* mb_z = &mb[sz * kCards];
        for (int y = 0; y < kCards; ++y) {
          p_x[size_t(y)] += a_xz * mb_z[size_t(y)];
        }
      }
    }
    row_a_cb[sx] = ra_cb;
    row_b_ca[sx] = rb_ca;
    dot_m += p_x[sx];
  }
  dot_m *= 0.5;
}

void eval_fold_f64(const std::array<std::vector<Hole>, kPlayers>& hands, CardMask board_mask, int trav, int a, int b,
                   double pay, const float* reach_a, const float* reach_b, double* out, F64Workspace& ws) {
  const auto& hands_t = hands[size_t(trav)];
  const auto& hands_a = hands[size_t(a)];
  const auto& hands_b = hands[size_t(b)];
  const size_t n_t = hands_t.size();
  if (n_t == 0) return;
  if (pay == 0.0) {
    std::fill_n(out, n_t, 0.0);
    return;
  }

  ws.ma.fill(0.0);
  ws.ca.fill(0.0);
  double ta = 0.0;
  bool any_a = false;
  for (size_t j = 0; j < hands_a.size(); ++j) {
    const double w = double(reach_a[j]);
    if (w == 0.0) continue;
    const Hole h = hands_a[j];
    if (h.mask() & board_mask) continue;
    const size_t su = size_t(h.c1);
    const size_t sv = size_t(h.c2);
    ws.ma[su * kCards + sv] += w;
    ws.ma[sv * kCards + su] += w;
    ws.ca[su] += w;
    ws.ca[sv] += w;
    ta += w;
    any_a = true;
  }
  if (!any_a) {
    std::fill_n(out, n_t, 0.0);
    return;
  }

  ws.mb.fill(0.0);
  ws.cb.fill(0.0);
  double tb = 0.0;
  bool any_b = false;
  for (size_t k = 0; k < hands_b.size(); ++k) {
    const double w = double(reach_b[k]);
    if (w == 0.0) continue;
    const Hole h = hands_b[k];
    if (h.mask() & board_mask) continue;
    const size_t su = size_t(h.c1);
    const size_t sv = size_t(h.c2);
    ws.mb[su * kCards + sv] += w;
    ws.mb[sv * kCards + su] += w;
    ws.cb[su] += w;
    ws.cb[sv] += w;
    tb += w;
    any_b = true;
  }
  if (!any_b) {
    std::fill_n(out, n_t, 0.0);
    return;
  }

  double dot_c = 0.0;
  double dot_m = 0.0;
  build_cross_terms_f64(ws.ma, ws.mb, ws.ca, ws.cb, ws.pmat, ws.row_a_cb, ws.row_b_ca, dot_c, dot_m);

  for (size_t i = 0; i < n_t; ++i) {
    const Hole h = hands_t[i];
    if (h.mask() & board_mask) {
      out[i] = 0.0;
    } else {
      const double w = query_pair_state_f64(ws.ma, ws.mb, ws.pmat, ws.ca, ws.cb, ws.row_a_cb, ws.row_b_ca, ta, tb,
                                            dot_c, dot_m, h.c1, h.c2);
      out[i] = pay * w;
    }
  }
}

// ---------------------------------------------------------------------------
// Fast L1-resident f64 + SIMD hot-path helpers.
// ---------------------------------------------------------------------------

inline void clear_dirty_rows_vec(std::array<double, kMatSizeStrided>& mat, uint64_t& dirty) {
  uint64_t mask = dirty;
  dirty = 0;
  const vd4 vz = {0.0, 0.0, 0.0, 0.0};
  while (mask) {
    const int r = std::countr_zero(mask);
    mask &= mask - 1;
    double* row = &mat[size_t(r) * kCardStride];
    for (int k = 0; k < kCardVecs; ++k) {
      store4(row + size_t(k) * kVecLanes, vz);
    }
  }
}

inline void clear_dirty_rows_with_mask(std::array<double, kMatSizeStrided>& mat,
                                       std::array<uint64_t, kCards>& row_masks, uint64_t& dirty) {
  uint64_t mask = dirty;
  dirty = 0;
  const vd4 vz = {0.0, 0.0, 0.0, 0.0};
  while (mask) {
    const int r = std::countr_zero(mask);
    mask &= mask - 1;
    row_masks[size_t(r)] = 0;
    double* row = &mat[size_t(r) * kCardStride];
    for (int k = 0; k < kCardVecs; ++k) {
      store4(row + size_t(k) * kVecLanes, vz);
    }
  }
}

inline void reset_workspace_state(Mw3TerminalWorkspace& ws) {
  clear_dirty_rows_with_mask(ws.ma, ws.mask_a, ws.dirty_ma);
  clear_dirty_rows_with_mask(ws.mb, ws.mask_b, ws.dirty_mb);
  clear_dirty_rows_vec(ws.pmat, ws.dirty_pmat);
  ws.ca.fill(0.0);
  ws.cb.fill(0.0);
  ws.row_sum.fill(0.0);
}

inline void reset_tie_two_way_state(Mw3TerminalWorkspace& ws) {
  clear_dirty_rows_with_mask(ws.tie_ma, ws.tie_mask_a, ws.tie_dirty_ma);
  clear_dirty_rows_vec(ws.tie_pmat, ws.tie_dirty_pmat);
  ws.tie_ca.fill(0.0);
  ws.tie_row_sum.fill(0.0);
}

inline void reset_tie_three_way_state(Mw3TerminalWorkspace& ws) {
  clear_dirty_rows_with_mask(ws.tie_ma, ws.tie_mask_a, ws.tie_dirty_ma);
  clear_dirty_rows_with_mask(ws.tie_mb, ws.tie_mask_b, ws.tie_dirty_mb);
  clear_dirty_rows_vec(ws.tie_pmat, ws.tie_dirty_pmat);
  ws.tie_ca.fill(0.0);
  ws.tie_cb.fill(0.0);
  ws.tie_row_sum.fill(0.0);
}

// Exact compatible-pair weight sum_{j in A, k in B, {c1,c2}, j, k pairwise disjoint} w_a(j) * w_b(k).
// Uses f64 L1-resident strided matrices for exact suit-isomorphism invariance and zero cancellation drift.
// Depends only on pmat[s1, s1], pmat[s2, s2], and pmat[s1, s2] + pmat[s2, s1], so pmat can accumulate
// either A*B or B*A=(A*B)^T per pair without changing the result.
inline double query_pair_state_strided(const std::array<double, kMatSizeStrided>& ma,
                                       const std::array<double, kMatSizeStrided>& mb,
                                       const std::array<double, kMatSizeStrided>& pmat,
                                       const std::array<double, kCardStride>& ca,
                                       const std::array<double, kCardStride>& cb,
                                       const std::array<double, kCardStride>& row_sum, double ta, double tb,
                                       double dot_c, double dot_m, int c1, int c2) {
  const size_t s1 = size_t(c1);
  const size_t s2 = size_t(c2);
  const double ma12 = ma[s1 * kCardStride + s2];
  const double mb12 = mb[s1 * kCardStride + s2];
  const double ca1 = ca[s1];
  const double ca2 = ca[s2];
  const double cb1 = cb[s1];
  const double cb2 = cb[s2];
  const double ta_p = ta - ca1 - ca2 + ma12;
  const double tb_p = tb - cb1 - cb2 + mb12;
  const double p11 = pmat[s1 * kCardStride + s1];
  const double p22 = pmat[s2 * kCardStride + s2];
  const double p12 = pmat[s1 * kCardStride + s2];
  const double p21 = pmat[s2 * kCardStride + s1];
  const double e_all = dot_c - row_sum[s1] - row_sum[s2] + p11 + p22 + p12 + p21;
  const double f1 = (ca1 - ma12) * (cb1 - mb12);
  const double f2 = (ca2 - ma12) * (cb2 - mb12);
  const double cross = e_all - f1 - f2;
  const double same_out = dot_m - p11 - p22 + ma12 * mb12;
  return ta_p * tb_p - cross + same_out;
}

// Same identity with precomputed diag_adj[c] = row_sum[c] - 2 * pmat[c, c] and dot_diff = dot_m - dot_c.
// Saves 2 random 2D diagonal pmat loads per traverser hand on bulk query loops.
inline double query_pair_state_pre_diag(const std::array<double, kMatSizeStrided>& ma,
                                        const std::array<double, kMatSizeStrided>& mb,
                                        const std::array<double, kMatSizeStrided>& pmat,
                                        const std::array<double, kCardStride>& ca,
                                        const std::array<double, kCardStride>& cb,
                                        const std::array<double, kCards>& diag_adj, double ta, double tb,
                                        double dot_diff, int c1, int c2) {
  const size_t s1 = size_t(c1);
  const size_t s2 = size_t(c2);
  const double ma12 = ma[s1 * kCardStride + s2];
  const double mb12 = mb[s1 * kCardStride + s2];
  const double ca1 = ca[s1];
  const double ca2 = ca[s2];
  const double cb1 = cb[s1];
  const double cb2 = cb[s2];
  const double ta_p = ta - ca1 - ca2 + ma12;
  const double tb_p = tb - cb1 - cb2 + mb12;
  const double p12 = pmat[s1 * kCardStride + s2];
  const double p21 = pmat[s2 * kCardStride + s1];
  const double f1 = (ca1 - ma12) * (cb1 - mb12);
  const double f2 = (ca2 - ma12) * (cb2 - mb12);
  return ta_p * tb_p + dot_diff + diag_adj[s1] + diag_adj[s2] - (p12 + p21) + f1 + f2 + ma12 * mb12;
}

inline void build_diag_adj(const std::array<double, kMatSizeStrided>& pmat,
                           const std::array<double, kCardStride>& row_sum, std::array<double, kCards>& diag_adj) {
  for (int c = 0; c < kCards; ++c) {
    const size_t sc = size_t(c);
    diag_adj[sc] = row_sum[sc] - 2.0 * pmat[sc * kCardStride + sc];
  }
}

// Exact compatible weight in a single hand set M disjoint from 4 pairwise-distinct cards {c1, c2, u, v}.
inline double compat_4cards_strided(const std::array<double, kMatSizeStrided>& m, const std::array<double, kCardStride>& c,
                                double total, int c1, int c2, int u, int v) {
  const size_t s1 = size_t(c1);
  const size_t s2 = size_t(c2);
  const size_t su = size_t(u);
  const size_t sv = size_t(v);
  return total - double(c[s1]) - double(c[s2]) - double(c[su]) - double(c[sv]) +
         double(m[s1 * kCardStride + s2]) + double(m[s1 * kCardStride + su]) + double(m[s1 * kCardStride + sv]) +
         double(m[s2 * kCardStride + su]) + double(m[s2 * kCardStride + sv]) + double(m[su * kCardStride + sv]);
}

// Incremental O(52) SIMD update adding hand {u, v} with weight w to the A side of ws.
// Uses per-row occupancy masks ws.mask_b to skip empty rows, and branchless 13 x double4 FMA loops otherwise.
inline void add_hand_a(Mw3TerminalWorkspace& ws, double& ta, double& dot_c, double& dot_m, bool has_b, int u, int v,
                       float w) {
  const size_t su = size_t(u);
  const size_t sv = size_t(v);
  const double wd = double(w);
  if (has_b) {
    const uint64_t mu = ws.mask_b[su];
    const uint64_t mv = ws.mask_b[sv];
    if (mu | mv) {
      dot_c += wd * (ws.cb[su] + ws.cb[sv]);
      dot_m += wd * ws.mb[su * kCardStride + sv];
      ws.row_sum[su] += wd * ws.cb[sv];
      ws.row_sum[sv] += wd * ws.cb[su];

      const double* mb_u = &ws.mb[su * kCardStride];
      const double* mb_v = &ws.mb[sv * kCardStride];
      double* p_u = &ws.pmat[su * kCardStride];
      double* p_v = &ws.pmat[sv * kCardStride];
      double* rs = ws.row_sum.data();
      const vd4 vw = {wd, wd, wd, wd};

      if (mu && mv) {
        for (int k = 0; k < kCardVecs; ++k) {
          const size_t off = size_t(k) * kVecLanes;
          const vd4 mbu = load4(mb_u + off);
          const vd4 mbv = load4(mb_v + off);
          store4(rs + off, load4(rs + off) + vw * (mbu + mbv));
          store4(p_u + off, load4(p_u + off) + vw * mbv);
          store4(p_v + off, load4(p_v + off) + vw * mbu);
        }
        ws.dirty_pmat |= (uint64_t{1} << su) | (uint64_t{1} << sv);
      } else if (mv) {
        for (int k = 0; k < kCardVecs; ++k) {
          const size_t off = size_t(k) * kVecLanes;
          const vd4 x = vw * load4(mb_v + off);
          store4(p_u + off, load4(p_u + off) + x);
          store4(rs + off, load4(rs + off) + x);
        }
        ws.dirty_pmat |= (uint64_t{1} << su);
      } else {
        for (int k = 0; k < kCardVecs; ++k) {
          const size_t off = size_t(k) * kVecLanes;
          const vd4 x = vw * load4(mb_u + off);
          store4(p_v + off, load4(p_v + off) + x);
          store4(rs + off, load4(rs + off) + x);
        }
        ws.dirty_pmat |= (uint64_t{1} << sv);
      }
    }
  }
  ws.ma[su * kCardStride + sv] += wd;
  ws.ma[sv * kCardStride + su] += wd;
  ws.mask_a[su] |= (uint64_t{1} << sv);
  ws.mask_a[sv] |= (uint64_t{1} << su);
  ws.dirty_ma |= (uint64_t{1} << su) | (uint64_t{1} << sv);
  ws.ca[su] += wd;
  ws.ca[sv] += wd;
  ta += wd;
}

// Incremental O(52) SIMD update adding hand {u, v} with weight w to the B side of ws.
inline void add_hand_b(Mw3TerminalWorkspace& ws, double& tb, double& dot_c, double& dot_m, bool has_a, int u, int v,
                       float w) {
  const size_t su = size_t(u);
  const size_t sv = size_t(v);
  const double wd = double(w);
  if (has_a) {
    const uint64_t mu = ws.mask_a[su];
    const uint64_t mv = ws.mask_a[sv];
    if (mu | mv) {
      dot_c += wd * (ws.ca[su] + ws.ca[sv]);
      dot_m += wd * ws.ma[su * kCardStride + sv];
      ws.row_sum[su] += wd * ws.ca[sv];
      ws.row_sum[sv] += wd * ws.ca[su];

      const double* ma_u = &ws.ma[su * kCardStride];
      const double* ma_v = &ws.ma[sv * kCardStride];
      double* p_u = &ws.pmat[su * kCardStride];
      double* p_v = &ws.pmat[sv * kCardStride];
      double* rs = ws.row_sum.data();
      const vd4 vw = {wd, wd, wd, wd};

      if (mu && mv) {
        for (int k = 0; k < kCardVecs; ++k) {
          const size_t off = size_t(k) * kVecLanes;
          const vd4 mau = load4(ma_u + off);
          const vd4 mav = load4(ma_v + off);
          store4(rs + off, load4(rs + off) + vw * (mau + mav));
          store4(p_u + off, load4(p_u + off) + vw * mav);
          store4(p_v + off, load4(p_v + off) + vw * mau);
        }
        ws.dirty_pmat |= (uint64_t{1} << su) | (uint64_t{1} << sv);
      } else if (mv) {
        for (int k = 0; k < kCardVecs; ++k) {
          const size_t off = size_t(k) * kVecLanes;
          const vd4 x = vw * load4(ma_v + off);
          store4(p_u + off, load4(p_u + off) + x);
          store4(rs + off, load4(rs + off) + x);
        }
        ws.dirty_pmat |= (uint64_t{1} << su);
      } else {
        for (int k = 0; k < kCardVecs; ++k) {
          const size_t off = size_t(k) * kVecLanes;
          const vd4 x = vw * load4(ma_u + off);
          store4(p_v + off, load4(p_v + off) + x);
          store4(rs + off, load4(rs + off) + x);
        }
        ws.dirty_pmat |= (uint64_t{1} << sv);
      }
    }
  }
  ws.mb[su * kCardStride + sv] += wd;
  ws.mb[sv * kCardStride + su] += wd;
  ws.mask_b[su] |= (uint64_t{1} << sv);
  ws.mask_b[sv] |= (uint64_t{1} << su);
  ws.dirty_mb |= (uint64_t{1} << su) | (uint64_t{1} << sv);
  ws.cb[su] += wd;
  ws.cb[sv] += wd;
  tb += wd;
}

// Populates cross-terms (pmat, row_sum, dot_c, dot_m, dirty_pmat) from already-populated symmetric matrices
// (ma, ca, mask_a, dirty_ma) and (mb, cb, mask_b, dirty_mb) plus their compact active hand lists (nz_a, nz_b).
// Precondition: pmat and row_sum are all zeros.
inline void build_cross_terms_sparse(const std::array<double, kMatSizeStrided>& ma,
                                     const std::array<double, kMatSizeStrided>& mb,
                                     const std::array<double, kCardStride>& ca,
                                     const std::array<double, kCardStride>& cb,
                                     const std::array<uint64_t, kCards>& mask_a,
                                     const std::array<uint64_t, kCards>& mask_b, uint64_t dirty_ma, uint64_t dirty_mb,
                                     std::span<const Mw3ActiveHand> nz_a, std::span<const Mw3ActiveHand> nz_b,
                                     std::array<double, kMatSizeStrided>& pmat,
                                     std::array<double, kCardStride>& row_sum, uint64_t& dirty_pmat, double& dot_c,
                                     double& dot_m) {
  const bool a_smaller = (nz_a.size() <= nz_b.size());
  const auto& m_small = a_smaller ? ma : mb;
  const auto& m_big = a_smaller ? mb : ma;
  const auto& c_small = a_smaller ? ca : cb;
  const auto& c_big = a_smaller ? cb : ca;
  const auto& mask_small = a_smaller ? mask_a : mask_b;
  const auto& mask_big = a_smaller ? mask_b : mask_a;
  const uint64_t dirty_small = a_smaller ? dirty_ma : dirty_mb;
  const uint64_t dirty_big = a_smaller ? dirty_mb : dirty_ma;
  const std::span<const Mw3ActiveHand> nz_small = a_smaller ? nz_a : nz_b;
  const std::span<const Mw3ActiveHand> nz_big = a_smaller ? nz_b : nz_a;

  dot_c = 0.0;
  dot_m = 0.0;
  uint64_t dirty_p = 0;

  if (nz_small.size() <= kSparseHandCutoff) {
    if (nz_big.size() <= nz_small.size() * 8) {
      for (const Mw3ActiveHand& hb : nz_big) {
        const size_t su = size_t(hb.c1);
        const size_t sv = size_t(hb.c2);
        const double wd = double(hb.w);
        row_sum[su] += wd * c_small[sv];
        row_sum[sv] += wd * c_small[su];
      }
      for (const Mw3ActiveHand& ha : nz_small) {
        const size_t su = size_t(ha.c1);
        const size_t sv = size_t(ha.c2);
        const uint64_t mu = mask_big[su];
        const uint64_t mv = mask_big[sv];
        if ((mu | mv) == 0) continue;
        const double wd = double(ha.w);
        dot_c += wd * (c_big[su] + c_big[sv]);
        dot_m += wd * m_big[su * kCardStride + sv];
        row_sum[su] += wd * c_big[sv];
        row_sum[sv] += wd * c_big[su];

        const double* mb_u = &m_big[su * kCardStride];
        const double* mb_v = &m_big[sv * kCardStride];
        double* p_u = &pmat[su * kCardStride];
        double* p_v = &pmat[sv * kCardStride];
        const vd4 vw = {wd, wd, wd, wd};
        if (mu && mv) {
          for (int k = 0; k < kCardVecs; ++k) {
            const size_t off = size_t(k) * kVecLanes;
            store4(p_u + off, load4(p_u + off) + vw * load4(mb_v + off));
            store4(p_v + off, load4(p_v + off) + vw * load4(mb_u + off));
          }
          dirty_p |= (uint64_t{1} << su) | (uint64_t{1} << sv);
        } else if (mv) {
          for (int k = 0; k < kCardVecs; ++k) {
            const size_t off = size_t(k) * kVecLanes;
            store4(p_u + off, load4(p_u + off) + vw * load4(mb_v + off));
          }
          dirty_p |= (uint64_t{1} << su);
        } else {
          for (int k = 0; k < kCardVecs; ++k) {
            const size_t off = size_t(k) * kVecLanes;
            store4(p_v + off, load4(p_v + off) + vw * load4(mb_u + off));
          }
          dirty_p |= (uint64_t{1} << sv);
        }
      }
    } else {
      double* rs = row_sum.data();
      for (const Mw3ActiveHand& ha : nz_small) {
        const size_t su = size_t(ha.c1);
        const size_t sv = size_t(ha.c2);
        const uint64_t mu = mask_big[su];
        const uint64_t mv = mask_big[sv];
        if ((mu | mv) == 0) continue;
        const double wd = double(ha.w);
        dot_c += wd * (c_big[su] + c_big[sv]);
        dot_m += wd * m_big[su * kCardStride + sv];
        row_sum[su] += wd * c_big[sv];
        row_sum[sv] += wd * c_big[su];

        const double* mb_u = &m_big[su * kCardStride];
        const double* mb_v = &m_big[sv * kCardStride];
        double* p_u = &pmat[su * kCardStride];
        double* p_v = &pmat[sv * kCardStride];
        const vd4 vw = {wd, wd, wd, wd};
        if (mu && mv) {
          for (int k = 0; k < kCardVecs; ++k) {
            const size_t off = size_t(k) * kVecLanes;
            const vd4 mbu = load4(mb_u + off);
            const vd4 mbv = load4(mb_v + off);
            store4(rs + off, load4(rs + off) + vw * (mbu + mbv));
            store4(p_u + off, load4(p_u + off) + vw * mbv);
            store4(p_v + off, load4(p_v + off) + vw * mbu);
          }
          dirty_p |= (uint64_t{1} << su) | (uint64_t{1} << sv);
        } else if (mv) {
          for (int k = 0; k < kCardVecs; ++k) {
            const size_t off = size_t(k) * kVecLanes;
            const vd4 x = vw * load4(mb_v + off);
            store4(p_u + off, load4(p_u + off) + x);
            store4(rs + off, load4(rs + off) + x);
          }
          dirty_p |= (uint64_t{1} << su);
        } else {
          for (int k = 0; k < kCardVecs; ++k) {
            const size_t off = size_t(k) * kVecLanes;
            const vd4 x = vw * load4(mb_u + off);
            store4(p_v + off, load4(p_v + off) + x);
            store4(rs + off, load4(rs + off) + x);
          }
          dirty_p |= (uint64_t{1} << sv);
        }
      }
    }
    dirty_pmat |= dirty_p;
    return;
  }

  // Dense path: register-accumulated row-by-row matmul using mask_small to iterate only nonzero z entries.
  for (const Mw3ActiveHand& hb : nz_big) {
    const size_t su = size_t(hb.c1);
    const size_t sv = size_t(hb.c2);
    const double wd = double(hb.w);
    row_sum[su] += wd * c_small[sv];
    row_sum[sv] += wd * c_small[su];
  }

  uint64_t row_mask = dirty_small;
  while (row_mask) {
    const int x = std::countr_zero(row_mask);
    row_mask &= row_mask - 1;
    const size_t sx = size_t(x);
    dot_c += c_small[sx] * c_big[sx];

    uint64_t col_mask = mask_small[sx] & dirty_big;
    if (!col_mask) continue;

    const double* ms_x = &m_small[sx * kCardStride];
    std::array<vd4, kCardVecs> acc{};
    double ra_cb = 0.0;

    while (col_mask) {
      const int z = std::countr_zero(col_mask);
      col_mask &= col_mask - 1;
      const size_t sz = size_t(z);
      const double a_xz = ms_x[sz];
      ra_cb += a_xz * c_big[sz];
      const double* mb_z = &m_big[sz * kCardStride];
      const vd4 va = {a_xz, a_xz, a_xz, a_xz};
      for (int k = 0; k < kCardVecs; ++k) {
        acc[size_t(k)] += va * load4(mb_z + size_t(k) * kVecLanes);
      }
    }
    row_sum[sx] += ra_cb;
    double* p_x = &pmat[sx * kCardStride];
    for (int k = 0; k < kCardVecs; ++k) {
      store4(p_x + size_t(k) * kVecLanes, acc[size_t(k)]);
    }
    dot_m += p_x[sx];
    dirty_p |= (uint64_t{1} << sx);
  }
  dot_m *= 0.5;
  dirty_pmat |= dirty_p;
}

// Accumulates coeff * compat_pairs(h_t; eq_hands, fixed_m) for all h_t in sorted_t[it..it_end)
// using reusable dirty-tracked workspace scratch (zero stack memset).
void eval_large_two_way_tie(const std::vector<Mw3SortedHand>& sorted_t, size_t it, size_t it_end,
                            std::span<const Mw3ActiveHand> eq_hands,
                            const std::array<double, kMatSizeStrided>& fixed_m,
                            const std::array<double, kCardStride>& fixed_c,
                            const std::array<uint64_t, kCards>& fixed_mask, uint64_t fixed_dirty, double fixed_t,
                            double coeff, Mw3TerminalWorkspace& ws) {
  if (eq_hands.empty()) return;

  reset_tie_two_way_state(ws);
  auto& ma_eq = ws.tie_ma;
  auto& pmat_eq = ws.tie_pmat;
  auto& ca_eq = ws.tie_ca;
  auto& row_sum_eq = ws.tie_row_sum;
  auto& mask_eq = ws.tie_mask_a;
  double ta_eq = 0.0;
  double dot_c_eq = 0.0;
  double dot_m_eq = 0.0;
  uint64_t dirty_eq = 0;
  uint64_t dirty_p = 0;

  if (eq_hands.size() <= kSparseHandCutoff) {
    double* rs = row_sum_eq.data();
    for (const Mw3ActiveHand& h : eq_hands) {
      const size_t su = size_t(h.c1);
      const size_t sv = size_t(h.c2);
      const double wd = double(h.w);
      ma_eq[su * kCardStride + sv] += wd;
      ma_eq[sv * kCardStride + su] += wd;
      mask_eq[su] |= (uint64_t{1} << sv);
      mask_eq[sv] |= (uint64_t{1} << su);
      dirty_eq |= (uint64_t{1} << su) | (uint64_t{1} << sv);
      ca_eq[su] += wd;
      ca_eq[sv] += wd;
      ta_eq += wd;

      const uint64_t mu = fixed_mask[su];
      const uint64_t mv = fixed_mask[sv];
      if ((mu | mv) == 0) continue;
      dot_c_eq += wd * (fixed_c[su] + fixed_c[sv]);
      dot_m_eq += wd * fixed_m[su * kCardStride + sv];
      row_sum_eq[su] += wd * fixed_c[sv];
      row_sum_eq[sv] += wd * fixed_c[su];

      const double* fb_u = &fixed_m[su * kCardStride];
      const double* fb_v = &fixed_m[sv * kCardStride];
      double* p_u = &pmat_eq[su * kCardStride];
      double* p_v = &pmat_eq[sv * kCardStride];
      const vd4 vw = {wd, wd, wd, wd};
      if (mu && mv) {
        for (int k = 0; k < kCardVecs; ++k) {
          const size_t off = size_t(k) * kVecLanes;
          const vd4 fbu = load4(fb_u + off);
          const vd4 fbv = load4(fb_v + off);
          store4(rs + off, load4(rs + off) + vw * (fbu + fbv));
          store4(p_u + off, load4(p_u + off) + vw * fbv);
          store4(p_v + off, load4(p_v + off) + vw * fbu);
        }
        dirty_p |= (uint64_t{1} << su) | (uint64_t{1} << sv);
      } else if (mv) {
        for (int k = 0; k < kCardVecs; ++k) {
          const size_t off = size_t(k) * kVecLanes;
          const vd4 x = vw * load4(fb_v + off);
          store4(p_u + off, load4(p_u + off) + x);
          store4(rs + off, load4(rs + off) + x);
        }
        dirty_p |= (uint64_t{1} << su);
      } else {
        for (int k = 0; k < kCardVecs; ++k) {
          const size_t off = size_t(k) * kVecLanes;
          const vd4 x = vw * load4(fb_u + off);
          store4(p_v + off, load4(p_v + off) + x);
          store4(rs + off, load4(rs + off) + x);
        }
        dirty_p |= (uint64_t{1} << sv);
      }
    }
  } else {
    for (const Mw3ActiveHand& h : eq_hands) {
      const size_t su = size_t(h.c1);
      const size_t sv = size_t(h.c2);
      const double wd = double(h.w);
      ma_eq[su * kCardStride + sv] += wd;
      ma_eq[sv * kCardStride + su] += wd;
      mask_eq[su] |= (uint64_t{1} << sv);
      mask_eq[sv] |= (uint64_t{1} << su);
      dirty_eq |= (uint64_t{1} << su) | (uint64_t{1} << sv);
      ca_eq[su] += wd;
      ca_eq[sv] += wd;
      ta_eq += wd;
    }

    uint64_t fb_mask = fixed_dirty;
    while (fb_mask) {
      const int x = std::countr_zero(fb_mask);
      fb_mask &= fb_mask - 1;
      const size_t sx = size_t(x);
      if ((fixed_mask[sx] & dirty_eq) == 0) continue;
      const double* fb_x = &fixed_m[sx * kCardStride];
      vd4 vsum = {0.0, 0.0, 0.0, 0.0};
      for (int k = 0; k < kCardVecs; ++k) {
        const size_t off = size_t(k) * kVecLanes;
        vsum += load4(fb_x + off) * load4(ca_eq.data() + off);
      }
      row_sum_eq[sx] = (vsum[0] + vsum[1]) + (vsum[2] + vsum[3]);
    }

    uint64_t row_mask = dirty_eq;
    while (row_mask) {
      const int x = std::countr_zero(row_mask);
      row_mask &= row_mask - 1;
      const size_t sx = size_t(x);
      dot_c_eq += ca_eq[sx] * fixed_c[sx];

      uint64_t col_mask = mask_eq[sx] & fixed_dirty;
      if (!col_mask) continue;

      const double* ma_x = &ma_eq[sx * kCardStride];
      std::array<vd4, kCardVecs> acc{};
      double ra_cb = 0.0;

      while (col_mask) {
        const int z = std::countr_zero(col_mask);
        col_mask &= col_mask - 1;
        const size_t sz = size_t(z);
        const double a_xz = ma_x[sz];
        ra_cb += a_xz * fixed_c[sz];
        const double* fb_z = &fixed_m[sz * kCardStride];
        const vd4 va = {a_xz, a_xz, a_xz, a_xz};
        for (int k = 0; k < kCardVecs; ++k) {
          acc[size_t(k)] += va * load4(fb_z + size_t(k) * kVecLanes);
        }
      }
      row_sum_eq[sx] += ra_cb;
      double* p_x = &pmat_eq[sx * kCardStride];
      for (int k = 0; k < kCardVecs; ++k) {
        store4(p_x + size_t(k) * kVecLanes, acc[size_t(k)]);
      }
      dot_m_eq += p_x[sx];
      dirty_p |= (uint64_t{1} << sx);
    }
    dot_m_eq *= 0.5;
  }
  ws.tie_dirty_ma = dirty_eq;
  ws.tie_dirty_pmat = dirty_p;

  for (size_t p = it; p < it_end; ++p) {
    const Mw3SortedHand& ht = sorted_t[p];
    const double w = query_pair_state_strided(ma_eq, fixed_m, pmat_eq, ca_eq, fixed_c, row_sum_eq, ta_eq, fixed_t,
                                              dot_c_eq, dot_m_eq, ht.c1, ht.c2);
    ws.accum[ht.idx] += (coeff * w);
  }
}

// Accumulates coeff * compat_pairs(h_t; eq_a, eq_b) for all h_t in sorted_t[it..it_end)
// using reusable dirty-tracked workspace scratch (zero stack memset).
void eval_large_three_way_tie(const std::vector<Mw3SortedHand>& sorted_t, size_t it, size_t it_end,
                              std::span<const Mw3ActiveHand> eq_a, std::span<const Mw3ActiveHand> eq_b, double coeff,
                              Mw3TerminalWorkspace& ws) {
  if (eq_a.empty() || eq_b.empty()) return;

  reset_tie_three_way_state(ws);
  auto& ma_eq = ws.tie_ma;
  auto& mb_eq = ws.tie_mb;
  auto& pmat_eq = ws.tie_pmat;
  auto& ca_eq = ws.tie_ca;
  auto& cb_eq = ws.tie_cb;
  auto& row_sum_eq = ws.tie_row_sum;
  auto& mask_a_eq = ws.tie_mask_a;
  auto& mask_b_eq = ws.tie_mask_b;

  double ta_eq = 0.0;
  uint64_t dirty_a = 0;
  for (const Mw3ActiveHand& h : eq_a) {
    const size_t su = size_t(h.c1);
    const size_t sv = size_t(h.c2);
    const double wd = double(h.w);
    ma_eq[su * kCardStride + sv] += wd;
    ma_eq[sv * kCardStride + su] += wd;
    mask_a_eq[su] |= (uint64_t{1} << sv);
    mask_a_eq[sv] |= (uint64_t{1} << su);
    dirty_a |= (uint64_t{1} << su) | (uint64_t{1} << sv);
    ca_eq[su] += wd;
    ca_eq[sv] += wd;
    ta_eq += wd;
  }
  ws.tie_dirty_ma = dirty_a;

  double tb_eq = 0.0;
  uint64_t dirty_b = 0;
  for (const Mw3ActiveHand& h : eq_b) {
    const size_t su = size_t(h.c1);
    const size_t sv = size_t(h.c2);
    const double wd = double(h.w);
    mb_eq[su * kCardStride + sv] += wd;
    mb_eq[sv * kCardStride + su] += wd;
    mask_b_eq[su] |= (uint64_t{1} << sv);
    mask_b_eq[sv] |= (uint64_t{1} << su);
    dirty_b |= (uint64_t{1} << su) | (uint64_t{1} << sv);
    cb_eq[su] += wd;
    cb_eq[sv] += wd;
    tb_eq += wd;
  }
  ws.tie_dirty_mb = dirty_b;

  double dot_c_eq = 0.0;
  double dot_m_eq = 0.0;
  build_cross_terms_sparse(ma_eq, mb_eq, ca_eq, cb_eq, mask_a_eq, mask_b_eq, dirty_a, dirty_b, eq_a, eq_b, pmat_eq,
                           row_sum_eq, ws.tie_dirty_pmat, dot_c_eq, dot_m_eq);

  for (size_t p = it; p < it_end; ++p) {
    const Mw3SortedHand& ht = sorted_t[p];
    const double w = query_pair_state_strided(ma_eq, mb_eq, pmat_eq, ca_eq, cb_eq, row_sum_eq, ta_eq, tb_eq, dot_c_eq,
                                              dot_m_eq, ht.c1, ht.c2);
    ws.accum[ht.idx] += (coeff * w);
  }
}

}  // namespace

Mw3PotDecomp Mw3PotDecomp::from_terminal(const spot::MultiwayTree& tree, uint32_t node, int trav, const RakeRule& rake,
                                         double scale, Chips odd_chip_unit) {
  assert(tree.players() == kPlayers);
  assert(trav >= 0 && trav < kPlayers);
  assert(tree.is_terminal(node));
  assert(scale > 0.0);

  Mw3PotDecomp d;
  d.trav = trav;
  d.opp = other_seats(trav);

  const PotInput in = make_pot_input(tree, node, odd_chip_unit);
  const Chips starting_pot = tree.config().starting_pot;
  const uint32_t live = tree.live(node);
  const int n_live = std::popcount(live);
  const bool trav_live = ((live >> trav) & 1u) != 0;

  auto u_ab = [&](HandRank rt, HandRank ra, HandRank rb) -> double {
    std::array<HandRank, kPlayers> ranks{};
    ranks[size_t(trav)] = rt;
    ranks[size_t(d.opp[0])] = ra;
    ranks[size_t(d.opp[1])] = rb;
    const Settlement res = settle_pots(in, ranks, rake);
    return seat_net_root(res, trav, starting_pot);
  };

  if (!trav_live || n_live == 1) {
    d.const_pay = u_ab(1, 1, 1) / scale;
    return d;
  }

  if (n_live == 2) {
    const int slot = ((live >> d.opp[0]) & 1u) ? 0 : 1;
    auto u_other = [&](HandRank rt, HandRank ro) -> double {
      return (slot == 0) ? u_ab(rt, ro, 1) : u_ab(rt, 1, ro);
    };
    const double lose = u_other(1, 2);
    const double tie = u_other(2, 2);
    const double win = u_other(3, 2);
    d.const_pay = lose / scale;
    d.has_two_way = true;
    d.two_way_opp_slot = slot;
    d.two_way_win = (win - lose) / scale;
    d.two_way_tie = (tie - lose) / scale;
    return d;
  }

  // n_live == 3: inspect pot structure for 3-way main pot and optional 2-way side pot involving trav.
  const Pots pots = build_pots(in);
  int side_slot = -1;
  bool has_main_3way = false;
  for (int i = 0; i < pots.count; ++i) {
    const SeatMask elig = pots.pots[size_t(i)].eligible;
    const int cnt = std::popcount(elig);
    if (cnt == 3) {
      has_main_3way = true;
    } else if (cnt == 2 && ((elig >> trav) & 1u)) {
      const SeatMask other_mask = elig & ~(SeatMask{1} << trav);
      const int other_seat = std::countr_zero(other_mask);
      side_slot = (other_seat == d.opp[0]) ? 0 : 1;
    }
  }

  if (side_slot < 0) {
    const double base = u_ab(1, 2, 2);
    d.const_pay = base / scale;
    if (has_main_3way) {
      d.has_three_way = true;
      d.main_win = (u_ab(3, 1, 1) - base) / scale;
      d.main_tie_a = (u_ab(2, 2, 1) - base) / scale;
      d.main_tie_b = (u_ab(2, 1, 2) - base) / scale;
      d.main_tie_all = (u_ab(2, 2, 2) - base) / scale;
    }
    return d;
  }

  // 2-way side pot {trav, x} where x = opp[side_slot], y = opp[1 - side_slot].
  auto u_xy = [&](HandRank rt, HandRank rx, HandRank ry) -> double {
    return (side_slot == 0) ? u_ab(rt, rx, ry) : u_ab(rt, ry, rx);
  };
  const double base = u_xy(1, 2, 3);
  const double u_side_win = u_xy(2, 1, 3);
  const double u_side_tie = u_xy(2, 2, 3);
  d.const_pay = base / scale;
  d.has_two_way = true;
  d.two_way_opp_slot = side_slot;
  d.two_way_win = (u_side_win - base) / scale;
  d.two_way_tie = (u_side_tie - base) / scale;

  if (has_main_3way) {
    d.has_three_way = true;
    d.main_win = (u_xy(3, 1, 1) - u_side_win) / scale;
    const double m_tie_x = (u_xy(2, 2, 1) - u_side_tie) / scale;
    const double m_tie_y = (u_xy(2, 1, 2) - u_side_win) / scale;
    d.main_tie_a = (side_slot == 0) ? m_tie_x : m_tie_y;
    d.main_tie_b = (side_slot == 0) ? m_tie_y : m_tie_x;
    d.main_tie_all = (u_xy(2, 2, 2) - u_side_tie) / scale;
  }
  return d;
}

std::vector<Mw3BoardRanks> build_board_ranks(const std::array<std::vector<Hole>, kPlayers>& hands,
                                             std::span<const std::array<Card, 5>> boards) {
  std::vector<Mw3BoardRanks> result;
  result.reserve(boards.size());
  for (const auto& board : boards) {
    Mw3BoardRanks br;
    const BoardEval eval(std::span<const Card>(board.data(), board.size()));
    br.board_mask = eval.board_mask();
    for (int p = 0; p < kPlayers; ++p) {
      const auto& ph = hands[size_t(p)];
      const size_t n = ph.size();
      assert(n <= 65535);
      auto& ranks = br.rank[size_t(p)];
      ranks.resize(n);
      eval.rank_all(ph, ranks);
      auto& sorted = br.sorted[size_t(p)];
      sorted.reserve(n);
      for (size_t i = 0; i < n; ++i) {
        if (ranks[i] != kNoHandRank) sorted.push_back(uint16_t(i));
      }
      std::sort(sorted.begin(), sorted.end(), [&ranks](uint16_t lhs, uint16_t rhs) {
        const HandRank rl = ranks[lhs];
        const HandRank rr = ranks[rhs];
        return (rl != rr) ? (rl < rr) : (lhs < rhs);
      });
      auto& sh = br.sorted_hands[size_t(p)];
      sh.reserve(sorted.size());
      for (uint16_t idx : sorted) {
        const Hole h = ph[idx];
        sh.push_back(Mw3SortedHand{idx, ranks[idx], h.c1, h.c2, 0});
      }
    }
    result.push_back(std::move(br));
  }
  return result;
}

double compute_num_combinations(const std::array<std::vector<Hole>, kPlayers>& hands,
                                const std::array<std::vector<float>, kPlayers>& weights, CardMask board_mask) {
  const size_t n0 = hands[0].size();
  if (n0 == 0 || hands[1].empty() || hands[2].empty()) return 0.0;
  F64Workspace ws;
  ws.accum.assign(n0, 0.0);
  eval_fold_f64(hands, board_mask, 0, 1, 2, 1.0, weights[1].data(), weights[2].data(), ws.accum.data(), ws);
  double total = 0.0;
  for (size_t i = 0; i < n0; ++i) {
    total += double(weights[0][i]) * ws.accum[i];
  }
  return total;
}

std::array<std::vector<double>, kPlayers> compute_compat_weights(
    const std::array<std::vector<Hole>, kPlayers>& hands,
    const std::array<std::vector<float>, kPlayers>& weights, CardMask board_mask) {
  std::array<std::vector<double>, kPlayers> out;
  F64Workspace ws;
  for (int p = 0; p < kPlayers; ++p) {
    const auto opp = other_seats(p);
    const size_t np = hands[size_t(p)].size();
    out[size_t(p)].assign(np, 0.0);
    eval_fold_f64(hands, board_mask, p, opp[0], opp[1], 1.0, weights[size_t(opp[0])].data(),
                  weights[size_t(opp[1])].data(), out[size_t(p)].data(), ws);
  }
  return out;
}

void eval_mw3_matchups_f64(const std::array<std::vector<Hole>, kPlayers>& hands, CardMask board_mask, int trav,
                           const float* reach_a, const float* reach_b, double* out, Mw3TerminalWorkspace& ws) {
  assert(trav >= 0 && trav < kPlayers);
  const auto& hands_t = hands[size_t(trav)];
  const size_t n_t = hands_t.size();
  if (n_t == 0) return;

  const auto opp = other_seats(trav);
  const auto& hands_a = hands[size_t(opp[0])];
  const auto& hands_b = hands[size_t(opp[1])];

  size_t na_cnt = 0;
  for (size_t j = 0; j < hands_a.size(); ++j) {
    const float w = reach_a[j];
    if (w == 0.0f) continue;
    const Hole h = hands_a[j];
    if (h.mask() & board_mask) continue;
    ws.nz_a[na_cnt++] = Mw3ActiveHand{h.c1, h.c2, 0, w};
  }
  if (na_cnt == 0) {
    std::fill_n(out, n_t, 0.0);
    return;
  }

  size_t nb_cnt = 0;
  for (size_t k = 0; k < hands_b.size(); ++k) {
    const float w = reach_b[k];
    if (w == 0.0f) continue;
    const Hole h = hands_b[k];
    if (h.mask() & board_mask) continue;
    ws.nz_b[nb_cnt++] = Mw3ActiveHand{h.c1, h.c2, 0, w};
  }
  if (nb_cnt == 0) {
    std::fill_n(out, n_t, 0.0);
    return;
  }

  const std::span<const Mw3ActiveHand> nz_a(ws.nz_a.data(), na_cnt);
  const std::span<const Mw3ActiveHand> nz_b(ws.nz_b.data(), nb_cnt);

  const size_t pair_prod = na_cnt * nb_cnt;
  if (pair_prod <= 4 || (std::min(na_cnt, nb_cnt) <= 2 && n_t <= 64 && pair_prod <= 64)) {
    std::array<CardMask, 64> pair_masks;
    std::array<double, 64> pair_weights;
    size_t n_pairs = 0;
    for (const Mw3ActiveHand& ha : nz_a) {
      const CardMask ma_h = (CardMask{1} << ha.c1) | (CardMask{1} << ha.c2);
      const double wa = double(ha.w);
      for (const Mw3ActiveHand& hb : nz_b) {
        const CardMask mb_h = (CardMask{1} << hb.c1) | (CardMask{1} << hb.c2);
        if (ma_h & mb_h) continue;
        pair_masks[n_pairs] = ma_h | mb_h;
        pair_weights[n_pairs] = wa * double(hb.w);
        ++n_pairs;
      }
    }
    if (n_pairs == 0) {
      std::fill_n(out, n_t, 0.0);
      return;
    }
    for (size_t i = 0; i < n_t; ++i) {
      const CardMask mt = hands_t[i].mask();
      if (mt & board_mask) {
        out[i] = 0.0;
        continue;
      }
      double sum = 0.0;
      for (size_t p = 0; p < n_pairs; ++p) {
        if ((mt & pair_masks[p]) == 0) sum += pair_weights[p];
      }
      out[i] = std::max(0.0, sum);
    }
    return;
  }

  reset_workspace_state(ws);

  double ta = 0.0;
  uint64_t dirty_a = 0;
  for (const Mw3ActiveHand& ha : nz_a) {
    const size_t su = size_t(ha.c1);
    const size_t sv = size_t(ha.c2);
    const double wd = double(ha.w);
    ws.ma[su * kCardStride + sv] += wd;
    ws.ma[sv * kCardStride + su] += wd;
    ws.mask_a[su] |= (uint64_t{1} << sv);
    ws.mask_a[sv] |= (uint64_t{1} << su);
    dirty_a |= (uint64_t{1} << su) | (uint64_t{1} << sv);
    ws.ca[su] += wd;
    ws.ca[sv] += wd;
    ta += wd;
  }
  ws.dirty_ma = dirty_a;

  double tb = 0.0;
  uint64_t dirty_b = 0;
  for (const Mw3ActiveHand& hb : nz_b) {
    const size_t su = size_t(hb.c1);
    const size_t sv = size_t(hb.c2);
    const double wd = double(hb.w);
    ws.mb[su * kCardStride + sv] += wd;
    ws.mb[sv * kCardStride + su] += wd;
    ws.mask_b[su] |= (uint64_t{1} << sv);
    ws.mask_b[sv] |= (uint64_t{1} << su);
    dirty_b |= (uint64_t{1} << su) | (uint64_t{1} << sv);
    ws.cb[su] += wd;
    ws.cb[sv] += wd;
    tb += wd;
  }
  ws.dirty_mb = dirty_b;

  double dot_c = 0.0;
  double dot_m = 0.0;
  build_cross_terms_sparse(ws.ma, ws.mb, ws.ca, ws.cb, ws.mask_a, ws.mask_b, ws.dirty_ma, ws.dirty_mb, nz_a, nz_b,
                           ws.pmat, ws.row_sum, ws.dirty_pmat, dot_c, dot_m);

  std::array<double, kCards> diag_adj;
  build_diag_adj(ws.pmat, ws.row_sum, diag_adj);
  const double dot_diff = dot_m - dot_c;

  for (size_t i = 0; i < n_t; ++i) {
    const Hole h = hands_t[i];
    if (h.mask() & board_mask) {
      out[i] = 0.0;
    } else {
      const double w = query_pair_state_pre_diag(ws.ma, ws.mb, ws.pmat, ws.ca, ws.cb, diag_adj, ta, tb, dot_diff,
                                                 h.c1, h.c2);
      out[i] = std::max(0.0, w);
    }
  }
}

void eval_mw3_fold(const std::array<std::vector<Hole>, kPlayers>& hands, CardMask board_mask,
                   const Mw3PotDecomp& decomp, const float* reach_a, const float* reach_b, float* out,
                   Mw3TerminalWorkspace& ws) {
  const int trav = decomp.trav;
  const auto& hands_t = hands[size_t(trav)];
  const size_t n_t = hands_t.size();
  if (n_t == 0) return;
  const double pay = decomp.const_pay;
  if (pay == 0.0) {
    std::fill_n(out, n_t, 0.0f);
    return;
  }

  const auto& hands_a = hands[size_t(decomp.opp[0])];
  const auto& hands_b = hands[size_t(decomp.opp[1])];

  // Compact non-zero unblocked opponent hands first for O(1) early exit and sparse cross-terms.
  size_t na_cnt = 0;
  for (size_t j = 0; j < hands_a.size(); ++j) {
    const float w = reach_a[j];
    if (w == 0.0f) continue;
    const Hole h = hands_a[j];
    if (h.mask() & board_mask) continue;
    ws.nz_a[na_cnt++] = Mw3ActiveHand{h.c1, h.c2, 0, w};
  }
  if (na_cnt == 0) {
    std::fill_n(out, n_t, 0.0f);
    return;
  }

  size_t nb_cnt = 0;
  for (size_t k = 0; k < hands_b.size(); ++k) {
    const float w = reach_b[k];
    if (w == 0.0f) continue;
    const Hole h = hands_b[k];
    if (h.mask() & board_mask) continue;
    ws.nz_b[nb_cnt++] = Mw3ActiveHand{h.c1, h.c2, 0, w};
  }
  if (nb_cnt == 0) {
    std::fill_n(out, n_t, 0.0f);
    return;
  }

  const std::span<const Mw3ActiveHand> nz_a(ws.nz_a.data(), na_cnt);
  const std::span<const Mw3ActiveHand> nz_b(ws.nz_b.data(), nb_cnt);

  // Direct pair fast path when active pair product is tiny (skips matrix clearing and setup).
  const size_t pair_prod = na_cnt * nb_cnt;
  if (pair_prod <= 16 || (std::min(na_cnt, nb_cnt) <= 2 && n_t <= 64 && pair_prod <= 64)) {
    std::array<CardMask, 64> pair_masks;
    std::array<double, 64> pair_weights;
    size_t n_pairs = 0;
    for (const Mw3ActiveHand& ha : nz_a) {
      const CardMask ma_h = (CardMask{1} << ha.c1) | (CardMask{1} << ha.c2);
      const double wa = double(ha.w);
      for (const Mw3ActiveHand& hb : nz_b) {
        const CardMask mb_h = (CardMask{1} << hb.c1) | (CardMask{1} << hb.c2);
        if (ma_h & mb_h) continue;
        pair_masks[n_pairs] = ma_h | mb_h;
        pair_weights[n_pairs] = wa * double(hb.w);
        ++n_pairs;
      }
    }
    if (n_pairs == 0) {
      std::fill_n(out, n_t, 0.0f);
      return;
    }
    for (size_t i = 0; i < n_t; ++i) {
      const CardMask mt = hands_t[i].mask();
      if (mt & board_mask) {
        out[i] = 0.0f;
        continue;
      }
      double sum = 0.0;
      for (size_t p = 0; p < n_pairs; ++p) {
        if ((mt & pair_masks[p]) == 0) sum += pair_weights[p];
      }
      out[i] = float(pay * sum);
    }
    return;
  }

  reset_workspace_state(ws);

  double ta = 0.0;
  uint64_t dirty_a = 0;
  for (const Mw3ActiveHand& ha : nz_a) {
    const size_t su = size_t(ha.c1);
    const size_t sv = size_t(ha.c2);
    const double wd = double(ha.w);
    ws.ma[su * kCardStride + sv] += wd;
    ws.ma[sv * kCardStride + su] += wd;
    ws.mask_a[su] |= (uint64_t{1} << sv);
    ws.mask_a[sv] |= (uint64_t{1} << su);
    dirty_a |= (uint64_t{1} << su) | (uint64_t{1} << sv);
    ws.ca[su] += wd;
    ws.ca[sv] += wd;
    ta += wd;
  }
  ws.dirty_ma = dirty_a;

  double tb = 0.0;
  uint64_t dirty_b = 0;
  for (const Mw3ActiveHand& hb : nz_b) {
    const size_t su = size_t(hb.c1);
    const size_t sv = size_t(hb.c2);
    const double wd = double(hb.w);
    ws.mb[su * kCardStride + sv] += wd;
    ws.mb[sv * kCardStride + su] += wd;
    ws.mask_b[su] |= (uint64_t{1} << sv);
    ws.mask_b[sv] |= (uint64_t{1} << su);
    dirty_b |= (uint64_t{1} << su) | (uint64_t{1} << sv);
    ws.cb[su] += wd;
    ws.cb[sv] += wd;
    tb += wd;
  }
  ws.dirty_mb = dirty_b;

  double dot_c = 0.0;
  double dot_m = 0.0;
  build_cross_terms_sparse(ws.ma, ws.mb, ws.ca, ws.cb, ws.mask_a, ws.mask_b, ws.dirty_ma, ws.dirty_mb, nz_a, nz_b,
                           ws.pmat, ws.row_sum, ws.dirty_pmat, dot_c, dot_m);

  std::array<double, kCards> diag_adj;
  build_diag_adj(ws.pmat, ws.row_sum, diag_adj);
  const double dot_diff = dot_m - dot_c;

  for (size_t i = 0; i < n_t; ++i) {
    const Hole h = hands_t[i];
    if (h.mask() & board_mask) {
      out[i] = 0.0f;
    } else {
      const double w = query_pair_state_pre_diag(ws.ma, ws.mb, ws.pmat, ws.ca, ws.cb, diag_adj, ta, tb, dot_diff,
                                                 h.c1, h.c2);
      out[i] = float(pay * w);
    }
  }
}

void eval_mw3_terminal(const std::array<std::vector<Hole>, kPlayers>& hands, const Mw3BoardRanks& br,
                       const Mw3PotDecomp& decomp, const float* reach_a, const float* reach_b, float* out,
                       Mw3TerminalWorkspace& ws) {
  const int trav = decomp.trav;
  const size_t n_t = hands[size_t(trav)].size();
  if (n_t == 0) return;

  if (decomp.is_fold_only()) {
    eval_mw3_fold(hands, br.board_mask, decomp, reach_a, reach_b, out, ws);
    return;
  }

  const auto& ranks_t = br.rank[size_t(trav)];
  const auto& sorted_t = br.sorted_hands[size_t(trav)];
  if (sorted_t.empty()) {
    std::fill_n(out, n_t, 0.0f);
    return;
  }

  // Compact non-zero unblocked opponent hands in rank-sorted order; early exit if either is empty.
  const int seat_a = decomp.opp[0];
  const int seat_b = decomp.opp[1];
  const auto& sorted_a = br.sorted_hands[size_t(seat_a)];
  const auto& sorted_b = br.sorted_hands[size_t(seat_b)];

  size_t na_valid = 0;
  for (const Mw3SortedHand& sh : sorted_a) {
    const float w = reach_a[sh.idx];
    if (w == 0.0f) continue;
    ws.nz_a[na_valid++] = Mw3ActiveHand{sh.c1, sh.c2, sh.rank, w};
  }
  if (na_valid == 0) {
    std::fill_n(out, n_t, 0.0f);
    return;
  }

  size_t nb_valid = 0;
  for (const Mw3SortedHand& sh : sorted_b) {
    const float w = reach_b[sh.idx];
    if (w == 0.0f) continue;
    ws.nz_b[nb_valid++] = Mw3ActiveHand{sh.c1, sh.c2, sh.rank, w};
  }
  if (nb_valid == 0) {
    std::fill_n(out, n_t, 0.0f);
    return;
  }

  // Direct pair fast path when active opponent pair count is tiny (skips workspace clear + matrix sweep).
  if (na_valid * nb_valid <= 16) {
    std::array<CardMask, 16> pair_masks;
    std::array<double, 16> pair_weights;
    std::array<HandRank, 16> pair_ra;
    std::array<HandRank, 16> pair_rb;
    size_t n_pairs = 0;
    for (size_t ja = 0; ja < na_valid; ++ja) {
      const Mw3ActiveHand& ha = ws.nz_a[ja];
      const CardMask ma_h = (CardMask{1} << ha.c1) | (CardMask{1} << ha.c2);
      const double wa = double(ha.w);
      for (size_t kb = 0; kb < nb_valid; ++kb) {
        const Mw3ActiveHand& hb = ws.nz_b[kb];
        const CardMask mb_h = (CardMask{1} << hb.c1) | (CardMask{1} << hb.c2);
        if (ma_h & mb_h) continue;
        pair_masks[n_pairs] = ma_h | mb_h;
        pair_weights[n_pairs] = wa * double(hb.w);
        pair_ra[n_pairs] = ha.rank;
        pair_rb[n_pairs] = hb.rank;
        ++n_pairs;
      }
    }
    std::fill_n(out, n_t, 0.0f);
    if (n_pairs == 0) return;
    for (const Mw3SortedHand& ht : sorted_t) {
      const CardMask mt = (CardMask{1} << ht.c1) | (CardMask{1} << ht.c2);
      const HandRank rt = ht.rank;
      double sum = 0.0;
      for (size_t p = 0; p < n_pairs; ++p) {
        if (mt & pair_masks[p]) continue;
        double pay = decomp.const_pay;
        if (decomp.has_two_way) {
          const HandRank r_other = (decomp.two_way_opp_slot == 0) ? pair_ra[p] : pair_rb[p];
          if (rt > r_other) {
            pay += decomp.two_way_win;
          } else if (rt == r_other) {
            pay += decomp.two_way_tie;
          }
        }
        if (decomp.has_three_way) {
          const HandRank ra = pair_ra[p];
          const HandRank rb = pair_rb[p];
          const HandRank rmax = (ra >= rb) ? ra : rb;
          if (rt > rmax) {
            pay += decomp.main_win;
          } else if (rt == rmax) {
            if (ra == rb) {
              pay += decomp.main_tie_all;
            } else if (ra > rb) {
              pay += decomp.main_tie_a;
            } else {
              pay += decomp.main_tie_b;
            }
          }
        }
        sum += pair_weights[p] * pay;
      }
      out[ht.idx] = float(sum);
    }
    return;
  }

  if (ws.accum.size() < n_t) ws.accum.resize(n_t);
  std::fill_n(ws.accum.data(), n_t, 0.0);
  bool const_pay_pending = (decomp.const_pay != 0.0);
  const size_t nt_valid = sorted_t.size();

  // 1. Optional 2-way contested pot (2-live showdown or 2-way side pot in 3-way showdown).
  if (decomp.has_two_way) {
    const int cont_slot = decomp.two_way_opp_slot;
    const std::span<const Mw3ActiveHand> nz_cont =
        (cont_slot == 0) ? std::span<const Mw3ActiveHand>(ws.nz_a.data(), na_valid)
                         : std::span<const Mw3ActiveHand>(ws.nz_b.data(), nb_valid);
    const std::span<const Mw3ActiveHand> nz_block =
        (cont_slot == 0) ? std::span<const Mw3ActiveHand>(ws.nz_b.data(), nb_valid)
                         : std::span<const Mw3ActiveHand>(ws.nz_a.data(), na_valid);

    reset_workspace_state(ws);
    double ta = 0.0;
    double tb = 0.0;
    double dot_c = 0.0;
    double dot_m = 0.0;

    // Load fixed blocker into B side (A side is empty so O(|nz_block|) setup).
    uint64_t dirty_b = 0;
    for (const Mw3ActiveHand& hb : nz_block) {
      const size_t su = size_t(hb.c1);
      const size_t sv = size_t(hb.c2);
      const double wd = double(hb.w);
      ws.mb[su * kCardStride + sv] += wd;
      ws.mb[sv * kCardStride + su] += wd;
      ws.mask_b[su] |= (uint64_t{1} << sv);
      ws.mask_b[sv] |= (uint64_t{1} << su);
      dirty_b |= (uint64_t{1} << su) | (uint64_t{1} << sv);
      ws.cb[su] += wd;
      ws.cb[sv] += wd;
      tb += wd;
    }
    ws.dirty_mb = dirty_b;

    size_t it = 0;
    size_t ic = 0;
    const size_t nc_valid = nz_cont.size();

    while (it < nt_valid) {
      const HandRank rank_r = sorted_t[it].rank;
      size_t it_end = it + 1;
      while (it_end < nt_valid && sorted_t[it_end].rank == rank_r) ++it_end;

      while (ic < nc_valid && nz_cont[ic].rank < rank_r) {
        const Mw3ActiveHand& h = nz_cont[ic++];
        add_hand_a(ws, ta, dot_c, dot_m, true, h.c1, h.c2, h.w);
      }

      size_t ic_end = ic;
      while (ic_end < nc_valid && nz_cont[ic_end].rank == rank_r) ++ic_end;

      if (decomp.two_way_win != 0.0 && ic > 0) {
        for (size_t p = it; p < it_end; ++p) {
          const Mw3SortedHand& ht = sorted_t[p];
          const double w = query_pair_state_strided(ws.ma, ws.mb, ws.pmat, ws.ca, ws.cb, ws.row_sum, ta, tb, dot_c,
                                                    dot_m, ht.c1, ht.c2);
          ws.accum[ht.idx] += (decomp.two_way_win * w);
        }
      }

      if (decomp.two_way_tie != 0.0 && ic < ic_end) {
        const size_t n_eq = ic_end - ic;
        const size_t nt_eq = it_end - it;
        if (nt_eq * n_eq <= kSmallTieProd) {
          for (size_t p = it; p < it_end; ++p) {
            const Mw3SortedHand& ht = sorted_t[p];
            const CardMask mt = (CardMask{1} << ht.c1) | (CardMask{1} << ht.c2);
            double tie_sum = 0.0;
            for (size_t q = ic; q < ic_end; ++q) {
              const Mw3ActiveHand& hc = nz_cont[q];
              const CardMask mc = (CardMask{1} << hc.c1) | (CardMask{1} << hc.c2);
              if (mt & mc) continue;
              tie_sum += double(hc.w) * compat_4cards_strided(ws.mb, ws.cb, tb, ht.c1, ht.c2, hc.c1, hc.c2);
            }
            ws.accum[ht.idx] += (decomp.two_way_tie * tie_sum);
          }
        } else {
          eval_large_two_way_tie(sorted_t, it, it_end, nz_cont.subspan(ic, n_eq), ws.mb, ws.cb, ws.mask_b, ws.dirty_mb,
                                 tb, decomp.two_way_tie, ws);
        }
      }

      it = it_end;
    }

    if (const_pay_pending) {
      while (ic < nc_valid) {
        const Mw3ActiveHand& h = nz_cont[ic++];
        add_hand_a(ws, ta, dot_c, dot_m, true, h.c1, h.c2, h.w);
      }
      std::array<double, kCards> diag_adj;
      build_diag_adj(ws.pmat, ws.row_sum, diag_adj);
      const double dot_diff = dot_m - dot_c;
      for (const Mw3SortedHand& ht : sorted_t) {
        const double w = query_pair_state_pre_diag(ws.ma, ws.mb, ws.pmat, ws.ca, ws.cb, diag_adj, ta, tb, dot_diff,
                                                   ht.c1, ht.c2);
        ws.accum[ht.idx] += (decomp.const_pay * w);
      }
      const_pay_pending = false;
    }
  }

  // 2. Optional 3-way contested main pot.
  if (decomp.has_three_way) {
    reset_workspace_state(ws);
    double ta = 0.0;
    double tb = 0.0;
    double dot_c = 0.0;
    double dot_m = 0.0;

    size_t it = 0;
    size_t ia = 0;
    size_t ib = 0;

    while (it < nt_valid) {
      const HandRank rank_r = sorted_t[it].rank;
      size_t it_end = it + 1;
      while (it_end < nt_valid && sorted_t[it_end].rank == rank_r) ++it_end;

      if (ia == 0 && ib == 0) {
        // Add the larger initial prefix first while the opposite matrix is still empty (zero pmat work).
        size_t ia_lim = 0;
        while (ia_lim < na_valid && ws.nz_a[ia_lim].rank < rank_r) ++ia_lim;
        size_t ib_lim = 0;
        while (ib_lim < nb_valid && ws.nz_b[ib_lim].rank < rank_r) ++ib_lim;
        if (ib_lim > ia_lim) {
          while (ib < ib_lim) {
            const Mw3ActiveHand& h = ws.nz_b[ib++];
            add_hand_b(ws, tb, dot_c, dot_m, false, h.c1, h.c2, h.w);
          }
          while (ia < ia_lim) {
            const Mw3ActiveHand& h = ws.nz_a[ia++];
            add_hand_a(ws, ta, dot_c, dot_m, ib > 0, h.c1, h.c2, h.w);
          }
        } else {
          while (ia < ia_lim) {
            const Mw3ActiveHand& h = ws.nz_a[ia++];
            add_hand_a(ws, ta, dot_c, dot_m, false, h.c1, h.c2, h.w);
          }
          while (ib < ib_lim) {
            const Mw3ActiveHand& h = ws.nz_b[ib++];
            add_hand_b(ws, tb, dot_c, dot_m, ia > 0, h.c1, h.c2, h.w);
          }
        }
      } else {
        while (ia < na_valid && ws.nz_a[ia].rank < rank_r) {
          const Mw3ActiveHand& h = ws.nz_a[ia++];
          add_hand_a(ws, ta, dot_c, dot_m, ib > 0, h.c1, h.c2, h.w);
        }

        while (ib < nb_valid && ws.nz_b[ib].rank < rank_r) {
          const Mw3ActiveHand& h = ws.nz_b[ib++];
          add_hand_b(ws, tb, dot_c, dot_m, ia > 0, h.c1, h.c2, h.w);
        }
      }

      size_t ia_end = ia;
      while (ia_end < na_valid && ws.nz_a[ia_end].rank == rank_r) ++ia_end;

      size_t ib_end = ib;
      while (ib_end < nb_valid && ws.nz_b[ib_end].rank == rank_r) ++ib_end;

      // Outright wins: r_t > max(r_a, r_b).
      if (decomp.main_win != 0.0 && ia > 0 && ib > 0) {
        for (size_t p = it; p < it_end; ++p) {
          const Mw3SortedHand& ht = sorted_t[p];
          const double w = query_pair_state_strided(ws.ma, ws.mb, ws.pmat, ws.ca, ws.cb, ws.row_sum, ta, tb, dot_c,
                                                    dot_m, ht.c1, ht.c2);
          ws.accum[ht.idx] += (decomp.main_win * w);
        }
      }

      // 2-way tie with a: r_t == r_a > r_b.
      if (decomp.main_tie_a != 0.0 && ia < ia_end && ib > 0) {
        const size_t na_eq = ia_end - ia;
        const size_t nt_eq = it_end - it;
        if (nt_eq * na_eq <= kSmallTieProd) {
          for (size_t p = it; p < it_end; ++p) {
            const Mw3SortedHand& ht = sorted_t[p];
            const CardMask mt = (CardMask{1} << ht.c1) | (CardMask{1} << ht.c2);
            double tie_sum = 0.0;
            for (size_t q = ia; q < ia_end; ++q) {
              const Mw3ActiveHand& ha = ws.nz_a[q];
              const CardMask ma_h = (CardMask{1} << ha.c1) | (CardMask{1} << ha.c2);
              if (mt & ma_h) continue;
              tie_sum += double(ha.w) * compat_4cards_strided(ws.mb, ws.cb, tb, ht.c1, ht.c2, ha.c1, ha.c2);
            }
            ws.accum[ht.idx] += (decomp.main_tie_a * tie_sum);
          }
        } else {
          eval_large_two_way_tie(sorted_t, it, it_end, std::span<const Mw3ActiveHand>(ws.nz_a.data() + ia, na_eq),
                                 ws.mb, ws.cb, ws.mask_b, ws.dirty_mb, tb, decomp.main_tie_a, ws);
        }
      }

      // 2-way tie with b: r_t == r_b > r_a.
      if (decomp.main_tie_b != 0.0 && ib < ib_end && ia > 0) {
        const size_t nb_eq = ib_end - ib;
        const size_t nt_eq = it_end - it;
        if (nt_eq * nb_eq <= kSmallTieProd) {
          for (size_t p = it; p < it_end; ++p) {
            const Mw3SortedHand& ht = sorted_t[p];
            const CardMask mt = (CardMask{1} << ht.c1) | (CardMask{1} << ht.c2);
            double tie_sum = 0.0;
            for (size_t r = ib; r < ib_end; ++r) {
              const Mw3ActiveHand& hb = ws.nz_b[r];
              const CardMask mb_h = (CardMask{1} << hb.c1) | (CardMask{1} << hb.c2);
              if (mt & mb_h) continue;
              tie_sum += double(hb.w) * compat_4cards_strided(ws.ma, ws.ca, ta, ht.c1, ht.c2, hb.c1, hb.c2);
            }
            ws.accum[ht.idx] += (decomp.main_tie_b * tie_sum);
          }
        } else {
          eval_large_two_way_tie(sorted_t, it, it_end, std::span<const Mw3ActiveHand>(ws.nz_b.data() + ib, nb_eq),
                                 ws.ma, ws.ca, ws.mask_a, ws.dirty_ma, ta, decomp.main_tie_b, ws);
        }
      }

      // 3-way tie: r_t == r_a == r_b.
      if (decomp.main_tie_all != 0.0 && ia < ia_end && ib < ib_end) {
        const size_t na_eq = ia_end - ia;
        const size_t nb_eq = ib_end - ib;
        if (na_eq * nb_eq <= kSmallThreeWayTieProd) {
          for (size_t p = it; p < it_end; ++p) {
            const Mw3SortedHand& ht = sorted_t[p];
            const CardMask mt = (CardMask{1} << ht.c1) | (CardMask{1} << ht.c2);
            double tie_sum = 0.0;
            for (size_t q = ia; q < ia_end; ++q) {
              const Mw3ActiveHand& ha = ws.nz_a[q];
              const CardMask ma_j = (CardMask{1} << ha.c1) | (CardMask{1} << ha.c2);
              if (mt & ma_j) continue;
              const CardMask used_ta = mt | ma_j;
              double kb_sum = 0.0;
              for (size_t r = ib; r < ib_end; ++r) {
                const Mw3ActiveHand& hb = ws.nz_b[r];
                const CardMask mb_k = (CardMask{1} << hb.c1) | (CardMask{1} << hb.c2);
                if (used_ta & mb_k) continue;
                kb_sum += double(hb.w);
              }
              tie_sum += double(ha.w) * kb_sum;
            }
            ws.accum[ht.idx] += (decomp.main_tie_all * tie_sum);
          }
        } else {
          eval_large_three_way_tie(sorted_t, it, it_end, std::span<const Mw3ActiveHand>(ws.nz_a.data() + ia, na_eq),
                                   std::span<const Mw3ActiveHand>(ws.nz_b.data() + ib, nb_eq), decomp.main_tie_all, ws);
        }
      }

      it = it_end;
    }

    if (const_pay_pending) {
      while (ia < na_valid) {
        const Mw3ActiveHand& h = ws.nz_a[ia++];
        add_hand_a(ws, ta, dot_c, dot_m, ib > 0, h.c1, h.c2, h.w);
      }
      while (ib < nb_valid) {
        const Mw3ActiveHand& h = ws.nz_b[ib++];
        add_hand_b(ws, tb, dot_c, dot_m, ia > 0, h.c1, h.c2, h.w);
      }
      std::array<double, kCards> diag_adj;
      build_diag_adj(ws.pmat, ws.row_sum, diag_adj);
      const double dot_diff = dot_m - dot_c;
      for (const Mw3SortedHand& ht : sorted_t) {
        const double w = query_pair_state_pre_diag(ws.ma, ws.mb, ws.pmat, ws.ca, ws.cb, diag_adj, ta, tb, dot_diff,
                                                   ht.c1, ht.c2);
        ws.accum[ht.idx] += (decomp.const_pay * w);
      }
    }
  }

  for (size_t i = 0; i < n_t; ++i) {
    out[i] = (ranks_t[i] == kNoHandRank) ? 0.0f : float(ws.accum[i]);
  }
}

void eval_mw3_bruteforce(const spot::MultiwayTree& tree, uint32_t node, int trav, const RakeRule& rake, double scale,
                         const std::array<std::vector<Hole>, kPlayers>& hands, CardMask board_mask,
                         const Mw3BoardRanks* br, const float* reach_a, const float* reach_b, float* out,
                         Chips odd_chip_unit) {
  assert(tree.players() == kPlayers);
  assert(trav >= 0 && trav < kPlayers);
  assert(tree.is_terminal(node));
  assert(scale > 0.0);

  const std::array<int, 2> opp = other_seats(trav);
  const int a = opp[0];
  const int b = opp[1];
  const PotInput in = make_pot_input(tree, node, odd_chip_unit);
  const Chips starting_pot = tree.config().starting_pot;
  const bool showdown = std::popcount(tree.live(node)) >= 2;
  assert(!showdown || br != nullptr);
  (void)showdown;

  const CardMask eff_board = (br != nullptr) ? (board_mask | br->board_mask) : board_mask;
  const auto& hands_t = hands[size_t(trav)];
  const auto& hands_a = hands[size_t(a)];
  const auto& hands_b = hands[size_t(b)];
  const size_t n_t = hands_t.size();
  const size_t n_a = hands_a.size();
  const size_t n_b = hands_b.size();

  for (size_t i = 0; i < n_t; ++i) {
    const CardMask mi = hands_t[i].mask();
    if (mi & eff_board) {
      out[i] = 0.0f;
      continue;
    }
    double sum = 0.0;
    for (size_t j = 0; j < n_a; ++j) {
      const double wj = double(reach_a[j]);
      if (wj == 0.0) continue;
      const CardMask mj = hands_a[j].mask();
      if (mj & (eff_board | mi)) continue;
      const CardMask used_ij = eff_board | mi | mj;
      for (size_t k = 0; k < n_b; ++k) {
        const double wk = double(reach_b[k]);
        if (wk == 0.0) continue;
        const CardMask mk = hands_b[k].mask();
        if (mk & used_ij) continue;
        std::array<HandRank, kPlayers> ranks{1, 1, 1};
        if (br != nullptr) {
          ranks[size_t(trav)] = br->rank[size_t(trav)][i];
          ranks[size_t(a)] = br->rank[size_t(a)][j];
          ranks[size_t(b)] = br->rank[size_t(b)][k];
        }
        const Settlement res = settle_pots(in, ranks, rake);
        const double net = seat_net_root(res, trav, starting_pot);
        sum += (wj * wk) * (net / scale);
      }
    }
    out[i] = float(sum);
  }
}

}  // namespace gs::mw3
