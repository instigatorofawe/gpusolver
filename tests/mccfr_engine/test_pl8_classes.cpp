// PL8 G1 (docs/design/pl8.md §5): the preflop classes of the variant game. The counts come from Burnside's lemma over
// the 24 suit permutations (a fixed-point polynomial, no indexer), and the class function is checked against brute-
// force orbits (the smallest colex id over the 24 permuted hands): constant on every orbit, one class per orbit,
// orbit sizes summing to C(52, K), the lookup table equal to the Waugh indexer on every hand.
#include <algorithm>
#include <array>
#include <cstdint>
#include <numeric>
#include <unordered_map>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/plo_ranking.hpp"
#include "mccfr_engine/game_variant.hpp"
#include "test_framework.hpp"

using gs::Card;
using gs::HoleCards;
using gs::Variant;
namespace v = gs::mccfr::variant;

namespace {

std::vector<std::array<uint8_t, 4>> suit_perms() {
  std::array<uint8_t, 4> p{0, 1, 2, 3};
  std::vector<std::array<uint8_t, 4>> out;
  do out.push_back(p);
  while (std::next_permutation(p.begin(), p.end()));
  return out;
}

// Burnside: orbits of K-subsets of the 52 cards under S4 acting on suits = (1 / 24) sum over g of the K-subsets fixed
// by g; a subset is fixed iff it is a union of g's cycles on the cards, and each of the 13 ranks contributes g's suit
// cycles, so fix(g) = [x^K] prod over suit cycles c of (1 + x^len(c))^13.
uint64_t burnside(int k) {
  uint64_t sum = 0;
  for (const auto& p : suit_perms()) {
    std::array<bool, 4> seen{};
    std::vector<uint64_t> poly(size_t(k) + 1, 0);
    poly[0] = 1;
    for (int s = 0; s < 4; ++s) {
      if (seen[size_t(s)]) continue;
      int len = 0;
      for (int x = s; !seen[size_t(x)]; x = p[size_t(x)]) {
        seen[size_t(x)] = true;
        ++len;
      }
      for (int r = 0; r < 13; ++r)  // multiply by (1 + x^len)
        for (int d = k; d >= len; --d) poly[size_t(d)] += poly[size_t(d - len)];
    }
    sum += poly[size_t(k)];
  }
  return sum / 24;
}

HoleCards permuted(const HoleCards& h, const std::array<uint8_t, 4>& p) {
  HoleCards o = h;
  for (int i = 0; i < h.k; ++i) o.c[size_t(i)] = gs::permute_suit(h.c[size_t(i)], p);
  std::sort(o.c.begin(), o.c.begin() + h.k);
  return o;
}

// The brute-force check of one K over every hand (see the header comment).
void check_orbits(Variant var) {
  const int k = gs::hole_cards(var);
  const v::PreflopClasses& pc = v::preflop_classes(var);
  const gs::RoundIndexer ix(gs::RoundSpec{uint8_t(k)});
  const auto perms = suit_perms();
  const gs::HandSpace space(k);
  std::vector<uint32_t> rep_class(space.size(), UINT32_MAX);  // per orbit representative id: its class
  std::vector<uint32_t> class_rep(pc.count(), UINT32_MAX);    // per class: the representative that has it
  std::vector<uint64_t> class_size(pc.count(), 0);
  uint64_t orbits = 0, bad_const = 0, bad_inject = 0, bad_table = 0;
  space.for_each_live(0, [&](gs::HandIndex id, const HoleCards& h) {
    gs::HandIndex rep = id;
    for (const auto& p : perms) rep = std::min(rep, gs::colex_index(permuted(h, p)));
    const uint32_t c = pc.of(h);
    if (c != uint32_t(ix.index(h.cards())) || c != pc.of_id(id)) ++bad_table;
    ++class_size[c];
    if (rep == id) {
      ++orbits;
      rep_class[id] = c;
      if (class_rep[c] != UINT32_MAX) ++bad_inject;  // two orbits with one class
      class_rep[c] = id;
    }
  });
  space.for_each_live(0, [&](gs::HandIndex id, const HoleCards& h) {
    gs::HandIndex rep = id;
    for (const auto& p : perms) rep = std::min(rep, gs::colex_index(permuted(h, p)));
    if (rep_class[rep] != pc.of_id(id)) ++bad_const;
  });
  CHECK_EQ(orbits, uint64_t(pc.count()));
  CHECK_EQ(orbits, burnside(k));
  CHECK_EQ(bad_const, uint64_t(0));
  CHECK_EQ(bad_inject, uint64_t(0));
  CHECK_EQ(bad_table, uint64_t(0));
  CHECK_EQ(std::accumulate(class_size.begin(), class_size.end(), uint64_t(0)), uint64_t(space.size()));
  uint64_t bad_size = 0;
  for (uint32_t c = 0; c < pc.count(); ++c) bad_size += class_size[c] != pc.members(c);
  CHECK_EQ(bad_size, uint64_t(0));
}

}  // namespace

TEST(pl8_classes_burnside_counts) {
  CHECK_EQ(burnside(2), uint64_t(169));
  CHECK_EQ(burnside(4), uint64_t(16432));
  CHECK_EQ(burnside(5), uint64_t(134459));
  CHECK_EQ(burnside(6), uint64_t(962988));
  for (Variant var : {Variant::kNlhe, Variant::kPlo4, Variant::kPlo5, Variant::kPlo6}) {
    CHECK_EQ(uint64_t(v::preflop_class_count(var)), burnside(gs::hole_cards(var)));
    CHECK_EQ(v::GameVariant::of(var).preflop_classes, v::preflop_class_count(var));
  }
  // Hold'em: the 13x13 grid numbering (the NLHE game's), the same partition.
  const v::PreflopClasses& h = v::preflop_classes(Variant::kNlhe);
  for (int c = 0; c < gs::kNumCombos; ++c) {
    CHECK_EQ(h.of_id(uint32_t(c)), uint32_t(gs::hand_class_of_combo(c)));
    CHECK_EQ(h.of(h.hand_of_id(uint32_t(c))), uint32_t(gs::hand_class_of_combo(c)));
  }
}

TEST(pl8_classes_plo4_orbits) { check_orbits(Variant::kPlo4); }

TEST(pl8_classes_plo5_orbits) { check_orbits(Variant::kPlo5); }

// PLO6 has no table: spot checks that the indexer path agrees with plo_ranking's class function and is suit invariant.
TEST(pl8_classes_plo6_spot_checks) {
  const v::PreflopClasses& pc = v::preflop_classes(Variant::kPlo6);
  CHECK(!pc.tabled());
  const auto perms = suit_perms();
  uint64_t x = 12345;
  for (int t = 0; t < 2000; ++t) {
    x = x * 6364136223846793005ull + 1442695040888963407ull;
    const HoleCards h = gs::colex_hand(uint32_t((x >> 20) % gs::binom52(52, 6)), 6);
    const uint32_t c = pc.of(h);
    CHECK(c < pc.count());
    CHECK_EQ(c, gs::preflop_class(h));
    CHECK_EQ(pc.of(permuted(h, perms[size_t(t % 24)])), c);
  }
  // Examples: the class of AsAhKsKh is its double-suited orbit (6 hands), of AsKsQsJs the monotone one (4).
  const v::PreflopClasses& p4 = v::preflop_classes(Variant::kPlo4);
  CHECK_EQ(p4.members(p4.of(*gs::parse_hole_cards("AsAhKsKh"))), uint32_t(6));
  CHECK_EQ(p4.members(p4.of(*gs::parse_hole_cards("AsKsQsJs"))), uint32_t(4));
  CHECK_EQ(p4.members(p4.of(*gs::parse_hole_cards("7c2d3h8s"))), uint32_t(24));
}
