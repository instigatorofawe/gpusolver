#include <omp/HandEvaluator.h>

#include <algorithm>
#include <cmath>
#include <random>
#include <set>
#include <stdexcept>
#include <utility>

#include "gpusolver/combos.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/terminal_eval.hpp"
#include "test_data.hpp"
#include "test_framework.hpp"

namespace {

using Hands = std::array<std::vector<gs::Hole>, 2>;
using Weights = std::array<std::vector<float>, 2>;

struct Spot {
  std::vector<gs::Card> board;
  Hands hands;
  Weights weights;
};

std::vector<gs::Card> cards(const char* s) { return *gs::parse_cards(s); }

Spot make_spot(const char* board, const gs::Range& oop, const gs::Range& ip) {
  Spot s;
  s.board = cards(board);
  const gs::CardMask m = gs::mask_of(s.board);
  const gs::Range* r[2] = {&oop, &ip};
  for (int p = 0; p < 2; ++p) {
    auto ph = gs::private_hands(*r[p], m);
    s.hands[p] = std::move(ph.hands);
    s.weights[p] = std::move(ph.weights);
  }
  return s;
}

Spot make_spot(const char* board, const char* oop, const char* ip) {
  return make_spot(board, gs::Range::parse(oop), gs::Range::parse(ip));
}

Spot srp_spot(const char* board) { return make_spot(board, gs::test::kSrpOopRange, gs::test::kSrpIpRange); }

// A suit-symmetric range with random per-class weights (dyadic, so sums are exact).
gs::Range random_class_range(std::mt19937& rng) {
  gs::Range r;
  std::uniform_int_distribution<int> lvl(0, 8);
  for (int hi = 0; hi < 13; ++hi)
    for (int lo = 0; lo <= hi; ++lo) {
      const float ws = lvl(rng) / 8.f, wo = lvl(rng) / 8.f;
      for (int s1 = 0; s1 < 4; ++s1)
        for (int s2 = 0; s2 < 4; ++s2) {
          const gs::Card a = gs::make_card(hi, s1), b = gs::make_card(lo, s2);
          if (a != b) r.set_weight(gs::combo_index(a, b), s1 == s2 ? ws : wo);
        }
    }
  return r;
}

// Weighted win-minus-loss on board+c for player p's hand i against the opponent's `opp_reach`:
// sum_j opp_reach[j] * sign(rank_i - rank_j) over compatible opponent hands (0 if i is blocked).
std::vector<double> showdown_vector(const Spot& s, const std::vector<gs::Card>& board, gs::Card c, int p,
                                    const std::vector<double>& opp_reach) {
  static const omp::HandEvaluator eval;
  omp::Hand bh = omp::Hand::empty();
  gs::CardMask bm = gs::card_bit(c);
  bh += omp::Hand(c);
  for (gs::Card b : board) {
    bh += omp::Hand(b);
    bm |= gs::card_bit(b);
  }
  const auto& me = s.hands[p];
  const auto& opp = s.hands[1 - p];
  std::vector<int> opp_rank(opp.size());
  for (size_t j = 0; j < opp.size(); ++j)
    opp_rank[j] =
        gs::conflicts(opp[j], bm) ? -1 : eval.evaluate(bh + omp::Hand(opp[j].c1) + omp::Hand(opp[j].c2));
  std::vector<double> v(me.size(), 0.0);
  for (size_t i = 0; i < me.size(); ++i) {
    if (gs::conflicts(me[i], bm)) continue;
    const int ri = eval.evaluate(bh + omp::Hand(me[i].c1) + omp::Hand(me[i].c2));
    double acc = 0;
    for (size_t j = 0; j < opp.size(); ++j) {
      if (opp_rank[j] < 0 || gs::overlaps(me[i].mask(), opp[j].mask())) continue;
      acc += opp_reach[j] * ((ri > opp_rank[j]) - (ri < opp_rank[j]));
    }
    v[i] = acc;
  }
  return v;
}

// A suit-equivariant per-hand quantity below card c: showdown_vector against the initial weights.
// It depends on the board only as a set, so it cannot tell rule 2 from a weaker rule.
std::vector<double> equity_vector(const Spot& s, const std::vector<gs::Card>& board, gs::Card c, int p) {
  const auto& w = s.weights[1 - p];
  return showdown_vector(s, board, c, p, std::vector<double>(w.begin(), w.end()));
}

// Structural checks of one chance node's outcomes against brute force.
void check_outcomes(const Spot& s, const std::vector<gs::Card>& board, const gs::ChanceOutcomes& co,
                    int root_board_size = 3) {
  const gs::CardMask bm = gs::mask_of(board);
  CHECK_EQ(co.num_children(), 52 - int(board.size()));
  std::set<int> all;
  for (gs::Card c : co.dealt) all.insert(c);
  for (const auto& ch : co.iso) all.insert(ch.card);
  CHECK_EQ(int(all.size()), co.num_children());
  for (int c : all) CHECK(!gs::has_card(bm, gs::Card(c)));
  CHECK(std::is_sorted(co.dealt.begin(), co.dealt.end()));

  gs::CardMask root_mask = 0;
  for (int k = 0; k < std::min<int>(root_board_size, int(board.size())); ++k)
    root_mask |= gs::card_bit(board[k]);
  const std::array<gs::HandIndexMap, 2> maps{gs::hand_index_map(s.hands[0]), gs::hand_index_map(s.hands[1])};
  for (const auto& ch : co.iso) {
    CHECK(ch.rep < co.dealt.size());
    const gs::Card rep = co.dealt[ch.rep];
    CHECK_EQ(gs::rank_of(rep), gs::rank_of(ch.card));
    CHECK(gs::suit_of(rep) < gs::suit_of(ch.card));
    const auto sigma = gs::suit_swap(gs::suit_of(rep), gs::suit_of(ch.card));
    CHECK(gs::permute_suit(root_mask, sigma) == root_mask);
    for (size_t k = root_board_size; k < board.size(); ++k)
      CHECK(gs::permute_suit(board[k], sigma) == board[k]);
    for (int p = 0; p < 2; ++p) {
      const auto& hands = s.hands[p];
      // The permutation encoded by the swap list.
      std::vector<int> perm(hands.size());
      for (size_t i = 0; i < hands.size(); ++i) perm[i] = int(i);
      int prev = -1;
      std::vector<char> used(hands.size(), 0);
      for (const auto& [i, j] : ch.hand_swaps[p]) {
        CHECK(i < j);
        CHECK(int(i) > prev);
        CHECK(j < hands.size());
        CHECK(!used[i] && !used[j]);
        used[i] = used[j] = 1;
        prev = i;
        perm[i] = j;
        perm[j] = i;
      }
      // ... must equal the permutation induced by the suit swap, with equal weights.
      for (size_t i = 0; i < hands.size(); ++i) {
        const int j = maps[p][gs::combo_index(gs::permute_suit(hands[i], sigma))];
        if (j < 0) {
          CHECK(gs::conflicts(hands[i], root_mask));
          CHECK_EQ(perm[i], int(i));
          continue;
        }
        CHECK_EQ(perm[i], j);
        if (!gs::conflicts(hands[i], root_mask)) CHECK_EQ(s.weights[p][i], s.weights[p][j]);
      }
    }
  }
}

// Semantic check: values computed below the representative, permuted by the swap list, equal the
// values computed directly below the isomorphic card. `max_children` bounds the cost.
void check_values(const Spot& s, const std::vector<gs::Card>& board, const gs::ChanceOutcomes& co,
                  int max_children = 1000) {
  int n = 0;
  for (const auto& ch : co.iso) {
    if (n++ >= max_children) break;
    for (int p = 0; p < 2; ++p) {
      const auto direct = equity_vector(s, board, ch.card, p);
      const auto rep = equity_vector(s, board, co.dealt[ch.rep], p);
      std::vector<float> rep_f(rep.begin(), rep.end());
      gs::apply_hand_swaps(ch.hand_swaps[p], rep_f.data());
      double err = 0;
      for (size_t i = 0; i < direct.size(); ++i) err = std::max(err, std::fabs(double(rep_f[i]) - direct[i]));
      CHECK(err <= 1e-3);
    }
  }
}

}  // namespace

TEST(iso_disabled_deals_every_card) {
  const Spot s = srp_spot("QsJh2h");
  const auto co = gs::next_card_outcomes(s.board, s.hands, s.weights, false, 3);
  CHECK_EQ(int(co.dealt.size()), 49);
  CHECK(co.iso.empty());
  auto b4 = s.board;
  b4.push_back(gs::make_card(5, 0));
  const auto co4 = gs::next_card_outcomes(b4, s.hands, s.weights, false, 3);
  CHECK_EQ(int(co4.dealt.size()), 48);
  CHECK(co4.iso.empty());
  check_outcomes(s, b4, co4);
}

TEST(iso_two_tone_flop_srp_ranges) {
  // QsJh2h: clubs and diamonds are interchangeable; each rank's Xd maps to Xc.
  const Spot s = srp_spot("QsJh2h");
  CHECK((gs::interchangeable_suits(s.board, s.hands, s.weights, 3) == std::array<uint8_t, 4>{0, 0, 2, 3}));
  const auto co = gs::next_card_outcomes(s.board, s.hands, s.weights, true, 3, true);
  CHECK_EQ(int(co.dealt.size()), 36);
  CHECK_EQ(int(co.iso.size()), 13);
  for (const auto& ch : co.iso) CHECK_EQ(gs::suit_of(ch.card), 1);
  check_outcomes(s, s.board, co);
  check_values(s, s.board, co, 4);

  // River step: a club turn breaks the c/d symmetry; a heart or spade turn keeps it.
  int runouts = 0;
  for (gs::Card t : co.dealt) {
    auto b4 = s.board;
    b4.push_back(t);
    const auto rc = gs::next_card_outcomes(b4, s.hands, s.weights, true, 3, true);
    CHECK_EQ(int(rc.dealt.size()), gs::suit_of(t) == 0 ? 48 : 35);
    runouts += int(rc.dealt.size());
    if (t == gs::make_card(1, 3) || t == gs::make_card(12, 2)) {  // 3s, Ah
      check_outcomes(s, b4, rc);
      check_values(s, b4, rc);
    }
  }
  CHECK_EQ(runouts, 13 * 48 + 23 * 35);
}

TEST(iso_monotone_flop) {
  const Spot s = srp_spot("9s6s3s");
  CHECK((gs::interchangeable_suits(s.board, s.hands, s.weights, 3) == std::array<uint8_t, 4>{0, 0, 0, 3}));
  const auto co = gs::next_card_outcomes(s.board, s.hands, s.weights, true, 3, true);
  CHECK_EQ(int(co.dealt.size()), 23);  // 10 ranks x {c, s} + 3 board ranks x {c}
  CHECK_EQ(int(co.iso.size()), 26);
  check_outcomes(s, s.board, co);
  check_values(s, s.board, co, 3);
  int runouts = 0;
  for (gs::Card t : co.dealt) {
    auto b4 = s.board;
    b4.push_back(t);
    const auto rc = gs::next_card_outcomes(b4, s.hands, s.weights, true, 3, true);
    CHECK_EQ(int(rc.dealt.size()), gs::suit_of(t) == 0 ? 35 : 22);
    runouts += int(rc.dealt.size());
    if (t == gs::make_card(12, 3)) {  // As: c, d, h all interchangeable on the river
      check_outcomes(s, b4, rc);
      check_values(s, b4, rc, 6);
    }
  }
  CHECK_EQ(runouts, 13 * 35 + 10 * 22);
}

TEST(iso_rainbow_and_paired_flops) {
  const Spot rainbow = srp_spot("Ks7d2c");
  const auto co = gs::next_card_outcomes(rainbow.board, rainbow.hands, rainbow.weights, true, 3, true);
  CHECK_EQ(int(co.dealt.size()), 49);
  CHECK(co.iso.empty());

  const Spot paired = srp_spot("8c8d4h");
  CHECK((gs::interchangeable_suits(paired.board, paired.hands, paired.weights, 3) ==
         std::array<uint8_t, 4>{0, 0, 2, 3}));
  const auto cp = gs::next_card_outcomes(paired.board, paired.hands, paired.weights, true, 3, true);
  CHECK_EQ(int(cp.dealt.size()), 37);  // 12 ranks with both Xc and Xd undealt
  check_outcomes(paired, paired.board, cp);
  check_values(paired, paired.board, cp, 4);

  const Spot trips = srp_spot("7c7d7h");  // c, d, h interchangeable; s alone
  CHECK((gs::interchangeable_suits(trips.board, trips.hands, trips.weights, 3) ==
         std::array<uint8_t, 4>{0, 0, 0, 3}));
  const auto ct = gs::next_card_outcomes(trips.board, trips.hands, trips.weights, true, 3, true);
  CHECK_EQ(int(ct.dealt.size()), 12 * 2 + 1);
  check_outcomes(trips, trips.board, ct);
}

TEST(iso_ranges_that_break_symmetry) {
  // Weighted specific combo: AcKc at 0.5 isolates clubs on a monotone spade flop.
  const Spot a = make_spot("9s6s3s", "22+,A2s+,AcKc:0.5", "22+,A2s+");
  CHECK((gs::interchangeable_suits(a.board, a.hands, a.weights, 3) == std::array<uint8_t, 4>{0, 1, 1, 3}));
  const auto co = gs::next_card_outcomes(a.board, a.hands, a.weights, true, 3, true);
  CHECK_EQ(int(co.dealt.size()), 36);
  check_outcomes(a, a.board, co);
  check_values(a, a.board, co, 3);

  // Symmetric weights on both d and h keep them interchangeable.
  const Spot b = make_spot("9s6s3s", "22+,A2s+,AdKd:0.5,AhKh:0.5", "22+,A2s+");
  CHECK((gs::interchangeable_suits(b.board, b.hands, b.weights, 3) == std::array<uint8_t, 4>{0, 1, 1, 3}));

  // A single specific combo in the IP range: only c/d swaps leave {AhKh} invariant.
  const Spot c = make_spot("9s6s3s", "22+", "AhKh");
  CHECK((gs::interchangeable_suits(c.board, c.hands, c.weights, 3) == std::array<uint8_t, 4>{0, 0, 2, 3}));

  // A combo missing from one side breaks it too (set invariance, not just weights).
  const Spot d = make_spot("QsJh2h", "22+,A2s+,AcKc:0", "22+,A2s+");
  CHECK((gs::interchangeable_suits(d.board, d.hands, d.weights, 3) == std::array<uint8_t, 4>{0, 1, 2, 3}));
  const auto cd = gs::next_card_outcomes(d.board, d.hands, d.weights, true, 3, true);
  CHECK_EQ(int(cd.dealt.size()), 49);
  CHECK(cd.iso.empty());
}

TEST(iso_turn_card_is_not_part_of_the_flop_set) {
  // Ac7h2h + Ad: (c d) maps the 4-card board to itself but not the flop, so with a flop root it is
  // not a symmetry (flop strategies differ for c and d); with a 4-card root (turn solve) it is.
  const Spot s = make_spot("Ac7h2h", "22+,A2+,K2+", "22+,A2+,K2+");
  auto b4 = s.board;
  b4.push_back(*gs::parse_card("Ad"));
  CHECK((gs::interchangeable_suits(b4, s.hands, s.weights, 3) == std::array<uint8_t, 4>{0, 1, 2, 3}));
  const auto flop_root = gs::next_card_outcomes(b4, s.hands, s.weights, true, 3, true);
  CHECK_EQ(int(flop_root.dealt.size()), 48);

  const Spot t = make_spot("Ac7h2hAd", "22+,A2+,K2+", "22+,A2+,K2+");
  CHECK((gs::interchangeable_suits(t.board, t.hands, t.weights, 4) == std::array<uint8_t, 4>{0, 0, 2, 3}));
  const auto turn_root = gs::next_card_outcomes(t.board, t.hands, t.weights, true, 4, true);
  CHECK_EQ(int(turn_root.dealt.size()), 36);  // 12 ranks with both Xc and Xd undealt
  check_outcomes(t, t.board, turn_root, 4);
  check_values(t, t.board, turn_root, 4);
}

TEST(iso_random_symmetric_ranges_brute_force) {
  std::mt19937 rng(2026);
  const char* flops[] = {"Th9h4h", "KdKh5c", "8s7d6c", "AcAdAh", "Js4s4c", "Qd8c3d"};
  for (const char* f : flops) {
    const Spot s = make_spot(f, random_class_range(rng), random_class_range(rng));
    const auto co = gs::next_card_outcomes(s.board, s.hands, s.weights, true, 3, true);
    check_outcomes(s, s.board, co);
    check_values(s, s.board, co, 2);
    // One river step below a canonical turn of each suit.
    for (gs::Card t : co.dealt) {
      if (gs::rank_of(t) != 0) continue;
      auto b4 = s.board;
      b4.push_back(t);
      const auto rc = gs::next_card_outcomes(b4, s.hands, s.weights, true, 3, true);
      check_outcomes(s, b4, rc);
      check_values(s, b4, rc, 2);
    }
  }
}

TEST(iso_add_isomorphic_restores_rep) {
  const Spot s = srp_spot("QsJh2h");
  const auto co = gs::next_card_outcomes(s.board, s.hands, s.weights, true, 3, true);
  const int n = int(s.hands[0].size());
  std::vector<float> rep(n), dst(n, 1.f), orig;
  std::mt19937 rng(5);
  for (auto& x : rep) x = std::uniform_real_distribution<float>(-1.f, 1.f)(rng);
  orig = rep;
  const auto& swaps = co.iso[0].hand_swaps[0];
  CHECK(!swaps.empty());
  gs::add_isomorphic(swaps, rep.data(), dst.data(), n);
  CHECK(rep == orig);
  std::vector<float> perm = orig;
  gs::apply_hand_swaps(swaps, perm.data());
  for (int i = 0; i < n; ++i) CHECK_EQ(dst[i], 1.f + perm[i]);
}

TEST(river_boards_flop) {
  const Spot s = srp_spot("QsJh2h");
  const auto all = gs::enumerate_river_boards(s.board, s.hands, s.weights, false, 3);
  CHECK_EQ(int(all.runouts.size()), 49 * 48);
  CHECK_EQ(int(all.boards.size()), 49 * 48 / 2);
  const auto iso = gs::enumerate_river_boards(s.board, s.hands, s.weights, true, 3);
  CHECK_EQ(int(iso.runouts.size()), 13 * 48 + 23 * 35);
  for (const auto* set : {&all, &iso}) {
    std::set<gs::CardMask> uniq;
    for (const auto& b : set->boards) {
      const gs::CardMask m = gs::mask_of({b.begin(), b.end()});
      CHECK_EQ(gs::popcount(m), 5);
      CHECK(b[0] == s.board[0] && b[1] == s.board[1] && b[2] == s.board[2]);
      uniq.insert(m);
    }
    CHECK_EQ(uniq.size(), set->boards.size());
    for (const auto& r : set->runouts) {
      CHECK(r.turn != r.river);
      const auto& b = set->boards[r.board];
      CHECK(gs::mask_of({b.begin(), b.end()}) ==
            (gs::mask_of(s.board) | gs::card_bit(r.turn) | gs::card_bit(r.river)));
    }
  }
  // The boards plug into RiverTerminalIndex as-is.
  const gs::RiverTerminalIndex ix(s.hands[0], s.hands[1], iso.boards);
  CHECK_EQ(ix.n_boards(), int(iso.boards.size()));
}

TEST(river_boards_turn_and_river_roots) {
  const Spot t = srp_spot("QsJh2h3d");
  const auto all = gs::enumerate_river_boards(t.board, t.hands, t.weights, false, 4);
  CHECK_EQ(int(all.runouts.size()), 48);
  CHECK_EQ(int(all.boards.size()), 48);
  for (const auto& r : all.runouts) CHECK(r.turn == t.board[3]);
  // (c d) maps 3d to 3c, which is not on the board: no symmetry.
  const auto iso = gs::enumerate_river_boards(t.board, t.hands, t.weights, true, 4);
  CHECK_EQ(int(iso.runouts.size()), 48);
  // With a heart turn in the root board, c and d stay interchangeable: 13 rivers merge.
  const Spot th = srp_spot("QsJh2h3h");
  const auto iso_h = gs::enumerate_river_boards(th.board, th.hands, th.weights, true, 4);
  CHECK_EQ(int(iso_h.runouts.size()), 35);
  CHECK_EQ(int(iso_h.boards.size()), 35);

  const Spot r = srp_spot("QsJh2h3d4c");
  const auto rr = gs::enumerate_river_boards(r.board, r.hands, r.weights, true, 5);
  CHECK_EQ(int(rr.boards.size()), 1);
  CHECK(rr.runouts.empty());
}

namespace {

// A stand-in for the reach at a chance node that depends on the root/later split: a function of
// the hand, the root board as a SET and each later card individually (by position). It is
// equivariant under any suit permutation applied to all of them, so a true symmetry (rule 1 + 2)
// leaves it invariant, but a suit swap that maps root+later to itself only as a whole does not.
double root_split_weight(gs::Hole h, const std::vector<gs::Card>& board, int root) {
  double g = 1;
  for (gs::Card x : {h.c1, h.c2}) {
    g += 0.001 * gs::rank_of(x);
    for (int k = 0; k < int(board.size()); ++k) {
      if (gs::suit_of(board[k]) != gs::suit_of(x)) continue;
      g += k < root ? 0.125 + 0.01 * gs::rank_of(board[k])
                    : 0.3 * (k - root + 1) + 0.02 * gs::rank_of(board[k]);
    }
  }
  return g;
}

// Max |direct - permuted representative| over the first `max_children` iso children and both
// players, for showdown values against the opponent reach w * root_split_weight. The permutation
// is applied both via the swap list and via the HandPermutations gather table.
double split_value_error(const Spot& s, const std::vector<gs::Card>& board, int root,
                         const gs::ChanceOutcomes& co, const gs::HandPermutations& perms,
                         int max_children = 1000) {
  double err = 0;
  for (int p = 0; p < 2; ++p) {
    const auto& opp = s.hands[1 - p];
    std::vector<double> reach(opp.size());
    for (size_t j = 0; j < opp.size(); ++j)
      reach[j] = s.weights[1 - p][j] * root_split_weight(opp[j], board, root);
    int n = 0;
    for (const auto& ch : co.iso) {
      if (n++ >= max_children) break;
      const auto direct = showdown_vector(s, board, ch.card, p, reach);
      const auto rep = showdown_vector(s, board, co.dealt[ch.rep], p, reach);
      std::vector<double> by_swaps = rep;
      for (const auto& [i, j] : ch.hand_swaps[p]) std::swap(by_swaps[i], by_swaps[j]);
      const uint16_t* perm = perms.get(p, ch.perm_id);
      for (size_t i = 0; i < direct.size(); ++i) {
        err = std::max(err, std::fabs(by_swaps[i] - direct[i]));
        err = std::max(err, std::fabs(rep[perm[i]] - direct[i]));
      }
    }
  }
  return err;
}

// The river runouts must be exactly the concatenation of next_card_outcomes(...).dealt with the
// same root, and board_of must map exactly those (turn, river) pairs.
void check_runouts_match_outcomes(const Spot& s, const std::vector<gs::Card>& board, int root, bool iso) {
  const auto set = gs::enumerate_river_boards(board, s.hands, s.weights, iso, root);
  std::vector<std::pair<gs::Card, gs::Card>> expected;
  if (board.size() == 4) {
    for (gs::Card r : gs::next_card_outcomes(board, s.hands, s.weights, iso, root).dealt)
      expected.emplace_back(board[3], r);
  } else {
    for (gs::Card t : gs::next_card_outcomes(board, s.hands, s.weights, iso, root).dealt) {
      auto b4 = board;
      b4.push_back(t);
      for (gs::Card r : gs::next_card_outcomes(b4, s.hands, s.weights, iso, root).dealt)
        expected.emplace_back(t, r);
    }
  }
  CHECK_EQ(set.runouts.size(), expected.size());
  CHECK_EQ(set.runout_board.size(), set.runouts.size());
  if (set.runouts.size() != expected.size() || set.runout_board.size() != set.runouts.size()) return;
  int mapped = 0;
  for (int t = 0; t < gs::kNumCards; ++t)
    for (int r = 0; r < gs::kNumCards; ++r)
      mapped += set.board_index(gs::Card(t), gs::Card(r)) != gs::kNoRiverBoard;
  CHECK_EQ(mapped, int(expected.size()));
  for (size_t k = 0; k < expected.size(); ++k) {
    const auto& ro = set.runouts[k];
    CHECK(ro.turn == expected[k].first && ro.river == expected[k].second);
    CHECK_EQ(int(set.board_index(ro.turn, ro.river)), int(ro.board));
    CHECK_EQ(int(set.runout_board[k]), int(ro.board));
    const auto& b = set.boards[ro.board];
    CHECK(gs::mask_of({b.begin(), b.end()}) ==
          (gs::mask_of({board.begin(), board.begin() + 3}) | gs::card_bit(ro.turn) | gs::card_bit(ro.river)));
    CHECK(b[3] < b[4]);
  }
}

// Two chance levels composed the way the solver uses them (flop root): the value of a chance node
// for player p is the sum over its dealt children plus, per perm_id group, one gather of the summed
// representatives through HandPermutations; every node's value is then scaled by the equivariant
// node weight root_split_weight(hand, node board, 3), and river leaves are showdown values against
// an opponent reach that also depends on the path. With iso = false this is the plain sum over all
// 49 x 48 runouts.
struct TwoLevelValues {
  const Spot& s;
  int p;
  const gs::HandPermutations& perms;
  bool iso;
  int leaves = 0;

  std::vector<double> leaf(const std::vector<gs::Card>& b4, gs::Card river) {
    ++leaves;
    auto b5 = b4;
    b5.push_back(river);
    const auto& opp = s.hands[1 - p];
    std::vector<double> reach(opp.size());
    for (size_t j = 0; j < opp.size(); ++j) reach[j] = s.weights[1 - p][j] * root_split_weight(opp[j], b5, 3);
    auto v = showdown_vector(s, b4, river, p, reach);
    for (size_t i = 0; i < v.size(); ++i) v[i] *= root_split_weight(s.hands[p][i], b5, 3);
    return v;
  }

  std::vector<double> node(const std::vector<gs::Card>& board) {
    const auto co = gs::next_card_outcomes(board, s.hands, s.weights, iso, 3);
    const size_t n = s.hands[p].size();
    std::vector<std::vector<double>> child(co.dealt.size());
    std::vector<double> v(n, 0.0);
    for (size_t k = 0; k < co.dealt.size(); ++k) {
      auto bc = board;
      bc.push_back(co.dealt[k]);
      child[k] = board.size() == 3 ? node(bc) : leaf(board, co.dealt[k]);
      for (size_t i = 0; i < n; ++i) v[i] += child[k][i];
    }
    for (int g = 0; g < gs::kNumSuitPairs; ++g) {
      std::vector<double> sum(n, 0.0);
      bool any = false;
      for (const auto& ch : co.iso) {
        if (ch.perm_id != g) continue;
        any = true;
        for (size_t i = 0; i < n; ++i) sum[i] += child[ch.rep][i];
      }
      if (!any) continue;
      const uint16_t* perm = perms.get(p, g);
      for (size_t i = 0; i < n; ++i) v[i] += sum[perm[i]];
    }
    for (size_t i = 0; i < n; ++i) v[i] *= root_split_weight(s.hands[p][i], board, 3);
    return v;
  }
};

template <class F>
bool throws_invalid(F&& f) {
  try {
    f();
  } catch (const std::invalid_argument&) {
    return true;
  }
  return false;
}

}  // namespace

TEST(iso_values_depend_on_root_split) {
  // Ac7h2h + Ad: (c d) maps the 4-card set to itself but not the flop. With a flop root it must not
  // be used; the root-split quantity shows that using it would give wrong values.
  const Spot s = make_spot("Ac7h2h", "22+,A2+,K2+", "22+,A2+,K2+");
  const auto perms = gs::hand_permutations(s.hands);
  auto b4 = s.board;
  b4.push_back(*gs::parse_card("Ad"));
  const auto flop_root = gs::next_card_outcomes(b4, s.hands, s.weights, true, 3, true);
  CHECK(flop_root.iso.empty());
  const auto turn_root = gs::next_card_outcomes(b4, s.hands, s.weights, true, 4, true);
  CHECK_EQ(int(turn_root.iso.size()), 12);
  CHECK(split_value_error(s, b4, 4, turn_root, perms, 3) < 1e-9);  // valid for a turn solve
  CHECK(split_value_error(s, b4, 3, turn_root, perms, 3) > 1e-2);  // the weaker rule, flop solve: wrong

  // Positive cases with a flop root: the turn step and river steps below kept-symmetric turns.
  const Spot q = srp_spot("QsJh2h");
  const auto qp = gs::hand_permutations(q.hands);
  const auto qt = gs::next_card_outcomes(q.board, q.hands, q.weights, true, 3, true);
  CHECK(split_value_error(q, q.board, 3, qt, qp, 3) < 1e-9);
  for (const char* t : {"3s", "Ah"}) {
    auto qb = q.board;
    qb.push_back(*gs::parse_card(t));
    const auto qr = gs::next_card_outcomes(qb, q.hands, q.weights, true, 3, true);
    CHECK(!qr.iso.empty());
    CHECK(split_value_error(q, qb, 3, qr, qp, 4) < 1e-9);
  }
  std::mt19937 rng(77);
  for (const char* f : {"9s6s3s", "8c8d4h", "Js4s4c"}) {
    const Spot r = make_spot(f, random_class_range(rng), random_class_range(rng));
    const auto rp = gs::hand_permutations(r.hands);
    const auto co = gs::next_card_outcomes(r.board, r.hands, r.weights, true, 3, true);
    CHECK(split_value_error(r, r.board, 3, co, rp, 2) < 1e-9);
    for (gs::Card t : co.dealt) {
      if (gs::rank_of(t) != 12) continue;
      auto rb = r.board;
      rb.push_back(t);
      const auto rc = gs::next_card_outcomes(rb, r.hands, r.weights, true, 3, true);
      CHECK(split_value_error(r, rb, 3, rc, rp, 2) < 1e-9);
    }
  }
}

TEST(river_boards_match_next_card_outcomes) {
  const Spot q = srp_spot("QsJh2h");
  const Spot m = srp_spot("9s6s3s");
  const Spot a = make_spot("Ac7h2h", "22+,A2+,K2+", "22+,A2+,K2+");
  for (bool iso : {false, true}) {
    check_runouts_match_outcomes(q, q.board, 3, iso);
    check_runouts_match_outcomes(m, m.board, 3, iso);
    check_runouts_match_outcomes(a, a.board, 3, iso);
  }
  // 4-card boards: the root decides which rivers exist; both functions must agree for each root.
  auto a4 = a.board;
  a4.push_back(*gs::parse_card("Ad"));
  const Spot at = make_spot("Ac7h2hAd", "22+,A2+,K2+", "22+,A2+,K2+");
  for (int root : {3, 4}) {
    check_runouts_match_outcomes(a, a4, root, true);
    check_runouts_match_outcomes(at, at.board, root, true);
  }
  CHECK_EQ(gs::enumerate_river_boards(at.board, at.hands, at.weights, true, 4).runouts.size(), size_t(36));
  CHECK_EQ(gs::enumerate_river_boards(at.board, at.hands, at.weights, true, 3).runouts.size(), size_t(48));
  // board_of answers for exactly the river nodes a provider with the same root instantiates.
  const auto flop_set = gs::enumerate_river_boards(q.board, q.hands, q.weights, true, 3);
  const auto turns = gs::next_card_outcomes(q.board, q.hands, q.weights, true, 3);
  for (const auto& ch : turns.iso)
    for (int r = 0; r < gs::kNumCards; ++r)
      CHECK(flop_set.board_index(ch.card, gs::Card(r)) == gs::kNoRiverBoard);
  // 5-card input: one board, no river chance node, (turn, river) still maps to it.
  const Spot r5 = srp_spot("QsJh2h3d4c");
  const auto rr = gs::enumerate_river_boards(r5.board, r5.hands, r5.weights, true, 3);
  CHECK_EQ(int(rr.board_index(r5.board[3], r5.board[4])), 0);
}

TEST(iso_hand_permutations_and_grouped_aggregation) {
  static_assert(gs::suit_pair_id(0, 1) == 0 && gs::suit_pair_id(0, 2) == 1 && gs::suit_pair_id(0, 3) == 2);
  static_assert(gs::suit_pair_id(1, 2) == 3 && gs::suit_pair_id(1, 3) == 4 && gs::suit_pair_id(3, 2) == 5);
  const Spot s = srp_spot("9s6s3s");  // c~d~h: perm ids 0, 1 (and 3 never, since minima are c)
  const int stride = 512;
  const auto perms = gs::hand_permutations(s.hands, stride);
  CHECK_EQ(perms.stride, stride);
  const auto co = gs::next_card_outcomes(s.board, s.hands, s.weights, true, 3, true);
  for (const auto& ch : co.iso) {
    CHECK_EQ(int(ch.perm_id), gs::suit_pair_id(gs::suit_of(co.dealt[ch.rep]), gs::suit_of(ch.card)));
    for (int p = 0; p < 2; ++p) {
      const int n = int(s.hands[p].size());
      std::vector<int> from_swaps(stride);
      for (int i = 0; i < stride; ++i) from_swaps[i] = i;
      for (const auto& [i, j] : ch.hand_swaps[p]) std::swap(from_swaps[i], from_swaps[j]);
      const uint16_t* perm = perms.get(p, ch.perm_id);
      for (int i = 0; i < stride; ++i) CHECK_EQ(int(perm[i]), from_swaps[i]);
      // add_permuted == add_isomorphic, and rep is untouched.
      std::mt19937 rng(ch.card);
      std::vector<float> rep(n), a(n, 0.5f), b(n, 0.5f);
      for (auto& x : rep) x = std::uniform_real_distribution<float>(-1.f, 1.f)(rng);
      const auto orig = rep;
      gs::add_permuted(perm, rep.data(), a.data(), n);
      CHECK(rep == orig);
      gs::add_isomorphic(ch.hand_swaps[p], rep.data(), b.data(), n);
      CHECK(a == b);
    }
  }
  // Grouped aggregation: summing representatives per perm_id and gathering once equals the
  // per-child sum.
  for (int p = 0; p < 2; ++p) {
    const int n = int(s.hands[p].size());
    std::mt19937 rng(9 + p);
    std::vector<std::vector<float>> child(co.dealt.size(), std::vector<float>(n));
    for (auto& v : child)
      for (auto& x : v) x = std::uniform_real_distribution<float>(-1.f, 1.f)(rng);
    std::vector<float> per_child(n, 0.f), grouped(n, 0.f);
    for (const auto& ch : co.iso)
      gs::add_permuted(perms.get(p, ch.perm_id), child[ch.rep].data(), per_child.data(), n);
    for (int k = 0; k < gs::kNumSuitPairs; ++k) {
      std::vector<float> sum(n, 0.f);
      bool any = false;
      for (const auto& ch : co.iso) {
        if (ch.perm_id != k) continue;
        any = true;
        for (int i = 0; i < n; ++i) sum[i] += child[ch.rep][i];
      }
      if (any) gs::add_permuted(perms.get(p, k), sum.data(), grouped.data(), n);
    }
    for (int i = 0; i < n; ++i) CHECK_NEAR(grouped[i], per_child[i], 1e-5);
  }
  CHECK(throws_invalid([&] { gs::hand_permutations(s.hands, 10); }));
}

TEST(iso_rejects_invalid_inputs) {
  const Spot s = srp_spot("QsJh2h");
  const auto call = [&](Spot t, int root = 3) {
    return throws_invalid([&] { gs::next_card_outcomes(t.board, t.hands, t.weights, true, root); });
  };
  CHECK(!call(s));
  Spot dup = s;
  dup.hands[0].push_back(dup.hands[0][0]);
  dup.weights[0].push_back(dup.weights[0][0]);
  CHECK(call(dup));
  Spot dup_rev = s;  // same combo with the cards in the other order
  dup_rev.hands[1].push_back(gs::Hole{dup_rev.hands[1][3].c2, dup_rev.hands[1][3].c1});
  dup_rev.weights[1].push_back(1.f);
  CHECK(call(dup_rev));
  Spot bad = s;
  bad.hands[0][0] = gs::Hole{60, 1};
  CHECK(call(bad));
  bad.hands[0][0] = gs::Hole{255, 254};
  CHECK(call(bad));
  bad.hands[0][0] = gs::Hole{7, 7};
  CHECK(call(bad));
  Spot mismatch = s;
  mismatch.weights[1].pop_back();
  CHECK(call(mismatch));
  CHECK(call(s, 2));
  CHECK(call(s, 4));  // root larger than the board
  Spot bad_board = s;
  bad_board.board.push_back(bad_board.board[0]);
  CHECK(call(bad_board));
  CHECK(throws_invalid([&] { gs::enumerate_river_boards(dup.board, dup.hands, dup.weights, true, 3); }));
  CHECK(throws_invalid([&] { gs::enumerate_river_boards(s.board, s.hands, s.weights, true, 4); }));
  CHECK(throws_invalid([&] { gs::interchangeable_suits(s.board, bad.hands, bad.weights, 3); }));
  CHECK(throws_invalid([&] { gs::hand_permutations(dup.hands); }));
}

TEST(iso_two_level_composition_matches_all_runouts) {
  // Turn iso children whose representative's subtree has river iso children, aggregated through
  // perm_id at both levels, must equal the brute-force sum over all 2352 runouts.
  const char* oop = "22+,AK";
  const char* ip = "22+,AQs+";
  const Spot spots[] = {make_spot("QsJh2h", oop, ip), make_spot("9s6s3s", oop, ip),
                        make_spot("9s6s3s", "22+,AK,AdKd:0.5,AhKh:0.5", ip)};  // d~h only
  for (const Spot& s : spots) {
    const auto perms = gs::hand_permutations(s.hands);
    CHECK(!gs::next_card_outcomes(s.board, s.hands, s.weights, true, 3).iso.empty());
    for (int p = 0; p < 2; ++p) {
      TwoLevelValues brute{s, p, perms, false};
      TwoLevelValues merged{s, p, perms, true};
      const auto want = brute.node(s.board);
      const auto got = merged.node(s.board);
      CHECK_EQ(brute.leaves, 49 * 48);
      CHECK(merged.leaves < brute.leaves);
      double scale = 0, err = 0;
      for (size_t i = 0; i < want.size(); ++i) {
        scale = std::max(scale, std::fabs(want[i]));
        err = std::max(err, std::fabs(got[i] - want[i]));
      }
      CHECK(scale > 1.0);
      CHECK(err <= 1e-12 * scale);
    }
  }
}

TEST(iso_hand_swaps_are_opt_in) {
  const Spot s = srp_spot("QsJh2h");
  const auto lite = gs::next_card_outcomes(s.board, s.hands, s.weights, true, 3);
  const auto full = gs::next_card_outcomes(s.board, s.hands, s.weights, true, 3, true);
  CHECK(lite.dealt == full.dealt);
  CHECK_EQ(lite.iso.size(), full.iso.size());
  for (size_t k = 0; k < std::min(lite.iso.size(), full.iso.size()); ++k) {
    CHECK(lite.iso[k].card == full.iso[k].card);
    CHECK_EQ(int(lite.iso[k].rep), int(full.iso[k].rep));
    CHECK_EQ(int(lite.iso[k].perm_id), int(full.iso[k].perm_id));
    for (int p = 0; p < 2; ++p) {
      CHECK(lite.iso[k].hand_swaps[p].empty());
      CHECK(!full.iso[k].hand_swaps[p].empty());
    }
  }
}
