// PL4: the K-generic exact engine (docs/design/pl4.md): hand sets, card-removal bins, rank groups, the Omaha fold /
// showdown kernels against an O(n^2) brute force, OmahaSolver against RefSolver at K = 2 (PV1) and against an
// independent brute-force best response, determinism over thread counts, convergence, zero-sum and suit symmetry.

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/omaha_terminal.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "gpusolver/solver_ref.hpp"
#include "test_framework.hpp"

using namespace gs;

namespace {

std::vector<Card> cards_of(const char* s) { return *parse_cards(s); }

CardMask mask_of_cards(const std::vector<Card>& b) {
  CardMask m = 0;
  for (Card c : b) m |= card_bit(c);
  return m;
}

// n distinct random K-card hands disjoint from `dead` (n <= live count), random weights in (0, 1].
HandSet random_set(int k, CardMask dead, int n, std::mt19937_64& rng, std::vector<HoleCards>* pool = nullptr) {
  const HandSpace space(k);
  std::vector<HoleCards> all;
  if (pool) {
    all = *pool;
  } else {
    space.for_each_live(dead, [&](HandIndex, const HoleCards& h) { all.push_back(h); });
  }
  std::shuffle(all.begin(), all.end(), rng);
  all.resize(std::min(all.size(), size_t(n)));
  std::uniform_real_distribution<float> u(0.05f, 1.0f);
  std::vector<float> w(all.size());
  for (float& x : w) x = u(rng);
  return make_hand_set(k, all, w);
}

HandSet full_set(int k, CardMask dead) {
  const HandSpace space(k);
  std::vector<float> dense(space.size(), 1.0f);
  return hand_set_from_dense(space, dense, dead);
}

HandRank naive_rank(bool exactly_two, const HoleCards& h, const std::array<Card, 5>& board) {
  if (exactly_two) return evaluate_omaha(h.cards(), std::span<const Card>(board.data(), 5));
  std::vector<Card> c(board.begin(), board.end());
  c.push_back(h.c[0]);
  c.push_back(h.c[1]);
  return evaluate_hand(std::span<const Card>(c));
}

double max_abs(const std::vector<double>& v) {
  double m = 0;
  for (double x : v) m = std::max(m, std::fabs(x));
  return m;
}

// G1 for one (k, rule, board): k_fold on the river and on its 3 / 4 card prefixes, k_showdown raked and unraked.
void check_kernels(int k, bool exactly_two, const std::array<Card, 5>& board, int n, uint64_t seed) {
  std::mt19937_64 rng(seed);
  // Hands disjoint from the flop only, so the turn and river cards block some; both lists drawn from one pool so
  // identical hands occur.
  const CardMask flop = card_bit(board[0]) | card_bit(board[1]) | card_bit(board[2]);
  std::vector<HoleCards> pool;
  {
    const HandSpace space(k);
    std::vector<HoleCards> live;
    space.for_each_live(flop, [&](HandIndex, const HoleCards& h) { live.push_back(h); });
    std::shuffle(live.begin(), live.end(), rng);
    live.resize(std::min(live.size(), size_t(n) * 3 / 2));
    pool = live;
  }
  const HandSet h0 = random_set(k, flop, n, rng, &pool);
  const HandSet h1 = random_set(k, flop, n, rng, &pool);
  const SubsetIndex ix(h0, h1);
  const OmahaRiverRanks rk(exactly_two, h0, h1, {board});
  TerminalScratch ts;
  const std::array<const HandSet*, 2> hs = {&h0, &h1};
  std::array<std::vector<HandRank>, 2> rank;
  for (int p = 0; p < 2; ++p)
    for (int i = 0; i < hs[p]->size(); ++i)
      rank[p].push_back((hs[p]->masks[size_t(i)] & mask_of_cards({board.begin(), board.end()}))
                            ? HandRank(0)
                            : naive_rank(exactly_two, hs[p]->cards[size_t(i)], board));
  std::uniform_real_distribution<float> u(0.f, 1.f);
  double worst = 0;
  for (int trav = 0; trav < 2; ++trav) {
    const HandSet& t = *hs[trav];
    const HandSet& o = *hs[1 - trav];
    std::vector<float> reach(size_t(o.size()));
    for (float& r : reach) r = u(rng) < 0.2f ? 0.f : u(rng);
    std::vector<float> out(size_t(t.size()));
    // Folds on flop, turn and river.
    for (int nb = 3; nb <= 5; ++nb) {
      CardMask bm = 0;
      for (int c = 0; c < nb; ++c) bm |= card_bit(board[size_t(c)]);
      const double pay = 0.37;
      k_fold(ix, t, o, trav, bm, reach.data(), pay, out.data(), ts);
      std::vector<double> ref(size_t(t.size()), 0.0);
      for (int i = 0; i < t.size(); ++i) {
        if (t.masks[size_t(i)] & bm) continue;
        double s = 0;
        for (int j = 0; j < o.size(); ++j)
          if (!(o.masks[size_t(j)] & (bm | t.masks[size_t(i)]))) s += reach[size_t(j)];
        ref[size_t(i)] = pay * s;
      }
      const double m = max_abs(ref);
      for (int i = 0; i < t.size(); ++i) {
        const double e = std::fabs(double(out[size_t(i)]) - ref[size_t(i)]);
        worst = std::max(worst, e / std::max(m, 1e-30));
        if (e > 1e-6 * m) {
          CHECK(e <= 1e-6 * m);
          std::fprintf(stderr, "  fold k=%d nb=%d trav=%d i=%d: %.9g vs %.9g\n", k, nb, trav, i, out[size_t(i)],
                       ref[size_t(i)]);
          return;
        }
      }
    }
    // Showdowns, unraked and raked.
    const CardMask bm = rk.board_mask(0);
    for (int raked = 0; raked < 2; ++raked) {
      const double pay = 0.71, rake = raked ? -0.05 : 0.0;
      k_showdown(ix, rk, trav, 0, reach.data(), pay, rake, out.data(), ts);
      std::vector<double> ref(size_t(t.size()), 0.0);
      for (int i = 0; i < t.size(); ++i) {
        if (t.masks[size_t(i)] & bm) continue;
        double win = 0, lose = 0, all = 0;
        for (int j = 0; j < o.size(); ++j) {
          if (o.masks[size_t(j)] & (bm | t.masks[size_t(i)])) continue;
          const double r = reach[size_t(j)];
          all += r;
          if (rank[trav][size_t(i)] > rank[1 - trav][size_t(j)]) win += r;
          if (rank[trav][size_t(i)] < rank[1 - trav][size_t(j)]) lose += r;
        }
        ref[size_t(i)] = pay * (win - lose) + rake * all;
      }
      const double m = max_abs(ref);
      for (int i = 0; i < t.size(); ++i) {
        const double e = std::fabs(double(out[size_t(i)]) - ref[size_t(i)]);
        worst = std::max(worst, e / std::max(m, 1e-30));
        if (e > 1e-6 * m) {
          CHECK(e <= 1e-6 * m);
          std::fprintf(stderr, "  showdown k=%d raked=%d trav=%d i=%d: %.9g vs %.9g\n", k, raked, trav, i,
                       out[size_t(i)], ref[size_t(i)]);
          return;
        }
      }
    }
  }
  // Group order equals rank order, for every live hand of both lists.
  for (int p = 0; p < 2; ++p)
    for (int i = 0; i < hs[p]->size(); ++i) {
      const uint8_t g = rk.groups(p, 0)[i];
      if (rank[p][size_t(i)] == 0) {
        CHECK_EQ(int(g), int(OmahaRiverRanks::kBlocked));
      } else {
        CHECK(g != OmahaRiverRanks::kBlocked);
        if (g != OmahaRiverRanks::kBlocked) CHECK_EQ(int(rk.group_rank(0, g)), int(rank[p][size_t(i)]));
      }
    }
  (void)worst;
}

std::array<Card, 5> board5(const char* s) {
  const auto v = cards_of(s);
  return {v[0], v[1], v[2], v[3], v[4]};
}

TreeConfig pl_config(Street st, int pot, int stack, const char* bet, const char* raise) {
  TreeConfig c;
  c.initial_street = st;
  c.starting_pot = pot;
  c.effective_stack = stack;
  c.limit = BetLimit::kPotLimit;
  for (int s = street_index(st); s < kNumStreets; ++s) c.set_sizes(Street(s), BetSizeOptions::parse(bet, raise));
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0;
  return c;
}

// ---- Independent brute-force evaluation of a strategy profile (G6) ----
// For each hand i of `p`: walk the tree with the opponent's reach over its hands; deal every card not on the board
// and not in hand i with probability 1 / (52 - board - 2K); at p's decisions take the max (best response) or the
// average strategy's mix; terminals sum over compatible opponent hands with ranks from evaluate_omaha /
// evaluate_hand. Returns sum_i w_i v_i with payoffs / N (N by the O(n^2) pair loop).
struct Brute {
  const OmahaSolver& s;
  bool exactly_two;
  int k;
  double n_comb = 0;
  std::vector<std::vector<float>> avg;  // [instance id] strategy rows
  std::vector<std::vector<int>> inst;   // [node][board] -> index into avg

  explicit Brute(const OmahaSolver& solver) : s(solver) {
    exactly_two = variant_info(s.variant()).exactly_two;
    k = s.hands(0).k;
    for (int i = 0; i < s.num_hands(0); ++i)
      for (int j = 0; j < s.num_hands(1); ++j)
        if (!(s.hands(0).masks[size_t(i)] & s.hands(1).masks[size_t(j)]))
          n_comb += double(s.hands(0).weights[size_t(i)]) * s.hands(1).weights[size_t(j)];
    inst.assign(s.tree().size(), {});
    for (const NodeRef r : s.decision_instances()) {
      auto& v = inst[r.node];
      if (v.size() <= size_t(r.board)) v.resize(size_t(r.board) + 1, -1);
      v[size_t(r.board)] = int(avg.size());
      avg.push_back(s.average_strategy(r));
    }
  }

  double value(int p, bool br, int i, uint32_t node, int board, std::vector<double> reach) const {
    const ActionTree& t = s.tree();
    const TreeNode& n = t.node(node);
    const HandSet& me = s.hands(p);
    const HandSet& op = s.hands(1 - p);
    if (n.kind == NodeKind::kDecision) {
      const auto& row = avg[size_t(inst[node][size_t(board)])];
      const int kk = n.num_children;
      if (n.player == p) {
        double best = -1e300, mix = 0;
        for (int a = 0; a < kk; ++a) {
          const double v = value(p, br, i, t.children(node)[size_t(a)], board, reach);
          best = std::max(best, v);
          mix += double(row[size_t(a) * me.size() + size_t(i)]) * v;
        }
        return br ? best : mix;
      }
      double sum = 0;
      for (int a = 0; a < kk; ++a) {
        std::vector<double> r2(reach.size());
        for (size_t j = 0; j < reach.size(); ++j) r2[j] = reach[j] * row[size_t(a) * op.size() + j];
        sum += value(p, br, i, t.children(node)[size_t(a)], board, r2);
      }
      return sum;
    }
    const BoardInstance& bi = s.board(n.street, board);
    CardMask bm = 0;
    for (int c = 0; c < bi.num_cards; ++c) bm |= card_bit(bi.cards[size_t(c)]);
    if (n.kind == NodeKind::kChance) {
      const uint32_t child = t.children(node)[0];
      const double prob = 1.0 / double(kNumCards - bi.num_cards - 2 * k);
      const auto [b0, b1] = s.child_boards(n.street, board);
      double sum = 0;
      for (int cb = b0; cb < b1; ++cb) {
        const BoardInstance& ci = s.board(t.node(child).street, cb);
        const Card c = ci.cards[size_t(ci.num_cards - 1)];
        if (me.masks[size_t(i)] & card_bit(c)) continue;
        std::vector<double> r2(reach.size());
        for (size_t j = 0; j < reach.size(); ++j) r2[j] = (op.masks[j] & card_bit(c)) ? 0.0 : reach[j] * prob;
        sum += value(p, br, i, child, cb, r2);
      }
      return sum;
    }
    const double pay = t.payoff(node, p) / n_comb;
    double acc = 0;
    if (n.kind == NodeKind::kFold) {
      for (size_t j = 0; j < reach.size(); ++j)
        if (!(op.masks[j] & (bm | me.masks[size_t(i)]))) acc += reach[j];
      return pay * acc;
    }
    const std::array<Card, 5> b5 = bi.cards;
    const HandRank ri = naive_rank(exactly_two, me.cards[size_t(i)], b5);
    for (size_t j = 0; j < reach.size(); ++j) {
      if (op.masks[j] & (bm | me.masks[size_t(i)])) continue;
      const HandRank rj = naive_rank(exactly_two, op.cards[j], b5);
      acc += ri > rj ? reach[j] : ri < rj ? -reach[j] : 0.0;
    }
    return pay * acc;
  }

  double total(int p, bool br) const {
    const HandSet& op = s.hands(1 - p);
    double v = 0;
    for (int i = 0; i < s.num_hands(p); ++i) {
      std::vector<double> reach(op.weights.begin(), op.weights.end());
      for (size_t j = 0; j < reach.size(); ++j)
        if (op.masks[j] & s.hands(p).masks[size_t(i)]) reach[j] = 0;
      v += double(s.hands(p).weights[size_t(i)]) * value(p, br, i, 0, 0, reach);
    }
    return v;
  }
};

// Pseudo-random average strategy at every decision instance.
void randomize_profile(OmahaSolver& s, uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::uniform_real_distribution<float> u(0.01f, 1.f);
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& n = s.tree().node(r.node);
    std::vector<float> row(size_t(n.num_children) * size_t(s.num_hands(n.player)));
    for (float& x : row) x = u(rng);
    s.set_average_strategy(r, row.data());
  }
}

bool rel_close(double a, double b, double tol) { return std::fabs(a - b) <= tol * std::max(1e-12, std::fabs(b)); }

}  // namespace

// ---------------------------------------------------------------------------
// Hand sets and subset ids
// ---------------------------------------------------------------------------

TEST(plo_engine_hand_set) {
  const auto board = cards_of("AsKh7d");
  const CardMask dead = mask_of_cards(board);
  const HandSet f = full_set(4, dead);
  CHECK_EQ(f.size(), 211876);
  for (int i = 1; i < f.size(); ++i) CHECK(f.ids[size_t(i)] > f.ids[size_t(i - 1)]);
  bool ok = true;
  for (int i = 0; i < f.size(); ++i)
    ok = ok && f.masks[size_t(i)] == f.cards[size_t(i)].mask() && !(f.masks[size_t(i)] & dead) &&
         colex_index(f.cards[size_t(i)]) == f.ids[size_t(i)];
  CHECK(ok);
  // make_hand_set sorts, drops zero weights, rejects duplicates.
  const HoleCards a = *parse_hole_cards("AhAdKsKc"), b = *parse_hole_cards("2c3c4c5c"), c = *parse_hole_cards("9h8h7s6s");
  const std::vector<HoleCards> hs = {a, b, c};
  const HandSet s = make_hand_set(4, hs, std::vector<float>{0.5f, 1.f, 0.f});
  CHECK_EQ(s.size(), 2);
  CHECK(s.ids[0] == colex_index(b) && s.ids[1] == colex_index(a));
  CHECK(s.weights[0] == 1.f && s.weights[1] == 0.5f);
  bool threw = false;
  try {
    make_hand_set(4, std::vector<HoleCards>{a, a}, std::vector<float>{1.f, 1.f});
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  // K = 2 from a hold'em list: colex order and the permutation back.
  const auto rb = cards_of("QsJh2d");
  const PrivateHands ph = private_hands(Range::parse("AA,KQs,72o"), mask_of_cards(rb));
  std::vector<int> perm;
  const HandSet h2 = hand_set_from_holes(ph, &perm);
  CHECK_EQ(h2.size(), ph.size());
  for (int i = 0; i < h2.size(); ++i) {
    CHECK(h2.masks[size_t(i)] == ph.hands[size_t(perm[size_t(i)])].mask());
    if (i > 0) CHECK(h2.ids[size_t(i)] > h2.ids[size_t(i - 1)]);
  }
}

TEST(plo_engine_subset_index) {
  // Full PLO4 range on a river: every 1-, 2- and 3-subset of the 47 live cards occurs, 1 + 47 + 1,081 + 16,215 bins.
  const auto river = cards_of("AsKh7d2c9s");
  const HandSet f = full_set(4, mask_of_cards(river));
  CHECK_EQ(f.size(), 178365);
  const SubsetIndex ix(f, f);
  CHECK_EQ(ix.num_bins(), 17344u);
  CHECK_EQ(ix.per_hand(), 14);
  // Every id decodes to the subset at its position; signs by size; same hand = itself.
  bool ok = true;
  for (int i = 0; i < f.size(); i += 97) {
    const uint32_t* id = ix.ids(0, i);
    const HoleCards& h = f.cards[size_t(i)];
    // Expected order: singletons, then pairs, then triples, each lexicographic in hand positions.
    std::vector<CardMask> want;
    for (int a = 0; a < 4; ++a) want.push_back(card_bit(h.c[size_t(a)]));
    for (int a = 0; a < 4; ++a)
      for (int b = a + 1; b < 4; ++b) want.push_back(card_bit(h.c[size_t(a)]) | card_bit(h.c[size_t(b)]));
    for (int a = 0; a < 4; ++a)
      for (int b = a + 1; b < 4; ++b)
        for (int c = b + 1; c < 4; ++c)
          want.push_back(card_bit(h.c[size_t(a)]) | card_bit(h.c[size_t(b)]) | card_bit(h.c[size_t(c)]));
    int m = 0;
    for (; m < 14; ++m) ok = ok && ix.bin_mask(id[m]) == want[size_t(m)] && id[m] != 0;
    ok = ok && m == 14 && ix.same_hand(0, i) == i;
  }
  CHECK(ok);
  // Bins of a narrowed pair of lists: only the subsets that occur.
  std::mt19937_64 rng(5);
  const HandSet a = random_set(5, mask_of_cards(river), 300, rng), b = random_set(5, mask_of_cards(river), 200, rng);
  const SubsetIndex jx(a, b);
  CHECK(jx.num_bins() <= 1u + 500u * 30u);
  CHECK_EQ(jx.per_hand(), 30);
  for (int i = 0; i < a.size(); ++i)
    for (int m = 0; m < 30; ++m) CHECK((jx.bin_mask(jx.ids(0, i)[m]) & ~a.masks[size_t(i)]) == 0);
}

// ---------------------------------------------------------------------------
// Kernels (G1, G2)
// ---------------------------------------------------------------------------

TEST(plo_engine_kernels_vs_brute_force) {
  const char* boards[] = {"2c2d3c3d4c", "AhKhQh2h7s", "9s9h9d9c2s", "Ts9s8h7h6d", "AsKdQcJhTs", "5c4d3h8s8c"};
  uint64_t seed = 11;
  for (const char* b : boards) {
    check_kernels(4, true, board5(b), 1200, seed++);
    check_kernels(2, false, board5(b), 600, seed++);
  }
  check_kernels(5, true, board5("2c2d3c3d4c"), 900, seed++);
  check_kernels(5, true, board5("Jd7h7c3s3d"), 900, seed++);
  check_kernels(6, true, board5("AhKhQh2h7s"), 700, seed++);
  check_kernels(6, true, board5("8c8d5s5h2c"), 700, seed++);
  check_kernels(3, true, board5("Qc9d4h4s2c"), 500, seed++);
  std::mt19937_64 rng(77);
  for (int r = 0; r < 6; ++r) {
    std::vector<int> deck(52);
    std::iota(deck.begin(), deck.end(), 0);
    std::shuffle(deck.begin(), deck.end(), rng);
    const std::array<Card, 5> b = {Card(deck[0]), Card(deck[1]), Card(deck[2]), Card(deck[3]), Card(deck[4])};
    check_kernels(4, true, b, 1500, seed++);
  }
}

TEST(plo_engine_rank_groups) {
  const auto river = cards_of("2c2d3c3d4c");
  const HandSet f = full_set(4, mask_of_cards(river));
  const OmahaRiverRanks rk(true, f, f, {board5("2c2d3c3d4c")});
  // The groups are the distinct ranks of the hands (from scratch, evaluate_omaha), ascending. Their number is at
  // most 136, the pair table's distinct values on this board (pl1.md §4.2); a hand's rank is the best of its six
  // pairs, so some pair values never win and the count is lower.
  std::vector<bool> seen(65536, false);
  for (const HoleCards& h : f.cards) seen[evaluate_omaha(h.cards(), std::span<const Card>(river.data(), 5))] = true;
  std::vector<HandRank> distinct;
  for (int r = 0; r < 65536; ++r)
    if (seen[size_t(r)]) distinct.push_back(HandRank(r));
  CHECK_EQ(rk.num_groups(0), int(distinct.size()));
  CHECK(rk.num_groups(0) <= 136);
  for (int g = 0; g < rk.num_groups(0) && g < int(distinct.size()); ++g) CHECK(rk.group_rank(0, g) == distinct[size_t(g)]);
  std::printf("  2c2d3c3d4c, full PLO4 range: %d rank groups\n", rk.num_groups(0));
  // Over random rivers the count never passes 136.
  std::mt19937_64 rng(99);
  int most = 0;
  for (int r = 0; r < 40; ++r) {
    std::vector<int> deck(52);
    std::iota(deck.begin(), deck.end(), 0);
    std::shuffle(deck.begin(), deck.end(), rng);
    const std::array<Card, 5> b = {Card(deck[0]), Card(deck[1]), Card(deck[2]), Card(deck[3]), Card(deck[4])};
    const HandSet g = full_set(4, card_bit(b[0]) | card_bit(b[1]) | card_bit(b[2]) | card_bit(b[3]) | card_bit(b[4]));
    const OmahaRiverRanks rr(true, g, g, {b});
    most = std::max(most, rr.num_groups(0));
  }
  CHECK(most <= 136);
  std::printf("  40 random rivers, full PLO4 range: at most %d rank groups\n", most);
}

// ---------------------------------------------------------------------------
// OmahaSolver
// ---------------------------------------------------------------------------

namespace {

// PV1 (G4): OmahaSolver at K = 2 (hold'em rule) against RefSolver on the same tree and hands.
// strat_tol / expl10_rel: the 10-iteration bounds of (b); a flop root with narrow ranges has exactly tied actions
// on many river boards, whose regrets (0 vs 1e-11) flip regret matching from the first iteration on.
void pv1_compare(const TreeConfig& cfg, const char* board_s, const char* oop, const char* ip, int iters,
                 double end_tol_pct, double strat_tol = 1e-3, double expl10_rel = 1e-4) {
  const ActionTree tree(cfg);
  const auto board = cards_of(board_s);
  const CardMask bm = mask_of_cards(board);
  std::array<PrivateHands, 2> ph = {private_hands(Range::parse(oop), bm), private_hands(Range::parse(ip), bm)};
  std::array<std::vector<int>, 2> perm;
  std::array<HandSet, 2> hs = {hand_set_from_holes(ph[0], &perm[0]), hand_set_from_holes(ph[1], &perm[1])};
  RefSolver ref(tree, board, ph);
  OmahaSolverOptions oo;
  oo.num_threads = 2;
  OmahaSolver om(tree, board, hs, Variant::kNlhe, oo);
  CHECK(rel_close(om.num_combinations(), ref.num_combinations(), 1e-12));
  const double pot = cfg.starting_pot;

  // (a) The same profile: RefSolver's average strategy loaded into OmahaSolver.
  ref.iterate(iters);
  for (const NodeRef r : ref.decision_instances()) {
    const TreeNode& n = tree.node(r.node);
    const int pl = n.player, nh = ref.num_hands(pl), k = n.num_children;
    const std::vector<float> src = ref.average_strategy(r);
    std::vector<float> dst(src.size());
    for (int i = 0; i < nh; ++i)
      for (int a = 0; a < k; ++a) dst[size_t(a) * nh + size_t(i)] = src[size_t(a) * nh + size_t(perm[pl][size_t(i)])];
    om.set_average_strategy(r, dst.data());
  }
  const auto br_r = ref.best_response_values(), br_o = om.best_response_values();
  const auto cv_r = ref.current_values(), cv_o = om.current_values();
  for (int p = 0; p < 2; ++p) {
    CHECK(std::fabs(br_r[p] - br_o[p]) <= 1e-5 * pot);
    CHECK(std::fabs(cv_r[p] - cv_o[p]) <= 1e-5 * pot);
  }
  // Raked trees take exploitability's other branch (mean best-response gain over the current values).
  CHECK(std::fabs(ref.exploitability() - om.exploitability()) <= 1e-5 * pot);
  const RootValues rv = ref.root_values();
  const OmahaRootValues ov = om.root_values();
  double worst = 0;
  for (int p = 0; p < 2; ++p)
    for (int i = 0; i < om.num_hands(p); ++i)
      worst = std::max(worst, std::fabs(double(ov.ev[p][size_t(i)]) - rv.ev[p][size_t(perm[p][size_t(i)])]));
  CHECK(worst <= 1e-4 * pot);
  std::printf("  pv1 %s: br %.9g/%.9g vs %.9g/%.9g, per-hand EV max |d| %.3g chips\n", board_s, br_r[0], br_r[1],
              br_o[0], br_o[1], worst);

  // (b) Independent training runs against RefSolver's f64 terminal mode (f64 sums like ours; its default f32
  // prefix-scan kernels differ from its own f64 mode by regret-matching flips within two iterations on the turn
  // spot, as near-tied regrets change sign under rounding). The first iterations agree to rounding; later the
  // trajectories drift the same way, so the end point is checked loosely.
  OmahaSolver om2(tree, board, hs, Variant::kNlhe, oo);
  RefSolverOptions ro;
  ro.f64_terminals = true;
  RefSolver ref2(tree, board, ph, ro);
  ref2.iterate(10);
  om2.iterate(10);
  double sdiff = 0;
  for (const NodeRef r : ref2.decision_instances()) {
    const TreeNode& n = tree.node(r.node);
    const int pl = n.player, nh = ref2.num_hands(pl), k = n.num_children;
    std::vector<float> a(size_t(k) * nh), b(size_t(k) * nh);
    ref2.current_strategy(r, a.data());
    om2.current_strategy(r, b.data());
    for (int i = 0; i < nh; ++i)
      for (int x = 0; x < k; ++x)
        sdiff = std::max(sdiff, std::fabs(double(a[size_t(x) * nh + size_t(perm[pl][size_t(i)])]) - b[size_t(x) * nh + size_t(i)]));
  }
  const double er10 = ref2.exploitability_pct(), eo10 = om2.exploitability_pct();
  CHECK(sdiff <= strat_tol);
  CHECK(rel_close(eo10, er10, expl10_rel));
  if (iters <= 10) {
    std::printf("  pv1 %s: after 10 iterations: current strategies max |d| %.3g, exploitability %.6f / %.6f%% pot\n",
                board_s, sdiff, er10, eo10);
    return;
  }
  ref2.iterate(iters - 10);
  om2.iterate(iters - 10);
  const double er = ref2.exploitability_pct(), eo = om2.exploitability_pct();
  std::printf("  pv1 %s: after 10 iterations: current strategies max |d| %.3g, exploitability %.6f / %.6f%% pot; "
              "after %d: ref %.6f%%, omaha K=2 %.6f%% pot\n",
              board_s, sdiff, er10, eo10, iters, er, eo);
  CHECK(std::fabs(eo - er) <= end_tol_pct);
}

}  // namespace

TEST(plo_engine_pv1_k2_vs_ref_river) {
  TreeConfig c;
  c.initial_street = Street::kRiver;
  c.starting_pot = 100;
  c.effective_stack = 400;
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%,100%", "60%"));
  pv1_compare(c, "QsJh2d8c3s", "AA-88,AKs-ATs,KQs,QJs,JTs,AKo-AJo,KQo", "AA-22,AKs-A2s,KQs-K9s,QJs-Q9s,JTs,T9s,AKo-ATo,KQo-KJo,QJo",
              60, 0.05);
}

// G4 with rake: the raked payoff setup (win / lose / tie per terminal) and exploitability's raked branch. The cap
// binds at the larger pots (5% of a 100 pot is 5 > 3).
TEST(plo_engine_pv1_k2_vs_ref_raked) {
  TreeConfig r;
  r.initial_street = Street::kRiver;
  r.starting_pot = 40;
  r.effective_stack = 200;
  r.set_sizes(Street::kRiver, BetSizeOptions::parse("50%,100%", "60%"));
  r.rake_rate = 0.05;
  r.rake_cap = 3;
  pv1_compare(r, "QsJh2d8c3s", "AA-88,AKs-ATs,KQs,QJs,JTs,AKo-AJo,KQo", "AA-22,AKs-A2s,KQs-K9s,QJs-Q9s,JTs,T9s,AKo-ATo,KQo-KJo,QJo",
              30, 0.05);
  TreeConfig t;
  t.initial_street = Street::kTurn;
  t.starting_pot = 40;
  t.effective_stack = 150;
  t.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", ""));
  t.set_sizes(Street::kRiver, BetSizeOptions::parse("100%", ""));
  t.rake_rate = 0.05;
  t.rake_cap = 3;
  pv1_compare(t, "Ks9h4c2d", "AA-TT,AKs-AQs,KQs,AKo", "QQ-77,AQs-ATs,KQs-KTs,QJs,JTs,AQo-ATo,KQo", 30, 0.05);
}

// G4 on a flop root (K = 2): the turn-major river boards, the river-board deduplication and the deeper chance node
// run inside a pool task. (a) as on the river and turn (RefSolver's 10-iteration profile); (b) only the
// exploitability after 10 iterations, within 1e-3 relative: the narrow ranges leave exact ties on many river
// boards (regrets 0 against 7e-12 after one iteration), so current strategies flip from the first iteration
// on, as pv1_compare's note describes for RefSolver's own two modes.
TEST(plo_engine_pv1_k2_vs_ref_flop) {
  TreeConfig c;
  c.initial_street = Street::kFlop;
  c.starting_pot = 60;
  c.effective_stack = 120;
  for (const Street s : {Street::kFlop, Street::kTurn, Street::kRiver}) c.set_sizes(s, BetSizeOptions::parse("pot", ""));
  pv1_compare(c, "Ks9h4c", "AA-QQ,AKs,K9s", "JJ-99,AQs-AJs,KQs", 10, 0, 1.0, 1e-3);
}

TEST(plo_engine_pv1_k2_vs_ref_turn) {
  TreeConfig c;
  c.initial_street = Street::kTurn;
  c.starting_pot = 100;
  c.effective_stack = 300;
  c.set_sizes(Street::kTurn, BetSizeOptions::parse("75%", ""));
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("100%", ""));
  pv1_compare(c, "Ks9h4c2d", "AA-TT,AKs-AQs,KQs,AKo", "QQ-77,AQs-ATs,KQs-KTs,QJs,JTs,AQo-ATo,KQo", 60, 0.05);
}

// PV1 (plo_scope.md §6, deferred by PL3 to PL4): pot-limit hold'em equals no-limit with the same explicit sizes of
// at most the pot and the all-in rules off. Same engine (K = 2) on both trees, so this checks the trees (PL3's
// pot-limit tree builder), not the engine: an engine error would show on both sides. The K = 2 engine's own PV1
// checks are the RefSolver comparisons above (G4).
TEST(plo_engine_pv1_plhe_equals_nl) {
  struct Spot {
    Street st;
    const char* board;
    int pot, stack;
  };
  for (const Spot sp : {Spot{Street::kRiver, "QsJh2d8c3s", 100, 2000}, Spot{Street::kTurn, "Ks9h4c2d", 100, 2000}}) {
    TreeConfig nl = pl_config(sp.st, sp.pot, sp.stack, "50%,100%", "100%");
    nl.limit = BetLimit::kNoLimit;
    TreeConfig pl = nl;
    pl.limit = BetLimit::kPotLimit;
    const ActionTree tn(nl), tp(pl);
    CHECK_EQ(tn.size(), tp.size());
    const auto board = cards_of(sp.board);
    const CardMask bm = mask_of_cards(board);
    const PrivateHands h0 = private_hands(Range::parse("AA-99,AKs-AJs,KQs,AKo"), bm);
    const PrivateHands h1 = private_hands(Range::parse("QQ-66,AQs-ATs,KQs-KTs,QJs,JTs,AQo-AJo"), bm);
    std::array<HandSet, 2> hs = {hand_set_from_holes(h0), hand_set_from_holes(h1)};
    OmahaSolverOptions o;
    o.num_threads = 2;
    OmahaSolver a(tn, board, hs, Variant::kNlhe, o), b(tp, board, hs, Variant::kNlhe, o);
    a.iterate(12);
    b.iterate(12);
    bool same = true;
    for (const NodeRef r : a.decision_instances()) {
      const TreeNode& n = tn.node(r.node);
      const size_t len = size_t(n.num_children) * size_t(a.row_stride(n.player));
      same = same && std::equal(a.cum_row(r), a.cum_row(r) + len, b.cum_row(r), [](float x, float y) {
               return std::bit_cast<uint32_t>(x) == std::bit_cast<uint32_t>(y);
             });
      same = same && std::equal(a.regret_row(r), a.regret_row(r) + len, b.regret_row(r), [](float x, float y) {
               return std::bit_cast<uint32_t>(x) == std::bit_cast<uint32_t>(y);
             });
    }
    CHECK(same);
    CHECK(std::bit_cast<uint64_t>(a.exploitability()) == std::bit_cast<uint64_t>(b.exploitability()));
  }
}

TEST(plo_engine_brute_force_best_response_river) {
  const ActionTree tree(pl_config(Street::kRiver, 100, 500, "50%,pot", "pot"));
  const auto board = cards_of("Kh9h4c2d7h");
  const CardMask bm = mask_of_cards(board);
  std::mt19937_64 rng(3);
  std::array<HandSet, 2> hs = {random_set(4, bm, 150, rng), random_set(4, bm, 120, rng)};
  OmahaSolver s(tree, board, hs, Variant::kPlo4);
  randomize_profile(s, 9);
  for (int round = 0; round < 2; ++round) {
    const Brute b(s);
    CHECK(rel_close(s.num_combinations(), b.n_comb, 1e-12));
    const auto br = s.best_response_values();
    const auto cv = s.current_values();
    for (int p = 0; p < 2; ++p) {
      const double bb = b.total(p, true), bc = b.total(p, false);
      CHECK(rel_close(br[p], bb, 1e-5));
      CHECK(std::fabs(cv[p] - bc) <= 1e-5 * std::max(std::fabs(bc), 1e-3 * tree.config().starting_pot));
      if (round == 1) std::printf("  river brute force p%d: br %.9g vs %.9g, cur %.9g vs %.9g\n", p, br[p], bb, cv[p], bc);
    }
    s.iterate(40);  // round 2: a trained profile
  }
}

TEST(plo_engine_brute_force_plo5_plo6_river) {
  const ActionTree tree(pl_config(Street::kRiver, 100, 400, "pot", "pot"));
  const auto board = cards_of("9c8c7d2s2h");
  const CardMask bm = mask_of_cards(board);
  std::mt19937_64 rng(6);
  for (const Variant v : {Variant::kPlo5, Variant::kPlo6}) {
    const int k = hole_cards(v);
    std::array<HandSet, 2> hs = {random_set(k, bm, 70, rng), random_set(k, bm, 60, rng)};
    OmahaSolver s(tree, board, hs, v);
    s.iterate(5);
    const Brute b(s);
    const auto br = s.best_response_values();
    const auto cv = s.current_values();
    for (int p = 0; p < 2; ++p) {
      const double bb = b.total(p, true), bc = b.total(p, false);
      CHECK(rel_close(br[p], bb, 1e-5));
      CHECK(std::fabs(cv[p] - bc) <= 1e-5 * std::max(std::fabs(bc), 1e-3 * tree.config().starting_pot));
    }
    std::printf("  %s river brute force: br %.9g / %.9g vs %.9g / %.9g\n", std::string(variant_name(v)).c_str(), br[0],
                br[1], b.total(0, true), b.total(1, true));
  }
}

TEST(plo_engine_brute_force_best_response_turn) {
  const ActionTree tree(pl_config(Street::kTurn, 60, 400, "pot", "pot"));
  const auto board = cards_of("Qd8s5s2h");
  const CardMask bm = mask_of_cards(board);
  std::mt19937_64 rng(4);
  std::array<HandSet, 2> hs = {random_set(4, bm, 40, rng), random_set(4, bm, 35, rng)};
  OmahaSolverOptions o;
  o.num_threads = 4;
  OmahaSolver s(tree, board, hs, Variant::kPlo4, o);
  s.iterate(8);
  const Brute b(s);
  const auto br = s.best_response_values();
  for (int p = 0; p < 2; ++p) {
    const double bb = b.total(p, true);
    CHECK(rel_close(br[p], bb, 1e-5));
    std::printf("  turn brute force p%d: br %.9g vs %.9g\n", p, br[p], bb);
  }
}

namespace {

// Regrets and cumulative strategies of every decision instance, as raw bits, and the best-response values.
struct Fingerprint {
  std::vector<uint32_t> bits;
  std::array<uint64_t, 2> br{};
  bool operator==(const Fingerprint&) const = default;
};

Fingerprint fingerprint(OmahaSolver& s) {
  Fingerprint f;
  for (const NodeRef r : s.decision_instances()) {
    const TreeNode& n = s.tree().node(r.node);
    const size_t len = size_t(n.num_children) * size_t(s.row_stride(n.player));
    for (const float* row : {s.regret_row(r), s.cum_row(r)})
      for (size_t i = 0; i < len; ++i) f.bits.push_back(std::bit_cast<uint32_t>(row[i]));
  }
  const auto br = s.best_response_values();
  f.br = {std::bit_cast<uint64_t>(br[0]), std::bit_cast<uint64_t>(br[1])};
  return f;
}

}  // namespace

// G6 and G5 on a PLO4 flop root: the brute force walks every turn and river card itself; 1 and 6 threads, and a
// solver whose pool shrinks and grows between iterations (set_num_threads 1 -> 5 -> 2), agree bitwise.
TEST(plo_engine_flop_root_brute_force_and_threads) {
  const ActionTree tree(pl_config(Street::kFlop, 60, 120, "pot", ""));
  const auto board = cards_of("Jc8d5d");
  const CardMask bm = mask_of_cards(board);
  std::mt19937_64 rng(41);
  std::array<HandSet, 2> hs = {random_set(4, bm, 6, rng), random_set(4, bm, 5, rng)};
  OmahaSolverOptions o1;
  o1.num_threads = 1;
  OmahaSolver s(tree, board, hs, Variant::kPlo4, o1);
  CHECK_EQ(s.strategy_bytes(), OmahaSolver::estimate_strategy_bytes(tree, {s.num_hands(0), s.num_hands(1)}));
  s.iterate(6);
  const Brute b(s);
  CHECK(rel_close(s.num_combinations(), b.n_comb, 1e-12));
  const auto br = s.best_response_values();
  const auto cv = s.current_values();
  for (int p = 0; p < 2; ++p) {
    const double bb = b.total(p, true), bc = b.total(p, false);
    CHECK(rel_close(br[p], bb, 1e-6));
    CHECK(std::fabs(cv[p] - bc) <= 1e-6 * std::max(std::fabs(bc), 1e-3 * tree.config().starting_pot));
    std::printf("  flop root (%zu nodes) brute force p%d: br %.9g vs %.9g, cur %.9g vs %.9g\n", tree.size(), p, br[p],
                bb, cv[p], bc);
  }
  const Fingerprint f1 = fingerprint(s);

  OmahaSolverOptions o6;
  o6.num_threads = 6;
  OmahaSolver s6(tree, board, hs, Variant::kPlo4, o6);
  CHECK_EQ(s6.num_threads(), 6);
  s6.iterate(6);
  CHECK(fingerprint(s6) == f1);

  OmahaSolver sv(tree, board, hs, Variant::kPlo4, o1);
  sv.iterate(2);
  sv.set_num_threads(5);
  CHECK_EQ(sv.num_threads(), 5);
  sv.iterate(2);
  sv.set_num_threads(2);
  CHECK_EQ(sv.num_threads(), 2);
  sv.iterate(2);
  CHECK(fingerprint(sv) == f1);
}

// G6 with a weighted range from hand_set_from_dense (PL2's range evaluator's output format), and the strategy
// estimate on river and turn roots.
TEST(plo_engine_dense_weights_brute_force) {
  const ActionTree tree(pl_config(Street::kRiver, 100, 500, "50%,pot", "pot"));
  const auto board = cards_of("Ts9s4h4c2d");
  const CardMask bm = mask_of_cards(board);
  const HandSpace space(4);
  std::mt19937_64 rng(17);
  std::uniform_real_distribution<float> u(0.f, 1.f);
  std::array<HandSet, 2> hs;
  for (int p = 0; p < 2; ++p) {
    std::vector<float> dense(space.size(), 0.f);
    for (int n = 0; n < 400; ++n) dense[size_t(rng() % space.size())] = u(rng) < 0.3f ? 1.f : 0.05f + u(rng);
    hs[p] = hand_set_from_dense(space, dense, bm);
    CHECK(hs[p].size() > 100);
  }
  OmahaSolver s(tree, board, hs, Variant::kPlo4);
  CHECK_EQ(s.strategy_bytes(), OmahaSolver::estimate_strategy_bytes(tree, {s.num_hands(0), s.num_hands(1)}));
  s.iterate(20);
  const Brute b(s);
  const auto br = s.best_response_values();
  const auto cv = s.current_values();
  for (int p = 0; p < 2; ++p) {
    CHECK(rel_close(br[p], b.total(p, true), 1e-5));
    const double bc = b.total(p, false);
    CHECK(std::fabs(cv[p] - bc) <= 1e-5 * std::max(std::fabs(bc), 1e-3 * tree.config().starting_pot));
  }
  const ActionTree turn(pl_config(Street::kTurn, 60, 300, "50%,pot", "pot"));
  std::array<HandSet, 2> ht = {random_set(4, mask_of_cards(cards_of("Jc8d5d2s")), 30, rng),
                               random_set(4, mask_of_cards(cards_of("Jc8d5d2s")), 20, rng)};
  OmahaSolver st(turn, cards_of("Jc8d5d2s"), ht, Variant::kPlo4);
  CHECK_EQ(st.strategy_bytes(), OmahaSolver::estimate_strategy_bytes(turn, {30, 20}));
}

TEST(plo_engine_thread_count_determinism) {
  const ActionTree tree(pl_config(Street::kTurn, 60, 300, "50%,pot", "pot"));
  const auto board = cards_of("Jc8d5d2s");
  const CardMask bm = mask_of_cards(board);
  std::mt19937_64 rng(8);
  std::array<HandSet, 2> hs = {random_set(4, bm, 300, rng), random_set(4, bm, 250, rng)};
  std::vector<std::vector<float>> first;
  std::array<double, 2> first_br{};
  for (int threads : {1, 3, 8}) {
    OmahaSolverOptions o;
    o.num_threads = threads;
    OmahaSolver s(tree, board, hs, Variant::kPlo4, o);
    CHECK_EQ(s.num_threads(), threads);
    s.iterate(3);
    const auto br = s.best_response_values();
    std::vector<std::vector<float>> rows;
    for (const NodeRef r : s.decision_instances()) {
      const TreeNode& n = tree.node(r.node);
      const size_t len = size_t(n.num_children) * size_t(s.row_stride(n.player));
      rows.emplace_back(s.regret_row(r), s.regret_row(r) + len);
      rows.emplace_back(s.cum_row(r), s.cum_row(r) + len);
    }
    if (first.empty()) {
      first = rows;
      first_br = br;
      continue;
    }
    bool same = rows.size() == first.size();
    for (size_t i = 0; same && i < rows.size(); ++i)
      same = std::equal(rows[i].begin(), rows[i].end(), first[i].begin(),
                        [](float a, float b) { return std::bit_cast<uint32_t>(a) == std::bit_cast<uint32_t>(b); });
    CHECK(same);
    CHECK(std::bit_cast<uint64_t>(br[0]) == std::bit_cast<uint64_t>(first_br[0]));
    CHECK(std::bit_cast<uint64_t>(br[1]) == std::bit_cast<uint64_t>(first_br[1]));
  }
}

TEST(plo_engine_river_convergence_zero_sum) {
  const ActionTree tree(pl_config(Street::kRiver, 100, 1000, "50%,pot", "pot"));
  const auto board = cards_of("Th8h4s3c2h");
  const CardMask bm = mask_of_cards(board);
  std::mt19937_64 rng(21);
  std::array<HandSet, 2> hs = {random_set(4, bm, 3000, rng), random_set(4, bm, 3000, rng)};
  OmahaSolver s(tree, board, hs, Variant::kPlo4);
  double prev = 1e30;
  bool falls = true;
  for (int t = 0; t < 3; ++t) {
    s.iterate(100);
    const double e = s.exploitability_pct();
    std::printf("  PLO4 river 3000 x 3000: %u iterations, exploitability %.4f%% pot\n", s.iterations(), e);
    falls = falls && e < prev;
    prev = e;
  }
  CHECK(falls);
  CHECK(prev <= 0.5);
  const auto cv = s.current_values();
  CHECK(std::fabs(cv[0] + cv[1]) <= 1e-6 * tree.config().starting_pot);
  const OmahaRootValues rv = s.root_values();
  CHECK(std::fabs(rv.game_value[0] + rv.game_value[1] - tree.config().starting_pot) <= 1e-4 * tree.config().starting_pot);
}

TEST(plo_engine_suit_permutation) {
  const ActionTree tree(pl_config(Street::kTurn, 80, 400, "pot", "pot"));
  const auto board = cards_of("Ac9d6h3h");
  const CardMask bm = mask_of_cards(board);
  std::mt19937_64 rng(31);
  std::array<HandSet, 2> hs = {random_set(4, bm, 200, rng), random_set(4, bm, 200, rng)};
  const std::array<uint8_t, 4> pi = {1, 2, 3, 0};  // c -> d -> h -> s -> c
  auto perm_card = [&](Card c) { return Card(rank_of(c) * 4 + pi[size_t(suit_of(c))]); };
  std::vector<Card> pboard;
  for (Card c : board) pboard.push_back(perm_card(c));
  std::array<HandSet, 2> ps;
  for (int p = 0; p < 2; ++p) {
    std::vector<HoleCards> hc;
    for (const HoleCards& h : hs[p].cards) {
      std::array<Card, 4> c4 = {perm_card(h.c[0]), perm_card(h.c[1]), perm_card(h.c[2]), perm_card(h.c[3])};
      hc.push_back(*make_hole_cards(c4));
    }
    ps[p] = make_hand_set(4, hc, hs[p].weights);
  }
  OmahaSolver a(tree, board, hs, Variant::kPlo4), b(tree, pboard, ps, Variant::kPlo4);
  a.iterate(50);
  b.iterate(50);
  const double ea = a.exploitability_pct(), eb = b.exploitability_pct();
  std::printf("  suit permutation: %.8f%% vs %.8f%% pot\n", ea, eb);
  CHECK(rel_close(eb, ea, 1e-4));
}

TEST(plo_engine_rejects_bad_input) {
  const ActionTree tree(pl_config(Street::kRiver, 100, 500, "pot", ""));
  const auto board = cards_of("Kh9h4c2d7h");
  std::mt19937_64 rng(1);
  const HandSet h4 = random_set(4, mask_of_cards(board), 20, rng);
  const HandSet h5 = random_set(5, mask_of_cards(board), 20, rng);
  auto throws = [&](auto&& f) {
    try {
      f();
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  CHECK(throws([&] { OmahaSolver s(tree, board, {h4, h5}, Variant::kPlo4); }));
  CHECK(throws([&] { OmahaSolver s(tree, board, {h4, h4}, Variant::kPlo5); }));
  CHECK(throws([&] { OmahaSolver s(tree, cards_of("Kh9h4c2d"), {h4, h4}, Variant::kPlo4); }));
  const HandSet touching = make_hand_set(4, std::vector<HoleCards>{*parse_hole_cards("Kh2s3s4s")}, std::vector<float>{1.f});
  CHECK(throws([&] { OmahaSolver s(tree, board, {touching, h4}, Variant::kPlo4); }));
}

// ---------------------------------------------------------------------------
// PL4b (pl4.md §11.4-§11.6): the river pass and the memory estimate
// ---------------------------------------------------------------------------

namespace {

// Fingerprint plus the current values' bits and the root EVs' bits (the average-strategy traversals).
Fingerprint fingerprint_all(OmahaSolver& s) {
  Fingerprint f = fingerprint(s);
  const auto cv = s.current_values();
  for (double x : cv) {
    f.bits.push_back(uint32_t(std::bit_cast<uint64_t>(x)));
    f.bits.push_back(uint32_t(std::bit_cast<uint64_t>(x) >> 32));
  }
  const OmahaRootValues rv = s.root_values();
  for (int p = 0; p < 2; ++p)
    for (float x : rv.ev[size_t(p)]) f.bits.push_back(std::bit_cast<uint32_t>(x));
  return f;
}

// P1 for one spot: 1 thread (the depth-first walk) against 2, 3, 8 and 16 threads (the river pass), and a
// solver switched 1 -> 4 -> 1 thread between iterations.
void check_river_pass(const TreeConfig& cfg, const char* board_text, Variant v, std::array<int, 2> n,
                      uint64_t seed, int iters) {
  const ActionTree tree(cfg);
  const auto board = cards_of(board_text);
  std::mt19937_64 rng(seed);
  const int k = hole_cards(v);
  std::array<HandSet, 2> hs = {random_set(k, mask_of_cards(board), n[0], rng),
                               random_set(k, mask_of_cards(board), n[1], rng)};
  OmahaSolverOptions o1;
  o1.num_threads = 1;
  o1.batch_terminals = false;  // PL4k: the depth-first walk and PL4's kernels (batched solvers always run the pass)
  OmahaSolver s1(tree, board, hs, v, o1);
  CHECK(!s1.river_pass());
  s1.iterate(iters);
  const Fingerprint f1 = fingerprint_all(s1);
  for (int threads : {2, 3, 8, 16}) {
    OmahaSolverOptions o;
    o.num_threads = threads;
    OmahaSolver s(tree, board, hs, v, o);
    CHECK_EQ(s.num_threads(), threads);
    CHECK(s.river_pass());
    s.iterate(iters);
    const bool same = fingerprint_all(s) == f1;
    if (!same)
      std::printf("  river pass differs at %d threads (%s, %d / %d hands)\n", threads, board_text, n[0],
                  n[1]);
    CHECK(same);
  }
  OmahaSolver sw(tree, board, hs, v, o1);
  sw.iterate(iters / 2);
  sw.set_num_threads(4);
  CHECK(sw.river_pass());
  sw.iterate(iters - iters / 2 - iters / 4);
  sw.set_num_threads(1);
  CHECK(!sw.river_pass());
  sw.iterate(iters / 4);
  CHECK(fingerprint_all(sw) == f1);
}

}  // namespace

TEST(plo_engine_river_pass_bitwise) {
  // PLO4, several hand tiles (2,048 hands each), unraked and raked; PLO5; hold'em rule at K = 2.
  check_river_pass(pl_config(Street::kRiver, 100, 1000, "50%,pot", "pot"), "Th8h4s3c2h", Variant::kPlo4,
                   {5000, 4300}, 7, 12);
  TreeConfig raked = pl_config(Street::kRiver, 40, 200, "33%,pot", "pot");
  raked.rake_rate = 0.05;
  raked.rake_cap = 3;
  check_river_pass(raked, "Kh9h4c2d7h", Variant::kPlo4, {2500, 2100}, 11, 10);
  check_river_pass(pl_config(Street::kRiver, 100, 300, "pot", "pot"), "As7d7c3h2s", Variant::kPlo5,
                   {1500, 1700}, 13, 8);
  check_river_pass(pl_config(Street::kRiver, 100, 500, "50%,pot", "pot"), "Qs9d6c3h2h", Variant::kNlhe,
                   {700, 650}, 17, 20);
}

TEST(plo_engine_estimate_memory) {
  struct Case {
    Street st;
    const char* board;
    int n0, n1, threads;
  };
  const Case cases[] = {{Street::kRiver, "Th8h4s3c2h", 3000, 2500, 1},
                        {Street::kRiver, "Th8h4s3c2h", 3000, 2500, 6},
                        {Street::kTurn, "Jc8d5d2s", 300, 250, 1},
                        {Street::kTurn, "Jc8d5d2s", 300, 250, 5},
                        {Street::kFlop, "Jc8d5d", 40, 30, 3}};
  std::mt19937_64 rng(5);
  for (const Case& c : cases) {
    const ActionTree tree(pl_config(c.st, 60, 300, "pot", "pot"));
    const auto board = cards_of(c.board);
    std::array<HandSet, 2> hs = {random_set(4, mask_of_cards(board), c.n0, rng),
                                 random_set(4, mask_of_cards(board), c.n1, rng)};
    OmahaSolverOptions o;
    o.num_threads = c.threads;
    const OmahaSolver s(tree, board, hs, Variant::kPlo4, o);
    const OmahaMemory got = s.memory();
    // With the exact bin count every part is exact; with the bound (no hand sets yet) an upper bound.
    const OmahaMemory est =
        OmahaSolver::estimate_memory(tree, {c.n0, c.n1}, 4, c.threads, SubsetIndex::count_bins(hs[0], hs[1]));
    const OmahaMemory bound = OmahaSolver::estimate_memory(tree, {c.n0, c.n1}, 4, c.threads);
    CHECK_EQ(got.total(), s.memory_bytes());
    CHECK_EQ(est.strategies, got.strategies);
    CHECK_EQ(est.workspace, got.workspace);
    CHECK_EQ(est.river_pass, got.river_pass);
    CHECK_EQ(est.ranks, got.ranks);
    CHECK_EQ(est.subsets, got.subsets);
    CHECK_EQ(est.scratch, got.scratch);
    CHECK(bound.total() >= got.total());
    std::printf("  %s, %d threads: built %zu bytes (river pass %zu), estimate %zu, bound %zu\n", c.board,
                c.threads, got.total(), got.river_pass, est.total(), bound.total());
  }
}
