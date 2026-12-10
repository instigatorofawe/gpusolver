// Named, versioned orderings of the PLO preflop classes, the data behind top-% range terms (gs_poker; PLO package
// PL2, docs/design/plo.md §4.3, docs/design/pl2.md §3).
//
// A ranking orders the suit-isomorphism classes of K-card hands (plo.md §3.6: the RoundIndexer({K}) dense index,
// 16,432 classes for PLO4), best first. `15%` in a range means the first classes of the variant's default ranking
// whose hands add up to at most 15% of all hands (whole classes only, as the published syntax family does), and
// `5%-15%` the classes in the top 15% that are not in the top 5%.
//
// Rankings are compiled into the library from generated data (src/core/plo_ranking_data.cpp, written by
// `plo_equity_bench --ranking`), so a name always means the same order; a new order gets a new name
// (`plo4_eq_v2`), because ranking names enter spot keys through the range text.
//
// Thread-safe: the tables are built once (function-local statics).
#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "gpusolver/hand_space.hpp"

namespace gs {

struct PloRanking {
  std::string_view name;          // "plo4_eq_v1"
  int cards = 4;                  // K
  std::string_view description;   // one line: what orders the classes
  std::span<const uint16_t> order;  // preflop class ids, best first (a permutation of all classes)
  uint64_t samples_per_class = 0;   // Monte Carlo deals per class (0 = exact)
  uint64_t seed = 0;
};

// The rankings this build has (those whose generated data is present).
std::span<const PloRanking> plo_rankings();
// By exact name; nullptr if the build does not have it.
const PloRanking* find_plo_ranking(std::string_view name);
// The ranking a bare `15%` uses for K-card hands: plo4_eq_v1 for K = 4; nullptr for other K (no ranking yet).
const PloRanking* default_plo_ranking(int cards);

// Preflop class of a K-card hand (K = 2..6): the dense index of RoundIndexer({K}) (plo.md §3.6). The indexer of
// each K is built on first use (K = 6 takes the longest).
uint32_t preflop_class(const HoleCards& h);
// Number of preflop classes of K-card hands (16,432 for K = 4) and the hands in each class (orbit sizes, summing
// to C(52, K)), K = 2..5 (K = 6 would enumerate 20.4M hands; not needed by any ranking).
uint32_t preflop_class_count(int cards);
std::span<const uint32_t> preflop_class_sizes(int cards);

// Membership (1 / 0 per class id) of the classes ranked in the top hi_pct but not in the top lo_pct (0 <= lo_pct
// <= hi_pct <= 100). Top p%: whole classes, best first, while the running hand count stays at or below
// p / 100 x C(52, K).
std::vector<uint8_t> plo_ranking_band(const PloRanking& r, double lo_pct, double hi_pct);

}  // namespace gs
