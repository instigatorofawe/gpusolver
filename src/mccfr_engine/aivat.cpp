// AIVAT head-to-head evaluation (MC12b): see aivat.hpp and docs/design/mc12b.md §2.
#include "mccfr_engine/aivat.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <string>

#include "mccfr_engine/play_common.hpp"

namespace gs::mccfr::nlhe {

namespace {

constexpr int64_t kChunk = 32;         // deals per work item (the time cap is checked between items)
constexpr int64_t kBlockItems = 2048;  // work items per block: per-deal values are kept for one block only
// Stream ids (the `seat` field of the counter): the deal, the preflop rollout boards, and the actions of the
// rotation with A in seat k (kRunStream + k: a subset of hero seats plays the same rotations). Distinct from MC12a's
// 200 / 201.
constexpr uint32_t kDealStream = 210, kBoardStream = 211, kRunStream = 220;

std::string node_str(uint32_t i) { return "node " + std::to_string(i); }

// Both games are the same game: tree, chips, rake, ranges, terminal model. Abstractions may differ.
void check_same_game(const PreflopGame& a, const PreflopGame& b) {
  auto fail = [](const std::string& what) {
    throw DifferentGame("head-to-head: the two solutions are not the same game: " + what);
  };
  const int n = a.num_players();
  if (n != b.num_players())
    fail(std::to_string(n) + " and " + std::to_string(b.num_players()) + " seats");
  const PublicTree &x = a.tree(), &y = b.tree();
  if (x.size() != y.size() || a.preflop_nodes() != b.preflop_nodes())
    fail(std::to_string(x.size()) + " and " + std::to_string(y.size()) + " nodes (" +
         std::to_string(a.preflop_nodes()) + " and " + std::to_string(b.preflop_nodes()) + " preflop)");
  for (uint32_t i = 0; i < x.size(); ++i) {
    const PublicNode &p = x.node(i), &q = y.node(i);
    if (p.kind != q.kind || p.num_children != q.num_children || p.exited != q.exited ||
        (p.kind == NodeKind::kDecision && p.actor != q.actor))
      fail(node_str(i) + " differs (kind, actor, actions or folded seats)");
    for (uint32_t c = 0; c < p.num_children; ++c)
      if (x.child(i, c) != y.child(i, c)) fail(node_str(i) + "'s children differ");
    for (int s = 0; s < n; ++s)
      if (a.paid_at(i, s) != b.paid_at(i, s))
        fail("seat " + std::to_string(s) + " has put in " + std::to_string(a.paid_at(i, s)) + " and " +
             std::to_string(b.paid_at(i, s)) + " chips at " + node_str(i) + " (stacks or bet sizes)");
  }
  const RakeRule &ra = a.settings().rake, &rb = b.settings().rake;
  bool same_rake = ra.rate == rb.rate && ra.no_flop_no_drop == rb.no_flop_no_drop;
  for (int d = 1; d <= n && same_rake; ++d)
    for (int f = 0; f <= d; ++f) same_rake = same_rake && ra.cap_for(d, f) == rb.cap_for(d, f);
  if (!same_rake) fail("the rake differs");
  if (a.settings().model != b.settings().model) fail("the terminal models differ");
  const auto &wa = a.settings().weights, &wb = b.settings().weights;
  if (wa.size() != wb.size() || !std::equal(wa.begin(), wa.end(), wb.begin())) fail("the ranges differ");
}

struct Ctx {
  const PreflopGame& g;  // side A's game: deals and payoffs
  const std::array<const H2hSide*, 2> side;  // 0: A (the hero seat), 1: B (every other seat)
  const play::TreeInfo info;
  const H2hOptions& o;
  std::vector<int> heroes;
  Ctx(const H2hSide& a, const H2hSide& b, const H2hOptions& opt)
      : g(*a.game), side{&a, &b}, info(*a.game), o(opt) {}
};

class Runner {
 public:
  explicit Runner(const Ctx& c) : c_(c) {}

  void new_deal(RngStream& deal_rng, RngStream& board_rng) {
    c_.g.deal(deal_rng, d_);
    sd_[0] = d_;
    sd_[1] = d_;
    const uint32_t all = (1u << c_.g.num_players()) - 1;
    pre_.sample(c_.g, d_, c_.o.preflop_boards, board_rng, all);
    used_ = 0;
  }

  // One rotation: side A in seat `hero`. Returns the AIVAT estimate of its winnings, `plain` the winnings.
  double play(int hero, RngStream& rng, double& plain) {
    const PreflopGame& g = c_.g;
    const PublicTree& pt = g.tree();
    hero_ = hero;
    uint32_t node = 0;
    int level = 0;
    double corr = 0;
    play::Completions* cur = &pre_;
    for (;;) {
      const PublicNode& pn = pt.node(node);
      if ((pn.exited >> hero) & 1) {  // the hero has folded: its payoff is fixed
        plain = -g.paid_at(node, hero);
        return plain - corr;
      }
      if (pn.kind == NodeKind::kTerminal) {  // the runout not yet seen: its expectation
        plain = g.utility(node, hero, d_);
        corr += plain - cur->value(g, node, hero, d_);
        return plain - corr;
      }
      if (pn.kind == NodeKind::kChance) {  // board cards: v0 after - v0 before (the same passive line)
        const uint32_t next = pt.child(node, 0);
        const int nl = level == 0 ? 3 : level + 1;
        const double before = cur->value(g, c_.info.cc_term[node], hero, d_);
        const uint32_t all = (1u << g.num_players()) - 1;
        play::Completions& nx = completions(nl, all & ~pn.exited);
        corr += nx.value(g, c_.info.cc_term[next], hero, d_) - before;
        cur = &nx;
        level = nl;
        node = next;
        continue;
      }
      // A decision of either side: f(a) = v1(child), corrected by its expectation under the actor's row.
      const int k = int(pn.num_children);
      double row[kMaxActions];
      const double z = actor_row(node, pn.actor, row);
      const int a = play::sample_row(row, k, rng);
      double f_a = 0, ef = 0;
      for (int b = 0; b < k; ++b) {
        const double p = z > 0 ? std::max(0.0, row[b]) / z : 1.0 / k;
        if (!(p > 0) && b != a) continue;
        const double f = lookahead(pt.child(node, uint32_t(b)), *cur);
        ef += p * f;
        if (b == a) f_a = f;
      }
      corr += f_a - ef;
      node = pt.child(node, uint32_t(a));
    }
  }

 private:
  // The actor's row for its actual cards, from its side's policy and game (abstraction); returns its sum.
  double actor_row(uint32_t node, int actor, double* row) {
    const int s = actor == hero_ ? 0 : 1;
    const H2hSide& side = *c_.side[size_t(s)];
    play::policy_row(*side.game, side.policy, node, sd_[size_t(s)], row);
    double z = 0;
    for (uint32_t a = 0; a < c_.g.tree().node(node).num_children; ++a) z += std::max(0.0, row[a]);
    return z;
  }

  // v1 of node c: at a decision of another seat (or the hero's), its row for its cards, then everyone checks or calls;
  // elsewhere v0. The completions are the current street's (a decision's children are on its street).
  double lookahead(uint32_t c, play::Completions& comp) {
    const PreflopGame& g = c_.g;
    const PublicNode& cn = g.tree().node(c);
    if (cn.kind != NodeKind::kDecision || ((cn.exited >> hero_) & 1))
      return comp.value(g, c_.info.cc_term[c], hero_, d_);
    double row[kMaxActions];
    const double z = actor_row(c, cn.actor, row);
    const int k = int(cn.num_children);
    double v = 0;
    for (int b = 0; b < k; ++b) {
      const double p = z > 0 ? std::max(0.0, row[b]) / z : 1.0 / k;
      if (!(p > 0)) continue;
      v += p * comp.value(g, c_.info.cc_term[g.tree().child(c, uint32_t(b))], hero_, d_);
    }
    return v;
  }

  // The completions of the deal's first nb board cards for the seats still in: enumerated once per deal (the
  // rotations of a deal share them).
  play::Completions& completions(int nb, uint32_t seats) {
    for (size_t i = 0; i < used_; ++i)
      if (post_key_[i] == std::make_pair(nb, seats)) return *post_[i];
    if (used_ == post_.size()) {
      post_.push_back(std::make_unique<play::Completions>());
      post_key_.emplace_back();
    }
    post_key_[used_] = {nb, seats};
    play::Completions& x = *post_[used_++];
    x.enumerate(c_.g, d_, nb, seats);
    return x;
  }

  const Ctx& c_;
  int hero_ = 0;
  Deal d_{};
  std::array<Deal, 2> sd_{};  // per side: the same cards, its own bucket cache
  play::Completions pre_;
  std::vector<std::unique_ptr<play::Completions>> post_;
  std::vector<std::pair<int, uint32_t>> post_key_;
  size_t used_ = 0;
};

struct Acc {
  double s = 0, q = 0;
  void add(double x) {
    s += x;
    q += x * x;
  }
  void stat(int64_t m, double& mean, double& se, double* var = nullptr) const {
    mean = m > 0 ? s / double(m) : 0.0;
    const double v = m > 1 ? std::max(0.0, (q - double(m) * mean * mean) / double(m - 1)) : 0.0;
    se = m > 0 ? std::sqrt(v / double(m)) : 0.0;
    if (var) *var = v;
  }
};

}  // namespace

H2hResult head_to_head(const H2hSide& a, const H2hSide& b, const H2hOptions& options, ThreadPool* pool) {
  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  if (!a.game || !b.game) throw std::invalid_argument("head-to-head: a side without its game");
  check_same_game(*a.game, *b.game);
  play::check_policy(*a.game, a.policy);
  play::check_policy(*b.game, b.policy);
  if (a.game->restricted_flops() || b.game->restricted_flops())
    throw std::invalid_argument("head-to-head: a restricted flop set is not the game's deal");
  if (options.deals < 1) throw std::invalid_argument("head-to-head: deals must be at least 1");
  if (options.preflop_boards < 1 || options.preflop_boards > kH2hMaxPreflopBoards)
    throw std::invalid_argument("head-to-head: preflop_boards must be 1 to " + std::to_string(kH2hMaxPreflopBoards));
  Ctx c(a, b, options);
  const int n = a.game->num_players();
  if (options.hero_seats.empty())
    for (int s = 0; s < n; ++s) c.heroes.push_back(s);
  else
    for (int s : options.hero_seats) {
      if (s < 0 || s >= n || std::count(c.heroes.begin(), c.heroes.end(), s))
        throw std::invalid_argument("head-to-head: bad or repeated hero seat " + std::to_string(s));
      c.heroes.push_back(s);
    }
  const int H = int(c.heroes.size());

  const int64_t deals = options.deals;
  const int64_t items = (deals + kChunk - 1) / kChunk;
  const int64_t block = std::min<int64_t>(items, kBlockItems);
  std::vector<double> vals(size_t(block * kChunk) * size_t(2 * H));  // per deal: (plain, aivat) per hero
  std::vector<uint8_t> done(static_cast<size_t>(block));
  std::atomic<bool> stop{false};
  H2hResult res;
  res.seats = n;
  res.hero_seats = c.heroes;
  res.bb = double(a.game->rules_tree().spot().bb);
  res.raked = a.game->settings().rake.raked();
  std::vector<Acc> seat_plain(static_cast<size_t>(H)), seat_aivat(static_cast<size_t>(H));
  Acc all_plain, all_aivat, all_diff;
  int64_t m = 0;
  for (int64_t b0 = 0; b0 < items; b0 += block) {
    if (stop.load(std::memory_order_relaxed)) {
      res.timed_out = true;
      break;
    }
    const int64_t nb = std::min(block, items - b0);
    std::fill(done.begin(), done.end(), uint8_t(0));
    auto body = [&](size_t j, int) {
      if (stop.load(std::memory_order_relaxed)) return;
      if (options.max_seconds > 0 && std::chrono::duration<double>(clock::now() - t0).count() > options.max_seconds) {
        stop.store(true, std::memory_order_relaxed);
        return;
      }
      auto runner = std::make_unique<Runner>(c);
      const int64_t it = b0 + int64_t(j);
      const int64_t lo = it * kChunk, hi = std::min(deals, lo + kChunk);
      for (int64_t i = lo; i < hi; ++i) {
        double* out = vals.data() + size_t(i - b0 * kChunk) * size_t(2 * H);
        RngStream dr(options.seed, uint64_t(i), kDealStream, RngPurpose::kValuePass);
        RngStream br(options.seed, uint64_t(i), kBoardStream, RngPurpose::kValuePass);
        runner->new_deal(dr, br);
        for (int h = 0; h < H; ++h) {
          const int hero = c.heroes[size_t(h)];
          RngStream rr(options.seed, uint64_t(i), kRunStream + uint32_t(hero), RngPurpose::kValuePass);
          double plain = 0;
          const double v = runner->play(hero, rr, plain);
          out[2 * h] = plain;
          out[2 * h + 1] = v;
        }
      }
      done[j] = 1;
    };
    if (pool) pool->parallel_for(0, size_t(nb), 1, body);
    else
      for (size_t j = 0; j < size_t(nb); ++j) body(j, 0);
    for (int64_t j = 0; j < nb; ++j) {  // reduce the block in deal order
      if (!done[size_t(j)]) {
        res.timed_out = true;
        continue;
      }
      const int64_t lo = (b0 + j) * kChunk, hi = std::min(deals, lo + kChunk);
      for (int64_t i = lo; i < hi; ++i) {
        const double* x = vals.data() + size_t(i - b0 * kChunk) * size_t(2 * H);
        double p = 0, v = 0;
        for (int h = 0; h < H; ++h) {
          seat_plain[size_t(h)].add(x[2 * h]);
          seat_aivat[size_t(h)].add(x[2 * h + 1]);
          p += x[2 * h];
          v += x[2 * h + 1];
        }
        p /= H;
        v /= H;
        all_plain.add(p);
        all_aivat.add(v);
        all_diff.add(p - v);
        ++m;
      }
    }
  }
  res.deals = m;
  res.value.resize(size_t(H));
  res.se.resize(size_t(H));
  res.plain.resize(size_t(H));
  res.plain_se.resize(size_t(H));
  res.variance_factor_seat.resize(size_t(H));
  for (int h = 0; h < H; ++h) {
    double vp = 0, va = 0;
    seat_plain[size_t(h)].stat(m, res.plain[size_t(h)], res.plain_se[size_t(h)], &vp);
    seat_aivat[size_t(h)].stat(m, res.value[size_t(h)], res.se[size_t(h)], &va);
    res.variance_factor_seat[size_t(h)] = va > 0 ? vp / va : 0.0;
  }
  double vp = 0, va = 0;
  all_plain.stat(m, res.plain_mean, res.plain_mean_se, &vp);
  all_aivat.stat(m, res.mean, res.mean_se, &va);
  all_diff.stat(m, res.diff, res.diff_se);
  res.variance_factor = va > 0 ? vp / va : 0.0;
  res.seconds = std::chrono::duration<double>(clock::now() - t0).count();
  return res;
}

namespace {
class RowsCopy final : public PostflopPolicy {
 public:
  RowsCopy(const PreflopGame& g, const PostflopPolicy& src) : n_pre_(g.preflop_nodes()) {
    const PublicTree& pt = g.tree();
    first_.assign(pt.size() - n_pre_, 0);
    k_.assign(pt.size() - n_pre_, 0);
    size_t total = 0;
    for (uint32_t i = n_pre_; i < pt.size(); ++i)
      if (pt.node(i).kind == NodeKind::kDecision) total += size_t(pt.node(i).num_classes) * pt.node(i).num_children;
    rows_.reserve(total);
    std::vector<double> row(kMaxActions);
    for (uint32_t i = n_pre_; i < pt.size(); ++i) {
      const PublicNode& n = pt.node(i);
      if (n.kind != NodeKind::kDecision) continue;
      first_[i - n_pre_] = rows_.size();
      k_[i - n_pre_] = uint8_t(n.num_children);
      for (uint32_t b = 0; b < n.num_classes; ++b) {
        src.row(i, b, row.data());
        for (uint32_t a = 0; a < n.num_children; ++a) rows_.push_back(float(row[a]));
      }
    }
  }
  void row(uint32_t node, uint32_t bucket, double* out) const override {
    const size_t i = node - n_pre_;
    const float* p = rows_.data() + first_[i] + size_t(bucket) * k_[i];
    for (int a = 0; a < k_[i]; ++a) out[a] = double(p[a]);
  }

 private:
  uint32_t n_pre_ = 0;
  std::vector<size_t> first_;
  std::vector<uint8_t> k_;
  std::vector<float> rows_;
};
}  // namespace

std::unique_ptr<PostflopPolicy> copy_postflop_policy(const PreflopGame& g, const PostflopPolicy& src) {
  return std::make_unique<RowsCopy>(g, src);
}

}  // namespace gs::mccfr::nlhe
