// The offline abstraction pipeline (gs_abs; docs/design/mc9.md §1-4, preflop_scope.md §5.4):
//   1. river hand strength over the 134,459 canonical river boards (pass A), preflop histograms
//   2. 8 OCHS opponent clusters of the 169 classes (k-means, EMD)
//   3. river OCHS features (pass B), k-means (L2) -> river buckets
//   4. turn histograms from the river table, flop histograms from the turn table
//   5. k-means (EMD) -> turn and flop buckets
//   6. self-checks of sampled features against brute-force enumeration; statistics per bucket
// Output: an Abstraction (abstraction.hpp), bitwise identical for every thread count and machine.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>

#include "gpusolver/abs/abstraction.hpp"

namespace gs {
class ThreadPool;
}

namespace gs::cardabs {

struct BuildConfig {
  std::string preset = "custom";
  std::array<uint32_t, 3> buckets{200, 200, 200};    // flop, turn, river
  std::array<uint32_t, 3> max_iters{100, 100, 100};  // Lloyd updates at most, per street
  uint64_t seed = 20261207;
  uint64_t init_sample = uint64_t(1) << 20;  // k-means++ sample (per street)
  // Lloyd on a sample of max(lloyd_sample, lloyd_per_bucket x k) points per street, then one full
  // assignment; a street with fewer points runs on all of them (the flop's 1,286,792 always do). 0 = all
  // points everywhere. The per-bucket floor keeps the sampled points per bucket from falling with B, so the
  // §5.2 ladder compares bucket counts, not sample quality (mc9.md §11): 2^22 for k <= 512, 8,192 x k above.
  uint64_t lloyd_sample = uint64_t(1) << 22;
  uint32_t lloyd_per_bucket = 8192;
  int ochs_clusters = 8;
  bool hamerly = true;
  // Brute-force feature checks on seeded samples (classes per street); 0 skips.
  std::array<uint32_t, 3> check_samples{64, 256, 4096};
  std::string provenance_json;  // "" = no provenance (reproducible file bytes)
};

// Named presets: "bringup" (200 per street, preflop_scope.md §5.2), "default" (1,000, the v1 default),
// "b500" / "b2000" / "b5000" / "b10000" / "b20000" (the ladder, preflop_scope.md §5.2; every preset uses the
// same settings but k, so the Lloyd sample is 8,192 points per bucket from k = 512 on). Throws std::invalid_argument for an unknown name.
BuildConfig preset_config(const std::string& name);

struct BuildReport {
  double seconds_total = 0;
  double seconds_river_strength = 0, seconds_ochs = 0, seconds_river_features = 0, seconds_turn_features = 0,
         seconds_flop_features = 0, seconds_checks = 0;
  std::array<double, 3> seconds_kmeans{};
  std::array<double, 3> seconds_kmeans_init{};
  std::array<uint32_t, 3> iterations{};
  std::array<bool, 3> converged{};
  uint64_t peak_rss_bytes = 0;
  int threads = 1;
};

using BuildLog = std::function<void(const std::string&)>;

Abstraction build_abstraction(const BuildConfig& cfg, ThreadPool* pool, const BuildLog& log = {},
                              BuildReport* report = nullptr);

// Peak resident set size of this process so far (getrusage), bytes.
uint64_t peak_rss_bytes();

}  // namespace gs::cardabs
