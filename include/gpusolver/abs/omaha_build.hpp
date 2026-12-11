// The offline Omaha abstraction pipeline (gs_abs; PLO package PL9, docs/design/pl9.md §3-§4, §7):
//   river, turn, flop: features of every merged class of every covered board (omaha_features.hpp), cells,
//   budgets per cell by mass, k-means per cell; board-local flop buckets (one clustering per canonical flop),
//   global turn and river buckets (fit on a seeded board sample, then every board assigned to the nearest
//   centre of its cell). Output: an OmahaAbstraction, bitwise identical for every thread count and machine.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "gpusolver/abs/kmeans.hpp"
#include "gpusolver/abs/omaha_abstraction.hpp"
#include "gpusolver/cards.hpp"

namespace gs {
class ThreadPool;
}

namespace gs::cardabs {

struct OmahaBuildConfig {
  std::string preset = "custom";
  int hole_cards = 4;  // 4, or 5 with reduced coverage only (`flops` or `boards`); 6 is refused
  uint32_t flop_buckets = 64;    // per canonical flop (board-local)
  uint32_t turn_buckets = 2000;  // global
  uint32_t river_buckets = 2000; // global
  uint32_t max_iters = 100;      // Lloyd updates per k-means at most
  uint64_t seed = 20261211;
  uint64_t init_sample = uint64_t(1) << 18;  // k-means++ sample per k-means
  // Global streets: the fit sample holds at least fit_per_bucket x B classes (whole boards), or every board.
  uint32_t fit_per_bucket = 4096;
  uint32_t flop_runouts = 0;  // 0 = all 1,176 turn-river pairs per flop; R = a seeded sample of R
  // Coverage. Default: every board class of every street. `flops` (canonical or raw flop cards): their flop
  // classes and every turn and river class reachable from them (pl9.md §7.1). `boards[street]` non-empty: that
  // street covers exactly these board classes (tests). `flops` and `boards` are exclusive.
  std::vector<std::array<Card, 3>> flops;
  std::array<std::vector<uint64_t>, 3> boards;
  std::array<uint32_t, 3> check_samples{1, 4, 16};  // brute-force feature checks: flop, turn, river hands
  std::string provenance_json;
};

// "plo4-v1" (flop 64 board-local, turn / river 2,000, all runouts), "plo4-bringup" (32 / 500 / 500, 128 flop
// runouts, 50 Lloyd updates), "plo4-flop" (v1 settings; coverage from --flops). std::invalid_argument otherwise.
OmahaBuildConfig omaha_preset_config(const std::string& name);

// Board classes per street (ascending) reachable from the given flops: flop + 0 / 1 / 2 cards.
std::array<std::vector<uint64_t>, 3> omaha_flop_closure(std::span<const std::array<Card, 3>> flops);

struct OmahaStreetReport {
  double seconds_features = 0, seconds_kmeans = 0, seconds_assign = 0;
  uint64_t boards = 0, classes = 0, fit_boards = 0, fit_classes = 0;
  uint32_t buckets_used = 0;
};
struct OmahaBuildReport {
  double seconds_total = 0, seconds_checks = 0;
  std::array<OmahaStreetReport, 3> streets{};  // flop, turn, river
  uint64_t peak_rss_bytes = 0;
  int threads = 1;
};

using OmahaBuildLog = std::function<void(const std::string&)>;

// std::invalid_argument for hole cards other than 4 and 5, for PLO5 without reduced coverage (a full-size PLO5
// build is about 54 core-hours of features and 14 GB of tables, pl9.md §1), and for invalid buckets or boards.

OmahaAbstraction build_omaha_abstraction(const OmahaBuildConfig& cfg, ThreadPool* pool,
                                         const OmahaBuildLog& log = {}, OmahaBuildReport* report = nullptr);

// ---- Pieces (tested on their own)

// Per-cell budgets (pl9.md §4.2): Σ = min(B, Σ points); a cell with points gets at least 1 and at most its
// points; largest remainder of B x mass_c / mass, ties to the lower cell. B >= cells with points required
// (std::invalid_argument otherwise).
std::array<uint32_t, 8> omaha_split_budget(uint32_t budget, const std::array<uint64_t, 8>& mass,
                                           const std::array<uint64_t, 8>& points);

struct OmahaKMeansConfig {
  uint32_t k = 8;
  Metric metric = Metric::kL2;
  uint64_t seed = 1;
  uint32_t max_iters = 100;
  uint64_t init_sample = uint64_t(1) << 18;
};
// Deterministic weighted k-means with u32 weights (pl9.md §4.3): seeded k-means++ on at most init_sample
// points, Lloyd until no change or max_iters updates, rounded weighted means, ties to the lowest centre, empty
// clusters reseeded at the farthest point. dim 8 or 48; 1 <= k <= min(n, 65535); weights >= 1. The result does
// not depend on `pool`'s thread count.
KMeansResult omaha_kmeans(std::span<const uint16_t> points, uint32_t dim, std::span<const uint32_t> weights,
                          const OmahaKMeansConfig& cfg, ThreadPool* pool);

// Brute force (the build's self-checks): 2 wins + ties of `hole` against every live opponent hand on `board5`,
// by enumeration with evaluate_omaha; and the opponent count.
uint32_t omaha_brute_force_hs2(const HoleCards& hole, std::span<const Card> board5, uint32_t* opponents = nullptr);

// Brute force of every RiverKernel quantity of one hand (the build's self-checks; omaha_features.hpp): every live
// hand on `board5` ranked with evaluate_omaha, then one loop over them. hs2, opponents and nut always; with
// `full` also the top-x quantities (|T_x|, T_x hands disjoint from the hand, 2 wins + ties vs them, blocked).
struct OmahaBruteRiver {
  uint32_t hs2 = 0, opponents = 0, nut = 0;
  std::array<uint32_t, 4> top_size{}, top{}, num{}, blk{};
};
OmahaBruteRiver omaha_brute_force_river(const HoleCards& hole, std::span<const Card> board5, bool full);

// Table vs features (pl9.md §8.5): recomputes the features of one covered board class with the configuration
// recorded in the file's features header, and compares every table entry of the board with the nearest centre
// within the class's cell (the whole street when the cell got no bucket in a global fit). A build writes
// exactly these entries, so any mismatch is a build or file error. std::out_of_range if the board class is not
// covered; std::runtime_error if the header lacks the feature configuration. Seconds per PLO4 board: river
// 0.01, turn 0.2, flop about 5.6 with all 1,176 runouts.
struct OmahaAssignmentCheck {
  uint64_t boards = 0, classes = 0, mismatches = 0;
};
OmahaAssignmentCheck omaha_check_assignment(const OmahaAbstraction& a, Street s, uint64_t board_class);

}  // namespace gs::cardabs
