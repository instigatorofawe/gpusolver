// nlhe_mccfr training and sampled values (MC6): see nlhe_engine.hpp.
#include "mccfr_engine/nlhe_engine.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

#include "gpusolver/combos.hpp"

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

// Every seat's utility at public node `node` under `pol` on one deal: preflop decisions enumerated with each
// actor's class row, chance nodes followed, postflop decisions played out (one action sampled from the bucket
// row, an unbiased estimate of the subtree's value).
void walk(const PreflopGame& g, const Policy& pol, uint32_t node, Deal& d, RngStream& rng, double* u) {
  const rules::PreflopTree& t = g.rules_tree();
  const PublicTree& pt = g.tree();
  const int n = g.num_players();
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
      pol.postflop->row(node, g.infoset_class(node, d), row);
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
  const double* row = pol.preflop.data() + size_t(K) * size_t(t.action_offset(nd.decision)) +
                      size_t(d.cls[size_t(nd.actor)]) * k;
  std::fill(u, u + n, 0.0);
  double tmp[kMaxSeats];
  for (size_t a = 0; a < k; ++a) {
    if (!(row[a] > 0)) continue;
    walk(g, pol, pt.child(node, uint32_t(a)), d, rng, tmp);
    for (int s = 0; s < n; ++s) u[s] += row[a] * tmp[s];
  }
}

// The actor's strategy row at a decision node of the public tree.
void policy_row(const PreflopGame& g, const Policy& pol, uint32_t node, Deal& d, double* out) {
  const PublicNode& pn = g.tree().nodes[node];
  if (node >= g.preflop_nodes()) {
    pol.postflop->row(node, g.infoset_class(node, d), out);
    return;
  }
  const rules::PreflopTree& t = g.rules_tree();
  const rules::Node& nd = t.node(int32_t(node));
  const double* row = pol.preflop.data() + size_t(K) * size_t(t.action_offset(nd.decision)) +
                      size_t(d.cls[size_t(pn.actor)]) * nd.num_edges;
  std::copy(row, row + nd.num_edges, out);
}

void check_profile(const PreflopGame& g, std::span<const double> profile) {
  const auto& t = g.rules_tree();
  const size_t want = size_t(K) * size_t(t.counts().actions);
  if (profile.size() != want)
    throw std::invalid_argument("profile has " + std::to_string(profile.size()) + " entries, the tree needs " +
                                std::to_string(want));
}
void check_policy(const PreflopGame& g, const Policy& pol) {
  check_profile(g, pol.preflop);
  if (g.has_postflop() && !pol.postflop) throw std::invalid_argument("a blueprint's values need its postflop strategy");
}

// Postflop rows straight from the trainer's averages (uniform where never reached).
template <class Tr>
class TrainerPolicy final : public PostflopPolicy {
 public:
  explicit TrainerPolicy(const Tr& t) : t_(t) {}
  void row(uint32_t node, uint32_t bucket, double* out) const override { t_.average_strategy(node, bucket, out); }

 private:
  const Tr& t_;
};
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
  TrainerPolicy<Trainer<PreflopGame>> post_policy{trainer};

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
const PostflopPolicy& Engine::postflop_policy() const { return impl_->post_policy; }
TrainerStats Engine::stats() const { return impl_->trainer.stats(); }
const float* Engine::regrets(uint32_t node, uint32_t cls) const { return impl_->trainer.store().regrets(node, cls); }
const double* Engine::averages(uint32_t node, uint32_t cls) const { return impl_->trainer.store().averages(node, cls); }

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

void Engine::set_locks(std::span<const InfosetLock> locks) {
  for (const InfosetLock& l : locks)
    if (l.node >= impl_->game.preflop_nodes())
      throw std::invalid_argument("mccfr: node " + std::to_string(l.node) +
                                  " is a postflop (bucket) node: only preflop decisions can be locked");
  impl_->trainer.set_locks(locks);
}
uint64_t Engine::locked_infosets() const { return impl_->trainer.locked_infosets(); }
bool Engine::locked(uint32_t node, uint32_t cls) const { return impl_->trainer.locked(node, cls) != nullptr; }

void Engine::set_strategy(uint32_t node, uint32_t cls, std::span<const double> strategy, double reg_scale) {
  const PublicTree& pt = impl_->game.tree();
  if (node >= impl_->game.preflop_nodes() || pt.nodes[node].kind != NodeKind::kDecision)
    throw std::invalid_argument("mccfr: set_strategy needs a preflop decision node");
  const PublicNode& n = pt.nodes[node];
  if (cls >= n.num_classes || strategy.size() != n.num_children || !(reg_scale > 0))
    throw std::invalid_argument("mccfr: set_strategy: class, strategy size or scale out of range");
  double sum = 0;
  for (double x : strategy) {
    if (!std::isfinite(x) || x < 0) throw std::invalid_argument("mccfr: set_strategy: entries must be finite and >= 0");
    sum += x;
  }
  if (!(sum > 0)) throw std::invalid_argument("mccfr: set_strategy: the entries sum to 0");
  Store& st = impl_->trainer.store();
  float* r = st.regrets(node, cls);
  double* a = st.averages(node, cls);
  for (uint32_t i = 0; i < n.num_children; ++i) {
    const double v = strategy[i] / sum;  // normalized: the averages weigh one visit
    r[i] = float(reg_scale * v);
    a[i] = v;
  }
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
  return root_values(g, Policy{profile, nullptr}, deals, seed, pool);
}

SampledValues root_values(const PreflopGame& g, const Policy& pol, int64_t deals, uint64_t seed, ThreadPool* pool) {
  check_policy(g, pol);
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
      walk(g, pol, 0, d, rng, u);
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
  return node_values(g, Policy{profile, nullptr}, line, {}, deals, seed, pool);
}

NodeValues node_values(const PreflopGame& g, const Policy& pol, std::span<const int32_t> line,
                       std::span<const Card> board, int64_t deals, uint64_t seed, ThreadPool* pool) {
  check_policy(g, pol);
  if (line.empty() || line.front() != 0) throw std::invalid_argument("node_values: the line starts at the root");
  const PublicTree& pt = g.tree();
  const int n = g.num_players();
  const uint32_t node = uint32_t(line.back());
  const PublicNode& nd = pt.nodes[node];
  const bool decision = nd.kind == NodeKind::kDecision;
  const size_t k = decision ? nd.num_children : 0;
  const bool post = node >= g.preflop_nodes();
  const int C = post ? kNumCombos : K;  // per combo at a postflop node (the board is fixed), else per class
  double paid[kMaxSeats];
  for (int s = 0; s < n; ++s) paid[s] = g.paid_at(node, s);
  // The child index taken at each line step.
  std::vector<uint32_t> taken(line.size(), 0);
  for (size_t j = 0; j + 1 < line.size(); ++j) {
    const auto kids = pt.child_ids(uint32_t(line[j]));
    const auto it = std::find(kids.begin(), kids.end(), uint32_t(line[j + 1]));
    if (it == kids.end()) throw std::invalid_argument("node_values: the line is not a path of the tree");
    taken[j] = uint32_t(it - kids.begin());
  }
  // Per chunk: ev sums and weights per seat x class, then the actor's action sums per action x class.
  const size_t stride = size_t(2 * n * C) + 2 * k * size_t(C);
  const int64_t chunks = (std::max<int64_t>(deals, 1) + kChunk - 1) / kChunk;
  std::vector<double> part(size_t(chunks) * stride, 0.0);
  auto body = [&](size_t ch, int) {
    double* acc = part.data() + ch * stride;
    double* aev = acc + size_t(2 * n * C);
    const int64_t b = int64_t(ch) * kChunk, e = std::min<int64_t>(b + kChunk, deals);
    Deal d{};
    double u[kMaxSeats], uc[kMaxSeats], row[kMaxActions];
    for (int64_t i = b; i < e; ++i) {
      RngStream rng(seed, uint64_t(i), 0, RngPurpose::kValuePass);
      if (board.empty()) g.deal(rng, d);
      else g.deal_fixed(rng, d, board);
      // Each seat's own reach along the line.
      double reach[kMaxSeats];
      std::fill(reach, reach + n, 1.0);
      for (size_t j = 0; j + 1 < line.size(); ++j) {
        const PublicNode& p = pt.nodes[uint32_t(line[j])];
        if (p.kind != NodeKind::kDecision) continue;
        policy_row(g, pol, uint32_t(line[j]), d, row);
        reach[p.actor] *= row[taken[j]];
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
      walk(g, pol, node, d, rng, u);
      const auto index = [&](int s) -> size_t {
        return post ? size_t(combo_index(d.hole[size_t(s)])) : size_t(d.cls[size_t(s)]);
      };
      for (int s = 0; s < n; ++s) {
        if (!(w[s] > 0)) continue;
        const size_t c = index(s);
        acc[size_t(s * C) + c] += w[s] * (u[s] + paid[s]);
        acc[size_t(n * C + s * C) + c] += w[s];
      }
      if (decision && w[nd.actor] > 0) {
        const int a0 = nd.actor;
        const size_t c = index(a0);
        for (size_t a = 0; a < k; ++a) {
          walk(g, pol, pt.child(node, uint32_t(a)), d, rng, uc);
          aev[a * size_t(C) + c] += w[a0] * (uc[a0] + paid[a0]);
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
  r.classes = C;
  const double nan = std::numeric_limits<double>::quiet_NaN();
  r.ev.assign(size_t(n * C), nan);
  r.weight.assign(size_t(n * C), 0.0);
  r.action_ev.assign(k * size_t(C), nan);
  for (int s = 0; s < n; ++s)
    for (int c = 0; c < C; ++c) {
      const double w = tot[size_t(n * C + s * C + c)];
      r.weight[size_t(s * C + c)] = w;
      if (w > 0) r.ev[size_t(s * C + c)] = tot[size_t(s * C + c)] / w;
    }
  if (decision)
    for (size_t a = 0; a < k; ++a)
      for (int c = 0; c < C; ++c) {
        const double w = tot[size_t(n * C + nd.actor * C + c)];
        if (w > 0) r.action_ev[a * size_t(C) + size_t(c)] = tot[size_t(2 * n * C) + a * size_t(C) + size_t(c)] / w;
      }
  return r;
}

}  // namespace gs::mccfr::nlhe
