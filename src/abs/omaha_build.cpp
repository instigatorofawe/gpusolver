// The offline Omaha abstraction pipeline (include/gpusolver/abs/omaha_build.hpp; docs/design/pl9.md §3-§4).
#include "gpusolver/abs/omaha_build.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>

#include "gpusolver/abs/omaha_features.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/merged_index.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs::cardabs {

namespace {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
namespace om = omaha;

double seconds_since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

uint64_t peak_rss() {
  struct rusage ru{};
  getrusage(RUSAGE_SELF, &ru);
#if defined(__APPLE__)
  return uint64_t(ru.ru_maxrss);
#else
  return uint64_t(ru.ru_maxrss) * 1024;
#endif
}

int workers_of(ThreadPool* pool) { return pool ? std::max(1, pool->num_threads()) : 1; }

template <class F>
void pfor(ThreadPool* pool, size_t n, size_t grain, F&& f) {
  if (n == 0) return;
  if (!pool || pool->num_threads() <= 1) {
    for (size_t b = 0; b < n; b += grain) f(b, std::min(n, b + grain), 0);
    return;
  }
  pool->parallel_for(0, n, grain, [&](size_t b, size_t e, int w) { f(b, e, w); });
}

// ---- k-means (u32 weights)

template <uint32_t D, Metric M>
inline uint64_t mval(const uint16_t* __restrict a, const uint16_t* __restrict b) {
  if constexpr (M == Metric::kEmdL1) {
    uint32_t s = 0;
    for (uint32_t i = 0; i < D; ++i) {
      const int32_t d = int32_t(a[i]) - int32_t(b[i]);
      s += uint32_t(d < 0 ? -d : d);
    }
    return s;
  } else {
    uint64_t s = 0;
    for (uint32_t i = 0; i < D; ++i) {
      const int64_t d = int64_t(a[i]) - int64_t(b[i]);
      s += uint64_t(d * d);
    }
    return s;
  }
}

template <uint32_t D, Metric M>
uint32_t nearest(const uint16_t* p, const uint16_t* centres, uint32_t begin, uint32_t end, uint64_t* best_out) {
  uint64_t best = std::numeric_limits<uint64_t>::max();
  uint32_t a = begin;
  for (uint32_t c = begin; c < end; ++c) {
    const uint64_t v = mval<D, M>(p, centres + size_t(c) * D);
    if (v < best) {
      best = v;
      a = c;
    }
  }
  if (best_out) *best_out = best;
  return a;
}

template <uint32_t D, Metric M>
KMeansResult run_kmeans(std::span<const uint16_t> pts, std::span<const uint32_t> w, const OmahaKMeansConfig& cfg,
                        ThreadPool* pool) {
  constexpr size_t kChunk = 4096;
  const uint64_t n = w.size();
  const uint32_t k = cfg.k;
  const int nw = workers_of(pool);
  auto pt = [&](uint64_t i) { return pts.data() + i * D; };
  KMeansResult r;
  r.k = k;
  r.dim = D;
  std::vector<uint16_t> C(size_t(k) * D, 0);
  auto ct = [&](uint32_t c) { return C.data() + size_t(c) * D; };
  const auto t0 = Clock::now();
  // k-means++ on a seeded sample.
  {
    const uint64_t S = cfg.init_sample == 0 ? n : std::min<uint64_t>(cfg.init_sample, n);
    std::vector<uint64_t> idx(S);
    for (uint64_t j = 0; j < S; ++j) idx[j] = S == n ? j : counter_random(cfg.seed, 1, j) % n;
    uint64_t W = 0;
    for (uint64_t j = 0; j < S; ++j) W += w[idx[j]];
    {
      uint64_t rr = counter_random(cfg.seed, 2, 0) % W;
      uint64_t j = 0;
      while (rr >= w[idx[j]]) rr -= w[idx[j++]];
      std::copy_n(pt(idx[j]), D, ct(0));
    }
    std::vector<uint64_t> md(S);
    pfor(pool, S, kChunk, [&](size_t b, size_t e, int) {
      for (size_t j = b; j < e; ++j) md[j] = mval<D, M>(pt(idx[j]), ct(0));
    });
    const size_t nchunks = (S + kChunk - 1) / kChunk;
    std::vector<u128> part(nchunks);
    auto weight = [&](uint64_t j) -> u128 {
      const u128 m = md[j];
      return u128(w[idx[j]]) * (M == Metric::kEmdL1 ? m * m : m);
    };
    for (uint32_t c = 1; c < k; ++c) {
      pfor(pool, nchunks, 1, [&](size_t b, size_t e, int) {
        for (size_t q = b; q < e; ++q) {
          u128 s = 0;
          const uint64_t lo = q * kChunk, hi = std::min<uint64_t>(S, lo + kChunk);
          for (uint64_t j = lo; j < hi; ++j) s += weight(j);
          part[q] = s;
        }
      });
      u128 total = 0;
      for (const u128 p : part) total += p;
      uint64_t pick = idx[0];
      if (total != 0) {
        const u128 r128 = (u128(counter_random(cfg.seed, 3, 2 * uint64_t(c))) << 64) |
                          counter_random(cfg.seed, 3, 2 * uint64_t(c) + 1);
        u128 rr = r128 % total;
        size_t q = 0;
        while (rr >= part[q]) rr -= part[q++];
        uint64_t j = q * kChunk;
        for (;; ++j) {
          const u128 wj = weight(j);
          if (rr < wj) break;
          rr -= wj;
        }
        pick = idx[j];
      }
      std::copy_n(pt(pick), D, ct(c));
      pfor(pool, S, kChunk, [&](size_t b, size_t e, int) {
        for (size_t j = b; j < e; ++j) md[j] = std::min(md[j], mval<D, M>(pt(idx[j]), ct(c)));
      });
    }
  }
  r.init_seconds = seconds_since(t0);
  const auto t1 = Clock::now();
  std::vector<uint16_t> asg(n, 0);
  std::vector<uint64_t> changed(size_t(nw) * 16);
  const size_t stride = size_t(k) * (D + 1);
  std::vector<uint64_t> acc(size_t(nw) * stride);
  for (bool first = true;; first = false) {
    std::fill(changed.begin(), changed.end(), 0);
    pfor(pool, n, kChunk, [&](size_t b, size_t e, int wk) {
      uint64_t ch = 0;
      for (size_t i = b; i < e; ++i) {
        const uint32_t a = nearest<D, M>(pt(i), C.data(), 0, k, nullptr);
        if (first || a != asg[i]) {
          ++ch;
          asg[i] = uint16_t(a);
        }
      }
      changed[size_t(wk) * 16] += ch;
    });
    KMeansIter it;
    for (int wk = 0; wk < nw; ++wk) it.changed += changed[size_t(wk) * 16];
    it.distance_evals = n * k;
    r.trace.push_back(it);
    if (!first && it.changed == 0) {
      r.converged = true;
      break;
    }
    if (r.iterations >= cfg.max_iters) break;
    // Update: rounded weighted means; empty clusters reseeded at the farthest points.
    std::fill(acc.begin(), acc.end(), 0);
    pfor(pool, n, kChunk, [&](size_t b, size_t e, int wk) {
      uint64_t* a = acc.data() + size_t(wk) * stride;
      for (size_t i = b; i < e; ++i) {
        uint64_t* row = a + size_t(asg[i]) * (D + 1);
        const uint64_t wi = w[i];
        const uint16_t* p = pt(i);
        for (uint32_t d = 0; d < D; ++d) row[d] += wi * p[d];
        row[D] += wi;
      }
    });
    for (int wk = 1; wk < nw; ++wk)
      for (size_t j = 0; j < stride; ++j) acc[j] += acc[size_t(wk) * stride + j];
    std::vector<uint64_t> taken;
    for (uint32_t c = 0; c < k; ++c) {
      const uint64_t* row = acc.data() + size_t(c) * (D + 1);
      const uint64_t m = row[D];
      if (m != 0) {
        for (uint32_t d = 0; d < D; ++d) ct(c)[d] = uint16_t((row[d] + m / 2) / m);
      }
    }
    for (uint32_t c = 0; c < k; ++c) {
      if (acc[size_t(c) * (D + 1) + D] != 0) continue;
      // Farthest point from its own (updated) centre, lowest index on ties, not yet taken.
      uint64_t bv = 0, bi = std::numeric_limits<uint64_t>::max();
      for (uint64_t i = 0; i < n; ++i) {
        const uint64_t v = mval<D, M>(pt(i), ct(asg[i]));
        if (bi == std::numeric_limits<uint64_t>::max() || v > bv) {
          if (std::find(taken.begin(), taken.end(), i) != taken.end()) continue;
          bv = v;
          bi = i;
        }
      }
      if (bi == std::numeric_limits<uint64_t>::max()) break;
      taken.push_back(bi);
      std::copy_n(pt(bi), D, ct(c));
      ++r.reseeds;
    }
    ++r.iterations;
  }
  r.lloyd_seconds = seconds_since(t1);
  // Mass and inertia of the final assignment.
  std::vector<uint64_t> mass(size_t(nw) * k, 0);
  std::vector<u128> inert(size_t(nw), 0);
  pfor(pool, n, kChunk, [&](size_t b, size_t e, int wk) {
    u128 s = 0;
    for (size_t i = b; i < e; ++i) {
      mass[size_t(wk) * k + asg[i]] += w[i];
      s += u128(w[i]) * mval<D, M>(pt(i), ct(asg[i]));
    }
    inert[size_t(wk)] += s;
  });
  r.mass.assign(k, 0);
  for (int wk = 0; wk < nw; ++wk)
    for (uint32_t c = 0; c < k; ++c) r.mass[c] += mass[size_t(wk) * k + c];
  for (const u128 v : inert) r.inertia += v;
  r.empty = uint32_t(std::count(r.mass.begin(), r.mass.end(), uint64_t(0)));
  r.centres = std::move(C);
  r.assignment = std::move(asg);
  return r;
}

uint32_t nearest_in(uint32_t dim, const uint16_t* p, const uint16_t* centres, uint32_t begin, uint32_t end) {
  if (dim == 8) return nearest<8, Metric::kL2>(p, centres, begin, end, nullptr);
  return nearest<48, Metric::kEmdL1>(p, centres, begin, end, nullptr);
}

// Mismatches between one covered board's table entries and the nearest centre within each class's cell of the
// recomputed features `bp` (omaha_check_assignment; `pos` = the board's coverage position).
uint64_t assignment_mismatches(const OmahaStreetPart& p, uint64_t pos, const uint16_t* slice,
                               const om::BoardPoints& bp) {
  if (bp.dim != p.dim) throw std::logic_error("assignment check: feature dimension differs from the centroids");
  const uint32_t dim = p.dim;
  const std::array<uint32_t, 2>* cells = p.cells.data() + (p.board_local ? pos * kOmahaCells : 0);
  const uint16_t* C = p.centroids.data() + (p.board_local ? pos * p.buckets_per_board * dim : 0);
  const uint32_t rows = p.board_local ? p.buckets_per_board : p.buckets;
  uint64_t bad = 0;
  for (uint32_t l = 0; l < bp.classes; ++l) {
    const auto& cl = cells[bp.cell[l]];
    const uint16_t* x = bp.points.data() + size_t(l) * dim;
    const uint32_t want = cl[1] > 0 ? nearest_in(dim, x, C, cl[0], cl[0] + cl[1]) : nearest_in(dim, x, C, 0, rows);
    bad += slice[l] != want;
  }
  return bad;
}

om::FeatureConfig feature_config_of(const OmahaAbstraction& a) {
  const json f = json::parse(a.parts().features_json, nullptr, false);
  if (f.is_discarded() || !f.is_object() || !f.contains("flop_runouts") || !f.contains("runout_seed") ||
      !f["flop_runouts"].is_number_unsigned() || !f["runout_seed"].is_string())
    throw std::runtime_error("assignment check: the file's features header has no flop_runouts / runout_seed");
  om::FeatureConfig fc;
  fc.hole_cards = a.hole_cards();
  fc.flop_runouts = f["flop_runouts"].get<uint32_t>();
  fc.seed = std::stoull(f["runout_seed"].get<std::string>());
  return fc;
}

// ---- Coverage

struct Coverage {
  bool all = true;
  std::vector<uint64_t> list;  // ascending; materialized for all as well (board order of the build)
};

std::vector<uint64_t> sorted_unique(std::vector<uint64_t> v) {
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
  return v;
}

std::string u128s(u128 v) { return u128_string(v); }

struct Built {
  OmahaStreetPart part;
  json clustering;
};

struct Ctx {
  const OmahaBuildConfig& cfg;
  ThreadPool* pool;
  const OmahaBuildLog& log;
  om::FeatureConfig fc;
  std::vector<std::unique_ptr<om::BoardFeaturizer>> fz;
  om::BoardFeaturizer& featurizer(int w) {
    if (!fz[size_t(w)]) fz[size_t(w)] = std::make_unique<om::BoardFeaturizer>(fc);
    return *fz[size_t(w)];
  }
  void say(const std::string& s) const {
    if (log) log(s);
  }
};

uint32_t dim_of(Street s) { return s == Street::kRiver ? om::kRiverDim : om::kRunoutDim; }
Metric metric_of(Street s) { return s == Street::kRiver ? Metric::kL2 : Metric::kEmdL1; }

std::vector<uint64_t> slice_offsets(const MergedIndexer& mi, const std::vector<uint64_t>& list) {
  std::vector<uint64_t> so(list.size() + 1, 0);
  for (size_t i = 0; i < list.size(); ++i) so[i + 1] = so[i] + mi.classes_on_board(list[i]);
  return so;
}

KMeansResult cluster(uint32_t dim, std::span<const uint16_t> pts, std::span<const uint32_t> w,
                     const OmahaKMeansConfig& kc, ThreadPool* pool) {
  return omaha_kmeans(pts, dim, w, kc, pool);
}

// Global street (turn, river): fit on a board sample, then assign every covered board.
Built build_global(Ctx& ctx, Street s, uint32_t B, const Coverage& cov, OmahaStreetReport& rep) {
  const OmahaBuildConfig& cfg = ctx.cfg;
  const int n = int(s) + 2;
  const MergedIndexer& mi = merged_indexer(cfg.hole_cards, n);
  const uint32_t dim = dim_of(s);
  const std::vector<uint64_t>& L = cov.list;
  const std::vector<uint64_t> so = slice_offsets(mi, L);
  const uint64_t total = so.back();
  rep.boards = L.size();
  rep.classes = total;
  const uint64_t target = uint64_t(cfg.fit_per_bucket) * B;
  const bool fit_all = cfg.fit_per_bucket == 0 || total <= target;
  std::vector<size_t> fit;  // positions in L
  if (fit_all) {
    fit.resize(L.size());
    for (size_t i = 0; i < L.size(); ++i) fit[i] = i;
  } else {
    std::vector<std::pair<uint64_t, size_t>> key(L.size());
    for (size_t i = 0; i < L.size(); ++i) key[i] = {counter_random(cfg.seed, 0x5EED0000ull + uint64_t(s), L[i]), i};
    std::sort(key.begin(), key.end());
    uint64_t cum = 0;
    for (const auto& [kk, i] : key) {
      if (cum >= target) break;
      fit.push_back(i);
      cum += so[i + 1] - so[i];
    }
    std::sort(fit.begin(), fit.end());
  }
  ctx.say(std::string(street_name(s)) + ": features of " + std::to_string(fit.size()) + " fit boards (" +
          std::to_string(L.size()) + " covered)");
  auto t0 = Clock::now();
  std::vector<om::BoardPoints> fp(fit.size());
  pfor(ctx.pool, fit.size(), 1, [&](size_t b, size_t e, int wk) {
    for (size_t j = b; j < e; ++j) ctx.featurizer(wk).run(s, L[fit[j]], fp[j]);
  });
  rep.seconds_features = seconds_since(t0);
  rep.fit_boards = fit.size();
  // Points per cell, in board order.
  std::array<uint64_t, 8> mass{}, npts{};
  for (const auto& bp : fp)
    for (uint32_t l = 0; l < bp.classes; ++l) {
      mass[bp.cell[l]] += bp.weight[l];
      ++npts[bp.cell[l]];
    }
  for (const uint64_t c : npts) rep.fit_classes += c;
  const std::array<uint32_t, 8> kc = omaha_split_budget(B, mass, npts);
  OmahaStreetPart part;
  part.dim = dim;
  part.cells.resize(kOmahaCells);
  uint32_t base = 0;
  for (int c = 0; c < kOmahaCells; ++c) {
    part.cells[size_t(c)] = {base, kc[size_t(c)]};
    base += kc[size_t(c)];
  }
  part.buckets = base;
  part.centroids.assign(size_t(base) * dim, 0);
  json cells = json::array();
  t0 = Clock::now();
  for (int c = 0; c < kOmahaCells; ++c) {
    json jc = {{"cell", c}, {"k", kc[size_t(c)]}, {"base", part.cells[size_t(c)][0]}, {"fit_points", npts[size_t(c)]},
               {"fit_mass", std::to_string(mass[size_t(c)])}};
    if (kc[size_t(c)] > 0) {
      std::vector<uint16_t> pts;
      std::vector<uint32_t> w;
      pts.reserve(npts[size_t(c)] * dim);
      w.reserve(npts[size_t(c)]);
      for (const auto& bp : fp)
        for (uint32_t l = 0; l < bp.classes; ++l)
          if (bp.cell[l] == c) {
            pts.insert(pts.end(), bp.points.begin() + ptrdiff_t(size_t(l) * dim),
                       bp.points.begin() + ptrdiff_t(size_t(l + 1) * dim));
            w.push_back(bp.weight[l]);
          }
      OmahaKMeansConfig kcfg;
      kcfg.k = kc[size_t(c)];
      kcfg.metric = metric_of(s);
      kcfg.seed = counter_random(cfg.seed, 0xC0FFEE00ull + 16 * uint64_t(s) + uint64_t(c), 0);
      kcfg.max_iters = cfg.max_iters;
      kcfg.init_sample = cfg.init_sample;
      const KMeansResult r = cluster(dim, pts, w, kcfg, ctx.pool);
      std::copy(r.centres.begin(), r.centres.end(),
                part.centroids.begin() + ptrdiff_t(size_t(part.cells[size_t(c)][0]) * dim));
      jc["seed"] = std::to_string(kcfg.seed);
      jc["iterations"] = r.iterations;
      jc["converged"] = r.converged;
      jc["inertia"] = u128s(r.inertia);
      jc["empty"] = r.empty;
      jc["reseeds"] = r.reseeds;
      ctx.say(std::string(street_name(s)) + ": cell " + std::to_string(c) + " k " + std::to_string(kcfg.k) +
              " points " + std::to_string(w.size()) + " iterations " + std::to_string(r.iterations));
    }
    cells.push_back(jc);
  }
  rep.seconds_kmeans = seconds_since(t0);
  // Assignment of every covered board.
  t0 = Clock::now();
  part.table.assign(total, 0);
  const int nw = workers_of(ctx.pool);
  std::vector<std::vector<OmahaBucketStat>> st(static_cast<size_t>(nw), std::vector<OmahaBucketStat>(base));
  if (!fit_all) fp.clear();
  pfor(ctx.pool, L.size(), 1, [&](size_t b, size_t e, int wk) {
    om::BoardPoints local;
    for (size_t i = b; i < e; ++i) {
      const om::BoardPoints* bp = &local;
      if (fit_all)
        bp = &fp[i];
      else
        ctx.featurizer(wk).run(s, L[i], local);
      uint16_t* t = part.table.data() + so[i];
      // A class whose cell got no bucket (no fit point in that cell: reduced or tiny fits only) goes to the
      // nearest centre of the whole street, so its bucket lies in another cell's range (pl9.md §4.4).
      for (uint32_t l = 0; l < bp->classes; ++l) {
        const auto& cl = part.cells[bp->cell[l]];
        const uint32_t a = cl[1] > 0 ? nearest_in(dim, bp->points.data() + size_t(l) * dim, part.centroids.data(),
                                                  cl[0], cl[0] + cl[1])
                                     : nearest_in(dim, bp->points.data() + size_t(l) * dim, part.centroids.data(), 0,
                                                  base);
        t[l] = uint16_t(a);
        OmahaBucketStat& x = st[size_t(wk)][a];
        x.mass += bp->weight[l];
        x.eq_sum += uint64_t(bp->weight[l]) * bp->eq[l];
      }
    }
  });
  part.stats.assign(base, {});
  for (const auto& sw : st)
    for (uint32_t a = 0; a < base; ++a) {
      part.stats[a].mass += sw[a].mass;
      part.stats[a].eq_sum += sw[a].eq_sum;
    }
  rep.seconds_assign = seconds_since(t0);
  for (const auto& x : part.stats) rep.buckets_used += x.mass != 0;
  part.all_boards = cov.all;
  if (!cov.all) part.coverage = L;
  Built out;
  out.part = std::move(part);
  out.clustering = {{"scope", "global"},
                    {"budget", B},
                    {"metric", metric_name(metric_of(s))},
                    {"dim", dim},
                    {"fit_boards", fit.size()},
                    {"fit_classes", rep.fit_classes},
                    {"fit_target", target},
                    {"fit_all", fit_all},
                    {"fit_seed_stream", "counter_random(seed, 0x5EED0000 + street, board class)"},
                    {"cells", cells}};
  return out;
}

// Board-local street (flop): one clustering per covered board.
Built build_local(Ctx& ctx, Street s, uint32_t B, const Coverage& cov, OmahaStreetReport& rep) {
  const OmahaBuildConfig& cfg = ctx.cfg;
  const int n = int(s) + 2;
  const MergedIndexer& mi = merged_indexer(cfg.hole_cards, n);
  const uint32_t dim = dim_of(s);
  const std::vector<uint64_t>& L = cov.list;
  const std::vector<uint64_t> so = slice_offsets(mi, L);
  rep.boards = L.size();
  rep.classes = so.back();
  OmahaStreetPart part;
  part.board_local = true;
  part.buckets_per_board = B;
  part.dim = dim;
  part.table.assign(so.back(), 0);
  part.centroids.assign(L.size() * B * dim, 0);
  part.cells.assign(L.size() * kOmahaCells, {0, 0});
  part.stats.assign(L.size() * B, {});
  std::vector<uint32_t> iters(L.size(), 0), conv(L.size(), 0), used(L.size(), 0), unsampled(L.size(), 0);
  std::vector<u128> inert(L.size(), 0);
  const auto t0 = Clock::now();
  pfor(ctx.pool, L.size(), 1, [&](size_t b, size_t e, int wk) {
    om::BoardPoints bp;
    for (size_t i = b; i < e; ++i) {
      ctx.featurizer(wk).run(s, L[i], bp);
      unsampled[i] = bp.unsampled;
      std::array<uint64_t, 8> mass{}, npts{};
      for (uint32_t l = 0; l < bp.classes; ++l) {
        mass[bp.cell[l]] += bp.weight[l];
        ++npts[bp.cell[l]];
      }
      const std::array<uint32_t, 8> kc = omaha_split_budget(B, mass, npts);
      uint32_t base = 0;
      uint16_t* t = part.table.data() + so[i];
      for (int c = 0; c < kOmahaCells; ++c) {
        part.cells[i * kOmahaCells + size_t(c)] = {base, kc[size_t(c)]};
        if (kc[size_t(c)] == 0) continue;
        std::vector<uint16_t> pts;
        std::vector<uint32_t> w, back;
        for (uint32_t l = 0; l < bp.classes; ++l)
          if (bp.cell[l] == c) {
            pts.insert(pts.end(), bp.points.begin() + ptrdiff_t(size_t(l) * dim),
                       bp.points.begin() + ptrdiff_t(size_t(l + 1) * dim));
            w.push_back(bp.weight[l]);
            back.push_back(l);
          }
        OmahaKMeansConfig kcfg;
        kcfg.k = kc[size_t(c)];
        kcfg.metric = metric_of(s);
        kcfg.seed = counter_random(cfg.seed, 0xF10F0000ull + uint64_t(c), L[i]);
        kcfg.max_iters = cfg.max_iters;
        kcfg.init_sample = cfg.init_sample;
        const KMeansResult r = cluster(dim, pts, w, kcfg, nullptr);
        std::copy(r.centres.begin(), r.centres.end(),
                  part.centroids.begin() + ptrdiff_t((i * B + base) * dim));
        for (size_t j = 0; j < back.size(); ++j) {
          const uint32_t a = base + r.assignment[j];
          t[back[j]] = uint16_t(a);
          OmahaBucketStat& x = part.stats[i * B + a];
          x.mass += bp.weight[back[j]];
          x.eq_sum += uint64_t(bp.weight[back[j]]) * bp.eq[back[j]];
        }
        iters[i] += r.iterations;
        conv[i] += r.converged ? 1 : 0;
        inert[i] += r.inertia;
        base += kc[size_t(c)];
      }
      used[i] = base;
    }
  });
  rep.seconds_features = seconds_since(t0);  // features and k-means together (one task per board)
  for (const auto& x : part.stats) rep.buckets_used += x.mass != 0;
  uint64_t it_sum = 0, conv_sum = 0, cells_run = 0, unsampled_sum = 0;
  u128 inert_sum = 0;
  for (size_t i = 0; i < L.size(); ++i) {
    it_sum += iters[i];
    unsampled_sum += unsampled[i];
    conv_sum += conv[i];
    inert_sum += inert[i];
    for (int c = 0; c < kOmahaCells; ++c) cells_run += part.cells[i * kOmahaCells + size_t(c)][1] > 0;
  }
  part.all_boards = cov.all;
  if (!cov.all) part.coverage = L;
  Built out;
  out.part = std::move(part);
  out.clustering = {{"scope", "board"},
                    {"budget_per_board", B},
                    {"metric", metric_name(metric_of(s))},
                    {"dim", dim},
                    {"boards", L.size()},
                    {"kmeans_runs", cells_run},
                    {"kmeans_converged", conv_sum},
                    {"iterations_total", it_sum},
                    {"inertia", u128s(inert_sum)},
                    {"unsampled_classes", unsampled_sum},
                    {"seed_derivation", "counter_random(seed, 0xF10F0000 + cell, board class)"}};
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------

std::array<uint32_t, 8> omaha_split_budget(uint32_t budget, const std::array<uint64_t, 8>& mass,
                                           const std::array<uint64_t, 8>& points) {
  std::array<uint32_t, 8> k{};
  uint64_t M = 0, P = 0;
  int nonempty = 0;
  for (int c = 0; c < 8; ++c)
    if (points[size_t(c)] > 0) {
      ++nonempty;
      M += mass[size_t(c)];
      P += points[size_t(c)];
    }
  if (nonempty == 0) return k;
  if (budget < uint32_t(nonempty)) throw std::invalid_argument("split_budget: fewer buckets than non-empty cells");
  const uint64_t target = std::min<uint64_t>(budget, P);
  std::array<uint64_t, 8> rem{};
  uint64_t sum = 0;
  for (int c = 0; c < 8; ++c) {
    if (points[size_t(c)] == 0) continue;
    const u128 q = u128(budget) * mass[size_t(c)];
    const uint64_t f = M ? uint64_t(q / M) : 0;
    rem[size_t(c)] = M ? uint64_t(q % M) : 0;
    k[size_t(c)] = uint32_t(std::min<uint64_t>(std::max<uint64_t>(1, f), points[size_t(c)]));
    sum += k[size_t(c)];
  }
  std::array<int, 8> up{0, 1, 2, 3, 4, 5, 6, 7};
  std::stable_sort(up.begin(), up.end(), [&](int a, int b) { return rem[size_t(a)] > rem[size_t(b)]; });
  while (sum < target) {
    for (const int c : up) {
      if (sum == target) break;
      if (points[size_t(c)] == 0 || k[size_t(c)] >= points[size_t(c)]) continue;
      ++k[size_t(c)];
      ++sum;
    }
  }
  std::array<int, 8> down{7, 6, 5, 4, 3, 2, 1, 0};
  std::stable_sort(down.begin(), down.end(), [&](int a, int b) { return rem[size_t(a)] < rem[size_t(b)]; });
  while (sum > target) {
    for (const int c : down) {
      if (sum == target) break;
      if (k[size_t(c)] <= 1) continue;
      --k[size_t(c)];
      --sum;
    }
  }
  return k;
}

KMeansResult omaha_kmeans(std::span<const uint16_t> points, uint32_t dim, std::span<const uint32_t> weights,
                          const OmahaKMeansConfig& cfg, ThreadPool* pool) {
  if (dim != 8 && dim != 48) throw std::invalid_argument("omaha_kmeans: dimension 8 or 48");
  const uint64_t n = weights.size();
  if (n == 0 || points.size() != n * dim) throw std::invalid_argument("omaha_kmeans: points and weights disagree");
  if (cfg.k < 1 || cfg.k > 65535 || cfg.k > n) throw std::invalid_argument("omaha_kmeans: k must be in [1, min(n, 65535)]");
  for (const uint32_t w : weights)
    if (w == 0) throw std::invalid_argument("omaha_kmeans: zero weight");
  if (dim == 8)
    return cfg.metric == Metric::kL2 ? run_kmeans<8, Metric::kL2>(points, weights, cfg, pool)
                                     : run_kmeans<8, Metric::kEmdL1>(points, weights, cfg, pool);
  return cfg.metric == Metric::kL2 ? run_kmeans<48, Metric::kL2>(points, weights, cfg, pool)
                                   : run_kmeans<48, Metric::kEmdL1>(points, weights, cfg, pool);
}

uint32_t omaha_brute_force_hs2(const HoleCards& hole, std::span<const Card> board5, uint32_t* opponents) {
  CardMask dead = hole.mask();
  for (const Card c : board5) dead |= CardMask{1} << c;
  const HandRank mine = evaluate_omaha(hole.cards(), board5);
  uint32_t hs2 = 0, opp = 0;
  HandSpace(hole.k).for_each_live(dead, [&](HandIndex, const HoleCards& o) {
    const HandRank r = evaluate_omaha(o.cards(), board5);
    hs2 += r < mine ? 2u : r == mine ? 1u : 0u;
    ++opp;
  });
  if (opponents) *opponents = opp;
  return hs2;
}

OmahaBruteRiver omaha_brute_force_river(const HoleCards& hole, std::span<const Card> board5, bool full) {
  if (board5.size() != 5) throw std::invalid_argument("omaha_brute_force_river: 5 board cards");
  CardMask bm = 0;
  for (const Card c : board5) bm |= CardMask{1} << c;
  const CardMask hm = hole.mask();
  if (hm & bm) throw std::invalid_argument("omaha_brute_force_river: hole cards on the board");
  const HandRank mine = evaluate_omaha(hole.cards(), board5);
  OmahaBruteRiver out;
  std::vector<uint8_t> above(65536, 0);  // ranks of live hands above the hand's
  std::vector<HandRank> rank;
  std::vector<CardMask> mask;
  HandSpace(hole.k).for_each_live(bm, [&](HandIndex, const HoleCards& o) {
    const HandRank r = evaluate_omaha(o.cards(), board5);
    if (r > mine) above[r] = 1;
    if (full) {
      rank.push_back(r);
      mask.push_back(o.mask());
    }
    if (o.mask() & hm) return;
    ++out.opponents;
    out.hs2 += r < mine ? 2u : r == mine ? 1u : 0u;
  });
  for (const uint8_t a : above) out.nut += a;
  if (!full) return out;
  std::vector<HandRank> sorted = rank;
  std::sort(sorted.begin(), sorted.end(), std::greater<>());
  std::array<HandRank, 4> top_min{};
  for (int x = 0; x < 4; ++x) {
    const size_t need = (size_t(om::kTopPercent[size_t(x)]) * sorted.size() + 99) / 100;
    top_min[size_t(x)] = sorted[need - 1];
    out.top_size[size_t(x)] =
        uint32_t(std::count_if(rank.begin(), rank.end(), [&](HandRank r) { return r >= top_min[size_t(x)]; }));
  }
  for (size_t j = 0; j < rank.size(); ++j) {
    if (mask[j] & hm) continue;
    for (int x = 0; x < 4; ++x)
      if (rank[j] >= top_min[size_t(x)]) {
        ++out.top[size_t(x)];
        out.num[size_t(x)] += rank[j] < mine ? 2u : rank[j] == mine ? 1u : 0u;
      }
  }
  for (int x = 0; x < 4; ++x) out.blk[size_t(x)] = out.top_size[size_t(x)] - out.top[size_t(x)];
  return out;
}

OmahaAssignmentCheck omaha_check_assignment(const OmahaAbstraction& a, Street s, uint64_t board_class) {
  const int64_t pos = a.coverage_position(s, board_class);
  if (pos < 0)
    throw std::out_of_range(std::string("omaha_check_assignment: ") + street_name(s) + " board class " +
                            std::to_string(board_class) + " is not covered");
  om::BoardFeaturizer bf(feature_config_of(a));
  om::BoardPoints bp;
  bf.run(s, board_class, bp);
  const CanonicalResult cb = board_indexer(int(s) + 2).unindex(board_class);
  const OmahaBoard ob = a.prepare(cb.canonical);
  const OmahaStreetPart& p = a.parts().streets[size_t(slot(s))];
  OmahaAssignmentCheck r;
  r.boards = 1;
  r.classes = bp.classes;
  r.mismatches = assignment_mismatches(p, uint64_t(pos), ob.slice, bp);
  return r;
}

OmahaBuildConfig omaha_preset_config(const std::string& name) {
  OmahaBuildConfig c;
  c.preset = name;
  if (name == "plo4-v1" || name == "plo4-flop") return c;
  if (name == "plo4-bringup") {
    c.flop_buckets = 32;
    c.turn_buckets = 500;
    c.river_buckets = 500;
    c.flop_runouts = 128;
    c.max_iters = 50;
    return c;
  }
  throw std::invalid_argument("unknown Omaha preset " + name + " (plo4-v1, plo4-bringup, plo4-flop)");
}

std::array<std::vector<uint64_t>, 3> omaha_flop_closure(std::span<const std::array<Card, 3>> flops) {
  std::array<std::vector<uint64_t>, 3> out;
  for (const auto& f : flops) {
    out[0].push_back(board_indexer(3).index(f));
    CardMask m = 0;
    for (const Card c : f) m |= CardMask{1} << c;
    for (int a = 0; a < kNumCards; ++a) {
      if ((m >> a) & 1) continue;
      const std::array<Card, 4> t{f[0], f[1], f[2], Card(a)};
      out[1].push_back(board_indexer(4).index(t));
      for (int b = a + 1; b < kNumCards; ++b) {
        if ((m >> b) & 1) continue;
        const std::array<Card, 5> r{f[0], f[1], f[2], Card(a), Card(b)};
        out[2].push_back(board_indexer(5).index(r));
      }
    }
  }
  for (auto& v : out) v = sorted_unique(std::move(v));
  return out;
}

OmahaAbstraction build_omaha_abstraction(const OmahaBuildConfig& cfg, ThreadPool* pool, const OmahaBuildLog& log,
                                         OmahaBuildReport* report) {
  const auto t_all = Clock::now();
  if (!om::supported_hole_cards(cfg.hole_cards))
    throw std::invalid_argument("Omaha abstraction: hole cards 4 or 5 (PLO6 needs run-time features)");
  for (const uint32_t b : {cfg.flop_buckets, cfg.turn_buckets, cfg.river_buckets})
    if (b < uint32_t(kOmahaCells) || b > 65535) throw std::invalid_argument("Omaha abstraction: buckets must be 8..65535");
  const bool explicit_boards = !cfg.boards[0].empty() || !cfg.boards[1].empty() || !cfg.boards[2].empty();
  if (explicit_boards && !cfg.flops.empty()) throw std::invalid_argument("Omaha abstraction: flops and boards are exclusive");
  if (cfg.hole_cards == 5 && !explicit_boards && cfg.flops.empty())
    throw std::invalid_argument(
        "Omaha abstraction: PLO5 builds need reduced coverage (flops or boards); a full-size PLO5 build is about "
        "54 core-hours of features and 14 GB of tables (docs/design/pl9.md 1)");
  if (explicit_boards && (cfg.boards[0].empty() || cfg.boards[1].empty() || cfg.boards[2].empty()))
    throw std::invalid_argument("Omaha abstraction: explicit boards need all three streets");
  std::array<Coverage, 3> cov;
  if (!cfg.flops.empty()) {
    const auto cl = omaha_flop_closure(cfg.flops);
    for (int s = 0; s < 3; ++s) cov[size_t(s)] = {false, cl[size_t(s)]};
  } else if (explicit_boards) {
    for (int s = 0; s < 3; ++s) {
      cov[size_t(s)] = {false, sorted_unique(cfg.boards[size_t(s)])};
      for (const uint64_t b : cov[size_t(s)].list)
        if (b >= board_indexer(s + 3).total_classes()) throw std::invalid_argument("Omaha abstraction: board class");
    }
  } else {
    for (int s = 0; s < 3; ++s) {
      cov[size_t(s)].all = true;
      cov[size_t(s)].list.resize(board_indexer(s + 3).total_classes());
      for (uint64_t i = 0; i < cov[size_t(s)].list.size(); ++i) cov[size_t(s)].list[i] = i;
    }
  }
  Ctx ctx{cfg, pool, log, {cfg.hole_cards, cfg.flop_runouts, cfg.seed}, {}};
  ctx.fz.resize(size_t(workers_of(pool)));
  OmahaBuildReport rep;
  rep.threads = workers_of(pool);
  OmahaAbstractionParts parts;
  parts.hole_cards = cfg.hole_cards;
  json clustering;
  clustering["preset"] = cfg.preset;
  clustering["seed"] = std::to_string(cfg.seed);
  clustering["max_iters"] = cfg.max_iters;
  clustering["init_sample"] = cfg.init_sample;
  clustering["fit_per_bucket"] = cfg.fit_per_bucket;
  clustering["cells"] = "8 = nut class (4) x blocker class (2), docs/design/pl9.md 4.1";
  clustering["kmeans"] = "omaha_kmeans: u32 weights, k-means++ then Lloyd, integer means (pl9.md 4.3)";
  {
    Built r = build_global(ctx, Street::kRiver, cfg.river_buckets, cov[2], rep.streets[2]);
    parts.streets[2] = std::move(r.part);
    clustering["river"] = r.clustering;
  }
  {
    Built r = build_global(ctx, Street::kTurn, cfg.turn_buckets, cov[1], rep.streets[1]);
    parts.streets[1] = std::move(r.part);
    clustering["turn"] = r.clustering;
  }
  {
    Built r = build_local(ctx, Street::kFlop, cfg.flop_buckets, cov[0], rep.streets[0]);
    parts.streets[0] = std::move(r.part);
    clustering["flop"] = r.clustering;
  }
  // Brute-force self-checks on seeded samples (a failure throws: no file is written): every RiverKernel
  // quantity of a sampled hand on river boards, the whole 48-bin runout histogram (equity bins and nut classes)
  // of a sampled hand on turn and flop boards, and the table against recomputed features on one board per street.
  const auto t_chk = Clock::now();
  json checks;
  uint64_t failures = 0;
  {
    om::RiverKernel kern(cfg.hole_cards);
    const auto& L = cov[2].list;
    uint64_t bad = 0;
    for (uint32_t j = 0; j < cfg.check_samples[2] && !L.empty(); ++j) {
      const uint64_t bc = L[counter_random(cfg.seed, 0xC4EC0005ull, j) % L.size()];
      const CanonicalResult cb = board_indexer(5).unindex(bc);
      kern.run(cb.canonical, true);
      const size_t i = counter_random(cfg.seed, 0xC4EC0006ull, j) % kern.size();
      const OmahaBruteRiver ref = omaha_brute_force_river(kern.hand(i), cb.canonical, true);
      bool ok = ref.hs2 == kern.hs2(i) && ref.opponents == kern.opponents() && ref.nut == kern.nut(i);
      for (int x = 0; x < om::kTops; ++x)
        ok = ok && ref.top_size[size_t(x)] == kern.top_size(x) && ref.top[size_t(x)] == kern.top(i, x) &&
             ref.num[size_t(x)] == kern.num(i, x) && ref.blk[size_t(x)] == kern.blk(i, x);
      bad += !ok;
    }
    failures += bad;
    checks["river"] = {{"samples", cfg.check_samples[2]},
                       {"failures", bad},
                       {"what", "hs2, opponents, nut rank and top-x quantities of one hand vs enumeration"}};
  }
  for (const Street s : {Street::kTurn, Street::kFlop}) {
    const size_t si = size_t(slot(s));
    om::BoardFeaturizer bf(ctx.fc);
    const auto& L = cov[si].list;
    uint64_t bad = 0;
    for (uint32_t j = 0; j < cfg.check_samples[si] && !L.empty(); ++j) {
      const uint64_t bc = L[counter_random(cfg.seed, 0xC4EC0007ull + si, j) % L.size()];
      om::BoardPoints bp;
      bf.run(s, bc, bp);
      const CanonicalResult cb = board_indexer(int(s) + 2).unindex(bc);
      CardMask bm = 0;
      for (const Card c : cb.canonical) bm |= CardMask{1} << c;
      const HandSpace space(cfg.hole_cards);
      const uint64_t live = space.live_count(bm);
      const uint64_t pos = counter_random(cfg.seed, 0xC4EC0009ull + si, j) % live;
      HoleCards h;
      uint64_t q = 0;
      space.for_each_live(bm, [&](HandIndex, const HoleCards& x) {
        if (q++ == pos) h = x;
      });
      std::array<uint32_t, om::kRunoutDim> bins{};
      uint64_t hs_sum = 0, samples = 0;
      for (const auto& ro : bf.runouts(cb.canonical, bc)) {
        std::array<Card, 5> b5{};
        std::copy(cb.canonical.begin(), cb.canonical.end(), b5.begin());
        b5[cb.canonical.size()] = ro[0];
        if (s == Street::kFlop) b5[4] = ro[1];
        const CardMask rm = (CardMask{1} << ro[0]) | (s == Street::kFlop ? CardMask{1} << ro[1] : 0);
        if (h.mask() & rm) continue;
        const OmahaBruteRiver ref = omaha_brute_force_river(h, b5, false);
        ++bins[size_t(om::eq_bin(ref.hs2, ref.opponents))];
        ++bins[size_t(om::kEqBins + om::nut_class(ref.nut))];
        hs_sum += ref.hs2;
        ++samples;
      }
      const auto hist = bf.hand_hist(pos);
      bool ok = samples == bf.hand_samples(pos) && hs_sum == bf.hand_hs2_sum(pos);
      for (int d = 0; d < om::kRunoutDim; ++d) ok = ok && hist[size_t(d)] == bins[size_t(d)];
      bad += !ok;
    }
    failures += bad;
    checks[street_name(s)] = {
        {"samples", cfg.check_samples[si]},
        {"failures", bad},
        {"what", "runout histogram (40 equity bins, 8 nut classes) and hs2 sum of one hand vs enumeration"}};
  }
  {
    // The table against recomputed features: one seeded covered board per street.
    json jb = json::object();
    uint64_t classes = 0, bad = 0;
    om::BoardFeaturizer bf(ctx.fc);
    for (const Street s : kStreets) {
      const size_t si = size_t(slot(s));
      const auto& L = cov[si].list;
      const OmahaStreetPart& p = parts.streets[si];
      const uint64_t pos = counter_random(cfg.seed, 0xC4EC000Bull + si, 0) % L.size();
      om::BoardPoints bp;
      bf.run(s, L[pos], bp);
      const MergedIndexer& mi = merged_indexer(cfg.hole_cards, int(s) + 2);
      uint64_t off = 0;  // the board's first table entry
      if (cov[si].all)
        off = mi.board_offset(L[pos]);
      else
        for (uint64_t i = 0; i < pos; ++i) off += mi.classes_on_board(L[i]);
      if (off + bp.classes > p.table.size()) throw std::logic_error("assignment check: table slice");
      bad += assignment_mismatches(p, pos, p.table.data() + off, bp);
      classes += bp.classes;
      jb[street_name(s)] = std::to_string(L[pos]);
    }
    failures += bad;
    checks["assignment"] = {{"board_classes", jb},
                            {"classes", classes},
                            {"failures", bad},
                            {"what", "table entry = nearest centre in the class's cell of recomputed features"}};
  }
  checks["failures"] = failures;
  rep.seconds_checks = seconds_since(t_chk);
  if (failures) throw std::runtime_error("Omaha abstraction: " + std::to_string(failures) + " brute-force checks failed");
  json features;
  features["hole_cards"] = cfg.hole_cards;
  features["river"] = {{"dim", om::kRiverDim},
                       {"metric", "l2"},
                       {"coords",
                        "eq vs uniform; eq vs top 50/20/5 %; blocked share of top 20/5/1 %; nut score (16 - min(nut,16))/16"},
                       {"fixed_point", 65535}};
  json runout = {{"dim", om::kRunoutDim},
                 {"metric", "emd_l1"},
                 {"coords", "CDF of 40 river-equity bins; CDF of 8 river nut classes {0,1,2,3-4,5-8,9-16,17-32,33+}"},
                 {"fixed_point", 65535}};
  features["turn"] = runout;
  features["turn"]["runouts"] = "all 48 river cards";
  features["flop"] = runout;
  features["flop"]["runouts"] =
      cfg.flop_runouts == 0 ? std::string("all 1,176 turn-river pairs")
                            : std::to_string(cfg.flop_runouts) + " sampled turn-river pairs per flop";
  features["flop_runouts"] = cfg.flop_runouts;
  features["runout_seed"] = std::to_string(cfg.seed);
  features["top_percent"] = {50, 20, 5, 1};
  features["class_feature"] = "mixture over the class's raw hands on the canonical board; weight = hands x orbit";
  parts.features_json = features.dump();
  parts.clustering_json = clustering.dump();
  parts.checks_json = checks.dump();
  parts.provenance_json = cfg.provenance_json;
  OmahaAbstraction a(std::move(parts));
  rep.seconds_total = seconds_since(t_all);
  rep.peak_rss_bytes = peak_rss();
  if (report) *report = rep;
  return a;
}

}  // namespace gs::cardabs
