// nlhe_mccfr training on the variant game (PL8 second slice): see variant_engine.hpp.
#include "mccfr_engine/variant_engine.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

namespace gs::mccfr::variant {

namespace {
constexpr int64_t kChunk = 1024;  // deals per work item and per partial sum (reduced in chunk order)

std::unique_ptr<ThreadPool> make_pool(int threads, ThreadQos qos) {
  ThreadPoolOptions o;
  o.num_threads = threads;
  o.qos = qos;
  return std::make_unique<ThreadPool>(o);
}

template <class Tr>
class TrainerPolicy final : public nlhe::PostflopPolicy {
 public:
  explicit TrainerPolicy(const Tr& t) : t_(t) {}
  void row(uint32_t node, uint32_t bucket, double* out) const override { t_.average_strategy(node, bucket, out); }

 private:
  const Tr& t_;
};

// Every seat's utility at public node `node` on one deal (nlhe_engine.cpp walk() for the variant game).
void walk(const VariantGame& g, std::span<const double> pre, const nlhe::PostflopPolicy* post, uint32_t node, Deal& d,
          RngStream& rng, double* u) {
  const rules::PreflopTree& t = g.rules_tree();
  const PublicTree& pt = g.tree();
  const int n = g.num_players();
  const size_t C = g.classes().count();
  for (;;) {
    const PublicNode& pn = pt.nodes[node];
    if (pn.kind == NodeKind::kTerminal) {
      g.utilities(node, d, u);
      return;
    }
    if (pn.kind == NodeKind::kChance) {
      node = pt.child(node, 0);
      continue;
    }
    if (node >= g.preflop_nodes()) {
      double row[kMaxActions];
      post->row(node, g.infoset_class(node, d), row);
      double x = rng.uniform();
      uint32_t pick = 0;
      for (uint32_t a = 0; a < pn.num_children; ++a) {
        if (!(row[a] > 0)) continue;
        pick = a;
        x -= row[a];
        if (x < 0) break;
      }
      node = pt.child(node, pick);
      continue;
    }
    break;
  }
  const rules::Node& nd = t.node(int32_t(node));
  const size_t k = nd.num_edges;
  const double* row = pre.data() + C * size_t(t.action_offset(nd.decision)) + size_t(d.cls[size_t(nd.actor)]) * k;
  std::fill(u, u + n, 0.0);
  double tmp[kMaxSeats];
  for (size_t a = 0; a < k; ++a) {
    if (!(row[a] > 0)) continue;
    walk(g, pre, post, pt.child(node, uint32_t(a)), d, rng, tmp);
    for (int s = 0; s < n; ++s) u[s] += row[a] * tmp[s];
  }
}
}  // namespace

struct Engine::Impl {
  rules::PreflopTree tree;
  VariantGame game;
  std::unique_ptr<ThreadPool> pool;
  Trainer<VariantGame> trainer;
  TrainerPolicy<Trainer<VariantGame>> post_policy{trainer};

  Impl(rules::PreflopTree tr, GameSettings settings, TrainerOptions opts, int threads, ThreadQos qos)
      : tree(std::move(tr)),
        game(tree, std::move(settings)),
        pool(make_pool(threads, qos)),
        trainer(game, opts, *pool) {}
};

Engine::Engine(rules::PreflopTree tree, GameSettings settings, TrainerOptions options, int threads, ThreadQos qos)
    : impl_(std::make_unique<Impl>(std::move(tree), std::move(settings), options, threads, qos)) {}
Engine::~Engine() = default;

const rules::PreflopTree& Engine::tree() const { return impl_->tree; }
const VariantGame& Engine::game() const { return impl_->game; }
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
std::vector<double> Engine::avg_pos_regret() const { return impl_->trainer.avg_pos_regret(); }
uint64_t Engine::swa_multiparty_nodes() const { return impl_->trainer.swa_multiparty_nodes(); }
uint64_t Engine::store_bytes() const { return impl_->trainer.store().bytes(); }
uint64_t Engine::store_hash() const { return impl_->trainer.store().hash(); }
uint64_t Engine::infoset_actions() const { return impl_->trainer.store().layout().infoset_actions; }
TrainerStats Engine::stats() const { return impl_->trainer.stats(); }
void Engine::average_strategy(uint32_t node, uint32_t cls, double* out) const {
  impl_->trainer.average_strategy(node, cls, out);
}
const nlhe::PostflopPolicy& Engine::postflop_policy() const { return impl_->post_policy; }

Profile Engine::average_profile() const {
  const rules::PreflopTree& t = impl_->tree;
  const size_t C = classes();
  Profile p(C * size_t(t.counts().actions));
  const auto& dec = t.decision_nodes();
  for (size_t d = 0; d < dec.size(); ++d) {
    const size_t k = t.node(dec[d]).num_edges;
    double* base = p.data() + C * size_t(t.action_offset(int32_t(d)));
    for (size_t c = 0; c < C; ++c) impl_->trainer.average_strategy(uint32_t(dec[d]), uint32_t(c), base + c * k);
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

nlhe::SampledValues root_values(const VariantGame& g, std::span<const double> profile,
                                const nlhe::PostflopPolicy* postflop, int64_t deals, uint64_t seed, ThreadPool* pool) {
  const size_t want = size_t(g.classes().count()) * size_t(g.rules_tree().counts().actions);
  if (profile.size() != want)
    throw std::invalid_argument("profile has " + std::to_string(profile.size()) + " entries, the tree needs " +
                                std::to_string(want));
  if (g.has_postflop() && !postflop) throw std::invalid_argument("a blueprint's values need its postflop strategy");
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
      walk(g, profile, postflop, 0, d, rng, u);
      for (int s = 0; s < n; ++s) {
        acc[2 * s] += u[s];
        acc[2 * s + 1] += u[s] * u[s];
      }
    }
  };
  if (pool) pool->parallel_for(0, size_t(chunks), 1, body);
  else
    for (size_t ch = 0; ch < size_t(chunks); ++ch) body(ch, 0);
  nlhe::SampledValues r;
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

}  // namespace gs::mccfr::variant
