// Multiway local best response (MC12b): see lbr_multiway.hpp and docs/design/mc12b.md §3.
#include "mccfr_engine/lbr_multiway.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "mccfr_engine/play_common.hpp"

namespace gs::mccfr::nlhe {

namespace {

constexpr int64_t kChunk = 32;
constexpr int64_t kBlockItems = 2048;
constexpr uint16_t kNoBucket = 0xFFFF;
// Fold draws per tuple: one per opponent who faces a bet on a rollout. Nobody bets or raises on a rollout, so only
// the bet in front of the rollout's first node is ever faced, by each opponent at most once: at most kMaxSeats - 1.
constexpr int kUniforms = 16;
static_assert(kUniforms >= kMaxSeats - 1, "a rollout faces at most one bet per opponent");
constexpr int kMaxTries = 256;  // full redraws of a tuple before it is dropped
// Stream ids: the deal, self-play, the blueprint's actions with the responder in seat k (kRunStream + 2k) and the
// responder's own sampling (kRunStream + 2k + 1). Distinct from MC12a's (200, 201) and AIVAT's (210-229), and below
// 256: RngStream keeps the id in the low byte of a counter word whose next byte is the purpose.
constexpr uint32_t kDealStream = 230, kSelfStream = 231, kRunStream = 232;
static_assert(kRunStream + 2 * kMaxSeats <= 256, "stream ids fit in a byte");

struct Ctx {
  const PreflopGame& g;
  const Policy& pol;
  const MwLbrOptions& o;
  const play::TreeInfo info;
  std::vector<int> heroes;
  std::array<std::array<double, kNumCombos>, kMaxSeats> w{};  // initial weights
  std::array<int16_t, kNumCombos> cls{};
  Ctx(const PreflopGame& game, const Policy& policy, const MwLbrOptions& opt)
      : g(game), pol(policy), o(opt), info(game) {}
};

struct Counts {
  std::array<std::array<int64_t, 3>, 4> actions{};
  int64_t dropped = 0;
};

class Runner {
 public:
  Runner(const Ctx& c, Counts& counts) : c_(c), n_(c.g.num_players()), cnt_(counts) {
    R_ = c.o.boards;
    tuples_.resize(size_t(c.o.samples) * size_t(R_));
    uni_.resize(size_t(c.o.samples) * kUniforms);
    ok_.resize(size_t(c.o.samples));
    groups_.resize(size_t(c.o.samples));
  }

  void new_deal(RngStream& rng) {
    c_.g.deal(rng, d_);
    have_bk_.fill(false);
  }

  // Self-play: every seat plays the blueprint; out = every seat's winnings.
  void self_play(RngStream& rng, double* out) {
    const PreflopGame& g = c_.g;
    const PublicTree& pt = g.tree();
    uint32_t node = 0;
    double row[kMaxActions];
    for (;;) {
      const PublicNode& pn = pt.node(node);
      if (pn.kind == NodeKind::kTerminal) {
        g.utilities(node, d_, out);
        return;
      }
      if (pn.kind == NodeKind::kChance) {
        node = pt.child(node, 0);
        continue;
      }
      play::policy_row(g, c_.pol, node, d_, row);
      node = pt.child(node, uint32_t(play::sample_row(row, int(pn.num_children), rng)));
    }
  }

  // A given deal (multiway_lbr_action).
  void set_deal(const Deal& d) {
    d_ = d;
    have_bk_.fill(false);
  }

  // The responder in seat L; `act` draws the blueprint's actions, `own` the responder's sampling.
  double play(int L, RngStream& act, RngStream& own) {
    const PreflopGame& g = c_.g;
    const PublicTree& pt = g.tree();
    begin(L);
    uint32_t node = 0;
    double row[kMaxActions];
    for (;;) {
      const PublicNode& pn = pt.node(node);
      if ((pn.exited >> L) & 1) return -g.paid_at(node, L);
      if (pn.kind == NodeKind::kTerminal) return g.utility(node, L, d_);
      if (pn.kind == NodeKind::kChance) {
        node = pt.child(node, 0);
        continue;
      }
      const int slot = g.street_slot(node);
      if (slot >= 0) remove_board(3 + slot);
      int a;
      if (pn.actor == L) {
        a = slot < 0 && c_.o.preflop == LbrPreflop::kCall ? c_.info.passive[node] : choose(node, slot, own);
        ++cnt_.actions[size_t(slot + 1)][size_t(play::action_class(c_.info.code[pt.child(node, uint32_t(a))]))];
      } else {
        play::policy_row(g, c_.pol, node, d_, row);
        a = play::sample_row(row, int(pn.num_children), act);
        observe(node, slot, pn.actor, a);
      }
      node = pt.child(node, uint32_t(a));
    }
  }

  // The responder in seat L at the end of `line` (multiway_lbr_action): the other seats' actions on the line update
  // its beliefs as in play().
  int decide(int L, const std::vector<int>& line, RngStream& own) {
    const PreflopGame& g = c_.g;
    const PublicTree& pt = g.tree();
    begin(L);
    uint32_t node = 0;
    size_t i = 0;
    for (;;) {
      const PublicNode& pn = pt.node(node);
      if (pn.kind == NodeKind::kChance) {
        node = pt.child(node, 0);
        continue;
      }
      if (pn.kind != NodeKind::kDecision || ((pn.exited >> L) & 1))
        throw std::invalid_argument("multiway LBR: the line does not reach a decision of seat " + std::to_string(L));
      const int slot = g.street_slot(node);
      if (slot >= 0) remove_board(3 + slot);
      if (i == line.size()) {
        if (pn.actor != L)
          throw std::invalid_argument("multiway LBR: the line ends at another seat's decision");
        return slot < 0 && c_.o.preflop == LbrPreflop::kCall ? c_.info.passive[node] : choose(node, slot, own);
      }
      const int a = line[i++];
      if (a < 0 || a >= int(pn.num_children)) throw std::invalid_argument("multiway LBR: no such action on the line");
      if (pn.actor != L) observe(node, slot, pn.actor, a);
      node = pt.child(node, uint32_t(a));
    }
  }

 private:
  // The responder takes seat L: every opponent's belief starts at its initial weights, the responder's cards removed.
  void begin(int L) {
    L_ = L;
    zeroed_ = 0;
    const CardMask hm = d_.hole[size_t(L)].mask();
    for (int q = 0; q < n_; ++q) {
      dirty_[size_t(q)] = true;
      if (q == L) continue;
      for (int o = 0; o < kNumCombos; ++o)
        r_[size_t(q)][size_t(o)] = (combo_mask(o) & hm) ? 0.0 : c_.w[size_t(q)][size_t(o)];
    }
  }

  // The board's cards leave every belief as they are dealt.
  void remove_board(int nb) {
    if (zeroed_ >= nb) return;
    CardMask m = 0;
    for (int i = zeroed_; i < nb; ++i) m |= card_bit(d_.board[size_t(i)]);
    for (int q = 0; q < n_; ++q) {
      if (q == L_) continue;
      for (int o = 0; o < kNumCombos; ++o)
        if (combo_mask(o) & m) r_[size_t(q)][size_t(o)] = 0;
      dirty_[size_t(q)] = true;
    }
    zeroed_ = nb;
  }

  const std::array<uint16_t, kNumCombos>& board_buckets(int slot) {
    if (!have_bk_[size_t(slot)]) {
      c_.g.buckets()->board_buckets(std::span<const Card>(d_.board.data(), size_t(3 + slot)), bk_[size_t(slot)]);
      have_bk_[size_t(slot)] = true;
    }
    return bk_[size_t(slot)];
  }

  // Seat q took action a at node: its belief keeps each combo's probability of it.
  void observe(uint32_t node, int slot, int q, int a) {
    auto& r = r_[size_t(q)];
    double row[kMaxActions];
    if (slot < 0) {
      for (int o = 0; o < kNumCombos; ++o)
        if (r[size_t(o)] > 0) {
          play::policy_row(c_.g, c_.pol, node, uint32_t(c_.cls[size_t(o)]), row);
          r[size_t(o)] *= row[a];
        }
    } else {
      const auto& bk = board_buckets(slot);
      for (int o = 0; o < kNumCombos; ++o) {
        if (!(r[size_t(o)] > 0)) continue;
        if (bk[size_t(o)] == kNoBucket) {
          r[size_t(o)] = 0;
          continue;
        }
        play::policy_row(c_.g, c_.pol, node, bk[size_t(o)], row);
        r[size_t(o)] *= row[a];
      }
    }
    dirty_[size_t(q)] = true;
  }

  int draw(int q, RngStream& rng) {
    auto& cum = cum_[size_t(q)];
    if (dirty_[size_t(q)]) {
      double t = 0;
      for (int o = 0; o < kNumCombos; ++o) {
        t += r_[size_t(q)][size_t(o)];
        cum[size_t(o)] = t;
      }
      dirty_[size_t(q)] = false;
    }
    const double tot = cum[kNumCombos - 1];
    if (!(tot > 0)) return -1;
    const double x = rng.uniform() * tot;
    const auto it = std::upper_bound(cum.begin(), cum.end(), x);
    int o = int(it == cum.end() ? kNumCombos - 1 : it - cum.begin());
    while (o > 0 && !(r_[size_t(q)][size_t(o)] > 0)) --o;  // x == a cumulative boundary at the end
    return o;
  }

  // One tuple: a hand per opponent from its belief (no card shared with the responder, the board or another
  // opponent), the rest of the board, the fold draws. False if it cannot be drawn.
  bool make_tuple(int j, int nb, RngStream& rng) {
    Deal& t = tuples_[size_t(j) * size_t(R_)];
    CardMask fixed = d_.hole[size_t(L_)].mask();
    for (int i = 0; i < nb; ++i) fixed |= card_bit(d_.board[size_t(i)]);
    bool ok = false;
    for (int tries = 0; tries < kMaxTries && !ok; ++tries) {
      CardMask used = fixed;
      ok = true;
      for (int q = 0; q < n_ && ok; ++q) {
        if (q == L_) continue;
        int o = -1;
        for (int k = 0; k < 64; ++k) {
          const int x = draw(q, rng);
          if (x < 0) break;
          if (!(combo_mask(x) & used)) {
            o = x;
            break;
          }
        }
        if (o < 0) {
          ok = false;
          break;
        }
        t.hole[size_t(q)] = combo_hole(o);
        used |= combo_mask(o);
      }
      if (!ok) continue;
      t.hole[size_t(L_)] = d_.hole[size_t(L_)];
      for (int q = 0; q < n_; ++q) t.cls[size_t(q)] = uint8_t(hand_class_of(t.hole[size_t(q)]));
      for (int i = 0; i < nb; ++i) t.board[size_t(i)] = d_.board[size_t(i)];
      t.ranked = 0;
      t.bucketed = 0;
      t.board_ready = false;
      // R completions of the board, each with every seat's rank (the payoff then depends only on their order).
      std::array<Card, kNumCards> rest;
      int m = 0;
      for (int c = 0; c < kNumCards; ++c)
        if (!(used & card_bit(Card(c)))) rest[size_t(m++)] = Card(c);
      for (int r = 0; r < R_; ++r) {
        Deal& x = tuples_[size_t(j) * size_t(R_) + size_t(r)];
        if (r > 0) x = t;
        for (int i = nb; i < 5; ++i) {
          const int k = (i - nb) + int(rng.below(uint32_t(m - (i - nb))));
          std::swap(rest[size_t(i - nb)], rest[size_t(k)]);
          x.board[size_t(i)] = rest[size_t(i - nb)];
        }
        const BoardEval be(std::span<const Card>(x.board.data(), 5));
        x.ranked = 0;
        for (int q = 0; q < n_; ++q) {
          x.rank[size_t(q)] = be.rank(x.hole[size_t(q)]);
          x.ranked |= 1u << q;
        }
      }
      groups_[size_t(j)].clear();
      for (int k = 0; k < kUniforms; ++k) uni_[size_t(j) * kUniforms + size_t(k)] = rng.uniform();
    }
    return ok;
  }

  // The rollout from node m on tuple j: opponents facing a bet fold with their row's probability, everyone else
  // (the responder included) checks or calls. The line does not depend on the board's completion (folds happen on
  // the current street, whose buckets the known cards decide), so it is walked once and its terminal is paid on
  // each of the tuple's R completions.
  double rollout(uint32_t m, int j) {
    const PreflopGame& g = c_.g;
    const PublicTree& pt = g.tree();
    Deal& t = tuples_[size_t(j) * size_t(R_)];
    const double* u = uni_.data() + size_t(j) * kUniforms;
    int k = 0;
    double row[kMaxActions];
    for (;;) {
      const PublicNode& pn = pt.node(m);
      if ((pn.exited >> L_) & 1) return -g.paid_at(m, L_);
      if (pn.kind == NodeKind::kTerminal) return payoff(m, j);
      if (pn.kind == NodeKind::kChance) {
        m = pt.child(m, 0);
        continue;
      }
      int a = c_.info.passive[m];
      const int f = c_.info.fold[m];
      if (pn.actor != L_ && f >= 0) {
        play::policy_row(g, c_.pol, m, t, row);
        double z = 0;
        for (uint32_t b = 0; b < pn.num_children; ++b) z += std::max(0.0, row[b]);
        const double pf = z > 0 ? std::max(0.0, row[f]) / z : 1.0 / double(pn.num_children);
        if (u[std::min(k, kUniforms - 1)] < pf) a = f;  // k < kUniforms (above)
        ++k;
      }
      m = pt.child(m, uint32_t(a));
    }
  }

  // The responder's payoff at terminal `term` on tuple j, averaged over its R completions: one settlement per group
  // of completions that order the live seats' ranks the same way.
  double payoff(uint32_t term, int j) {
    const PreflopGame& g = c_.g;
    const uint32_t live = ((1u << n_) - 1) & ~g.tree().node(term).exited;
    Deal* base = tuples_.data() + size_t(j) * size_t(R_);
    if (R_ == 1 || (live & (live - 1)) == 0) return g.utility(term, L_, base[0]);
    auto& cache = groups_[size_t(j)];
    const std::vector<std::pair<uint32_t, uint32_t>>* gr = nullptr;
    for (const auto& x : cache)
      if (x.first == live) gr = &x.second;
    if (!gr) {
      std::vector<std::pair<uint64_t, uint32_t>> keys(static_cast<size_t>(R_));
      for (int r = 0; r < R_; ++r) {
        const Deal& x = base[r];
        uint64_t key = 0;
        for (int s = 0; s < n_; ++s) {
          if (!((live >> s) & 1)) continue;
          uint64_t above = 0;
          for (int q = 0; q < n_; ++q)
            if (((live >> q) & 1) && x.rank[size_t(q)] > x.rank[size_t(s)]) ++above;
          key |= above << (4 * s);
        }
        keys[size_t(r)] = {key, uint32_t(r)};
      }
      std::sort(keys.begin(), keys.end());
      std::vector<std::pair<uint32_t, uint32_t>> v;  // (count, representative)
      for (size_t i = 0; i < keys.size();) {
        size_t e = i;
        while (e < keys.size() && keys[e].first == keys[i].first) ++e;
        v.push_back({uint32_t(e - i), keys[i].second});
        i = e;
      }
      cache.push_back({live, std::move(v)});
      gr = &cache.back().second;
    }
    double sum = 0;
    for (const auto& [count, r] : *gr) sum += double(count) * g.utility(term, L_, base[r]);
    return sum / double(R_);
  }

  int choose(uint32_t node, int slot, RngStream& rng) {
    const int nb = slot < 0 ? 0 : 3 + slot;
    const int S = c_.o.samples;
    int good = 0;
    for (int j = 0; j < S; ++j) {
      ok_[size_t(j)] = make_tuple(j, nb, rng);
      if (ok_[size_t(j)]) ++good;
      else ++cnt_.dropped;
    }
    const PublicNode& pn = c_.g.tree().node(node);
    if (good == 0) return c_.info.passive[node];
    double best = -std::numeric_limits<double>::infinity();
    int arg = 0;
    for (uint32_t a = 0; a < pn.num_children; ++a) {
      const uint32_t ch = c_.g.tree().child(node, a);
      double v = 0;
      for (int j = 0; j < S; ++j)
        if (ok_[size_t(j)]) v += rollout(ch, j);
      v /= good;
      if (a == 0 || v > best + 1e-9 * (1 + std::abs(best))) {  // ties: the first
        best = v;
        arg = int(a);
      }
    }
    return arg;
  }

  const Ctx& c_;
  const int n_;
  Counts& cnt_;
  int L_ = 0;
  int zeroed_ = 0;
  Deal d_{};
  std::array<std::array<double, kNumCombos>, kMaxSeats> r_{}, cum_{};
  std::array<bool, kMaxSeats> dirty_{};
  std::array<std::array<uint16_t, kNumCombos>, 3> bk_{};
  std::array<bool, 3> have_bk_{};
  int R_ = 1;                // completions per tuple
  std::vector<Deal> tuples_;  // tuple j, completion r: [j * R + r]
  std::vector<double> uni_;
  std::vector<uint8_t> ok_;
  // Per tuple: per live-seat mask, the groups of its completions (count, representative).
  std::vector<std::vector<std::pair<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>>>> groups_;
};

struct Acc {
  double s = 0, q = 0;
  void add(double x) {
    s += x;
    q += x * x;
  }
  void stat(int64_t m, double& mean, double& se) const {
    mean = m > 0 ? s / double(m) : 0.0;
    const double v = m > 1 ? std::max(0.0, (q - double(m) * mean * mean) / double(m - 1)) : 0.0;
    se = m > 0 ? std::sqrt(v / double(m)) : 0.0;
  }
};

// Checks the game, the policy and the sampling sizes; the beliefs' initial weights and the combos' classes.
std::unique_ptr<Ctx> make_ctx(const PreflopGame& game, const Policy& policy, const MwLbrOptions& options) {
  const int n = game.num_players();
  if (n < 2) throw std::invalid_argument("multiway LBR: needs at least 2 seats");
  play::check_policy(game, policy);
  if (options.samples < 1) throw std::invalid_argument("multiway LBR: samples must be at least 1");
  if (options.boards < 1 || options.boards > 4096) throw std::invalid_argument("multiway LBR: boards must be 1 to 4096");
  if (int64_t(options.samples) * options.boards > kMwLbrMaxTupleBoards)
    throw std::invalid_argument("multiway LBR: samples x boards must be at most " +
                                std::to_string(kMwLbrMaxTupleBoards));
  if (game.has_postflop() && !game.buckets()) throw std::invalid_argument("multiway LBR: a blueprint needs its buckets");
  auto ctx = std::make_unique<Ctx>(game, policy, options);
  const auto& ws = game.settings().weights;
  for (int p = 0; p < n; ++p)
    for (int o = 0; o < kNumCombos; ++o)
      ctx->w[size_t(p)][size_t(o)] = ws.empty() ? 1.0 : double(ws[size_t(p)][size_t(o)]);
  for (int o = 0; o < kNumCombos; ++o) ctx->cls[size_t(o)] = int16_t(hand_class_of_combo(o));
  return ctx;
}

}  // namespace

int multiway_lbr_action(const PreflopGame& game, const Policy& policy, const MwLbrOptions& options, int seat,
                        const Deal& deal, const std::vector<int>& line, uint64_t stream) {
  const std::unique_ptr<Ctx> c = make_ctx(game, policy, options);
  if (seat < 0 || seat >= game.num_players())
    throw std::invalid_argument("multiway LBR: bad responder seat " + std::to_string(seat));
  Counts counts;
  auto runner = std::make_unique<Runner>(*c, counts);
  runner->set_deal(deal);
  RngStream own(options.seed, stream, kRunStream + 2 * uint32_t(seat) + 1, RngPurpose::kValuePass);
  return runner->decide(seat, line, own);
}

MwLbrResult multiway_local_best_response(const PreflopGame& game, const Policy& policy, const MwLbrOptions& options,
                                         ThreadPool* pool) {
  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  const int n = game.num_players();
  std::unique_ptr<Ctx> ctx = make_ctx(game, policy, options);
  Ctx& c = *ctx;
  if (options.deals < 1) throw std::invalid_argument("multiway LBR: deals must be at least 1");
  if (options.seats.empty())
    for (int s = 0; s < n; ++s) c.heroes.push_back(s);
  else
    for (int s : options.seats) {
      if (s < 0 || s >= n || std::count(c.heroes.begin(), c.heroes.end(), s))
        throw std::invalid_argument("multiway LBR: bad or repeated responder seat " + std::to_string(s));
      c.heroes.push_back(s);
    }
  const int H = int(c.heroes.size());

  const int64_t deals = options.deals;
  const int64_t items = (deals + kChunk - 1) / kChunk;
  const int64_t block = std::min<int64_t>(items, kBlockItems);
  const size_t per = size_t(H + n);  // per deal: the responder's value per hero, then self-play per seat
  std::vector<double> vals(size_t(block * kChunk) * per);
  std::vector<uint8_t> done(static_cast<size_t>(block));
  std::vector<Counts> counts(static_cast<size_t>(block));
  std::atomic<bool> stop{false};
  MwLbrResult res;
  res.seats = n;
  res.responder_seats = c.heroes;
  res.bb = double(game.rules_tree().spot().bb);
  res.raked = game.settings().rake.raked();
  std::vector<Acc> av(static_cast<size_t>(H)), as(static_cast<size_t>(H)), ag(static_cast<size_t>(H));
  Acc al, asum;
  int64_t m = 0;
  for (int64_t b0 = 0; b0 < items; b0 += block) {
    if (stop.load(std::memory_order_relaxed)) {
      res.timed_out = true;
      break;
    }
    const int64_t nb = std::min(block, items - b0);
    std::fill(done.begin(), done.end(), uint8_t(0));
    std::fill(counts.begin(), counts.end(), Counts{});
    auto body = [&](size_t j, int) {
      if (stop.load(std::memory_order_relaxed)) return;
      if (options.max_seconds > 0 && std::chrono::duration<double>(clock::now() - t0).count() > options.max_seconds) {
        stop.store(true, std::memory_order_relaxed);
        return;
      }
      auto runner = std::make_unique<Runner>(c, counts[j]);
      const int64_t it = b0 + int64_t(j);
      const int64_t lo = it * kChunk, hi = std::min(deals, lo + kChunk);
      for (int64_t i = lo; i < hi; ++i) {
        double* out = vals.data() + size_t(i - b0 * kChunk) * per;
        RngStream dr(options.seed, uint64_t(i), kDealStream, RngPurpose::kValuePass);
        runner->new_deal(dr);
        RngStream sr(options.seed, uint64_t(i), kSelfStream, RngPurpose::kValuePass);
        runner->self_play(sr, out + H);
        for (int h = 0; h < H; ++h) {
          const uint32_t L = uint32_t(c.heroes[size_t(h)]);
          RngStream act(options.seed, uint64_t(i), kRunStream + 2 * L, RngPurpose::kValuePass);
          RngStream own(options.seed, uint64_t(i), kRunStream + 2 * L + 1, RngPurpose::kValuePass);
          out[h] = runner->play(int(L), act, own);
        }
      }
      done[j] = 1;
    };
    if (pool) pool->parallel_for(0, size_t(nb), 1, body);
    else
      for (size_t j = 0; j < size_t(nb); ++j) body(j, 0);
    for (int64_t j = 0; j < nb; ++j) {
      if (!done[size_t(j)]) {
        res.timed_out = true;
        continue;
      }
      const Counts& ct = counts[size_t(j)];
      for (int s = 0; s < 4; ++s)
        for (int k = 0; k < 3; ++k) res.actions[size_t(s)][size_t(k)] += ct.actions[size_t(s)][size_t(k)];
      res.tuples_dropped += ct.dropped;
      const int64_t lo = (b0 + j) * kChunk, hi = std::min(deals, lo + kChunk);
      for (int64_t i = lo; i < hi; ++i) {
        const double* x = vals.data() + size_t(i - b0 * kChunk) * per;
        double mean = 0, gsum = 0;
        for (int h = 0; h < H; ++h) {
          const double v = x[h], s = x[H + c.heroes[size_t(h)]];
          av[size_t(h)].add(v);
          as[size_t(h)].add(s);
          ag[size_t(h)].add(v - s);
          mean += v;
          gsum += v - s;
        }
        al.add(mean / H);
        asum.add(gsum);
        ++m;
      }
    }
  }
  res.deals = m;
  for (auto* v : {&res.value, &res.se, &res.self, &res.self_se, &res.gain, &res.gain_se}) v->resize(size_t(H));
  for (int h = 0; h < H; ++h) {
    av[size_t(h)].stat(m, res.value[size_t(h)], res.se[size_t(h)]);
    as[size_t(h)].stat(m, res.self[size_t(h)], res.self_se[size_t(h)]);
    ag[size_t(h)].stat(m, res.gain[size_t(h)], res.gain_se[size_t(h)]);
  }
  al.stat(m, res.lbr, res.lbr_se);
  asum.stat(m, res.gain_sum, res.gain_sum_se);
  res.seconds = std::chrono::duration<double>(clock::now() - t0).count();
  return res;
}

}  // namespace gs::mccfr::nlhe
