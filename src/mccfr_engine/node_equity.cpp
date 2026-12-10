// UA1: showdown equity and matchups at a blueprint postflop node (node_equity.hpp).
#include "mccfr_engine/node_equity.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs::mccfr_engine {

namespace {

CardMask mask_of_board(std::span<const Card> board) {
  if (board.size() < 3 || board.size() > 5) throw std::invalid_argument("showdown equity: a board of 3 to 5 cards");
  CardMask m = 0;
  for (Card c : board) {
    if (c >= kNumCards || (m & card_bit(c))) throw std::invalid_argument("showdown equity: invalid or repeated card");
    m |= card_bit(c);
  }
  return m;
}

}  // namespace

void board_matchups(std::span<const Card> board, std::span<const float, kNumCombos> opp,
                    std::span<float, kNumCombos> matchups) {
  const CardMask bm = mask_of_board(board);
  double total = 0;
  std::array<double, kNumCards> per_card{};
  for (int d = 0; d < kNumCombos; ++d) {
    const double p = opp[size_t(d)];
    if (!(p > 0) || (combo_mask(d) & bm)) continue;
    const Hole h = combo_hole(d);
    total += p;
    per_card[h.c1] += p;
    per_card[h.c2] += p;
  }
  for (int c = 0; c < kNumCombos; ++c) {
    if (combo_mask(c) & bm) {
      matchups[size_t(c)] = 0.f;
      continue;
    }
    const Hole h = combo_hole(c);
    const double self = opp[size_t(c)] > 0 ? double(opp[size_t(c)]) : 0.0;  // added back: removed twice
    matchups[size_t(c)] = float(std::max(0.0, total - per_card[h.c1] - per_card[h.c2] + self));
  }
}

void showdown_equity(std::span<const Card> board, std::span<const float, kNumCombos> opp,
                     std::span<float, kNumCombos> equity) {
  const CardMask bm = mask_of_board(board);
  const int k = 5 - int(board.size());  // cards still to come
  std::vector<Card> deck;
  for (int c = 0; c < kNumCards; ++c)
    if (!(bm & card_bit(Card(c)))) deck.push_back(Card(c));
  // Every runout of the remaining deck; a (hero, opponent) pair is valid on C(|deck| - 4, k) of them, so each
  // runout weighs 1 / C(|deck| - 4, k) and a pair's weights sum to 1 (node_values.cpp: 1/44 per river card on a
  // turn, 2 / (45 x 44) per flop runout).
  const double nd = double(deck.size()) - 4;
  const double prob = k == 0 ? 1.0 : k == 1 ? 1.0 / nd : 2.0 / (nd * (nd - 1));
  std::vector<double> acc(size_t(kNumCombos), 0.0);
  std::vector<std::pair<HandRank, int>> order;  // (rank, combo) of the combos valid on the full board
  order.reserve(size_t(kNumCombos));
  std::array<Card, 5> full{};
  std::copy(board.begin(), board.end(), full.begin());
  auto sweep = [&](CardMask full_mask) {
    const BoardEval be(std::span<const Card>(full.data(), 5));
    order.clear();
    for (int c = 0; c < kNumCombos; ++c)
      if (!(combo_mask(c) & full_mask)) order.emplace_back(be.rank(combo_hole(c)), c);
    std::sort(order.begin(), order.end());
    // Wins: the opponent's reach on lower ranks, less the combos sharing a card with the hero's (per-card bins;
    // a hero combo never shares both cards with a different lower combo, and its own combo is not lower).
    std::array<double, kNumCards> bins{};
    double sum = 0;
    size_t j = 0;
    for (size_t i = 0; i < order.size(); ++i) {
      const auto [r, c] = order[i];
      while (j < order.size() && order[j].first < r) {
        const int o = order[j++].second;
        const double p = opp[size_t(o)];
        if (!(p > 0)) continue;
        const Hole h = combo_hole(o);
        sum += p;
        bins[h.c1] += p;
        bins[h.c2] += p;
      }
      const Hole h = combo_hole(c);
      acc[size_t(c)] += prob * (sum - bins[h.c1] - bins[h.c2]);
    }
    bins.fill(0);
    sum = 0;
    size_t m = order.size();
    for (size_t i = order.size(); i-- > 0;) {  // losses: the opponent's reach on higher ranks
      const auto [r, c] = order[i];
      while (m > 0 && order[m - 1].first > r) {
        const int o = order[--m].second;
        const double p = opp[size_t(o)];
        if (!(p > 0)) continue;
        const Hole h = combo_hole(o);
        sum += p;
        bins[h.c1] += p;
        bins[h.c2] += p;
      }
      const Hole h = combo_hole(c);
      acc[size_t(c)] -= prob * (sum - bins[h.c1] - bins[h.c2]);
    }
  };
  if (k == 0) {
    sweep(bm);
  } else if (k == 1) {
    for (Card t : deck) {
      full[4] = t;
      sweep(bm | card_bit(t));
    }
  } else {
    for (size_t a = 0; a < deck.size(); ++a)
      for (size_t b = a + 1; b < deck.size(); ++b) {
        full[3] = deck[a];
        full[4] = deck[b];
        sweep(bm | card_bit(deck[a]) | card_bit(deck[b]));
      }
  }
  std::array<float, kNumCombos> m{};
  board_matchups(board, opp, m);
  for (int c = 0; c < kNumCombos; ++c) {
    const double mc = m[size_t(c)];
    equity[size_t(c)] = mc > 0 ? float(std::clamp(0.5 + 0.5 * acc[size_t(c)] / mc, 0.0, 1.0)) : 0.f;
  }
}

// ---- UA4: pots of three ----------------------------------------------------------------------------------------
//
// For a hero combo h and two other seats a, b with class weights F (of a's hands) and G (of b's), the joint weight
// of the pairs (x, y) with x in F, y in G, both off h and the board and disjoint from each other, is
//   P(F, G; h) = T_F(h) T_G(h) - [ sum over cards z off h of F_z(h) G_z(h) - D_FG(h) ]
// with T_F(h) the weight of F off h, F_z(h) the weight of F on card z off h, and D_FG(h) the sum of F(c) G(c) over
// combos c off h (a pair holding the same combo is counted at both its cards by the per-card sum, so once is taken
// back; pairs sharing one card are counted once). The classes are taken relative to the hero's rank on a full
// board: lower, tied, or all. A hero's share against two live hands is then
//   P(lt, lt) + (P(eq, lt) + P(lt, eq)) / 2 + P(eq, eq) / 3,
// and against one live hand a and one dead hand b, P(lt, all) + P(eq, all) / 2; the joint weight is P(all, all).

namespace {

using Bins = std::array<double, kNumCards>;

// Sums over a class of combos for the two other seats a and b: their weights, per card, and the product a(c) b(c)
// of the same combo, also per card.
struct Cum {
  double sa = 0, sb = 0, pab = 0;
  Bins ca{}, cb{}, pc{};
  void add(int c, double a, double b) {
    const Hole h = combo_hole(c);
    sa += a;
    sb += b;
    ca[h.c1] += a;
    ca[h.c2] += a;
    cb[h.c1] += b;
    cb[h.c2] += b;
    const double ab = a * b;
    pab += ab;
    pc[h.c1] += ab;
    pc[h.c2] += ab;
  }
  void clear_cards(int c) {
    const Hole h = combo_hole(c);
    ca[h.c1] = ca[h.c2] = cb[h.c1] = cb[h.c2] = pc[h.c1] = pc[h.c2] = 0;
  }
  void clear_sums() { sa = sb = pab = 0; }
};

// One full board (mask `full`): adds every hero combo's share (num) and joint weight (den) for hero seat `hs`
// against the seats `a` (live) and `b` (live when b_live, else a dead hand). Scratch vectors are the caller's.
void sweep3(const BoardEval& be, CardMask full, const std::array<const float*, 3>& r, int hs, int a, int b, bool b_live,
            double* num, double* den, std::vector<std::pair<HandRank, int>>& order, std::vector<HandRank>& rank_of,
            std::vector<double>& wa, std::vector<double>& wb) {
  order.clear();
  for (int c = 0; c < kNumCombos; ++c) {
    if (combo_mask(c) & full) {
      wa[size_t(c)] = wb[size_t(c)] = 0;
      rank_of[size_t(c)] = kNoHandRank;
      continue;
    }
    const HandRank rk = be.rank(combo_hole(c));
    rank_of[size_t(c)] = rk;
    order.emplace_back(rk, c);
    const double x = r[size_t(a)][c], y = r[size_t(b)][c];
    wa[size_t(c)] = x > 0 ? x : 0;
    wb[size_t(c)] = y > 0 ? y : 0;
  }
  std::sort(order.begin(), order.end());
  Cum all, lt, eq;
  for (const auto& [rk, c] : order) all.add(c, wa[size_t(c)], wb[size_t(c)]);
  const float* hero = r[size_t(hs)];
  for (size_t i = 0; i < order.size();) {
    size_t j = i;
    while (j < order.size() && order[j].first == order[i].first) ++j;
    for (size_t k = i; k < j; ++k) eq.add(order[k].second, wa[size_t(order[k].second)], wb[size_t(order[k].second)]);
    const HandRank rh = order[i].first;
    for (size_t k = i; k < j; ++k) {
      const int c = order[k].second;
      if (!(hero[c] > 0)) continue;
      const Hole h = combo_hole(c);
      // Class weights off h: S - C[h1] - C[h2], plus the hero's own combo where the class holds it (tied, all).
      const double ah = wa[size_t(c)], bh = wb[size_t(c)];
      const double ta_lt = lt.sa - lt.ca[h.c1] - lt.ca[h.c2];
      const double tb_lt = lt.sb - lt.cb[h.c1] - lt.cb[h.c2];
      const double ta_eq = eq.sa - eq.ca[h.c1] - eq.ca[h.c2] + ah;
      const double tb_eq = eq.sb - eq.cb[h.c1] - eq.cb[h.c2] + bh;
      const double ta_all = all.sa - all.ca[h.c1] - all.ca[h.c2] + ah;
      const double tb_all = all.sb - all.cb[h.c1] - all.cb[h.c2] + bh;
      // D per class intersection (lower and tied never meet).
      const double d_lt = lt.pab - lt.pc[h.c1] - lt.pc[h.c2];
      const double d_eq = eq.pab - eq.pc[h.c1] - eq.pc[h.c2] + ah * bh;
      const double d_all = all.pab - all.pc[h.c1] - all.pc[h.c2] + ah * bh;
      // Per card z off h and the board: the class weight on z without the combos {z, h1} and {z, h2}.
      double o_ltlt = 0, o_eqlt = 0, o_lteq = 0, o_eqeq = 0, o_ltall = 0, o_eqall = 0, o_allall = 0;
      for (int z = 0; z < kNumCards; ++z) {
        if (z == h.c1 || z == h.c2 || ((full >> z) & 1)) continue;
        const int x1 = combo_index(Card(z), h.c1), x2 = combo_index(Card(z), h.c2);
        const HandRank r1 = rank_of[size_t(x1)], r2 = rank_of[size_t(x2)];
        const double a1 = wa[size_t(x1)], a2 = wa[size_t(x2)], b1 = wb[size_t(x1)], b2 = wb[size_t(x2)];
        const double fa_all = all.ca[size_t(z)] - a1 - a2, fb_all = all.cb[size_t(z)] - b1 - b2;
        const double fa_lt = lt.ca[size_t(z)] - (r1 < rh ? a1 : 0) - (r2 < rh ? a2 : 0);
        const double fb_lt = lt.cb[size_t(z)] - (r1 < rh ? b1 : 0) - (r2 < rh ? b2 : 0);
        const double fa_eq = eq.ca[size_t(z)] - (r1 == rh ? a1 : 0) - (r2 == rh ? a2 : 0);
        const double fb_eq = eq.cb[size_t(z)] - (r1 == rh ? b1 : 0) - (r2 == rh ? b2 : 0);
        o_allall += fa_all * fb_all;
        o_ltlt += fa_lt * fb_lt;
        o_eqlt += fa_eq * fb_lt;
        o_lteq += fa_lt * fb_eq;
        o_eqeq += fa_eq * fb_eq;
        o_ltall += fa_lt * fb_all;
        o_eqall += fa_eq * fb_all;
      }
      const double w = ta_all * tb_all - (o_allall - d_all);
      if (!(w > 0)) continue;
      double share;
      if (b_live) {
        const double p_ltlt = ta_lt * tb_lt - (o_ltlt - d_lt);
        const double p_eqlt = ta_eq * tb_lt - o_eqlt;
        const double p_lteq = ta_lt * tb_eq - o_lteq;
        const double p_eqeq = ta_eq * tb_eq - (o_eqeq - d_eq);
        share = p_ltlt + 0.5 * (p_eqlt + p_lteq) + p_eqeq / 3.0;
      } else {
        const double p_ltall = ta_lt * tb_all - (o_ltall - d_lt);
        const double p_eqall = ta_eq * tb_all - (o_eqall - d_eq);
        share = p_ltall + 0.5 * p_eqall;
      }
      num[c] += share;
      den[c] += w;
    }
    for (size_t k = i; k < j; ++k) {
      const int c = order[k].second;
      lt.add(c, wa[size_t(c)], wb[size_t(c)]);
      eq.clear_cards(c);
    }
    eq.clear_sums();
    i = j;
  }
}

// P(all, all) at the node's own board: pot_equity3's matchups.
void joint_weight(CardMask bm, const float* hero, const float* ra, const float* rb, float* out) {
  Cum all;
  std::vector<double> wa(size_t(kNumCombos), 0.0), wb(size_t(kNumCombos), 0.0);
  for (int c = 0; c < kNumCombos; ++c) {
    if (combo_mask(c) & bm) continue;
    wa[size_t(c)] = ra[c] > 0 ? ra[c] : 0;
    wb[size_t(c)] = rb[c] > 0 ? rb[c] : 0;
    all.add(c, wa[size_t(c)], wb[size_t(c)]);
  }
  for (int c = 0; c < kNumCombos; ++c) {
    out[c] = 0.f;
    if ((combo_mask(c) & bm) || !(hero[c] > 0)) continue;
    const Hole h = combo_hole(c);
    const double ah = wa[size_t(c)], bh = wb[size_t(c)];
    const double ta = all.sa - all.ca[h.c1] - all.ca[h.c2] + ah;
    const double tb = all.sb - all.cb[h.c1] - all.cb[h.c2] + bh;
    const double d = all.pab - all.pc[h.c1] - all.pc[h.c2] + ah * bh;
    double o = 0;
    for (int z = 0; z < kNumCards; ++z) {
      if (z == h.c1 || z == h.c2 || ((bm >> z) & 1)) continue;
      const int x1 = combo_index(Card(z), h.c1), x2 = combo_index(Card(z), h.c2);
      o += (all.ca[size_t(z)] - wa[size_t(x1)] - wa[size_t(x2)]) * (all.cb[size_t(z)] - wb[size_t(x1)] - wb[size_t(x2)]);
    }
    out[c] = float(std::max(0.0, ta * tb - (o - d)));
  }
}

}  // namespace

PotEquity3 pot_equity3(std::span<const Card> board, const std::array<std::span<const float, kNumCombos>, 3>& reach,
                       const std::array<bool, 3>& live, ThreadPool* pool, bool with_equity) {
  const CardMask bm = mask_of_board(board);
  if (int(live[0]) + int(live[1]) + int(live[2]) < 2)
    throw std::invalid_argument("pot equity: at least two seats contest the pot");
  const std::array<const float*, 3> r = {reach[0].data(), reach[1].data(), reach[2].data()};
  // Each live hero seat's opponents: a live one first, then the other (live, or a dead hand).
  struct Hero {
    int s, a, b;
    bool b_live;
  };
  std::vector<Hero> heroes;
  for (int s = 0; s < 3; ++s) {
    if (!live[size_t(s)]) continue;
    int a = (s + 1) % 3, b = (s + 2) % 3;
    if (!live[size_t(a)]) std::swap(a, b);
    heroes.push_back({s, a, b, live[size_t(b)]});
  }
  PotEquity3 out;
  for (const Hero& h : heroes) {
    out.matchups[size_t(h.s)].assign(size_t(kNumCombos), 0.f);
    joint_weight(bm, r[size_t(h.s)], r[size_t(h.a)], r[size_t(h.b)], out.matchups[size_t(h.s)].data());
  }
  if (!with_equity) return out;
  // Every completion of the board to five cards, equally likely (a hero, its opponents and a runout are consistent
  // on the same number of runouts, so per-runout weights need no normalization).
  std::vector<Card> deck;
  for (int c = 0; c < kNumCards; ++c)
    if (!(bm & card_bit(Card(c)))) deck.push_back(Card(c));
  const int k = 5 - int(board.size());
  std::vector<std::array<Card, 2>> runouts;
  if (k == 0) {
    runouts.push_back({Card(0), Card(0)});
  } else if (k == 1) {
    for (Card t : deck) runouts.push_back({t, Card(0)});
  } else {
    for (size_t x = 0; x < deck.size(); ++x)
      for (size_t y = x + 1; y < deck.size(); ++y) runouts.push_back({deck[x], deck[y]});
  }
  const int workers = pool ? std::max(1, pool->num_threads()) : 1;
  const size_t stride = size_t(kNumCombos) * 3;
  std::vector<double> num(size_t(workers) * stride, 0.0), den(size_t(workers) * stride, 0.0);
  auto body = [&](size_t i0, size_t i1, int worker) {
    std::vector<std::pair<HandRank, int>> order;
    order.reserve(size_t(kNumCombos));
    std::vector<HandRank> rank_of(static_cast<size_t>(kNumCombos));
    std::vector<double> wa(static_cast<size_t>(kNumCombos)), wb(static_cast<size_t>(kNumCombos));
    double* nw = num.data() + size_t(worker) * stride;
    double* dw = den.data() + size_t(worker) * stride;
    std::array<Card, 5> full{};
    std::copy(board.begin(), board.end(), full.begin());
    for (size_t i = i0; i < i1; ++i) {
      CardMask fm = bm;
      for (int x = 0; x < k; ++x) {
        full[board.size() + size_t(x)] = runouts[i][size_t(x)];
        fm |= card_bit(runouts[i][size_t(x)]);
      }
      const BoardEval be(std::span<const Card>(full.data(), 5));
      for (const Hero& h : heroes)
        sweep3(be, fm, r, h.s, h.a, h.b, h.b_live, nw + size_t(h.s) * kNumCombos, dw + size_t(h.s) * kNumCombos, order,
               rank_of, wa, wb);
    }
  };
  if (pool && runouts.size() > 1)
    pool->parallel_for(0, runouts.size(), std::max<size_t>(1, runouts.size() / (size_t(workers) * 4)),
                       [&](size_t b, size_t e, int w) { body(b, e, w); });
  else
    body(0, runouts.size(), 0);
  for (const Hero& h : heroes) {
    auto& eq = out.equity[size_t(h.s)];
    eq.assign(size_t(kNumCombos), 0.f);
    for (int c = 0; c < kNumCombos; ++c) {
      double n = 0, d = 0;
      for (int w = 0; w < workers; ++w) {
        n += num[size_t(w) * stride + size_t(h.s) * kNumCombos + size_t(c)];
        d += den[size_t(w) * stride + size_t(h.s) * kNumCombos + size_t(c)];
      }
      eq[size_t(c)] = d > 0 ? float(std::clamp(n / d, 0.0, 1.0)) : 0.f;
    }
  }
  return out;
}

}  // namespace gs::mccfr_engine
