// Bucket-tied vector CFR (T0; MC11b): the host operations on a CpuEngine's arena (tied_ops.hpp), the bucket
// maps and TiedTrainer (gpusolver/solver_tied.hpp; docs/design/mc11b.md).
#include "gpusolver/solver_tied.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numeric>
#include <stdexcept>
#include <string>

#include "gpusolver/thread_pool.hpp"
#include "tied_ops.hpp"

namespace gs {

namespace {

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

uint64_t splitmix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

// Board chunks of one node's contraction: a fixed count (never the thread count), so the f64 sums are the
// same for every pool size. Each chunk sums its boards into its own buckets x actions partial; the partials
// are then added in chunk order.
constexpr int kContractChunks = 16;
// Boards per expand / write item.
constexpr int kExpandBoards = 32;

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// Bucket maps and tables
// ---------------------------------------------------------------------------------------------------------

TiedTables::TiedTables(const ActionTree& tree, const std::array<uint32_t, kNumStreets>& nb) : num_buckets(nb) {
  const size_t n = tree.size();
  base.assign(n, SIZE_MAX);
  actions.assign(n, 0);
  actor.assign(n, 0);
  buckets.assign(n, 0);
  for (uint32_t i = 0; i < n; ++i) {
    const TreeNode& N = tree.node(i);
    if (N.kind != NodeKind::kDecision) continue;
    const uint32_t B = nb[size_t(street_index(N.street))];
    if (B == 0)
      throw std::invalid_argument("TiedTables: no buckets on a street with decision nodes");
    base[i] = size;
    actions[i] = N.num_children;
    actor[i] = N.player;
    buckets[i] = B;
    size += size_t(B) * N.num_children;
  }
}

TiedBuckets make_tied_buckets(const Solver& s, const std::array<uint32_t, kNumStreets>& nb, const TiedBucketFn& fn) {
  const TreeLayout& L = s.layout();
  TiedBuckets out;
  for (int si = 0; si < kNumStreets; ++si) {
    const Street st = Street(si);
    const int boards = L.num_boards(st);
    if (boards == 0) continue;
    for (int p = 0; p < 2; ++p) {
      const std::vector<Hole>& hands = s.hands(p);
      const size_t nh = hands.size();
      std::vector<uint32_t>& ids = out.ids[size_t(p)][size_t(si)];
      ids.assign(size_t(boards) * nh, kNoTiedBucket);
      for (int b = 0; b < boards; ++b) {
        const BoardInstance& bi = L.board(st, b);
        const std::span<const Card> cards(bi.cards.data(), bi.num_cards);
        uint32_t* row = ids.data() + size_t(b) * nh;
        fn(st, cards, std::span<const Hole>(hands), row);
        CardMask bm = 0;
        for (const Card c : cards) bm |= card_bit(c);
        for (size_t h = 0; h < nh; ++h) {
          if (hands[h].mask() & bm) {
            row[h] = kNoTiedBucket;  // blocked: never reached, never trained
          } else if (row[h] >= nb[size_t(si)]) {
            throw std::invalid_argument("make_tied_buckets: a bucket id outside the street's bucket count");
          }
        }
      }
    }
  }
  return out;
}

TiedBuckets identity_tied_buckets(const Solver& s, std::array<uint32_t, kNumStreets>& nb) {
  const TreeLayout& L = s.layout();
  const uint32_t w = uint32_t(std::max(s.num_hands(0), s.num_hands(1)));
  nb = {};
  for (int si = 0; si < kNumStreets; ++si) nb[size_t(si)] = std::max(1u, uint32_t(L.num_boards(Street(si))) * w);
  // Board index of a board instance: recovered from its cards (the bucket function sees cards only).
  std::array<std::vector<std::pair<std::array<Card, 5>, int>>, kNumStreets> index;
  for (int si = 0; si < kNumStreets; ++si)
    for (int b = 0; b < L.num_boards(Street(si)); ++b) index[size_t(si)].push_back({L.board(Street(si), b).cards, b});
  for (auto& v : index) std::sort(v.begin(), v.end());
  return make_tied_buckets(s, nb, [&](Street st, std::span<const Card> board, std::span<const Hole> hands, uint32_t* out) {
    std::array<Card, 5> key{kNoCard, kNoCard, kNoCard, kNoCard, kNoCard};
    std::copy(board.begin(), board.end(), key.begin());
    const auto& v = index[size_t(street_index(st))];
    const auto it = std::lower_bound(v.begin(), v.end(), std::pair<std::array<Card, 5>, int>{key, -1});
    if (it == v.end() || it->first != key) throw std::logic_error("identity_tied_buckets: unknown board");
    for (size_t h = 0; h < hands.size(); ++h) out[h] = uint32_t(it->second) * w + uint32_t(h);
  });
}

// ---------------------------------------------------------------------------------------------------------
// Host operations (tied_ops.hpp)
// ---------------------------------------------------------------------------------------------------------

namespace detail {

void tied_check(const CpuEngine& e, const char* who) {
  const std::string w(who);
  if (e.opts.browse_only) throw std::logic_error(w + ": a browse-only solver cannot train bucket-tied");
  if (e.opts.use_isomorphism)
    throw std::logic_error(w + ": bucket-tied training needs use_isomorphism = false (one instance per board)");
  if (e.opts.sampling.enabled())
    throw std::logic_error(w + ": bucket-tied training samples flops itself (no ChanceSampling)");
  if (!e.locks.empty()) throw std::logic_error(w + ": bucket-tied training does not support node locks");
}

void tied_traverse(CpuEngine& e, int p) { e.train_traversal(p, DiscountFactors{0.f, 0.f, 0.f}); }

void tied_set_root_reach(CpuEngine& e, int q, std::span<const float> w) {
  if (q < 0 || q > 1 || w.size() != size_t(e.nh[size_t(q)]))
    throw std::invalid_argument("set_root_reach: one weight per hand of the player");
  for (const float x : w)
    if (!(x >= 0.f) || !std::isfinite(x)) throw std::invalid_argument("set_root_reach: weights must be finite and >= 0");
  std::copy(w.begin(), w.end(), e.spot.weights[size_t(q)].begin());
}

std::span<const float> tied_root_cfv(const CpuEngine& e, int p) {
  if (p < 0 || p > 1) throw std::invalid_argument("root_cfv: player 0 or 1");
  return std::span<const float>(e.root_cfv[size_t(p)]);
}

namespace {

// Items (node, board range) of player p's decision nodes, `per` boards each.
const std::vector<TiedScratch::Item>& items_of(CpuEngine& e, TiedScratch& s, int p) {
  auto& v = s.items[size_t(p)];
  if (!v.empty()) return v;
  for (uint32_t n = 0; n < e.tree->size(); ++n) {
    const TreeNode& N = e.tree->node(n);
    if (N.kind != NodeKind::kDecision || N.player != p) continue;
    const int nb = e.layout.num_boards(N.street);
    for (int b0 = 0; b0 < nb; b0 += kExpandBoards) v.push_back({n, b0, std::min(nb, b0 + kExpandBoards)});
  }
  return v;
}

// row[a][h] = float(T[entry(n, id[h], a)]), `none` for hands without a bucket; `cum`: the cumulative rows.
void write_rows(CpuEngine& e, TiedScratch& s, int p, const TiedTables& t, const double* T, const TiedBuckets& ids,
                bool skip_device, bool cum, float none) {
  const auto& items = items_of(e, s, p);
  const int nh = e.nh[size_t(p)];
  const size_t st = size_t(e.layout.strategy_stride(p));
  e.pool->parallel_for(0, items.size(), 1, [&](size_t i, int) {
    const TiedScratch::Item& it = items[i];
    const TreeNode& N = e.tree->node(it.node);
    const int K = N.num_children;
    const double* base = T + t.base[it.node];
    const bool river = N.street == Street::kRiver;
    for (int b = it.b0; b < it.b1; ++b) {
      if (skip_device && river && tied_on_device(e, b)) continue;
      float* row = cum ? e.cum(it.node, b) : e.reg(it.node, b);
      const uint32_t* id = ids.row(p, N.street, b, nh);
      for (int a = 0; a < K; ++a) {
        float* r = row + size_t(a) * st;
        for (int h = 0; h < nh; ++h) {
          const uint32_t k = id[h];
          r[h] = k == kNoTiedBucket ? none : float(base[size_t(k) * size_t(K) + size_t(a)]);
        }
      }
    }
  });
}

}  // namespace

void tied_expand(CpuEngine& e, TiedScratch& s, int q, const TiedTables& t, const double* R, const TiedBuckets& ids,
                 bool skip_device) {
  write_rows(e, s, q, t, R, ids, skip_device, /*cum=*/false, 0.f);
}

void tied_write_average(CpuEngine& e, TiedScratch& s, const TiedTables& t, const double* C, const TiedBuckets& ids,
                        bool skip_device) {
  for (int p = 0; p < 2; ++p) write_rows(e, s, p, t, C, ids, skip_device, /*cum=*/true, 1.f);
}

void tied_contract(CpuEngine& e, TiedScratch& s, int p, const TiedTables& t, const TiedBuckets& ids, double weight,
                   double* acc, bool skip_device) {
  const int nh = e.nh[size_t(p)];
  const size_t st = size_t(e.layout.strategy_stride(p));
  for (uint32_t n = 0; n < e.tree->size(); ++n) {
    const TreeNode& N = e.tree->node(n);
    if (N.kind != NodeKind::kDecision || N.player != p) continue;
    const int K = N.num_children;
    const size_t B = t.buckets[n], width = B * size_t(K);
    const int boards = e.layout.num_boards(N.street);
    const int chunks = std::min(kContractChunks, boards);
    if (s.partial.size() < size_t(chunks) * width) s.partial.resize(size_t(chunks) * width);
    const bool river = N.street == Street::kRiver;
    e.pool->parallel_for(0, size_t(chunks), 1, [&](size_t c, int) {
      double* part = s.partial.data() + c * width;
      std::fill(part, part + width, 0.0);
      const int b0 = int(int64_t(boards) * int64_t(c) / chunks), b1 = int(int64_t(boards) * int64_t(c + 1) / chunks);
      for (int b = b0; b < b1; ++b) {
        if (skip_device && river && tied_on_device(e, b)) continue;
        const float* row = e.reg(n, b);
        const uint32_t* id = ids.row(p, N.street, b, nh);
        for (int a = 0; a < K; ++a) {
          const float* r = row + size_t(a) * st;
          for (int h = 0; h < nh; ++h) {
            const uint32_t k = id[h];
            if (k != kNoTiedBucket) part[size_t(k) * size_t(K) + size_t(a)] += double(r[h]);
          }
        }
      }
    });
    double* dst = acc + t.base[n];
    constexpr size_t kGrain = 4096;
    e.pool->parallel_for(0, (width + kGrain - 1) / kGrain, 1, [&](size_t g, int) {
      const size_t j1 = std::min(width, (g + 1) * kGrain);
      for (size_t j = g * kGrain; j < j1; ++j) {
        double sum = 0;
        for (int c = 0; c < chunks; ++c) sum += s.partial[size_t(c) * width + j];
        dst[j] += weight * sum;
      }
    });
  }
}

}  // namespace detail

void TiedAccess::set_root_reach(int, std::span<const float>) {
  throw std::logic_error("TiedAccess: this backend cannot set the root reach");
}
std::span<const float> TiedAccess::root_cfv(int) const {
  throw std::logic_error("TiedAccess: this backend has no root values");
}

// ---------------------------------------------------------------------------------------------------------
// TiedTrainer
// ---------------------------------------------------------------------------------------------------------

struct TiedTrainer::Impl {
  const ActionTree* tree;
  TiedOptions opts;
  TiedTables tables;
  std::vector<double> R, C, acc;
  // Reach-weighted averaging (TiedAverageMode::kReachWeighted): infoset layout, per-iteration own-reach
  // accumulator, current regret-matched strategy, and precomputed subtree pruning / chance-chunk indexing.
  std::vector<size_t> infoset_base;
  size_t total_infosets = 0;
  std::array<std::vector<uint8_t>, 2> has_dec;
  std::array<std::vector<size_t>, 2> local_base;
  std::array<std::vector<std::vector<uint32_t>>, 2> sub_nodes;
  std::array<std::vector<size_t>, 2> sub_infosets;
  std::vector<double> reach_acc, reach_partial;
  std::vector<float> cur_sigma;
  std::vector<double> w;  // normalized weights
  Factory make;
  TiedBucketFn fn;
  struct Member {
    std::unique_ptr<Solver> solver;
    TiedAccess* access = nullptr;
    TiedBuckets ids;
    bool have_ids = false, ids_given = false;  // given: by the constructor (kept); else from fn (per build)
    std::array<int64_t, 2> ver{-1, -1};  // version of R_q expanded into the rows (-1: they hold r)
    uint64_t last_use = 0;
  };
  std::vector<Member> m;
  std::array<int64_t, 2> version{0, 0};
  std::array<std::vector<uint32_t>, 2> nodes;  // decision nodes per player
  uint32_t t = 0;
  uint64_t clock = 0;
  int built = 0;
  std::vector<int> draw;
  TiedStats stats;
  std::unique_ptr<ThreadPool> pool;  // apply

  Impl(const ActionTree& tr, std::vector<double> weights, Factory mk, std::array<uint32_t, kNumStreets> nb,
       TiedBucketFn f, std::vector<TiedBuckets> ids, TiedOptions o)
      : tree(&tr), opts(o), tables(tr, nb), make(std::move(mk)), fn(std::move(f)) {
    if (weights.empty()) throw std::invalid_argument("TiedTrainer: no members");
    double sum = 0;
    for (double x : weights) {
      if (!(x >= 0) || !std::isfinite(x)) throw std::invalid_argument("TiedTrainer: weights must be finite and >= 0");
      sum += x;
    }
    if (!(sum > 0)) throw std::invalid_argument("TiedTrainer: the weights sum to 0");
    for (double x : weights) w.push_back(x / sum);
    if (opts.flops_per_iteration < 0 || opts.resident < 0)
      throw std::invalid_argument("TiedTrainer: flops_per_iteration and resident must be >= 0");
    if (!make) throw std::invalid_argument("TiedTrainer: no factory");
    if (!ids.empty() && ids.size() != w.size()) throw std::invalid_argument("TiedTrainer: one bucket map per member");
    if (ids.empty() && !fn) throw std::invalid_argument("TiedTrainer: no bucket function");
    m.resize(w.size());
    for (size_t i = 0; i < ids.size(); ++i) {
      m[i].ids = std::move(ids[i]);
      m[i].have_ids = m[i].ids_given = true;
    }
    R.assign(tables.size, 0.0);
    C.assign(tables.size, 0.0);
    acc.assign(tables.size, 0.0);
    for (uint32_t n = 0; n < tree->size(); ++n)
      if (tables.actions[n]) nodes[tables.actor[n]].push_back(n);
    if (opts.average_mode == TiedAverageMode::kReachWeighted) init_reach_tables();
    ThreadPoolOptions po;
    po.num_threads = opts.num_threads;
    pool = std::make_unique<ThreadPool>(po);
    const int cap = resident_cap();
    for (int i = 0; i < int(m.size()) && i < cap; ++i) acquire(i);
  }

  int resident_cap() const { return opts.resident > 0 ? opts.resident : int(m.size()); }

  // Releases member i's engine (its rows are scratch). Bucket maps from fn go with it (recomputed at the next
  // build: memory stays O(resident)).
  void release(int i) {
    Member& x = m[size_t(i)];
    x.solver.reset();
    x.access = nullptr;
    x.ver = {-1, -1};
    if (!x.ids_given) {
      x.ids = TiedBuckets{};
      x.have_ids = false;
    }
    --built;
  }

  // The least recently used built engine other than `except` (-1: none).
  int lru(int except) const {
    int victim = -1;
    for (int i = 0; i < int(m.size()); ++i)
      if (i != except && m[size_t(i)].solver && (victim < 0 || m[size_t(i)].last_use < m[size_t(victim)].last_use))
        victim = i;
    return victim;
  }

  // Builds member f's engine (not built yet): the factory, the checks, its bucket map. Returns the seconds.
  double build(int f) {
    const auto t0 = std::chrono::steady_clock::now();
    Member& x = m[size_t(f)];
    x.solver = make(f);
    if (!x.solver) throw std::invalid_argument("TiedTrainer: the factory returned no solver");
    {  // the same template: node for node the same decisions (any ActionTree object built from one config)
      const ActionTree& st = x.solver->tree();
      bool same = st.size() == tree->size();
      for (uint32_t n = 0; same && n < tree->size(); ++n)
        same = st.node(n).kind == tree->node(n).kind && st.node(n).num_children == tree->node(n).num_children &&
               st.node(n).player == tree->node(n).player && st.node(n).street == tree->node(n).street;
      if (!same) throw std::invalid_argument("TiedTrainer: a member's solver is not over the trainer's tree");
    }
    x.access = x.solver->tied_access();
    if (!x.access) throw std::logic_error(std::string(x.solver->backend()) + ": no bucket-tied training");
    x.access->check();
    if (!x.have_ids) {
      x.ids = make_tied_buckets(*x.solver, tables.num_buckets, fn);
      x.have_ids = true;
    }
    check_ids(*x.solver, x.ids);
    x.ver = {-1, -1};
    ++built;
    return seconds_since(t0);
  }

  // Member f's engine for training: built if needed (releasing the least recently used one at the cap).
  Member& acquire(int f) {
    Member& x = m[size_t(f)];
    x.last_use = ++clock;
    if (x.solver) return x;
    const auto t0 = std::chrono::steady_clock::now();
    if (built >= resident_cap()) {
      const int victim = lru(f);
      if (victim >= 0) release(victim);
    }
    build(f);
    ++stats.builds;
    stats.build_s += seconds_since(t0);
    return x;
  }

  void check_ids(const Solver& s, const TiedBuckets& ids) const {
    const TreeLayout& L = s.layout();
    for (int si = 0; si < kNumStreets; ++si) {
      bool decisions = false;
      for (uint32_t n = 0; n < tree->size(); ++n) decisions |= tables.actions[n] && int(tree->node(n).street) == si;
      if (!decisions) continue;
      for (int p = 0; p < 2; ++p) {
        const auto& v = ids.ids[size_t(p)][size_t(si)];
        if (v.size() != size_t(L.num_boards(Street(si))) * size_t(s.num_hands(p)))
          throw std::invalid_argument("TiedTrainer: a bucket map does not match its solver's boards and hands");
        for (const uint32_t k : v)
          if (k != kNoTiedBucket && k >= tables.num_buckets[size_t(si)])
            throw std::invalid_argument("TiedTrainer: a bucket id outside the tables");
      }
    }
  }

  // The members trained this iteration and their weights in the update.
  std::vector<std::pair<int, double>> plan() {
    std::vector<std::pair<int, double>> out;
    draw.clear();
    if (opts.flops_per_iteration == 0) {
      for (int f = 0; f < int(w.size()); ++f)
        if (w[size_t(f)] > 0) out.push_back({f, w[size_t(f)]});
      return out;
    }
    // m draws in proportion to the weights (with replacement); flop f drawn c times contributes c / m of its
    // regret (unbiased: E[c / m] = w_f).
    const int mm = opts.flops_per_iteration;
    std::vector<double> cum(w.size());
    std::partial_sum(w.begin(), w.end(), cum.begin());
    std::vector<int> count(w.size(), 0);
    for (int j = 0; j < mm; ++j) {
      const uint64_t r = splitmix64(splitmix64(opts.seed * 0x9E3779B97F4A7C15ull + t) + uint64_t(j));
      const double u = double(r >> 11) * 0x1.0p-53 * cum.back();
      int f = int(std::upper_bound(cum.begin(), cum.end(), u) - cum.begin());
      f = std::min(f, int(w.size()) - 1);
      while (f > 0 && w[size_t(f)] == 0) --f;
      ++count[size_t(f)];
      draw.push_back(f);
    }
    for (int f = 0; f < int(w.size()); ++f)
      if (count[size_t(f)]) out.push_back({f, double(count[size_t(f)]) / double(mm)});
    return out;
  }

  void init_reach_tables() {
    const size_t n_nodes = tree->size();
    infoset_base.assign(n_nodes, SIZE_MAX);
    total_infosets = 0;
    for (uint32_t ni = 0; ni < n_nodes; ++ni) {
      if (!tables.actions[ni]) continue;
      infoset_base[ni] = total_infosets;
      total_infosets += size_t(tables.buckets[ni]);
    }
    reach_acc.assign(total_infosets, 0.0);
    cur_sigma.assign(tables.size, 0.0f);
    for (int p = 0; p < 2; ++p) {
      has_dec[size_t(p)].assign(n_nodes, 0);
      local_base[size_t(p)].assign(n_nodes, SIZE_MAX);
      sub_nodes[size_t(p)].resize(n_nodes);
      sub_infosets[size_t(p)].assign(n_nodes, 0);
      auto mark_dec = [&](auto& self, uint32_t ni) -> bool {
        const TreeNode& nd = tree->node(ni);
        bool any = nd.kind == NodeKind::kDecision && nd.player == p;
        for (const uint32_t cn : tree->children(ni))
          if (self(self, cn)) any = true;
        has_dec[size_t(p)][ni] = any ? 1 : 0;
        return any;
      };
      mark_dec(mark_dec, 0);
      auto collect_sub = [&](auto& self, uint32_t ni, uint32_t chance_root, size_t& cursor) -> void {
        const TreeNode& nd = tree->node(ni);
        if (nd.kind == NodeKind::kDecision && nd.player == p) {
          local_base[size_t(p)][ni] = cursor;
          sub_nodes[size_t(p)][chance_root].push_back(ni);
          cursor += size_t(tables.buckets[ni]);
        }
        for (const uint32_t cn : tree->children(ni))
          if (has_dec[size_t(p)][cn]) self(self, cn, chance_root, cursor);
      };
      const Street init_st = tree->config().initial_street;
      for (uint32_t ni = 0; ni < n_nodes; ++ni) {
        const TreeNode& nd = tree->node(ni);
        if (nd.kind == NodeKind::kChance && nd.street == init_st && has_dec[size_t(p)][ni]) {
          size_t cursor = 0;
          collect_sub(collect_sub, tree->children(ni)[0], ni, cursor);
          sub_infosets[size_t(p)][ni] = cursor;
        }
      }
    }
  }

  void refresh_sigma(int p) {
    const auto& ns = nodes[size_t(p)];
    pool->parallel_for(0, ns.size(), 1, [&](size_t idx, int) {
      const uint32_t ni = ns[idx];
      const int K = tables.actions[ni];
      const float u = 1.0f / float(K);
      const size_t base = tables.base[ni];
      for (uint32_t k = 0; k < tables.buckets[ni]; ++k) {
        const double* r = R.data() + base + size_t(k) * size_t(K);
        float* dst = cur_sigma.data() + base + size_t(k) * size_t(K);
        float s[kMaxActions];
        float D = 0.f;
        for (int a = 0; a < K; ++a) {
          const float v = float(r[a]);
          s[a] = v > 0.f ? v : 0.f;
          D = a == 0 ? s[a] : D + s[a];
        }
        for (int a = 0; a < K; ++a) dst[a] = std::bit_cast<uint32_t>(D) == 0 ? u : s[a] / D;
      }
    });
  }

  void walk_reach_subtree(int p, const Solver& sol, const TiedBuckets& ids, uint32_t node, int board,
                          const float* reach_in, double* dst, const size_t* base_map, float* depth_buf,
                          int depth) const {
    const TreeNode& nd = tree->node(node);
    const int nh = sol.num_hands(p);
    if (nd.kind == NodeKind::kDecision) {
      const auto ch = tree->children(node);
      const int K = nd.num_children;
      if (nd.player == p) {
        const uint32_t* bid = ids.row(p, nd.street, board, nh);
        double* out_b = dst + base_map[node];
        for (int h = 0; h < nh; ++h) {
          const uint32_t k = bid[h];
          if (k != kNoTiedBucket) out_b[k] += double(reach_in[h]);
        }
        const float* sig = cur_sigma.data() + tables.base[node];
        float* child_r = depth_buf + size_t(depth) * size_t(nh);
        for (int a = 0; a < K; ++a) {
          const uint32_t cn = ch[size_t(a)];
          if (!has_dec[size_t(p)][cn]) continue;
          for (int h = 0; h < nh; ++h) {
            const uint32_t k = bid[h];
            child_r[h] = k == kNoTiedBucket ? 0.f : reach_in[h] * sig[size_t(k) * size_t(K) + size_t(a)];
          }
          walk_reach_subtree(p, sol, ids, cn, board, child_r, dst, base_map, depth_buf, depth + 1);
        }
      } else {
        for (int a = 0; a < K; ++a) {
          const uint32_t cn = ch[size_t(a)];
          if (!has_dec[size_t(p)][cn]) continue;
          walk_reach_subtree(p, sol, ids, cn, board, reach_in, dst, base_map, depth_buf, depth);
        }
      }
      return;
    }
    if (nd.kind == NodeKind::kChance) {
      const uint32_t cn = tree->children(node)[0];
      if (!has_dec[size_t(p)][cn]) return;
      const TreeLayout& lay = sol.layout();
      const Street next_st = Street(street_index(nd.street) + 1);
      const auto [b0, b1] = lay.child_boards(nd.street, board);
      const int nb = b1 - b0;
      if (nb <= 0) return;
      const float inv_nb = 1.0f / float(nb);
      const auto& p_hands = sol.hands(p);
      float* child_r = depth_buf + size_t(depth) * size_t(nh);
      for (int cb = b0; cb < b1; ++cb) {
        const BoardInstance& bi = lay.board(next_st, cb);
        const CardMask dealt_bit = card_bit(bi.cards[size_t(bi.num_cards - 1)]);
        for (int h = 0; h < nh; ++h)
          child_r[h] = (p_hands[size_t(h)].mask() & dealt_bit) ? 0.f : reach_in[h] * inv_nb;
        walk_reach_subtree(p, sol, ids, cn, cb, child_r, dst, base_map, depth_buf, depth + 1);
      }
    }
  }

  void walk_reach_root(int p, const Solver& sol, const TiedBuckets& ids, double wt, uint32_t node,
                       const float* reach_in, float* depth_buf, int depth, int depth_cap) {
    const TreeNode& nd = tree->node(node);
    const int nh = sol.num_hands(p);
    if (nd.kind == NodeKind::kDecision) {
      const auto ch = tree->children(node);
      const int K = nd.num_children;
      if (nd.player == p) {
        const uint32_t* bid = ids.row(p, nd.street, 0, nh);
        double* out_b = reach_acc.data() + infoset_base[node];
        for (int h = 0; h < nh; ++h) {
          const uint32_t k = bid[h];
          if (k != kNoTiedBucket) out_b[k] += wt * double(reach_in[h]);
        }
        const float* sig = cur_sigma.data() + tables.base[node];
        float* child_r = depth_buf + size_t(depth) * size_t(nh);
        for (int a = 0; a < K; ++a) {
          const uint32_t cn = ch[size_t(a)];
          if (!has_dec[size_t(p)][cn]) continue;
          for (int h = 0; h < nh; ++h) {
            const uint32_t k = bid[h];
            child_r[h] = k == kNoTiedBucket ? 0.f : reach_in[h] * sig[size_t(k) * size_t(K) + size_t(a)];
          }
          walk_reach_root(p, sol, ids, wt, cn, child_r, depth_buf, depth + 1, depth_cap);
        }
      } else {
        for (int a = 0; a < K; ++a) {
          const uint32_t cn = ch[size_t(a)];
          if (!has_dec[size_t(p)][cn]) continue;
          walk_reach_root(p, sol, ids, wt, cn, reach_in, depth_buf, depth, depth_cap);
        }
      }
      return;
    }
    if (nd.kind == NodeKind::kChance) {
      const uint32_t cn = tree->children(node)[0];
      const size_t sub_n = sub_infosets[size_t(p)][node];
      if (!has_dec[size_t(p)][cn] || sub_n == 0) return;
      const TreeLayout& lay = sol.layout();
      const Street next_st = Street(street_index(nd.street) + 1);
      const auto [b0, b1] = lay.child_boards(nd.street, 0);
      const int nb = b1 - b0;
      if (nb <= 0) return;
      const int chunks = std::min(kContractChunks, nb);
      if (reach_partial.size() < size_t(chunks) * sub_n) reach_partial.resize(size_t(chunks) * sub_n);
      const float inv_nb = 1.0f / float(nb);
      const auto& p_hands = sol.hands(p);
      const size_t* lbase = local_base[size_t(p)].data();
      pool->parallel_for(0, size_t(chunks), 1, [&](size_t ci, int) {
        double* part = reach_partial.data() + ci * sub_n;
        std::fill_n(part, sub_n, 0.0);
        std::vector<float> lbuf(size_t(depth_cap) * size_t(nh));
        float* child_r = lbuf.data();
        const int cb0 = b0 + int(int64_t(nb) * int64_t(ci) / chunks);
        const int cb1 = b0 + int(int64_t(nb) * int64_t(ci + 1) / chunks);
        for (int cb = cb0; cb < cb1; ++cb) {
          const BoardInstance& bi = lay.board(next_st, cb);
          const CardMask dealt_bit = card_bit(bi.cards[size_t(bi.num_cards - 1)]);
          for (int h = 0; h < nh; ++h)
            child_r[h] = (p_hands[size_t(h)].mask() & dealt_bit) ? 0.f : reach_in[h] * inv_nb;
          walk_reach_subtree(p, sol, ids, cn, cb, child_r, part, lbase, lbuf.data(), 1);
        }
      });
      for (const uint32_t dn : sub_nodes[size_t(p)][node]) {
        const size_t lb = local_base[size_t(p)][dn];
        const size_t gb = infoset_base[dn];
        const uint32_t nbuck = tables.buckets[dn];
        for (uint32_t k = 0; k < nbuck; ++k) {
          double sum = 0.0;
          for (int ci = 0; ci < chunks; ++ci) sum += reach_partial[size_t(ci) * sub_n + lb + size_t(k)];
          reach_acc[gb + size_t(k)] += wt * sum;
        }
      }
    }
  }

  void accumulate_own_reach(int p, const Member& x, double wt, std::span<const float> own_root) {
    if (!has_dec[size_t(p)][0]) return;
    const Solver& sol = *x.solver;
    const int nh = sol.num_hands(p);
    if (own_root.size() != size_t(nh))
      throw std::invalid_argument("TiedTrainer: own_root_reach size does not match num_hands(player)");
    bool any = false;
    for (const float v : own_root) any |= v > 0.f;
    if (!any) return;
    const int depth_cap = tree->max_depth() + 2;
    std::vector<float> rbuf(size_t(depth_cap) * size_t(nh));
    walk_reach_root(p, sol, x.ids, wt, 0, own_root.data(), rbuf.data(), 0, depth_cap);
  }

  void apply(int p, const DiscountFactors& d) {
    const auto& ns = nodes[size_t(p)];
    const double al = d.alpha, be = d.beta, ga = d.gamma;
    const bool keep = d.gamma != 0.f;
    const TiedAverageMode mode = opts.average_mode;
    const double iter_w = mode == TiedAverageMode::kLinear
                              ? double(t + 1)
                              : (mode == TiedAverageMode::kDcfrWeighted || mode == TiedAverageMode::kReachWeighted)
                                    ? std::pow(double(t + 1), opts.dcfr.gamma)
                                    : 1.0;
    pool->parallel_for(0, ns.size(), 1, [&](size_t i, int) {
      const uint32_t n = ns[i];
      const int K = tables.actions[n];
      const float u = 1.0f / float(K);
      const size_t base = tables.base[n];
      const size_t ibase = mode == TiedAverageMode::kReachWeighted ? infoset_base[n] : 0;
      for (uint32_t k = 0; k < tables.buckets[n]; ++k) {
        double* r = R.data() + base + size_t(k) * size_t(K);
        double* c = C.data() + base + size_t(k) * size_t(K);
        const double* x = acc.data() + base + size_t(k) * size_t(K);
        // The strategy the traversal played: the engine's regret matching on float(R) (trav_k).
        float s[kMaxActions];
        float D = 0;
        for (int a = 0; a < K; ++a) {
          const float v = float(r[a]);
          s[a] = v > 0.f ? v : 0.f;
          D = a == 0 ? s[a] : D + s[a];
        }
        for (int a = 0; a < K; ++a) s[a] = std::bit_cast<uint32_t>(D) == 0 ? u : s[a] / D;
        const double cw = mode == TiedAverageMode::kReachWeighted ? iter_w * reach_acc[ibase + size_t(k)] : iter_w;
        for (int a = 0; a < K; ++a) {
          if (mode == TiedAverageMode::kLegacyUnweighted)
            c[a] = keep ? c[a] * ga + double(s[a]) : double(s[a]);
          else
            c[a] += cw * double(s[a]);
          r[a] = r[a] * (std::signbit(r[a]) ? be : al) + x[a];
        }
      }
    });
  }

  // The iteration's discount factors and members (begin_iteration .. end_iteration).
  DiscountFactors cur_d{};
  std::vector<std::pair<int, double>> cur_list;
  bool in_iteration = false;

  void begin() {
    if (in_iteration) throw std::logic_error("TiedTrainer: begin_iteration inside an iteration");
    cur_d = discount_factors(opts.dcfr, t);
    cur_list = plan();
    in_iteration = true;
  }

  void train_player(int p, const Hooks* hooks) {
    if (!in_iteration) throw std::logic_error("TiedTrainer: train_player outside an iteration");
    if (p < 0 || p > 1) throw std::invalid_argument("TiedTrainer: player 0 or 1");
    const auto& list = cur_list;
    for (const uint32_t n : nodes[size_t(p)])
      std::fill(acc.begin() + std::ptrdiff_t(tables.base[n]),
                acc.begin() + std::ptrdiff_t(tables.base[n] + size_t(tables.buckets[n]) * tables.actions[n]), 0.0);
    if (opts.average_mode == TiedAverageMode::kReachWeighted) {
      for (const uint32_t n : nodes[size_t(p)])
        std::fill_n(reach_acc.data() + infoset_base[n], tables.buckets[n], 0.0);
      refresh_sigma(p);
    }
    // p = 1 walks the members backwards: with fewer engines resident than members, the last ones of p = 0's
    // walk are still built.
    for (size_t j = 0; j < list.size(); ++j) {
      const auto [f, wt] = list[p == 0 ? j : list.size() - 1 - j];
      if (hooks && hooks->skip && hooks->skip(f)) continue;  // before acquire: no engine build for it
      Member& x = acquire(f);
      if (hooks && hooks->before && !hooks->before(f, *x.access)) continue;
      auto t0 = std::chrono::steady_clock::now();
      for (int q = 0; q < 2; ++q)
        if (x.ver[size_t(q)] != version[size_t(q)]) {
          x.access->expand(q, tables, R.data(), x.ids);
          x.ver[size_t(q)] = version[size_t(q)];
        }
      stats.expand_s += seconds_since(t0);
      t0 = std::chrono::steady_clock::now();
      x.access->traverse(p);
      x.ver[size_t(p)] = -1;
      stats.traverse_s += seconds_since(t0);
      if (hooks && hooks->after) hooks->after(f, wt, *x.access);
      t0 = std::chrono::steady_clock::now();
      x.access->contract(p, tables, x.ids, wt, acc.data());
      if (opts.average_mode == TiedAverageMode::kReachWeighted) {
        std::span<const float> own_root;
        if (hooks && hooks->own_root_reach) own_root = hooks->own_root_reach(f, p);
        if (own_root.empty()) own_root = x.solver->initial_weights(p);
        accumulate_own_reach(p, x, wt, own_root);
      }
      stats.contract_s += seconds_since(t0);
      if (p == 0) ++stats.flop_traversals;  // one per flop-iteration (both players' traversals)
    }
    const auto t0 = std::chrono::steady_clock::now();
    apply(p, cur_d);
    ++version[size_t(p)];
    stats.apply_s += seconds_since(t0);
  }

  void evaluate_player(int p, const Hooks& hooks) {
    if (in_iteration) throw std::logic_error("TiedTrainer: evaluate_player inside an iteration");
    if (p < 0 || p > 1) throw std::invalid_argument("TiedTrainer: player 0 or 1");
    for (int f = 0; f < int(m.size()); ++f) {
      if (!(w[size_t(f)] > 0)) continue;
      if (hooks.skip && hooks.skip(f)) continue;
      Member& x = acquire(f);
      if (hooks.before && !hooks.before(f, *x.access)) continue;
      for (int q = 0; q < 2; ++q)
        if (x.ver[size_t(q)] != version[size_t(q)]) {
          x.access->expand(q, tables, R.data(), x.ids);
          x.ver[size_t(q)] = version[size_t(q)];
        }
      x.access->traverse(p);
      x.ver[size_t(p)] = -1;
      if (hooks.after) hooks.after(f, w[size_t(f)], *x.access);
    }
  }

  void end() {
    if (!in_iteration) throw std::logic_error("TiedTrainer: end_iteration outside an iteration");
    in_iteration = false;
    ++t;
  }

  void iterate_once() {
    begin();
    for (int p = 0; p < 2; ++p) train_player(p, nullptr);
    end();
  }

  double member_expl(Member& x) {
    x.access->write_average(tables, C.data(), x.ids);
    return x.solver->exploitability();
  }

  // Every member's exploitability, leaving training's state as it was: the built engines are evaluated in
  // place (their rows are scratch; last_use untouched); under a resident cap the others are built one at a
  // time in the least recently used engine's slot, which is rebuilt at the end. Those builds count as eval_*.
  std::vector<double> member_expl_all() {
    std::vector<double> e(m.size(), 0.0);
    std::vector<int> cold;
    for (int f = 0; f < int(m.size()); ++f) {
      if (m[size_t(f)].solver)
        e[size_t(f)] = member_expl(m[size_t(f)]);
      else
        cold.push_back(f);
    }
    if (cold.empty()) return e;
    const int lent = built >= resident_cap() ? lru(-1) : -1;
    if (lent >= 0) release(lent);
    for (const int f : cold) {
      stats.eval_build_s += build(f);
      ++stats.eval_builds;
      e[size_t(f)] = member_expl(m[size_t(f)]);
      release(f);
    }
    if (lent >= 0) {
      stats.eval_build_s += build(lent);
      ++stats.eval_builds;
    }
    return e;
  }
};

TiedTrainer::TiedTrainer(const ActionTree& tree, std::vector<double> weights, Factory make,
                         std::array<uint32_t, kNumStreets> num_buckets, TiedBucketFn fn, TiedOptions opts)
    : impl_(std::make_unique<Impl>(tree, std::move(weights), std::move(make), num_buckets, std::move(fn),
                                   std::vector<TiedBuckets>{}, opts)) {}

TiedTrainer::TiedTrainer(const ActionTree& tree, std::vector<double> weights, Factory make,
                         std::array<uint32_t, kNumStreets> num_buckets, std::vector<TiedBuckets> ids,
                         TiedOptions opts)
    : impl_(std::make_unique<Impl>(tree, std::move(weights), std::move(make), num_buckets, TiedBucketFn{},
                                   std::move(ids), opts)) {}

TiedTrainer::~TiedTrainer() = default;

void TiedTrainer::iterate(int n) {
  for (int i = 0; i < n; ++i) impl_->iterate_once();
}
void TiedTrainer::begin_iteration() { impl_->begin(); }
void TiedTrainer::train_player(int p, const Hooks& hooks) { impl_->train_player(p, &hooks); }
void TiedTrainer::end_iteration() { impl_->end(); }
void TiedTrainer::evaluate_player(int p, const Hooks& hooks) { impl_->evaluate_player(p, hooks); }
uint32_t TiedTrainer::iterations() const { return impl_->t; }
int TiedTrainer::num_members() const { return int(impl_->m.size()); }
double TiedTrainer::weight(int member) const { return impl_->w.at(size_t(member)); }

std::vector<double> TiedTrainer::member_exploitability() {
  return impl_->member_expl_all();
}
double TiedTrainer::exploitability() {
  const std::vector<double> e = member_exploitability();
  double s = 0;
  for (size_t f = 0; f < e.size(); ++f) s += impl_->w[f] * e[f];
  return s;
}
double TiedTrainer::exploitability_pct() {
  return 100.0 * exploitability() / impl_->tree->config().starting_pot;
}

const TiedTables& TiedTrainer::tables() const { return impl_->tables; }
const std::vector<double>& TiedTrainer::regrets() const { return impl_->R; }
const std::vector<double>& TiedTrainer::cumulative() const { return impl_->C; }
std::vector<double> TiedTrainer::average_strategy(uint32_t node, uint32_t bucket) const {
  const TiedTables& T = impl_->tables;
  if (node >= T.actions.size() || !T.actions[node] || bucket >= T.buckets[node])
    throw std::invalid_argument("TiedTrainer::average_strategy: not a decision node / bucket");
  const int K = T.actions[node];
  std::vector<double> s(static_cast<size_t>(K));
  double sum = 0;
  for (int a = 0; a < K; ++a) sum += s[size_t(a)] = impl_->C[T.entry(node, bucket, a)];
  for (double& x : s) x = sum > 0 ? x / sum : 1.0 / K;
  return s;
}
const std::vector<int>& TiedTrainer::last_draw() const { return impl_->draw; }
const TiedStats& TiedTrainer::stats() const { return impl_->stats; }
size_t TiedTrainer::memory_bytes() const {
  size_t b = (impl_->R.capacity() + impl_->C.capacity() + impl_->acc.capacity() +
              impl_->reach_acc.capacity() + impl_->reach_partial.capacity()) *
                 sizeof(double) +
             impl_->cur_sigma.capacity() * sizeof(float);
  for (const auto& x : impl_->m) {
    if (x.solver) b += x.solver->memory_bytes();
    for (const auto& pv : x.ids.ids)
      for (const auto& v : pv) b += v.capacity() * sizeof(uint32_t);
  }
  return b;
}
Solver& TiedTrainer::solver(int member) { return *impl_->acquire(member).solver; }
int TiedTrainer::num_threads() const { return impl_->pool->num_threads(); }

}  // namespace gs
