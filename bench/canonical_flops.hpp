// The 1,755 canonical flops (suit-isomorphism classes) in the fixed shuffled order of the multi-flop benches
// (pcs_multiflop, MC15b; t0_ladder, MC11b): the first K of this list are "K canonical flops".
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

#include "gpusolver/cards.hpp"

namespace gs::bench {

inline uint64_t flop_splitmix64(uint64_t& s) {
  uint64_t x = (s += 0x9E3779B97F4A7C15ull);
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

struct FlopClass {
  std::array<Card, 3> cards;  // the class's smallest member (cards ascending)
  int multiplicity = 0;       // flops in the class
};

// The 1,755 suit-isomorphism classes, each as its smallest member (ascending card triple, lexicographic), in
// that order, then shuffled (Fisher-Yates, splitmix64 key 1755). Card = 4 * rank + suit
// (gpusolver/cards.hpp).
inline std::vector<FlopClass> canonical_flops() {
  static const int perms[24][4] = {{0, 1, 2, 3}, {0, 1, 3, 2}, {0, 2, 1, 3}, {0, 2, 3, 1}, {0, 3, 1, 2},
                                   {0, 3, 2, 1}, {1, 0, 2, 3}, {1, 0, 3, 2}, {1, 2, 0, 3}, {1, 2, 3, 0},
                                   {1, 3, 0, 2}, {1, 3, 2, 0}, {2, 0, 1, 3}, {2, 0, 3, 1}, {2, 1, 0, 3},
                                   {2, 1, 3, 0}, {2, 3, 0, 1}, {2, 3, 1, 0}, {3, 0, 1, 2}, {3, 0, 2, 1},
                                   {3, 1, 0, 2}, {3, 1, 2, 0}, {3, 2, 0, 1}, {3, 2, 1, 0}};
  std::vector<std::array<int, 3>> canon;
  canon.reserve(22100);
  std::vector<int> count;
  std::vector<std::array<int, 3>> reps;
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b)
      for (int c = b + 1; c < 52; ++c) {
        std::array<int, 3> best{99, 99, 99};
        for (const auto& p : perms) {
          std::array<int, 3> t{};
          const int x[3] = {a, b, c};
          for (int i = 0; i < 3; ++i) t[size_t(i)] = (x[i] / 4) * 4 + p[x[i] % 4];
          std::sort(t.begin(), t.end());
          if (t < best) best = t;
        }
        canon.push_back(best);
      }
  std::sort(canon.begin(), canon.end());
  std::vector<FlopClass> out;
  for (size_t i = 0; i < canon.size();) {
    size_t j = i;
    while (j < canon.size() && canon[j] == canon[i]) ++j;
    FlopClass f;
    for (int k = 0; k < 3; ++k) f.cards[size_t(k)] = Card(canon[i][size_t(k)]);
    f.multiplicity = int(j - i);
    out.push_back(f);
    i = j;
  }
  if (out.size() != 1755) throw std::logic_error("canonical flops: expected 1755 classes");
  uint64_t key = 1755;
  for (size_t i = out.size() - 1; i > 0; --i) std::swap(out[i], out[flop_splitmix64(key) % (i + 1)]);
  return out;
}


}  // namespace gs::bench
