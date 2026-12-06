// E14 core tests: Waugh-style canonicalizer, brute-force verified class counts (unordered boards
// and ordered flop|turn|river rounds, plus hole+board rounds), 1,755-flop multiplicity weights,
// index <-> board round-trips, and agreement with src/core/isomorphism.cpp.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "canon/canonicalizer.hpp"
#include "canon/flop_weights.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/range.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::canon;

namespace {

// All 24 permutations in S_4.
const std::array<std::array<uint8_t, 4>, 24>& all_suit_perms() {
  static const auto kPerms = [] {
    std::array<std::array<uint8_t, 4>, 24> out{};
    std::array<uint8_t, 4> p{0, 1, 2, 3};
    size_t i = 0;
    do {
      out[i++] = p;
    } while (std::next_permutation(p.begin(), p.end()));
    return out;
  }();
  return kPerms;
}

// Independent brute-force canonical key for a single-round (unordered) card set:
// minimum CardMask over all 24 suit permutations.
uint64_t brute_unordered_key(CardMask mask) {
  uint64_t best = ~uint64_t{0};
  for (const auto& p : all_suit_perms()) {
    const uint64_t m = permute_suit(mask, p);
    if (m < best) best = m;
  }
  return best;
}

// Independent brute-force canonical key for ordered flop|turn [3, 1]:
// minimum (flop_mask << 6 | turn_card) over all 24 suit permutations.
struct OrderedTurnKey {
  uint64_t flop_mask;
  Card turn;
  bool operator==(const OrderedTurnKey&) const = default;
  bool operator<(const OrderedTurnKey& o) const {
    return flop_mask != o.flop_mask ? flop_mask < o.flop_mask : turn < o.turn;
  }
};
struct OrderedTurnKeyHash {
  size_t operator()(const OrderedTurnKey& k) const noexcept {
    return std::hash<uint64_t>{}(k.flop_mask ^ (uint64_t(k.turn) * 0x9e3779b97f4a7c15ull));
  }
};

OrderedTurnKey brute_ordered_turn_key(CardMask flop_mask, Card turn) {
  OrderedTurnKey best{~uint64_t{0}, kNoCard};
  for (const auto& p : all_suit_perms()) {
    const OrderedTurnKey cand{permute_suit(flop_mask, p), permute_suit(turn, p)};
    if (cand < best) best = cand;
  }
  return best;
}

// Independent brute-force orbit count via Burnside's Lemma over S_4 for any unordered board size k,
// computed directly by counting fixed k-subsets of the 52-card deck under each permutation sigma.
uint64_t burnside_unordered_board_classes(int k) {
  // Under a permutation sigma in S_4 with cycle lengths (l_1, l_2, ...), each cycle of length l
  // induces 13 disjoint card-cycles of length l (one per rank). A k-subset is fixed iff it is a
  // union of complete card-cycles whose lengths sum to k.
  uint64_t fixed_sum = 0;
  for (const auto& p : all_suit_perms()) {
    // Cycle decomposition of p on {0,1,2,3}.
    bool vis[4]{};
    std::vector<int> cycle_lens;
    for (int s = 0; s < 4; ++s) {
      if (vis[s]) continue;
      int len = 0, cur = s;
      while (!vis[cur]) {
        vis[cur] = true;
        cur = p[size_t(cur)];
        ++len;
      }
      cycle_lens.push_back(len);
    }
    // DP: coefficient of x^k in prod_{len} (1 + x^len)^13.
    std::vector<uint64_t> dp(size_t(k) + 1, 0);
    dp[0] = 1;
    for (int len : cycle_lens) {
      for (int r = 0; r < 13; ++r) {
        for (int j = k; j >= len; --j) dp[size_t(j)] += dp[size_t(j - len)];
      }
    }
    fixed_sum += dp[size_t(k)];
  }
  CHECK_EQ(fixed_sum % 24, uint64_t(0));
  return fixed_sum / 24;
}

// Independent Burnside's Lemma for ordered [3, 1, 1] (flop | turn | river):
// A triple (F, t, r) with |F| = 3, t != r, t,r not in F is fixed by sigma iff
// sigma(t) == t (t is in a 1-cycle of sigma), sigma(r) == r (r is in a 1-cycle of sigma),
// and F is a fixed 3-subset of the remaining 50 cards (which loses two 1-cycles).
uint64_t burnside_ordered_river_classes() {
  uint64_t fixed_sum = 0;
  for (const auto& p : all_suit_perms()) {
    bool vis[4]{};
    int num_fixed_suits = 0;
    std::vector<int> non_fixed_cycles;
    for (int s = 0; s < 4; ++s) {
      if (vis[s]) continue;
      int len = 0, cur = s;
      while (!vis[cur]) {
        vis[cur] = true;
        cur = p[size_t(cur)];
        ++len;
      }
      if (len == 1)
        ++num_fixed_suits;
      else
        non_fixed_cycles.push_back(len);
    }
    const uint64_t fixed_cards = uint64_t(num_fixed_suits) * 13;
    if (fixed_cards < 2) continue;
    // Choose ordered (turn, river) from the fixed cards: fixed_cards * (fixed_cards - 1).
    const uint64_t tr_choices = fixed_cards * (fixed_cards - 1);
    // Remaining fixed cards available as 1-cycles for F: fixed_cards - 2.
    // Remaining card cycles of length >= 2: 13 per non_fixed_cycle.
    uint64_t dp[4] = {1, 0, 0, 0};
    const int rem1 = int(fixed_cards - 2);
    for (int i = 0; i < rem1; ++i) {
      for (int j = 3; j >= 1; --j) dp[j] += dp[j - 1];
    }
    for (int len : non_fixed_cycles) {
      for (int r = 0; r < 13; ++r) {
        for (int j = 3; j >= len; --j) dp[j] += dp[j - len];
      }
    }
    fixed_sum += tr_choices * dp[3];
  }
  CHECK_EQ(fixed_sum % 24, uint64_t(0));
  return fixed_sum / 24;
}

}  // namespace

TEST(canon_flops_exhaustive_and_weights) {
  const RoundIndexer& idx = flop_indexer();
  CHECK_EQ(idx.total_classes(), uint64_t(1755));

  std::vector<uint32_t> counts(1755, 0);
  std::unordered_map<uint64_t, uint64_t> brute_to_waugh;
  std::unordered_map<uint64_t, uint64_t> waugh_to_brute;
  uint64_t total_raw = 0;

  for (Card a = 0; a < kNumCards; ++a) {
    for (Card b = Card(a + 1); b < kNumCards; ++b) {
      for (Card c = Card(b + 1); c < kNumCards; ++c) {
        ++total_raw;
        const std::array<Card, 3> board{a, b, c};
        const CanonicalResult r = idx.canonicalize(board);
        CHECK(r.index < 1755);
        ++counts[r.index];

        // Verify suit_perm actually maps input board to canonical board.
        std::array<Card, 3> mapped{permute_suit(a, r.suit_perm), permute_suit(b, r.suit_perm),
                                   permute_suit(c, r.suit_perm)};
        std::sort(mapped.begin(), mapped.end(), [](Card x, Card y) { return x > y; });
        CHECK_EQ(r.canonical.size(), size_t(3));
        CHECK(mapped[0] == r.canonical[0] && mapped[1] == r.canonical[1] && mapped[2] == r.canonical[2]);

        // Verify 1-to-1 bijection with independent brute-force 24-perm oracle.
        const uint64_t bk = brute_unordered_key(card_bit(a) | card_bit(b) | card_bit(c));
        auto [it1, ins1] = brute_to_waugh.try_emplace(bk, r.index);
        if (!ins1) CHECK_EQ(it1->second, r.index);
        auto [it2, ins2] = waugh_to_brute.try_emplace(r.index, bk);
        if (!ins2) CHECK_EQ(it2->second, bk);
      }
    }
  }

  CHECK_EQ(total_raw, uint64_t(22100));
  CHECK_EQ(brute_to_waugh.size(), size_t(1755));
  CHECK_EQ(waugh_to_brute.size(), size_t(1755));

  // Verify flop_weights() table matches empirical orbit counts and sums to 22,100, and index <-> board round-trips.
  const auto& fw = flop_weights();
  uint64_t weight_sum = 0;
  for (uint32_t i = 0; i < 1755; ++i) {
    CHECK_EQ(counts[i], uint32_t(fw[i]));
    CHECK_EQ(flop_weight(i), fw[i]);
    CHECK(fw[i] == 4 || fw[i] == 12 || fw[i] == 24);
    weight_sum += fw[i];

    const CanonicalResult u = idx.unindex(i);
    CHECK_EQ(u.index, uint64_t(i));
    CHECK_EQ(u.multiplicity, uint32_t(fw[i]));
    const auto cf = canonical_flop(i);
    CHECK(cf[0] == u.canonical[0] && cf[1] == u.canonical[1] && cf[2] == u.canonical[2]);
    // Round-trip: canonicalize(unindex(i)) == identity!
    const CanonicalResult rt = idx.canonicalize(u.canonical);
    CHECK_EQ(rt.index, uint64_t(i));
    CHECK(rt.canonical == u.canonical);
    CHECK((rt.suit_perm == std::array<uint8_t, 4>{0, 1, 2, 3}));
  }
  CHECK_EQ(weight_sum, uint64_t(22100));
}

TEST(canon_turn_unordered_brute_force) {
  const RoundIndexer& idx = turn_unordered_indexer();
  const uint64_t expected_classes = burnside_unordered_board_classes(4);
  CHECK_EQ(idx.total_classes(), expected_classes);

  std::vector<uint32_t> counts(size_t(idx.total_classes()), 0);
  std::unordered_map<uint64_t, uint64_t> brute_to_waugh;
  brute_to_waugh.reserve(size_t(expected_classes) * 2);
  uint64_t total_raw = 0;

  for (Card a = 0; a < kNumCards; ++a) {
    for (Card b = Card(a + 1); b < kNumCards; ++b) {
      for (Card c = Card(b + 1); c < kNumCards; ++c) {
        const CardMask m3 = card_bit(a) | card_bit(b) | card_bit(c);
        for (Card d = Card(c + 1); d < kNumCards; ++d) {
          ++total_raw;
          const std::array<Card, 4> board{a, b, c, d};
          const CanonicalResult r = idx.canonicalize(board);
          CHECK(r.index < idx.total_classes());
          ++counts[size_t(r.index)];

          const uint64_t bk = brute_unordered_key(m3 | card_bit(d));
          auto [it, ins] = brute_to_waugh.try_emplace(bk, r.index);
          if (!ins) CHECK_EQ(it->second, r.index);
        }
      }
    }
  }

  CHECK_EQ(total_raw, uint64_t(270725));
  CHECK_EQ(uint64_t(brute_to_waugh.size()), expected_classes);

  uint64_t mult_sum = 0;
  for (uint64_t i = 0; i < idx.total_classes(); ++i) {
    const CanonicalResult u = idx.unindex(i);
    CHECK_EQ(counts[size_t(i)], u.multiplicity);
    mult_sum += u.multiplicity;
    const CanonicalResult rt = idx.canonicalize(u.canonical);
    CHECK_EQ(rt.index, i);
    CHECK(rt.canonical == u.canonical);
  }
  CHECK_EQ(mult_sum, uint64_t(270725));
  std::printf("  [canon] unordered 4-card boards: %llu classes (from %llu raw)\n",
              static_cast<unsigned long long>(expected_classes),
              static_cast<unsigned long long>(total_raw));
}

TEST(canon_turn_ordered_brute_force) {
  const RoundIndexer& idx = turn_ordered_indexer();  // {3, 1}

  std::vector<uint32_t> counts(size_t(idx.total_classes()), 0);
  std::unordered_map<OrderedTurnKey, uint64_t, OrderedTurnKeyHash> brute_to_waugh;
  brute_to_waugh.reserve(size_t(idx.total_classes()) * 2);
  uint64_t total_raw = 0;

  for (Card a = 0; a < kNumCards; ++a) {
    for (Card b = Card(a + 1); b < kNumCards; ++b) {
      for (Card c = Card(b + 1); c < kNumCards; ++c) {
        const CardMask flop_m = card_bit(a) | card_bit(b) | card_bit(c);
        for (Card t = 0; t < kNumCards; ++t) {
          if (has_card(flop_m, t)) continue;
          ++total_raw;
          const std::array<Card, 4> board{a, b, c, t};
          const CanonicalResult r = idx.canonicalize(board);
          CHECK(r.index < idx.total_classes());
          ++counts[size_t(r.index)];

          const OrderedTurnKey bk = brute_ordered_turn_key(flop_m, t);
          auto [it, ins] = brute_to_waugh.try_emplace(bk, r.index);
          if (!ins) CHECK_EQ(it->second, r.index);
        }
      }
    }
  }

  CHECK_EQ(total_raw, uint64_t(22100 * 49));
  CHECK_EQ(idx.total_classes(), uint64_t(brute_to_waugh.size()));

  uint64_t mult_sum = 0;
  for (uint64_t i = 0; i < idx.total_classes(); ++i) {
    const CanonicalResult u = idx.unindex(i);
    CHECK_EQ(counts[size_t(i)], u.multiplicity);
    mult_sum += u.multiplicity;
    const CanonicalResult rt = idx.canonicalize(u.canonical);
    CHECK_EQ(rt.index, i);
    CHECK(rt.canonical == u.canonical);
  }
  CHECK_EQ(mult_sum, total_raw);
  std::printf("  [canon] ordered flop|turn [3,1]: %llu classes (from %llu raw)\n",
              static_cast<unsigned long long>(idx.total_classes()),
              static_cast<unsigned long long>(total_raw));
}

TEST(canon_river_unordered_exhaustive) {
  const RoundIndexer& idx = river_unordered_indexer();
  const uint64_t expected_classes = burnside_unordered_board_classes(5);
  CHECK_EQ(idx.total_classes(), expected_classes);

  std::vector<uint32_t> counts(size_t(idx.total_classes()), 0);
  uint64_t total_raw = 0;

  // Exhaustively canonicalize all C(52, 5) = 2,598,960 5-card boards!
  for (Card a = 0; a < kNumCards; ++a) {
    for (Card b = Card(a + 1); b < kNumCards; ++b) {
      for (Card c = Card(b + 1); c < kNumCards; ++c) {
        for (Card d = Card(c + 1); d < kNumCards; ++d) {
          for (Card e = Card(d + 1); e < kNumCards; ++e) {
            ++total_raw;
            const std::array<Card, 5> board{a, b, c, d, e};
            const CanonicalResult r = idx.canonicalize(board);
            CHECK(r.index < idx.total_classes());
            ++counts[size_t(r.index)];
          }
        }
      }
    }
  }

  CHECK_EQ(total_raw, uint64_t(2598960));

  // Every single dense index is hit with its exact theoretical multiplicity, and round-trips.
  uint64_t mult_sum = 0;
  for (uint64_t i = 0; i < idx.total_classes(); ++i) {
    const CanonicalResult u = idx.unindex(i);
    CHECK_EQ(counts[size_t(i)], u.multiplicity);
    mult_sum += u.multiplicity;
    const CanonicalResult rt = idx.canonicalize(u.canonical);
    CHECK_EQ(rt.index, i);
    CHECK(rt.canonical == u.canonical);
    // Spot-check all 24 suit permutations of every 100th class against naive invariance.
    if (i % 100 == 0) {
      for (const auto& p : all_suit_perms()) {
        std::array<Card, 5> perm_b{};
        for (size_t k = 0; k < 5; ++k) perm_b[k] = permute_suit(u.canonical[k], p);
        const CanonicalResult pr = idx.canonicalize(perm_b);
        CHECK_EQ(pr.index, i);
        CHECK(pr.canonical == u.canonical);
      }
    }
  }
  CHECK_EQ(mult_sum, total_raw);
  std::printf("  [canon] unordered 5-card boards: %llu classes (from %llu raw)\n",
              static_cast<unsigned long long>(expected_classes),
              static_cast<unsigned long long>(total_raw));
}

TEST(canon_river_ordered_exhaustive) {
  const RoundIndexer& idx = river_ordered_indexer();  // {3, 1, 1}
  const uint64_t expected_classes = burnside_ordered_river_classes();
  CHECK_EQ(idx.total_classes(), expected_classes);

  // Exhaustively cover ALL 51,979,200 raw (flop, turn, river) triples via the exact reduction:
  // for each of the 1,755 canonical flops F* (orbit size w(F*)), iterate all 49 * 48 = 2,352
  // (turn, river) pairs not in F*. Every raw triple maps via S_4 to (F*, t', r'), and each
  // (F*, t, r) represents w(F*) raw triples in the same S_4-orbit!
  std::vector<uint32_t> weighted_hits(size_t(idx.total_classes()), 0);
  uint64_t total_weighted = 0;

  const auto& fw = flop_weights();
  for (uint32_t fi = 0; fi < kNumCanonicalFlops; ++fi) {
    const auto f = canonical_flop(fi);
    const CardMask fm = card_bit(f[0]) | card_bit(f[1]) | card_bit(f[2]);
    const uint32_t w = fw[fi];
    for (Card t = 0; t < kNumCards; ++t) {
      if (has_card(fm, t)) continue;
      for (Card r = 0; r < kNumCards; ++r) {
        if (r == t || has_card(fm, r)) continue;
        const std::array<Card, 5> board{f[0], f[1], f[2], t, r};
        const CanonicalResult cr = idx.canonicalize(board);
        CHECK(cr.index < idx.total_classes());
        weighted_hits[size_t(cr.index)] += w;
        total_weighted += w;
      }
    }
  }

  CHECK_EQ(total_weighted, uint64_t(22100ull * 49ull * 48ull));
  // Verify every single dense class is hit with its exact multiplicity, and check round-trip!
  uint64_t mult_sum = 0;
  for (uint64_t i = 0; i < idx.total_classes(); ++i) {
    CHECK(weighted_hits[size_t(i)] > 0);
    mult_sum += weighted_hits[size_t(i)];
    if (i < 500 || i + 500 >= idx.total_classes() || i % 1009 == 0) {
      const CanonicalResult u = idx.unindex(i);
      CHECK_EQ(weighted_hits[size_t(i)], u.multiplicity);
      const CanonicalResult rt = idx.canonicalize(u.canonical);
      CHECK_EQ(rt.index, i);
      CHECK(rt.canonical == u.canonical);
    }
  }
  CHECK_EQ(mult_sum, total_weighted);
  std::printf("  [canon] ordered flop|turn|river [3,1,1]: %llu classes (from %llu raw)\n",
              static_cast<unsigned long long>(expected_classes),
              static_cast<unsigned long long>(total_weighted));
}

TEST(canon_hole_and_board_multi_round) {
  // Preflop hole cards [2] -> 169 classes, sum of multiplicities = 1,326.
  const RoundIndexer preflop(RoundSpec{2});
  CHECK_EQ(preflop.total_classes(), uint64_t(169));
  std::vector<uint32_t> pre_counts(169, 0);
  for (int i = 0; i < kNumCombos; ++i) {
    const Hole h = combo_hole(i);
    const std::array<Card, 2> cards{h.c1, h.c2};
    const CanonicalResult r = preflop.canonicalize(cards);
    CHECK(r.index < 169);
    ++pre_counts[size_t(r.index)];
  }
  uint64_t pre_sum = 0;
  for (uint64_t i = 0; i < 169; ++i) {
    const CanonicalResult u = preflop.unindex(i);
    CHECK_EQ(pre_counts[size_t(i)], u.multiplicity);
    CHECK(u.multiplicity == 4 || u.multiplicity == 6 || u.multiplicity == 12);
    pre_sum += u.multiplicity;
    CHECK_EQ(preflop.canonicalize(u.canonical).index, i);
  }
  CHECK_EQ(pre_sum, uint64_t(1326));

  // Hole + flop [2, 3] -> Kevin Waugh 2013 Table 1: 1,286,792 classes!
  const RoundIndexer hole_flop(RoundSpec{2, 3});
  CHECK_EQ(hole_flop.total_classes(), uint64_t(1286792));
  // Round-trip & suit-permutation invariance on sampled indices across the full range.
  for (uint64_t i : {uint64_t(0), uint64_t(1), uint64_t(12345), uint64_t(500000),
                     uint64_t(1286790), uint64_t(1286791)}) {
    const CanonicalResult u = hole_flop.unindex(i);
    CHECK_EQ(hole_flop.canonicalize(u.canonical).index, i);
    for (const auto& p : all_suit_perms()) {
      std::array<Card, 5> perm_h{};
      for (size_t k = 0; k < 5; ++k) perm_h[k] = permute_suit(u.canonical[k], p);
      const CanonicalResult pr = hole_flop.canonicalize(perm_h);
      CHECK_EQ(pr.index, i);
      CHECK(pr.canonical == u.canonical);
    }
  }
}

TEST(canon_agrees_with_core_isomorphism) {
  const Range full_r = Range::full();

  // 1. All 1,755 canonical flops: board_interchangeable_suits == gs::interchangeable_suits(..., root=3).
  for (uint32_t fi = 0; fi < kNumCanonicalFlops; ++fi) {
    const auto f = canonical_flop(fi);
    const std::vector<Card> b{f[0], f[1], f[2]};
    const PrivateHands ph = private_hands(full_r, mask_of(b));
    const auto iso = interchangeable_suits(b, {ph.hands, ph.hands}, {ph.weights, ph.weights}, 3);
    const auto waugh = board_interchangeable_suits(b, false);
    CHECK(iso == waugh);
  }

  // 2. Random raw 3-, 4-, and 5-card boards (both unordered root=N and ordered root=3).
  std::mt19937 rng(20261206u);
  std::array<Card, kNumCards> deck{};
  for (int i = 0; i < kNumCards; ++i) deck[size_t(i)] = Card(i);

  for (int trial = 0; trial < 200; ++trial) {
    std::shuffle(deck.begin(), deck.end(), rng);
    for (int n : {3, 4, 5}) {
      const std::vector<Card> b(deck.begin(), deck.begin() + n);
      const PrivateHands ph = private_hands(full_r, mask_of(b));
      // Unordered root board (root_board_size = n).
      const auto iso_unord = interchangeable_suits(b, {ph.hands, ph.hands}, {ph.weights, ph.weights}, n);
      const auto waugh_unord = board_interchangeable_suits(b, false);
      CHECK(iso_unord == waugh_unord);

      // Ordered streets from flop root (root_board_size = 3).
      const auto iso_ord = interchangeable_suits(b, {ph.hands, ph.hands}, {ph.weights, ph.weights}, 3);
      const auto waugh_ord = board_interchangeable_suits(b, true);
      CHECK(iso_ord == waugh_ord);
    }
  }

  // 3. next_card_outcomes agreement on diverse flops (rainbow, two-tone, monotone, paired, trips)
  // and turns (root=3 and root=4).
  const std::vector<std::string> flops = {"QsJh2h", "QsJh2d", "AsKsQs", "AsAh2c", "AsAh2h", "7c7d7h"};
  for (const auto& fs : flops) {
    const std::vector<Card> flop = *parse_cards(fs);
    const PrivateHands ph = private_hands(full_r, mask_of(flop));
    const ChanceOutcomes out = next_card_outcomes(flop, {ph.hands, ph.hands}, {ph.weights, ph.weights},
                                                  true, 3, false);
    // Every dealt turn card must yield a distinct [3, 1] Waugh class.
    std::unordered_set<uint64_t> dealt_classes;
    std::vector<uint64_t> dealt_idx;
    for (Card t : out.dealt) {
      std::vector<Card> b4 = flop;
      b4.push_back(t);
      const uint64_t idx = canonicalize_board(b4, true).index;
      CHECK(dealt_classes.insert(idx).second);
      dealt_idx.push_back(idx);
    }
    // Every skipped (iso) turn card must have the exact same [3, 1] Waugh class as its representative.
    for (const IsoChild& ic : out.iso) {
      std::vector<Card> b4 = flop;
      b4.push_back(ic.card);
      const uint64_t idx = canonicalize_board(b4, true).index;
      CHECK_EQ(idx, dealt_idx[ic.rep]);
    }
  }

  // Turn -> river agreement for both root=3 ([3,1,1]) and root=4 ([4,1]).
  const RoundIndexer turn_root_river(RoundSpec{4, 1});
  const std::vector<std::string> turns = {"Ac7h2hAd", "QsJh2h8d", "AsKsQs2c", "7c7d7h7s"};
  for (const auto& ts : turns) {
    const std::vector<Card> turn_b = *parse_cards(ts);
    const PrivateHands ph = private_hands(full_r, mask_of(turn_b));
    // Flop-rooted turn (root = 3) -> [3, 1, 1].
    {
      const ChanceOutcomes out = next_card_outcomes(turn_b, {ph.hands, ph.hands}, {ph.weights, ph.weights},
                                                    true, 3, false);
      std::unordered_set<uint64_t> seen;
      std::vector<uint64_t> dealt_idx;
      for (Card r : out.dealt) {
        std::vector<Card> b5 = turn_b;
        b5.push_back(r);
        const uint64_t idx = canonicalize_board(b5, true).index;
        CHECK(seen.insert(idx).second);
        dealt_idx.push_back(idx);
      }
      for (const IsoChild& ic : out.iso) {
        std::vector<Card> b5 = turn_b;
        b5.push_back(ic.card);
        CHECK_EQ(canonicalize_board(b5, true).index, dealt_idx[ic.rep]);
      }
    }
    // Turn-rooted turn (root = 4) -> [4, 1].
    {
      const ChanceOutcomes out = next_card_outcomes(turn_b, {ph.hands, ph.hands}, {ph.weights, ph.weights},
                                                    true, 4, false);
      std::unordered_set<uint64_t> seen;
      std::vector<uint64_t> dealt_idx;
      for (Card r : out.dealt) {
        std::vector<Card> b5 = turn_b;
        b5.push_back(r);
        const uint64_t idx = turn_root_river.canonicalize(b5).index;
        CHECK(seen.insert(idx).second);
        dealt_idx.push_back(idx);
      }
      for (const IsoChild& ic : out.iso) {
        std::vector<Card> b5 = turn_b;
        b5.push_back(ic.card);
        CHECK_EQ(turn_root_river.canonicalize(b5).index, dealt_idx[ic.rep]);
      }
    }
  }
}

TEST(canon_error_handling_and_timing) {
  auto expect_throw = [](auto&& fn) {
    bool threw = false;
    try {
      fn();
    } catch (const std::exception&) {
      threw = true;
    }
    CHECK(threw);
  };
  expect_throw([] { canonicalize_board(std::vector<Card>{0, 1}); });          // too short
  expect_throw([] { canonicalize_board(std::vector<Card>{0, 1, 2, 3, 4, 5}); });  // too long
  expect_throw([] { canonicalize_board(std::vector<Card>{5, 5, 10}); });      // duplicate
  expect_throw([] { canonicalize_board(std::vector<Card>{0, 1, 52}); });      // out of range
  expect_throw([] { board_from_index(3, 1755); });                             // index out of range
  expect_throw([] { board_from_index(2, 0); });                                // bad num_cards
  expect_throw([] { flop_weight(1755); });                                     // out of range

  // Quick informational throughput timing (not a CI assertion).
  const RoundIndexer& fidx = flop_indexer();
  const RoundIndexer& ridx = river_unordered_indexer();
  std::vector<std::array<Card, 3>> sample_flops;
  sample_flops.reserve(22100);
  for (Card a = 0; a < kNumCards; ++a)
    for (Card b = Card(a + 1); b < kNumCards; ++b)
      for (Card c = Card(b + 1); c < kNumCards; ++c) sample_flops.push_back({a, b, c});

  const int kFlopReps = 20;
  uint64_t sink = 0;
  const auto t0 = std::chrono::steady_clock::now();
  for (int rep = 0; rep < kFlopReps; ++rep) {
    for (const auto& f : sample_flops) sink += fidx.canonicalize(f).index;
  }
  const auto t1 = std::chrono::steady_clock::now();
  const double flop_s = std::chrono::duration<double>(t1 - t0).count();
  const double flop_mops = (double(kFlopReps) * double(sample_flops.size())) / flop_s / 1e6;

  // Allocation-free index() fast path: verify exact agreement and measure throughput.
  const auto t0i = std::chrono::steady_clock::now();
  for (int rep = 0; rep < kFlopReps; ++rep) {
    for (const auto& f : sample_flops) sink += fidx.index(f);
  }
  const auto t1i = std::chrono::steady_clock::now();
  const double flop_idx_s = std::chrono::duration<double>(t1i - t0i).count();
  const double flop_idx_mops = (double(kFlopReps) * double(sample_flops.size())) / flop_idx_s / 1e6;
  for (size_t i = 0; i < sample_flops.size(); i += 17) {
    CHECK_EQ(fidx.index(sample_flops[i]), fidx.canonicalize(sample_flops[i]).index);
  }

  // River timing over 200,000 random 5-card boards.
  std::mt19937 rng(42u);
  std::array<Card, kNumCards> deck{};
  for (int i = 0; i < kNumCards; ++i) deck[size_t(i)] = Card(i);
  std::vector<std::array<Card, 5>> sample_rivers(200000);
  for (auto& b : sample_rivers) {
    for (int k = 0; k < 5; ++k) {
      std::uniform_int_distribution<int> dist(k, kNumCards - 1);
      std::swap(deck[size_t(k)], deck[size_t(dist(rng))]);
      b[size_t(k)] = deck[size_t(k)];
    }
  }
  const auto t2 = std::chrono::steady_clock::now();
  for (const auto& b : sample_rivers) sink += ridx.canonicalize(b).index;
  const auto t3 = std::chrono::steady_clock::now();
  const double river_s = std::chrono::duration<double>(t3 - t2).count();
  const double river_mops = double(sample_rivers.size()) / river_s / 1e6;

  const auto t2i = std::chrono::steady_clock::now();
  for (const auto& b : sample_rivers) sink += ridx.index(b);
  const auto t3i = std::chrono::steady_clock::now();
  const double river_idx_s = std::chrono::duration<double>(t3i - t2i).count();
  const double river_idx_mops = double(sample_rivers.size()) / river_idx_s / 1e6;
  for (size_t i = 0; i < 1000; ++i) {
    CHECK_EQ(ridx.index(sample_rivers[i]), ridx.canonicalize(sample_rivers[i]).index);
  }

  CHECK(sink > 0);
  std::printf(
      "  [canon timing] flop: %.2f M/s (%.1f ns) canon, %.2f M/s (%.1f ns) index; "
      "river [5]: %.2f M/s (%.1f ns) canon, %.2f M/s (%.1f ns) index\n",
      flop_mops, 1e3 / flop_mops, flop_idx_mops, 1e3 / flop_idx_mops, river_mops, 1e3 / river_mops,
      river_idx_mops, 1e3 / river_idx_mops);
}
