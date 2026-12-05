#include <omp/HandEvaluator.h>

#include <algorithm>
#include <cmath>
#include <random>
#include <set>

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

// A suit-equivariant per-hand quantity below card c: for player p's hand i on board+c,
// sum_j w_opp[j] * sign(rank_i - rank_j) over compatible opponent hands (0 if i is blocked).
std::vector<double> equity_vector(const Spot& s, const std::vector<gs::Card>& board, gs::Card c, int p) {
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
      acc += double(s.weights[1 - p][j]) * ((ri > opp_rank[j]) - (ri < opp_rank[j]));
    }
    v[i] = acc;
  }
  return v;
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
  const auto co = gs::next_card_outcomes(s.board, s.hands, s.weights, false);
  CHECK_EQ(int(co.dealt.size()), 49);
  CHECK(co.iso.empty());
  auto b4 = s.board;
  b4.push_back(gs::make_card(5, 0));
  const auto co4 = gs::next_card_outcomes(b4, s.hands, s.weights, false);
  CHECK_EQ(int(co4.dealt.size()), 48);
  CHECK(co4.iso.empty());
  check_outcomes(s, b4, co4);
}

TEST(iso_two_tone_flop_srp_ranges) {
  // QsJh2h: clubs and diamonds are interchangeable; each rank's Xd maps to Xc.
  const Spot s = srp_spot("QsJh2h");
  CHECK((gs::interchangeable_suits(s.board, s.hands, s.weights) == std::array<uint8_t, 4>{0, 0, 2, 3}));
  const auto co = gs::next_card_outcomes(s.board, s.hands, s.weights, true);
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
    const auto rc = gs::next_card_outcomes(b4, s.hands, s.weights, true);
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
  CHECK((gs::interchangeable_suits(s.board, s.hands, s.weights) == std::array<uint8_t, 4>{0, 0, 0, 3}));
  const auto co = gs::next_card_outcomes(s.board, s.hands, s.weights, true);
  CHECK_EQ(int(co.dealt.size()), 23);  // 10 ranks x {c, s} + 3 board ranks x {c}
  CHECK_EQ(int(co.iso.size()), 26);
  check_outcomes(s, s.board, co);
  check_values(s, s.board, co, 3);
  int runouts = 0;
  for (gs::Card t : co.dealt) {
    auto b4 = s.board;
    b4.push_back(t);
    const auto rc = gs::next_card_outcomes(b4, s.hands, s.weights, true);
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
  const auto co = gs::next_card_outcomes(rainbow.board, rainbow.hands, rainbow.weights, true);
  CHECK_EQ(int(co.dealt.size()), 49);
  CHECK(co.iso.empty());

  const Spot paired = srp_spot("8c8d4h");
  CHECK((gs::interchangeable_suits(paired.board, paired.hands, paired.weights) ==
         std::array<uint8_t, 4>{0, 0, 2, 3}));
  const auto cp = gs::next_card_outcomes(paired.board, paired.hands, paired.weights, true);
  CHECK_EQ(int(cp.dealt.size()), 37);  // 12 ranks with both Xc and Xd undealt
  check_outcomes(paired, paired.board, cp);
  check_values(paired, paired.board, cp, 4);

  const Spot trips = srp_spot("7c7d7h");  // c, d, h interchangeable; s alone
  CHECK((gs::interchangeable_suits(trips.board, trips.hands, trips.weights) ==
         std::array<uint8_t, 4>{0, 0, 0, 3}));
  const auto ct = gs::next_card_outcomes(trips.board, trips.hands, trips.weights, true);
  CHECK_EQ(int(ct.dealt.size()), 12 * 2 + 1);
  check_outcomes(trips, trips.board, ct);
}

TEST(iso_ranges_that_break_symmetry) {
  // Weighted specific combo: AcKc at 0.5 isolates clubs on a monotone spade flop.
  const Spot a = make_spot("9s6s3s", "22+,A2s+,AcKc:0.5", "22+,A2s+");
  CHECK((gs::interchangeable_suits(a.board, a.hands, a.weights) == std::array<uint8_t, 4>{0, 1, 1, 3}));
  const auto co = gs::next_card_outcomes(a.board, a.hands, a.weights, true);
  CHECK_EQ(int(co.dealt.size()), 36);
  check_outcomes(a, a.board, co);
  check_values(a, a.board, co, 3);

  // Symmetric weights on both d and h keep them interchangeable.
  const Spot b = make_spot("9s6s3s", "22+,A2s+,AdKd:0.5,AhKh:0.5", "22+,A2s+");
  CHECK((gs::interchangeable_suits(b.board, b.hands, b.weights) == std::array<uint8_t, 4>{0, 1, 1, 3}));

  // A single specific combo in the IP range: only c/d swaps leave {AhKh} invariant.
  const Spot c = make_spot("9s6s3s", "22+", "AhKh");
  CHECK((gs::interchangeable_suits(c.board, c.hands, c.weights) == std::array<uint8_t, 4>{0, 0, 2, 3}));

  // A combo missing from one side breaks it too (set invariance, not just weights).
  const Spot d = make_spot("QsJh2h", "22+,A2s+,AcKc:0", "22+,A2s+");
  CHECK((gs::interchangeable_suits(d.board, d.hands, d.weights) == std::array<uint8_t, 4>{0, 1, 2, 3}));
  const auto cd = gs::next_card_outcomes(d.board, d.hands, d.weights, true);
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
  const auto flop_root = gs::next_card_outcomes(b4, s.hands, s.weights, true);
  CHECK_EQ(int(flop_root.dealt.size()), 48);

  const Spot t = make_spot("Ac7h2hAd", "22+,A2+,K2+", "22+,A2+,K2+");
  CHECK((gs::interchangeable_suits(t.board, t.hands, t.weights, 4) == std::array<uint8_t, 4>{0, 0, 2, 3}));
  const auto turn_root = gs::next_card_outcomes(t.board, t.hands, t.weights, true, 4);
  CHECK_EQ(int(turn_root.dealt.size()), 36);  // 12 ranks with both Xc and Xd undealt
  check_outcomes(t, t.board, turn_root, 4);
  check_values(t, t.board, turn_root, 4);
}

TEST(iso_random_symmetric_ranges_brute_force) {
  std::mt19937 rng(2026);
  const char* flops[] = {"Th9h4h", "KdKh5c", "8s7d6c", "AcAdAh", "Js4s4c", "Qd8c3d"};
  for (const char* f : flops) {
    const Spot s = make_spot(f, random_class_range(rng), random_class_range(rng));
    const auto co = gs::next_card_outcomes(s.board, s.hands, s.weights, true);
    check_outcomes(s, s.board, co);
    check_values(s, s.board, co, 2);
    // One river step below a canonical turn of each suit.
    for (gs::Card t : co.dealt) {
      if (gs::rank_of(t) != 0) continue;
      auto b4 = s.board;
      b4.push_back(t);
      const auto rc = gs::next_card_outcomes(b4, s.hands, s.weights, true);
      check_outcomes(s, b4, rc);
      check_values(s, b4, rc, 2);
    }
  }
}

TEST(iso_add_isomorphic_restores_rep) {
  const Spot s = srp_spot("QsJh2h");
  const auto co = gs::next_card_outcomes(s.board, s.hands, s.weights, true);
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
  const auto all = gs::enumerate_river_boards(s.board, s.hands, s.weights, false);
  CHECK_EQ(int(all.runouts.size()), 49 * 48);
  CHECK_EQ(int(all.boards.size()), 49 * 48 / 2);
  const auto iso = gs::enumerate_river_boards(s.board, s.hands, s.weights, true);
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
  const auto all = gs::enumerate_river_boards(t.board, t.hands, t.weights, false);
  CHECK_EQ(int(all.runouts.size()), 48);
  CHECK_EQ(int(all.boards.size()), 48);
  for (const auto& r : all.runouts) CHECK(r.turn == t.board[3]);
  // (c d) maps 3d to 3c, which is not on the board: no symmetry.
  const auto iso = gs::enumerate_river_boards(t.board, t.hands, t.weights, true);
  CHECK_EQ(int(iso.runouts.size()), 48);
  // With a heart turn in the root board, c and d stay interchangeable: 13 rivers merge.
  const Spot th = srp_spot("QsJh2h3h");
  const auto iso_h = gs::enumerate_river_boards(th.board, th.hands, th.weights, true);
  CHECK_EQ(int(iso_h.runouts.size()), 35);
  CHECK_EQ(int(iso_h.boards.size()), 35);

  const Spot r = srp_spot("QsJh2h3d4c");
  const auto rr = gs::enumerate_river_boards(r.board, r.hands, r.weights, true);
  CHECK_EQ(int(rr.boards.size()), 1);
  CHECK(rr.runouts.empty());
}
