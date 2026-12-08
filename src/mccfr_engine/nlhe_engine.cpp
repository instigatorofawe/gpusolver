// nlhe_mccfr training and sampled values (MC6): see nlhe_engine.hpp.
#include "mccfr_engine/nlhe_engine.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace gs::mccfr::nlhe {

namespace {
constexpr int K = 169;
constexpr int64_t kChunk = 1024;  // deals per work item and per partial sum (reduced in chunk order)

std::unique_ptr<ThreadPool> make_pool(int threads, ThreadQos qos) {
  ThreadPoolOptions o;
  o.num_threads = threads;
  o.qos = qos;
  return std::make_unique<ThreadPool>(o);
}

// Every seat's utility at `node` under `profile` on one deal: the subtree walked with each actor's row.
void walk(const PreflopGame& g, std::span<const double> profile, int32_t node, Deal& d, double* u) {
  const rules::PreflopTree& t = g.rules_tree();
  const rules::Node& nd = t.node(node);
  const int n = g.num_players();
  if (nd.kind != rules::NodeKind::kDecision) {
    g.utilities(uint32_t(node), d, u);
    return;
  }
  const size_t k = nd.num_edges;
  const double* row = profile.data() + size_t(K) * size_t(t.action_offset(nd.decision)) + size_t(d.cls[size_t(nd.actor)]) * k;
  std::fill(u, u + n, 0.0);
  double tmp[kMaxSeats];
  const auto edges = t.edges(node);
  for (size_t a = 0; a < k; ++a) {
    if (!(row[a] > 0)) continue;
    walk(g, profile, edges[a].child, d, tmp);
    for (int s = 0; s < n; ++s) u[s] += row[a] * tmp[s];
  }
}

void check_profile(const PreflopGame& g, std::span<const double> profile) {
  const auto& t = g.rules_tree();
  const size_t want = size_t(K) * size_t(t.counts().actions);
  if (profile.size() != want)
    throw std::invalid_argument("profile has " + std::to_string(profile.size()) + " entries, the tree needs " +
                                std::to_string(want));
}
}  // namespace

TrainerOptions default_options(bool has_flop_roots) {
  TrainerOptions o;
  o.mode = has_flop_roots ? Mode::kHogwild : Mode::kDeterministic;
  o.seed = 1;
  o.batch = 1024;
  o.iterations_per_round = 16384;
  o.epoch_iterations = has_flop_roots ? 64 * o.iterations_per_round : o.iterations_per_round;
  o.discount_until = 0;
  o.pass_every = 16;
  o.average = AveragePolicy::kPerNode;
  return o;
}

struct Engine::Impl {
  rules::PreflopTree tree;
  std::shared_ptr<const pushfold::ClassTables> tables;
  PreflopGame game;
  std::unique_ptr<ThreadPool> pool;
  Trainer<PreflopGame> trainer;

  static GameSettings with_tables(GameSettings s, const pushfold::ClassTables* t) {
    s.tables = t;
    return s;
  }
  Impl(rules::PreflopTree tr, GameSettings settings, std::shared_ptr<const pushfold::ClassTables> tb,
       TrainerOptions opts, int threads, ThreadQos qos)
      : tree(std::move(tr)),
        tables(std::move(tb)),
        game(tree, with_tables(std::move(settings), tables.get())),
        pool(make_pool(threads, qos)),
        trainer(game, opts, *pool) {}
};

Engine::Engine(rules::PreflopTree tree, GameSettings settings, std::shared_ptr<const pushfold::ClassTables> tables,
               TrainerOptions options, int threads, ThreadQos qos)
    : impl_(std::make_unique<Impl>(std::move(tree), std::move(settings), std::move(tables), options, threads, qos)) {}
Engine::~Engine() = default;

const rules::PreflopTree& Engine::tree() const { return impl_->tree; }
const PreflopGame& Engine::game() const { return impl_->game; }
const TrainerOptions& Engine::options() const { return impl_->trainer.options(); }
ThreadPool& Engine::pool() { return *impl_->pool; }
void Engine::run_rounds(uint64_t n) { impl_->trainer.run_rounds(n); }
void Engine::set_threads(int threads, ThreadQos qos) {
  if (threads == impl_->pool->num_threads()) {
    impl_->pool->set_qos(qos);
    return;
  }
  auto fresh = make_pool(threads, qos);
  impl_->trainer.set_pool(*fresh);
  impl_->pool = std::move(fresh);
}
int Engine::threads() const { return impl_->pool->num_threads(); }
uint64_t Engine::iteration() const { return impl_->trainer.iteration(); }
uint64_t Engine::rounds() const { return impl_->trainer.rounds(); }
uint64_t Engine::epoch() const { return impl_->trainer.epoch(); }
double Engine::weight() const { return impl_->trainer.weight(); }
std::vector<double> Engine::avg_pos_regret() const { return impl_->trainer.avg_pos_regret(); }
uint64_t Engine::swa_multiparty_nodes() const { return impl_->trainer.swa_multiparty_nodes(); }
uint64_t Engine::store_bytes() const { return impl_->trainer.store().bytes(); }
uint64_t Engine::store_hash() const { return impl_->trainer.store().hash(); }
uint64_t Engine::infoset_actions() const { return impl_->trainer.store().layout().infoset_actions; }

void Engine::average_strategy(int32_t node, int cls, double* out) const {
  impl_->trainer.average_strategy(uint32_t(node), uint32_t(cls), out);
}

Profile Engine::average_profile() const {
  const rules::PreflopTree& t = impl_->tree;
  Profile p(size_t(K) * size_t(t.counts().actions));
  const auto& dec = t.decision_nodes();
  for (size_t d = 0; d < dec.size(); ++d) {
    const size_t k = t.node(dec[d]).num_edges;
    double* base = p.data() + size_t(K) * size_t(t.action_offset(int32_t(d)));
    for (int c = 0; c < K; ++c) impl_->trainer.average_strategy(uint32_t(dec[d]), uint32_t(c), base + size_t(c) * k);
  }
  return p;
}

TrainerState Engine::state() const { return impl_->trainer.state(); }
void Engine::export_tables(std::vector<float>& regrets, std::vector<double>& averages) const {
  const uint64_t n = impl_->trainer.store().layout().infoset_actions;
  regrets.resize(n);
  averages.resize(n);
  impl_->trainer.store().export_regrets(regrets);
  impl_->trainer.store().export_averages(averages);
}
void Engine::restore(const TrainerState& s, std::span<const float> regrets, std::span<const double> averages) {
  const uint64_t n = impl_->trainer.store().layout().infoset_actions;
  if (regrets.size() != n || averages.size() != n)
    throw std::invalid_argument("checkpoint tables have " + std::to_string(regrets.size()) + " entries, the tree " +
                                std::to_string(n));
  impl_->trainer.restore(s, regrets, averages);
}

// ---------------------------------------------------------------------------------------------------------
// Sampled values

SampledValues root_values(const PreflopGame& g, std::span<const double> profile, int64_t deals, uint64_t seed,
                          ThreadPool* pool) {
  check_profile(g, profile);
  const int n = g.num_players();
  const int64_t chunks = (std::max<int64_t>(deals, 1) + kChunk - 1) / kChunk;
  std::vector<double> part(size_t(chunks) * size_t(2 * n), 0.0);
  auto body = [&](size_t ch, int) {
    double* acc = part.data() + ch * size_t(2 * n);
    const int64_t b = int64_t(ch) * kChunk, e = std::min<int64_t>(b + kChunk, deals);
    Deal d{};
    double u[kMaxSeats];
    for (int64_t i = b; i < e; ++i) {
      RngStream rng(seed, uint64_t(i), 0, RngPurpose::kValuePass);
      g.deal(rng, d);
      walk(g, profile, 0, d, u);
      for (int s = 0; s < n; ++s) {
        acc[2 * s] += u[s];
        acc[2 * s + 1] += u[s] * u[s];
      }
    }
  };
  if (pool) pool->parallel_for(0, size_t(chunks), 1, body);
  else
    for (size_t ch = 0; ch < size_t(chunks); ++ch) body(ch, 0);
  SampledValues r;
  r.deals = deals;
  r.mean.assign(size_t(n), 0.0);
  r.se.assign(size_t(n), 0.0);
  std::vector<double> sq(size_t(n), 0.0);
  for (int64_t ch = 0; ch < chunks; ++ch)
    for (int s = 0; s < n; ++s) {
      r.mean[size_t(s)] += part[size_t(ch) * size_t(2 * n) + size_t(2 * s)];
      sq[size_t(s)] += part[size_t(ch) * size_t(2 * n) + size_t(2 * s + 1)];
    }
  const double D = double(std::max<int64_t>(deals, 1));
  for (int s = 0; s < n; ++s) {
    r.mean[size_t(s)] /= D;
    const double var = std::max(0.0, sq[size_t(s)] / D - r.mean[size_t(s)] * r.mean[size_t(s)]);
    r.se[size_t(s)] = deals > 1 ? std::sqrt(var / (D - 1)) : 0.0;
  }
  return r;
}

NodeValues node_values(const PreflopGame& g, std::span<const double> profile, std::span<const int32_t> line,
                       int64_t deals, uint64_t seed, ThreadPool* pool) {
  check_profile(g, profile);
  if (line.empty() || line.front() != 0) throw std::invalid_argument("node_values: the line starts at the root");
  const rules::PreflopTree& t = g.rules_tree();
  const int n = g.num_players();
  const int32_t node = line.back();
  const rules::Node& nd = t.node(node);
  const bool decision = nd.kind == rules::NodeKind::kDecision;
  const size_t k = decision ? nd.num_edges : 0;
  const auto commit = t.commit(node);
  const auto dead = t.dead();
  double paid[kMaxSeats];
  for (int s = 0; s < n; ++s) paid[s] = double(commit[size_t(s)] + dead[size_t(s)]);
  // Per chunk: ev sums and weights per seat x class, then the actor's action sums per action x class.
  const size_t stride = size_t(2 * n * K) + 2 * k * K;
  const int64_t chunks = (std::max<int64_t>(deals, 1) + kChunk - 1) / kChunk;
  std::vector<double> part(size_t(chunks) * stride, 0.0);
  auto body = [&](size_t ch, int) {
    double* acc = part.data() + ch * stride;
    double* aev = acc + size_t(2 * n * K);
    const int64_t b = int64_t(ch) * kChunk, e = std::min<int64_t>(b + kChunk, deals);
    Deal d{};
    double u[kMaxSeats], uc[kMaxSeats];
    for (int64_t i = b; i < e; ++i) {
      RngStream rng(seed, uint64_t(i), 0, RngPurpose::kValuePass);
      g.deal(rng, d);
      // Each seat's own reach along the line.
      double reach[kMaxSeats];
      std::fill(reach, reach + n, 1.0);
      for (size_t j = 0; j + 1 < line.size(); ++j) {
        const rules::Node& p = t.node(line[j]);
        if (p.kind != rules::NodeKind::kDecision) break;
        const size_t pk = p.num_edges;
        const int a = int(t.node(line[j + 1]).index_in_parent);
        reach[p.actor] *= profile[size_t(K) * size_t(t.action_offset(p.decision)) + size_t(d.cls[size_t(p.actor)]) * pk +
                                  size_t(a)];
      }
      bool any = false;
      double w[kMaxSeats];
      for (int s = 0; s < n; ++s) {
        double x = 1;
        for (int q = 0; q < n; ++q)
          if (q != s) x *= reach[q];
        w[s] = x;
        any = any || x > 0;
      }
      if (!any) continue;
      walk(g, profile, node, d, u);
      for (int s = 0; s < n; ++s) {
        if (!(w[s] > 0)) continue;
        const size_t c = d.cls[size_t(s)];
        acc[size_t(s * K) + c] += w[s] * (u[s] + paid[s]);
        acc[size_t(n * K + s * K) + c] += w[s];
      }
      if (decision && w[nd.actor] > 0) {
        const int a0 = nd.actor;
        const size_t c = d.cls[size_t(a0)];
        const auto edges = t.edges(node);
        for (size_t a = 0; a < k; ++a) {
          walk(g, profile, edges[a].child, d, uc);
          aev[a * K + c] += w[a0] * (uc[a0] + paid[a0]);
        }
      }
    }
  };
  if (pool) pool->parallel_for(0, size_t(chunks), 1, body);
  else
    for (size_t ch = 0; ch < size_t(chunks); ++ch) body(ch, 0);
  std::vector<double> tot(stride, 0.0);
  for (int64_t ch = 0; ch < chunks; ++ch)
    for (size_t j = 0; j < stride; ++j) tot[j] += part[size_t(ch) * stride + j];
  NodeValues r;
  r.deals = deals;
  const double nan = std::numeric_limits<double>::quiet_NaN();
  r.ev.assign(size_t(n * K), nan);
  r.weight.assign(size_t(n * K), 0.0);
  r.action_ev.assign(k * K, nan);
  for (int s = 0; s < n; ++s)
    for (int c = 0; c < K; ++c) {
      const double w = tot[size_t(n * K + s * K + c)];
      r.weight[size_t(s * K + c)] = w;
      if (w > 0) r.ev[size_t(s * K + c)] = tot[size_t(s * K + c)] / w;
    }
  if (decision)
    for (size_t a = 0; a < k; ++a)
      for (int c = 0; c < K; ++c) {
        const double w = tot[size_t(n * K + nd.actor * K + c)];
        if (w > 0) r.action_ev[a * K + size_t(c)] = tot[size_t(2 * n * K) + a * K + size_t(c)] / w;
      }
  return r;
}

}  // namespace gs::mccfr::nlhe
