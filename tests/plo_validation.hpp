// PL4v: references for validating the exact PLO engine (docs/design/pl4v.md): a small dense LP solver and the
// sequence-form LP of a river root (PV2b), an f64 evaluator of a river-root profile (PV3), the clairvoyance
// game with its closed form (PV2a), and suit-permutation helpers (§3.5). Header-only; shared by
// gpusolver_tests (tests/test_plo_validation.cpp) and bench/plo_validate.cpp. Test and tool code: nothing
// here is library API.
//
// Units are the engine's (solver.hpp): values in chips relative to having put in half the starting pot,
// terminal payoffs divided by N = sum of w0(i) w1(j) over compatible hand pairs.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "gpusolver/variant.hpp"

namespace gs::plo_valid {

// ---------------------------------------------------------------------------
// Dense LP: minimize c.z subject to A z = b, z >= 0 (pl4v.md §3.2)
// ---------------------------------------------------------------------------

struct DenseMatrix {
  int rows = 0, cols = 0;
  std::vector<double> a;
  DenseMatrix() = default;
  DenseMatrix(int r, int c) : rows(r), cols(c), a(size_t(r) * size_t(c), 0.0) {}
  double& at(int r, int c) { return a[size_t(r) * size_t(cols) + size_t(c)]; }
  double at(int r, int c) const { return a[size_t(r) * size_t(cols) + size_t(c)]; }
};

struct LpResult {
  bool ok = false;
  std::string error;
  double objective = 0;
  std::vector<double> z;
  int pivots = 0;
};

// Two-phase tableau simplex with a perturbed right-hand side against degeneracy (pl4v.md §3.2).
//
// `basis_hint[r]` is a column that is the unit vector e_r (a slack with coefficient +1) to start in the
// basis, or -1: the row gets an artificial variable. `b_pert` (empty: b) is the right-hand side the pivoting
// follows: the caller perturbs b by small amounts that keep the LP feasible, so that no pivot is degenerate
// and Dantzig's rule cannot cycle; the tableau carries B^-1 b alongside, and the solution returned is the
// final basis's for the original b (an error if that basis is not feasible for it). Bland's rule takes over
// for good after 50 consecutive degenerate pivots.
inline LpResult solve_lp(const DenseMatrix& A, const std::vector<double>& b, const std::vector<double>& c,
                         std::vector<int> basis_hint, std::vector<double> b_pert = {}) {
  constexpr double kPivTol = 1e-9, kOptTol = 1e-10, kFeasTol = 1e-9;
  const int m = A.rows, n = A.cols;
  LpResult res;
  if (b_pert.empty()) b_pert = b;
  if (int(b.size()) != m || int(b_pert.size()) != m || int(c.size()) != n || int(basis_hint.size()) != m) {
    res.error = "size mismatch";
    return res;
  }
  // Rows whose followed right-hand side is negative are negated (their slack hint becomes unusable).
  std::vector<double> sign(size_t(m), 1.0);
  for (int r = 0; r < m; ++r)
    if (b_pert[size_t(r)] < 0) {
      sign[size_t(r)] = -1.0;
      basis_hint[size_t(r)] = -1;
    }
  int nart = 0;
  for (int r = 0; r < m; ++r) {
    const int h = basis_hint[size_t(r)];
    if (h >= 0) {
      bool unit = A.at(r, h) == 1.0;
      for (int q = 0; q < m && unit; ++q)
        if (q != r && A.at(q, h) != 0.0) unit = false;
      if (!unit) basis_hint[size_t(r)] = -1;
    }
    if (basis_hint[size_t(r)] < 0) ++nart;
  }
  const int W = n + nart + 2;  // columns: original, artificials, B^-1 b, B^-1 b_pert
  const int rhs0 = W - 2, rhs = W - 1;
  std::vector<double> T(size_t(m) * size_t(W), 0.0);
  auto row = [&](int r) { return T.data() + size_t(r) * size_t(W); };
  std::vector<int> basis(static_cast<size_t>(m));
  {
    int k = 0;
    for (int r = 0; r < m; ++r) {
      double* t = row(r);
      for (int j = 0; j < n; ++j) t[j] = sign[size_t(r)] * A.at(r, j);
      t[rhs0] = sign[size_t(r)] * b[size_t(r)];
      t[rhs] = sign[size_t(r)] * b_pert[size_t(r)];
      if (basis_hint[size_t(r)] >= 0) {
        basis[size_t(r)] = basis_hint[size_t(r)];
      } else {
        t[n + k] = 1.0;
        basis[size_t(r)] = n + k;
        ++k;
      }
    }
  }
  std::vector<double> d(size_t(W), 0.0);  // reduced costs; d[rhs] = -objective
  std::vector<int> nz;
  nz.reserve(size_t(W));
  auto pivot = [&](int pr, int pc) {
    double* p = row(pr);
    const double inv = 1.0 / p[pc];
    nz.clear();
    for (int j = 0; j < W; ++j)
      if (p[j] != 0.0) {
        p[j] *= inv;
        nz.push_back(j);
      }
    p[pc] = 1.0;
    for (int r = 0; r < m; ++r) {
      if (r == pr) continue;
      double* t = row(r);
      const double f = t[pc];
      if (f == 0.0) continue;
      for (int j : nz) {
        const double x = t[j] - f * p[j];
        t[j] = std::fabs(x) < 1e-15 ? 0.0 : x;  // flush round-off so the rows stay sparse
      }
      t[pc] = 0.0;
    }
    const double f = d[size_t(pc)];
    if (f != 0.0) {
      for (int j : nz) d[size_t(j)] -= f * p[j];
      d[size_t(pc)] = 0.0;
    }
    basis[size_t(pr)] = pc;
  };
  // Runs the simplex on the current d; columns >= limit never enter. Returns false on unboundedness / pivot
  // cap.
  auto run = [&](int limit) -> bool {
    int degenerate = 0;
    bool bland = false;
    for (;;) {
      bland = bland || degenerate > 50;  // once stalled, Bland's rule to the end (no cycling)
      int pc = -1;
      double best = -kOptTol;
      for (int j = 0; j < limit; ++j) {
        if (d[size_t(j)] < best) {
          pc = j;
          if (bland) break;
          best = d[size_t(j)];
        }
      }
      if (pc < 0) return true;
      int pr = -1;
      double ratio = 0;
      for (int r = 0; r < m; ++r) {
        const double a = row(r)[pc];
        if (a <= kPivTol) continue;
        const double q = row(r)[rhs] / a;
        if (pr < 0 || q < ratio - 1e-15 || (q <= ratio + 1e-15 && basis[size_t(r)] < basis[size_t(pr)])) {
          pr = r;
          ratio = q;
        }
      }
      if (pr < 0) {
        double mx = -1e300;
        for (int r = 0; r < m; ++r) mx = std::max(mx, row(r)[pc]);
        char buf[160];
        std::snprintf(buf, sizeof buf,
                      "unbounded (column %d of %d, reduced cost %.3g, largest entry %.3g, %d pivots, %s)", pc,
                      n, d[size_t(pc)], mx, res.pivots, limit > n ? "phase 1" : "phase 2");
        res.error = buf;
        return false;
      }
      degenerate = ratio <= 1e-15 ? degenerate + 1 : 0;
      pivot(pr, pc);
      if (++res.pivots > 2'000'000) {
        res.error = "pivot cap";
        return false;
      }
    }
  };
  // Phase 1: minimize the sum of the artificials.
  if (nart > 0) {
    for (int r = 0; r < m; ++r)
      if (basis[size_t(r)] >= n) {
        const double* t = row(r);
        for (int j = 0; j < W; ++j) d[size_t(j)] -= t[j];
      }
    for (int j = n; j < n + nart; ++j) d[size_t(j)] += 1.0;
    for (int r = 0; r < m; ++r)
      if (basis[size_t(r)] >= n) d[size_t(basis[size_t(r)])] = 0.0;
    if (!run(n + nart)) return res;
    if (-d[size_t(rhs)] > kFeasTol) {
      res.error = "infeasible (phase 1 objective " + std::to_string(-d[size_t(rhs)]) + ")";
      return res;
    }
    // Drive artificials out of the basis where a real column can replace them.
    for (int r = 0; r < m; ++r) {
      if (basis[size_t(r)] < n) continue;
      const double* t = row(r);
      int pc = -1;
      double big = 1e-9;
      for (int j = 0; j < n; ++j)
        if (std::fabs(t[j]) > big) {
          big = std::fabs(t[j]);
          pc = j;
        }
      if (pc >= 0) pivot(r, pc);  // otherwise the row is redundant: its artificial stays basic at 0
    }
  }
  // Phase 2.
  std::fill(d.begin(), d.end(), 0.0);
  for (int j = 0; j < n; ++j) d[size_t(j)] = c[size_t(j)];
  for (int r = 0; r < m; ++r) {
    const int bc = basis[size_t(r)];
    const double cb = bc < n ? c[size_t(bc)] : 0.0;
    if (cb == 0.0) continue;
    const double* t = row(r);
    for (int j = 0; j < W; ++j) d[size_t(j)] -= cb * t[j];
  }
  if (!run(n)) return res;
  res.z.assign(size_t(n), 0.0);
  for (int r = 0; r < m; ++r) {
    const double v = row(r)[rhs0];
    if (basis[size_t(r)] >= n) {
      if (std::fabs(v) > kFeasTol) {
        res.error = "an artificial stays nonzero for the original right-hand side";
        return res;
      }
      continue;
    }
    if (v < -kFeasTol) {
      char buf[128];
      std::snprintf(buf, sizeof buf, "the perturbed optimal basis is infeasible for the original rhs (%.3g)",
                    v);
      res.error = buf;
      return res;
    }
    res.z[size_t(basis[size_t(r)])] = std::max(0.0, v);
  }
  res.objective = 0;
  for (int j = 0; j < n; ++j) res.objective += c[size_t(j)] * res.z[size_t(j)];
  res.ok = true;
  return res;
}

// ---------------------------------------------------------------------------
// Hand ranks and suit permutations
// ---------------------------------------------------------------------------

inline HandRank hand_rank(Variant v, const HoleCards& h, std::span<const Card> board) {
  if (variant_info(v).exactly_two) return evaluate_omaha(h.cards(), board);
  std::vector<Card> c(board.begin(), board.end());
  for (Card x : h.cards()) c.push_back(x);
  return evaluate_hand(std::span<const Card>(c));
}

using SuitPerm = std::array<uint8_t, 4>;  // suit s -> pi[s] (c, d, h, s = 0..3)

inline Card permute(Card c, const SuitPerm& pi) { return make_card(rank_of(c), pi[size_t(suit_of(c))]); }

inline HoleCards permute(const HoleCards& h, const SuitPerm& pi) {
  std::vector<Card> c;
  for (Card x : h.cards()) c.push_back(permute(x, pi));
  return *make_hole_cards(c);
}

// The image of a hand set under pi (sorted into colex order); to_new[i] = position of pi(hand i) in the
// result.
inline HandSet permute(const HandSet& hs, const SuitPerm& pi, std::vector<int>* to_new = nullptr) {
  std::vector<HoleCards> hc;
  for (const HoleCards& h : hs.cards) hc.push_back(permute(h, pi));
  HandSet out = make_hand_set(hs.k, hc, hs.weights);
  if (to_new) {
    std::unordered_map<CardMask, int> pos;
    for (int i = 0; i < out.size(); ++i) pos[out.masks[size_t(i)]] = i;
    to_new->resize(size_t(hs.size()));
    for (int i = 0; i < hs.size(); ++i) (*to_new)[size_t(i)] = pos.at(hc[size_t(i)].mask());
  }
  return out;
}

// For each hand of `hs`, the position of `map(hand)` in `hs`, or -1 if absent.
inline std::vector<int> hand_map(const HandSet& hs, const SuitPerm& pi) {
  std::unordered_map<CardMask, int> pos;
  for (int i = 0; i < hs.size(); ++i) pos[hs.masks[size_t(i)]] = i;
  std::vector<int> out(size_t(hs.size()), -1);
  for (int i = 0; i < hs.size(); ++i) {
    const auto it = pos.find(permute(hs.cards[size_t(i)], pi).mask());
    if (it != pos.end()) out[size_t(i)] = it->second;
  }
  return out;
}

// Positions of the hands of `p` whose rank on the river `board` is the best rank of both players' hands.
inline std::vector<int> nut_hands(const OmahaSolver& s, int p, std::span<const Card> board) {
  HandRank best = 0;
  std::array<std::vector<HandRank>, 2> r;
  const CardMask bm = mask_of(std::vector<Card>(board.begin(), board.end()));
  for (int q = 0; q < 2; ++q)
    for (int i = 0; i < s.num_hands(q); ++i) {
      const bool live = !(s.hands(q).masks[size_t(i)] & bm);
      r[q].push_back(live ? hand_rank(s.variant(), s.hands(q).cards[size_t(i)], board) : HandRank(0));
      best = std::max(best, r[q].back());
    }
  std::vector<int> out;
  for (int i = 0; i < s.num_hands(p); ++i)
    if (r[p][size_t(i)] == best) out.push_back(i);
  return out;
}

// ---------------------------------------------------------------------------
// Sequence form of a river root and its LP (pl4v.md §3.1)
// ---------------------------------------------------------------------------

struct SeqForm {
  std::array<int, 2> nseq{1, 1};             // per player, template sequences including the empty one (0)
  std::vector<int> parent_seq, first_seq;    // [node] decisions: the actor's parent sequence, seq of action 0
  std::array<std::vector<int>, 2> last_seq;  // [node] each player's last sequence on the path to the node
  std::array<std::vector<uint32_t>, 2> infosets;  // decision nodes of each player, pre-order
};

inline SeqForm make_seq_form(const ActionTree& t) {
  SeqForm f;
  f.parent_seq.assign(t.size(), -1);
  f.first_seq.assign(t.size(), -1);
  f.last_seq[0].assign(t.size(), 0);
  f.last_seq[1].assign(t.size(), 0);
  struct Item {
    uint32_t node;
    std::array<int, 2> cur;
  };
  std::vector<Item> stack = {{0, {0, 0}}};
  while (!stack.empty()) {
    const Item it = stack.back();
    stack.pop_back();
    const TreeNode& n = t.node(it.node);
    f.last_seq[0][it.node] = it.cur[0];
    f.last_seq[1][it.node] = it.cur[1];
    if (n.kind == NodeKind::kChance) throw std::invalid_argument("sequence-form LP: river roots only");
    if (n.kind != NodeKind::kDecision) continue;
    const int p = n.player;
    f.infosets[size_t(p)].push_back(it.node);
    f.parent_seq[it.node] = it.cur[size_t(p)];
    f.first_seq[it.node] = f.nseq[size_t(p)];
    f.nseq[size_t(p)] += n.num_children;
    const auto ch = t.children(it.node);
    for (int a = int(ch.size()) - 1; a >= 0; --a) {
      Item c{ch[size_t(a)], it.cur};
      c.cur[size_t(p)] = f.first_seq[it.node] + a;
      stack.push_back(c);
    }
  }
  return f;
}

struct RiverLp {
  std::array<double, 2> value{};             // game value per player (chips relative to half the pot)
  std::vector<std::vector<float>> strategy;  // [node] decisions: num_actions x num_hands(actor), action-major
  std::array<int, 2> pivots{};
  std::array<int, 2> rows{}, cols{};
  double seconds = 0;
  std::string error;  // empty on success
};

// Exact equilibrium of an unraked river-root spot, from the solver's tree, board, hand sets and variant (one
// LP per player; the LP never reads the solver's strategies or values).
inline RiverLp solve_river_lp(const OmahaSolver& s) {
  const auto t0 = std::chrono::steady_clock::now();
  RiverLp out;
  const ActionTree& t = s.tree();
  if (t.config().raked()) throw std::invalid_argument("sequence-form LP: unraked trees only");
  if (s.root_board().size() != 5) throw std::invalid_argument("sequence-form LP: river roots only");
  const SeqForm f = make_seq_form(t);
  const std::vector<Card>& board = s.root_board();
  const double pot = t.config().starting_pot;
  const std::array<const HandSet*, 2> hs = {&s.hands(0), &s.hands(1)};
  const std::array<int, 2> H = {hs[0]->size(), hs[1]->size()};
  std::array<std::vector<HandRank>, 2> rank;
  for (int p = 0; p < 2; ++p)
    for (int i = 0; i < H[size_t(p)]; ++i)
      rank[size_t(p)].push_back(hand_rank(s.variant(), hs[p]->cards[size_t(i)], board));
  double N = 0;
  for (int i = 0; i < H[0]; ++i)
    for (int j = 0; j < H[1]; ++j)
      if (!(hs[0]->masks[size_t(i)] & hs[1]->masks[size_t(j)]))
        N += double(hs[0]->weights[size_t(i)]) * double(hs[1]->weights[size_t(j)]);
  out.strategy.assign(t.size(), {});
  for (int p = 0; p < 2; ++p) {
    const int o = 1 - p;
    const int Sp = f.nseq[size_t(p)], So = f.nseq[size_t(o)];
    const int Hp = H[size_t(p)], Ho = H[size_t(o)];
    // Payoff to p, pot units: M[(i, sp), (j, so)].
    DenseMatrix M(Hp * Sp, Ho * So);
    for (uint32_t z = 0; z < t.size(); ++z) {
      const TreeNode& n = t.node(z);
      if (n.kind != NodeKind::kFold && n.kind != NodeKind::kShowdown) continue;
      const double pay = t.payoff(z, p) / pot;
      const int sp = f.last_seq[size_t(p)][z], so = f.last_seq[size_t(o)][z];
      for (int i = 0; i < Hp; ++i)
        for (int j = 0; j < Ho; ++j) {
          if (hs[size_t(p)]->masks[size_t(i)] & hs[size_t(o)]->masks[size_t(j)]) continue;
          const double ww =
              double(hs[size_t(p)]->weights[size_t(i)]) * double(hs[size_t(o)]->weights[size_t(j)]) / N;
          double u = pay;
          if (n.kind == NodeKind::kShowdown) {
            const HandRank a = rank[size_t(p)][size_t(i)], b = rank[size_t(o)][size_t(j)];
            u = a > b ? pay : a < b ? -pay : 0.0;
          }
          M.at(i * Sp + sp, j * So + so) += ww * u;
        }
    }
    // Variables: x (Hp * Sp) | q+ (Ho * Ro) | q- (Ho * Ro) | slacks (Ho * So). Ro = 1 + o's infosets.
    const int Ro = 1 + int(f.infosets[size_t(o)].size());
    const int nx = Hp * Sp, nq = Ho * Ro, ns = Ho * So;
    const int Ep = 1 + int(f.infosets[size_t(p)].size());
    const int rows = Hp * Ep + ns, cols = nx + 2 * nq + ns;
    DenseMatrix A(rows, cols);
    std::vector<double> b(size_t(rows), 0.0), c(size_t(cols), 0.0);
    std::vector<int> hint(size_t(rows), -1);
    int r = 0;
    for (int i = 0; i < Hp; ++i) {
      A.at(r, i * Sp + 0) = 1.0;
      b[size_t(r)] = 1.0;
      ++r;
      for (uint32_t node : f.infosets[size_t(p)]) {
        A.at(r, i * Sp + f.parent_seq[node]) = 1.0;
        for (int a = 0; a < t.node(node).num_children; ++a) A.at(r, i * Sp + f.first_seq[node] + a) = -1.0;
        ++r;
      }
    }
    // F_o^T q - M^T x + s = 0 for each (j, so).
    for (int j = 0; j < Ho; ++j)
      for (int so = 0; so < So; ++so) {
        const int rr = r + j * So + so;
        hint[size_t(rr)] = nx + 2 * nq + j * So + so;
        A.at(rr, hint[size_t(rr)]) = 1.0;
        for (int x = 0; x < nx; ++x) {
          const double v = M.at(x, j * So + so);
          if (v != 0.0) A.at(rr, x) = -v;
        }
      }
    auto add_q = [&](int j, int qrow, int so, double coef) {
      const int rr = r + j * So + so;
      A.at(rr, nx + j * Ro + qrow) += coef;
      A.at(rr, nx + nq + j * Ro + qrow) -= coef;
    };
    for (int j = 0; j < Ho; ++j) {
      add_q(j, 0, 0, 1.0);  // root row of F_o: y[j][empty] = 1
      for (size_t k = 0; k < f.infosets[size_t(o)].size(); ++k) {
        const uint32_t node = f.infosets[size_t(o)][k];
        add_q(j, int(k) + 1, f.parent_seq[node], 1.0);
        for (int a = 0; a < t.node(node).num_children; ++a) add_q(j, int(k) + 1, f.first_seq[node] + a, -1.0);
      }
      c[size_t(nx + j * Ro)] = -1.0;  // maximize sum_j q(j, root)
      c[size_t(nx + nq + j * Ro)] = 1.0;
    }
    // Perturbation that keeps the LP feasible (pl4v.md §3.2): realization-plan rows sum(children) - parent =
    // delta, value rows relaxed by delta; delta in [1e-9, 1e-8], deterministic.
    std::vector<double> bp = b;
    {
      uint64_t x = 0x9E3779B97F4A7C15ull ^ uint64_t(p);
      for (int q = 0; q < rows; ++q) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        const double delta = 1e-9 * (1.0 + 9.0 * double(x >> 11) / 9007199254740992.0);
        const bool e_row = q < Hp * Ep;
        const bool root_row = e_row && q % Ep == 0;
        bp[size_t(q)] += root_row ? delta : e_row ? -delta : delta;
      }
    }
    const LpResult lp = solve_lp(A, b, c, hint, bp);
    out.pivots[size_t(p)] = lp.pivots;
    out.rows[size_t(p)] = rows;
    out.cols[size_t(p)] = cols;
    if (!lp.ok) {
      out.error = "LP for player " + std::to_string(p) + ": " + lp.error;
      return out;
    }
    out.value[size_t(p)] = -lp.objective * pot;
    // Behaviour strategy from the realization plan.
    for (uint32_t node : f.infosets[size_t(p)]) {
      const int k = t.node(node).num_children;
      std::vector<float> st(size_t(k) * size_t(Hp));
      for (int i = 0; i < Hp; ++i) {
        const double par = lp.z[size_t(i * Sp + f.parent_seq[node])];
        double sum = 0;
        for (int a = 0; a < k; ++a) sum += std::max(0.0, lp.z[size_t(i * Sp + f.first_seq[node] + a)]);
        for (int a = 0; a < k; ++a) {
          const double xa = std::max(0.0, lp.z[size_t(i * Sp + f.first_seq[node] + a)]);
          st[size_t(a) * size_t(Hp) + size_t(i)] = par > 1e-12 && sum > 0 ? float(xa / sum) : 1.0f / float(k);
        }
      }
      out.strategy[node] = std::move(st);
    }
  }
  out.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  return out;
}

// Loads a per-node profile (as RiverLp::strategy: board 0, i.e. a river root) as the solver's average
// strategy.
inline void load_profile(OmahaSolver& s, const std::vector<std::vector<float>>& strategy) {
  for (uint32_t n = 0; n < s.tree().size(); ++n)
    if (s.tree().node(n).kind == NodeKind::kDecision)
      s.set_average_strategy(NodeRef{n, 0}, strategy[n].data());
}

// ---------------------------------------------------------------------------
// f64 reference evaluation of a river-root profile (pl4v.md §3.3)
// ---------------------------------------------------------------------------

struct F64Values {
  std::array<double, 2> br{}, cur{};      // as OmahaSolver::best_response_values / current_values
  std::array<std::vector<double>, 2> ev;  // per hand, as OmahaRootValues::ev (chips, share of the pot)
  std::array<double, 2> game_value{};
};

class F64River {
 public:
  explicit F64River(const OmahaSolver& s) : s_(s), t_(s.tree()) {
    if (t_.config().raked()) throw std::invalid_argument("f64 reference: unraked trees only");
    if (s.root_board().size() != 5) throw std::invalid_argument("f64 reference: river roots only");
    k_ = s.hands(0).k;
    if (k_ > 4) throw std::invalid_argument("f64 reference: K <= 4");
    for (int sz = 1; sz < k_; ++sz) {
      size_t n = 1;
      for (int q = 0; q < sz; ++q) n *= 52;
      tab_[size_t(sz)].assign(n, 0.0);
    }
    for (int p = 0; p < 2; ++p) {
      const HandSet& h = s.hands(p);
      for (int i = 0; i < h.size(); ++i) {
        rank_[size_t(p)].push_back(hand_rank(s.variant(), h.cards[size_t(i)], s.root_board()));
        keys_[size_t(p)].push_back(subset_keys(h.cards[size_t(i)]));
      }
    }
    for (int p = 0; p < 2; ++p) {
      std::unordered_map<CardMask, int> pos;
      const HandSet& o = s.hands(1 - p);
      for (int j = 0; j < o.size(); ++j) pos[o.masks[size_t(j)]] = j;
      same_[size_t(p)].assign(size_t(s.num_hands(p)), -1);
      for (int i = 0; i < s.num_hands(p); ++i) {
        const auto it = pos.find(s.hands(p).masks[size_t(i)]);
        if (it != pos.end()) same_[size_t(p)][size_t(i)] = it->second;
      }
      order_[size_t(p)].resize(size_t(s.num_hands(p)));
      for (int i = 0; i < s.num_hands(p); ++i) order_[size_t(p)][size_t(i)] = i;
      std::stable_sort(order_[size_t(p)].begin(), order_[size_t(p)].end(), [&](int a, int b) {
        return rank_[size_t(p)][size_t(a)] < rank_[size_t(p)][size_t(b)];
      });
    }
    strat_.assign(t_.size(), {});
    for (uint32_t n = 0; n < t_.size(); ++n)
      if (t_.node(n).kind == NodeKind::kDecision) {
        const auto v = s.average_strategy(NodeRef{n, 0});
        strat_[n].assign(v.begin(), v.end());
      }
    N_ = 0;  // sum of w0(i) w1(j) over compatible pairs
    const std::vector<double> w1(s.hands(1).weights.begin(), s.hands(1).weights.end());
    const auto cw = compat(0, w1);
    for (int i = 0; i < s.num_hands(0); ++i) N_ += double(s.hands(0).weights[size_t(i)]) * cw[size_t(i)];
  }

  F64Values values() {
    F64Values v;
    for (int p = 0; p < 2; ++p) {
      const HandSet& me = s_.hands(p);
      const std::vector<double> w(s_.hands(1 - p).weights.begin(), s_.hands(1 - p).weights.end());
      const auto br = walk(p, true, 0, w);
      const auto cur = walk(p, false, 0, w);
      const auto cw = compat(p, w);
      v.ev[size_t(p)].resize(size_t(me.size()));
      double num = 0, den = 0;
      for (int i = 0; i < me.size(); ++i) {
        const double wi = me.weights[size_t(i)];
        v.br[size_t(p)] += wi * br[size_t(i)];
        v.cur[size_t(p)] += wi * cur[size_t(i)];
        const double c = cw[size_t(i)];
        const double ev = c > 0 ? cur[size_t(i)] * N_ / c + 0.5 * t_.config().starting_pot : 0.0;
        v.ev[size_t(p)][size_t(i)] = ev;
        num += ev * wi * c;
        den += wi * c;
      }
      v.game_value[size_t(p)] = den > 0 ? num / den : 0.0;
    }
    return v;
  }

  double num_combinations() const { return N_; }

 private:
  // Keys of the hand's proper non-empty subsets: [size][index] base-52 of the ascending cards.
  struct Keys {
    std::array<std::vector<uint32_t>, 5> by_size;
  };
  Keys subset_keys(const HoleCards& h) const {
    Keys k;
    const int K = h.k;
    for (int m = 1; m < (1 << K) - 1; ++m) {
      uint32_t key = 0;
      int sz = 0;
      for (int b = 0; b < K; ++b)
        if (m & (1 << b)) {
          key = key * 52 + h.c[size_t(b)];
          ++sz;
        }
      k.by_size[size_t(sz)].push_back(key);
    }
    return k;
  }

  void clear() {
    total_ = 0;
    for (auto& v : tab_) std::fill(v.begin(), v.end(), 0.0);
    full_.assign(size_t(s_.num_hands(1 - cur_p_)), 0.0);
  }
  void add(int j, double r) {  // opponent hand j (of player 1 - cur_p_) with reach r
    total_ += r;
    const Keys& k = keys_[size_t(1 - cur_p_)][size_t(j)];
    for (int sz = 1; sz < k_; ++sz)
      for (uint32_t key : k.by_size[size_t(sz)]) tab_[size_t(sz)][key] += r;
    full_[size_t(j)] += r;
  }
  double query(int i) const {  // compatible opponent reach added so far, for traverser hand i of cur_p_
    double v = total_;
    const Keys& k = keys_[size_t(cur_p_)][size_t(i)];
    for (int sz = 1; sz < k_; ++sz) {
      double s = 0;
      for (uint32_t key : k.by_size[size_t(sz)]) s += tab_[size_t(sz)][key];
      v += (sz % 2 ? -s : s);
    }
    const int j = same_[size_t(cur_p_)][size_t(i)];
    if (j >= 0) v += (k_ % 2 ? -full_[size_t(j)] : full_[size_t(j)]);
    return v;
  }
  std::vector<double> compat(int p, const std::vector<double>& reach) {
    cur_p_ = p;
    clear();
    for (size_t j = 0; j < reach.size(); ++j)
      if (reach[j] != 0.0) add(int(j), reach[j]);
    std::vector<double> out(size_t(s_.num_hands(p)));
    for (int i = 0; i < s_.num_hands(p); ++i) out[size_t(i)] = query(i);
    return out;
  }
  std::vector<double> showdown(int p, const std::vector<double>& reach) {
    cur_p_ = p;
    clear();
    const int np = s_.num_hands(p), no = s_.num_hands(1 - p);
    std::vector<double> lt(static_cast<size_t>(np)), le(static_cast<size_t>(np));
    const auto& tr = order_[size_t(p)];
    const auto& op = order_[size_t(1 - p)];
    const auto& rp = rank_[size_t(p)];
    const auto& ro = rank_[size_t(1 - p)];
    size_t a = 0, b = 0;
    while (a < tr.size()) {
      const HandRank r = rp[size_t(tr[a])];
      size_t e = a;
      while (e < tr.size() && rp[size_t(tr[e])] == r) ++e;
      while (b < op.size() && ro[size_t(op[b])] < r) {
        if (reach[size_t(op[b])] != 0.0) add(op[b], reach[size_t(op[b])]);
        ++b;
      }
      for (size_t q = a; q < e; ++q) lt[size_t(tr[q])] = query(tr[q]);
      while (b < op.size() && ro[size_t(op[b])] == r) {
        if (reach[size_t(op[b])] != 0.0) add(op[b], reach[size_t(op[b])]);
        ++b;
      }
      for (size_t q = a; q < e; ++q) le[size_t(tr[q])] = query(tr[q]);
      a = e;
    }
    while (b < size_t(no)) {
      if (reach[size_t(op[b])] != 0.0) add(op[b], reach[size_t(op[b])]);
      ++b;
    }
    std::vector<double> out(static_cast<size_t>(np));
    for (int i = 0; i < np; ++i) out[size_t(i)] = lt[size_t(i)] + le[size_t(i)] - query(i);  // win - lose
    return out;
  }

  std::vector<double> walk(int p, bool br, uint32_t node, const std::vector<double>& reach) {
    const TreeNode& n = t_.node(node);
    const int np = s_.num_hands(p), no = s_.num_hands(1 - p);
    if (n.kind == NodeKind::kFold || n.kind == NodeKind::kShowdown) {
      const double pay = t_.payoff(node, p) / N_;
      std::vector<double> v = n.kind == NodeKind::kFold ? compat(p, reach) : showdown(p, reach);
      for (double& x : v) x *= pay;
      return v;
    }
    const auto ch = t_.children(node);
    const int k = n.num_children;
    const std::vector<double>& st = strat_[node];
    if (n.player == p) {
      std::vector<double> out(size_t(np), br ? -1e300 : 0.0);
      for (int a = 0; a < k; ++a) {
        const auto v = walk(p, br, ch[size_t(a)], reach);
        for (int i = 0; i < np; ++i)
          out[size_t(i)] = br ? std::max(out[size_t(i)], v[size_t(i)])
                              : out[size_t(i)] + st[size_t(a) * size_t(np) + size_t(i)] * v[size_t(i)];
      }
      return out;
    }
    std::vector<double> out(size_t(np), 0.0), r2(static_cast<size_t>(no));
    for (int a = 0; a < k; ++a) {
      for (int j = 0; j < no; ++j) r2[size_t(j)] = reach[size_t(j)] * st[size_t(a) * size_t(no) + size_t(j)];
      const auto v = walk(p, br, ch[size_t(a)], r2);
      for (int i = 0; i < np; ++i) out[size_t(i)] += v[size_t(i)];
    }
    return out;
  }

  const OmahaSolver& s_;
  const ActionTree& t_;
  int k_ = 4;
  double N_ = 0;
  std::array<std::vector<double>, 5> tab_;
  std::vector<double> full_;
  double total_ = 0;
  int cur_p_ = 0;
  std::array<std::vector<HandRank>, 2> rank_;
  std::array<std::vector<Keys>, 2> keys_;
  std::array<std::vector<int>, 2> same_, order_;
  std::vector<std::vector<double>> strat_;
};

inline F64Values f64_river_values(const OmahaSolver& s) { return F64River(s).values(); }

// ---------------------------------------------------------------------------
// Clairvoyance game (Chen & Ankenman 2006; pl4v.md §3.4)
// ---------------------------------------------------------------------------

struct Clairvoyance {
  TreeConfig cfg;
  std::vector<Card> board;
  std::array<HandSet, 2> hands;
  int bettor = 0;
  double s = 1, v = 0.5;                         // bet / pot; the bettor's nut fraction (by weight)
  bool mixed = true;                             // v < (1 + s) / (1 + 2s)
  double bluff_freq = 0;                         // per air hand
  double call_freq = 0;                          // per caller hand
  double value_bettor = 0;                       // bettor's game value, share of the pot (chips)
  double ev_nut = 0, ev_air = 0, ev_caller = 0;  // per-hand EVs, share of the pot (chips)
  std::vector<uint8_t> nut;                      // [bettor hand] 1 = nut hand
};

namespace detail {
inline void combos(const std::vector<Card>& pool, int r, size_t from, std::vector<Card>& cur,
                   std::vector<std::vector<Card>>& out) {
  if (int(cur.size()) == r) {
    out.push_back(cur);
    return;
  }
  for (size_t i = from; i < pool.size(); ++i) {
    cur.push_back(pool[i]);
    combos(pool, r, i + 1, cur, out);
    cur.pop_back();
  }
}
inline std::vector<std::vector<Card>> combos(const std::vector<Card>& pool, int r) {
  std::vector<std::vector<Card>> out;
  std::vector<Card> cur;
  if (r >= 0) combos(pool, r, 0, cur, out);
  return out;
}
}  // namespace detail

// bet_pct: the bettor's only size, % of the pot (pot-limit: <= 100). v: nut fraction of the bettor's range.
inline Clairvoyance make_clairvoyance(Variant var, int bettor, int bet_pct, double v) {
  Clairvoyance g;
  const int K = hole_cards(var);
  g.bettor = bettor;
  g.board = *parse_cards("AhKd8c5s2h");
  const std::vector<Card> fx = *parse_cards("9c9dTcTdJcJd"), fy = *parse_cards("QcQdQsJh");
  const std::vector<Card> nut2 = *parse_cards("AcAs"), y2 = *parse_cards("KcKs");
  std::vector<HoleCards> xh, yh;
  std::vector<float> xw, yw;
  int n_nut = 0, n_air = 0;
  for (auto c : detail::combos(fx, K - 2)) {
    c.insert(c.end(), nut2.begin(), nut2.end());
    xh.push_back(*make_hole_cards(c));
    ++n_nut;
  }
  for (const auto& c : detail::combos(fx, K)) {
    xh.push_back(*make_hole_cards(c));
    ++n_air;
  }
  for (auto c : detail::combos(fy, K - 2)) {
    c.insert(c.end(), y2.begin(), y2.end());
    yh.push_back(*make_hole_cards(c));
  }
  if (n_air == 0 || yh.empty()) throw std::invalid_argument("clairvoyance: K out of range");
  const float wa = float(double(n_nut) * (1 - v) / (v * double(n_air)));
  for (int i = 0; i < n_nut; ++i) xw.push_back(1.0f);
  for (int i = 0; i < n_air; ++i) xw.push_back(wa);
  yw.assign(yh.size(), 1.0f);
  // Hand sets: player `bettor` holds X's hands.
  g.hands[size_t(bettor)] = make_hand_set(K, xh, xw);
  g.hands[size_t(1 - bettor)] = make_hand_set(K, yh, yw);
  const HandSet& X = g.hands[size_t(bettor)];
  const HandRank r_y = hand_rank(var, g.hands[size_t(1 - bettor)].cards[0], g.board);
  double wn = 0, wt = 0;
  for (int i = 0; i < X.size(); ++i) {
    const bool is_nut = (X.masks[size_t(i)] & card_bit(nut2[0])) != 0;
    g.nut.push_back(is_nut ? 1 : 0);
    wt += X.weights[size_t(i)];
    if (is_nut) wn += X.weights[size_t(i)];
  }
  g.v = wn / wt;
  // Tree: pot-limit river, pot 100, stack 1000; the bettor has one size and no raise, the caller no bet.
  TreeConfig& c = g.cfg;
  c.initial_street = Street::kRiver;
  c.starting_pot = 100;
  c.effective_stack = 1000;
  c.limit = BetLimit::kPotLimit;
  c.sizes[street_index(Street::kRiver)][size_t(bettor)] =
      BetSizeOptions::parse(std::to_string(bet_pct) + "%", "");
  c.sizes[street_index(Street::kRiver)][size_t(1 - bettor)] = BetSizeOptions::parse("", "");
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0;
  const double P = c.starting_pot;
  g.s = double(bet_pct) / 100.0;
  const double s = g.s;
  g.mixed = g.v < (1 + s) / (1 + 2 * s);
  if (g.mixed) {
    g.bluff_freq = s / (1 + s) * g.v / (1 - g.v);
    g.call_freq = 1 / (1 + s);
    g.value_bettor = g.v * P * (1 + 2 * s) / (1 + s);
    g.ev_nut = P * (1 + 2 * s) / (1 + s);
    g.ev_air = 0;
  } else {
    g.bluff_freq = 1;
    g.call_freq = 0;
    g.value_bettor = P;
    g.ev_nut = P;
    g.ev_air = P;
  }
  g.ev_caller = P - g.value_bettor;
  // The fixture's premise: nut > every caller hand > every air hand, no card shared between X and Y.
  for (int i = 0; i < X.size(); ++i) {
    const HandRank r = hand_rank(var, X.cards[size_t(i)], g.board);
    if (g.nut[size_t(i)] ? r <= r_y : r >= r_y)
      throw std::logic_error("clairvoyance: ranking premise broken");
  }
  for (const HoleCards& h : g.hands[size_t(1 - bettor)].cards)
    if (hand_rank(var, h, g.board) != r_y)
      throw std::logic_error("clairvoyance: caller hands differ in rank");
  return g;
}

// The closed-form profile as the solver's average strategy (the solver must be built on g's tree, board,
// hands).
inline void load_closed_form(OmahaSolver& s, const Clairvoyance& g) {
  const ActionTree& t = s.tree();
  for (uint32_t n = 0; n < t.size(); ++n) {
    const TreeNode& nd = t.node(n);
    if (nd.kind != NodeKind::kDecision) continue;
    const int k = nd.num_children, nh = s.num_hands(nd.player);
    std::vector<float> st(size_t(k) * size_t(nh), 0.0f);
    for (int a = 0; a < k; ++a) {
      const ActionKind kind = t.action(n, a).kind;
      for (int i = 0; i < nh; ++i) {
        double p = 1.0 / k;
        if (nd.player == g.bettor && k == 2) {
          const double bet = g.nut[size_t(i)] ? 1.0 : g.bluff_freq;
          p = (kind == ActionKind::kBet || kind == ActionKind::kAllIn) ? bet : 1.0 - bet;
        } else if (nd.player != g.bettor && k == 2) {
          p = kind == ActionKind::kCall ? g.call_freq : 1.0 - g.call_freq;
        }
        st[size_t(a) * size_t(nh) + size_t(i)] = float(p);
      }
    }
    s.set_average_strategy(NodeRef{n, 0}, st.data());
  }
}

}  // namespace gs::plo_valid

namespace gs::plo_valid {

// FNV-1a over the raw bits of every decision instance's regret and cumulative-strategy rows and the
// best-response values: equal hashes for bitwise equal solver states (thread-count determinism at full range,
// where storing the rows would double the memory).
inline uint64_t state_hash(OmahaSolver& s) {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t x) {
    for (int b = 0; b < 8; ++b) {
      h ^= (x >> (8 * b)) & 0xFF;
      h *= 1099511628211ull;
    }
  };
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& n = s.tree().node(r.node);
    const size_t len = size_t(n.num_children) * size_t(s.row_stride(n.player));
    for (const float* row : {s.regret_row(r), s.cum_row(r)})
      for (size_t i = 0; i < len; ++i) mix(std::bit_cast<uint32_t>(row[i]));
  }
  const auto br = s.best_response_values();
  mix(std::bit_cast<uint64_t>(br[0]));
  mix(std::bit_cast<uint64_t>(br[1]));
  return h;
}

// The average strategy of solver `a` mapped into solver `b`, whose spot is `a`'s under the suit permutation
// pi (board and hands; same tree): b's row at (node, pi(board)) for hand to_new[p][i] = a's row for hand i.
inline void map_profile(OmahaSolver& a, OmahaSolver& b, const SuitPerm& pi,
                        const std::array<std::vector<int>, 2>& to_new) {
  // Board instances of b by their card mask.
  std::array<std::unordered_map<CardMask, int>, kNumStreets> b_index;
  for (int st = 0; st < kNumStreets; ++st)
    for (int i = 0; i < b.num_boards(Street(st)); ++i) {
      const BoardInstance& bi = b.board(Street(st), i);
      CardMask m = 0;
      for (int c = 0; c < bi.num_cards; ++c) m |= card_bit(bi.cards[size_t(c)]);
      b_index[size_t(st)][m] = i;
    }
  for (const NodeRef r : a.decision_instances()) {
    const TreeNode& n = a.tree().node(r.node);
    const BoardInstance& bi = a.board(n.street, r.board);
    CardMask m = 0;
    for (int c = 0; c < bi.num_cards; ++c) m |= card_bit(permute(bi.cards[size_t(c)], pi));
    const int bb = b_index[size_t(street_index(n.street))].at(m);
    const int p = n.player, k = n.num_children, na = a.num_hands(p), nb = b.num_hands(p);
    const auto row = a.average_strategy(r);
    std::vector<float> out(size_t(k) * size_t(nb), 0.0f);
    for (int act = 0; act < k; ++act)
      for (int i = 0; i < na; ++i)
        out[size_t(act) * size_t(nb) + size_t(to_new[size_t(p)][size_t(i)])] =
            row[size_t(act) * size_t(na) + size_t(i)];
    b.set_average_strategy(NodeRef{r.node, bb}, out.data());
  }
}

}  // namespace gs::plo_valid
