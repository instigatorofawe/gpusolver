// Generators of the exact equity tables (gs_equity; docs/design/mc2t.md §3).
//
// Both generators are board-major: they enumerate the 134,459 canonical river boards (suit isomorphism,
// RoundIndexer {5}) with their orbit sizes as weights (sum C(52,5)), rank the 1,081 live combos of each board
// once, and accumulate exact integer counts (in f64, below 2^53, so the sums are exact and independent of
// thread count and order).
//
//  * Heads-up sweep: per board, every live combo against every other (pairwise comparison of ranks), then a
//    symmetrization over the 24 suit permutations turns the canonical-board sums into the sums over all
//    boards. Gives the combo table and, by summing combos into classes, the class table.
//  * Three-way generator: per board and per live combo i (class a, rank r), the per-class counts of combos
//    below / equal to r that are disjoint from i, and the inclusion-exclusion over shared cards
//        #{(beta in b, gamma in c) disjoint} = N_b N_c - sum_x N_{b,x} N_{c,x} + [b = c] N_b
//    (N_{b,x}: those holding card x) with tie-aware weights, accumulated into
//        S12[a][b][c] = sum 12 x (pot share of i)   (3-way ties count 1/3, 2-way 1/2; 12 makes them integers)
//        H2[a][b][c]  = sum 2 x (heads-up points of i against beta), gamma dead.
//    The shares and E2 tables are these sums divided by 12 (2) x deals x C(46,5).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/equity/tables.hpp"

namespace gs::equity {

struct GenerateStats {
  double seconds = 0;         // wall time, board loop to finished tables (checks included)
  double board_seconds = 0;   // of which the board loop
  uint64_t boards = 0;        // canonical boards processed
  uint64_t board_weight = 0;  // sum of orbit sizes (C(52,5) for a full run)
  int threads = 0;
  // Exact integer identities checked on the raw sums before division (empty = all hold); see
  // check_threeway_tables for the checks that also run on loaded files.
  std::vector<std::string> failures;
};

using ProgressFn = std::function<void(uint64_t boards_done, uint64_t boards_total)>;

struct HuTables {
  HuClassTable cls;
  HuComboTable combo;
  GenerateStats stats;
};
// Heads-up sweep over every canonical board. `pool` may be nullptr (a temporary pool on all cores).
HuTables generate_hu(ThreadPool* pool, const ProgressFn& progress = {});

struct ThreewayTables {
  ThreewayTable shares;
  DeadClassTable dead;
  GenerateStats stats;
};
// Three-way generator. `board_limit` > 0 stops after that many canonical boards (timing extrapolation only:
// the tables are then partial and fail the consistency checks).
ThreewayTables generate_threeway(ThreadPool* pool, const ProgressFn& progress = {}, uint64_t board_limit = 0);

class ThreewayAccumulator;
// The board loop of generate_threeway alone: canonical boards [0, board_limit) (all if 0) with their orbit
// sizes as weights, one accumulator per worker, merged (stats: boards, board_weight, threads,
// board_seconds). generate_threeway divides these raw sums into the tables; exposed for tests.
struct ThreewaySums {
  std::unique_ptr<ThreewayAccumulator> acc;
  GenerateStats stats;
};
ThreewaySums accumulate_threeway(ThreadPool* pool, const ProgressFn& progress = {}, uint64_t board_limit = 0);

// The per-board three-way kernel, exposed for tests (and the generator's own building block): accumulates
// the contribution of one 5-card board with an integer weight into dense S12 / H2 tensors.
class ThreewayAccumulator {
 public:
  ThreewayAccumulator();
  void clear();
  // `weight` must be an integer in [1, kMaxPendingWeight] (an orbit size is at most 24); anything else throws
  // std::invalid_argument, since the f32 working sums are exact only under that bound (below).
  void add_board(std::span<const Card> board, double weight);
  // S12[a][b][c] (symmetric in b, c) and H2[a][b][c] for b >= a (rows b < a are not accumulated: E2 is
  // stored for i < j, and H2[b][a][c] = 2 deals C(46,5) - H2[a][b][c]), as defined above.
  double s12(int a, int b, int c) const;
  double h2(int a, int b, int c) const;
  // this += other (exact).
  void merge(const ThreewayAccumulator& other);
  // Moves the f32 working sums into the f64 totals (add_board does it before the pending weight would pass
  // kMaxPendingWeight).
  void flush();

  // One unit of board weight adds at most 12 combos x (3 x 24 x 24 + 2 x 12^2) = 24,192 to an S12 entry and
  // less to H2, so a pending weight of 384 (16 boards of orbit size 24) keeps every working sum at most
  // 9,289,728 < 2^24, where f32 holds every integer exactly. The flush depends on the accumulated weight,
  // not on the number of calls, so no caller can break the bound.
  static constexpr uint32_t kMaxPendingWeight = 384;
  static_assert(uint64_t(kMaxPendingWeight) * 12 * (3 * 24 * 24 + 2 * 12 * 12) < (uint64_t(1) << 24));

  static constexpr size_t kS12Slab = size_t(kClassPairs);         // packed b <= c
  static constexpr size_t kH2Slab = size_t(kClasses) * kClasses;  // full b, c
  const std::vector<double>& s12_data() const { return s12_; }
  const std::vector<double>& h2_data() const { return h2_; }

 private:
  std::vector<double> s12_;  // [a * kS12Slab + pair_index(b, c)], b <= c
  std::vector<double> h2_;   // [a * kH2Slab + b * 169 + c], b >= a
  std::vector<float> s12f_;  // working sums since the last flush, same layouts
  std::vector<float> h2f_;
  uint32_t pending_weight_ = 0;  // board weight since the last flush
};

// Consistency checks of finished tables (exact integer identities, then f64 ones); each returns a list of
// failures (empty = pass), at most `max_report` lines.
std::vector<std::string> check_hu_tables(const HuClassTable& cls, const HuComboTable& combo,
                                         size_t max_report = 20);
// `lote_max_dev`, if given, receives the largest |sum_k n E2[i,j|k] / sum_k n - E_HU(i, j)| in f64.
std::vector<std::string> check_threeway_tables(const ThreewayTable& t, const DeadClassTable& d,
                                               const HuClassTable& hu, size_t max_report = 20,
                                               double* lote_max_dev = nullptr);

}  // namespace gs::equity
