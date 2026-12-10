// MC2 poker core (docs/design/mc2.md): hand evaluation, the Waugh hand indexer, N-seat pot settlement.
// Every check is against an independent reference written here: a brute-force 5-card evaluator, a Burnside
// count over S_4, orbit expansion, and a chip-by-chip pot reference. Seeds are fixed.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <limits>
#include <map>
#include <random>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/showdown.hpp"
#include "test_framework.hpp"

using namespace gs;

namespace {

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// ---------------------------------------------------------------------------------------------------------
// Brute-force reference evaluator: category (1..9 as RankCategory) and the tie-break ranks, packed so that a
// larger key is a better hand.
// ---------------------------------------------------------------------------------------------------------
uint32_t brute5(const Card* c) {
  std::array<int, 13> cnt{};
  int suits_equal = 1;
  uint32_t rank_bits = 0;
  for (int i = 0; i < 5; ++i) {
    ++cnt[size_t(rank_of(c[i]))];
    rank_bits |= 1u << rank_of(c[i]);
    if (suit_of(c[i]) != suit_of(c[0])) suits_equal = 0;
  }
  // Straight high card (3 = five-high wheel), or -1.
  int straight = -1;
  if (std::popcount(rank_bits) == 5) {
    for (int hi = 12; hi >= 4; --hi)
      if (((rank_bits >> (hi - 4)) & 31u) == 31u) {
        straight = hi;
        break;
      }
    if (straight < 0 && rank_bits == ((1u << 12) | 15u)) straight = 3;
  }
  // Groups ordered by (count desc, rank desc).
  std::vector<std::pair<int, int>> groups;
  for (int r = 12; r >= 0; --r)
    if (cnt[size_t(r)]) groups.push_back({cnt[size_t(r)], r});
  std::stable_sort(groups.begin(), groups.end(), [](auto a, auto b) { return a.first > b.first; });
  int cat;
  if (straight >= 0 && suits_equal)
    cat = 9;
  else if (groups[0].first == 4)
    cat = 8;
  else if (groups[0].first == 3 && groups[1].first == 2)
    cat = 7;
  else if (suits_equal)
    cat = 6;
  else if (straight >= 0)
    cat = 5;
  else if (groups[0].first == 3)
    cat = 4;
  else if (groups[0].first == 2 && groups[1].first == 2)
    cat = 3;
  else if (groups[0].first == 2)
    cat = 2;
  else
    cat = 1;
  uint32_t key = uint32_t(cat) << 20;
  if (cat == 9 || cat == 5) return key | uint32_t(straight) << 16;
  int shift = 16;
  for (auto [n, r] : groups) {
    key |= uint32_t(r) << shift;
    shift -= 4;
  }
  return key;
}

uint32_t brute_best(const Card* c, int n) {
  uint32_t best = 0;
  std::array<Card, 5> h{};
  for (int a = 0; a < n; ++a)
    for (int b = a + 1; b < n; ++b)
      for (int d = b + 1; d < n; ++d)
        for (int e = d + 1; e < n; ++e)
          for (int f = e + 1; f < n; ++f) {
            h = {c[a], c[b], c[d], c[e], c[f]};
            best = std::max(best, brute5(h.data()));
          }
  return best;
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

// ---------------------------------------------------------------------------------------------------------
// Burnside count of S_4-orbits of round-structured hands: rounds of n_r cards, disjoint, each a set. A suit
// permutation with cycle type (l_1, ...) acts on the 52 cards in 13 cycles of length l per suit cycle; a
// fixed hand is a union of whole card cycles, each assigned to one round or none. The number of fixed hands
// is the coefficient of prod x_r^{n_r} in prod over card cycles of (1 + sum_r x_r^l).
// ---------------------------------------------------------------------------------------------------------
uint64_t burnside_classes(const std::vector<int>& rounds) {
  const int R = int(rounds.size());
  // Polynomial in R variables with degree n_r in each: dense array, mixed radix.
  std::vector<int> radix(static_cast<size_t>(R));
  size_t size = 1;
  for (int r = 0; r < R; ++r) {
    radix[size_t(r)] = rounds[size_t(r)] + 1;
    size *= size_t(radix[size_t(r)]);
  }
  auto decode = [&](size_t idx, std::vector<int>& e) {
    for (int r = R - 1; r >= 0; --r) {
      e[size_t(r)] = int(idx % size_t(radix[size_t(r)]));
      idx /= size_t(radix[size_t(r)]);
    }
  };
  auto encode = [&](const std::vector<int>& e) {
    size_t idx = 0;
    for (int r = 0; r < R; ++r) idx = idx * size_t(radix[size_t(r)]) + size_t(e[size_t(r)]);
    return idx;
  };
  std::array<int, 4> perm{0, 1, 2, 3};
  unsigned __int128 total = 0;
  std::vector<int> e(static_cast<size_t>(R)), f(static_cast<size_t>(R));
  do {
    // Cycle lengths of the suit permutation.
    std::vector<int> lens;
    std::array<bool, 4> seen{};
    for (int s = 0; s < 4; ++s) {
      if (seen[size_t(s)]) continue;
      int l = 0;
      for (int t = s; !seen[size_t(t)]; t = perm[size_t(t)]) {
        seen[size_t(t)] = true;
        ++l;
      }
      lens.push_back(l);
    }
    std::vector<unsigned __int128> poly(size, 0);
    poly[0] = 1;
    for (int l : lens)
      for (int k = 0; k < 13; ++k) {  // 13 card cycles of length l
        std::vector<unsigned __int128> next(poly);
        for (size_t idx = 0; idx < size; ++idx) {
          if (!poly[idx]) continue;
          decode(idx, e);
          for (int r = 0; r < R; ++r) {
            f = e;
            f[size_t(r)] += l;
            if (f[size_t(r)] > rounds[size_t(r)]) continue;
            next[encode(f)] += poly[idx];
          }
        }
        poly.swap(next);
      }
    total += poly[size - 1];
  } while (std::next_permutation(perm.begin(), perm.end()));
  return uint64_t(total / 24);
}

std::vector<std::array<uint8_t, 4>> suit_perms() {
  std::vector<std::array<uint8_t, 4>> out;
  std::array<uint8_t, 4> p{0, 1, 2, 3};
  do out.push_back(p);
  while (std::next_permutation(p.begin(), p.end()));
  return out;
}

// ---------------------------------------------------------------------------------------------------------
// Chip-by-chip pot reference (the rules of showdown.hpp, restated per chip).
// ---------------------------------------------------------------------------------------------------------
struct RefResult {
  std::array<Chips, kMaxSeats> won{};
  std::array<double, kMaxSeats> rake_paid{};
  double rake = 0;
};

RefResult reference_settle(const PotInput& in, const std::vector<uint32_t>& keys, const RakeRule& rake) {
  const int n = in.num_seats;
  std::vector<bool> live(static_cast<size_t>(n));
  int nlive = 0;
  for (int s = 0; s < n; ++s) {
    live[size_t(s)] = !((in.folded >> s) & 1);
    nlive += live[size_t(s)];
  }
  struct P {
    Chips amount;
    std::vector<int> eligible;
  };
  std::vector<P> pots;
  RefResult out;
  std::vector<int> all_live;
  for (int s = 0; s < n; ++s)
    if (live[size_t(s)]) all_live.push_back(s);
  Chips dead = 0, maxc = 0;
  for (int s = 0; s < n; ++s) {
    dead += in.dead[size_t(s)];
    maxc = std::max(maxc, in.committed[size_t(s)]);
  }
  if (dead > 0) pots.push_back({dead, all_live});
  for (Chips level = 1; level <= maxc; ++level) {
    std::vector<int> payers, elig;
    for (int s = 0; s < n; ++s)
      if (in.committed[size_t(s)] >= level) {
        payers.push_back(s);
        if (live[size_t(s)]) elig.push_back(s);
      }
    const Chips amount = Chips(payers.size());
    if (payers.size() == 1 && live[size_t(payers[0])]) {
      out.won[size_t(payers[0])] += 1;
      continue;
    }
    if (elig.empty()) {
      if (pots.empty()) pots.push_back({0, all_live});
      pots.back().amount += amount;
    } else if (!pots.empty() && pots.back().eligible == elig) {
      pots.back().amount += amount;
    } else {
      pots.push_back({amount, elig});
    }
  }
  Chips total = 0;
  for (const P& p : pots) total += p.amount;
  std::vector<std::vector<int>> winners;
  for (const P& p : pots) {
    std::vector<int> w;
    if (nlive == 1) {
      w = p.eligible;
    } else {
      uint32_t best = 0;
      for (int s : p.eligible) best = std::max(best, keys[size_t(s)]);
      for (int s : p.eligible)
        if (keys[size_t(s)] == best) w.push_back(s);
    }
    // Deal the pot one unit at a time, round robin from the first winner; a part unit to the first winner.
    const Chips u = in.odd_chip_unit;
    Chips left = p.amount;
    size_t next = 0;
    while (left >= u) {
      out.won[size_t(w[next])] += u;
      left -= u;
      next = (next + 1) % w.size();
    }
    out.won[size_t(w[0])] += left;
    winners.push_back(w);
  }
  const bool on = rake.rate > 0 && (in.saw_flop || !rake.no_flop_no_drop) && total > 0;
  if (on) {
    const int count = rake.tier_by == RakeTierBy::kDealt ? n : in.saw_flop ? in.players_saw_flop : 0;
    double cap = rake.cap;
    for (int i = 0; i < rake.num_tiers; ++i)
      if (rake.tiers[size_t(i)].players_gte <= count) cap = rake.tiers[size_t(i)].cap;
    const double r = std::min(rake.rate * double(total), cap);
    if (r > 0) {
      out.rake = r;
      for (size_t i = 0; i < pots.size(); ++i)
        for (int s : winners[i])
          out.rake_paid[size_t(s)] += r * double(pots[i].amount) / double(total) / double(winners[i].size());
    }
  }
  return out;
}

PotInput make_input(int n, std::initializer_list<Chips> committed, SeatMask folded = 0,
                    std::initializer_list<Chips> dead = {}) {
  PotInput in;
  in.num_seats = n;
  int i = 0;
  for (Chips c : committed) in.committed[size_t(i++)] = c;
  i = 0;
  for (Chips d : dead) in.dead[size_t(i++)] = d;
  in.folded = folded;
  return in;
}

}  // namespace

// ===========================================================================================================
// Hand evaluation
// ===========================================================================================================

// Every 5-card hand: OMPEval's rank orders hands exactly as the brute-force evaluator (equal iff equal,
// larger iff better), with the same category; 7,462 distinct ranks.
TEST(poker_eval_5card_exhaustive) {
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<std::pair<uint32_t, HandRank>> pairs;
  pairs.reserve(2598960);
  std::array<Card, 5> h{};
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b)
      for (int c = b + 1; c < 52; ++c)
        for (int d = c + 1; d < 52; ++d)
          for (int e = d + 1; e < 52; ++e) {
            h = {Card(a), Card(b), Card(c), Card(d), Card(e)};
            const uint32_t key = brute5(h.data());
            const HandRank r = evaluate_hand(h);
            pairs.push_back({key, r});
          }
  CHECK_EQ(pairs.size(), size_t(2598960));
  std::sort(pairs.begin(), pairs.end());
  int distinct = 1, bad = 0;
  for (size_t i = 0; i < pairs.size(); ++i) {
    if (int(rank_category(pairs[i].second)) != int(pairs[i].first >> 20)) ++bad;
    if (i == 0) continue;
    const bool key_eq = pairs[i].first == pairs[i - 1].first;
    if (key_eq ? pairs[i].second != pairs[i - 1].second : pairs[i].second <= pairs[i - 1].second) ++bad;
    distinct += !key_eq;
  }
  CHECK_EQ(bad, 0);
  CHECK_EQ(distinct, 7462);
  CHECK(pairs.front().second > kNoHandRank);
  std::printf("  [poker] 5-card exhaustive: 2,598,960 hands, %d ranks (%.2fs)\n", distinct,
              seconds_since(t0));
}

// Every 7-card hand: category counts and the number of distinct ranks (the classic table: 41,584 straight
// flushes ... 23,294,460 high cards; 4,824 distinct 7-card ranks).
TEST(poker_eval_7card_exhaustive_counts) {
  const auto t0 = std::chrono::steady_clock::now();
  std::array<uint64_t, 10> cat{};
  std::vector<uint8_t> seen(1 << 16, 0);
  uint64_t total = 0;
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b)
      for (int c = b + 1; c < 52; ++c)
        for (int d = c + 1; d < 52; ++d)
          for (int e = d + 1; e < 52; ++e) {
            const Card board[5] = {Card(a), Card(b), Card(c), Card(d), Card(e)};
            const BoardEval be(board);
            // The two highest cards f < g above e: each 7-card set once.
            for (int f = e + 1; f < 52; ++f)
              for (int g = f + 1; g < 52; ++g) {
                const HandRank r = be.rank(Card(f), Card(g));
                ++cat[size_t(rank_category(r))];
                seen[r] = 1;
                ++total;
              }
          }
  CHECK_EQ(total, uint64_t(133784560));
  const uint64_t expect[10] = {0,       23294460, 58627800, 31433400, 6461620,
                               6180020, 4047644,  3473184,  224848,   41584};
  for (int i = 0; i < 10; ++i) CHECK_EQ(cat[size_t(i)], expect[i]);
  int distinct = 0;
  for (uint8_t s : seen) distinct += s;
  CHECK_EQ(distinct, 4824);
  std::printf("  [poker] 7-card exhaustive: %llu hands, %d ranks (%.2fs)\n", (unsigned long long)total,
              distinct, seconds_since(t0));
}

// Random 6- and 7-card hands: the rank is the best 5-card subset's (OMPEval 5-card ranks are proven exact
// above), the category is brute force's, and two hands on one board compare as brute force compares them.
TEST(poker_eval_random_6_7_and_board_eval) {
  std::mt19937_64 rng(20261207);
  int bad = 0;
  for (int t = 0; t < 200000; ++t) {
    const int n = 6 + int(t & 1);
    CardMask used = 0;
    const std::vector<Card> h = deal(rng, n, used);
    const HandRank r = evaluate_hand(h);
    CHECK_EQ(r, evaluate_hand(used));
    HandRank best5 = 0;
    std::array<Card, 5> s{};
    for (int a = 0; a < n; ++a)
      for (int b = a + 1; b < n; ++b)
        for (int c = b + 1; c < n; ++c)
          for (int d = c + 1; d < n; ++d)
            for (int e = d + 1; e < n; ++e) {
              s = {h[size_t(a)], h[size_t(b)], h[size_t(c)], h[size_t(d)], h[size_t(e)]};
              best5 = std::max(best5, evaluate_hand(s));
            }
    if (r != best5) ++bad;
    if (int(rank_category(r)) != int(brute_best(h.data(), n) >> 20)) ++bad;
  }
  CHECK_EQ(bad, 0);

  // Showdowns: k seats on one 5-card board, all pairwise comparisons, BoardEval vs brute force.
  for (int t = 0; t < 20000; ++t) {
    const int seats = 2 + int(t % 9);
    CardMask used = 0;
    const std::vector<Card> board = deal(rng, 5, used);
    const BoardEval be(board);
    std::vector<Hole> holes;
    std::vector<uint32_t> keys;
    for (int s = 0; s < seats; ++s) {
      const std::vector<Card> hc = deal(rng, 2, used);
      holes.push_back(Hole{hc[0], hc[1]});
      std::vector<Card> seven = board;
      seven.insert(seven.end(), hc.begin(), hc.end());
      keys.push_back(brute_best(seven.data(), 7));
      if (be.rank(holes.back()) != evaluate_hand(seven)) ++bad;
    }
    std::vector<HandRank> ranks(holes.size());
    be.rank_all(holes, ranks);
    for (int i = 0; i < seats; ++i)
      for (int j = 0; j < seats; ++j)
        if ((ranks[size_t(i)] < ranks[size_t(j)]) != (keys[size_t(i)] < keys[size_t(j)]) ||
            (ranks[size_t(i)] == ranks[size_t(j)]) != (keys[size_t(i)] == keys[size_t(j)]))
          ++bad;
  }
  CHECK_EQ(bad, 0);

  // 3- and 4-card boards, and collisions with the board.
  for (int t = 0; t < 20000; ++t) {
    const int nb = 3 + t % 3;
    CardMask used = 0;
    const std::vector<Card> board = deal(rng, nb, used);
    const BoardEval be(board);
    CHECK_EQ(be.board_size(), nb);
    CHECK_EQ(be.board_mask(), used);
    const std::vector<Card> hc = deal(rng, 2, used);
    std::vector<Card> all = board;
    all.insert(all.end(), hc.begin(), hc.end());
    if (be.rank(hc[0], hc[1]) != evaluate_hand(all)) ++bad;
    if (be.rank_or_none(Hole{board[0], hc[0]}) != kNoHandRank) ++bad;
    std::array<Hole, 2> hs{Hole{hc[0], hc[1]}, Hole{hc[1], board[nb - 1]}};
    std::array<HandRank, 2> rs{};
    be.rank_all(hs, rs);
    if (rs[0] != evaluate_hand(all) || rs[1] != kNoHandRank) ++bad;
  }
  CHECK_EQ(bad, 0);

  // A default-constructed BoardEval is an empty board that can be held and assigned later (MC2 review fix).
  {
    std::array<BoardEval, 3> evals;  // default-constructed
    CHECK_EQ(evals[0].board_size(), 0);
    CHECK_EQ(evals[0].board_mask(), CardMask{0});
    CardMask used = 0;
    const std::vector<Card> board = deal(rng, 5, used);
    const std::vector<Card> hc = deal(rng, 2, used);
    evals[1] = BoardEval(board);
    std::vector<Card> all = board;
    all.insert(all.end(), hc.begin(), hc.end());
    CHECK_EQ(evals[1].rank(hc[0], hc[1]), evaluate_hand(all));
  }

  // Named hands.
  auto rank_of_str = [](const char* s) { return evaluate_hand(*parse_cards(s)); };
  CHECK(rank_category(rank_of_str("As2d3c4h5s")) == RankCategory::kStraight);
  CHECK(rank_of_str("As2d3c4h5s") < rank_of_str("2s3d4c5h6s"));
  CHECK(rank_category(rank_of_str("AsKsQsJsTs9d9c")) == RankCategory::kStraightFlush);
  CHECK(rank_of_str("AhAd2c3s7h8d9c") == rank_of_str("AcAs2d3h7s8c9h"));  // suits never matter
  CHECK(rank_of_str("KhKd2c3s7h8dTc") < rank_of_str("KcKs2d3h7s8cJh"));   // kicker
  CHECK_EQ(int(rank_of_str("7s5d4c3h2s")),
           4143);  // the weakest 5-card hand (OMPEval also ranks shorter hands)
}

// ===========================================================================================================
// Hand indexer (Waugh)
// ===========================================================================================================

// Class counts by Burnside's lemma (preflop_scope.md §5.1 table) and the indexers' own totals.
TEST(poker_indexer_burnside_counts) {
  CHECK_EQ(burnside_classes({2}), uint64_t(169));
  CHECK_EQ(burnside_classes({2, 3}), uint64_t(1286792));
  CHECK_EQ(burnside_classes({2, 4}), uint64_t(13960050));
  CHECK_EQ(burnside_classes({2, 5}), uint64_t(123156254));
  CHECK_EQ(burnside_classes({2, 3, 1}), uint64_t(55190538));
  CHECK_EQ(burnside_classes({2, 3, 1, 1}), uint64_t(2428287420));
  CHECK_EQ(burnside_classes({3}), uint64_t(1755));
  CHECK_EQ(burnside_classes({5}), uint64_t(134459));

  CHECK_EQ(preflop_hand_indexer().total_classes(), uint64_t(169));
  CHECK_EQ(flop_hand_indexer().total_classes(), uint64_t(1286792));
  CHECK_EQ(turn_hand_indexer().total_classes(), uint64_t(13960050));
  CHECK_EQ(river_hand_indexer().total_classes(), uint64_t(123156254));
  CHECK_EQ(RoundIndexer(RoundSpec{2, 3, 1}).total_classes(), uint64_t(55190538));
  CHECK_EQ(RoundIndexer(RoundSpec{2, 3, 1, 1}).total_classes(), uint64_t(2428287420));
  CHECK(&hand_indexer(0) == &preflop_hand_indexer());
  CHECK(&hand_indexer(3) == &flop_hand_indexer());
  CHECK(&hand_indexer(4) == &turn_hand_indexer());
  CHECK(&hand_indexer(5) == &river_hand_indexer());
  bool threw = false;
  try {
    hand_indexer(2);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// K-generic counts (PLO package PL1, plo_scope.md §3.4 and §8.1 item 3): the same generating-function Burnside
// count for K = 4, 5, 6 hole cards, against plo_scope's table and the Waugh indexer's totals (test_canon.cpp
// checks the same table with its own Burnside implementation; two oracles, one indexer).
TEST(poker_indexer_burnside_counts_k_card) {
  struct Row {
    std::vector<int> rounds;
    uint64_t classes;
  };
  const Row rows[] = {
      {{4}, 16432ull},         {{4, 3}, 204461673ull},       {{4, 4}, 2249017186ull},
      {{4, 5}, 19569128722ull}, {{4, 3, 1}, 8964883057ull},  {{4, 3, 1, 1}, 389802959832ull},
      {{5}, 134459ull},        {{5, 3}, 1800975787ull},      {{5, 4}, 19569128722ull},
      {{5, 5}, 167273925676ull}, {{5, 3, 1}, 78124329712ull}, {{5, 3, 1, 1}, 3337988096872ull},
      {{6}, 962988ull},        {{6, 3}, 13059899710ull},     {{6, 4}, 139432865000ull},
      {{6, 5}, 1167281576890ull}, {{6, 3, 1}, 557105676270ull}, {{6, 3, 1, 1}, 23315726533528ull},
  };
  for (const Row& r : rows) {
    CHECK_EQ(burnside_classes(r.rounds), r.classes);
    RoundSpec spec;
    spec.num_rounds = uint8_t(r.rounds.size());
    for (size_t i = 0; i < r.rounds.size(); ++i) spec.sizes[i] = uint8_t(r.rounds[i]);
    CHECK_EQ(RoundIndexer(spec).total_classes(), r.classes);
  }
}

// Preflop: a bijection between the 169 indices and the suit orbits of the 1,326 combos, and the same
// partition as the 13x13 grid classes of hand_classes.hpp (the 1326 -> 169 mapping of V0).
TEST(poker_indexer_preflop_bijection) {
  const RoundIndexer& ix = preflop_hand_indexer();
  std::array<int, 169> index_to_class;
  index_to_class.fill(-1);
  std::array<int, 169> class_to_index;
  class_to_index.fill(-1);
  std::array<int, 169> count{};
  int bad = 0;
  for (int c = 0; c < kNumCombos; ++c) {
    const Hole h = combo_hole(c);
    const std::array<Card, 2> cards{h.c1, h.c2};
    const uint64_t i = ix.index(cards);
    if (i >= 169) {
      ++bad;
      continue;
    }
    const int cls = hand_class_of_combo(c);
    if (index_to_class[size_t(i)] == -1) index_to_class[size_t(i)] = cls;
    if (class_to_index[size_t(cls)] == -1) class_to_index[size_t(cls)] = int(i);
    if (index_to_class[size_t(i)] != cls || class_to_index[size_t(cls)] != int(i)) ++bad;
    ++count[size_t(i)];
  }
  CHECK_EQ(bad, 0);
  for (int i = 0; i < 169; ++i) {
    CHECK(index_to_class[size_t(i)] >= 0);
    const CanonicalResult u = ix.unindex(uint64_t(i));
    CHECK_EQ(uint64_t(ix.index(u.canonical)), uint64_t(i));
    CHECK_EQ(int(u.multiplicity), count[size_t(i)]);
    CHECK_EQ(count[size_t(i)], hand_class_size(index_to_class[size_t(i)]));
  }
}

// Flop [2, 3]: every class's orbit (24 suit permutations of its canonical hand) is expanded; the orbits are
// disjoint, cover all 25,989,600 (hole, flop) hands exactly once, every member indexes to its class, and the
// orbit size is the class's multiplicity. Together: index is a bijection from orbits onto [0, 1,286,792).
TEST(poker_indexer_flop_bijection_by_orbits) {
  const auto t0 = std::chrono::steady_clock::now();
  const RoundIndexer& ix = flop_hand_indexer();
  const auto perms = suit_perms();
  // Raw hand id = combo * C(52, 3) + colex index of the 3-card flop set over all 52 cards (holes overlapping
  // the flop are never produced).
  auto binom = [](int n, int k) -> uint64_t {
    if (k < 0 || n < k) return 0;
    uint64_t r = 1;
    for (int i = 1; i <= k; ++i) r = r * uint64_t(n - k + i) / uint64_t(i);
    return r;
  };
  std::array<std::array<uint32_t, 4>, 53> bin{};
  for (int n = 0; n <= 52; ++n)
    for (int k = 0; k < 4; ++k) bin[size_t(n)][size_t(k)] = uint32_t(binom(n, k));
  const uint64_t kFlops = binom(52, 3);
  std::vector<uint64_t> hit((kNumCombos * kFlops + 63) / 64, 0);
  uint64_t covered = 0;
  int bad = 0;
  for (uint64_t i = 0; i < ix.total_classes(); ++i) {
    const CanonicalResult u = ix.unindex(i);
    uint32_t orbit = 0;
    for (const auto& p : perms) {
      std::array<Card, 5> h{};
      for (size_t k = 0; k < 5; ++k) h[k] = permute_suit(u.canonical[k], p);
      std::array<Card, 3> f{h[2], h[3], h[4]};
      std::sort(f.begin(), f.end());
      const uint64_t raw =
          uint64_t(combo_index(h[0], h[1])) * kFlops + bin[f[0]][1] + bin[f[1]][2] + bin[f[2]][3];
      uint64_t& word = hit[raw / 64];
      const uint64_t bit = uint64_t{1} << (raw % 64);
      if (word & bit) continue;  // same hand from another permutation (stabilizer)
      word |= bit;
      ++orbit;
      if (ix.index(h) != i) ++bad;
    }
    covered += orbit;
    if (orbit != u.multiplicity) ++bad;
  }
  CHECK_EQ(bad, 0);
  CHECK_EQ(covered, uint64_t(25989600));
  std::printf("  [poker] flop [2,3] orbits: %llu classes cover %llu hands (%.2fs)\n",
              (unsigned long long)ix.total_classes(), (unsigned long long)covered, seconds_since(t0));
}

// Turn [2, 4] and river [2, 5] (too large to enumerate in CI): random hands index inside the range, invariant
// under all 24 suit permutations and under card order within a round; unindex gives a hand of the same orbit
// (so no two sampled orbits share an index); canonicalize agrees; index(unindex(j)) == j for random classes
// j.
TEST(poker_indexer_turn_river_sampled) {
  std::mt19937_64 rng(7);
  const auto perms = suit_perms();
  int bad = 0;
  for (int board = 4; board <= 5; ++board) {
    const RoundIndexer& ix = hand_indexer(board);
    for (int t = 0; t < 20000; ++t) {
      CardMask used = 0;
      std::vector<Card> h = deal(rng, 2 + board, used);
      const uint64_t i = ix.index(h);
      if (i >= ix.total_classes()) {
        ++bad;
        continue;
      }
      std::vector<Card> sh = h;
      std::shuffle(sh.begin(), sh.begin() + 2, rng);
      std::shuffle(sh.begin() + 2, sh.end(), rng);
      if (ix.index(sh) != i) ++bad;
      const auto& p = perms[size_t(t % 24)];
      for (Card& c : sh) c = permute_suit(c, p);
      if (ix.index(sh) != i) ++bad;
      // unindex(i) is in the orbit: some permutation maps h onto it round by round.
      const CanonicalResult u = ix.unindex(i);
      bool found = false;
      for (const auto& q : perms) {
        CardMask r0 = 0, r1 = 0, c0 = 0, c1 = 0;
        for (int k = 0; k < 2; ++k) {
          r0 |= card_bit(permute_suit(h[size_t(k)], q));
          c0 |= card_bit(u.canonical[size_t(k)]);
        }
        for (int k = 2; k < 2 + board; ++k) {
          r1 |= card_bit(permute_suit(h[size_t(k)], q));
          c1 |= card_bit(u.canonical[size_t(k)]);
        }
        found |= r0 == c0 && r1 == c1;
      }
      if (!found) ++bad;
      // canonicalize() agrees with index(), and its canonical form indexes to the same class.
      const CanonicalResult c = ix.canonicalize(h);
      if (c.index != i || ix.index(c.canonical) != i) ++bad;
      // index(unindex(j)) == j for uniformly random classes (reaches classes that random hands rarely hit).
      // With the orbit check above (unindex(i) lies in the sampled hand's orbit, so two orbits can never
      // share an index without one of them failing it), this covers both directions of the bijection.
      const uint64_t j = rng() % ix.total_classes();
      if (ix.index(ix.unindex(j).canonical) != j) ++bad;
    }
  }
  CHECK_EQ(bad, 0);
}

// ===========================================================================================================
// Pot settlement
// ===========================================================================================================

TEST(poker_showdown_hand_picked) {
  const RakeRule no_rake;
  // Heads-up showdown, equal commitments: winner takes the pot.
  {
    PotInput in = make_input(2, {100, 100});
    const HandRank r[2] = {5000, 6000};
    const Settlement s = settle_pots(in, r, no_rake);
    CHECK_EQ(s.won[0], Chips(0));
    CHECK_EQ(s.won[1], Chips(200));
    CHECK_NEAR(s.net[0], -100, 0);
    CHECK_NEAR(s.net[1], 100, 0);
    CHECK_EQ(s.pots.count, 1);
  }
  // Heads-up fold after a bet: the uncalled 100 comes back, the raked pot is 2 x 50 (rake.md: starting pot +
  // 2 x matched); 5% uncapped = 5; the folder loses its 50.
  {
    PotInput in = make_input(2, {150, 50}, /*folded=*/0b10);
    in.saw_flop = true;
    RakeRule rk;
    rk.rate = 0.05;
    const Settlement s = settle_pots(in, {}, rk);
    CHECK_EQ(s.pots.returned[0], Chips(100));
    CHECK_EQ(s.pots.total, Chips(100));
    CHECK_EQ(s.won[0], Chips(200));
    CHECK_NEAR(s.rake, 5.0, 1e-12);
    CHECK_NEAR(s.net[0], 45.0, 1e-12);
    CHECK_NEAR(s.net[1], -50.0, 1e-12);
    // No flop, no drop: the same fold preflop is not raked, unless the rule is off.
    in.saw_flop = false;
    CHECK_NEAR(settle_pots(in, {}, rk).rake, 0.0, 0);
    rk.no_flop_no_drop = false;
    CHECK_NEAR(settle_pots(in, {}, rk).rake, 5.0, 1e-12);
  }
  // Heads-up split with rake (rake.md: each pays rake / 2), capped at 3.
  {
    PotInput in = make_input(2, {100, 100});
    in.saw_flop = true;
    RakeRule rk;
    rk.rate = 0.05;
    rk.cap = 3;
    const HandRank r[2] = {7000, 7000};
    const Settlement s = settle_pots(in, r, rk);
    CHECK_NEAR(s.rake, 3.0, 1e-12);
    CHECK_NEAR(s.net[0], -1.5, 1e-12);
    CHECK_NEAR(s.net[1], -1.5, 1e-12);
    // Zero cap with a positive rate is no rake (the HU engine's rule).
    rk.cap = 0;
    CHECK(!rk.raked());
    CHECK_NEAR(settle_pots(in, r, rk).rake, 0.0, 0);
  }
  // Three-way, short all-in wins the main pot, the side pot goes to the better of the two others.
  {
    PotInput in = make_input(3, {50, 100, 100});
    const HandRank r[3] = {9000, 5000, 6000};
    const Settlement s = settle_pots(in, r, no_rake);
    CHECK_EQ(s.pots.count, 2);
    CHECK_EQ(s.pots.pots[0].amount, Chips(150));
    CHECK_EQ(s.pots.pots[0].eligible, SeatMask(0b111));
    CHECK_EQ(s.pots.pots[1].amount, Chips(100));
    CHECK_EQ(s.pots.pots[1].eligible, SeatMask(0b110));
    CHECK_EQ(s.won[0], Chips(150));
    CHECK_EQ(s.won[1], Chips(0));
    CHECK_EQ(s.won[2], Chips(100));
  }
  // Odd chips: 100 split three ways -> 34 / 33 / 33, the odd chip to the first seat in seat order; in units
  // of 5 chips: 35 / 35 / 30; a part unit (pot 101) goes to the first winner.
  {
    PotInput in = make_input(4, {1, 33, 33, 33}, /*folded=*/0b0001);
    const HandRank r[4] = {0, 8000, 8000, 8000};
    Settlement s = settle_pots(in, r, no_rake);  // the folder's chip joins the same pot: 100
    CHECK_EQ(s.pots.count, 1);
    CHECK_EQ(s.won[1], Chips(34));
    CHECK_EQ(s.won[2], Chips(33));
    CHECK_EQ(s.won[3], Chips(33));
    in = make_input(4, {0, 34, 33, 33}, /*folded=*/0b0001);
    in.odd_chip_unit = 5;
    s = settle_pots(in, r, no_rake);
    // Pots: (0, 33] x 3 = 99 to all three; (33, 34] paid by seat 1 alone: returned.
    CHECK_EQ(s.pots.returned[1], Chips(1));
    CHECK_EQ(s.pots.total, Chips(99));
    CHECK_EQ(s.won[1], Chips(1 + 35 + 4));  // 19 units: 6 each + 1 odd; 4 chips below a unit to the first
    CHECK_EQ(s.won[2], Chips(30));
    CHECK_EQ(s.won[3], Chips(30));
  }
  // Antes are dead money in the main pot and never returned: BB ante 100, BB posts 100 + 100; SB all-in for
  // its 50 blind and wins; the BB's uncalled 50 comes back, its ante does not.
  {
    PotInput in = make_input(2, {50, 100}, 0, {0, 100});
    const HandRank r[2] = {9000, 1000};
    const Settlement s = settle_pots(in, r, no_rake);
    CHECK_EQ(s.pots.returned[1], Chips(50));
    CHECK_EQ(s.won[0], Chips(200));  // 100 ante + 50 + 50
    CHECK_NEAR(s.net[0], 150, 0);
    CHECK_NEAR(s.net[1], -150, 0);
  }
  // A seat all-in from its ante alone wins only the dead-money pot.
  {
    PotInput in = make_input(3, {0, 100, 100}, 0, {10, 10, 10});
    const HandRank r[3] = {9000, 1000, 2000};
    const Settlement s = settle_pots(in, r, no_rake);
    CHECK_EQ(s.pots.count, 2);
    CHECK_EQ(s.won[0], Chips(30));
    CHECK_EQ(s.won[2], Chips(200));
  }
  // Folded seats' bets are layered: SB folds 50, BB short all-in 80 wins against UTG's 300.
  {
    PotInput in = make_input(3, {50, 80, 300}, 0b001);
    const HandRank r[3] = {0, 9000, 1000};
    const Settlement s = settle_pots(in, r, no_rake);
    CHECK_EQ(s.pots.returned[2], Chips(220));
    CHECK_EQ(s.won[1], Chips(210));
    CHECK_EQ(s.won[2], Chips(220));
  }
  // Rake spread over main and side pots in proportion to their size, equal within a pot: pots 150 and 100,
  // 10% capped at 20 -> 12 and 8.
  {
    PotInput in = make_input(3, {50, 100, 100});
    in.saw_flop = true;
    RakeRule rk;
    rk.rate = 0.1;
    rk.cap = 20;
    const HandRank r[3] = {9000, 6000, 6000};
    const Settlement s = settle_pots(in, r, rk);
    CHECK_NEAR(s.rake, 20.0, 1e-12);
    CHECK_NEAR(s.rake_paid[0], 12.0, 1e-12);
    CHECK_NEAR(s.rake_paid[1], 4.0, 1e-12);
    CHECK_NEAR(s.rake_paid[2], 4.0, 1e-12);
    double sum = 0;
    for (int i = 0; i < 3; ++i) sum += s.net[size_t(i)];
    CHECK_NEAR(sum, -20.0, 1e-12);
  }
  // Cap tiers: by players dealt in, or by players who saw the flop; the last tier at or below the count.
  {
    RakeRule rk;
    rk.rate = 0.05;
    rk.cap = 1;
    rk.num_tiers = 2;
    rk.tiers[0] = {3, 2};
    rk.tiers[1] = {5, 4};
    CHECK(rk.validate().empty());
    CHECK_NEAR(rk.cap_for(2, 2), 1, 0);
    CHECK_NEAR(rk.cap_for(4, 2), 2, 0);
    CHECK_NEAR(rk.cap_for(6, 2), 4, 0);
    rk.tier_by = RakeTierBy::kSawFlop;
    CHECK_NEAR(rk.cap_for(6, 2), 1, 0);
    CHECK_NEAR(rk.cap_for(6, 3), 2, 0);
    rk.tiers[1] = {3, 4};
    CHECK(!rk.validate().empty());
    rk.num_tiers = 0;
    rk.rate = 1.5;
    CHECK(!rk.validate().empty());
    rk.rate = 0.05;
    rk.cap = std::numeric_limits<double>::quiet_NaN();
    CHECK(!rk.validate().empty());
  }
  // A pot that ends before the flop (UA5, spot_v2.md §4): not raked with no flop no drop; with it off, tiers by
  // players who saw the flop count 0 (no tier: `cap`, uncapped when none), whatever players_saw_flop holds; tiers by
  // players dealt in count the seats.
  {
    PotInput in = make_input(6, {10, 200, 200, 0, 0, 0}, 0b111011);  // a 3-bet pot folded preflop: 410 chips
    in.players_saw_flop = 6;                                         // not read without a flop
    RakeRule rk;
    rk.rate = 0.05;
    rk.cap = 4;
    rk.num_tiers = 2;
    rk.tiers[0] = {2, 8};
    rk.tiers[1] = {5, 12};
    rk.tier_by = RakeTierBy::kSawFlop;
    CHECK_NEAR(settle_pots(in, {}, rk).rake, 0.0, 0);  // no flop, no drop
    rk.no_flop_no_drop = false;
    CHECK_NEAR(settle_pots(in, {}, rk).rake, 4.0, 1e-12);  // nobody saw the flop: the base cap
    rk.cap = std::numeric_limits<double>::infinity();
    CHECK_NEAR(settle_pots(in, {}, rk).rake, 20.5, 1e-12);  // no base cap: 5% uncapped
    rk.tier_by = RakeTierBy::kDealt;
    CHECK_NEAR(settle_pots(in, {}, rk).rake, 12.0, 1e-12);  // six dealt in: the 5+ tier
    in.saw_flop = true;                                     // (a flop seen by all six, for contrast)
    rk.tier_by = RakeTierBy::kSawFlop;
    CHECK_NEAR(settle_pots(in, {}, rk).rake, 12.0, 1e-12);
  }
}

// Random deals and stacks for 2..10 seats: the library (OMPEval ranks) against the chip-by-chip reference
// (brute-force ranks), exactly for chips and to 1e-9 for rake; plus the invariants.
TEST(poker_showdown_random_vs_reference) {
  const auto t0 = std::chrono::steady_clock::now();
  std::mt19937_64 rng(42);
  int bad = 0, trials = 0;
  for (int n = 2; n <= kMaxSeats; ++n) {
    for (int t = 0; t < 4000; ++t) {
      ++trials;
      PotInput in;
      in.num_seats = n;
      // Mostly "legal-looking" hands (a common bet level, short stacks all-in for less, folders at most the
      // level), some arbitrary ones (folded seats above every live seat, zero commitments).
      const bool arbitrary = t % 5 == 0;
      const Chips level = 1 + Chips(rng() % 400);
      for (int s = 0; s < n; ++s) {
        const bool folded = (rng() % 3) == 0;
        if (folded) in.folded |= SeatMask{1} << s;
        if (arbitrary) {
          in.committed[size_t(s)] = Chips(rng() % 300);
        } else if (folded) {
          in.committed[size_t(s)] = Chips(rng() % uint64_t(level + 1));
        } else {
          in.committed[size_t(s)] = (rng() % 3 == 0) ? 1 + Chips(rng() % uint64_t(level)) : level;
        }
        if (t % 4 == 0) in.dead[size_t(s)] = Chips(rng() % 6);
      }
      if (in.folded == (SeatMask{1} << n) - 1) in.folded &= ~(SeatMask{1} << (rng() % uint64_t(n)));
      in.saw_flop = rng() % 2;
      int live = 0;
      for (int s = 0; s < n; ++s) live += !((in.folded >> s) & 1);
      in.players_saw_flop = live + int(rng() % uint64_t(n - live + 1));
      in.odd_chip_unit = (t % 7 == 0) ? 5 : 1;
      RakeRule rk;
      if (t % 2) {
        rk.rate = double(rng() % 11) / 100.0;
        rk.cap = (rng() % 3 == 0) ? std::numeric_limits<double>::infinity() : double(rng() % 40);
        rk.no_flop_no_drop = rng() % 4 != 0;
        if (rng() % 3 == 0) {
          rk.num_tiers = 2;
          rk.tiers[0] = {3, double(rng() % 50)};
          rk.tiers[1] = {6, double(rng() % 80)};
          rk.tier_by = rng() % 2 ? RakeTierBy::kDealt : RakeTierBy::kSawFlop;
        }
      }
      // True card removal: one deck for every seat and the board.
      CardMask used = 0;
      const std::vector<Card> board = deal(rng, 5, used);
      const BoardEval be(board);
      std::vector<HandRank> ranks(static_cast<size_t>(n));
      std::vector<uint32_t> keys(static_cast<size_t>(n));
      for (int s = 0; s < n; ++s) {
        const std::vector<Card> hc = deal(rng, 2, used);
        ranks[size_t(s)] = be.rank(hc[0], hc[1]);
        std::vector<Card> seven = board;
        seven.insert(seven.end(), hc.begin(), hc.end());
        keys[size_t(s)] = brute_best(seven.data(), 7);
      }
      const Settlement got = settle_pots(in, ranks, rk);
      const RefResult want = reference_settle(in, keys, rk);
      Chips in_total = 0, out_total = 0;
      double net_sum = 0;
      for (int s = 0; s < n; ++s) {
        if (got.won[size_t(s)] != want.won[size_t(s)]) ++bad;
        if (std::fabs(got.rake_paid[size_t(s)] - want.rake_paid[size_t(s)]) > 1e-9) ++bad;
        in_total += in.committed[size_t(s)] + in.dead[size_t(s)];
        out_total += got.won[size_t(s)];
        net_sum += got.net[size_t(s)];
        if ((in.folded >> s) & 1) {
          if (got.won[size_t(s)] != 0) ++bad;  // a folded seat gets nothing back
        }
      }
      if (std::fabs(got.rake - want.rake) > 1e-9) ++bad;
      if (in_total != out_total) ++bad;                 // chips are conserved
      if (std::fabs(net_sum + got.rake) > 1e-9) ++bad;  // zero-sum up to the rake
      // Without rake, a live seat holding the best live hand never loses chips.
      if (got.rake == 0) {
        HandRank best = 0;
        for (int s = 0; s < n; ++s)
          if (!((in.folded >> s) & 1)) best = std::max(best, ranks[size_t(s)]);
        for (int s = 0; s < n; ++s)
          if (!((in.folded >> s) & 1) && ranks[size_t(s)] == best && live >= 2) {
            int ties = 0;
            for (int o = 0; o < n; ++o) ties += !((in.folded >> o) & 1) && ranks[size_t(o)] == best;
            if (ties == 1 && got.net[size_t(s)] < 0) ++bad;
          }
      }
    }
  }
  CHECK_EQ(bad, 0);
  std::printf("  [poker] settle vs reference: %d random terminals, 2-10 seats (%.2fs)\n", trials,
              seconds_since(t0));
}
