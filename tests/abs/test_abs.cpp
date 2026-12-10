// MC9 card abstraction (docs/design/mc9.md §6): deterministic k-means (thread-count independence, Hamerly =
// plain Lloyd, Lloyd's fixed-point properties), the river board kernel and the turn / flop histograms against
// brute-force enumeration, the gs.abs/1 file (round trip, reproducible bytes, identity, corruption), lookups
// on full-size tables (index consistency, suit-permutation invariance), the 1,755 flop classes.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/abs/build.hpp"
#include "gpusolver/abs/features.hpp"
#include "gpusolver/abs/kmeans.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/thread_pool.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

// The library's namespace must not hide the C abs() in code of namespace gs that includes its headers (the
// namespace was gs::abs before the fix round, mc9.md §11): this compiles only if unqualified abs is a
// function.
namespace gs {
[[maybe_unused]] static int abs_is_still_a_function(int x) { return abs(x); }
}  // namespace gs

using namespace gs;
using namespace gs::cardabs;

namespace {

// Clustered synthetic points: `centres` random anchors, points = anchor + noise; dim 48 points are made
// monotone (CDF-like) for the EMD metric.
struct Data {
  std::vector<uint16_t> x;
  std::vector<uint8_t> w;
  uint32_t dim;
};

Data synthetic(uint64_t n, uint32_t dim, int anchors, uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::vector<std::vector<int>> a(static_cast<size_t>(anchors), std::vector<int>(dim));
  for (auto& v : a)
    for (auto& c : v) c = int(rng() % 60000);
  Data d;
  d.dim = dim;
  d.x.resize(n * dim);
  d.w.resize(n);
  for (uint64_t i = 0; i < n; ++i) {
    const auto& an = a[rng() % size_t(anchors)];
    std::vector<int> v(dim);
    for (uint32_t j = 0; j < dim; ++j) v[j] = std::clamp(an[j] + int(rng() % 4001) - 2000, 0, 65535);
    if (dim == 48) std::sort(v.begin(), v.end());
    for (uint32_t j = 0; j < dim; ++j) d.x[i * dim + j] = uint16_t(v[j]);
    d.w[i] = uint8_t(1 + rng() % 24);
  }
  return d;
}

bool same(const KMeansResult& a, const KMeansResult& b) {
  return a.centres == b.centres && a.assignment == b.assignment && a.inertia == b.inertia &&
         a.iterations == b.iterations && a.converged == b.converged && a.mass == b.mass &&
         a.reseeds == b.reseeds;
}

std::vector<Card> random_cards(std::mt19937_64& rng, int n) {
  std::array<Card, 52> deck{};
  for (int c = 0; c < 52; ++c) deck[size_t(c)] = Card(c);
  std::shuffle(deck.begin(), deck.end(), rng);
  return std::vector<Card>(deck.begin(), deck.begin() + n);
}

// hs2 of hole h on a 5-card board through the board kernel (not brute force).
uint32_t kernel_hs2(Hole h, std::span<const Card> board5) {
  BoardStrength bs;
  board_strength(board5, {}, 1, bs);
  for (int i = 0; i < bs.live; ++i)
    if ((bs.holes[size_t(i)].c1 == h.c1 && bs.holes[size_t(i)].c2 == h.c2) ||
        (bs.holes[size_t(i)].c1 == h.c2 && bs.holes[size_t(i)].c2 == h.c1))
      return bs.hs2[size_t(i)];
  return ~0u;
}

}  // namespace

TEST(abs_kmeans_thread_count_independent) {
  for (const uint32_t dim : {48u, 8u}) {
    const Data d = synthetic(30000, dim, 25, 7 + dim);
    KMeansConfig cfg;
    cfg.k = 37;
    cfg.metric = dim == 48 ? Metric::kEmdL1 : Metric::kL2;
    cfg.seed = 99;
    cfg.max_iters = 60;
    const KMeansResult r1 = kmeans(d.x, dim, d.w, cfg, nullptr);
    for (const int t : {2, 3, 8}) {
      ThreadPoolOptions o;
      o.num_threads = t;
      ThreadPool pool(o);
      CHECK(same(r1, kmeans(d.x, dim, d.w, cfg, &pool)));
    }
    // Hamerly's pruning changes the work, never the result.
    KMeansConfig plain = cfg;
    plain.hamerly = false;
    const KMeansResult r0 = kmeans(d.x, dim, d.w, plain, nullptr);
    CHECK(same(r1, r0));
    uint64_t e0 = 0, e1 = 0;
    for (const auto& it : r0.trace) e0 += it.distance_evals;
    for (const auto& it : r1.trace) e1 += it.distance_evals;
    CHECK(e1 < e0);
    // A subsampled k-means++ is deterministic too, and another seed gives another result.
    KMeansConfig sub = cfg;
    sub.init_sample = 5000;
    ThreadPoolOptions o;
    o.num_threads = 4;
    ThreadPool pool(o);
    CHECK(same(kmeans(d.x, dim, d.w, sub, nullptr), kmeans(d.x, dim, d.w, sub, &pool)));
    // Sampled Lloyd: deterministic, and the final table is a nearest-centre map over all points.
    KMeansConfig samp = cfg;
    samp.lloyd_sample = 6000;
    const KMeansResult rs1 = kmeans(d.x, dim, d.w, samp, nullptr);
    CHECK(same(rs1, kmeans(d.x, dim, d.w, samp, &pool)));
    CHECK_EQ(rs1.assignment.size(), d.w.size());
    uint64_t total_mass = 0, total_w = 0;
    for (const uint64_t m : rs1.mass) total_mass += m;
    for (const uint8_t x : d.w) total_w += x;
    CHECK_EQ(total_mass, total_w);
    for (uint64_t i = 0; i < d.w.size(); i += 97) {
      uint64_t best = ~0ull;
      uint32_t arg = 0;
      for (uint32_t c = 0; c < samp.k; ++c) {
        const uint64_t v = metric_value(samp.metric, &d.x[i * dim], &rs1.centres[size_t(c) * dim], dim);
        if (v < best) {
          best = v;
          arg = c;
        }
      }
      CHECK_EQ(uint32_t(rs1.assignment[i]), arg);
    }
    KMeansConfig other = cfg;
    other.seed = 100;
    CHECK(!same(r1, kmeans(d.x, dim, d.w, other, nullptr)));
  }
}

TEST(abs_kmeans_fixed_point_properties) {
  for (const uint32_t dim : {48u, 8u}) {
    const Data d = synthetic(8000, dim, 12, 3 + dim);
    KMeansConfig cfg;
    cfg.k = 20;
    cfg.metric = dim == 48 ? Metric::kEmdL1 : Metric::kL2;
    cfg.seed = 5;
    cfg.max_iters = 500;
    const KMeansResult r = kmeans(d.x, dim, d.w, cfg, nullptr);
    CHECK(r.converged);
    CHECK_EQ(r.empty, 0u);
    // Every point sits at its nearest centre, ties to the lowest id.
    u128 inertia = 0;
    for (uint64_t i = 0; i < d.w.size(); ++i) {
      uint64_t best = ~0ull;
      uint32_t arg = 0;
      for (uint32_t c = 0; c < cfg.k; ++c) {
        const uint64_t v = metric_value(cfg.metric, &d.x[i * dim], &r.centres[size_t(c) * dim], dim);
        if (v < best) {
          best = v;
          arg = c;
        }
      }
      CHECK_EQ(uint32_t(r.assignment[i]), arg);
      inertia += u128(d.w[i]) * best;
    }
    CHECK(inertia == r.inertia);
    // Every centre is the rounded weighted mean of its points (converged: the last update used this
    // assignment).
    std::vector<uint64_t> sum(size_t(cfg.k) * dim, 0), mass(cfg.k, 0);
    for (uint64_t i = 0; i < d.w.size(); ++i) {
      mass[r.assignment[i]] += d.w[i];
      for (uint32_t j = 0; j < dim; ++j)
        sum[size_t(r.assignment[i]) * dim + j] += uint64_t(d.w[i]) * d.x[i * dim + j];
    }
    CHECK(mass == r.mass);
    for (uint32_t c = 0; c < cfg.k; ++c)
      for (uint32_t j = 0; j < dim; ++j)
        CHECK_EQ(r.centres[size_t(c) * dim + j],
                 uint16_t((sum[size_t(c) * dim + j] + mass[c] / 2) / mass[c]));
  }
}

TEST(abs_kmeans_degenerate_inputs) {
  // 5 distinct points, k = 8: no crash, the extra centres stay empty and are reported.
  Data d;
  d.dim = 8;
  for (int i = 0; i < 100; ++i) {
    for (int j = 0; j < 8; ++j) d.x.push_back(uint16_t((i % 5) * 1000 + j));
    d.w.push_back(uint8_t(1 + i % 3));
  }
  KMeansConfig cfg;
  cfg.k = 8;
  cfg.metric = Metric::kL2;
  cfg.max_iters = 10;
  const KMeansResult r = kmeans(d.x, 8, d.w, cfg, nullptr);
  CHECK_EQ(r.k, 8u);
  CHECK_EQ(r.empty, 3u);
  CHECK(r.inertia == 0);
  // k = 1 and k = n.
  cfg.k = 1;
  CHECK_EQ(kmeans(d.x, 8, d.w, cfg, nullptr).empty, 0u);
  bool threw = false;
  try {
    cfg.k = 101;
    kmeans(d.x, 8, d.w, cfg, nullptr);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(abs_hs_bin_and_ochs_value) {
  CHECK_EQ(hs_bin(0), 0);
  CHECK_EQ(hs_bin(41), 0);  // 41 * 48 / 1980 = 0.99
  CHECK_EQ(hs_bin(42), 1);
  CHECK_EQ(hs_bin(1939), 47);
  CHECK_EQ(hs_bin(1980), 47);
  CHECK_EQ(hs_bin(990), 24);
  CHECK_EQ(ochs_value(0, 10), 0);
  CHECK_EQ(ochs_value(20, 10), 65535);
  CHECK_EQ(ochs_value(10, 10), 32768);  // 0.5 rounds half up
  CHECK_EQ(ochs_value(0, 0), kOchsBlocked);
  uint32_t h[kHistBins], g[kHistBins];
  std::mt19937_64 rng(1);
  for (int t = 0; t < 100; ++t) {
    uint32_t total = 0;
    for (int b = 0; b < kHistBins; ++b) total += h[b] = uint32_t(rng() % 3);
    if (total > 46) continue;
    uint16_t cdf[kHistBins];
    hist_to_cdf(h, kTurnCdfScale, cdf);
    cdf_to_hist(cdf, kTurnCdfScale, g);
    CHECK(std::equal(h, h + kHistBins, g));
  }
}

TEST(abs_board_kernel_vs_brute_force) {
  std::mt19937_64 rng(2026);
  std::vector<uint8_t> cluster(kNumCombos);
  for (auto& c : cluster) c = uint8_t(rng() % 8);
  for (int t = 0; t < 12; ++t) {
    const std::vector<Card> b = random_cards(rng, 5);
    BoardStrength one, eight;
    board_strength(b, {}, 1, one);
    board_strength(b, cluster, 8, eight);
    CHECK_EQ(one.live, kLiveCombos);
    for (int i = 0; i < one.live; ++i) {
      const Hole h = one.holes[size_t(i)];
      CHECK_EQ(uint32_t(one.hs2[size_t(i)]), brute_hs2(h, b));
      CHECK_EQ(one.den[size_t(i)], 990u);
      CHECK_EQ(eight.hs2[size_t(i)], one.hs2[size_t(i)]);
      if (i % 7 == 0) {
        uint32_t num[8], den[8];
        brute_ochs(h, b, cluster, 8, num, den);
        for (int c = 0; c < 8; ++c) {
          CHECK_EQ(eight.num[size_t(i) * 8 + size_t(c)], num[c]);
          CHECK_EQ(eight.den[size_t(i) * 8 + size_t(c)], den[c]);
        }
      }
    }
  }
}

TEST(abs_turn_and_flop_histograms_vs_brute_force) {
  std::mt19937_64 rng(77);
  auto hs2_of = [](const Card* c7) {
    return kernel_hs2(Hole{c7[0], c7[1]}, std::span<const Card>(c7 + 2, 5));
  };
  for (int t = 0; t < 6; ++t) {
    const std::vector<Card> c = random_cards(rng, 6);
    uint32_t got[kHistBins], want[kHistBins], gs = 0, ws = 0;
    turn_hist(c.data(), hs2_of, got, gs);
    brute_hist(Hole{c[0], c[1]}, std::span<const Card>(c.data() + 2, 4), want, ws);
    CHECK(std::equal(got, got + kHistBins, want));
    CHECK_EQ(gs, ws);
    uint32_t n = 0;
    for (int b = 0; b < kHistBins; ++b) n += got[b];
    CHECK_EQ(n, kTurnRunouts);
  }
  auto turn_of = [&](const Card* c6, uint32_t* hist, uint32_t& sum) { turn_hist(c6, hs2_of, hist, sum); };
  for (int t = 0; t < 2; ++t) {
    const std::vector<Card> c = random_cards(rng, 5);
    uint32_t got[kHistBins], want[kHistBins], gs = 0, ws = 0;
    flop_hist(c.data(), turn_of, got, gs);
    brute_hist(Hole{c[0], c[1]}, std::span<const Card>(c.data() + 2, 3), want, ws);
    CHECK(std::equal(got, got + kHistBins, want));
    CHECK_EQ(gs, ws);
    uint32_t n = 0;
    for (int b = 0; b < kHistBins; ++b) n += got[b];
    CHECK_EQ(n, kFlopRunouts);
  }
}

TEST(abs_ochs_clusters_from_histograms) {
  // Synthetic per-class histograms: strength grows with the class id; 8 clusters must come out deterministic,
  // every cluster used, and the combo map must agree with the class map.
  std::vector<uint64_t> hist(size_t(169) * kHistBins, 0);
  for (int c = 0; c < 169; ++c)
    for (int b = 0; b < kHistBins; ++b)
      hist[size_t(c) * kHistBins + size_t(b)] = 1000 + uint64_t(c * (b + 1) % 977);
  const OchsClusters a = ochs_clusters(hist, 8, 11, nullptr);
  ThreadPoolOptions o;
  o.num_threads = 3;
  ThreadPool pool(o);
  const OchsClusters b = ochs_clusters(hist, 8, 11, &pool);
  CHECK(a.cluster_of_class == b.cluster_of_class);
  CHECK(a.centres == b.centres);
  std::set<int> used(a.cluster_of_class.begin(), a.cluster_of_class.end());
  CHECK_EQ(used.size(), size_t(8));
  for (int ci = 0; ci < kNumCombos; ++ci)
    CHECK_EQ(a.cluster_of_combo[size_t(ci)], a.cluster_of_class[size_t(hand_class_of_combo(ci))]);
}

namespace {

AbstractionParts small_parts(uint64_t seed) {
  std::mt19937_64 rng(seed);
  AbstractionParts p;
  p.full_size = false;
  const std::array<uint64_t, 3> n = {3000, 700001, 5000};  // the turn table spans two chunks
  const std::array<uint32_t, 3> k = {5, 6, 7};
  for (int s = 0; s < 3; ++s) {
    auto& sp = p.streets[size_t(s)];
    sp.buckets = k[size_t(s)];
    sp.table.resize(n[size_t(s)]);
    for (uint64_t i = 0; i < n[size_t(s)]; ++i) sp.table[i] = uint16_t((i / 97 + rng() % 2) % k[size_t(s)]);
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
  return p;
}

}  // namespace

TEST(abs_format_round_trip_and_identity) {
  const Abstraction a(small_parts(1));
  CHECK(a.fingerprint().substr(0, 7) == "sha256:");
  CHECK_EQ(a.fingerprint().size(), size_t(7 + 64));
  const std::string bytes = a.to_bytes();
  CHECK(bytes == a.to_bytes());  // reproducible without provenance
  CHECK_EQ(std::memcmp(bytes.data(), "GSABS\0", 6), 0);
  ReadOptions ro;
  ro.require_full_size = false;
  const Abstraction b = Abstraction::from_bytes(bytes, ro);
  CHECK(b.fingerprint() == a.fingerprint());
  for (const Street s : kStreets) {
    CHECK(std::ranges::equal(a.table(s), b.table(s)));
    CHECK(a.parts().streets[size_t(slot(s))].centroids == b.parts().streets[size_t(slot(s))].centroids);
    CHECK(a.table_sha256(s) == b.table_sha256(s));
    CHECK_EQ(a.nonempty_buckets(s), b.nonempty_buckets(s));
    for (uint32_t k = 0; k < a.num_buckets(s); ++k) CHECK_EQ(a.mean_equity(s, k), b.mean_equity(s, k));
  }
  CHECK(a.parts().ochs_cluster_of_class == b.parts().ochs_cluster_of_class);
  CHECK(a.parts().ochs_centres == b.parts().ochs_centres);
  CHECK(b.to_bytes() == bytes);
  ReadOptions fast = ro;
  fast.verify = false;  // table hashes taken from the header: same identity
  const Abstraction f = Abstraction::from_bytes(bytes, fast);
  CHECK(f.fingerprint() == a.fingerprint());
  CHECK(std::ranges::equal(f.table(Street::kTurn), a.table(Street::kTurn)));
  // Provenance changes the bytes, not the identity.
  Abstraction c(small_parts(1));
  c.set_provenance_json(R"({"git":"abc","threads":3})");
  CHECK(c.to_bytes() != bytes);
  CHECK(Abstraction::from_bytes(c.to_bytes(), ro).fingerprint() == a.fingerprint());
  // Another table, another identity; the features text alone does not change it.
  CHECK(Abstraction(small_parts(2)).fingerprint() != a.fingerprint());
  AbstractionParts p3 = small_parts(1);
  p3.features_json = R"({"note":"other"})";
  CHECK(Abstraction(std::move(p3)).fingerprint() == a.fingerprint());
  // A full-size reader refuses small tables.
  bool threw = false;
  try {
    Abstraction::from_bytes(bytes);
  } catch (const FormatError&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(abs_format_rejects_damage) {
  const std::string good = Abstraction(small_parts(3)).to_bytes();
  ReadOptions ro;
  ro.require_full_size = false;
  auto rejects = [&](std::string b, bool verify = true) {
    ReadOptions r = ro;
    r.verify = verify;
    try {
      Abstraction::from_bytes(b, r);
    } catch (const FormatError&) {
      return true;
    } catch (const std::exception&) {
      return false;  // only FormatError is acceptable
    }
    return false;
  };
  std::string b = good;
  b[0] = 'X';
  CHECK(rejects(b));
  b = good;
  b[6] = 2;  // version 2
  CHECK(rejects(b));
  CHECK(rejects(good.substr(0, 100)));
  CHECK(rejects(good.substr(0, good.size() - 64)));
  // A flipped byte in the last section's payload fails its sha256.
  b = good;
  b[b.size() - 3] ^= 0x40;
  CHECK(rejects(b));
  // A flipped byte inside chunk 0 of buckets/flop (section head 32 bytes + one 32-byte chunk record).
  const size_t hlen =
      size_t(uint8_t(good[10])) | size_t(uint8_t(good[11])) << 8 | size_t(uint8_t(good[12])) << 16;
  const size_t data_start = (18 + hlen + 63) / 64 * 64;
  b = good;
  b[data_start + 32 + 32 + 5] ^= 0x01;
  CHECK(rejects(b));
}

namespace {

// The file `good` with its header JSON edited by `edit` (offsets are relative to the data start, so the
// sections stay valid; the header's own fingerprint and hashes are left as they are).
std::string with_header(const std::string& good, const std::function<void(std::string&)>& edit) {
  uint64_t hlen = 0;
  std::memcpy(&hlen, good.data() + 10, 8);
  std::string header = good.substr(18, size_t(hlen));
  edit(header);
  const size_t old_start = (18 + size_t(hlen) + 63) / 64 * 64;
  std::string out = good.substr(0, 10);
  const uint64_t nl = header.size();
  out.append(reinterpret_cast<const char*>(&nl), 8);
  out += header;
  out.resize((out.size() + 63) / 64 * 64, '\0');
  out += good.substr(old_start);
  return out;
}

void replace_once(std::string& s, const std::string& a, const std::string& b) {
  const size_t at = s.find(a);
  CHECK(at != std::string::npos);
  if (at != std::string::npos) s.replace(at, a.size(), b);
}

}  // namespace

TEST(abs_format_rejects_bad_header_fields) {
  // Review fix round (mc9.md §11): nothing is allocated from an unchecked size, and the OCHS map, k and the
  // centroid dimensions are range-checked.
  const std::string good = Abstraction(small_parts(4)).to_bytes();
  ReadOptions ro;
  ro.require_full_size = false;
  auto rejects = [&](const std::string& b, const ReadOptions& r) {
    try {
      Abstraction::from_bytes(b, r);
    } catch (const FormatError&) {
      return true;
    } catch (const std::exception&) {
      return false;
    }
    return false;
  };
  CHECK(!rejects(with_header(good, [](std::string&) {}), ro));  // the helper itself keeps a valid file
  // More classes than the indexer has (would have allocated 8 GiB before the fix).
  CHECK(rejects(
      with_header(good,
                  [](std::string& h) { replace_once(h, R"("classes":3000)", R"("classes":4294967296)"); }),
      ro));
  // A section head that disagrees with the identity's class count.
  CHECK(rejects(
      with_header(good, [](std::string& h) { replace_once(h, R"("classes":3000)", R"("classes":3001)"); }),
      ro));
  // A bucket section head claiming 2^32 entries (without verification its sha256 is not checked).
  {
    uint64_t hlen = 0;
    std::memcpy(&hlen, good.data() + 10, 8);
    std::string b = good;
    const uint64_t huge = uint64_t(1) << 32;
    std::memcpy(b.data() + (18 + size_t(hlen) + 63) / 64 * 64 + 8, &huge, 8);  // buckets/flop is section 0
    ReadOptions fast = ro;
    fast.verify = false;
    CHECK(rejects(b, fast));
  }
  // Full-size reading refuses any other class count before decoding.
  CHECK(rejects(good, ReadOptions{}));
  // OCHS cluster id out of range (the ochs section's sha256 is not checked without verification).
  {
    uint64_t hlen = 0;
    std::memcpy(&hlen, good.data() + 10, 8);
    std::string b = good;
    const size_t at = b.find(R"("cluster_of_class":[0,)", (18 + size_t(hlen) + 63) / 64 * 64);
    CHECK(at != std::string::npos);
    b[at + 20] = '9';
    ReadOptions fast = ro;
    fast.verify = false;
    CHECK(rejects(b, fast));
    CHECK(rejects(b, ro));  // and with verification the sha256 catches it anyway
  }
  // The same rules hold for an abstraction built in memory.
  auto refuses = [](AbstractionParts p) {
    try {
      Abstraction a(std::move(p));
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  {
    AbstractionParts p = small_parts(4);
    p.ochs_cluster_of_class[7] = 8;
    CHECK(refuses(std::move(p)));
  }
  {
    AbstractionParts p = small_parts(4);
    p.ochs_k = 9;
    p.ochs_centres.resize(9 * kHistBins);
    CHECK(refuses(std::move(p)));
  }
  {
    AbstractionParts p = small_parts(4);
    auto& sp = p.streets[0];
    sp.centroid_dim = 8;
    sp.centroids.resize(size_t(sp.buckets) * 8);
    CHECK(refuses(std::move(p)));
  }
}

TEST(abs_load_by_fingerprint_and_atomic_write) {
  static_assert(!std::is_copy_constructible_v<Abstraction> && !std::is_copy_assignable_v<Abstraction>);
  static_assert(std::is_nothrow_move_constructible_v<Abstraction>);
  gs::test::ScopedTempDir dir("gs_abs_load");
  const Abstraction a(small_parts(5));
  CHECK(a.header_json().empty());  // built in memory: no file header
  std::string header;
  const std::string bytes = a.to_bytes(&header);
  CHECK(!header.empty() && bytes.find(header) == 18);
  a.write_file(cache_path(a.fingerprint(), dir.path()));
  ReadOptions ro;
  ro.require_full_size = false;
  const Abstraction b = Abstraction::load(a.fingerprint(), dir.path(), ro);
  CHECK(b.fingerprint() == a.fingerprint());
  CHECK(b.header_json() == header);
  CHECK(Abstraction::load(a.fingerprint_hex(), dir.path(), ro).fingerprint() == a.fingerprint());
  // A file under another fingerprint's name is refused; an absent one is an error, not an empty result.
  const Abstraction other(small_parts(6));
  std::filesystem::copy_file(cache_path(a.fingerprint(), dir.path()),
                             cache_path(other.fingerprint(), dir.path()));
  bool threw = false;
  try {
    Abstraction::load(other.fingerprint(), dir.path(), ro);
  } catch (const FormatError&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    Abstraction::load(std::string(64, 'e'), dir.path(), ro);
  } catch (const FormatError&) {
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    Abstraction::load("sha256:xyz", dir.path(), ro);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  // A failed write leaves no temporary file behind (the target is a directory, so the rename fails).
  std::filesystem::create_directories(dir / "target.gsabs" / "x");
  threw = false;
  try {
    a.write_file(dir / "target.gsabs");
  } catch (const std::exception&) {
    threw = true;
  }
  CHECK(threw);
  int stray = 0;
  for (const auto& e : std::filesystem::directory_iterator(dir.path()))
    stray += e.path().filename().string().find(".tmp-") != std::string::npos;
  CHECK_EQ(stray, 0);
}

TEST(abs_full_size_lookups) {
  AbstractionParts p;
  const std::array<uint64_t, 3> n = {kFlopClasses, kTurnClasses, kRiverClasses};
  const std::array<uint32_t, 3> k = {1000, 997, 1009};
  for (int s = 0; s < 3; ++s) {
    auto& sp = p.streets[size_t(s)];
    sp.buckets = k[size_t(s)];
    sp.table.resize(n[size_t(s)]);
    for (uint64_t i = 0; i < n[size_t(s)]; ++i)
      sp.table[i] = uint16_t((i * 2654435761ull >> 7) % k[size_t(s)]);
    sp.centroid_dim = s == 2 ? 8 : 48;
    sp.centroids.assign(size_t(sp.buckets) * sp.centroid_dim, 0);
    sp.stats.assign(sp.buckets, {1, 1});
  }
  p.ochs_k = 8;
  p.ochs_centres.assign(8 * kHistBins, 0);
  const Abstraction a(std::move(p));
  std::mt19937_64 rng(5);
  std::array<uint8_t, 4> perm{0, 1, 2, 3};
  for (int t = 0; t < 3000; ++t) {
    const std::vector<Card> c = random_cards(rng, 7);
    const Hole h{c[0], c[1]};
    const std::span<const Card> board(c.data() + 2, 5);
    const auto sb = a.street_buckets(h, board);
    for (int nb = 3; nb <= 5; ++nb) {
      const uint64_t idx = hand_indexer(nb).index(std::span<const Card>(c.data(), size_t(nb) + 2));
      CHECK_EQ(sb[size_t(nb - 3)], a.bucket_of_index(Street(nb - 2), idx));
      CHECK_EQ(a.bucket(Hole{c[1], c[0]}, board.first(size_t(nb))), sb[size_t(nb - 3)]);  // hole order
    }
    std::shuffle(perm.begin(), perm.end(), rng);
    auto pc = [&](Card x) { return make_card(rank_of(x), perm[size_t(suit_of(x))]); };
    // Permuted suits, and another card order within the flop: the same buckets.
    const std::vector<Card> pb2{pc(c[4]), pc(c[2]), pc(c[3]), pc(c[5]), pc(c[6])};
    CHECK(a.street_buckets(Hole{pc(c[0]), pc(c[1])}, pb2) == sb);
  }
  std::vector<uint16_t> out(kNumCombos);
  const std::vector<Card> b = random_cards(rng, 4);
  a.board_buckets(b, out);
  int blocked = 0;
  for (int ci = 0; ci < kNumCombos; ++ci) {
    const Hole h = combo_hole(ci);
    if (out[size_t(ci)] == kNoBucket) {
      ++blocked;
      continue;
    }
    CHECK_EQ(out[size_t(ci)], a.bucket(h, b));
  }
  CHECK_EQ(blocked, kNumCombos - 1128);  // C(48,2) live combos on a 4-card board
}

TEST(abs_suit_orbit_size) {
  // The self-checks' independent orbit size equals the indexer's multiplicity on every street.
  std::mt19937_64 rng(17);
  std::array<uint64_t, 4> sum_by_size{};
  for (int t = 0; t < 3000; ++t) {
    const std::vector<Card> c = random_cards(rng, 7);
    const int nb = 3 + t % 3;
    const RoundIndexer& ix = hand_indexer(nb);
    const CanonicalResult cr = ix.unindex(ix.index(std::span<const Card>(c.data(), size_t(nb) + 2)));
    const uint32_t m = suit_orbit_size(Hole{c[0], c[1]}, std::span<const Card>(c.data() + 2, size_t(nb)));
    CHECK_EQ(m, cr.multiplicity);
    CHECK_EQ(m, suit_orbit_size(Hole{cr.canonical[0], cr.canonical[1]},
                                std::span<const Card>(cr.canonical.data() + 2, size_t(nb))));
    sum_by_size[size_t(m == 24 ? 0 : m == 12 ? 1 : m == 6 ? 2 : 3)] += 1;
  }
  CHECK(sum_by_size[0] > 0 && sum_by_size[1] > 0);  // both common orbit sizes were exercised
  // Five cards of one suit: only the choice of that suit matters.
  const std::array<Card, 3> clubs{make_card(12, 0), make_card(7, 0), make_card(2, 0)};
  CHECK_EQ(suit_orbit_size(Hole{make_card(0, 0), make_card(1, 0)}, clubs), 4u);  // all five cards suited
}

TEST(abs_canonical_flops) {
  const auto& flops = canonical_flops();
  CHECK_EQ(flops.size(), size_t(kFlopBoardClasses));
  uint32_t total = 0;
  for (const auto& f : flops) total += f.multiplicity;
  CHECK_EQ(total, 22100u);
  std::vector<uint32_t> seen(kFlopBoardClasses, 0);
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b)
      for (int c = b + 1; c < 52; ++c) {
        const std::array<Card, 3> f{Card(a), Card(b), Card(c)};
        const CanonicalFlop cf = canonical_flop(f);
        ++seen[cf.id];
        // The suit permutation maps the flop onto its class representative.
        std::array<Card, 3> m{};
        for (int i = 0; i < 3; ++i)
          m[size_t(i)] = make_card(rank_of(f[size_t(i)]), cf.suit_perm[size_t(suit_of(f[size_t(i)]))]);
        std::sort(m.begin(), m.end(), std::greater<>());
        CHECK(m == flops[cf.id].cards);
      }
  for (uint32_t i = 0; i < kFlopBoardClasses; ++i) CHECK_EQ(seen[i], uint32_t(flops[i].multiplicity));
}

TEST(abs_ladder_presets) {
  // The §5.2 bucket ladder (preflop_scope.md; b10000 / b20000 added by MC11b): every preset has the same
  // settings but k, so the Lloyd sample per bucket stays 8,192 from k = 512 on and the rungs differ only in B.
  const BuildConfig base = preset_config("b5000");
  const std::vector<std::pair<std::string, uint32_t>> ladder = {
      {"bringup", 200}, {"b500", 500},     {"default", 1000},   {"b2000", 2000},
      {"b5000", 5000},  {"b10000", 10000}, {"b20000", 20000}};
  for (const auto& [name, k] : ladder) {
    const BuildConfig c = preset_config(name);
    CHECK(c.preset == name);
    for (int s = 0; s < 3; ++s) CHECK_EQ(c.buckets[size_t(s)], k);
    CHECK(c.max_iters == base.max_iters);
    CHECK_EQ(c.seed, base.seed);
    CHECK_EQ(c.init_sample, base.init_sample);
    CHECK_EQ(c.lloyd_sample, base.lloyd_sample);
    CHECK_EQ(c.lloyd_per_bucket, base.lloyd_per_bucket);
    CHECK_EQ(c.ochs_clusters, base.ochs_clusters);
    CHECK(k < kNoBucket);  // bucket ids stay below the u16 "blocked" marker
  }
  bool threw = false;
  try {
    preset_config("b50000");
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(abs_build_marker_and_effective_preset) {
  // UA3: a build is named by its settings: the preset when every setting that shapes the tables is the preset's,
  // else "custom" (so a `--preset b2000 --seed 7` build leaves no b2000 marker for the app to show as building).
  BuildConfig c = preset_config("b2000");
  CHECK(effective_preset(c) == "b2000");
  c.check_samples = {0, 0, 0};  // the self-checks leave the tables as they are
  CHECK(effective_preset(c) == "b2000");
  const std::vector<std::function<void(BuildConfig&)>> departures = {
      [](BuildConfig& x) { x.seed = 7; },
      [](BuildConfig& x) { x.max_iters[1] = 5; },
      [](BuildConfig& x) { x.init_sample = 1000; },
      [](BuildConfig& x) { x.lloyd_sample = 0; },
      [](BuildConfig& x) { x.lloyd_per_bucket = 1; },
      [](BuildConfig& x) { x.hamerly = false; },
      [](BuildConfig& x) { x.buckets = {2000, 2000, 1000}; },
  };
  for (const auto& d : departures) {
    BuildConfig x = preset_config("b2000");
    d(x);
    CHECK(effective_preset(x) == "custom");
  }
  BuildConfig unknown;
  unknown.preset = "nope";
  CHECK(effective_preset(unknown) == "custom");

  // The marker: created, refreshed by its own heartbeat (no log needed), removed at the end; none for "custom".
  gs::test::ScopedTempDir tmp("abs_marker");
  const std::filesystem::path p = build_marker_path("b2000", tmp.path());
  {
    BuildMarker none("custom", tmp.path());
    CHECK(none.path().empty() && !std::filesystem::exists(build_marker_path("custom", tmp.path())));
  }
  {
    BuildMarker m("b2000", tmp.path(), std::chrono::milliseconds(20));
    CHECK(m.path() == p && std::filesystem::exists(p));
    const auto old = std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
    std::filesystem::last_write_time(p, old);
    bool refreshed = false;
    for (int i = 0; i < 200 && !refreshed; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      refreshed = std::filesystem::last_write_time(p) > old + std::chrono::minutes(30);
    }
    CHECK(refreshed);
  }
  CHECK(!std::filesystem::exists(p));
}
