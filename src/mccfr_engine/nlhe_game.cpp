// The NLHE preflop game of nlhe_mccfr (MC6): see nlhe_game.hpp.
#include "mccfr_engine/nlhe_game.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>
#include <string>

#include "gpusolver/hand_classes.hpp"

namespace gs::mccfr::nlhe {

namespace {

constexpr int K = 169;

// Walker's alias table over the positive weights.
void build_alias(const std::array<float, kNumCombos>& w, std::vector<uint16_t>& combo, std::vector<uint16_t>& alias,
                 std::vector<double>& prob) {
  combo.clear();
  double total = 0;
  for (int c = 0; c < kNumCombos; ++c)
    if (w[size_t(c)] > 0) {
      combo.push_back(uint16_t(c));
      total += double(w[size_t(c)]);
    }
  const size_t m = combo.size();
  alias.assign(m, 0);
  prob.assign(m, 1.0);
  if (m == 0) return;
  std::vector<double> scaled(m);
  std::vector<size_t> small, large;
  for (size_t i = 0; i < m; ++i) {
    scaled[i] = double(w[combo[i]]) * double(m) / total;
    (scaled[i] < 1.0 ? small : large).push_back(i);
  }
  while (!small.empty() && !large.empty()) {
    const size_t s = small.back(), l = large.back();
    small.pop_back();
    prob[s] = scaled[s];
    alias[s] = uint16_t(l);
    scaled[l] = scaled[l] + scaled[s] - 1.0;
    if (scaled[l] < 1.0) {
      large.pop_back();
      small.push_back(l);
    }
  }
  for (size_t i : large) prob[i] = 1.0;
  for (size_t i : small) prob[i] = 1.0;
}

}  // namespace

PreflopGame::PreflopGame(const rules::PreflopTree& tree, GameSettings settings)
    : tree_(&tree), settings_(std::move(settings)), n_(tree.seats()) {
  const int n = n_;
  if (std::string why = settings_.rake.validate(); !why.empty()) throw std::invalid_argument("rake: " + why);
  if (!settings_.weights.empty()) {
    if (settings_.weights.size() != size_t(n)) throw std::invalid_argument("one range per seat");
    alias_.resize(size_t(n));
    for (int s = 0; s < n; ++s) {
      const auto& w = settings_.weights[size_t(s)];
      bool all_equal = true;
      for (int c = 0; c < kNumCombos; ++c) {
        if (!(w[size_t(c)] >= 0) || !std::isfinite(w[size_t(c)]))
          throw std::invalid_argument("range weights must be finite and non-negative");
        all_equal = all_equal && w[size_t(c)] == w[0];
      }
      full_ = full_ && all_equal && w[0] > 0;
      Alias& a = alias_[size_t(s)];
      build_alias(w, a.combo, a.alias, a.prob);
      if (a.combo.empty()) throw std::invalid_argument("seat " + std::to_string(s) + " has an empty range");
    }
    if (!full_) check_dealable();
  }
  if (settings_.model == TerminalModel::kIndependentClasses) {
    if (n > 3) throw std::invalid_argument("terminal_model independent_classes needs 2 or 3 seats");
    if (settings_.rake.raked()) throw std::invalid_argument("terminal_model independent_classes is rake-free");
    const pushfold::ClassTables* t = settings_.tables;
    if (!t || t->classes != K || t->eq2.size() != size_t(K) * K)
      throw std::invalid_argument("terminal_model independent_classes needs the heads-up class tables");
    if (n == 3 && !t->has_threeway())
      throw std::invalid_argument("terminal_model independent_classes with 3 seats needs the three-way tables");
  }

  // Public tree: node ids equal the rules tree's (store order = tree/v2 order).
  const size_t N = tree.size();
  pub_.nodes.reserve(N);
  terminal_of_.assign(N, -1);
  paid_.resize(N);
  const auto dead = tree.dead();
  const uint32_t all = (1u << n) - 1;
  for (int32_t id = 0; id < int32_t(N); ++id) {
    const rules::Node& nd = tree.node(id);
    PublicNode p;
    p.exited = ~uint32_t(nd.live_mask) & all;
    const auto commit = tree.commit(id);
    for (int s = 0; s < n; ++s) paid_[size_t(id)][size_t(s)] = double(commit[size_t(s)] + dead[size_t(s)]);
    if (nd.kind == rules::NodeKind::kDecision) {
      p.kind = NodeKind::kDecision;
      p.average = AverageKind::kPass;
      p.actor = uint8_t(nd.actor);
      p.num_children = nd.num_edges;
      p.num_classes = K;
    } else {
      p.kind = NodeKind::kTerminal;
      p.num_children = 0;
      Terminal t;
      t.node = id;
      t.kind = nd.kind;
      t.live = nd.live_mask;
      t.input.num_seats = n;
      for (int s = 0; s < n; ++s) {
        t.input.committed[size_t(s)] = commit[size_t(s)];
        t.input.dead[size_t(s)] = dead[size_t(s)];
        t.paid[size_t(s)] = double(commit[size_t(s)] + dead[size_t(s)]);
      }
      t.input.folded = SeatMask(~uint32_t(nd.live_mask) & all);
      t.input.saw_flop = nd.kind != rules::NodeKind::kFold;
      t.input.players_saw_flop = t.input.saw_flop ? std::popcount(uint32_t(nd.live_mask)) : 0;
      t.input.odd_chip_unit = tree.spot().chip_unit;
      t.pots = build_pots(t.input);
      const RakeRule& r = settings_.rake;
      t.raked = r.raked() && (t.input.saw_flop || !r.no_flop_no_drop) && t.pots.total > 0;
      t.cap = r.cap_for(n, t.input.players_saw_flop);
      if (settings_.hu_combo && n == 2 && settings_.model == TerminalModel::kTrueGame && t.input.saw_flop &&
          std::popcount(uint32_t(nd.live_mask)) == 2) {
        // Seat 0 wins / seat 1 wins / a split, from forced ranks on a throwaway deal.
        std::array<std::array<double, 2>, 3> u{};
        for (int o = 0; o < 3; ++o) {
          Deal fake{};
          fake.ranked = 3;
          fake.rank[0] = o == 1 ? 1 : 2;
          fake.rank[1] = o == 0 ? 1 : 2;
          for (int q = 0; q < 2; ++q) u[size_t(o)][size_t(q)] = seat_net(t, q, fake);
        }
        bool even = true;
        for (int q = 0; q < 2; ++q) even = even && 2 * u[2][size_t(q)] == u[0][size_t(q)] + u[1][size_t(q)];
        if (even) {
          t.expect = true;
          t.win = {u[0][0], u[1][1]};
          t.lose = {u[1][0], u[0][1]};
        }
      }
      p.aux = uint32_t(terminals_.size());
      terminal_of_[size_t(id)] = int32_t(terminals_.size());
      terminals_.push_back(t);
    }
    pub_.add(p);
  }
  for (int32_t id = 0; id < int32_t(N); ++id) {
    const auto edges = tree.edges(id);
    for (size_t a = 0; a < edges.size(); ++a) pub_.set_child(uint32_t(id), uint32_t(a), uint32_t(edges[a].child));
  }
  pub_.validate(n);
}

bool PreflopGame::try_holes(RngStream& rng, Deal& d, CardMask& used) const {
  used = 0;
  bool ok = true;
  for (int s = 0; s < n_ && ok; ++s) {
    const Alias& a = alias_[size_t(s)];
    const uint32_t i = rng.below(uint32_t(a.combo.size()));
    const uint16_t c = rng.uniform() < a.prob[i] ? a.combo[i] : a.combo[a.alias[i]];
    const CardMask m = combo_mask(c);
    if (used & m) ok = false;
    used |= m;
    d.hole[size_t(s)] = combo_hole(c);
    d.cls[size_t(s)] = uint8_t(hand_class_of_combo(c));
  }
  return ok;
}

void PreflopGame::deal(RngStream& rng, Deal& d) const {
  const int n = n_;
  d.ranked = 0;
  d.board_ready = false;
  if (full_) {
    // Partial Fisher-Yates over one deck: 2N hole cards, then the board (exact for full, equal ranges).
    std::array<Card, kNumCards> deck;
    for (int c = 0; c < kNumCards; ++c) deck[size_t(c)] = Card(c);
    const int need = 2 * n + 5;
    for (int i = 0; i < need; ++i) {
      const int j = i + int(rng.below(uint32_t(kNumCards - i)));
      std::swap(deck[size_t(i)], deck[size_t(j)]);
    }
    for (int s = 0; s < n; ++s) {
      const Hole h = canonical_hole(Hole{deck[size_t(2 * s)], deck[size_t(2 * s + 1)]});
      d.hole[size_t(s)] = h;
      d.cls[size_t(s)] = uint8_t(hand_class_of(h));
    }
    for (int b = 0; b < 5; ++b) d.board[size_t(b)] = deck[size_t(2 * n + b)];
    return;
  }
  // Rejection: each seat's combo from its weights, the whole deal again on a conflict (exact for any
  // weights). The constructor made sure a deal exists and is not vanishingly rare; the cap is a backstop, so
  // a round can never spin forever.
  CardMask used = 0;
  uint64_t tries = 0;
  while (!try_holes(rng, d, used))
    if (++tries >= kMaxDealTries)
      throw std::runtime_error("the seats' ranges did not deal without a card conflict in " +
                               std::to_string(kMaxDealTries) + " tries");
  std::array<Card, kNumCards> rest;
  int m = 0;
  for (int c = 0; c < kNumCards; ++c)
    if (!((used >> c) & 1)) rest[size_t(m++)] = Card(c);
  for (int b = 0; b < 5; ++b) {
    const int j = b + int(rng.below(uint32_t(m - b)));
    std::swap(rest[size_t(b)], rest[size_t(j)]);
    d.board[size_t(b)] = rest[size_t(b)];
  }
}

// Weighted ranges: one hand per seat must be dealable from one deck (true card removal), and not so rarely
// that the rejection sampler stalls: an exact search (gs::ranges_dealable), then trial deals with a fixed
// stream. Refused: no deal exists, or none came out of kTrialDeals tries (acceptance below about 1e-5).
void PreflopGame::check_dealable() const {
  const Dealable dealable = ranges_dealable(settings_.weights);
  if (dealable == Dealable::kNo)
    throw std::invalid_argument(
        "the seats' ranges cannot be dealt together: every choice of one hand per seat "
        "shares a card (true card removal)");
  RngStream rng(0x6465616cULL, 0, 0, RngPurpose::kTraversal);
  Deal d;
  CardMask used = 0;
  for (uint64_t k = 0; k < kTrialDeals; ++k)
    if (try_holes(rng, d, used)) return;
  throw std::invalid_argument(
      std::string("the seats' ranges almost never deal without a card conflict (none in ") +
      std::to_string(kTrialDeals) + " trial deals" +
      (dealable == Dealable::kUnknown ? "" : "; a deal exists, but the weights make it too rare to sample") +
      ")");
}

void PreflopGame::prepare_board(Deal& d) const {
  if (d.board_ready) return;
  d.eval = BoardEval(std::span<const Card>(d.board.data(), 5));
  d.board_ready = true;
}

HandRank PreflopGame::rank_of(Deal& d, int s) const {
  if (!((d.ranked >> s) & 1)) {
    prepare_board(d);
    d.rank[size_t(s)] = d.eval.rank(d.hole[size_t(s)]);
    d.ranked |= 1u << s;
  }
  return d.rank[size_t(s)];
}

// settle_pots' distribution for one seat, on the prepared pots (src/core/showdown.cpp; tests check equality).
double PreflopGame::seat_net(const Terminal& t, int p, Deal& d) const {
  const Pots& pots = t.pots;
  const bool showdown = std::popcount(uint32_t(t.live)) >= 2;
  const Chips u = t.input.odd_chip_unit;
  double won = double(pots.returned[size_t(p)]);
  double rake_paid = 0;
  const double rtotal = t.raked ? std::min(settings_.rake.rate * double(pots.total), t.cap) : 0.0;
  for (int i = 0; i < pots.count; ++i) {
    const Pot& pot = pots.pots[size_t(i)];
    if (!((pot.eligible >> p) & 1)) continue;
    SeatMask w = pot.eligible;
    if (showdown) {
      HandRank best = 0;
      w = 0;
      for (SeatMask m = pot.eligible; m; m &= m - 1) {
        const int s = std::countr_zero(m);
        const HandRank r = rank_of(d, s);
        if (r > best) {
          best = r;
          w = 0;
        }
        if (r == best) w |= SeatMask{1} << s;
      }
    }
    if (!((w >> p) & 1)) continue;
    const Chips k = std::popcount(w);
    const Chips units = pot.amount / u, below_unit = pot.amount % u;
    won += double((units / k) * u);
    // The odd units go one each to the first winners in seat order.
    const Chips odd = units % k;
    const Chips before = std::popcount(w & ((SeatMask{1} << p) - 1));
    if (before < odd) won += double(u);
    if (std::countr_zero(w) == p) won += double(below_unit);
    if (rtotal > 0) rake_paid += rtotal * (double(pot.amount) / double(pots.total)) / double(k);
  }
  return won - t.paid[size_t(p)] - rake_paid;
}

// The chart convention: contested pots split by class equity (no board).
double PreflopGame::seat_net_classes(const Terminal& t, int p, const Deal& d) const {
  const pushfold::ClassTables& tb = *settings_.tables;
  const Pots& pots = t.pots;
  double won = double(pots.returned[size_t(p)]);
  for (int i = 0; i < pots.count; ++i) {
    const Pot& pot = pots.pots[size_t(i)];
    if (!((pot.eligible >> p) & 1)) continue;
    const int k = std::popcount(pot.eligible);
    double share = 1;
    if (k == 2) {
      const int o = std::countr_zero(pot.eligible & ~(SeatMask{1} << p));
      share = tb.eq2[size_t(d.cls[size_t(p)]) * K + d.cls[size_t(o)]];
    } else if (k == 3) {
      int o[2], j = 0;
      for (SeatMask m = pot.eligible & ~(SeatMask{1} << p); m; m &= m - 1) o[j++] = std::countr_zero(m);
      const size_t idx = (size_t(d.cls[size_t(p)]) * K + d.cls[size_t(o[0])]) * K + d.cls[size_t(o[1])];
      share = tb.s3[idx] / tb.w3[idx];
    }
    won += share * double(pot.amount);
  }
  return won - t.paid[size_t(p)];
}

double PreflopGame::utility(uint32_t node, int p, Deal& d) const {
  const int32_t ti = terminal_of_[node];
  if (ti < 0) return -paid_[node][size_t(p)];  // folded at a decision node: what it put in is lost
  const Terminal& t = terminals_[size_t(ti)];
  if (!((uint32_t(t.live) >> p) & 1)) return -t.paid[size_t(p)];  // folded: never eligible, pays no rake
  if (settings_.model == TerminalModel::kIndependentClasses && t.kind != rules::NodeKind::kFold)
    return seat_net_classes(t, p, d);
  if (t.expect) {
    const double eq = settings_.hu_combo->equity(combo_index(d.hole[size_t(p)]), combo_index(d.hole[size_t(1 - p)]));
    return t.lose[size_t(p)] + eq * (t.win[size_t(p)] - t.lose[size_t(p)]);
  }
  return seat_net(t, p, d);
}

void PreflopGame::utilities(uint32_t node, Deal& d, double* out) const {
  for (int s = 0; s < n_; ++s) out[s] = utility(node, s, d);
}

}  // namespace gs::mccfr::nlhe
