// The offline abstraction pipeline (include/gpusolver/abs/build.hpp; docs/design/mc9.md).
#include "gpusolver/abs/build.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iterator>
#include <fstream>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>

#include "gpusolver/abs/features.hpp"
#include "gpusolver/abs/kmeans.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs::cardabs {

namespace {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
double seconds_since(Clock::time_point t0) {
  return std::chrono::duration<double>(Clock::now() - t0).count();
}

// Seed streams (counter_random(seed, stream, counter)).
constexpr uint64_t kStreamStreetSeed = 0x5354524545540000ull;  // + street (1-3); 0 = OCHS
constexpr uint64_t kStreamChecks = 0x434845434b530000ull;      // + street

uint64_t street_seed(uint64_t base, int street) {
  return counter_random(base, kStreamStreetSeed + uint64_t(street), 0);
}

template <class F>
void pfor(ThreadPool* pool, size_t n, size_t grain, F&& f) {
  if (n == 0) return;
  // UA7: a cancelled build skips the remaining chunks and throws here, on the calling thread, after the join.
  const BuildControl* ctl = current_control();
  throw_if_cancelled(ctl);
  if (!pool || pool->num_threads() <= 1) {
    for (size_t b = 0; b < n && !cancel_requested(ctl); b += grain) f(b, std::min(n, b + grain), 0);
  } else {
    pool->parallel_for(0, n, grain, [&](size_t b, size_t e, int w) {
      if (!cancel_requested(ctl)) f(b, e, w);
    });
  }
  throw_if_cancelled(ctl);
}

json kmeans_json(const KMeansConfig& c, const KMeansResult& r, uint64_t points, uint32_t per_bucket) {
  return {{"k", c.k},
          {"metric", metric_name(c.metric)},
          {"seed", std::to_string(c.seed)},
          {"max_iters", c.max_iters},
          {"init", "kmeans++"},
          {"init_sample", c.init_sample},
          {"points", points},
          {"lloyd_sample", c.lloyd_sample != 0 && c.lloyd_sample < points ? c.lloyd_sample : 0},
          {"lloyd_per_bucket", per_bucket},
          {"iterations", r.iterations},
          {"converged", r.converged},
          {"inertia", u128_string(r.inertia)},
          {"empty", r.empty},
          {"reseeds", r.reseeds}};
}

// k-means over one street's features; fills the street part (table, centroids, stats).
KMeansResult cluster_street(Street s, const std::vector<uint16_t>& feats, uint32_t dim,
                            const std::vector<uint8_t>& w, const std::vector<uint64_t>& hs_sum_of_class,
                            const BuildConfig& cfg, Metric metric, uint32_t hs_den, ThreadPool* pool,
                            const BuildLog& log, AbstractionParts::StreetPart& out, KMeansConfig& kc) {
  (void)hs_sum_of_class;
  kc.k = cfg.buckets[size_t(slot(s))];
  kc.metric = metric;
  kc.seed = street_seed(cfg.seed, int(s));
  kc.max_iters = cfg.max_iters[size_t(slot(s))];
  kc.init_sample = cfg.init_sample;
  kc.lloyd_sample =
      cfg.lloyd_sample == 0 ? 0 : std::max<uint64_t>(cfg.lloyd_sample, uint64_t(cfg.lloyd_per_bucket) * kc.k);
  kc.hamerly = cfg.hamerly;
  const std::string nm = street_name(s);
  KMeansResult r = kmeans(feats, dim, w, kc, pool, [&](const std::string& m) {
    if (log) log(nm + " " + m);
  });
  out.buckets = kc.k;
  out.centroid_dim = dim;
  out.centroids = r.centres;
  out.table = std::move(r.assignment);
  out.hs_denominator = hs_den;
  return r;
}

template <class HsOf>
void fill_stats(AbstractionParts::StreetPart& sp, const std::vector<uint8_t>& w, HsOf&& hs_of,
                ThreadPool* pool) {
  const int nw = pool ? std::max(1, pool->num_threads()) : 1;
  std::vector<BucketStat> acc(size_t(nw) * sp.buckets);
  pfor(pool, sp.table.size(), 1 << 16, [&](size_t b, size_t e, int wk) {
    BucketStat* a = acc.data() + size_t(wk) * sp.buckets;
    for (size_t i = b; i < e; ++i) {
      BucketStat& s = a[sp.table[i]];
      s.mass += w[i];
      s.hs_sum += uint64_t(w[i]) * hs_of(i);
    }
  });
  sp.stats.assign(sp.buckets, {});
  for (int wk = 0; wk < nw; ++wk)
    for (uint32_t k = 0; k < sp.buckets; ++k) {
      sp.stats[k].mass += acc[size_t(wk) * sp.buckets + k].mass;
      sp.stats[k].hs_sum += acc[size_t(wk) * sp.buckets + k].hs_sum;
    }
}

}  // namespace

uint64_t peak_rss_bytes() {
  struct rusage ru{};
  getrusage(RUSAGE_SELF, &ru);
#if defined(__APPLE__)
  return uint64_t(ru.ru_maxrss);
#else
  return uint64_t(ru.ru_maxrss) * 1024;
#endif
}

// ---- UA7: the build's cost model (docs/design/ua7.md §3.1) ----------------------------------------------------
// Thread-seconds per unit, fitted on the box's ladder builds (Ryzen 9700X, 16 threads; ~/gpusolver/mc9/rep_*.json):
// bring-up 23.6 s, default 131 s, b500 45.6 s, b2000 413 s, b5000 1,515 s at 16 threads; b10000 7,878 s and b20000
// 20,954 s at about 8.7 effective threads (other work ran beside them). Peak RSS 2.61 / 2.80 / 2.61 / 2.79 / 3.46 /
// 4.57 / 3.60 GB, files 49.2 / 60.4 / 55.3 / 66.1 / 75.3 / 83.5 / 93.5 MB.
namespace {
struct StreetCost {
  uint64_t points;
  uint32_t dim;
  double init_ns, lloyd_ns;  // per (centre x point) of k-means++, per (update x point x centre) of Lloyd
  uint64_t raw_table_bytes;
};
constexpr StreetCost kStreetCost[3] = {
    {kFlopClasses, kHistBins, 48.0, 1.3, uint64_t(kFlopClasses) * 2},
    {kTurnClasses, kHistBins, 68.0, 1.2, uint64_t(kTurnClasses) * 2},
    {kRiverClasses, kOchsClusters, 50.0, 0.64, uint64_t(kRiverClasses) * 2},
};
constexpr double kAssignNs = 1.4;  // per (point x centre) of the final assignment of a sampled street
// Uniform builds (k a street) and their file sizes: the compression ratio of a table with k buckets.
constexpr double kFileK[] = {200, 500, 1000, 2000, 5000, 10000, 20000};
constexpr double kFileBytes[] = {49162069, 55303701, 60381077, 66091797, 75277525, 83540885, 93516501};

double uniform_file_bytes(double k) {
  const int n = int(std::size(kFileK));
  const double x = std::log2(std::max(1.0, k));
  int i = 0;
  while (i < n - 2 && x > std::log2(kFileK[i + 1])) ++i;
  const double x0 = std::log2(kFileK[i]), x1 = std::log2(kFileK[i + 1]);
  const double y = kFileBytes[i] + (kFileBytes[i + 1] - kFileBytes[i]) * (x - x0) / (x1 - x0);
  return std::max(1.0e6, y);
}
}  // namespace

BuildEstimate estimate_build(const BuildConfig& cfg, int threads) {
  BuildEstimate e;
  const double nt = double(std::max(1, threads));
  auto& ps = e.phase_seconds;
  auto at = [&](BuildPhase p) -> double& { return ps[size_t(p)]; };
  at(BuildPhase::kRiverStrength) = 16.0 / nt;
  at(BuildPhase::kRiverFeatures) = 26.0 / nt;
  at(BuildPhase::kTurnFeatures) = 38.0 / nt;
  at(BuildPhase::kFlopFeatures) = 5.6 / nt;
  const double samples = double(cfg.check_samples[0]) + cfg.check_samples[1] + cfg.check_samples[2];
  at(BuildPhase::kChecks) = 0.55 * samples / (64.0 + 256.0 + 4096.0);
  at(BuildPhase::kWrite) = 1.0;
  const BuildPhase init_of[3] = {BuildPhase::kFlopInit, BuildPhase::kTurnInit, BuildPhase::kRiverInit};
  double sample_bytes[3] = {0, 0, 0};
  double raw_total = 0;
  for (const StreetCost& c : kStreetCost) raw_total += double(c.raw_table_bytes);
  double file = 0;
  for (int s = 0; s < 3; ++s) {
    const StreetCost& c = kStreetCost[s];
    const double k = double(std::max<uint32_t>(1, cfg.buckets[size_t(s)]));
    const uint64_t want =
        cfg.lloyd_sample == 0 ? 0 : std::max<uint64_t>(cfg.lloyd_sample, uint64_t(cfg.lloyd_per_bucket) * uint64_t(k));
    const bool sampled = want != 0 && want < c.points;
    const double S = double(sampled ? want : c.points);
    const double init_pts = cfg.init_sample == 0 ? S : std::min<double>(double(cfg.init_sample), S);
    const int b = int(init_of[s]);
    ps[size_t(b)] = k * init_pts * c.init_ns * 1e-9 / nt;
    ps[size_t(b + 1)] = double(cfg.max_iters[size_t(s)]) * S * k * c.lloyd_ns * 1e-9 / nt;
    ps[size_t(b + 2)] = sampled ? double(c.points) * k * kAssignNs * 1e-9 / nt : 0.0;
    // Bytes of the street's k-means beside its features: a sampled point's copy, weight, assignment and two
    // bounds, or the assignment and bounds of every point; plus the per-thread centre sums.
    const double per_sampled = double(c.dim) * 2 + 1 + 2 + 8;
    sample_bytes[s] = (sampled ? S * per_sampled : double(c.points) * 10) + nt * k * (c.dim + 1) * 8;
    file += uniform_file_bytes(k) * double(c.raw_table_bytes) / raw_total;
  }
  for (double v : ps) e.seconds += v;
  const double river_phase = 2.45e9 + sample_bytes[2];
  const double turn_phase = 1.92e9 + std::max(sample_bytes[1], sample_bytes[0]);
  e.peak_bytes = uint64_t(std::max(river_phase, turn_phase));
  e.file_bytes = uint64_t(file);
  return e;
}

BuildConfig preset_config(const std::string& name) {
  BuildConfig c;
  c.preset = name;
  uint32_t k = 0;
  if (name == "bringup")
    k = 200;
  else if (name == "default")
    k = 1000;
  else if (name == "b500")
    k = 500;
  else if (name == "b2000")
    k = 2000;
  else if (name == "b5000")
    k = 5000;
  else if (name == "b10000")  // the ladder's top rungs (preflop_scope.md §5.2, added by MC11b)
    k = 10000;
  else if (name == "b20000")
    k = 20000;
  else
    throw std::invalid_argument("unknown abstraction preset '" + name +
                                "' (bringup, default, b500, b2000, b5000, b10000, b20000)");
  c.buckets = {k, k, k};
  return c;
}

std::string effective_preset(const BuildConfig& cfg) {
  BuildConfig p;
  try {
    p = preset_config(cfg.preset);
  } catch (const std::invalid_argument&) {
    return "custom";
  }
  const bool same = cfg.buckets == p.buckets && cfg.max_iters == p.max_iters && cfg.seed == p.seed &&
                    cfg.init_sample == p.init_sample && cfg.lloyd_sample == p.lloyd_sample &&
                    cfg.lloyd_per_bucket == p.lloyd_per_bucket && cfg.ochs_clusters == p.ochs_clusters &&
                    cfg.hamerly == p.hamerly;
  return same ? cfg.preset : std::string("custom");
}

BuildMarker::BuildMarker(const std::string& preset, const std::filesystem::path& dir,
                         std::chrono::milliseconds heartbeat) {
  if (preset.empty() || preset == "custom") return;
  path_ = build_marker_path(preset, dir);
  std::error_code ec;
  std::filesystem::create_directories(path_.parent_path(), ec);
  std::ofstream(path_) << "gsabs build --preset " << preset << "\n";
  beat_ = std::thread([this, heartbeat] {
    std::unique_lock<std::mutex> lock(mu_);
    while (!cv_.wait_for(lock, heartbeat, [this] { return stop_; })) {
      std::error_code e;
      std::filesystem::last_write_time(path_, std::filesystem::file_time_type::clock::now(), e);
    }
  });
}

BuildMarker::~BuildMarker() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  if (beat_.joinable()) beat_.join();
  std::error_code ec;
  if (!path_.empty()) std::filesystem::remove(path_, ec);
}

Abstraction build_abstraction(const BuildConfig& cfg, ThreadPool* pool, const BuildLog& log,
                              BuildReport* report, const BuildControl* control) {
  const auto t0 = Clock::now();
  // UA7: progress and cancel for a caller on another thread (control.hpp); nothing below depends on it.
  const ControlScope scope(control);
  auto phase = [&](BuildPhase p) { report_phase(control, p); };
  throw_if_cancelled(control);
  auto say = [&](const std::string& m) {
    if (log) log(m);
  };
  BuildReport rep;
  rep.threads = pool ? pool->num_threads() : 1;
  if (cfg.ochs_clusters != kOchsClusters) throw std::invalid_argument("build: OCHS uses 8 clusters");
  AbstractionParts parts;
  json clustering;
  clustering["preset"] = cfg.preset;
  clustering["seed"] = std::to_string(cfg.seed);
  clustering["seed_derivation"] =
      "street seed = counter_random(seed, 0x5354524545540000 + street, 0), street 1-3, 0 = OCHS";
  json checks;
  uint64_t failures = 0;
  std::vector<std::string> fail_msgs;
  auto fail = [&](const std::string& m) {
    ++failures;
    if (fail_msgs.size() < 20) fail_msgs.push_back(m);
  };

  // 1. River hand strength.
  say("river hand strength (pass A) ...");
  phase(BuildPhase::kRiverStrength);
  RiverStrength rs = river_strength(pool, log);
  rep.seconds_river_strength = rs.seconds;
  say("  " + std::to_string(rs.seconds) + " s");

  // 2. OCHS clusters.
  phase(BuildPhase::kOchs);
  auto t = Clock::now();
  const uint64_t ochs_seed = street_seed(cfg.seed, 0);
  const OchsClusters ochs = ochs_clusters(rs.preflop_hist, cfg.ochs_clusters, ochs_seed, pool);
  rep.seconds_ochs = seconds_since(t);
  parts.ochs_k = ochs.k;
  parts.ochs_cluster_of_class = ochs.cluster_of_class;
  parts.ochs_centres = ochs.centres;
  clustering["ochs"] = {{"k", ochs.k},
                        {"metric", "emd_l1"},
                        {"seed", std::to_string(ochs_seed)},
                        {"iterations", ochs.iterations},
                        {"converged", ochs.converged},
                        {"inertia", ochs.inertia}};

  // 3. River features, checks, clustering.
  say("river OCHS features (pass B) ...");
  phase(BuildPhase::kRiverFeatures);
  t = Clock::now();
  std::vector<uint16_t> rf = river_features(ochs, pool, log);
  rep.seconds_river_features = seconds_since(t);
  t = Clock::now();
  {
    const RoundIndexer& ix = river_hand_indexer();
    uint32_t n = cfg.check_samples[2];
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t idx = counter_random(cfg.seed, kStreamChecks + 3, i) % kRiverClasses;
      const CanonicalResult cr = ix.unindex(idx);
      const Hole h{cr.canonical[0], cr.canonical[1]};
      const std::span<const Card> board(cr.canonical.data() + 2, 5);
      uint32_t num[kOchsClusters], den[kOchsClusters];
      brute_ochs(h, board, ochs.cluster_of_combo, kOchsClusters, num, den);
      uint32_t hs = 0;
      for (int c = 0; c < kOchsClusters; ++c) {
        hs += num[c];
        if (rf[idx * kOchsClusters + size_t(c)] != ochs_value(num[c], den[c]))
          fail("river class " + std::to_string(idx) + " OCHS " + std::to_string(c));
      }
      if (hs != rs.hs2[idx] || hs != brute_hs2(h, board)) fail("river class " + std::to_string(idx) + " hs2");
      if (rs.weight[idx] != suit_orbit_size(h, board)) fail("river class " + std::to_string(idx) + " weight");
    }
    checks["river"] = {
        {"samples", n},
        {"what", "hs2, OCHS-8 vs brute-force enumeration; orbit size vs the 24 suit permutations"}};
  }
  rep.seconds_checks += seconds_since(t);
  say("river k-means ...");
  t = Clock::now();
  KMeansConfig kc_r;
  std::optional<ControlScope> ks(std::in_place, control, BuildPhase::kRiverInit);
  KMeansResult r_r = cluster_street(Street::kRiver, rf, kOchsClusters, rs.weight, {}, cfg, Metric::kL2,
                                    kHs2Max, pool, log, parts.streets[2], kc_r);
  ks.reset();
  rep.seconds_kmeans[2] = seconds_since(t);
  rep.seconds_kmeans_init[2] = r_r.init_seconds;
  rep.iterations[2] = r_r.iterations;
  rep.converged[2] = r_r.converged;
  clustering["river"] = kmeans_json(kc_r, r_r, kRiverClasses, cfg.lloyd_per_bucket);
  r_r.trace.clear();
  std::vector<uint16_t>().swap(rf);
  fill_stats(parts.streets[2], rs.weight, [&](size_t i) { return uint64_t(rs.hs2[i]); }, pool);

  // 4. Turn and flop features.
  say("turn features ...");
  phase(BuildPhase::kTurnFeatures);
  HistFeatures tf = turn_features(rs.hs2, pool, log);
  rep.seconds_turn_features = tf.seconds;
  say("flop features ...");
  phase(BuildPhase::kFlopFeatures);
  HistFeatures ff = flop_features(tf, pool, log);
  rep.seconds_flop_features = ff.seconds;
  t = Clock::now();
  auto check_hist = [&](Street s, const HistFeatures& f, uint32_t scale, uint32_t n) {
    const RoundIndexer& ix = hand_indexer(s == Street::kFlop ? 3 : 4);
    const int bc = s == Street::kFlop ? 3 : 4;
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t idx = counter_random(cfg.seed, kStreamChecks + uint64_t(s), i) % ix.total_classes();
      const CanonicalResult cr = ix.unindex(idx);
      uint32_t want[kHistBins], got[kHistBins], sum = 0;
      brute_hist(Hole{cr.canonical[0], cr.canonical[1]},
                 std::span<const Card>(cr.canonical.data() + 2, size_t(bc)), want, sum);
      cdf_to_hist(f.cdf.data() + idx * kHistBins, scale, got);
      for (int b = 0; b < kHistBins; ++b)
        if (want[b] != got[b]) {
          fail(std::string(street_name(s)) + " class " + std::to_string(idx) + " bin " + std::to_string(b));
          break;
        }
      if (sum != f.hs_sum[idx])
        fail(std::string(street_name(s)) + " class " + std::to_string(idx) + " hs_sum");
      // Not cr.multiplicity: that is where the weight came from (the sum is checked in the feature pass).
      if (f.weight[idx] != suit_orbit_size(Hole{cr.canonical[0], cr.canonical[1]},
                                           std::span<const Card>(cr.canonical.data() + 2, size_t(bc))))
        fail(std::string(street_name(s)) + " class " + std::to_string(idx) + " weight");
    }
    checks[street_name(s)] = {
        {"samples", n},
        {"what", "48-bin hs2 histogram and hs2 sum vs brute force; orbit size vs the 24 suit permutations"}};
  };
  phase(BuildPhase::kChecks);
  throw_if_cancelled(control);
  check_hist(Street::kTurn, tf, kTurnCdfScale, cfg.check_samples[1]);
  check_hist(Street::kFlop, ff, kFlopCdfScale, cfg.check_samples[0]);
  rep.seconds_checks += seconds_since(t);
  checks["failures"] = failures;
  if (failures != 0) {
    std::string m = "abstraction feature checks failed (" + std::to_string(failures) + "):";
    for (const auto& f : fail_msgs) m += " " + f + ";";
    throw std::runtime_error(m);
  }
  // The river table is no longer needed.
  std::vector<uint16_t>().swap(rs.hs2);

  // 5. Turn and flop clustering.
  say("turn k-means ...");
  t = Clock::now();
  KMeansConfig kc_t;
  ks.emplace(control, BuildPhase::kTurnInit);
  KMeansResult r_t = cluster_street(Street::kTurn, tf.cdf, kHistBins, tf.weight, {}, cfg, Metric::kEmdL1,
                                    kTurnRunouts * kHs2Max, pool, log, parts.streets[1], kc_t);
  ks.reset();
  rep.seconds_kmeans[1] = seconds_since(t);
  rep.seconds_kmeans_init[1] = r_t.init_seconds;
  rep.iterations[1] = r_t.iterations;
  rep.converged[1] = r_t.converged;
  clustering["turn"] = kmeans_json(kc_t, r_t, kTurnClasses, cfg.lloyd_per_bucket);
  std::vector<uint16_t>().swap(tf.cdf);
  fill_stats(parts.streets[1], tf.weight, [&](size_t i) { return uint64_t(tf.hs_sum[i]); }, pool);

  say("flop k-means ...");
  t = Clock::now();
  KMeansConfig kc_f;
  ks.emplace(control, BuildPhase::kFlopInit);
  KMeansResult r_f = cluster_street(Street::kFlop, ff.cdf, kHistBins, ff.weight, {}, cfg, Metric::kEmdL1,
                                    kFlopRunouts * kHs2Max, pool, log, parts.streets[0], kc_f);
  ks.reset();
  rep.seconds_kmeans[0] = seconds_since(t);
  rep.seconds_kmeans_init[0] = r_f.init_seconds;
  rep.iterations[0] = r_f.iterations;
  rep.converged[0] = r_f.converged;
  clustering["flop"] = kmeans_json(kc_f, r_f, kFlopClasses, cfg.lloyd_per_bucket);
  fill_stats(parts.streets[0], ff.weight, [&](size_t i) { return uint64_t(ff.hs_sum[i]); }, pool);

  // 6. Header members.
  json features;
  features["hand_strength"] =
      "hs2 = 2 x wins + ties of the hand (own hole cards + 5 board cards) against the 990 opponent hole "
      "pairs "
      "without a shared card; 0..1980; bin = min(47, hs2 x 48 / 1980)";
  features["flop"] = {{"kind", "hs_histogram_cdf"}, {"bins", kHistBins}, {"runouts", kFlopRunouts},
                      {"scale", kFlopCdfScale},     {"dim", kHistBins},  {"metric", "emd_l1"},
                      {"weights", "orbit size"}};
  features["turn"] = {{"kind", "hs_histogram_cdf"}, {"bins", kHistBins}, {"runouts", kTurnRunouts},
                      {"scale", kTurnCdfScale},     {"dim", kHistBins},  {"metric", "emd_l1"},
                      {"weights", "orbit size"}};
  features["river"] = {{"kind", "ochs"},         {"clusters", kOchsClusters},
                       {"scale", 65535},         {"blocked_value", kOchsBlocked},
                       {"dim", kOchsClusters},   {"metric", "l2"},
                       {"weights", "orbit size"}};
  features["ochs"] = {
      {"points", "169 grid classes: CDF of the hs2 histogram over all C(52,5) boards, u16 (65535 = 1)"},
      {"weights", "combos per class (4 / 6 / 12)"}};
  parts.features_json = features.dump();
  parts.clustering_json = clustering.dump();
  parts.checks_json = checks.dump();
  parts.provenance_json = cfg.provenance_json;

  Abstraction a(std::move(parts));
  rep.seconds_total = seconds_since(t0);
  rep.peak_rss_bytes = peak_rss_bytes();
  if (report) *report = rep;
  return a;
}

}  // namespace gs::cardabs
