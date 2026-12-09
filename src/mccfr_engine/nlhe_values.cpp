// Node values of nlhe_mccfr (MC6 interface, MC19 estimator; nlhe_engine.hpp, docs/design/mc19.md).
//
// The value of a target (seat t, class c) at node n is a ratio of two sums over the deals that reach n,
//   ev = sum_h pi(h) (u_t(h) + paid_t) / sum_h pi(h),   pi(h) = init_t(h_t) prod_{q != t} R_q(h_q) [cards disjoint],
// h_t in class c, R_q = init_q x q's reach to n (its own strategy along the line), u_t(h) the expectation of the
// policy below n on deal h (eval()). A deal is drawn seat by seat in seat order, each seat's hand from a
// distribution over the cards still free; the importance weight of such a draw is the product of the seats'
// normalizers (sequential importance sampling), and the ratio of weighted sums is consistent, with a delta-method
// standard error. Two proposals:
//  * joint: every seat q from R_q (normalizer Z_q(free cards)). A deal whose h_t lands in class c is a draw for
//    (t, c) with weight prod_q Z_q / reach_t(h_t) up to constants; reach_t is constant over a class (a combo at
//    a postflop node), so within (t, c) the weight is prod_q Z_q. One deal serves every seat;
//  * stratified per target (t, c): seat t from class c by initial weight (normalizer Zc(free cards)), the
//    others from R_q: weight Zc prod_{q != t} Z_q. Serves the targets the joint deals leave short (little reach).
// The weights are divided by prod_q T_q (the seats' total masses) and a joint deal's by T_t / Zc(all) as well,
// so a deal of either kind weighs about the same in (t, c)'s sums (equal up to card removal): the pooled ratio
// is the two passes' self-normalized estimates averaged in proportion to their weights, consistent either way.
// Rounds: a joint pass first; then, from the measured errors, the deals each target still needs to reach the
// standard-error target, served by the cheapest mix of joint and stratified deals, until no target needs more,
// the deals run out or the time cap passes (rounds are sized to the time left).
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "mccfr_engine/nlhe_engine.hpp"

namespace gs::mccfr::nlhe {

namespace {
constexpr int K = 169;
constexpr int64_t kSub = 64;   // deals between two deadline checks
constexpr int kLanes = 32;     // joint-pass partial sums (fixed: the same bits for any thread count)
constexpr int64_t kItem = 256;  // stratified deals per work item
constexpr int64_t kMinSeSamples = 8;  // the fewest samples a reported standard error may rest on (with min_samples)

void check_policy(const PreflopGame& g, const Policy& pol) {
  const size_t want = size_t(K) * size_t(g.rules_tree().counts().actions);
  if (pol.preflop.size() != want)
    throw std::invalid_argument("profile has " + std::to_string(pol.preflop.size()) + " entries, the tree needs " +
                                std::to_string(want));
  if (g.has_postflop() && !pol.postflop) throw std::invalid_argument("a blueprint's values need its postflop strategy");
}

// One seat's range at the node: initial weight x its reach along the line, per combo.
struct SeatRange {
  std::array<double, kNumCombos> init{}, reach{}, r{}, cum{};
  std::array<double, kNumCards> card_sum{};  // sum of r over the combos holding the card
  double total = 0;
  bool exited = false;

  void finish() {
    total = 0;
    card_sum.fill(0);
    for (int i = 0; i < kNumCombos; ++i) {
      r[size_t(i)] = init[size_t(i)] * reach[size_t(i)];
      total += r[size_t(i)];
      cum[size_t(i)] = total;
      const Hole h = combo_hole(i);
      card_sum[h.c1] += r[size_t(i)];
      card_sum[h.c2] += r[size_t(i)];
    }
  }
  // Mass of r on the combos disjoint from `used` (inclusion-exclusion over the used cards).
  double free_mass(const Card* used, int nu) const {
    double z = total;
    for (int i = 0; i < nu; ++i) {
      z -= card_sum[used[i]];
      for (int j = 0; j < i; ++j) z += r[size_t(combo_index(used[i], used[j]))];
    }
    return z > 1e-12 * total ? z : 0.0;
  }
  // A combo drawn from r restricted to the cards outside `used` (-1: none).
  int draw(CardMask used, RngStream& rng) const {
    for (int t = 0; t < 64; ++t) {
      const double x = rng.uniform() * total;
      const auto it = std::upper_bound(cum.begin(), cum.end(), x);
      if (it == cum.end()) continue;
      const int i = int(it - cum.begin());
      if (!(combo_mask(i) & used)) return i;
    }
    double z = 0;
    for (int i = 0; i < kNumCombos; ++i)
      if (r[size_t(i)] > 0 && !(combo_mask(i) & used)) z += r[size_t(i)];
    if (!(z > 0)) return -1;
    double x = rng.uniform() * z;
    int last = -1;
    for (int i = 0; i < kNumCombos; ++i) {
      if (!(r[size_t(i)] > 0) || (combo_mask(i) & used)) continue;
      last = i;
      x -= r[size_t(i)];
      if (x < 0) return i;
    }
    return last;
  }
};

// A heads-up showdown (or equity leaf) paid at the combo equity: seat a wins -> aw, seat b wins -> bw.
struct HuLeaf {
  int8_t a = -1, b = -1;
  std::array<double, kMaxSeats> aw{}, bw{};
};

// One target: (seat, class or combo); the hands of its stratum and their initial weights.
struct Target {
  int seat = 0, idx = 0;
  std::array<uint16_t, 16> combo{};
  std::array<double, 16> iw{};  // their initial weights
  int ncombo = 0;
  double zc = 0;  // initial mass of the stratum (off the board) / T_seat
};

// Sums per target: S0 = sum w, S1 = sum w v, Q0 = sum w^2, Q1 = sum w^2 v, Q2 = sum w^2 v^2, N = samples.
constexpr int kStat = 6;
// Per actor class and action: A1 = sum w v_a, AQ1 = sum w^2 v_a, AQ2 = sum w^2 v_a^2.
constexpr int kAStat = 3;

struct Ctx {
  const PreflopGame& g;
  const Policy& pol;
  const PublicTree& pt;
  const std::vector<HuLeaf>& hu;  // per preflop terminal record
  const equity::HuComboTable* combo;
  bool enumerate_post;
  double roulette;  // ValueOptions::roulette
};

// The policy's expected utilities below `node` on deal d (preflop enumerated; postflop enumerated or sampled).
//
// `reach` = the probability of this node's path below the query node (every seat's actions). A branch whose
// path probability q falls under Ctx::roulette (tau) is played by Russian roulette: walked with probability
// q / tau and then weighted tau / q, skipped otherwise (unbiased; the deep, rarely played subtrees of a
// trained average strategy cost a walk only now and then, adding at most about tau x the payoff's square
// to a deal's variance).
void eval(const Ctx& x, uint32_t node, Deal& d, RngStream& rng, double* u, double reach) {
  const int n = x.g.num_players();
  for (;;) {
    const PublicNode& pn = x.pt.nodes[node];
    if (pn.kind == NodeKind::kTerminal) {
      if (node < x.g.preflop_nodes()) {
        const int32_t ti = x.g.terminal_of(node);
        if (ti >= 0 && x.hu[size_t(ti)].a >= 0) {
          const HuLeaf& l = x.hu[size_t(ti)];
          const double eq = x.combo->equity(combo_index(d.hole[size_t(l.a)]), combo_index(d.hole[size_t(l.b)]));
          for (int s = 0; s < n; ++s) u[s] = l.bw[size_t(s)] + eq * (l.aw[size_t(s)] - l.bw[size_t(s)]);
          return;
        }
      }
      x.g.utilities(node, d, u);
      return;
    }
    if (pn.kind == NodeKind::kChance) {
      node = x.pt.child(node, 0);
      continue;
    }
    double row[kMaxActions];
    const uint32_t k = pn.num_children;
    if (node >= x.g.preflop_nodes()) {
      x.pol.postflop->row(node, x.g.infoset_class(node, d), row);
      if (!x.enumerate_post) {
        double r = rng.uniform();
        uint32_t pick = 0;
        for (uint32_t a = 0; a < k; ++a) {
          if (!(row[a] > 0)) continue;
          pick = a;
          r -= row[a];
          if (r < 0) break;
        }
        node = x.pt.child(node, pick);
        continue;
      }
    } else {
      const rules::PreflopTree& t = x.g.rules_tree();
      const rules::Node& nd = t.node(int32_t(node));
      const double* p = x.pol.preflop.data() + size_t(K) * size_t(t.action_offset(nd.decision)) +
                        size_t(d.cls[size_t(pn.actor)]) * k;
      std::copy(p, p + k, row);
    }
    std::fill(u, u + n, 0.0);
    double tmp[kMaxSeats];
    for (uint32_t a = 0; a < k; ++a) {
      if (!(row[a] > 0)) continue;
      const double q = reach * row[a];
      double f = row[a], below = q;
      if (q < x.roulette) {
        if (!(rng.uniform() * x.roulette < q)) continue;
        f = row[a] * x.roulette / q;
        below = x.roulette;
      }
      eval(x, x.pt.child(node, a), d, rng, tmp, below);
      for (int s = 0; s < n; ++s) u[s] += f * tmp[s];
    }
    return;
  }
}

// The actor's row at a decision node on deal d.
void actor_row(const PreflopGame& g, const Policy& pol, uint32_t node, Deal& d, double* out) {
  const PublicNode& pn = g.tree().nodes[node];
  if (node >= g.preflop_nodes()) {
    pol.postflop->row(node, g.infoset_class(node, d), out);
    return;
  }
  const rules::PreflopTree& t = g.rules_tree();
  const rules::Node& nd = t.node(int32_t(node));
  const double* row = pol.preflop.data() + size_t(K) * size_t(t.action_offset(nd.decision)) +
                      size_t(d.cls[size_t(pn.actor)]) * nd.num_edges;
  std::copy(row, row + nd.num_edges, out);
}

double se_of(double s0, double s1, double q0, double q1, double q2) {
  if (!(s0 > 0)) return std::numeric_limits<double>::infinity();
  const double m = s1 / s0;
  const double v = q2 - 2 * m * q1 + m * m * q0;
  return std::sqrt(std::max(v, 0.0)) / s0;
}
}  // namespace

NodeValues node_values(const PreflopGame& g, std::span<const double> profile, std::span<const int32_t> line,
                       int64_t deals, uint64_t seed, ThreadPool* pool) {
  return node_values(g, Policy{profile, nullptr}, line, {}, deals, seed, pool);
}

NodeValues node_values(const PreflopGame& g, const Policy& pol, std::span<const int32_t> line,
                       std::span<const Card> board, int64_t deals, uint64_t seed, ThreadPool* pool) {
  ValueOptions o;
  o.max_deals = deals;
  o.combo = g.settings().hu_combo;
  return node_values(g, pol, line, board, o, seed, pool);
}

NodeValues node_values(const PreflopGame& g, const Policy& pol, std::span<const int32_t> line,
                       std::span<const Card> board, const ValueOptions& opt, uint64_t seed, ThreadPool* pool) {
  const auto t_start = std::chrono::steady_clock::now();
  check_policy(g, pol);
  if (line.empty() || line.front() != 0) throw std::invalid_argument("node_values: the line starts at the root");
  if (board.size() > 5) throw std::invalid_argument("node_values: at most 5 board cards");
  const PublicTree& pt = g.tree();
  const int n = g.num_players();
  const uint32_t node = uint32_t(line.back());
  if (node >= pt.size()) throw std::invalid_argument("node_values: node out of range");
  const PublicNode& nd = pt.nodes[node];
  const bool decision = nd.kind == NodeKind::kDecision;
  const int k = decision ? int(nd.num_children) : 0;
  const int actor = decision ? int(nd.actor) : -1;
  const bool post = node >= g.preflop_nodes();
  const int C = post ? kNumCombos : K;
  const int nb = int(board.size());
  CardMask board_mask = 0;
  for (Card c : board) board_mask |= card_bit(c);
  std::vector<uint32_t> taken(line.size(), 0);
  for (size_t j = 0; j + 1 < line.size(); ++j) {
    const auto kids = pt.child_ids(uint32_t(line[j]));
    const auto it = std::find(kids.begin(), kids.end(), uint32_t(line[j + 1]));
    if (it == kids.end()) throw std::invalid_argument("node_values: the line is not a path of the tree");
    taken[j] = uint32_t(it - kids.begin());
  }
  double paid[kMaxSeats];
  for (int s = 0; s < n; ++s) paid[s] = g.paid_at(node, s);

  // ---- The seats' ranges at the node
  std::vector<SeatRange> R(static_cast<size_t>(n));
  {
    const auto& weights = g.settings().weights;
    const rules::PreflopTree& t = g.rules_tree();
    for (int s = 0; s < n; ++s) {
      SeatRange& sr = R[size_t(s)];
      sr.exited = (nd.exited >> s) & 1;
      for (int i = 0; i < kNumCombos; ++i) {
        const double w = weights.empty() ? 1.0 : double(weights[size_t(s)][size_t(i)]);
        sr.init[size_t(i)] = (combo_mask(i) & board_mask) ? 0.0 : std::max(w, 0.0);
        sr.reach[size_t(i)] = 1.0;
      }
    }
    double row[kMaxActions];
    for (size_t j = 0; j + 1 < line.size(); ++j) {
      const uint32_t id = uint32_t(line[j]);
      const PublicNode& p = pt.nodes[id];
      if (p.kind != NodeKind::kDecision) continue;
      SeatRange& sr = R[size_t(p.actor)];
      if (id < g.preflop_nodes()) {
        const rules::Node& rn = t.node(int32_t(id));
        const double* base = pol.preflop.data() + size_t(K) * size_t(t.action_offset(rn.decision));
        for (int i = 0; i < kNumCombos; ++i)
          sr.reach[size_t(i)] *= base[size_t(hand_class_of_combo(i)) * rn.num_edges + taken[j]];
      } else {
        const int slot = g.street_slot(id);
        if (nb < 3 + slot) throw std::invalid_argument("node_values: the board is shorter than the line's streets");
        for (int i = 0; i < kNumCombos; ++i) {
          if (!(sr.init[size_t(i)] > 0)) continue;
          pol.postflop->row(id, g.buckets()->bucket(slot, combo_hole(i), board.data()), row);
          sr.reach[size_t(i)] *= row[taken[j]];
        }
      }
    }
    for (SeatRange& sr : R) sr.finish();
  }
  bool reachable = true;
  for (const SeatRange& sr : R) reachable = reachable && sr.total > 0;

  NodeValues out;
  out.classes = C;
  const double nan = std::numeric_limits<double>::quiet_NaN();
  out.ev.assign(size_t(n * C), nan);
  out.weight.assign(size_t(n * C), 0.0);
  out.ev_se.assign(size_t(n * C), nan);
  out.action_ev.assign(size_t(k * C), nan);
  out.action_se.assign(size_t(k * C), nan);
  const auto index_of = [&](int combo) { return post ? combo : hand_class_of_combo(combo); };
  // Folded seats: exactly 0 (they lost what they put in, the convention's origin).
  for (int s = 0; s < n; ++s) {
    if (!R[size_t(s)].exited) continue;
    for (int i = 0; i < kNumCombos; ++i) {
      if (!(R[size_t(s)].init[size_t(i)] > 0)) continue;
      const size_t j = size_t(s * C + index_of(i));
      out.ev[j] = 0;
      out.ev_se[j] = 0;
      out.weight[j] = 1;
    }
  }
  if (!reachable) return out;

  // ---- Targets
  std::vector<Target> targets;
  std::vector<int32_t> target_of(size_t(n * C), -1);
  for (int s = 0; s < n; ++s) {
    const SeatRange& sr = R[size_t(s)];
    if (sr.exited) continue;
    std::vector<Target> per(static_cast<size_t>(C));
    std::vector<double> reach_mass(size_t(C), 0.0);
    for (int i = 0; i < kNumCombos; ++i) {
      if (!(sr.init[size_t(i)] > 0)) continue;
      Target& t = per[size_t(index_of(i))];
      t.zc += sr.init[size_t(i)];
      t.combo[size_t(t.ncombo)] = uint16_t(i);
      t.iw[size_t(t.ncombo)] = sr.init[size_t(i)];
      ++t.ncombo;
      reach_mass[size_t(index_of(i))] += sr.r[size_t(i)];
    }
    for (int c = 0; c < C; ++c) {
      Target& t = per[size_t(c)];
      if (t.ncombo == 0) continue;
      if (opt.reached_only && !(reach_mass[size_t(c)] > 0)) continue;
      t.seat = s;
      t.idx = c;
      t.zc /= sr.total;
      target_of[size_t(s * C + c)] = int32_t(targets.size());
      targets.push_back(t);
    }
  }
  const size_t T = targets.size();
  if (T == 0) return out;

  // ---- Heads-up leaves at the combo equity: only where that is the game's own expectation over the boards. That
  // needs a two-seat game (with three or more seats a folded seat's hole cards are dead: they change the board
  // distribution, which the table does not model; review fix, mc19.md §6) and a split that divides evenly (the
  // linear form pays a tie as half the pot: exact without an odd chip), the conditions of the game's own
  // hu_combo expectation (nlhe_game.hpp). Everywhere else the dealt board.
  std::vector<HuLeaf> hu(g.terminals().size());
  if (opt.combo && n == 2 && g.settings().model == TerminalModel::kTrueGame) {
    for (size_t ti = 0; ti < g.terminals().size(); ++ti) {
      const Terminal& t = g.terminals()[ti];
      if (t.kind == rules::NodeKind::kFold || t.eqr || t.expect || std::popcount(uint32_t(t.live)) != 2) continue;
      HuLeaf l;
      std::array<double, kMaxSeats> tie{};
      const int a = std::countr_zero(uint32_t(t.live)), b = std::countr_zero(uint32_t(t.live) & (uint32_t(t.live) - 1));
      for (int o = 0; o < 3; ++o) {  // a wins, b wins, a split
        Deal f{};
        f.ranked = (1u << a) | (1u << b);
        f.rank[size_t(a)] = o == 1 ? 1 : 2;
        f.rank[size_t(b)] = o == 0 ? 1 : 2;
        auto& dst = o == 0 ? l.aw : o == 1 ? l.bw : tie;
        for (int s = 0; s < n; ++s) dst[size_t(s)] = g.utility(uint32_t(t.node), s, f);
      }
      bool even = true;
      for (int s = 0; s < n; ++s) even = even && 2 * tie[size_t(s)] == l.aw[size_t(s)] + l.bw[size_t(s)];
      if (!even) continue;
      l.a = int8_t(a);
      l.b = int8_t(b);
      hu[ti] = l;
    }
  }
  const Ctx ctx{g, pol, pt, hu, opt.combo, post, opt.roulette};

  // ---- One sample: the deal (joint: target < 0) and its weighted values
  const size_t stride = T * kStat + size_t(k) * size_t(C) * kAStat;
  // Draws the deal; returns the weight (0: no deal).
  const auto draw_deal = [&](int tgt, RngStream& rng, Deal& d) -> double {
    Card used[2 * kMaxSeats + 5];
    int nu = 0;
    CardMask um = board_mask;
    for (int b = 0; b < nb; ++b) used[nu++] = board[size_t(b)];
    double w = 1;
    const auto place = [&](int s, int combo) {
      const Hole h = combo_hole(combo);
      d.hole[size_t(s)] = h;
      d.cls[size_t(s)] = uint8_t(hand_class_of_combo(combo));
      used[nu++] = h.c1;
      used[nu++] = h.c2;
      um |= h.mask();
    };
    const Target* tg = tgt >= 0 ? &targets[size_t(tgt)] : nullptr;
    for (int s = 0; s < n; ++s) {
      if (tg && s == tg->seat) {
        // The target's seat in its turn: a hand of its stratum by initial weight, among the free cards.
        double cw[16], z = 0;
        for (int i = 0; i < tg->ncombo; ++i) {
          if (!(combo_mask(tg->combo[size_t(i)]) & um)) z += tg->iw[size_t(i)];
          cw[i] = z;
        }
        if (!(z > 0)) return 0.0;
        const double x = rng.uniform() * z;
        int pick = -1;
        for (int i = 0; i < tg->ncombo; ++i) {
          if (combo_mask(tg->combo[size_t(i)]) & um) continue;
          pick = i;
          if (x < cw[i]) break;
        }
        w *= z / R[size_t(s)].total;
        place(s, tg->combo[size_t(pick)]);
        continue;
      }
      const SeatRange& sr = R[size_t(s)];
      const double z = sr.free_mass(used, nu);
      if (!(z > 0)) return 0.0;
      const int c = sr.draw(um, rng);
      if (c < 0) return 0.0;
      w *= z / sr.total;
      place(s, c);
    }
    // The rest of the board from the cards left.
    std::array<Card, kNumCards> rest;
    int m = 0;
    for (int c = 0; c < kNumCards; ++c)
      if (!((um >> c) & 1)) rest[size_t(m++)] = Card(c);
    for (int b = 0; b < nb; ++b) d.board[size_t(b)] = board[size_t(b)];
    for (int b = nb; b < 5; ++b) {
      const int i = b - nb;
      const int j = i + int(rng.below(uint32_t(m - i)));
      std::swap(rest[size_t(i)], rest[size_t(j)]);
      d.board[size_t(b)] = rest[size_t(i)];
    }
    d.ranked = 0;
    d.board_ready = false;
    d.bucketed = 0;
    return w;
  };
  // Adds the sample's values into acc (layout `stride`; a stratified item's acc holds only its target).
  const auto sample = [&](int tgt, uint64_t id, double* acc, bool full) {
    RngStream rng(seed, id, 0, RngPurpose::kValuePass);
    Deal d{};
    const double w0 = draw_deal(tgt, rng, d);
    if (!(w0 > 0)) return;
    double u[kMaxSeats], uc[kMaxActions][kMaxSeats], row[kMaxActions];
    if (decision) {
      actor_row(g, pol, node, d, row);
      std::fill(u, u + n, 0.0);
      for (int a = 0; a < k; ++a) {
        eval(ctx, pt.child(node, uint32_t(a)), d, rng, uc[a], 1.0);
        for (int s = 0; s < n; ++s) u[s] += row[a] * uc[a][s];
      }
    } else {
      eval(ctx, node, d, rng, u, 1.0);
    }
    const auto add = [&](size_t ti, double w, int s, double* base, double* abase) {
      const double v = u[s] + paid[s], w2 = w * w;
      double* st = base + ti * kStat;
      st[0] += w;
      st[1] += w * v;
      st[2] += w2;
      st[3] += w2 * v;
      st[4] += w2 * v * v;
      st[5] += 1;
      if (s == actor && abase)
        for (int a = 0; a < k; ++a) {
          const double va = uc[a][s] + paid[s];
          double* as = abase + size_t(a) * kAStat;
          as[0] += w * va;
          as[1] += w2 * va;
          as[2] += w2 * va * va;
        }
    };
    if (!full) {  // stratified: acc = [kStat target sums][k x kAStat action sums]
      add(0, w0, targets[size_t(tgt)].seat, acc, acc + kStat);
      return;
    }
    for (int s = 0; s < n; ++s) {
      if (R[size_t(s)].exited) continue;
      const int combo = combo_index(d.hole[size_t(s)]);
      const int c = index_of(combo);
      const int32_t ti = target_of[size_t(s * C + c)];
      if (ti < 0) continue;
      double* abase = s == actor ? acc + T * kStat + size_t(c) * size_t(k) * kAStat : nullptr;
      add(size_t(ti), w0 * targets[size_t(ti)].zc, s, acc, abase);
    }
  };

  // ---- Rounds
  std::vector<double> tot(stride, 0.0);
  std::vector<double> joint_hits(T, 0.0);  // joint samples landing in each target
  int64_t joint_done = 0, done = 0;
  uint64_t next_id = 0;
  const int64_t budget = std::max<int64_t>(opt.max_deals, 1);
  std::atomic<bool> late{false};
  const auto elapsed = [&]() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
  };
  const bool trace = std::getenv("GS_MC19_TRACE") != nullptr;  // diagnostics: rounds, deals and times on stderr
  const auto past_deadline = [&]() {
    if (!(opt.max_seconds > 0)) return false;
    if (late.load(std::memory_order_relaxed)) return true;
    const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    if (el > opt.max_seconds) late.store(true, std::memory_order_relaxed);
    return el > opt.max_seconds;
  };
  std::vector<double> lane_acc;
  std::vector<int64_t> lane_count(kLanes);
  const auto run_round = [&](int64_t J, const std::vector<int64_t>& m) {
    // Work: kLanes joint lanes (J deals), then stratified items of at most kItem deals.
    struct Item {
      int tgt;
      int64_t count;
      uint64_t id0;
    };
    std::vector<Item> items;
    // J joint deals split exactly over the lanes (the first J % kLanes lanes take one more): max_deals is a cap.
    const int64_t per_lane = J > 0 ? J / kLanes : 0, extra = J > 0 ? J % kLanes : 0;
    const auto lane_deals = [&](size_t w) { return per_lane + (int64_t(w) < extra ? 1 : 0); };
    const auto lane_id0 = [&](size_t w) { return uint64_t(w) * uint64_t(per_lane) + uint64_t(std::min<int64_t>(int64_t(w), extra)); };
    const uint64_t joint_id0 = next_id;
    next_id += uint64_t(std::max<int64_t>(J, 0));
    for (size_t i = 0; i < T; ++i)
      for (int64_t b = 0; b < m[i]; b += kItem) {
        const int64_t c = std::min<int64_t>(kItem, m[i] - b);
        items.push_back({int(i), c, next_id});
        next_id += uint64_t(c);
      }
    const size_t lanes = J > 0 ? size_t(kLanes) : 0;
    const size_t small = kStat + size_t(k) * kAStat;
    lane_acc.assign(lanes * stride, 0.0);
    std::fill(lane_count.begin(), lane_count.end(), 0);
    std::vector<double> item_acc(items.size() * small, 0.0);
    std::vector<int64_t> item_count(items.size(), 0);
    auto body = [&](size_t w, int) {
      if (w < lanes) {
        double* acc = lane_acc.data() + w * stride;
        const int64_t cnt = lane_deals(w);
        const uint64_t id0 = joint_id0 + lane_id0(w);
        for (int64_t i = 0; i < cnt; ++i) {
          if (i % kSub == 0 && past_deadline()) break;
          sample(-1, id0 + uint64_t(i), acc, true);
          ++lane_count[w];
        }
        return;
      }
      const size_t it = w - lanes;
      const Item& item = items[it];
      double* acc = item_acc.data() + it * small;
      for (int64_t i = 0; i < item.count; ++i) {
        if (i % kSub == 0 && past_deadline()) break;
        sample(item.tgt, item.id0 + uint64_t(i), acc, false);
        ++item_count[it];
      }
    };
    const size_t work = lanes + items.size();
    if (pool) pool->parallel_for(0, work, 1, body);
    else
      for (size_t w = 0; w < work; ++w) body(w, 0);
    // Reduce in a fixed order.
    for (size_t l = 0; l < lanes; ++l) {
      const double* a = lane_acc.data() + l * stride;
      for (size_t j = 0; j < stride; ++j) tot[j] += a[j];
      joint_done += lane_count[l];
      done += lane_count[l];
    }
    if (lanes)
      for (size_t i = 0; i < T; ++i) {
        double hits = 0;
        for (size_t l = 0; l < lanes; ++l) hits += lane_acc[l * stride + i * kStat + 5];
        joint_hits[i] += hits;
      }
    for (size_t it = 0; it < items.size(); ++it) {
      const Item& item = items[it];
      const double* a = item_acc.data() + it * small;
      double* st = tot.data() + size_t(item.tgt) * kStat;
      for (int j = 0; j < kStat; ++j) st[j] += a[j];
      const Target& t = targets[size_t(item.tgt)];
      if (t.seat == actor) {
        double* as = tot.data() + T * kStat + size_t(t.idx) * size_t(k) * kAStat;
        for (int j = 0; j < k * kAStat; ++j) as[j] += a[kStat + j];
      }
      done += item_count[it];
    }
    ++out.rounds;
  };
  // A target's error: the largest of its value's and (the actor's) action values' standard errors.
  const auto target_se = [&](size_t i) {
    const double* st = tot.data() + i * kStat;
    double se = se_of(st[0], st[1], st[2], st[3], st[4]);
    const Target& t = targets[i];
    if (t.seat == actor) {
      const double* as = tot.data() + T * kStat + size_t(t.idx) * size_t(k) * kAStat;
      for (int a = 0; a < k; ++a)
        se = std::max(se, se_of(st[0], as[a * kAStat], st[2], as[a * kAStat + 1], as[a * kAStat + 2]));
    }
    return se;
  };

  {
    // Half of a small budget is kept for the stratified deals of the targets the joint deals miss.
    const int64_t j0 = std::min<int64_t>(std::max<int64_t>(budget / 2, 1), std::max<int64_t>(4096, 8 * int64_t(T)));
    run_round(j0, std::vector<int64_t>(T, 0));
    if (trace) std::fprintf(stderr, "mc19 values: node %u, %zu targets, round 0 J=%lld %.3f s\n", node, T, (long long)j0, elapsed());
  }
  bool cut = false;  // the last round was cut to the time left
  while (out.rounds < opt.max_rounds && done < budget && !past_deadline()) {
    const int64_t left = budget - done;
    if (left < std::min<int64_t>(kItem, budget / 64)) break;  // the rest would not move an estimate
    // Deals each target still needs, and what a joint deal yields it.
    std::vector<double> need(T, 0.0), yield(T, 0.0);
    double var_sum = 0;
    std::vector<double> var(T, 0.0);
    for (size_t i = 0; i < T; ++i) {
      const double cnt = tot[i * kStat + 5];
      const double se = target_se(i);
      var[i] = std::isfinite(se) ? cnt * se * se : 0.0;
      var_sum += var[i];
      yield[i] = joint_done > 0 ? joint_hits[i] / double(joint_done) : 0.0;
    }
    for (size_t i = 0; i < T; ++i) {
      const double cnt = tot[i * kStat + 5];
      const double se = target_se(i);
      double x = 0;
      if (opt.se_target > 0) {
        if (std::isfinite(se) && se > opt.se_target) x = cnt * (se * se / (opt.se_target * opt.se_target) - 1);
      } else if (var_sum > 0) {
        x = double(left) * var[i] / var_sum;
      }
      if (cnt < double(opt.min_samples)) x = std::max(x, double(opt.min_samples) - cnt);
      // Noisy estimates: at most 4x the deals a target already has per round.
      x = std::min(x, std::max(4 * cnt, 4.0 * double(opt.min_samples)));
      need[i] = x;
    }
    // Joint deals J minimizing J + sum_i max(0, need_i - J yield_i): grow J while the targets it still serves
    // yield more than one useful deal per joint deal.
    std::vector<std::pair<double, double>> bp;  // (need / yield, yield)
    double ysum = 0;
    for (size_t i = 0; i < T; ++i)
      if (need[i] > 0 && yield[i] > 0) {
        bp.emplace_back(need[i] / yield[i], yield[i]);
        ysum += yield[i];
      }
    std::sort(bp.begin(), bp.end());
    double J = 0;
    for (const auto& [b, y] : bp) {
      if (ysum <= 1) break;
      J = b;
      ysum -= y;
    }
    std::vector<int64_t> m(T, 0);
    double total = J;
    for (size_t i = 0; i < T; ++i) {
      const double x = std::max(0.0, need[i] - J * yield[i]);
      m[i] = int64_t(std::ceil(x));
      total += double(m[i]);
    }
    cut = false;
    if (!(total >= 1)) break;
    // Under a time cap, a round no larger than the deals the time left affords at the rate so far (a round cut
    // by the deadline leaves the targets of its last items short).
    double afford = double(left);
    if (opt.max_seconds > 0) {
      const double el = elapsed();
      if (el > 0) afford = std::min(afford, 0.9 * double(done) / el * (opt.max_seconds - el));
    }
    if (total > afford) {
      cut = afford < double(left);  // the time, not the deals, limits this round
      const double f = std::max(afford, 0.0) / total;
      J *= f;
      for (int64_t& x : m) x = int64_t(std::floor(double(x) * f));
      // A target without a deal yet gets one while they last (a value, however rough, rather than none).
      double sum = J;
      for (const int64_t x : m) sum += double(x);
      for (size_t i = 0; i < T && sum + 1 <= afford; ++i)
        if (m[i] == 0 && tot[i * kStat + 5] == 0 && need[i] > 0) {
          m[i] = 1;
          sum += 1;
        }
      if (!(J >= 1) && std::all_of(m.begin(), m.end(), [](int64_t x) { return x == 0; })) break;
    }
    run_round(int64_t(J), m);
    if (trace) std::fprintf(stderr, "mc19 values: round %d J=%.0f strat=%.0f done=%lld %.3f s\n", out.rounds, J,
                            total - J, (long long)done, elapsed());
  }
  out.deals = done;
  out.timed_out = late.load() || cut;
  if (trace) {
    double worst = 0;
    for (size_t i = 0; i < T; ++i) worst = std::max(worst, target_se(i));
    std::fprintf(stderr, "mc19 values: %d rounds, %lld deals, %.3f s%s, worst se %.3g\n", out.rounds, (long long)done,
                 elapsed(), out.timed_out ? " (time cap)" : "", worst);
  }

  // ---- Results. An error from fewer than max(min_samples, kMinSeSamples) samples is not reported (+inf: no usable
  // error yet): the delta method gives 0 from one sample and badly understates from a few (review fix).
  const double min_n = double(std::max<int64_t>(opt.min_samples, kMinSeSamples));
  const double inf = std::numeric_limits<double>::infinity();
  for (size_t i = 0; i < T; ++i) {
    const Target& t = targets[i];
    const double* st = tot.data() + i * kStat;
    if (!(st[0] > 0)) continue;
    const bool few = st[5] < min_n;
    const size_t j = size_t(t.seat * C + t.idx);
    out.weight[j] = st[0];
    out.ev[j] = st[1] / st[0];
    out.ev_se[j] = few ? inf : se_of(st[0], st[1], st[2], st[3], st[4]);
    if (t.seat == actor) {
      const double* as = tot.data() + T * kStat + size_t(t.idx) * size_t(k) * kAStat;
      for (int a = 0; a < k; ++a) {
        out.action_ev[size_t(a * C + t.idx)] = as[a * kAStat] / st[0];
        out.action_se[size_t(a * C + t.idx)] =
            few ? inf : se_of(st[0], as[a * kAStat], st[2], as[a * kAStat + 1], as[a * kAStat + 2]);
      }
    }
  }
  return out;
}

}  // namespace gs::mccfr::nlhe
