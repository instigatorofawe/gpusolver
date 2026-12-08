// Sampled NashConv for N seats (sampled.hpp; docs/design/mc5.md §3).
#include "gpusolver/pushfold/sampled.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <stdexcept>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs::pushfold {

namespace {

constexpr double kFixedScale = 65536.0;  // phase-A sums: chips x 2^16 in int64

uint64_t splitmix64(uint64_t& x) {
  uint64_t z = (x += 0x9E3779B97F4A7C15ull);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  return z ^ (z >> 31);
}

// A small per-deal generator (xoshiro256**) seeded from (seed, phase, deal index) by splitmix64.
struct DealRng {
  uint64_t s[4];
  DealRng(uint64_t seed, uint64_t phase, uint64_t deal) {
    uint64_t x = seed ^ (phase * 0xD1B54A32D192ED03ull) ^ (deal * 0xA24BAED4963EE407ull);
    for (auto& w : s) w = splitmix64(x);
  }
  uint64_t next() {
    const uint64_t r = std::rotl(s[1] * 5, 7) * 9;
    const uint64_t t = s[1] << 17;
    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = std::rotl(s[3], 45);
    return r;
  }
  uint32_t below(uint32_t n) {  // unbiased (Lemire)
    uint64_t m = uint64_t(uint32_t(next() >> 32)) * n;
    if (uint32_t(m) < n) {
      const uint32_t thr = uint32_t(-n) % n;
      while (uint32_t(m) < thr) m = uint64_t(uint32_t(next() >> 32)) * n;
    }
    return uint32_t(m >> 32);
  }
};

struct Context {
  const rules::PreflopTree& tree;
  std::span<const double> profile;
  std::vector<TerminalInfo> terms;
  int n = 0;
  size_t T = 0, nodes = 0;
  bool any_showdown = false;
  std::vector<int32_t> terminal_index;  // node -> terminal or -1
};

// Per-thread work buffers for one deal.
struct DealWork {
  std::array<int, kMaxSeats> cls{};
  std::array<uint16_t, kMaxSeats> rank{};
  std::vector<double> reach;   // nodes x n: own reach of each seat (profile)
  std::vector<double> breach;  // nodes x n: own reach under the response (phase B)
  std::vector<double> util;    // T x n
};

void deal_cards(DealRng& rng, int n, DealWork& w, bool showdown) {
  std::array<Card, 52> deck;
  for (int i = 0; i < 52; ++i) deck[size_t(i)] = Card(i);
  const int need = 2 * n + (showdown ? 5 : 0);
  for (int i = 0; i < need; ++i) {
    const uint32_t j = uint32_t(i) + rng.below(uint32_t(52 - i));
    std::swap(deck[size_t(i)], deck[j]);
  }
  for (int s = 0; s < n; ++s)
    w.cls[size_t(s)] = hand_class_of(Hole{deck[size_t(2 * s)], deck[size_t(2 * s + 1)]});
  if (showdown) {
    const BoardEval be(std::span<const Card>(deck.data() + 2 * n, 5));
    for (int s = 0; s < n; ++s) w.rank[size_t(s)] = be.rank(deck[size_t(2 * s)], deck[size_t(2 * s + 1)]);
  }
}

// Own reach of every seat at every node for the deal's classes; with `pure` (a response, profile layout) the
// reach of each seat under the response instead.
void fill_reach(const Context& cx, std::span<const double> prof, const DealWork& w,
                std::vector<double>& reach) {
  const size_t n = size_t(cx.n);
  reach.assign(cx.nodes * n, 1.0);
  for (int32_t id = 0; id < int32_t(cx.nodes); ++id) {
    const rules::Node& nd = cx.tree.node(id);
    if (nd.kind != rules::NodeKind::kDecision) continue;
    const auto edges = cx.tree.edges(id);
    const size_t k = edges.size();
    const size_t c = size_t(w.cls[size_t(nd.actor)]);
    const double* row = prof.data() + size_t(cx.tree.action_offset(nd.decision)) * kClasses + c * k;
    const double* here = reach.data() + size_t(id) * n;
    for (size_t a = 0; a < k; ++a) {
      double* ch = reach.data() + size_t(edges[a].child) * n;
      std::copy(here, here + n, ch);
      ch[size_t(nd.actor)] *= row[a];
    }
  }
}

void fill_util(const Context& cx, DealWork& w) {
  const size_t n = size_t(cx.n);
  w.util.resize(cx.T * n);
  for (size_t t = 0; t < cx.T; ++t)
    for (size_t s = 0; s < n; ++s)
      w.util[t * n + s] = terminal_utility(cx.terms[t], int(s), std::span<const uint16_t>(w.rank.data(), n));
}

// others[s] = product of reach[j] over j != s (prefix and suffix products: no division).
void others_product(const double* reach, size_t n, double* others) {
  double pre = 1;
  for (size_t s = 0; s < n; ++s) {
    others[s] = pre;
    pre *= reach[s];
  }
  double suf = 1;
  for (size_t s = n; s-- > 0;) {
    others[s] *= suf;
    suf *= reach[s];
  }
}

template <class F>
void run_chunks(ThreadPool* pool, int64_t chunks, F&& f) {
  if (pool && pool->num_threads() > 1) {
    pool->parallel_for(0, size_t(chunks), 1, [&](size_t c, int worker) { f(int64_t(c), worker); });
  } else {
    for (int64_t c = 0; c < chunks; ++c) f(c, 0);
  }
}

}  // namespace

SampledResult evaluate_sampled(const rules::PreflopTree& tree, std::span<const double> profile,
                               const SampledOptions& opt) {
  const auto t0 = std::chrono::steady_clock::now();
  Context cx{tree, profile, terminal_infos(tree), 0, 0, 0, false, {}};
  cx.n = tree.seats();
  cx.T = cx.terms.size();
  cx.nodes = tree.size();
  for (const auto& t : cx.terms) cx.any_showdown |= t.showdown;
  cx.terminal_index.assign(cx.nodes, -1);
  for (size_t t = 0; t < cx.T; ++t) cx.terminal_index[size_t(cx.terms[t].node)] = int32_t(t);
  const auto& dec = tree.decision_nodes();
  const size_t psize = dec.empty() ? 0 : size_t(tree.action_offset(int32_t(dec.size()))) * kClasses;
  if (profile.size() != psize) throw std::invalid_argument("profile size does not match the tree");
  if (opt.chunk <= 0 || opt.select_deals <= 0 || opt.evaluate_deals <= 0)
    throw std::invalid_argument("sampled evaluation: deal counts and chunk must be positive");
  const size_t n = size_t(cx.n), T = cx.T, K = kClasses;
  const int threads = opt.pool ? opt.pool->num_threads() : 1;
  const double bb = double(tree.spot().bb);

  // ---- Phase A: fixed-point sums X[s][t][c].
  const int64_t chunks_a = (opt.select_deals + opt.chunk - 1) / opt.chunk;
  std::vector<std::vector<int64_t>> xs(size_t(threads), std::vector<int64_t>(n * T * K, 0));
  std::vector<DealWork> work(static_cast<size_t>(threads));
  run_chunks(opt.pool, chunks_a, [&](int64_t chunk, int worker) {
    DealWork& w = work[size_t(worker)];
    int64_t* X = xs[size_t(worker)].data();
    std::array<double, kMaxSeats> others{};
    const int64_t end = std::min(opt.select_deals, (chunk + 1) * opt.chunk);
    for (int64_t d = chunk * opt.chunk; d < end; ++d) {
      DealRng rng(opt.seed, 1, uint64_t(d));
      deal_cards(rng, cx.n, w, cx.any_showdown);
      fill_reach(cx, profile, w, w.reach);
      fill_util(cx, w);
      for (size_t t = 0; t < T; ++t) {
        others_product(w.reach.data() + size_t(cx.terms[t].node) * n, n, others.data());
        for (size_t s = 0; s < n; ++s) {
          const double x = others[s] * w.util[t * n + s];
          if (x != 0) X[(s * T + t) * K + size_t(w.cls[s])] += int64_t(std::llround(x * kFixedScale));
        }
      }
    }
  });
  std::vector<double> X(n * T * K, 0.0);
  for (size_t i = 0; i < X.size(); ++i) {
    int64_t s = 0;
    for (const auto& v : xs) s += v[i];
    X[i] = double(s) / kFixedScale;
  }
  xs.clear();

  // Best response per seat on the phase-A sums: bottom-up over the tree per class.
  SampledResult res;
  res.seats.resize(n);
  res.response.assign(psize, 0.0);
  res.select_deals = opt.select_deals;
  res.evaluate_deals = opt.evaluate_deals;
  {
    std::vector<double> val(cx.nodes * K), br(cx.nodes * K);
    for (size_t s = 0; s < n; ++s) {
      std::fill(val.begin(), val.end(), 0.0);
      std::fill(br.begin(), br.end(), 0.0);
      for (int32_t id = int32_t(cx.nodes) - 1; id >= 0; --id) {
        const rules::Node& nd = tree.node(id);
        double* v = val.data() + size_t(id) * K;
        double* b = br.data() + size_t(id) * K;
        if (nd.kind != rules::NodeKind::kDecision) {
          const double* x = X.data() + (s * T + size_t(cx.terminal_index[size_t(id)])) * K;
          std::copy(x, x + K, v);
          std::copy(x, x + K, b);
          continue;
        }
        const auto edges = tree.edges(id);
        const size_t k = edges.size();
        if (size_t(nd.actor) == s) {
          const size_t base = size_t(tree.action_offset(nd.decision)) * K;
          for (size_t c = 0; c < K; ++c) {
            double sv = 0, best = -INFINITY;
            size_t pick = 0;
            for (size_t a = 0; a < k; ++a) {
              const size_t ch = size_t(edges[a].child) * K + c;
              sv += profile[base + c * k + a] * val[ch];
              if (br[ch] > best) {
                best = br[ch];
                pick = a;
              }
            }
            v[c] = sv;
            b[c] = best;
            res.response[base + c * k + pick] = 1.0;
          }
        } else {
          for (size_t a = 0; a < k; ++a)
            for (size_t c = 0; c < K; ++c) {
              v[c] += val[size_t(edges[a].child) * K + c];
              b[c] += br[size_t(edges[a].child) * K + c];
            }
        }
      }
      double vs = 0, bs = 0;
      for (size_t c = 0; c < K; ++c) {
        vs += val[c];
        bs += br[c];
      }
      res.seats[s].gain_plugin_bb = (bs - vs) / (double(opt.select_deals) * bb);
      res.nash_conv_plugin_bb += res.seats[s].gain_plugin_bb;
    }
  }

  // ---- Phase B: per-chunk sums of v_s, v_s^2, g_s, g_s^2, G, G^2.
  const int64_t chunks_b = (opt.evaluate_deals + opt.chunk - 1) / opt.chunk;
  const size_t stride = 4 * n + 2;
  std::vector<double> part(size_t(chunks_b) * stride, 0.0);
  run_chunks(opt.pool, chunks_b, [&](int64_t chunk, int worker) {
    DealWork& w = work[size_t(worker)];
    double* P = part.data() + size_t(chunk) * stride;
    std::array<double, kMaxSeats> others{}, v{}, g{};
    const int64_t end = std::min(opt.evaluate_deals, (chunk + 1) * opt.chunk);
    for (int64_t d = chunk * opt.chunk; d < end; ++d) {
      DealRng rng(opt.seed, 2, uint64_t(d));
      deal_cards(rng, cx.n, w, cx.any_showdown);
      fill_reach(cx, profile, w, w.reach);
      fill_reach(cx, res.response, w, w.breach);
      fill_util(cx, w);
      v.fill(0);
      g.fill(0);
      for (size_t t = 0; t < T; ++t) {
        const size_t node = size_t(cx.terms[t].node);
        const double* r = w.reach.data() + node * n;
        const double* rb = w.breach.data() + node * n;
        others_product(r, n, others.data());
        for (size_t s = 0; s < n; ++s) {
          const double u = w.util[t * n + s] * others[s];
          v[s] += r[s] * u;
          g[s] += (rb[s] - r[s]) * u;
        }
      }
      double G = 0;
      for (size_t s = 0; s < n; ++s) {
        P[4 * s + 0] += v[s];
        P[4 * s + 1] += v[s] * v[s];
        P[4 * s + 2] += g[s];
        P[4 * s + 3] += g[s] * g[s];
        G += g[s];
      }
      P[4 * n] += G;
      P[4 * n + 1] += G * G;
    }
  });
  std::vector<double> sum(stride, 0.0);
  for (int64_t c = 0; c < chunks_b; ++c)
    for (size_t i = 0; i < stride; ++i) sum[i] += part[size_t(c) * stride + i];
  const double m = double(opt.evaluate_deals);
  auto mean_se = [&](double s1, double s2, double& mean, double& se) {
    mean = s1 / m;
    const double var = m > 1 ? std::max(0.0, (s2 - s1 * s1 / m) / (m - 1)) : 0.0;
    se = std::sqrt(var / m);
  };
  for (size_t s = 0; s < n; ++s) {
    double mean, se;
    mean_se(sum[4 * s], sum[4 * s + 1], mean, se);
    res.seats[s].value_bb = mean / bb;
    res.seats[s].value_se_bb = se / bb;
    mean_se(sum[4 * s + 2], sum[4 * s + 3], mean, se);
    res.seats[s].gain_bb = mean / bb;
    res.seats[s].gain_se_bb = se / bb;
  }
  {
    double mean, se;
    mean_se(sum[4 * n], sum[4 * n + 1], mean, se);
    res.nash_conv_bb = mean / bb;
    res.nash_conv_se_bb = se / bb;
  }
  res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  return res;
}

}  // namespace gs::pushfold
