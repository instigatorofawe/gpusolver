// UA7 (docs/design/ua7.md §2.1, §5, §6): the build's control (progress by phase, cancel), its cost model against the
// box's measured ladder builds, and the header-only summary of a gs.abs/1 file.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/abs/build.hpp"
#include "gpusolver/abs/control.hpp"
#include "gpusolver/abs/features.hpp"
#include "gpusolver/abs/kmeans.hpp"
#include "gpusolver/thread_pool.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs;
using namespace gs::cardabs;

namespace {

struct Points {
  std::vector<uint16_t> x;
  std::vector<uint8_t> w;
};

Points cdf_points(uint64_t n, uint64_t seed) {  // monotone dim-48 points for the EMD metric
  std::mt19937_64 rng(seed);
  Points p;
  p.x.resize(n * kHistBins);
  p.w.resize(n);
  for (uint64_t i = 0; i < n; ++i) {
    uint32_t acc = 0;
    for (int d = 0; d < kHistBins; ++d) {
      acc = std::min<uint32_t>(60000, acc + uint32_t(rng() % 2500));
      p.x[i * kHistBins + size_t(d)] = uint16_t(acc);
    }
    p.w[i] = uint8_t(1 + rng() % 12);
  }
  return p;
}

AbstractionParts tiny_parts(uint64_t seed) {
  std::mt19937_64 rng(seed);
  AbstractionParts p;
  p.full_size = false;
  const std::array<uint32_t, 3> k = {5, 6, 7};
  for (int s = 0; s < 3; ++s) {
    auto& sp = p.streets[size_t(s)];
    sp.buckets = k[size_t(s)];
    sp.table.resize(4000);
    for (uint64_t i = 0; i < sp.table.size(); ++i) sp.table[i] = uint16_t((i / 97 + rng() % 2) % k[size_t(s)]);
    sp.centroid_dim = s == 2 ? 8 : 48;
    sp.centroids.resize(size_t(sp.buckets) * sp.centroid_dim);
    for (auto& c : sp.centroids) c = uint16_t(rng());
    sp.stats.resize(sp.buckets);
    for (auto& st : sp.stats) st = {rng() % 1000 + 1, rng() % 100000};
    sp.hs_denominator = 1980;
  }
  p.ochs_k = 8;
  p.ochs_centres.resize(8 * kHistBins, 7);
  for (int c = 0; c < 169; ++c) p.ochs_cluster_of_class[size_t(c)] = uint8_t(c % 8);
  p.features_json = R"({"note":"test"})";
  p.clustering_json =
      R"({"preset":"custom","seed":"77","flop":{"max_iters":100,"iterations":42},"turn":{"max_iters":100,"iterations":100},"river":{"max_iters":50,"iterations":50}})";
  p.provenance_json = R"({"tool":"test","created":"2026-12-10T12:00:00Z"})";
  return p;
}

double rel(double got, double want) { return std::abs(got - want) / want; }

}  // namespace

// E1: the model against the box's builds (Ryzen 9700X; ~/gpusolver/mc9/rep_*.json and *.time, ua7.md §3.1). b10000 and
// b20000 ran beside other work at about 866 % / 875 % CPU: they are compared at that many threads.
TEST(abs_ua7_estimate_model) {
  struct Measured {
    const char* preset;
    double threads, seconds, peak_bytes, file_bytes;
  };
  const Measured box[] = {
      {"bringup", 16, 23.55, 2543856.0 * 1024, 49162069},  {"b500", 16, 46.32, 2544216.0 * 1024, 55303701},
      {"default", 16, 131.13, 2733912.0 * 1024, 60381077}, {"b2000", 16, 414.2, 2724896.0 * 1024, 66091797},
      {"b5000", 16, 1515.4, 3376548.0 * 1024, 75277525},   {"b10000", 8.66, 7879, 4463224.0 * 1024, 83540885},
      {"b20000", 8.75, 20955, 3518236.0 * 1024, 93516501},
  };
  for (const Measured& m : box) {
    const BuildEstimate e = estimate_build(preset_config(m.preset), int(m.threads + 0.5));
    // Integer threads for the two shared runs (9): scale back to the effective thread count.
    const double secs = e.seconds * (int(m.threads + 0.5) / m.threads);
    CHECK(rel(secs, m.seconds) <= 0.25);
    CHECK(rel(double(e.peak_bytes), m.peak_bytes) <= 0.10);
    CHECK(rel(double(e.file_bytes), m.file_bytes) <= 0.10);
    double sum = 0;
    for (double s : e.phase_seconds) {
      CHECK(s >= 0);
      sum += s;
    }
    CHECK_NEAR(sum, e.seconds, 1e-9);
  }
  // Monotone: more buckets, more updates or fewer threads never make it cheaper.
  BuildConfig a = preset_config("default"), b = a;
  b.buckets[2] = 3000;
  CHECK(estimate_build(b, 8).seconds > estimate_build(a, 8).seconds);
  CHECK(estimate_build(b, 8).file_bytes > estimate_build(a, 8).file_bytes);
  BuildConfig c = a;
  c.max_iters = {200, 200, 200};
  CHECK(estimate_build(c, 8).seconds > estimate_build(a, 8).seconds);
  CHECK(estimate_build(a, 4).seconds > estimate_build(a, 8).seconds);
  CHECK(estimate_build(a, 4).phase_seconds[size_t(BuildPhase::kWrite)] > 0);
  // A street that is not sampled has no final assignment.
  CHECK(estimate_build(preset_config("b20000"), 16).phase_seconds[size_t(BuildPhase::kRiverAssign)] == 0);
  CHECK(estimate_build(preset_config("default"), 16).phase_seconds[size_t(BuildPhase::kRiverAssign)] > 0);
  CHECK(estimate_build(preset_config("default"), 16).phase_seconds[size_t(BuildPhase::kFlopAssign)] == 0);
}

TEST(abs_ua7_control_scope) {
  std::atomic<bool> cancel{false};
  std::atomic<int32_t> phase{-1};
  std::atomic<double> fraction{0};
  const BuildControl outer{&cancel, &phase, &fraction}, inner{&cancel, nullptr, nullptr};
  CHECK(current_control() == nullptr && current_kmeans_base() == -1);
  {
    const ControlScope s1(&outer);
    CHECK(current_control() == &outer && current_kmeans_base() == -1);
    {
      const ControlScope s2(&inner, BuildPhase::kTurnInit);
      CHECK(current_control() == &inner && current_kmeans_base() == int32_t(BuildPhase::kTurnInit));
      const ControlScope s3(&inner, BuildPhase::kChecks);  // not a k-means base: none
      CHECK(current_kmeans_base() == -1);
    }
    CHECK(current_control() == &outer && current_kmeans_base() == -1);
    const BuildControl* seen = &outer;
    std::thread([&] { seen = current_control(); }).join();
    CHECK(seen == nullptr);  // per thread
  }
  CHECK(current_control() == nullptr);
  CHECK(std::string(build_phase_name(BuildPhase::kRiverStrength)) == "river hand strength");
  CHECK(std::string(build_phase_name(BuildPhase::kWrite)) == "writing the file");
  for (int p = 0; p < kBuildPhaseCount; ++p) CHECK(std::string(build_phase_name(BuildPhase(p))).size() > 3);
  report_fraction(&outer, 1.7);
  CHECK(fraction.load() == 1.0);
  report_phase(&outer, BuildPhase::kChecks);
  CHECK(phase.load() == int32_t(BuildPhase::kChecks) && fraction.load() == 0.0);
  CHECK(!cancel_requested(&outer));
  cancel = true;
  bool threw = false;
  try {
    throw_if_cancelled(&outer);
  } catch (const BuildCancelled&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(abs_ua7_kmeans_progress_and_cancel) {
  const Points d = cdf_points(30000, 11);
  KMeansConfig cfg;
  cfg.k = 37;
  cfg.metric = Metric::kEmdL1;
  cfg.seed = 5;
  cfg.max_iters = 40;
  cfg.lloyd_sample = 9000;  // sampled: k-means++, Lloyd, then the final assignment
  ThreadPoolOptions o;
  o.num_threads = 4;
  ThreadPool pool(o);
  const KMeansResult plain = kmeans(d.x, kHistBins, d.w, cfg, &pool);
  // With a control (never cancelled) the result is the same, and the three sub-phases are reported in order.
  std::atomic<bool> cancel{false};
  std::atomic<int32_t> phase{-1};
  std::atomic<double> fraction{0};
  const BuildControl ctl{&cancel, &phase, &fraction};
  std::vector<int32_t> seen;
  KMeansResult with;
  {
    const ControlScope scope(&ctl, BuildPhase::kTurnInit);
    with = kmeans(d.x, kHistBins, d.w, cfg, &pool, [&](const std::string&) {
      if (seen.empty() || seen.back() != phase.load()) seen.push_back(phase.load());
    });
  }
  CHECK(with.assignment == plain.assignment && with.centres == plain.centres && with.inertia == plain.inertia);
  CHECK(phase.load() == int32_t(BuildPhase::kTurnAssign));
  CHECK_NEAR(fraction.load(), 1.0, 1e-12);
  CHECK(!seen.empty() && seen.front() == int32_t(BuildPhase::kTurnLloyd));
  // Cancelled from the log after the third Lloyd pass: BuildCancelled, and the pool still works afterwards.
  int passes = 0;
  bool threw = false;
  try {
    const ControlScope scope(&ctl, BuildPhase::kTurnInit);
    kmeans(d.x, kHistBins, d.w, cfg, &pool, [&](const std::string& m) {
      if (m.find("pass") != std::string::npos && ++passes == 3) cancel = true;
    });
  } catch (const BuildCancelled&) {
    threw = true;
  }
  CHECK(threw && passes == 3);
  CHECK(phase.load() == int32_t(BuildPhase::kTurnLloyd));
  cancel = false;
  CHECK(kmeans(d.x, kHistBins, d.w, cfg, &pool).assignment == plain.assignment);
  // Cancelled before it starts: no work at all.
  cancel = true;
  threw = false;
  try {
    const ControlScope scope(&ctl);
    kmeans(d.x, kHistBins, d.w, cfg, nullptr);
  } catch (const BuildCancelled&) {
    threw = true;
  }
  CHECK(threw);
}

// E4 on the real pipeline: cancelled at its first progress report (pass A), the build throws within 3 s. The
// k-means case needs pass A and B first (about 3 GB, 10-20 s): opt-in with GPUSOLVER_ABS_FULL_TESTS=1.
TEST(abs_ua7_cancel_build) {
  const bool full = std::getenv("GPUSOLVER_ABS_FULL_TESTS") != nullptr;
  for (const BuildPhase at : {BuildPhase::kRiverStrength, BuildPhase::kRiverInit, BuildPhase::kRiverLloyd}) {
    if (at != BuildPhase::kRiverStrength && !full) continue;
    std::atomic<bool> cancel{false}, done{false};
    std::atomic<int32_t> phase{-1};
    std::atomic<double> fraction{0};
    const BuildControl ctl{&cancel, &phase, &fraction};
    ThreadPoolOptions o;
    o.num_threads = 4;
    ThreadPool pool(o);
    std::chrono::steady_clock::time_point cancelled_at;
    std::thread watcher([&] {
      while (!done.load()) {
        if (phase.load() == int32_t(at) && fraction.load() > 0) {
          cancelled_at = std::chrono::steady_clock::now();
          cancel = true;
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    });
    bool threw = false;
    try {
      build_abstraction(preset_config("bringup"), &pool, {}, nullptr, &ctl);
    } catch (const BuildCancelled&) {
      threw = true;
    }
    done = true;
    watcher.join();
    const double latency = std::chrono::duration<double>(std::chrono::steady_clock::now() - cancelled_at).count();
    CHECK(threw);
    CHECK(cancel.load());
    CHECK(latency < 3.0);
    std::printf("  cancel at %s: thrown %.3f s after the cancel\n", build_phase_name(at), latency);
  }
}

TEST(abs_ua7_read_summary) {
  gs::test::ScopedTempDir tmp("abs_ua7_summary");
  const Abstraction a(tiny_parts(3));
  const std::filesystem::path f = tmp.path() / a.file_name();
  a.write_file(f);
  const AbstractionSummary s = read_summary(f);
  CHECK(s.fingerprint == a.fingerprint());
  CHECK((s.buckets == std::array<uint32_t, 3>{5, 6, 7}));
  CHECK((s.classes == std::array<uint64_t, 3>{4000, 4000, 4000}));
  CHECK(s.preset == "custom" && s.seed == "77" && s.created == "2026-12-10T12:00:00Z");
  CHECK((s.max_iters == std::array<uint32_t, 3>{100, 100, 50}));
  CHECK((s.iterations == std::array<uint32_t, 3>{42, 100, 50}));
  CHECK(s.file_bytes == std::filesystem::file_size(f));

  auto refuses = [&](const std::string& bytes) {
    const std::filesystem::path g = tmp.path() / "bad.gsabs";
    std::ofstream(g, std::ios::binary | std::ios::trunc).write(bytes.data(), std::streamsize(bytes.size()));
    try {
      read_summary(g);
    } catch (const FormatError&) {
      return true;
    }
    return false;
  };
  std::string bytes;
  {
    std::ifstream in(f, std::ios::binary);
    bytes.assign(std::istreambuf_iterator<char>(in), {});
  }
  CHECK(refuses(bytes.substr(0, bytes.size() - 100)));  // truncated: the last section is out of bounds
  CHECK(refuses(bytes.substr(0, 10)));                   // no header
  std::string bad_magic = bytes;
  bad_magic[0] = 'X';
  CHECK(refuses(bad_magic));
  std::string other_fp = bytes;  // a fingerprint that is not the identity's
  const size_t at = other_fp.find("\"fingerprint\":\"sha256:");
  CHECK(at != std::string::npos);
  other_fp[at + 22] = other_fp[at + 22] == 'a' ? 'b' : 'a';
  CHECK(refuses(other_fp));
  bool threw = false;
  try {
    read_summary(tmp.path() / "absent.gsabs");
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);
}
