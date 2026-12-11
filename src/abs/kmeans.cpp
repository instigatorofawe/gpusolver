// Deterministic weighted k-means with Hamerly bounds (include/gpusolver/abs/kmeans.hpp; docs/design/mc9.md
// §3).
#include "gpusolver/abs/kmeans.hpp"

#include <atomic>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <stdexcept>

#include "gpusolver/abs/control.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs::cardabs {

namespace {

using Clock = std::chrono::steady_clock;

double seconds_since(Clock::time_point t0) {
  return std::chrono::duration<double>(Clock::now() - t0).count();
}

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

template <Metric M>
inline double dist_of(uint64_t v) {
  if constexpr (M == Metric::kEmdL1)
    return double(v);
  else
    return std::sqrt(double(v));
}

// Outward rounding to f32 (one ulp beyond round-to-nearest covers the f64 rounding of the input too).
inline float round_up(double x) { return std::nextafter(float(x), std::numeric_limits<float>::infinity()); }
inline float round_down(double x) {
  return std::nextafter(float(x), -std::numeric_limits<float>::infinity());
}

// Runs f(begin, end, worker) over [0, n) in chunks of `grain`, on the pool or inline.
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

int workers_of(ThreadPool* pool) { return pool ? std::max(1, pool->num_threads()) : 1; }

template <uint32_t D, Metric M>
class Runner {
 public:
  Runner(std::span<const uint16_t> pts, std::span<const uint8_t> w, const KMeansConfig& cfg, ThreadPool* pool,
         const KMeansLog& log)
      : x_(pts.data()),
        w_(w.data()),
        n_(w.size()),
        k_(cfg.k),
        cfg_(cfg),
        pool_(pool),
        log_(log),
        nw_(workers_of(pool)) {}

  // UA7: the sub-phase this k-means reports (control.hpp: base + 0 k-means++, + 1 Lloyd, + 2 final assignment).
  void report(int sub, double fraction) const {
    if (!ctl_ || base_ < 0) return;
    if (sub != sub_) {
      sub_ = sub;
      report_phase(ctl_, BuildPhase(base_ + sub));
    }
    report_fraction(ctl_, fraction);
  }

  KMeansResult run() {
    KMeansResult r;
    r.k = k_;
    r.dim = D;
    centres_.assign(size_t(k_) * D, 0);
    const auto t0 = Clock::now();
    report(0, 0.0);
    init_plus_plus();
    r.init_seconds = seconds_since(t0);
    const auto t1 = Clock::now();
    lloyd(r);
    r.lloyd_seconds = seconds_since(t1);
    finish(r);
    r.centres = std::move(centres_);
    r.assignment = std::move(asg_);
    return r;
  }

 private:
  const uint16_t* pt(size_t i) const { return x_ + i * D; }
  const uint16_t* ct(uint32_t c) const { return centres_.data() + size_t(c) * D; }
  uint16_t* ct(uint32_t c) { return centres_.data() + size_t(c) * D; }
  static constexpr size_t kChunk = 4096;

  void say(const std::string& s) const {
    if (log_) log_(s);
  }

  // ---- k-means++ on a seeded sample
  void init_plus_plus() {
    const uint64_t S = cfg_.init_sample == 0 ? n_ : std::min<uint64_t>(cfg_.init_sample, n_);
    std::vector<uint64_t> idx(S);
    if (S == n_) {
      for (uint64_t j = 0; j < S; ++j) idx[j] = j;
    } else {
      for (uint64_t j = 0; j < S; ++j) idx[j] = counter_random(cfg_.seed, 1, j) % n_;
    }
    // First centre: weight-proportional.
    {
      uint64_t W = 0;
      for (uint64_t j = 0; j < S; ++j) W += w_[idx[j]];
      uint64_t r = counter_random(cfg_.seed, 2, 0) % W;
      uint64_t j = 0;
      for (;; ++j) {
        if (r < w_[idx[j]]) break;
        r -= w_[idx[j]];
      }
      std::copy_n(pt(idx[j]), D, ct(0));
    }
    std::vector<uint64_t> md(S);
    pfor(pool_, S, kChunk, [&](size_t b, size_t e, int) {
      for (size_t j = b; j < e; ++j) md[j] = mval<D, M>(pt(idx[j]), ct(0));
    });
    const size_t nchunks = (S + kChunk - 1) / kChunk;
    std::vector<u128> part(nchunks);
    auto weight = [&](uint64_t j) -> u128 {
      const u128 m = md[j];
      return u128(w_[idx[j]]) * (M == Metric::kEmdL1 ? m * m : m);
    };
    for (uint32_t c = 1; c < k_; ++c) {
      pfor(pool_, nchunks, 1, [&](size_t b, size_t e, int) {
        for (size_t q = b; q < e; ++q) {
          u128 s = 0;
          const uint64_t lo = q * kChunk, hi = std::min<uint64_t>(S, lo + kChunk);
          for (uint64_t j = lo; j < hi; ++j) s += weight(j);
          part[q] = s;
        }
      });
      u128 total = 0;
      for (const u128 p : part) total += p;
      uint64_t pick;
      if (total == 0) {
        // Fewer distinct sampled points than centres: duplicate the first centre (Lloyd's reseeding handles
        // the empty clusters; with fewer distinct points than k some stay empty and are reported).
        pick = idx[0];
        say("kmeans++: sample exhausted at centre " + std::to_string(c));
      } else {
        const u128 r128 = (u128(counter_random(cfg_.seed, 3, 2 * uint64_t(c))) << 64) |
                          counter_random(cfg_.seed, 3, 2 * uint64_t(c) + 1);
        u128 r = r128 % total;
        size_t q = 0;
        while (r >= part[q]) r -= part[q++];
        uint64_t j = q * kChunk;
        for (;; ++j) {
          const u128 wj = weight(j);
          if (r < wj) break;
          r -= wj;
        }
        pick = idx[j];
      }
      std::copy_n(pt(pick), D, ct(c));
      pfor(pool_, S, kChunk, [&](size_t b, size_t e, int) {
        for (size_t j = b; j < e; ++j) md[j] = std::min(md[j], mval<D, M>(pt(idx[j]), ct(c)));
      });
      report(0, double(c + 1) / double(k_));
    }
  }

  // ---- Lloyd with Hamerly bounds
  void centre_separation() {
    s_.assign(k_, std::numeric_limits<float>::infinity());
    if (k_ < 2) return;
    pfor(pool_, k_, 8, [&](size_t b, size_t e, int) {
      for (size_t c = b; c < e; ++c) {
        uint64_t best = std::numeric_limits<uint64_t>::max();
        for (uint32_t o = 0; o < k_; ++o)
          if (o != c) best = std::min(best, mval<D, M>(ct(uint32_t(c)), ct(o)));
        s_[c] = round_down(0.5 * dist_of<M>(best));
      }
    });
  }

  // Nearest centre (ties to the lowest id) and the second-smallest metric value.
  inline uint32_t scan(const uint16_t* p, uint64_t& best, uint64_t& second) const {
    best = std::numeric_limits<uint64_t>::max();
    second = std::numeric_limits<uint64_t>::max();
    uint32_t a = 0;
    for (uint32_t c = 0; c < k_; ++c) {
      const uint64_t v = mval<D, M>(p, ct(c));
      if (v < best) {
        second = best;
        best = v;
        a = c;
      } else if (v < second) {
        second = v;
      }
    }
    return a;
  }

  KMeansIter assign(bool first) {
    const auto t0 = Clock::now();
    std::vector<uint64_t> changed(size_t(nw_) * 16, 0), evals(size_t(nw_) * 16, 0);  // padded per worker
    const bool full = first || !cfg_.hamerly;
    if (!full) centre_separation();
    pfor(pool_, n_, kChunk, [&](size_t b, size_t e, int w) {
      uint64_t ch = 0, ev = 0;
      for (size_t i = b; i < e; ++i) {
        const uint16_t* p = pt(i);
        const uint32_t old = asg_[i];
        if (!full) {
          const float m = std::max(s_[old], l_[i]);
          if (u_[i] < m) continue;
          const uint64_t v = mval<D, M>(p, ct(old));
          ++ev;
          u_[i] = round_up(dist_of<M>(v));
          if (u_[i] < m) continue;
        }
        uint64_t best, second;
        const uint32_t a = scan(p, best, second);
        ev += k_;
        u_[i] = round_up(dist_of<M>(best));
        l_[i] = k_ > 1 ? round_down(dist_of<M>(second)) : std::numeric_limits<float>::infinity();
        if (first || a != old) {
          ++ch;
          asg_[i] = uint16_t(a);
        }
      }
      changed[size_t(w) * 16] += ch;
      evals[size_t(w) * 16] += ev;
    });
    KMeansIter it;
    for (int w = 0; w < nw_; ++w) {
      it.changed += changed[size_t(w) * 16];
      it.distance_evals += evals[size_t(w) * 16];
    }
    it.seconds = seconds_since(t0);
    return it;
  }

  // Centre sums of the current assignment; returns the mass per centre.
  std::vector<uint64_t> sums(std::vector<uint64_t>& total) {
    const size_t stride = size_t(k_) * (D + 1);
    std::vector<uint64_t> acc(size_t(nw_) * stride, 0);
    pfor(pool_, n_, kChunk, [&](size_t b, size_t e, int w) {
      uint64_t* a = acc.data() + size_t(w) * stride;
      for (size_t i = b; i < e; ++i) {
        uint64_t* row = a + size_t(asg_[i]) * (D + 1);
        const uint64_t wi = w_[i];
        const uint16_t* p = pt(i);
        for (uint32_t d = 0; d < D; ++d) row[d] += wi * p[d];
        row[D] += wi;
      }
    });
    total.assign(stride, 0);
    for (int w = 0; w < nw_; ++w)
      for (size_t j = 0; j < stride; ++j) total[j] += acc[size_t(w) * stride + j];
    std::vector<uint64_t> mass(k_);
    for (uint32_t c = 0; c < k_; ++c) mass[c] = total[size_t(c) * (D + 1) + D];
    return mass;
  }

  // Index of the point farthest from its own centre (ties to the lowest index), skipping `taken`.
  uint64_t farthest(const std::vector<uint64_t>& taken) {
    const size_t nchunks = (n_ + kChunk - 1) / kChunk;
    std::vector<std::pair<uint64_t, uint64_t>> best(nchunks, {0, std::numeric_limits<uint64_t>::max()});
    pfor(pool_, nchunks, 1, [&](size_t b, size_t e, int) {
      for (size_t q = b; q < e; ++q) {
        std::pair<uint64_t, uint64_t> bq{0, std::numeric_limits<uint64_t>::max()};
        const uint64_t lo = q * kChunk, hi = std::min<uint64_t>(n_, lo + kChunk);
        for (uint64_t i = lo; i < hi; ++i) {
          const uint64_t v = mval<D, M>(pt(i), ct(asg_[i]));
          if (bq.second == std::numeric_limits<uint64_t>::max() || v > bq.first) {
            if (std::find(taken.begin(), taken.end(), i) != taken.end()) continue;
            bq = {v, i};
          }
        }
        best[q] = bq;
      }
    });
    std::pair<uint64_t, uint64_t> g{0, std::numeric_limits<uint64_t>::max()};
    for (const auto& b : best) {
      if (b.second == std::numeric_limits<uint64_t>::max()) continue;
      if (g.second == std::numeric_limits<uint64_t>::max() || b.first > g.first) g = b;
    }
    return g.second;
  }

  // New centres (rounded weighted means), reseeds of empty clusters, drifts and bound updates.
  void update(KMeansResult& r) {
    std::vector<uint64_t> total;
    const std::vector<uint64_t> mass = sums(total);
    std::vector<uint16_t> old = centres_;
    for (uint32_t c = 0; c < k_; ++c) {
      const uint64_t m = mass[c];
      if (m == 0) continue;
      const uint64_t* row = total.data() + size_t(c) * (D + 1);
      for (uint32_t d = 0; d < D; ++d) ct(c)[d] = uint16_t((row[d] + m / 2) / m);
    }
    std::vector<uint64_t> taken;
    for (uint32_t c = 0; c < k_; ++c) {
      if (mass[c] != 0) continue;
      const uint64_t p = farthest(taken);
      if (p == std::numeric_limits<uint64_t>::max()) break;
      taken.push_back(p);
      std::copy_n(pt(p), D, ct(c));
      ++r.reseeds;
    }
    if (!cfg_.hamerly) return;
    // Drifts and bound updates.
    std::vector<float> drift(k_);
    float pmax = 0, psecond = 0;
    uint32_t amax = 0;
    for (uint32_t c = 0; c < k_; ++c) {
      drift[c] = round_up(dist_of<M>(mval<D, M>(old.data() + size_t(c) * D, ct(c))));
      if (drift[c] > pmax) {
        psecond = pmax;
        pmax = drift[c];
        amax = c;
      } else if (drift[c] > psecond) {
        psecond = drift[c];
      }
    }
    pfor(pool_, n_, kChunk, [&](size_t b, size_t e, int) {
      for (size_t i = b; i < e; ++i) {
        const uint32_t a = asg_[i];
        u_[i] = round_up(double(u_[i]) + double(drift[a]));
        l_[i] = round_down(double(l_[i]) - double(a == amax ? psecond : pmax));
      }
    });
  }

  void lloyd(KMeansResult& r) {
    asg_.assign(n_, 0);
    u_.assign(n_, std::numeric_limits<float>::infinity());
    l_.assign(n_, 0.0f);
    report(1, 0.0);
    for (bool first = true;; first = false) {
      const KMeansIter it = assign(first);
      r.trace.push_back(it);
      say("kmeans: pass " + std::to_string(r.trace.size()) + " changed " + std::to_string(it.changed) +
          " evals " + std::to_string(it.distance_evals) + " (" + std::to_string(it.seconds) + " s)");
      if (!first && it.changed == 0) {
        r.converged = true;
        break;
      }
      if (r.iterations >= cfg_.max_iters) break;
      update(r);
      ++r.iterations;
      report(1, cfg_.max_iters ? double(r.iterations) / double(cfg_.max_iters) : 1.0);
    }
  }

  void finish(KMeansResult& r) {
    std::vector<u128> inert(size_t(nw_), 0);
    std::vector<uint64_t> total;
    r.mass = sums(total);
    pfor(pool_, n_, kChunk, [&](size_t b, size_t e, int w) {
      u128 s = 0;
      for (size_t i = b; i < e; ++i) s += u128(w_[i]) * mval<D, M>(pt(i), ct(asg_[i]));
      inert[size_t(w)] += s;
    });
    for (const u128 v : inert) r.inertia += v;
    r.empty = uint32_t(std::count(r.mass.begin(), r.mass.end(), uint64_t(0)));
  }

  const uint16_t* x_;
  const uint8_t* w_;
  uint64_t n_;
  uint32_t k_;
  KMeansConfig cfg_;
  ThreadPool* pool_;
  const KMeansLog& log_;
  int nw_;
  const BuildControl* ctl_ = current_control();
  int32_t base_ = current_kmeans_base();
  mutable int sub_ = -1;
  std::vector<uint16_t> centres_;
  std::vector<uint16_t> asg_;
  std::vector<float> u_, l_, s_;
};

// Lloyd on a seeded sample, then every point to its nearest final centre (ties to the lowest id); mass,
// inertia and empty counts over all points.
template <uint32_t D, Metric M>
KMeansResult run_sampled(std::span<const uint16_t> pts, std::span<const uint8_t> w, const KMeansConfig& cfg,
                         ThreadPool* pool, const KMeansLog& log) {
  const uint64_t n = w.size(), S = cfg.lloyd_sample;
  std::vector<uint16_t> sx(S * D);
  std::vector<uint8_t> sw(S);
  pfor(pool, S, 1 << 14, [&](size_t b, size_t e, int) {
    for (size_t j = b; j < e; ++j) {
      const uint64_t i = counter_random(cfg.seed, 4, j) % n;
      std::copy_n(pts.data() + i * D, D, sx.data() + j * D);
      sw[j] = w[i];
    }
  });
  KMeansConfig sc = cfg;
  sc.lloyd_sample = 0;
  KMeansResult r = Runner<D, M>(sx, sw, sc, pool, log).run();
  std::vector<uint16_t>().swap(sx);
  const auto t0 = Clock::now();
  const int nw = workers_of(pool);
  const uint32_t k = r.k;
  const uint16_t* C = r.centres.data();
  r.assignment.assign(n, 0);
  std::vector<uint64_t> mass(size_t(nw) * k, 0);
  std::vector<u128> inert(size_t(nw), 0);
  // UA7: the final assignment's progress (control.hpp), counted in chunks.
  const BuildControl* ctl = current_control();
  const int32_t base = current_kmeans_base();
  std::atomic<uint64_t> assigned{0};
  if (ctl && base >= 0) report_phase(ctl, BuildPhase(base + 2));
  pfor(pool, n, 4096, [&](size_t b, size_t e, int wk) {
    if (ctl && base >= 0) report_fraction(ctl, double(assigned.fetch_add(e - b) + (e - b)) / double(n));
    uint64_t* m = mass.data() + size_t(wk) * k;
    u128 in = 0;
    for (size_t i = b; i < e; ++i) {
      const uint16_t* p = pts.data() + i * D;
      uint64_t best = std::numeric_limits<uint64_t>::max();
      uint32_t a = 0;
      for (uint32_t c = 0; c < k; ++c) {
        const uint64_t v = mval<D, M>(p, C + size_t(c) * D);
        if (v < best) {
          best = v;
          a = c;
        }
      }
      r.assignment[i] = uint16_t(a);
      m[a] += w[i];
      in += u128(w[i]) * best;
    }
    inert[size_t(wk)] += in;
  });
  r.mass.assign(k, 0);
  for (int wk = 0; wk < nw; ++wk)
    for (uint32_t c = 0; c < k; ++c) r.mass[c] += mass[size_t(wk) * k + c];
  r.inertia = 0;
  for (const u128 v : inert) r.inertia += v;
  r.empty = uint32_t(std::count(r.mass.begin(), r.mass.end(), uint64_t(0)));
  KMeansIter fin;
  fin.distance_evals = n * k;
  fin.seconds = seconds_since(t0);
  r.trace.push_back(fin);
  r.lloyd_seconds += fin.seconds;
  if (log)
    log("kmeans: final assignment of " + std::to_string(n) + " points (" + std::to_string(fin.seconds) +
        " s)");
  return r;
}

template <uint32_t D, Metric M>
KMeansResult run_metric(std::span<const uint16_t> pts, std::span<const uint8_t> w, const KMeansConfig& cfg,
                        ThreadPool* pool, const KMeansLog& log) {
  if (cfg.lloyd_sample != 0 && cfg.lloyd_sample < w.size()) return run_sampled<D, M>(pts, w, cfg, pool, log);
  return Runner<D, M>(pts, w, cfg, pool, log).run();
}

template <uint32_t D>
KMeansResult run_dim(std::span<const uint16_t> pts, std::span<const uint8_t> w, const KMeansConfig& cfg,
                     ThreadPool* pool, const KMeansLog& log) {
  if (cfg.metric == Metric::kEmdL1) return run_metric<D, Metric::kEmdL1>(pts, w, cfg, pool, log);
  return run_metric<D, Metric::kL2>(pts, w, cfg, pool, log);
}

}  // namespace

const char* metric_name(Metric m) { return m == Metric::kEmdL1 ? "emd_l1" : "l2"; }

uint64_t counter_random(uint64_t seed, uint64_t stream, uint64_t counter) {
  auto mix = [](uint64_t z) {
    z += 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  };
  return mix(mix(mix(seed) ^ stream) + counter);
}

uint64_t metric_value(Metric m, const uint16_t* a, const uint16_t* b, uint32_t dim) {
  uint64_t s = 0;
  for (uint32_t i = 0; i < dim; ++i) {
    const int64_t d = int64_t(a[i]) - int64_t(b[i]);
    s += m == Metric::kEmdL1 ? uint64_t(d < 0 ? -d : d) : uint64_t(d * d);
  }
  return s;
}

std::string u128_string(u128 v) {
  if (v == 0) return "0";
  std::string s;
  while (v) {
    s.push_back(char('0' + int(v % 10)));
    v /= 10;
  }
  std::reverse(s.begin(), s.end());
  return s;
}

KMeansResult kmeans(std::span<const uint16_t> points, uint32_t dim, std::span<const uint8_t> weights,
                    const KMeansConfig& cfg, ThreadPool* pool, const KMeansLog& log) {
  if (!supported_dim(dim))
    throw std::invalid_argument("kmeans: unsupported dimension " + std::to_string(dim));
  const uint64_t n = weights.size();
  if (n == 0 || points.size() != n * dim) throw std::invalid_argument("kmeans: points and weights disagree");
  const uint64_t used = cfg.lloyd_sample != 0 && cfg.lloyd_sample < n ? cfg.lloyd_sample : n;
  if (cfg.k < 1 || cfg.k > 65535 || cfg.k > used)
    throw std::invalid_argument("kmeans: k must be in [1, min(n, 65535)]");
  for (const uint8_t w : weights)
    if (w == 0) throw std::invalid_argument("kmeans: zero weight");
  if (dim == 8) return run_dim<8>(points, weights, cfg, pool, log);
  return run_dim<48>(points, weights, cfg, pool, log);
}

}  // namespace gs::cardabs
