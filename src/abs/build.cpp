// The offline abstraction pipeline (include/gpusolver/abs/build.hpp; docs/design/mc9.md).
#include "gpusolver/abs/build.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <nlohmann/json.hpp>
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
  if (!pool || pool->num_threads() <= 1) {
    for (size_t b = 0; b < n; b += grain) f(b, std::min(n, b + grain), 0);
    return;
  }
  pool->parallel_for(0, n, grain, [&](size_t b, size_t e, int w) { f(b, e, w); });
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
                              BuildReport* report) {
  const auto t0 = Clock::now();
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
  RiverStrength rs = river_strength(pool, log);
  rep.seconds_river_strength = rs.seconds;
  say("  " + std::to_string(rs.seconds) + " s");

  // 2. OCHS clusters.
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
  KMeansResult r_r = cluster_street(Street::kRiver, rf, kOchsClusters, rs.weight, {}, cfg, Metric::kL2,
                                    kHs2Max, pool, log, parts.streets[2], kc_r);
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
  HistFeatures tf = turn_features(rs.hs2, pool, log);
  rep.seconds_turn_features = tf.seconds;
  say("flop features ...");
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
  KMeansResult r_t = cluster_street(Street::kTurn, tf.cdf, kHistBins, tf.weight, {}, cfg, Metric::kEmdL1,
                                    kTurnRunouts * kHs2Max, pool, log, parts.streets[1], kc_t);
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
  KMeansResult r_f = cluster_street(Street::kFlop, ff.cdf, kHistBins, ff.weight, {}, cfg, Metric::kEmdL1,
                                    kFlopRunouts * kHs2Max, pool, log, parts.streets[0], kc_f);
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
