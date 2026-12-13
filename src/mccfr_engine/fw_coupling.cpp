// MC11c step 2: the flop-root coupling of the full-width trainer (fw_coupling.hpp; docs/design/mc11c.md §10.2,
// §10.4, §10.5; work unit U2).
#include "mccfr_engine/fw_coupling.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <stdexcept>
#include <string>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/solver_tied.hpp"
#include "gpusolver/thread_pool.hpp"
#include "spot/spot.hpp"

namespace gs::mccfr::nlhe {

namespace {

constexpr int kK = kFwClasses;
constexpr size_t kKK = size_t(kK) * size_t(kK);

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

CardMask flop_mask(const GameSettings::Flop& f) {
  return card_bit(f.cards[0]) | card_bit(f.cards[1]) | card_bit(f.cards[2]);
}

// The checks of PreflopGame's flop set (a card out of range is refused before it becomes a mask bit).
void check_flop(const GameSettings::Flop& f, const char* who) {
  for (const Card c : f.cards)
    if (c >= kNumCards) throw std::invalid_argument(std::string(who) + ": a flop card out of range");
  if (std::popcount(flop_mask(f)) != 3) throw std::invalid_argument(std::string(who) + ": a flop with a repeated card");
  if (!(f.weight > 0) || !std::isfinite(f.weight))
    throw std::invalid_argument(std::string(who) + ": flop weights must be positive and finite");
}

// Per worker: win and tie counters of one flop (class pair, ordered), and the sweep's running counts.
struct TableScratch {
  std::vector<int32_t> win, tie;   // kKK each
  std::vector<int32_t> below;      // kK: hands of rank below the current group, per class
  std::vector<int32_t> below_card; // 52 x kK: the same, per card the hand holds
  std::vector<std::pair<HandRank, int32_t>> order;  // (rank, hand index in the flop's list)
};

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// The flop-set class tables (mc11c.md §10.4)
//
// Per flop f and turn-river pair (an unordered pair of the 49 cards left: the showdown depends on the five cards
// only), the hands off the board are swept in rank order. With L = the hands of strictly lower rank (counted per
// class, and per class and card), hand i = {a, b} of class ci beats the hands of class c' in L that share no card
// with it: L[c'] - L_a[c'] - L_b[c'] (no hand of L holds both a and b: that is i itself). Its ties are the same
// count over L plus i's rank group, plus 1 for c' = ci (i itself, removed twice), minus its wins. Integer
// counters per worker, summed in worker order: exact, so the tables do not depend on the pool.

pushfold::ClassTables flop_set_class_tables(std::span<const GameSettings::Flop> flops, ThreadPool* pool, double total) {
  if (flops.empty()) throw std::invalid_argument("flop_set_class_tables: no flops");
  if (!(total > 0) || !std::isfinite(total)) throw std::invalid_argument("flop_set_class_tables: total must be > 0");
  double wsum = 0;
  for (const auto& f : flops) {
    check_flop(f, "flop_set_class_tables");
    wsum += f.weight;
  }
  // The ordered hand pairs compatible with a flop (1,176 x 1,081) and the turn-river pairs of each (45 x 44 / 2).
  constexpr double kPairs = 1176.0 * 1081.0, kRunouts = 990.0;
  const int nt = pool ? pool->num_threads() : 1;
  std::vector<TableScratch> scr(static_cast<size_t>(nt));
  for (auto& s : scr) {
    s.win.assign(kKK, 0);
    s.tie.assign(kKK, 0);
    s.below.assign(size_t(kK), 0);
    s.below_card.assign(size_t(kNumCards) * kK, 0);
    s.order.reserve(size_t(kNumCombos));
  }
  std::vector<double> w(kKK, 0.0), e(kKK, 0.0);
  std::vector<double> pairs(kKK);
  for (const auto& f : flops) {
    const CardMask fm = flop_mask(f);
    const double pf = f.weight / wsum;
    std::vector<int> hands;  // combos off the flop
    for (int ci = 0; ci < kNumCombos; ++ci)
      if (!(combo_mask(ci) & fm)) hands.push_back(ci);
    std::fill(pairs.begin(), pairs.end(), 0.0);
    for (const int a : hands)
      for (const int b : hands)
        if (!(combo_mask(a) & combo_mask(b)))
          pairs[size_t(kComboClass[size_t(a)]) * kK + size_t(kComboClass[size_t(b)])] += 1;
    std::vector<Card> rest;
    for (Card c = 0; c < kNumCards; ++c)
      if (!(card_bit(c) & fm)) rest.push_back(c);
    std::vector<CardMask> boards;
    for (size_t i = 0; i < rest.size(); ++i)
      for (size_t j = i + 1; j < rest.size(); ++j) boards.push_back(fm | card_bit(rest[i]) | card_bit(rest[j]));
    for (auto& s : scr) {
      std::fill(s.win.begin(), s.win.end(), 0);
      std::fill(s.tie.begin(), s.tie.end(), 0);
    }
    auto body = [&](size_t bi, int wk) {
      TableScratch& s = scr[size_t(wk)];
      const CardMask bm = boards[bi];
      s.order.clear();
      for (int32_t i = 0; i < int32_t(hands.size()); ++i) {
        const int ci = hands[size_t(i)];
        if (combo_mask(ci) & bm) continue;
        s.order.emplace_back(evaluate_hand(bm | combo_mask(ci)), i);
      }
      std::sort(s.order.begin(), s.order.end());
      std::fill(s.below.begin(), s.below.end(), 0);
      std::fill(s.below_card.begin(), s.below_card.end(), 0);
      const size_t n = s.order.size();
      for (size_t g0 = 0; g0 < n;) {
        size_t g1 = g0 + 1;
        while (g1 < n && s.order[g1].first == s.order[g0].first) ++g1;
        // Wins against the hands below the group.
        for (size_t x = g0; x < g1; ++x) {
          const int combo = hands[size_t(s.order[x].second)];
          const Hole h = combo_hole(combo);
          const size_t ci = size_t(kComboClass[size_t(combo)]);
          const int32_t* la = s.below_card.data() + size_t(h.c1) * kK;
          const int32_t* lb = s.below_card.data() + size_t(h.c2) * kK;
          int32_t* wr = s.win.data() + ci * kK;
          int32_t* tr = s.tie.data() + ci * kK;
          for (size_t c = 0; c < size_t(kK); ++c) {
            const int32_t v = s.below[c] - la[c] - lb[c];
            wr[c] += v;
            tr[c] -= v;  // the group's ties are (below + group) - below; the second term here
          }
        }
        // The group joins the counts; then each hand's compatible hands in below + group.
        for (size_t x = g0; x < g1; ++x) {
          const int combo = hands[size_t(s.order[x].second)];
          const Hole h = combo_hole(combo);
          const size_t ci = size_t(kComboClass[size_t(combo)]);
          ++s.below[ci];
          ++s.below_card[size_t(h.c1) * kK + ci];
          ++s.below_card[size_t(h.c2) * kK + ci];
        }
        for (size_t x = g0; x < g1; ++x) {
          const int combo = hands[size_t(s.order[x].second)];
          const Hole h = combo_hole(combo);
          const size_t ci = size_t(kComboClass[size_t(combo)]);
          const int32_t* la = s.below_card.data() + size_t(h.c1) * kK;
          const int32_t* lb = s.below_card.data() + size_t(h.c2) * kK;
          int32_t* tr = s.tie.data() + ci * kK;
          for (size_t c = 0; c < size_t(kK); ++c) tr[c] += s.below[c] - la[c] - lb[c];
          tr[ci] += 1;  // i itself was removed twice (it holds both of its cards)
        }
        g0 = g1;
      }
    };
    if (pool && nt > 1)
      pool->parallel_for(0, boards.size(), 4, body);
    else
      for (size_t bi = 0; bi < boards.size(); ++bi) body(bi, 0);
    for (size_t x = 0; x < kKK; ++x) {
      int64_t wn = 0, tn = 0;
      for (int k = 0; k < nt; ++k) {
        wn += scr[size_t(k)].win[x];
        tn += scr[size_t(k)].tie[x];
      }
      w[x] += pf * pairs[x] / kPairs;
      e[x] += pf * (double(wn) + 0.5 * double(tn)) / (kPairs * kRunouts);
    }
  }
  pushfold::ClassTables t;
  t.classes = kK;
  t.w2.assign(kKK, 0.0);
  t.eq2.assign(kKK, 0.5);
  for (size_t x = 0; x < kKK; ++x) {
    t.w2[x] = total * w[x];
    if (w[x] > 0) t.eq2[x] = e[x] / w[x];
  }
  for (int c = 0; c < kK; ++c) t.eq2[size_t(c) * kK + size_t(c)] = 0.5;  // exactly (it is, up to rounding)
  t.provenance = "flop_set:" + std::to_string(flops.size());
  return t;
}

// ---------------------------------------------------------------------------------------------------------------
// TiedRootValues

struct TiedRootValues::Impl {
  const pushfold::ClassGame* cg = nullptr;
  const GameSettings* settings = nullptr;
  FwPostflopOptions opt;
  double S = 0;          // the class tables' total deal weight
  double chip_unit = 1;  // engine chips -> preflop chips
  std::vector<int32_t> nodes;

  struct FlopInfo {
    std::vector<Card> board;
    PrivateHands hands;        // every combo off the flop, weight 1 (the engine's hand order)
    std::vector<int16_t> cls;  // class of each hand
  };
  std::vector<FlopInfo> flops;
  std::vector<double> flop_w;  // normalized

  struct Root {
    int r = -1;                  // Blueprint root
    int32_t pre = -1, term = -1;  // preflop node, ClassGame terminal index
    std::array<int, 2> seat{};   // engine player -> seat
    std::array<double, 2> offset{};  // per seat: fixed chips + half the contested pot
    std::unique_ptr<TiedTrainer> tied;
  };
  std::vector<Root> roots;
  std::array<uint32_t, kNumStreets> nb{};
  uint64_t engine_bytes = 0;  // estimated arenas of the engines kept built (the constructor's memory check)
  FwPostflopStats stats;
  bool in_iteration = false;
  // Seat pass scratch.
  std::array<double, kK> ro{}, acc{}, part{};
  std::vector<float> w;
  std::array<std::vector<double>, 2> own_reach;
  std::array<bool, 2> has_own{false, false};
  std::vector<float> own_w;

  Impl(const pushfold::ClassGame& game, const GameSettings& s, FwPostflopOptions o)
      : cg(&game), settings(&s), opt(std::move(o)) {
    const char* who = "full-width trainer";
    auto bad = [&](const std::string& m) { throw std::invalid_argument(std::string(who) + ": " + m); };
    if (game.seats() != 2) bad("heads-up games only");
    if (game.classes() != kK) bad("169-class tables");
    if (game.model() != TerminalModel::kTrueGame) bad("the true game only (no independent classes)");
    if (!s.blueprint || !s.buckets || s.blueprint->empty()) bad("a blueprint with postflop roots and its buckets");
    if (s.blueprint->has_multiway()) bad("three-way roots are not supported");
    if (s.model != TerminalModel::kTrueGame) bad("the true game only (no independent classes)");
    if (s.rake.rate > 0) bad("rake is not supported");
    if (!s.weights.empty()) bad("full ranges only");
    if (s.hu_combo) bad("no hu_combo (the flop set is explicit)");
    if (s.blueprint->preflop_nodes() != uint32_t(game.tree().size()))
      bad("the blueprint was not built from the class game's tree");
    if (opt.flops_per_iteration < 0 || opt.resident < 0) bad("flops_per_iteration and resident must be >= 0");
    S = game.total_weight();
    chip_unit = double(game.tree().spot().chip_unit);
    const auto& fl = s.flops.empty() ? opt.all_flops : s.flops;
    if (fl.empty()) bad("a blueprint needs a flop set (GameSettings::flops or FwPostflopOptions::all_flops)");
    double wsum = 0;
    for (const auto& f : fl) {
      check_flop(f, who);
      wsum += f.weight;
    }
    for (const auto& f : fl) {
      FlopInfo fi;
      fi.board.assign(f.cards.begin(), f.cards.end());
      const CardMask fm = flop_mask(f);
      for (int ci = 0; ci < kNumCombos; ++ci)
        if (!(combo_mask(ci) & fm)) {
          fi.hands.hands.push_back(combo_hole(ci));
          fi.hands.weights.push_back(1.f);
          fi.cls.push_back(kComboClass[size_t(ci)]);
        }
      flops.push_back(std::move(fi));
      flop_w.push_back(f.weight / wsum);
    }
    const Bucketing& B = *s.buckets;
    for (int si = 0; si < kNumStreets; ++si) nb[size_t(si)] = B.buckets(si);
    const std::shared_ptr<const Bucketing> bucketing = s.buckets;
    const TiedBucketFn fn = [bucketing](Street, std::span<const Card> board, std::span<const Hole> hs, uint32_t* out) {
      std::array<uint16_t, kNumCombos> b{};
      bucketing->board_buckets(board, b);
      for (size_t i = 0; i < hs.size(); ++i) {
        const uint16_t v = b[size_t(combo_index(hs[i]))];
        out[i] = v == cardabs::kNoBucket ? kNoTiedBucket : uint32_t(v);
      }
    };
    std::vector<int32_t> term_of(game.tree().size(), -1);
    for (size_t i = 0; i < game.terminals().size(); ++i) term_of[size_t(game.terminals()[i].node)] = int32_t(i);
    const Blueprint& bp = *s.blueprint;
    const int nroots = int(bp.roots().size());
    const int per_root = opt.resident > 0 ? std::min(opt.resident, int(flops.size())) : int(flops.size());
    const int engines = nroots * per_root;
    // Host memory, before any engine is built (the arenas commit lazily: an oversized game would build, then be
    // killed or swap in its first traversals). Every flop deals the same 49 x 48 turn and river boards to the same
    // 1,081 hands (no isomorphism), so one estimate per root covers its engines.
    {
      const std::array<PrivateHands, 2> hh{flops[0].hands, flops[0].hands};
      for (int r = 0; r < nroots; ++r)
        if (bp.root(r).players == 2)
          engine_bytes += uint64_t(per_root) * spot::arena_bytes(bp.tree_of(r), flops[0].board, hh, false);
      const uint64_t limit = opt.host_memory_limit > 0 ? opt.host_memory_limit : platform::physical_memory_bytes();
      if (limit > 0 && engine_bytes > limit) {
        char m[320];
        std::snprintf(m, sizeof m,
                      "%s: the engines need about %.1f GB of host memory (%d roots x %d engines a root), above the "
                      "%.1f GB %s; fewer flops, or flop sampling with a resident cap (flops_per_iteration, resident: "
                      "mc11c_converge --flops-per-iter m --resident R)",
                      who, double(engine_bytes) / 1e9, nroots, per_root, double(limit) / 1e9,
                      opt.host_memory_limit > 0 ? "limit" : "of physical memory");
        throw std::runtime_error(m);
      }
    }
    // The device budget: 0 would let each hybrid engine size its share from the free memory at its own setup, so
    // the first engines take it all and a later one cannot hold a river board. The free memory now, split evenly.
    if (opt.engines.backend == "hybrid" && !opt.engines.make_solver && !(opt.engines.gpu_memory_gb > 0)) {
      const spot::GpuLimits g = spot::gpu_limits();
      if (g.resident && g.memory_available > 0)
        opt.engines.gpu_memory_gb = double(g.memory_available) / double(uint64_t(1) << 30);
    }
    for (int r = 0; r < nroots; ++r) {
      const PostflopRoot& pr = bp.root(r);
      if (pr.players != 2) bad("three-way roots are not supported");
      Root R;
      R.r = r;
      R.pre = pr.pre;
      R.term = term_of[size_t(pr.pre)];
      if (R.term < 0 || !game.terminals()[size_t(R.term)].flop)
        throw std::logic_error(std::string(who) + ": a postflop root is not a flop-root terminal of the class game");
      R.seat = {int(pr.seat[0]), int(pr.seat[1])};
      if (R.seat[0] == R.seat[1] || R.seat[0] > 1 || R.seat[1] > 1) bad("a root's seats are not 0 and 1");
      const ActionTree& tr = bp.tree_of(r);
      if (tr.config().raked()) bad("rake is not supported (a postflop template is raked)");
      const pushfold::TerminalInfo& ti = game.terminals()[size_t(R.term)];
      double pot = 0;
      for (const auto& c : ti.contested) pot += c.amount;
      const double engine_pot = double(tr.config().starting_pot) * chip_unit;
      if (std::abs(engine_pot - pot) > 1e-9 * std::max(1.0, pot))
        throw std::logic_error(std::string(who) + ": root " + std::to_string(r) + "'s engine pot " +
                               std::to_string(engine_pot) + " differs from the preflop pot " + std::to_string(pot));
      for (int q = 0; q < 2; ++q) R.offset[size_t(q)] = ti.fixed[size_t(q)] + 0.5 * pot;
      TiedTrainer::Factory make = [this, tp = &tr, engines](int f) {
        const FlopInfo& fi = flops[size_t(f)];
        return make_fw_engine(opt.engines, *tp, fi.board, std::array<PrivateHands, 2>{fi.hands, fi.hands}, engines);
      };
      TiedOptions to;
      to.dcfr = opt.dcfr;
      to.average_mode = opt.average_mode;
      to.flops_per_iteration = opt.flops_per_iteration;
      to.resident = opt.resident;
      to.seed = opt.seed;
      to.num_threads = opt.threads;
      R.tied = std::make_unique<TiedTrainer>(tr, flop_w, std::move(make), nb, fn, to);
      nodes.push_back(R.pre);
      roots.push_back(std::move(R));
    }
  }

  void set_own_reach(int s, std::span<const double> own) {
    if (s < 0 || s > 1) throw std::invalid_argument("TiedRootValues::set_own_reach: seat 0 or 1");
    if (own.size() != roots.size() * kK)
      throw std::invalid_argument("TiedRootValues::set_own_reach: roots x 169 reach");
    for (const double x : own)
      if (!(x >= 0) || !std::isfinite(x))
        throw std::invalid_argument("TiedRootValues::set_own_reach: reach must be finite and >= 0");
    own_reach[size_t(s)].assign(own.begin(), own.end());
    has_own[size_t(s)] = true;
  }

  // Seat s's rows at every root (mc11c.md §10.2); train: T0's half-iteration of s's engine player.
  void seat_rows(int s, std::span<const double> opp_reach, bool train, std::span<double> rows) {
    if (s < 0 || s > 1) throw std::invalid_argument("TiedRootValues::seat_rows: seat 0 or 1");
    const size_t nr = roots.size();
    if (opp_reach.size() != nr * kK || rows.size() != nr * kK)
      throw std::invalid_argument("TiedRootValues::seat_rows: roots x 169 reach and rows");
    if (train != in_iteration)
      throw std::logic_error(train ? "TiedRootValues: training rows outside begin_iteration / end_iteration"
                                   : "TiedRootValues: value rows inside an iteration");
    const auto t_all = std::chrono::steady_clock::now();
    const std::vector<double>& W = cg->tables().w2;
    for (size_t i = 0; i < nr; ++i) {
      Root& R = roots[i];
      const int p = R.seat[0] == s ? 0 : 1;  // s's engine player
      const int q = 1 - p;
      bool any = false;
      for (int c = 0; c < kK; ++c) {
        const double x = opp_reach[i * kK + size_t(c)];
        if (!(x >= 0) || !std::isfinite(x))
          throw std::invalid_argument("TiedRootValues::seat_rows: reach must be finite and >= 0");
        ro[size_t(c)] = x;
        any |= x > 0;
      }
      acc.fill(0.0);
      TiedTrainer::Hooks h;
      if (!any)  // every regret and value of these traversals would be 0: skip them, before any engine build
        h.skip = [this](int) {
          ++stats.skipped;
          return true;
        };
      h.before = [this, q](int f, TiedAccess& a) {
        const FlopInfo& fi = flops[size_t(f)];
        w.resize(fi.cls.size());
        for (size_t j = 0; j < fi.cls.size(); ++j) w[j] = float(ro[size_t(fi.cls[j])]);
        a.set_root_reach(q, w);
        return true;
      };
      h.after = [this, p](int f, double wt, TiedAccess& a) {
        const FlopInfo& fi = flops[size_t(f)];
        const std::span<const float> cfv = a.root_cfv(p);
        if (cfv.size() != fi.cls.size())
          throw std::logic_error("full-width trainer: root values of the wrong size");
        part.fill(0.0);
        for (size_t j = 0; j < fi.cls.size(); ++j) part[size_t(fi.cls[j])] += double(cfv[j]);
        for (int c = 0; c < kK; ++c) acc[size_t(c)] += wt * part[size_t(c)];
      };
      if (train && opt.average_mode == TiedAverageMode::kReachWeighted) {
        const double* own_row = has_own[size_t(s)] ? own_reach[size_t(s)].data() + i * kK : nullptr;
        h.own_root_reach = [this, own_row](int f, int) -> std::span<const float> {
          const FlopInfo& fi = flops[size_t(f)];
          own_w.resize(fi.cls.size());
          if (own_row) {
            for (size_t j = 0; j < fi.cls.size(); ++j) own_w[j] = float(own_row[size_t(fi.cls[j])]);
          } else {
            std::fill(own_w.begin(), own_w.end(), 1.0f);
          }
          return own_w;
        };
      }
      if (train)
        R.tied->train_player(p, h);
      else
        R.tied->evaluate_player(p, h);
      double* o = rows.data() + i * kK;
      const double off = R.offset[size_t(s)];
      const double scale = S * chip_unit;
      for (int c = 0; c < kK; ++c) {
        double v = scale * acc[size_t(c)];
        if (off != 0) {
          const double* wr = W.data() + size_t(c) * kK;
          double sw = 0;
          for (int j = 0; j < kK; ++j) sw += wr[j] * ro[size_t(j)];
          v += off * sw;
        }
        o[c] = v;
      }
    }
    stats.seconds += seconds_since(t_all);
  }

  // Postflop rows in the game's store order: the average (C normalized) or the current strategy (regret matching
  // on float(R), as the engine computes it from the expanded rows).
  std::vector<float> postflop_rows(bool current) const {
    std::vector<float> rows;
    size_t total = 0;
    for (const Root& R : roots) {
      const TiedTables& T = R.tied->tables();
      for (size_t n = 0; n < T.actions.size(); ++n) total += size_t(T.buckets[n]) * T.actions[n];
    }
    rows.reserve(total);
    for (const Root& R : roots) {
      const TiedTables& T = R.tied->tables();
      const std::vector<double>& src = current ? R.tied->regrets() : R.tied->cumulative();
      for (uint32_t n = 0; n < uint32_t(T.actions.size()); ++n) {
        const int k = T.actions[n];
        if (!k) continue;
        for (uint32_t b = 0; b < T.buckets[n]; ++b) {
          const double* x = src.data() + T.entry(n, b, 0);
          if (current) {
            float v[kMaxActions];
            float D = 0.f;
            for (int a = 0; a < k; ++a) {
              const float y = float(x[a]);
              v[a] = y > 0.f ? y : 0.f;
              D += v[a];
            }
            for (int a = 0; a < k; ++a) rows.push_back(D > 0.f ? v[a] / D : 1.0f / float(k));
          } else {
            double sum = 0;
            for (int a = 0; a < k; ++a) sum += x[a];
            for (int a = 0; a < k; ++a) rows.push_back(float(sum > 0 ? x[a] / sum : 1.0 / double(k)));
          }
        }
      }
    }
    return rows;
  }
};

TiedRootValues::TiedRootValues(const pushfold::ClassGame& game, const GameSettings& settings, FwPostflopOptions opt)
    : impl_(std::make_unique<Impl>(game, settings, std::move(opt))) {}
TiedRootValues::~TiedRootValues() = default;

const std::vector<int32_t>& TiedRootValues::root_nodes() const { return impl_->nodes; }

void TiedRootValues::begin_iteration() {
  if (impl_->in_iteration) throw std::logic_error("TiedRootValues: begin_iteration inside an iteration");
  for (auto& R : impl_->roots) R.tied->begin_iteration();
  impl_->in_iteration = true;
}

void TiedRootValues::end_iteration() {
  if (!impl_->in_iteration) throw std::logic_error("TiedRootValues: end_iteration outside an iteration");
  for (auto& R : impl_->roots) R.tied->end_iteration();
  impl_->in_iteration = false;
}

void TiedRootValues::set_own_reach(int s, std::span<const double> own_reach) {
  impl_->set_own_reach(s, own_reach);
}

void TiedRootValues::seat_rows(int s, std::span<const double> opp_reach, bool train, std::span<double> rows) {
  impl_->seat_rows(s, opp_reach, train, rows);
}

const FwPostflopOptions& TiedRootValues::options() const { return impl_->opt; }
uint64_t TiedRootValues::estimated_engine_bytes() const { return impl_->engine_bytes; }
int TiedRootValues::roots() const { return int(impl_->roots.size()); }
int TiedRootValues::flops() const { return int(impl_->flops.size()); }
std::vector<float> TiedRootValues::average_postflop() const { return impl_->postflop_rows(false); }
std::vector<float> TiedRootValues::current_postflop() const { return impl_->postflop_rows(true); }
const TiedTrainer& TiedRootValues::tied(int root) const { return *impl_->roots.at(size_t(root)).tied; }

FwPostflopStats TiedRootValues::stats() const {
  FwPostflopStats s = impl_->stats;  // seconds, skipped
  for (const auto& R : impl_->roots) {
    const TiedStats& t = R.tied->stats();
    s.build_s += t.build_s;  // engine builds: construction, and training under a resident cap
    s.expand_s += t.expand_s;
    s.traverse_s += t.traverse_s;
    s.contract_s += t.contract_s;
    s.apply_s += t.apply_s;
    s.engine_builds += t.builds;
    s.flop_traversals += t.flop_traversals;
  }
  return s;
}

uint64_t TiedRootValues::table_bytes() const {
  uint64_t b = 0;
  for (const auto& R : impl_->roots) b += uint64_t(R.tied->tables().size) * 3 * sizeof(double);
  return b;
}

uint64_t TiedRootValues::memory_bytes() const {
  uint64_t b = 0;
  for (const auto& R : impl_->roots) b += R.tied->memory_bytes();
  for (const auto& f : impl_->flops)
    b += f.hands.hands.capacity() * sizeof(Hole) + f.hands.weights.capacity() * sizeof(float) +
         f.cls.capacity() * sizeof(int16_t);
  return b;
}

}  // namespace gs::mccfr::nlhe
