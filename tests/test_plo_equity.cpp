// PL2 equity (docs/design/pl2.md §5; plo_scope.md §6 PV0's hand-vs-hand part). Exact hand-vs-hand equity against
// an independent oracle (tests/omaha_oracle.hpp: its own five-card evaluator and must-use-two loop, and its own
// runout enumeration below), exactly equal as integer counts; eq(a vs b) + eq(b vs a) = 1 with ties split; Monte
// Carlo against exact references within a few standard errors, seeded and independent of the thread count.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/plo_equity.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/variant.hpp"
#include "omaha_oracle.hpp"
#include "test_framework.hpp"

using namespace gs;

namespace {

HoleCards hole(const char* t) {
  const auto h = parse_hole_cards(t);
  CHECK(h.has_value());
  return h ? *h : HoleCards{};
}
std::vector<Card> board_of(const char* t) {
  if (!*t) return {};
  const auto c = parse_cards(t);
  CHECK(c.has_value());
  return c ? *c : std::vector<Card>{};
}

// Oracle key of a hand on a full board: Omaha (exactly two plus three) or hold'em (best five of seven).
uint32_t oracle_key(bool omaha, const HoleCards& h, const std::array<Card, 5>& b) {
  if (omaha) return gs::test::oracle_omaha_key(h.cards(), b);
  std::array<Card, 7> all{};
  for (int i = 0; i < h.k; ++i) all[size_t(i)] = h.c[size_t(i)];
  for (int i = 0; i < 5; ++i) all[size_t(2 + i)] = b[size_t(i)];
  uint32_t best = 0;
  for (int a = 0; a < 7; ++a)
    for (int c = a + 1; c < 7; ++c) {  // drop two of the seven
      std::array<Card, 5> f{};
      int n = 0;
      for (int i = 0; i < 7; ++i)
        if (i != a && i != c) f[size_t(n++)] = all[size_t(i)];
      best = std::max(best, gs::test::oracle_eval5(f[0], f[1], f[2], f[3], f[4]));
    }
  return best;
}

// Independent reference: recursive runout enumeration, oracle keys, per-player shares in units of 1 / lcm(1..N).
struct Reference {
  uint64_t boards = 0;
  std::vector<uint64_t> share, wins, ties;
};
Reference oracle_equity(bool omaha, const std::vector<HoleCards>& hands, const std::vector<Card>& board) {
  const size_t n = hands.size();
  uint64_t L = 1;
  for (uint64_t i = 2; i <= n; ++i) L = std::lcm(L, i);
  Reference r;
  r.share.assign(n, 0);
  r.wins.assign(n, 0);
  r.ties.assign(n, 0);
  CardMask used = mask_of(board);
  for (const HoleCards& h : hands) used |= h.mask();
  std::array<Card, 5> b{};
  for (size_t i = 0; i < board.size(); ++i) b[i] = board[i];
  std::vector<uint32_t> keys(n);
  const auto rec = [&](auto&& self, size_t pos, int from) -> void {
    if (pos == 5) {
      uint32_t best = 0;
      for (size_t i = 0; i < n; ++i) best = std::max(best, keys[i] = oracle_key(omaha, hands[i], b));
      uint64_t k = 0;
      for (uint32_t x : keys) k += x == best;
      for (size_t i = 0; i < n; ++i)
        if (keys[i] == best) {
          r.share[i] += L / k;
          (k == 1 ? r.wins : r.ties)[i] += 1;
        }
      ++r.boards;
      return;
    }
    for (int c = from; c < 52; ++c) {
      if (has_card(used, Card(c))) continue;
      b[pos] = Card(c);
      self(self, pos + 1, c + 1);
    }
  };
  rec(rec, board.size(), 0);
  return r;
}

// exact_equity against the oracle: every count equal; shares sum to the denominator.
void check_exact(Variant v, const std::vector<HoleCards>& hands, const std::vector<Card>& board, int threads = 1) {
  const ExactEquity e = exact_equity(v, hands, board, threads);
  const Reference r = oracle_equity(variant_info(v).exactly_two, hands, board);
  CHECK_EQ(e.boards, r.boards);
  CHECK_EQ(e.boards, runout_count(int(board.size() + hands.size() * size_t(hole_cards(v))), int(board.size())));
  uint64_t sum = 0;
  bool same = e.share == r.share && e.wins == r.wins && e.ties == r.ties;
  for (uint64_t s : e.share) sum += s;
  CHECK_EQ(sum, e.denominator);
  if (!same) {
    std::string t;
    for (const HoleCards& h : hands) t += hole_cards_string(h) + " ";
    std::fprintf(stderr, "  exact vs oracle differ: %s| board %d cards\n", t.c_str(), int(board.size()));
  }
  CHECK(same);
}

std::vector<Card> deal(std::mt19937_64& rng, int n, CardMask& used) {
  std::vector<Card> out;
  while (int(out.size()) < n) {
    const Card c = Card(rng() % 52);
    if (has_card(used, c)) continue;
    used |= card_bit(c);
    out.push_back(c);
  }
  return out;
}
HoleCards deal_hand(std::mt19937_64& rng, int k, CardMask& used) {
  const auto c = deal(rng, k, used);
  return *make_hole_cards(c);
}

WeightedHands one(const HoleCards& h) { return {{h}, {1.0}}; }

// A range as a hand list (weights > 0), from a range expression.
WeightedHands range_of(const char* expr, int k = 4) {
  WeightedHands w;
  PloRangeExpr::parse(expr, k).for_each([&](HandIndex, const HoleCards& h, float x) {
    w.hands.push_back(h);
    w.weights.push_back(x);
  });
  return w;
}

}  // namespace

// plo.md §7's fixture: AsAhKsKh against 9c8d7c6d preflop over C(44,5) = 1,086,008 boards, equal to the oracle as
// integers, and eq(a vs b) + eq(b vs a) = 1 exactly.
TEST(plo_equity_exact_preflop_vs_oracle) {
  const std::vector<HoleCards> ab = {hole("AsAhKsKh"), hole("9c8d7c6d")};
  const std::vector<HoleCards> ba = {ab[1], ab[0]};
  check_exact(Variant::kPlo4, ab, {}, 4);
  const ExactEquity e1 = exact_equity(Variant::kPlo4, ab, {}, 4), e2 = exact_equity(Variant::kPlo4, ba, {}, 4);
  CHECK_EQ(e1.boards, uint64_t(1086008));
  CHECK_EQ(e1.share[0] + e2.share[0], e1.denominator);  // eq(a vs b) + eq(b vs a) = 1
  CHECK_EQ(e1.share[1], e2.share[0]);
  CHECK_EQ(e1.ties[0], e1.ties[1]);
  std::printf("  AsAhKsKh vs 9c8d7c6d: %llu / %llu = %.6f (wins %llu, ties %llu)\n",
              (unsigned long long)e1.share[0], (unsigned long long)e1.denominator, e1.equity(0),
              (unsigned long long)e1.wins[0], (unsigned long long)e1.ties[0]);
}

// Random and adversarial hand-vs-hand cases on every street, 2-4 players, PLO4 / PLO5 / PLO6 and hold'em; the
// thread count does not change a count.
TEST(plo_equity_exact_vs_oracle_cases) {
  // Adversarial: equal hands (ties), board-played trap boards, board quads, a straight on board, four-flushes.
  struct Case {
    Variant v;
    std::vector<const char*> hands;
    const char* board;
  };
  const std::vector<Case> cases = {
      {Variant::kPlo4, {"AsKsQdJd", "AhKhQcJc"}, "2c3d4h"},           // mirror hands: mostly ties
      {Variant::kPlo4, {"AsKsQdJd", "AhKhQcJc"}, "Ts9s8s"},           // ... unless spades come
      {Variant::kPlo4, {"AhAd2c3c", "Ks7d8c9c"}, "KcKdKh"},           // board trips
      {Variant::kPlo4, {"AhAd2c3c", "7s7d8c9c"}, "KcKdKhKs"},         // board quads on the turn
      {Variant::kPlo4, {"As2d3c4h", "Kd7d8h9s"}, "5c6d7h8s"},         // four straight cards on board
      {Variant::kPlo4, {"AhQs3c4d", "KhJs3d4c"}, "2h5h8hTh"},         // four-flush board, one heart each
      {Variant::kPlo4, {"AhAs2d3c", "KdKc2h3s", "QhQd4s5s"}, "Jc9c8d"},  // three-way
      {Variant::kPlo4, {"AhAs2d3c", "KdKc2h3s", "QhQd4s5s", "JhJd6s7s"}, "Tc9c8d2s"},  // four-way
      {Variant::kPlo5, {"AsAhKsKh2c", "9c8d7c6d5h"}, "Qd3h4s"},
      {Variant::kPlo6, {"AsAhKsKh2c3c", "9c8d7c6d5h4h"}, "QdJs2s"},
      {Variant::kNlhe, {"AsAh", "KsKh"}, "2c3d4h"},
      {Variant::kNlhe, {"AsKs", "AhKh"}, "QsJsTh"},
  };
  for (const Case& c : cases) {
    std::vector<HoleCards> hs;
    for (const char* t : c.hands) hs.push_back(hole(t));
    check_exact(c.v, hs, board_of(c.board), 1);
    check_exact(c.v, hs, board_of(c.board), 3);
  }
  // Random deals: flop, turn, river, 2 and 3 players.
  std::mt19937_64 rng(20261209);
  for (int t = 0; t < 36; ++t) {
    const Variant v = t % 6 == 5 ? Variant::kPlo5 : Variant::kPlo4;
    const int k = hole_cards(v);
    const int board_cards = 3 + t % 3;
    const int players = t % 4 == 3 ? 3 : 2;
    CardMask used = 0;
    std::vector<HoleCards> hs;
    for (int p = 0; p < players; ++p) hs.push_back(deal_hand(rng, k, used));
    const auto b = deal(rng, board_cards, used);
    check_exact(v, hs, b, 1 + t % 2);
  }
  // One preflop hold'em case: AsAh vs KdKc (1,712,304 boards).
  check_exact(Variant::kNlhe, {hole("AsAh"), hole("KdKc")}, {}, 4);
}

// eq(a vs b) + eq(b vs a) = 1 on random deals (ties split), and permuting the players permutes the shares.
TEST(plo_equity_symmetry) {
  std::mt19937_64 rng(7);
  for (int t = 0; t < 40; ++t) {
    CardMask used = 0;
    const HoleCards a = deal_hand(rng, 4, used), b = deal_hand(rng, 4, used), c = deal_hand(rng, 4, used);
    const auto board = deal(rng, 3 + t % 3, used);
    const ExactEquity ab = exact_equity(Variant::kPlo4, std::vector<HoleCards>{a, b}, board);
    const ExactEquity ba = exact_equity(Variant::kPlo4, std::vector<HoleCards>{b, a}, board);
    CHECK_EQ(ab.share[0] + ba.share[0], ab.denominator);
    CHECK_EQ(ab.denominator, ba.denominator);
    const ExactEquity abc = exact_equity(Variant::kPlo4, std::vector<HoleCards>{a, b, c}, board);
    const ExactEquity cab = exact_equity(Variant::kPlo4, std::vector<HoleCards>{c, a, b}, board);
    CHECK(abc.share[0] == cab.share[1] && abc.share[1] == cab.share[2] && abc.share[2] == cab.share[0]);
    // Suit-permutation invariance (PV0): relabelling the suits of every card changes no count.
    std::array<int, 4> perm = {0, 1, 2, 3};
    std::shuffle(perm.begin(), perm.end(), rng);
    const auto relabel = [&](Card c) { return make_card(rank_of(c), perm[size_t(suit_of(c))]); };
    const auto relabel_hand = [&](const HoleCards& h) {
      std::vector<Card> cs;
      for (Card c : h.cards()) cs.push_back(relabel(c));
      return *make_hole_cards(cs);
    };
    std::vector<Card> pboard;
    for (Card c : board) pboard.push_back(relabel(c));
    const ExactEquity p = exact_equity(
        Variant::kPlo4, std::vector<HoleCards>{relabel_hand(a), relabel_hand(b), relabel_hand(c)}, pboard);
    CHECK(p.boards == abc.boards && p.share == abc.share && p.wins == abc.wins && p.ties == abc.ties);
  }
  // Bad input.
  bool threw = false;
  try {
    exact_equity(Variant::kPlo4, std::vector<HoleCards>{hole("AsAhKsKh"), hole("AsQdJdTd")}, {});
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    exact_equity(Variant::kPlo4, std::vector<HoleCards>{hole("AsAhKsKh"), hole("QdJd")}, {});
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// Monte Carlo hand vs hand against exact equity: within 4 standard errors; seeded, deterministic, and the same for
// any thread count.
TEST(plo_equity_mc_hand_vs_hand) {
  struct Case {
    const char* a;
    const char* b;
    const char* board;
  };
  for (const Case& c : {Case{"AsAhKsKh", "9c8d7c6d", ""}, Case{"AsKsQdJd", "AhKhQcJc", "Ts9s8d"},
                        Case{"JcTc9d8d", "AhAs7c2d", "Qc6c5h"}}) {
    const std::vector<HoleCards> hs = {hole(c.a), hole(c.b)};
    const auto board = board_of(c.board);
    const ExactEquity ex = exact_equity(Variant::kPlo4, hs, board, 4);
    const std::vector<WeightedHands> pl = {one(hs[0]), one(hs[1])};
    const McEquity mc = mc_equity(Variant::kPlo4, pl, board, 400000, 42, 4);
    CHECK_EQ(mc.samples, uint64_t(400000));
    CHECK_EQ(mc.attempts, uint64_t(400000));  // no conflicts possible between fixed hands
    for (int p = 0; p < 2; ++p) {
      CHECK(mc.se[size_t(p)] > 0 && mc.se[size_t(p)] < 0.002);
      CHECK_NEAR(mc.equity[size_t(p)], ex.equity(size_t(p)), 4 * mc.se[size_t(p)] + 1e-9);
    }
    CHECK_NEAR(mc.equity[0] + mc.equity[1], 1.0, 1e-9);
    const McEquity mc1 = mc_equity(Variant::kPlo4, pl, board, 400000, 42, 1);
    const McEquity mc3 = mc_equity(Variant::kPlo4, pl, board, 400000, 42, 3);
    CHECK(mc1.equity == mc.equity && mc3.equity == mc.equity && mc1.se == mc.se);
    const McEquity other = mc_equity(Variant::kPlo4, pl, board, 400000, 43, 4);
    CHECK(other.equity != mc.equity);
  }
}

// Hand vs range and range vs range against exact references: the weighted mean over every disjoint pair of hands
// of exact equity (each pair weighted by the product of the weights).
TEST(plo_equity_mc_ranges) {
  const auto board = board_of("Ks9h4c");
  const WeightedHands hero = one(hole("AsKdQhJc"));
  WeightedHands villain = range_of("AA:$ds,(KK,99)@50,QJT*");
  // Drop hands touching the board (as mc_equity does) for the reference.
  const auto reference = [&](const WeightedHands& a, const WeightedHands& b) {
    double num = 0, den = 0;
    const CardMask bm = mask_of(board);
    for (size_t i = 0; i < a.hands.size(); ++i) {
      if (a.hands[i].mask() & bm) continue;
      for (size_t j = 0; j < b.hands.size(); ++j) {
        if ((b.hands[j].mask() & bm) || (b.hands[j].mask() & a.hands[i].mask())) continue;
        const double w = a.weights[i] * b.weights[j];
        num += w * exact_equity(Variant::kPlo4, std::vector<HoleCards>{a.hands[i], b.hands[j]}, board).equity(0);
        den += w;
      }
    }
    return num / den;
  };
  // Keep the reference cheap: a thinned villain range (every 25th hand) for the exact sum.
  WeightedHands thin;
  for (size_t i = 0; i < villain.hands.size(); i += 25) {
    thin.hands.push_back(villain.hands[i]);
    thin.weights.push_back(villain.weights[i]);
  }
  const double ref_hv = reference(hero, thin);
  const McEquity hv = mc_equity(Variant::kPlo4, std::vector<WeightedHands>{hero, thin}, board, 300000, 1, 4);
  std::printf("  hand vs range (%zu hands): exact %.5f, MC %.5f +- %.5f\n", thin.hands.size(), ref_hv, hv.equity[0],
              hv.se[0]);
  CHECK_NEAR(hv.equity[0], ref_hv, 4 * hv.se[0]);
  CHECK(hv.attempts > hv.samples);  // some villain hands block the hero's cards
  // Range vs range: two small ranges.
  WeightedHands r1, r2;
  {
    const WeightedHands a = range_of("AA$ds@70,KKQQ"), b = range_of("JT98,T987$ds@40");
    for (size_t i = 0; i < a.hands.size(); i += 9) r1.hands.push_back(a.hands[i]), r1.weights.push_back(a.weights[i]);
    for (size_t i = 0; i < b.hands.size(); i += 9) r2.hands.push_back(b.hands[i]), r2.weights.push_back(b.weights[i]);
  }
  const double ref_rr = reference(r1, r2);
  const McEquity rr = mc_equity(Variant::kPlo4, std::vector<WeightedHands>{r1, r2}, board, 300000, 2, 4);
  std::printf("  range vs range (%zu x %zu hands): exact %.5f, MC %.5f +- %.5f\n", r1.hands.size(), r2.hands.size(),
              ref_rr, rr.equity[0], rr.se[0]);
  CHECK_NEAR(rr.equity[0], ref_rr, 4 * rr.se[0]);
  CHECK_NEAR(rr.equity[0] + rr.equity[1], 1.0, 1e-9);
  // A random hand (an empty list) is the full range without the hand list.
  {
    const McEquity rnd = mc_equity(Variant::kPlo4, std::vector<WeightedHands>{hero, WeightedHands{}}, board, 300000, 3, 4);
    const McEquity all = mc_equity(Variant::kPlo4, std::vector<WeightedHands>{hero, range_of("*")}, board, 300000, 4, 4);
    std::printf("  hand vs random: %.5f +- %.5f; vs the full range %.5f +- %.5f\n", rnd.equity[0], rnd.se[0],
                all.equity[0], all.se[0]);
    CHECK_NEAR(rnd.equity[0], all.equity[0], 4 * std::hypot(rnd.se[0], all.se[0]));
    CHECK_EQ(rnd.attempts, rnd.samples);  // a random hand never collides
  }
  // Ranges that cannot be dealt together (AAAA holds every ace) fail instead of looping.
  bool threw = false;
  try {
    mc_equity(Variant::kPlo4, std::vector<WeightedHands>{one(hole("AsAhAdAc")), range_of("AA")}, {}, 1000, 1, 1);
  } catch (const PloDealError&) {  // its own type: the API maps only this error to location "ranges"
    threw = true;
  }
  CHECK(threw);
  // A range with no hand off the board is a usage error.
  threw = false;
  try {
    mc_equity(Variant::kPlo4, std::vector<WeightedHands>{one(hole("KsKdQhJc")), range_of("AA")}, board, 1000, 1, 1);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}
