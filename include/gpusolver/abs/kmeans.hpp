// Deterministic weighted k-means for the card abstraction (gs_abs; docs/design/mc9.md §3,
// preflop_scope.md §5.4).
//
// Points are fixed-point u16 vectors (row-major, `dim` values each), weighted by small integers (the orbit
// size of a canonical hand, at most 24). Two metrics:
//   * kEmdL1: L1 distance between cumulative histograms, i.e. the exact 1-D earth mover's distance between
//   the
//     histograms (unit bin spacing). Distance = sum |a_i - b_i|, an integer.
//   * kL2: Euclidean. The integer squared distance sum (a_i - b_i)^2 decides assignments; distances (the
//   square
//     root) appear only in the pruning bounds below.
//
// Determinism. Every quantity that decides an assignment is an integer: point coordinates, centre
// coordinates, distances, the k-means++ sampling weights (u128 sums), the centre sums (u64). Integer sums do
// not depend on the order of addition, so the result is bitwise the same for every thread count and on every
// machine (arm64 and x86-64). Ties go to the lowest centre id. Random numbers come from a counter-based
// generator (splitmix64 of seed, stream and counter), never from a sequential state shared by threads.
//
// Sampled Lloyd (`lloyd_sample`): for the large streets the iterations run on a seeded sample and a last pass
// assigns every point to its nearest final centre (the table is then a nearest-centre map; the centres are
// the sample's means). Mass, inertia and empty counts are over all points.
//
// Algorithm. Seeded k-means++ (Arthur & Vassilvitskii 2007) on a seeded sample of at most `init_sample`
// points, then Lloyd iterations over all points until no assignment changes or `max_iters` updates.
// Assignments use Hamerly's bounds (G. Hamerly 2010, "Making k-means even faster", SDM): one upper bound per
// point to its centre, one lower bound to every other centre, and half the distance from each centre to its
// nearest other centre. A point is skipped only when the bounds prove that its centre is *strictly* the
// nearest, so the assignment equals plain Lloyd's (ties included); bounds are f32, rounded outwards (upper
// bounds up, lower bounds down, by one ulp after every operation), so they stay valid bounds of the exact
// distances. A centre is the weighted mean of its points, rounded to nearest (half up). A cluster that
// becomes empty is reseeded at the point farthest from its own centre (largest exact distance, ties to the
// lowest point index; several empty clusters take distinct points in id order).
#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace gs {
class ThreadPool;
}

namespace gs::cardabs {

// Exact 128-bit sums (inertia, k-means++ weights). A GCC / Clang extension: __extension__ keeps it legal
// under -Wpedantic (GCC rejects plain __int128 there). MSVC has no such type: the Windows port needs a
// two-word replacement here.
__extension__ typedef unsigned __int128 u128;

enum class Metric : uint8_t { kEmdL1 = 0, kL2 = 1 };
const char* metric_name(Metric m);  // "emd_l1" | "l2"

// Dimensions the distance kernels are compiled for.
inline constexpr bool supported_dim(uint32_t dim) { return dim == 8 || dim == 48; }

struct KMeansConfig {
  uint32_t k = 200;
  Metric metric = Metric::kEmdL1;
  uint64_t seed = 1;
  uint32_t max_iters = 100;         // centre updates at most
  uint64_t init_sample = 1u << 20;  // k-means++ on at most this many sampled points (all if n is smaller)
  bool hamerly = true;              // false: plain Lloyd (every distance every iteration); same result
  // Lloyd on a seeded sample of this many points (drawn with replacement, weights kept) when n is larger,
  // then one pass assigning every point to its nearest final centre; 0 = Lloyd on all points.
  uint64_t lloyd_sample = 0;
};

struct KMeansIter {
  uint64_t changed = 0;  // points whose centre changed in this assignment pass
  uint64_t distance_evals = 0;
  double seconds = 0;
};

struct KMeansResult {
  uint32_t k = 0, dim = 0;
  std::vector<uint16_t> centres;     // k x dim
  std::vector<uint16_t> assignment;  // one centre id per point
  std::vector<uint64_t> mass;        // sum of weights per centre
  uint32_t iterations = 0;           // centre updates performed
  bool converged = false;            // the last assignment pass changed nothing
  uint32_t empty = 0;                // centres without points at the end
  uint32_t reseeds = 0;              // empty clusters reseeded during the run
  u128 inertia = 0;                  // sum w * d (kEmdL1) or w * d^2 (kL2), exact
  std::vector<KMeansIter> trace;     // one entry per assignment pass
  double init_seconds = 0, lloyd_seconds = 0;
};

using KMeansLog = std::function<void(const std::string&)>;

// points.size() == n * dim, weights.size() == n, every weight >= 1, 1 <= k <= 65535, n >= 1. Throws
// std::invalid_argument otherwise. `pool` may be nullptr (one thread).
KMeansResult kmeans(std::span<const uint16_t> points, uint32_t dim, std::span<const uint8_t> weights,
                    const KMeansConfig& cfg, ThreadPool* pool, const KMeansLog& log = {});

// Exact metric value between two vectors: L1 distance (kEmdL1) or squared L2 distance (kL2).
uint64_t metric_value(Metric m, const uint16_t* a, const uint16_t* b, uint32_t dim);

// Counter-based random numbers: splitmix64 over (seed, stream, counter).
uint64_t counter_random(uint64_t seed, uint64_t stream, uint64_t counter);

std::string u128_string(u128 v);

}  // namespace gs::cardabs
