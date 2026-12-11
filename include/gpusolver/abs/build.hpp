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
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/abs/control.hpp"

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
// UA3: the name a build's settings deserve: cfg.preset when every setting that shapes the tables (buckets, Lloyd
// iterations and samples, seed, k-means++ sample, Hamerly, OCHS clusters) is that preset's, else "custom". The thread
// count, the self-checks and the provenance leave the tables, and so the fingerprint, as they are.
std::string effective_preset(const BuildConfig& cfg);

// UA3 (docs/design/ua3.md): the marker of a named preset's build into a cache folder (build_marker_path,
// abstraction.hpp), which the app reads as "building". The constructor creates it; a thread of the object's own refreshes its time
// every `heartbeat`, whether or not the build logs; the destructor removes it. Nothing for "" or "custom" (a custom
// build's fingerprint is no preset's). A marker left by a killed process stops being refreshed, and the app counts one
// older than gs::api::kAbstractionBuildFreshSeconds (60 s) as stale.
class BuildMarker {
 public:
  BuildMarker(const std::string& preset, const std::filesystem::path& dir,
              std::chrono::milliseconds heartbeat = std::chrono::seconds(10));
  ~BuildMarker();
  BuildMarker(const BuildMarker&) = delete;
  BuildMarker& operator=(const BuildMarker&) = delete;
  const std::filesystem::path& path() const { return path_; }  // empty: no marker

 private:
  std::filesystem::path path_;
  std::mutex mu_;
  std::condition_variable cv_;
  bool stop_ = false;
  std::thread beat_;
};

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

// `control` (UA7, control.hpp): progress by phase and cancel (BuildCancelled) for a caller on another thread.
Abstraction build_abstraction(const BuildConfig& cfg, ThreadPool* pool, const BuildLog& log = {},
                              BuildReport* report = nullptr, const BuildControl* control = nullptr);

// UA7 (docs/design/ua7.md §3.1): the build's estimated wall time per phase (BuildPhase order, kWrite included) and in
// all, its peak memory and its file size, from a cost model fitted on the box's ladder builds (Ryzen 9700X, 16
// threads, 2026-12-08/09), scaled by `threads`. Lloyd is counted at max_iters updates (the river never converged in
// 100; the flop and turn sometimes stop earlier, so the estimate is an upper bound there).
struct BuildEstimate {
  std::array<double, kBuildPhaseCount> phase_seconds{};
  double seconds = 0;
  uint64_t peak_bytes = 0;
  uint64_t file_bytes = 0;
};
BuildEstimate estimate_build(const BuildConfig& cfg, int threads);

// Peak resident set size of this process so far (getrusage), bytes.
uint64_t peak_rss_bytes();

}  // namespace gs::cardabs
