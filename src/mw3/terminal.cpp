// Exact 3-way NLHE postflop terminal evaluation (Phase 1 of exact 3-way engine; PLAN §10).
//
// Evaluates folds, 2-way showdowns (with 1 folded blocker), and 3-way showdowns (with side pots,
// 2-way / 3-way ties, odd chips, and rake) in O(52 * n + 52^3) time via 52 x 52 card-pair
// inclusion-exclusion matrices in f64, plus an independent O(n^3) brute-force oracle on gs::settle_pots.
#if defined(__clang__)
#pragma clang fp contract(off)
#endif

#include "gpusolver/mw3/terminal.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace gs::mw3 {

namespace {

inline constexpr int kCards = kNumCards;
inline constexpr size_t kMatSize = size_t(kCards) * size_t(kCards);
inline constexpr size_t kSmallTieLimit = 16;
inline constexpr size_t kSmallThreeWayTieProd = 256;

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

inline void clear_workspace_matrices(Mw3TerminalWorkspace& ws) {
  ws.ma.fill(0.0);
  ws.mb.fill(0.0);
  ws.pmat.fill(0.0);
  ws.ca.fill(0.0);
  ws.cb.fill(0.0);
  ws.row_a_cb.fill(0.0);
  ws.row_b_ca.fill(0.0);
  ws.diag_p.fill(0.0);
}

// Exact compatible-pair weight sum_{j in A, k in B, {c1,c2}, j, k pairwise disjoint} w_a(j) * w_b(k).
inline double query_pair_state(const std::array<double, kMatSize>& ma, const std::array<double, kMatSize>& mb,
                               const std::array<double, kMatSize>& pmat, const std::array<double, kCards>& ca,
                               const std::array<double, kCards>& cb, const std::array<double, kCards>& row_a_cb,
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

// Exact compatible weight in a single hand set M disjoint from 4 pairwise-distinct cards {c1, c2, u, v}.
inline double compat_4cards(const std::array<double, kMatSize>& m, const std::array<double, kCards>& c, double total,
                            int c1, int c2, int u, int v) {
  const size_t s1 = size_t(c1);
  const size_t s2 = size_t(c2);
  const size_t su = size_t(u);
  const size_t sv = size_t(v);
  return total - c[s1] - c[s2] - c[su] - c[sv] + m[s1 * kCards + s2] + m[s1 * kCards + su] + m[s1 * kCards + sv] +
         m[s2 * kCards + su] + m[s2 * kCards + sv] + m[su * kCards + sv];
}

// Builds cross-terms (pmat, row_a_cb, row_b_ca, dot_c, dot_m) from populated symmetric matrices (ma, ca) and (mb, cb).
inline void build_cross_terms(const std::array<double, kMatSize>& ma, const std::array<double, kMatSize>& mb,
                              const std::array<double, kCards>& ca, const std::array<double, kCards>& cb,
                              std::array<double, kMatSize>& pmat, std::array<double, kCards>& row_a_cb,
                              std::array<double, kCards>& row_b_ca, double& dot_c, double& dot_m) {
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

// Incremental O(52) update adding hand {u, v} with weight w to the A side of ws.
inline void add_hand_a(Mw3TerminalWorkspace& ws, double& ta, double& dot_c, double& dot_m, bool has_b, int u, int v,
                       double w) {
  const size_t su = size_t(u);
  const size_t sv = size_t(v);
  if (has_b) {
    dot_c += w * (ws.cb[su] + ws.cb[sv]);
    dot_m += w * ws.mb[su * kCards + sv];
    ws.row_a_cb[su] += w * ws.cb[sv];
    ws.row_a_cb[sv] += w * ws.cb[su];
    const double* mb_u = &ws.mb[su * kCards];
    const double* mb_v = &ws.mb[sv * kCards];
    double* p_u = &ws.pmat[su * kCards];
    double* p_v = &ws.pmat[sv * kCards];
    for (int x = 0; x < kCards; ++x) {
      const size_t sx = size_t(x);
      ws.row_b_ca[sx] += w * (mb_u[sx] + mb_v[sx]);
      p_u[sx] += w * mb_v[sx];
      p_v[sx] += w * mb_u[sx];
    }
  }
  ws.ma[su * kCards + sv] += w;
  ws.ma[sv * kCards + su] += w;
  ws.ca[su] += w;
  ws.ca[sv] += w;
  ta += w;
}

// Incremental O(52) update adding hand {u, v} with weight w to the B side of ws.
inline void add_hand_b(Mw3TerminalWorkspace& ws, double& tb, double& dot_c, double& dot_m, bool has_a, int u, int v,
                       double w) {
  const size_t su = size_t(u);
  const size_t sv = size_t(v);
  if (has_a) {
    dot_c += w * (ws.ca[su] + ws.ca[sv]);
    dot_m += w * ws.ma[su * kCards + sv];
    ws.row_b_ca[su] += w * ws.ca[sv];
    ws.row_b_ca[sv] += w * ws.ca[su];
    const double* ma_u = &ws.ma[su * kCards];
    const double* ma_v = &ws.ma[sv * kCards];
    for (int x = 0; x < kCards; ++x) {
      const size_t sx = size_t(x);
      ws.row_a_cb[sx] += w * (ma_u[sx] + ma_v[sx]);
      ws.pmat[sx * kCards + su] += w * ma_v[sx];
      ws.pmat[sx * kCards + sv] += w * ma_u[sx];
    }
  }
  ws.mb[su * kCards + sv] += w;
  ws.mb[sv * kCards + su] += w;
  ws.cb[su] += w;
  ws.cb[sv] += w;
  tb += w;
}

// Accumulates coeff * compat_pairs(h_t; eq_group, fixed_m) for all h_t in sorted_t[it..it_end)
// when the equal-rank group is large (> kSmallTieLimit).
void eval_large_two_way_tie(const std::vector<Hole>& hands_t, const std::vector<uint16_t>& sorted_t, size_t it,
                            size_t it_end, const std::vector<Hole>& hands_eq, const std::vector<uint16_t>& sorted_eq,
                            size_t ieq, size_t ieq_end, const float* reach_eq,
                            const std::array<double, kMatSize>& fixed_m, const std::array<double, kCards>& fixed_c,
                            double fixed_t, double coeff, std::vector<double>& accum) {
  std::array<double, kMatSize> ma_eq{};
  std::array<double, kCards> ca_eq{};
  double ta_eq = 0.0;
  bool any_eq = false;
  for (size_t q = ieq; q < ieq_end; ++q) {
    const uint16_t j = sorted_eq[q];
    const double w = double(reach_eq[j]);
    if (w == 0.0) continue;
    const Hole h = hands_eq[j];
    const size_t su = size_t(h.c1);
    const size_t sv = size_t(h.c2);
    ma_eq[su * kCards + sv] += w;
    ma_eq[sv * kCards + su] += w;
    ca_eq[su] += w;
    ca_eq[sv] += w;
    ta_eq += w;
    any_eq = true;
  }
  if (!any_eq) return;

  std::array<double, kMatSize> pmat_eq;
  std::array<double, kCards> row_a_cb_eq{};
  std::array<double, kCards> row_b_ca_eq{};
  double dot_c_eq = 0.0;
  double dot_m_eq = 0.0;
  build_cross_terms(ma_eq, fixed_m, ca_eq, fixed_c, pmat_eq, row_a_cb_eq, row_b_ca_eq, dot_c_eq, dot_m_eq);

  for (size_t p = it; p < it_end; ++p) {
    const uint16_t idx = sorted_t[p];
    const Hole ht = hands_t[idx];
    const double w = query_pair_state(ma_eq, fixed_m, pmat_eq, ca_eq, fixed_c, row_a_cb_eq, row_b_ca_eq, ta_eq,
                                      fixed_t, dot_c_eq, dot_m_eq, ht.c1, ht.c2);
    accum[idx] += coeff * w;
  }
}

// Accumulates coeff * compat_pairs(h_t; A_eq, B_eq) for all h_t in sorted_t[it..it_end)
// when |A_eq| * |B_eq| > kSmallThreeWayTieProd.
void eval_large_three_way_tie(const std::vector<Hole>& hands_t, const std::vector<uint16_t>& sorted_t, size_t it,
                              size_t it_end, const std::vector<Hole>& hands_a, const std::vector<uint16_t>& sorted_a,
                              size_t ia, size_t ia_end, const float* reach_a, const std::vector<Hole>& hands_b,
                              const std::vector<uint16_t>& sorted_b, size_t ib, size_t ib_end, const float* reach_b,
                              double coeff, std::vector<double>& accum) {
  std::array<double, kMatSize> ma_eq{};
  std::array<double, kCards> ca_eq{};
  double ta_eq = 0.0;
  bool any_a = false;
  for (size_t q = ia; q < ia_end; ++q) {
    const uint16_t j = sorted_a[q];
    const double w = double(reach_a[j]);
    if (w == 0.0) continue;
    const Hole h = hands_a[j];
    const size_t su = size_t(h.c1);
    const size_t sv = size_t(h.c2);
    ma_eq[su * kCards + sv] += w;
    ma_eq[sv * kCards + su] += w;
    ca_eq[su] += w;
    ca_eq[sv] += w;
    ta_eq += w;
    any_a = true;
  }
  if (!any_a) return;

  std::array<double, kMatSize> mb_eq{};
  std::array<double, kCards> cb_eq{};
  double tb_eq = 0.0;
  bool any_b = false;
  for (size_t r = ib; r < ib_end; ++r) {
    const uint16_t k = sorted_b[r];
    const double w = double(reach_b[k]);
    if (w == 0.0) continue;
    const Hole h = hands_b[k];
    const size_t su = size_t(h.c1);
    const size_t sv = size_t(h.c2);
    mb_eq[su * kCards + sv] += w;
    mb_eq[sv * kCards + su] += w;
    cb_eq[su] += w;
    cb_eq[sv] += w;
    tb_eq += w;
    any_b = true;
  }
  if (!any_b) return;

  std::array<double, kMatSize> pmat_eq;
  std::array<double, kCards> row_a_cb_eq{};
  std::array<double, kCards> row_b_ca_eq{};
  double dot_c_eq = 0.0;
  double dot_m_eq = 0.0;
  build_cross_terms(ma_eq, mb_eq, ca_eq, cb_eq, pmat_eq, row_a_cb_eq, row_b_ca_eq, dot_c_eq, dot_m_eq);

  for (size_t p = it; p < it_end; ++p) {
    const uint16_t idx = sorted_t[p];
    const Hole ht = hands_t[idx];
    const double w = query_pair_state(ma_eq, mb_eq, pmat_eq, ca_eq, cb_eq, row_a_cb_eq, row_b_ca_eq, ta_eq, tb_eq,
                                      dot_c_eq, dot_m_eq, ht.c1, ht.c2);
    accum[idx] += coeff * w;
  }
}

void eval_fold_f64(const std::array<std::vector<Hole>, kPlayers>& hands, CardMask board_mask, int trav, int a, int b,
                   double pay, const float* reach_a, const float* reach_b, double* out, Mw3TerminalWorkspace& ws) {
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
  build_cross_terms(ws.ma, ws.mb, ws.ca, ws.cb, ws.pmat, ws.row_a_cb, ws.row_b_ca, dot_c, dot_m);

  for (size_t i = 0; i < n_t; ++i) {
    const Hole h = hands_t[i];
    if (h.mask() & board_mask) {
      out[i] = 0.0;
    } else {
      const double w = query_pair_state(ws.ma, ws.mb, ws.pmat, ws.ca, ws.cb, ws.row_a_cb, ws.row_b_ca, ta, tb, dot_c,
                                        dot_m, h.c1, h.c2);
      out[i] = pay * w;
    }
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
    }
    result.push_back(std::move(br));
  }
  return result;
}

double compute_num_combinations(const std::array<std::vector<Hole>, kPlayers>& hands,
                                const std::array<std::vector<float>, kPlayers>& weights, CardMask board_mask) {
  const size_t n0 = hands[0].size();
  if (n0 == 0 || hands[1].empty() || hands[2].empty()) return 0.0;
  Mw3TerminalWorkspace ws;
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
  Mw3TerminalWorkspace ws;
  for (int p = 0; p < kPlayers; ++p) {
    const auto opp = other_seats(p);
    const size_t np = hands[size_t(p)].size();
    out[size_t(p)].assign(np, 0.0);
    eval_fold_f64(hands, board_mask, p, opp[0], opp[1], 1.0, weights[size_t(opp[0])].data(),
                  weights[size_t(opp[1])].data(), out[size_t(p)].data(), ws);
  }
  return out;
}

void eval_mw3_fold(const std::array<std::vector<Hole>, kPlayers>& hands, CardMask board_mask,
                   const Mw3PotDecomp& decomp, const float* reach_a, const float* reach_b, float* out,
                   Mw3TerminalWorkspace& ws) {
  const int trav = decomp.trav;
  const size_t n_t = hands[size_t(trav)].size();
  if (n_t == 0) return;
  if (decomp.const_pay == 0.0) {
    std::fill_n(out, n_t, 0.0f);
    return;
  }
  ws.accum.resize(n_t);
  eval_fold_f64(hands, board_mask, trav, decomp.opp[0], decomp.opp[1], decomp.const_pay, reach_a, reach_b,
                ws.accum.data(), ws);
  for (size_t i = 0; i < n_t; ++i) {
    out[i] = float(ws.accum[i]);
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

  const auto& hands_t = hands[size_t(trav)];
  const auto& ranks_t = br.rank[size_t(trav)];
  const auto& sorted_t = br.sorted[size_t(trav)];
  if (sorted_t.empty()) {
    std::fill_n(out, n_t, 0.0f);
    return;
  }

  ws.accum.assign(n_t, 0.0);
  bool const_pay_pending = (decomp.const_pay != 0.0);

  // 1. Optional 2-way contested pot (2-live showdown or 2-way side pot in 3-way showdown).
  if (decomp.has_two_way) {
    const int cont_slot = decomp.two_way_opp_slot;
    const int cont_seat = decomp.opp[size_t(cont_slot)];
    const int block_seat = decomp.opp[size_t(1 - cont_slot)];
    const float* reach_cont = (cont_slot == 0) ? reach_a : reach_b;
    const float* reach_block = (cont_slot == 0) ? reach_b : reach_a;
    const auto& hands_c = hands[size_t(cont_seat)];
    const auto& ranks_c = br.rank[size_t(cont_seat)];
    const auto& sorted_c = br.sorted[size_t(cont_seat)];
    const auto& hands_blk = hands[size_t(block_seat)];
    const auto& sorted_blk = br.sorted[size_t(block_seat)];

    clear_workspace_matrices(ws);
    double ta = 0.0;
    double tb = 0.0;
    double dot_c = 0.0;
    double dot_m = 0.0;

    // Load fixed blocker into B side (A side is empty so O(n) setup).
    bool any_block = false;
    for (uint16_t k : sorted_blk) {
      const double w = double(reach_block[k]);
      if (w == 0.0) continue;
      const Hole h = hands_blk[k];
      const size_t su = size_t(h.c1);
      const size_t sv = size_t(h.c2);
      ws.mb[su * kCards + sv] += w;
      ws.mb[sv * kCards + su] += w;
      ws.cb[su] += w;
      ws.cb[sv] += w;
      tb += w;
      any_block = true;
    }
    if (!any_block) {
      // Blocker opponent has zero unblocked reach: every compatible triple has weight 0.
      std::fill_n(out, n_t, 0.0f);
      return;
    }

    bool any_cont = false;
    size_t it = 0;
    size_t ic = 0;
    const size_t nt_valid = sorted_t.size();
    const size_t nc_valid = sorted_c.size();

    while (it < nt_valid) {
      const HandRank rank_r = ranks_t[sorted_t[it]];
      size_t it_end = it + 1;
      while (it_end < nt_valid && ranks_t[sorted_t[it_end]] == rank_r) ++it_end;

      while (ic < nc_valid && ranks_c[sorted_c[ic]] < rank_r) {
        const uint16_t j = sorted_c[ic++];
        const double w = double(reach_cont[j]);
        if (w == 0.0) continue;
        const Hole h = hands_c[j];
        add_hand_a(ws, ta, dot_c, dot_m, true, h.c1, h.c2, w);
        any_cont = true;
      }

      size_t ic_end = ic;
      while (ic_end < nc_valid && ranks_c[sorted_c[ic_end]] == rank_r) ++ic_end;

      if (decomp.two_way_win != 0.0 && any_cont) {
        for (size_t p = it; p < it_end; ++p) {
          const uint16_t idx = sorted_t[p];
          const Hole ht = hands_t[idx];
          const double w = query_pair_state(ws.ma, ws.mb, ws.pmat, ws.ca, ws.cb, ws.row_a_cb, ws.row_b_ca, ta, tb,
                                            dot_c, dot_m, ht.c1, ht.c2);
          ws.accum[idx] += decomp.two_way_win * w;
        }
      }

      if (decomp.two_way_tie != 0.0 && ic < ic_end) {
        const size_t n_eq = ic_end - ic;
        if (n_eq <= kSmallTieLimit) {
          for (size_t p = it; p < it_end; ++p) {
            const uint16_t idx = sorted_t[p];
            const Hole ht = hands_t[idx];
            const CardMask mt = ht.mask();
            double tie_sum = 0.0;
            for (size_t q = ic; q < ic_end; ++q) {
              const uint16_t j = sorted_c[q];
              const double wj = double(reach_cont[j]);
              if (wj == 0.0) continue;
              const Hole hc = hands_c[j];
              if (mt & hc.mask()) continue;
              tie_sum += wj * compat_4cards(ws.mb, ws.cb, tb, ht.c1, ht.c2, hc.c1, hc.c2);
            }
            ws.accum[idx] += decomp.two_way_tie * tie_sum;
          }
        } else {
          eval_large_two_way_tie(hands_t, sorted_t, it, it_end, hands_c, sorted_c, ic, ic_end, reach_cont, ws.mb,
                                 ws.cb, tb, decomp.two_way_tie, ws.accum);
        }
      }

      it = it_end;
    }

    if (const_pay_pending) {
      while (ic < nc_valid) {
        const uint16_t j = sorted_c[ic++];
        const double w = double(reach_cont[j]);
        if (w == 0.0) continue;
        const Hole h = hands_c[j];
        add_hand_a(ws, ta, dot_c, dot_m, true, h.c1, h.c2, w);
        any_cont = true;
      }
      if (any_cont) {
        for (uint16_t idx : sorted_t) {
          const Hole ht = hands_t[idx];
          const double w = query_pair_state(ws.ma, ws.mb, ws.pmat, ws.ca, ws.cb, ws.row_a_cb, ws.row_b_ca, ta, tb,
                                            dot_c, dot_m, ht.c1, ht.c2);
          ws.accum[idx] += decomp.const_pay * w;
        }
      }
      const_pay_pending = false;
    }
  }

  // 2. Optional 3-way contested main pot.
  if (decomp.has_three_way) {
    const int a = decomp.opp[0];
    const int b = decomp.opp[1];
    const auto& hands_a = hands[size_t(a)];
    const auto& hands_b = hands[size_t(b)];
    const auto& ranks_a = br.rank[size_t(a)];
    const auto& ranks_b = br.rank[size_t(b)];
    const auto& sorted_a = br.sorted[size_t(a)];
    const auto& sorted_b = br.sorted[size_t(b)];

    clear_workspace_matrices(ws);
    double ta = 0.0;
    double tb = 0.0;
    double dot_c = 0.0;
    double dot_m = 0.0;
    bool any_a = false;
    bool any_b = false;

    size_t it = 0;
    size_t ia = 0;
    size_t ib = 0;
    const size_t nt_valid = sorted_t.size();
    const size_t na_valid = sorted_a.size();
    const size_t nb_valid = sorted_b.size();

    while (it < nt_valid) {
      const HandRank rank_r = ranks_t[sorted_t[it]];
      size_t it_end = it + 1;
      while (it_end < nt_valid && ranks_t[sorted_t[it_end]] == rank_r) ++it_end;

      while (ia < na_valid && ranks_a[sorted_a[ia]] < rank_r) {
        const uint16_t j = sorted_a[ia++];
        const double w = double(reach_a[j]);
        if (w == 0.0) continue;
        const Hole h = hands_a[j];
        add_hand_a(ws, ta, dot_c, dot_m, any_b, h.c1, h.c2, w);
        any_a = true;
      }

      while (ib < nb_valid && ranks_b[sorted_b[ib]] < rank_r) {
        const uint16_t k = sorted_b[ib++];
        const double w = double(reach_b[k]);
        if (w == 0.0) continue;
        const Hole h = hands_b[k];
        add_hand_b(ws, tb, dot_c, dot_m, any_a, h.c1, h.c2, w);
        any_b = true;
      }

      size_t ia_end = ia;
      while (ia_end < na_valid && ranks_a[sorted_a[ia_end]] == rank_r) ++ia_end;

      size_t ib_end = ib;
      while (ib_end < nb_valid && ranks_b[sorted_b[ib_end]] == rank_r) ++ib_end;

      // Outright wins: r_t > max(r_a, r_b).
      if (decomp.main_win != 0.0 && any_a && any_b) {
        for (size_t p = it; p < it_end; ++p) {
          const uint16_t idx = sorted_t[p];
          const Hole ht = hands_t[idx];
          const double w = query_pair_state(ws.ma, ws.mb, ws.pmat, ws.ca, ws.cb, ws.row_a_cb, ws.row_b_ca, ta, tb,
                                            dot_c, dot_m, ht.c1, ht.c2);
          ws.accum[idx] += decomp.main_win * w;
        }
      }

      // 2-way tie with a: r_t == r_a > r_b.
      if (decomp.main_tie_a != 0.0 && ia < ia_end && any_b) {
        const size_t na_eq = ia_end - ia;
        if (na_eq <= kSmallTieLimit) {
          for (size_t p = it; p < it_end; ++p) {
            const uint16_t idx = sorted_t[p];
            const Hole ht = hands_t[idx];
            const CardMask mt = ht.mask();
            double tie_sum = 0.0;
            for (size_t q = ia; q < ia_end; ++q) {
              const uint16_t j = sorted_a[q];
              const double wj = double(reach_a[j]);
              if (wj == 0.0) continue;
              const Hole ha = hands_a[j];
              if (mt & ha.mask()) continue;
              tie_sum += wj * compat_4cards(ws.mb, ws.cb, tb, ht.c1, ht.c2, ha.c1, ha.c2);
            }
            ws.accum[idx] += decomp.main_tie_a * tie_sum;
          }
        } else {
          eval_large_two_way_tie(hands_t, sorted_t, it, it_end, hands_a, sorted_a, ia, ia_end, reach_a, ws.mb, ws.cb,
                                 tb, decomp.main_tie_a, ws.accum);
        }
      }

      // 2-way tie with b: r_t == r_b > r_a.
      if (decomp.main_tie_b != 0.0 && ib < ib_end && any_a) {
        const size_t nb_eq = ib_end - ib;
        if (nb_eq <= kSmallTieLimit) {
          for (size_t p = it; p < it_end; ++p) {
            const uint16_t idx = sorted_t[p];
            const Hole ht = hands_t[idx];
            const CardMask mt = ht.mask();
            double tie_sum = 0.0;
            for (size_t r = ib; r < ib_end; ++r) {
              const uint16_t k = sorted_b[r];
              const double wk = double(reach_b[k]);
              if (wk == 0.0) continue;
              const Hole hb = hands_b[k];
              if (mt & hb.mask()) continue;
              tie_sum += wk * compat_4cards(ws.ma, ws.ca, ta, ht.c1, ht.c2, hb.c1, hb.c2);
            }
            ws.accum[idx] += decomp.main_tie_b * tie_sum;
          }
        } else {
          eval_large_two_way_tie(hands_t, sorted_t, it, it_end, hands_b, sorted_b, ib, ib_end, reach_b, ws.ma, ws.ca,
                                 ta, decomp.main_tie_b, ws.accum);
        }
      }

      // 3-way tie: r_t == r_a == r_b.
      if (decomp.main_tie_all != 0.0 && ia < ia_end && ib < ib_end) {
        const size_t na_eq = ia_end - ia;
        const size_t nb_eq = ib_end - ib;
        if (na_eq * nb_eq <= kSmallThreeWayTieProd) {
          for (size_t p = it; p < it_end; ++p) {
            const uint16_t idx = sorted_t[p];
            const CardMask mt = hands_t[idx].mask();
            double tie_sum = 0.0;
            for (size_t q = ia; q < ia_end; ++q) {
              const uint16_t j = sorted_a[q];
              const double wj = double(reach_a[j]);
              if (wj == 0.0) continue;
              const CardMask ma_j = hands_a[j].mask();
              if (mt & ma_j) continue;
              const CardMask used_ta = mt | ma_j;
              double kb_sum = 0.0;
              for (size_t r = ib; r < ib_end; ++r) {
                const uint16_t k = sorted_b[r];
                const double wk = double(reach_b[k]);
                if (wk == 0.0) continue;
                if (used_ta & hands_b[k].mask()) continue;
                kb_sum += wk;
              }
              tie_sum += wj * kb_sum;
            }
            ws.accum[idx] += decomp.main_tie_all * tie_sum;
          }
        } else {
          eval_large_three_way_tie(hands_t, sorted_t, it, it_end, hands_a, sorted_a, ia, ia_end, reach_a, hands_b,
                                   sorted_b, ib, ib_end, reach_b, decomp.main_tie_all, ws.accum);
        }
      }

      it = it_end;
    }

    if (const_pay_pending) {
      while (ia < na_valid) {
        const uint16_t j = sorted_a[ia++];
        const double w = double(reach_a[j]);
        if (w == 0.0) continue;
        const Hole h = hands_a[j];
        add_hand_a(ws, ta, dot_c, dot_m, any_b, h.c1, h.c2, w);
        any_a = true;
      }
      while (ib < nb_valid) {
        const uint16_t k = sorted_b[ib++];
        const double w = double(reach_b[k]);
        if (w == 0.0) continue;
        const Hole h = hands_b[k];
        add_hand_b(ws, tb, dot_c, dot_m, any_a, h.c1, h.c2, w);
        any_b = true;
      }
      if (any_a && any_b) {
        for (uint16_t idx : sorted_t) {
          const Hole ht = hands_t[idx];
          const double w = query_pair_state(ws.ma, ws.mb, ws.pmat, ws.ca, ws.cb, ws.row_a_cb, ws.row_b_ca, ta, tb,
                                            dot_c, dot_m, ht.c1, ht.c2);
          ws.accum[idx] += decomp.const_pay * w;
        }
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
