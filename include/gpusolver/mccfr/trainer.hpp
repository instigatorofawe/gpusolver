// External-sampling MCCFR over a Game (docs/design/mccfr.md §3-5, preflop_scope.md §3; results mc4.md).
//
// * One MCCFR iteration t = one traversal per player, players in order 0 .. N-1, each on a fresh deal drawn
//   from the stream (seed, t, player, kTraversal). Traverser nodes: every action; other players: one action
//   sampled from the current strategy (regret matching); chance: read from the deal. Regret update
//   R(I,a) += v(a) - sum_b sigma(b) v(b). Regrets are never floored.
// * A round = `iterations_per_round` (T) MCCFR iterations: the unit of `run_rounds` (JobCore's iteration).
//   Discounting happens at round boundaries; every schedule depends on t alone.
// * Linear weighting by eager epoch discounting: when t reaches a multiple of E (`epoch_iterations`), regrets,
//   averages and the total weight W are multiplied by k / (k + 1), k = t / E; never past `discount_until`.
// * Average strategy: at decision nodes marked AverageKind::kSwa, stochastically weighted averaging (the
//   current strategy is added when a traversal for another player passes the node; exact for two players, an
//   approximation where a third player chose on the way, see swa_multiparty_nodes); at nodes marked kPass,
//   the Pluribus-style pass every P (`pass_every`) iterations: per player one deal from (seed, t, player,
//   kAveragePass), own actions sampled, every other player's actions enumerated, the current strategy added
//   at the player's own pass nodes; the pass stops at the first node that is not a pass node. The pass adds
//   the strategy vector rather than a count for the sampled action: the same expectation, less variance.
//   Passes run inside iteration t (t % P == 0), after its traversals, through the same writer (so they are
//   logged and merged in deterministic mode); P need not be a multiple of T (mc4.md §4, deviation).
// * Modes (mccfr.md §4): kHogwild, workers run whole iterations on the shared tables with relaxed atomic loads
//   and stores (lost updates tolerated; bitwise reproducible at one thread; on a small, heavily shared table the
//   lost updates measurably slow convergence, mc4.md §8). kDeterministic, batch-synchronous:
//   within a batch of b iterations every traversal reads the tables as of the batch start and logs its
//   updates; the logs are applied in iteration order at the batch end, partitioned by table address over the
//   workers, so the result is bitwise identical for every thread count.
// * Negative-regret pruning (MC10; preflop_scope.md §3.4): when `pruning.enabled` and t >= pruning.start_iteration,
//   a traversal is a pruned one with probability `pruning.probability` (one uniform from (seed, t, player,
//   kPrune)). In a pruned traversal, at a traverser node whose game threshold C_I = prune_threshold(node) is
//   negative (games without that function never prune), an action a is skipped when R(I, a) < C_I, the child is
//   not a terminal and some action at I has positive regret: regret matching then plays a with probability 0, so
//   the node value is unchanged and only a's regret misses its update. With pruning enabled, from the first
//   iteration on, a regret update at such a node never takes R below 1.05 C_I (the floor bounds the recovery
//   time of an action pruned later). The game decides where C_I is defined (the NLHE game: postflop, not on the river).
// * Node locking (MC18; gui_contracts.md §4.13): set_locks() fixes the strategy of chosen infosets (node, class).
//   A locked infoset plays its lock everywhere: the traverser's value there is the lock-weighted sum over the
//   actions the lock plays (each of them traversed), another player's action is sampled from the lock (one
//   uniform, as from the current strategy), the average pass samples the actor's own action from it. Neither its
//   regrets nor its averages are updated (they keep what they held, discounted with everything else, so clearing
//   the locks resumes from them), and current_strategy / average_strategy report the lock. The locks are read
//   only during rounds, so both modes keep their reproducibility; a checkpoint does not hold them (the caller
//   re-applies them after restore()).
// * Tables: Store (f32 regrets, f64 averages), see store.hpp. Utilities are doubles in the game's unit.
#pragma once

#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/mccfr/game.hpp"
#include "gpusolver/mccfr/philox.hpp"
#include "gpusolver/mccfr/store.hpp"
#include "gpusolver/thread_pool.hpp"

// Floating-point contraction off in the trainer arithmetic, so a fused multiply-add on one CPU and not on
// another cannot change the deterministic hashes. Belt and braces: gs_mccfr also passes -ffp-contract=off to
// everything that links it (cmake/GsMccfr.cmake), which covers the game code; GCC needs no pragma (that flag,
// and ISO C++ mode, already turn contraction off there) and would warn about Clang's.
#if defined(__clang__)
#define GS_MCCFR_FP_CONTRACT_OFF _Pragma("clang fp contract(off)")
#else
#define GS_MCCFR_FP_CONTRACT_OFF
#endif

namespace gs::mccfr {

enum class Mode : uint8_t { kHogwild, kDeterministic };
const char* mode_name(Mode m);

// Which averaging each decision node gets: the game's per-node choice, or one kind everywhere (tests, A/B).
enum class AveragePolicy : uint8_t { kPerNode, kAllSwa, kAllPass };

// Negative-regret pruning (preflop_scope.md §3.4; MC10). Off by default.
struct PruningOptions {
  bool enabled = false;
  uint64_t start_iteration = 0;  // first MCCFR iteration t at which traversals may prune (the plan: 5% of the run)
  double probability = 0.95;     // share of traversals that prune once active
  bool operator==(const PruningOptions&) const = default;
};

// A game that defines pruning thresholds: C_I <= 0 per decision node (chips), 0 = never pruned there.
template <class G>
concept PrunableGame = requires(const G& g, uint32_t node) {
  { g.prune_threshold(node) } -> std::convertible_to<float>;
};

struct TrainerOptions {
  Mode mode = Mode::kHogwild;
  uint64_t seed = 1;
  uint32_t batch = 1024;                    // deterministic mode: MCCFR iterations per batch; divides T
  uint64_t iterations_per_round = 16384;    // T (mccfr.md §6 `traversals_per_iteration`)
  uint64_t epoch_iterations = 16384;        // E, a multiple of T; 0 = no discounting (vanilla weights)
  uint64_t discount_until = 0;              // last iteration at which an epoch may end in a discount; 0 = never stop
  uint64_t pass_every = 16;                 // P: a pass per player in every P-th iteration; 0 = none
  AveragePolicy average = AveragePolicy::kPerNode;
  PruningOptions pruning;

  // Throws std::invalid_argument naming the option (mccfr.md §4 alignment rules).
  void validate() const;
};

struct TrainerStats {
  uint64_t traversals = 0;       // one per player per MCCFR iteration
  uint64_t node_visits = 0;      // nodes entered by traversals (decision, chance, terminal)
  uint64_t decision_visits = 0;  // decision nodes entered by traversals (infoset touches)
  uint64_t pass_visits = 0;      // nodes entered by average passes
  uint64_t traverser_actions = 0;  // actions at the traverser's own decision visits
  uint64_t prunable_actions = 0;   // of those, at nodes with C_I < 0 in traversals that prune
  uint64_t pruned_actions = 0;     // of those, skipped by negative-regret pruning
};

// What a checkpoint needs besides the tables (mccfr.md §5, gsol_format.md §8.1 `state`). The total weight W
// and the epoch index are functions of t and the options; restore() recomputes them.
struct TrainerState {
  uint64_t iteration = 0;  // t, MCCFR iterations done (a multiple of T)
  TrainerOptions options;
};

// One locked infoset (MC18): `strategy` has the node's action count, entries >= 0 with a positive sum (the
// trainer normalizes it).
struct InfosetLock {
  uint32_t node = 0;
  uint32_t cls = 0;
  std::vector<double> strategy;
};

namespace detail {

// Relaxed atomic access to the shared tables (plain loads and stores on arm64 and x86-64).
template <class T>
inline T load_relaxed(const T* p) {
  T v;
  __atomic_load(p, &v, __ATOMIC_RELAXED);
  return v;
}
template <class T>
inline void store_relaxed(T* p, T v) {
  __atomic_store(p, &v, __ATOMIC_RELAXED);
}

// Regret matching: sigma(a) = R+(a) / sum R+, uniform when no regret is positive.
inline void regret_match(const float* r, uint32_t k, double* sigma) {
  GS_MCCFR_FP_CONTRACT_OFF  // the same roundings on every platform (fixture hashes)
  double sum = 0;
  for (uint32_t a = 0; a < k; ++a) {
    const double x = load_relaxed(r + a);
    sigma[a] = x > 0 ? x : 0;
    sum += sigma[a];
  }
  if (sum > 0) {
    const double inv = 1.0 / sum;
    for (uint32_t a = 0; a < k; ++a) sigma[a] *= inv;
  } else {
    const double u = 1.0 / k;
    for (uint32_t a = 0; a < k; ++a) sigma[a] = u;
  }
}

// Samples an action from sigma with one uniform; never returns an action of probability 0.
inline uint32_t sample_action(const double* sigma, uint32_t k, RngStream& rng) {
  double x = rng.uniform();
  uint32_t last = 0;
  for (uint32_t a = 0; a < k; ++a) {
    if (sigma[a] <= 0) continue;
    last = a;
    x -= sigma[a];
    if (x < 0) return a;
  }
  return last;
}

// Hogwild: read-modify-write with relaxed atomic loads and stores (an update may be lost under contention).
struct DirectWriter {
  void add_regrets(float* r, const double* d, uint32_t k) {
    for (uint32_t a = 0; a < k; ++a) store_relaxed(r + a, float(double(load_relaxed(r + a)) + d[a]));
  }
  void add_averages(double* s, const double* w, uint32_t k) {
    for (uint32_t a = 0; a < k; ++a) store_relaxed(s + a, load_relaxed(s + a) + w[a]);
  }
};

// Deterministic mode: per-worker logs, one buffer per owner (a partition of the table addresses).
struct DeltaLog {
  std::vector<std::vector<uint64_t>> by_owner;
};

struct LogWriter {
  std::byte* base;
  DeltaLog* log;
  uint32_t owners;

  static uint32_t owner_of(uint64_t off, uint32_t owners) {
    uint64_t x = (off >> 7) * 0x9E3779B97F4A7C15ull;
    return uint32_t((x >> 32) % owners);
  }
  void put(const void* p, uint32_t kind, const double* v, uint32_t k) {
    const uint64_t off = uint64_t(static_cast<const std::byte*>(p) - base);
    auto& b = log->by_owner[owner_of(off, owners)];
    b.push_back(off << 8 | uint64_t(k) << 1 | kind);
    for (uint32_t a = 0; a < k; ++a) {
      uint64_t bits;
      std::memcpy(&bits, v + a, 8);
      b.push_back(bits);
    }
  }
  void add_regrets(float* r, const double* d, uint32_t k) { put(r, 0, d, k); }
  void add_averages(double* s, const double* w, uint32_t k) { put(s, 1, w, k); }

  // Applies [begin, end) of one owner's buffer (the same arithmetic as DirectWriter).
  static void apply(std::byte* base, const uint64_t* p, const uint64_t* end) {
    while (p < end) {
      const uint64_t h = *p++;
      const uint32_t k = uint32_t(h >> 1 & 0x7F);
      std::byte* at = base + (h >> 8);
      if (h & 1) {
        auto* s = reinterpret_cast<double*>(at);
        for (uint32_t a = 0; a < k; ++a) {
          double v;
          std::memcpy(&v, p + a, 8);
          s[a] += v;
        }
      } else {
        auto* r = reinterpret_cast<float*>(at);
        for (uint32_t a = 0; a < k; ++a) {
          double v;
          std::memcpy(&v, p + a, 8);
          r[a] = float(double(r[a]) + v);
        }
      }
      p += k;
    }
  }
};

}  // namespace detail

template <Game G>
class Trainer {
 public:
  using Deal = typename G::Deal;

  // The game and the pool must outlive the trainer. The pool may be shared; one trainer call at a time.
  // Throws std::invalid_argument for a bad tree (PublicTree::validate), bad options, or an averaging that
  // cannot work: a pass node below a non-pass node, or an SWA node no traversal for another player reaches.
  Trainer(const G& game, TrainerOptions opts, ThreadPool& pool);

  // Runs n rounds (n * T MCCFR iterations) on the pool.
  void run_rounds(uint64_t n);

  // Moves the trainer to another pool (mccfr.md §8: thread changes apply between batches) without touching
  // the tables. Deterministic mode gives the same tables at any thread count, so a run that changes pools
  // between rounds stays bitwise identical to one that does not; Hogwild stays statistically the same. The
  // pool must outlive the trainer; not during run_rounds.
  void set_pool(ThreadPool& pool) {
    pool_ = &pool;
    ensure_workers();
  }
  ThreadPool& pool() const { return *pool_; }

  // Decision nodes averaged by SWA (under the options' policy) whose SWA weight is not the actor's own reach
  // alone. A traversal for player p adds sigma at actor i's infoset I with expected weight
  // pi_c * pi_i(I) * pi_x(I), x = every player other than i and p who acted on the way to I (folded players
  // included); pi_x changes as their strategies change, so the average leans toward the iterations in which
  // they reached I more often. That factor is 1 when nobody but i and p acted on the path: any two-player
  // game, and the first decisions of a hand. A 6-max postflop node after folds is counted (the folders acted),
  // so is most of 3-player Kuhn. The pass (AverageKind::kPass) weights by own reach only. See mc4.md §8.
  uint64_t swa_multiparty_nodes() const { return swa_multiparty_; }

  const G& game() const { return game_; }
  const TrainerOptions& options() const { return opts_; }
  uint64_t iteration() const { return t_; }
  uint64_t rounds() const { return t_ / opts_.iterations_per_round; }
  uint64_t epoch() const { return epoch_; }  // discounts applied so far
  double weight() const { return w_; }        // total iteration weight W under the same discounting
  Store& store() { return store_; }
  const Store& store() const { return store_; }
  TrainerStats stats() const;

  // Strategies of the infoset (node, cls); `out` has the node's action count. A locked infoset reports its lock.
  void current_strategy(uint32_t node, uint32_t cls, double* out) const;
  void average_strategy(uint32_t node, uint32_t cls, double* out) const;

  // Node locking (MC18; header comment). Replaces every lock (an empty set clears them); later entries for the
  // same infoset override earlier ones. Between rounds only. Throws std::invalid_argument (nothing changed) for
  // a node that is not a decision, a class out of range, a strategy of the wrong size, a negative or non-finite
  // entry or a zero sum.
  void set_locks(std::span<const InfosetLock> locks);
  // The normalized lock row of an infoset (k entries), or null when it is not locked.
  const double* locked(uint32_t node, uint32_t cls) const {
    if (lock_slot_.empty()) return nullptr;
    const int32_t s = lock_slot_[node];
    if (s < 0) return nullptr;
    const NodeLocks& nl = node_locks_[size_t(s)];
    return nl.on[cls] ? nl.rows.data() + size_t(cls) * nl.k : nullptr;
  }
  uint64_t locked_infosets() const { return locked_infosets_; }

  // Per player: sum over the player's infosets of max_a R+(I, a), divided by W (game units per hand). The
  // mean over players is mccfr.md §7's avg_pos_regret (before the conversion to mbb).
  std::vector<double> avg_pos_regret() const;

  // Checkpoint: the state plus Store::export_regrets / export_averages. restore() requires the same
  // options (any thread count) and a table of the same layout, and recomputes W and the epoch from t.
  TrainerState state() const { return {t_, opts_}; }
  void restore(const TrainerState& s, std::span<const float> regrets, std::span<const double> averages);

 private:
  struct alignas(128) Worker {
    TrainerStats stats;
    detail::DeltaLog log;
  };
  struct Span {
    uint32_t worker = 0;
    uint32_t pad = 0;
    uint64_t begin = 0, end = 0;
  };

  bool is_pass(const PublicNode& n) const {
    switch (opts_.average) {
      case AveragePolicy::kAllSwa: return false;
      case AveragePolicy::kAllPass: return true;
      default: return n.average == AverageKind::kPass;
    }
  }
  struct PruneState {
    bool active = false;  // pruning is enabled: regrets at prunable nodes are floored
    bool prune = false;   // this traversal skips actions
  };
  template <class W>
  double traverse(uint32_t node, int p, Deal& d, RngStream& rng, W& wr, TrainerStats& st, PruneState ps);
  template <class W>
  void pass(uint32_t node, int p, Deal& d, RngStream& rng, W& wr, TrainerStats& st);
  template <class W>
  void iteration(uint64_t t, W& wr, TrainerStats& st);
  void round_boundary();
  void discount(double f);
  void check_averaging();
  void ensure_workers();
  size_t grain(size_t n) const {
    const size_t g = n / (size_t(pool_->num_threads()) * 16);
    return std::clamp<size_t>(g, 1, 64);
  }

  const G& game_;
  const PublicTree& tree_;
  TrainerOptions opts_;
  ThreadPool* pool_;
  Store store_;
  int players_;
  uint64_t t_ = 0;
  uint64_t epoch_ = 0;
  double w_ = 0;
  std::vector<Worker> workers_;
  std::vector<Span> spans_;
  uint64_t swa_multiparty_ = 0;
  // Locks (MC18): per node the index of its NodeLocks (-1: none); empty when nothing is locked.
  struct NodeLocks {
    uint32_t k = 0;
    std::vector<uint8_t> on;    // per class
    std::vector<double> rows;   // classes x k, normalized
  };
  std::vector<int32_t> lock_slot_;
  std::vector<NodeLocks> node_locks_;
  uint64_t locked_infosets_ = 0;
};

// ---------------------------------------------------------------------------------------------------------
// Implementation
// ---------------------------------------------------------------------------------------------------------

template <Game G>
Trainer<G>::Trainer(const G& game, TrainerOptions opts, ThreadPool& pool)
    : game_(game), tree_(game.tree()), opts_(opts), pool_(&pool), players_(game.num_players()) {
  opts_.validate();
  tree_.validate(players_);
  check_averaging();
  store_ = Store(tree_);
  ensure_workers();
}

template <Game G>
void Trainer<G>::check_averaging() {
  // Walks the tree with, per node, whether every decision node above is a pass node and the set of players
  // who made a real choice (two or more actions) above it.
  struct Item {
    uint32_t node;
    bool above_all_pass;
    uint32_t acted;
  };
  const uint32_t all = players_ == 32 ? ~0u : (1u << players_) - 1;
  std::vector<Item> stack{{0u, true, 0u}};
  swa_multiparty_ = 0;
  while (!stack.empty()) {
    const Item it = stack.back();
    stack.pop_back();
    const PublicNode& n = tree_.node(it.node);
    bool below = it.above_all_pass;
    uint32_t acted = it.acted;
    if (n.kind == NodeKind::kDecision) {
      const bool p = is_pass(n);
      // A pass node below a non-pass decision node would never be reached by the pass (it stops there).
      if (p && !it.above_all_pass)
        throw std::invalid_argument("mccfr: average-pass node " + std::to_string(it.node) +
                                    " lies below a node without the pass (pass nodes must form a prefix)");
      if (!p) {
        const uint32_t self = 1u << n.actor;
        const uint32_t others_in = all & ~n.exited & ~self;
        // SWA adds sigma only when a traversal for another player passes the node.
        if (!others_in)
          throw std::invalid_argument("mccfr: SWA node " + std::to_string(it.node) +
                                      " is never averaged (no other player is in; use the average pass)");
        const uint32_t x = acted & ~self;  // players other than the actor who chose on the way here
        if (x && ((x & (x - 1)) || (others_in & ~x))) ++swa_multiparty_;
      }
      below = it.above_all_pass && p;
      if (n.num_children > 1) acted |= 1u << n.actor;
    }
    for (uint32_t c : tree_.child_ids(it.node)) stack.push_back({c, below, acted});
  }
}

template <Game G>
void Trainer<G>::ensure_workers() {
  const size_t n = size_t(pool_->num_threads());
  if (workers_.size() < n) workers_.resize(n);
  for (auto& w : workers_) w.log.by_owner.resize(n);
}

template <Game G>
TrainerStats Trainer<G>::stats() const {
  TrainerStats s;
  for (const auto& w : workers_) {
    s.traversals += w.stats.traversals;
    s.node_visits += w.stats.node_visits;
    s.decision_visits += w.stats.decision_visits;
    s.pass_visits += w.stats.pass_visits;
    s.traverser_actions += w.stats.traverser_actions;
    s.prunable_actions += w.stats.prunable_actions;
    s.pruned_actions += w.stats.pruned_actions;
  }
  return s;
}

template <Game G>
template <class W>
double Trainer<G>::traverse(uint32_t node, int p, Deal& d, RngStream& rng, W& wr, TrainerStats& st, PruneState ps) {
  GS_MCCFR_FP_CONTRACT_OFF  // the same roundings on every platform (fixture hashes)
  for (;;) {
    const PublicNode& n = tree_.nodes[node];
    ++st.node_visits;
    if ((n.exited >> p & 1) || n.kind == NodeKind::kTerminal) return game_.utility(node, p, d);
    if (n.kind == NodeKind::kChance) {
      const uint32_t c = game_.chance_child(node, d);
      assert(c < n.num_children && "Game::chance_child out of range");
      node = tree_.children[n.first_child + c];
      continue;
    }
    ++st.decision_visits;
    const uint32_t k = n.num_children;
    const uint32_t cls = game_.infoset_class(node, d);
    assert(cls < n.num_classes && "Game::infoset_class out of range");
    if (const double* lk = locked(node, cls)) {
      // A locked infoset: the lock is played, nothing is updated (header comment).
      if (n.actor == p) {
        double vs = 0;
        for (uint32_t a = 0; a < k; ++a)
          if (lk[a] > 0) vs += lk[a] * traverse(tree_.children[n.first_child + a], p, d, rng, wr, st, ps);
        return vs;
      }
      node = tree_.children[n.first_child + detail::sample_action(lk, k, rng)];
      continue;
    }
    float* r = store_.regrets(node, cls);
    double sigma[kMaxActions];
    detail::regret_match(r, k, sigma);
    if (n.actor == p) {
      double v[kMaxActions];
      double vs = 0;
      st.traverser_actions += k;
      float c_i = 0;  // pruning threshold C_I (< 0 where pruning applies)
      if constexpr (PrunableGame<G>)
        if (ps.active) c_i = float(game_.prune_threshold(node));
      if (c_i < 0) {
        float rl[kMaxActions];
        bool any_pos = false;
        for (uint32_t a = 0; a < k; ++a) {
          rl[a] = detail::load_relaxed(r + a);
          any_pos = any_pos || rl[a] > 0;
        }
        if (ps.prune) st.prunable_actions += k;
        uint32_t skipped = 0;  // bit a: action a pruned
        for (uint32_t a = 0; a < k; ++a) {
          const uint32_t child = tree_.children[n.first_child + a];
          if (ps.prune && any_pos && rl[a] < c_i && tree_.nodes[child].kind != NodeKind::kTerminal) {
            skipped |= 1u << a;
            v[a] = 0;
            continue;
          }
          v[a] = traverse(child, p, d, rng, wr, st, ps);
          vs += sigma[a] * v[a];
        }
        st.pruned_actions += uint64_t(std::popcount(skipped));
        const double floor = 1.05 * double(c_i);
        for (uint32_t a = 0; a < k; ++a) {
          if (skipped >> a & 1) {
            v[a] = 0;  // a pruned action's regret misses this update
            continue;
          }
          v[a] -= vs;
          if (double(rl[a]) + v[a] < floor) v[a] = floor - double(rl[a]);
        }
        wr.add_regrets(r, v, k);
        return vs;
      }
      for (uint32_t a = 0; a < k; ++a) {
        v[a] = traverse(tree_.children[n.first_child + a], p, d, rng, wr, st, ps);
        vs += sigma[a] * v[a];
      }
      for (uint32_t a = 0; a < k; ++a) v[a] -= vs;
      wr.add_regrets(r, v, k);
      return vs;
    }
    if (!is_pass(n)) wr.add_averages(store_.averages(node, cls), sigma, k);
    node = tree_.children[n.first_child + detail::sample_action(sigma, k, rng)];
  }
}

template <Game G>
template <class W>
void Trainer<G>::pass(uint32_t node, int p, Deal& d, RngStream& rng, W& wr, TrainerStats& st) {
  for (;;) {
    const PublicNode& n = tree_.nodes[node];
    ++st.pass_visits;
    if ((n.exited >> p & 1) || n.kind == NodeKind::kTerminal) return;
    if (n.kind == NodeKind::kChance) {
      const uint32_t c = game_.chance_child(node, d);
      assert(c < n.num_children && "Game::chance_child out of range");
      node = tree_.children[n.first_child + c];
      continue;
    }
    if (!is_pass(n)) return;
    const uint32_t k = n.num_children;
    if (n.actor != p) {
      for (uint32_t a = 0; a < k; ++a) pass(tree_.children[n.first_child + a], p, d, rng, wr, st);
      return;
    }
    const uint32_t cls = game_.infoset_class(node, d);
    assert(cls < n.num_classes && "Game::infoset_class out of range");
    if (const double* lk = locked(node, cls)) {  // no average at a locked infoset; the pass goes on below it
      node = tree_.children[n.first_child + detail::sample_action(lk, k, rng)];
      continue;
    }
    double sigma[kMaxActions];
    detail::regret_match(store_.regrets(node, cls), k, sigma);
    wr.add_averages(store_.averages(node, cls), sigma, k);
    node = tree_.children[n.first_child + detail::sample_action(sigma, k, rng)];
  }
}

template <Game G>
template <class W>
void Trainer<G>::iteration(uint64_t t, W& wr, TrainerStats& st) {
  const PruningOptions& po = opts_.pruning;
  const bool prunes = po.enabled && t >= po.start_iteration;
  for (int p = 0; p < players_; ++p) {
    PruneState ps;
    ps.active = po.enabled;  // the floor holds for the whole run
    if (prunes) {
      RngStream pr(opts_.seed, t, uint32_t(p), RngPurpose::kPrune);
      ps.prune = pr.uniform() < po.probability;
    }
    RngStream rng(opts_.seed, t, uint32_t(p), RngPurpose::kTraversal);
    Deal d{};
    game_.deal(rng, d);
    traverse(0, p, d, rng, wr, st, ps);
    ++st.traversals;
  }
  if (opts_.pass_every && t % opts_.pass_every == 0) {
    for (int p = 0; p < players_; ++p) {
      RngStream rng(opts_.seed, t, uint32_t(p), RngPurpose::kAveragePass);
      Deal d{};
      game_.deal(rng, d);
      pass(0, p, d, rng, wr, st);
    }
  }
}

template <Game G>
void Trainer<G>::discount(double f) {
  GS_MCCFR_FP_CONTRACT_OFF  // the same roundings on every platform (fixture hashes)
  const auto& slots = store_.layout().slots;
  std::byte* base = store_.data();
  pool_->parallel_for(0, slots.size(), 0, [&](size_t i, int) {
    const auto& s = slots[i];
    for (uint32_t c = 0; c < s.classes; ++c) {
      std::byte* q = base + s.base + uint64_t(c) * s.stride;
      auto* r = reinterpret_cast<float*>(q);
      auto* a = reinterpret_cast<double*>(q + average_offset(s.actions));
      for (uint32_t j = 0; j < s.actions; ++j) {
        r[j] = float(double(r[j]) * f);
        a[j] *= f;
      }
    }
  });
}

template <Game G>
void Trainer<G>::round_boundary() {
  const uint64_t T = opts_.iterations_per_round;
  t_ += T;
  w_ += double(T);
  if (opts_.epoch_iterations && t_ % opts_.epoch_iterations == 0 &&
      (opts_.discount_until == 0 || t_ <= opts_.discount_until)) {
    const uint64_t k = t_ / opts_.epoch_iterations;
    const double f = double(k) / double(k + 1);
    discount(f);
    w_ *= f;
    epoch_ = k;
  }
}

template <Game G>
void Trainer<G>::run_rounds(uint64_t n) {
  const uint64_t T = opts_.iterations_per_round;
  ensure_workers();
  for (uint64_t r = 0; r < n; ++r) {
    const uint64_t t0 = t_;
    if (opts_.mode == Mode::kHogwild) {
      pool_->parallel_for(0, T, grain(T), [&](size_t i, int w) {
        detail::DirectWriter wr;
        iteration(t0 + i, wr, workers_[size_t(w)].stats);
      });
    } else {
      const uint32_t b = opts_.batch;
      const uint32_t owners = uint32_t(pool_->num_threads());
      spans_.resize(size_t(b) * owners);
      std::byte* base = store_.data();
      for (uint64_t j = 0; j < T; j += b) {
        pool_->parallel_for(0, b, grain(b), [&](size_t i, int w) {
          Worker& wk = workers_[size_t(w)];
          Span* sp = spans_.data() + i * owners;
          for (uint32_t o = 0; o < owners; ++o) sp[o] = {uint32_t(w), 0, wk.log.by_owner[o].size(), 0};
          detail::LogWriter wr{base, &wk.log, owners};
          iteration(t0 + j + i, wr, wk.stats);
          for (uint32_t o = 0; o < owners; ++o) sp[o].end = wk.log.by_owner[o].size();
        });
        pool_->parallel_for(0, owners, 1, [&](size_t o, int) {
          for (uint32_t i = 0; i < b; ++i) {
            const Span& s = spans_[size_t(i) * owners + o];
            const auto& buf = workers_[s.worker].log.by_owner[o];
            detail::LogWriter::apply(base, buf.data() + s.begin, buf.data() + s.end);
          }
        });
        for (auto& w : workers_)
          for (auto& v : w.log.by_owner) v.clear();
      }
    }
    round_boundary();
  }
}

template <Game G>
void Trainer<G>::current_strategy(uint32_t node, uint32_t cls, double* out) const {
  const uint32_t k = tree_.node(node).num_children;
  if (const double* lk = locked(node, cls)) {
    std::copy(lk, lk + k, out);
    return;
  }
  detail::regret_match(store_.regrets(node, cls), k, out);
}

template <Game G>
void Trainer<G>::average_strategy(uint32_t node, uint32_t cls, double* out) const {
  GS_MCCFR_FP_CONTRACT_OFF  // the same roundings on every platform (fixture hashes)
  const uint32_t k = tree_.node(node).num_children;
  if (const double* lk = locked(node, cls)) {
    std::copy(lk, lk + k, out);
    return;
  }
  const double* s = store_.averages(node, cls);
  double sum = 0;
  for (uint32_t a = 0; a < k; ++a) sum += s[a];
  for (uint32_t a = 0; a < k; ++a) out[a] = sum > 0 ? s[a] / sum : 1.0 / k;
}

template <Game G>
std::vector<double> Trainer<G>::avg_pos_regret() const {
  std::vector<double> out(size_t(players_), 0.0);
  if (w_ <= 0) return out;
  for (uint32_t i = 0; i < tree_.size(); ++i) {
    const PublicNode& n = tree_.node(i);
    if (n.kind != NodeKind::kDecision) continue;
    double sum = 0;
    for (uint32_t c = 0; c < n.num_classes; ++c) {
      if (locked(i, c)) continue;  // a locked infoset has no regret in the locked game
      const float* r = store_.regrets(i, c);
      float m = 0;
      for (uint32_t a = 0; a < n.num_children; ++a) m = std::max(m, r[a]);
      sum += m;
    }
    out[n.actor] += sum;
  }
  for (double& x : out) x /= w_;
  return out;
}

template <Game G>
void Trainer<G>::set_locks(std::span<const InfosetLock> locks) {
  std::vector<int32_t> slot;
  std::vector<NodeLocks> nodes;
  uint64_t count = 0;
  for (size_t i = 0; i < locks.size(); ++i) {
    const InfosetLock& l = locks[i];
    const auto bad = [&](const std::string& why) {
      throw std::invalid_argument("mccfr: lock " + std::to_string(i) + " (node " + std::to_string(l.node) +
                                  ", class " + std::to_string(l.cls) + "): " + why);
    };
    if (l.node >= tree_.size() || tree_.node(l.node).kind != NodeKind::kDecision) bad("not a decision node");
    const PublicNode& n = tree_.node(l.node);
    if (l.cls >= n.num_classes) bad("class out of range");
    if (l.strategy.size() != n.num_children) bad("the strategy needs one entry per action");
    double sum = 0;
    for (double x : l.strategy) {
      if (!std::isfinite(x) || x < 0) bad("entries must be finite and >= 0");
      sum += x;
    }
    if (!(sum > 0) || !std::isfinite(sum)) bad("the entries must have a positive, finite sum");
    if (slot.empty()) slot.assign(tree_.size(), -1);
    if (slot[l.node] < 0) {
      slot[l.node] = int32_t(nodes.size());
      NodeLocks nl;
      nl.k = n.num_children;
      nl.on.assign(n.num_classes, 0);
      nl.rows.assign(size_t(n.num_classes) * n.num_children, 0.0);
      nodes.push_back(std::move(nl));
    }
    NodeLocks& nl = nodes[size_t(slot[l.node])];
    if (!nl.on[l.cls]) ++count;
    nl.on[l.cls] = 1;
    for (uint32_t a = 0; a < nl.k; ++a) nl.rows[size_t(l.cls) * nl.k + a] = l.strategy[a] / sum;
  }
  lock_slot_ = std::move(slot);
  node_locks_ = std::move(nodes);
  locked_infosets_ = count;
}

template <Game G>
void Trainer<G>::restore(const TrainerState& s, std::span<const float> regrets, std::span<const double> averages) {
  const TrainerOptions& o = s.options;
  const auto differs = [](const char* what) {
    throw std::invalid_argument(std::string("mccfr: checkpoint option differs: ") + what);
  };
  if (o.mode != opts_.mode) differs("mode");
  if (o.seed != opts_.seed) differs("seed");
  if (o.mode == Mode::kDeterministic && o.batch != opts_.batch) differs("batch");
  if (o.iterations_per_round != opts_.iterations_per_round) differs("traversals_per_iteration");
  if (o.epoch_iterations != opts_.epoch_iterations) differs("discount.epoch_iterations");
  if (o.discount_until != opts_.discount_until) differs("discount.until");
  if (o.pass_every != opts_.pass_every) differs("average.pass_every");
  if (o.average != opts_.average) differs("average");
  if ((o.pruning.enabled || opts_.pruning.enabled) && !(o.pruning == opts_.pruning)) differs("pruning");
  if (s.iteration % opts_.iterations_per_round)
    throw std::invalid_argument("mccfr: checkpoint iteration is not on a round boundary");
  store_.import_regrets(regrets);
  store_.import_averages(averages);
  // W and the epoch replayed with the arithmetic of round_boundary (bitwise the same).
  const uint64_t T = opts_.iterations_per_round;
  t_ = 0;
  w_ = 0;
  epoch_ = 0;
  while (t_ < s.iteration) {
    t_ += T;
    w_ += double(T);
    if (opts_.epoch_iterations && t_ % opts_.epoch_iterations == 0 &&
        (opts_.discount_until == 0 || t_ <= opts_.discount_until)) {
      const uint64_t k = t_ / opts_.epoch_iterations;
      w_ *= double(k) / double(k + 1);
      epoch_ = k;
    }
  }
}

}  // namespace gs::mccfr
