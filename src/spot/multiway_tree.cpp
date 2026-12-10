// The N-seat postflop betting tree (MC14): see multiway_tree.hpp.
#include "spot/multiway_tree.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace gs::spot {

// ---------------------------------------------------------------------------------------------------------
// Configuration

void MultiwayConfig::validate() const {
  auto bad = [](const std::string& m) { throw std::invalid_argument("MultiwayConfig: " + m); };
  if (players < 2 || players > kMwMaxPlayers) bad("players must be 2 to " + std::to_string(kMwMaxPlayers));
  if (starting_pot <= 0) bad("starting_pot must be > 0");
  int64_t total = starting_pot;
  int with_chips = 0;
  for (int p = 0; p < players; ++p) {
    if (stack[size_t(p)] < 0) bad("stacks must be >= 0");
    with_chips += stack[size_t(p)] > 0;
    total += stack[size_t(p)];
  }
  if (with_chips < 2) bad("two or more players need chips behind");
  if (total > (int64_t{1} << 30)) bad("pot + stacks too large");
  if (!(add_allin_threshold >= 0) || !std::isfinite(add_allin_threshold)) bad("add_allin_threshold must be >= 0");
  if (!(force_allin_threshold >= 0) || !std::isfinite(force_allin_threshold))
    bad("force_allin_threshold must be >= 0");
  if (!(merging_threshold >= 0) || !std::isfinite(merging_threshold)) bad("merging_threshold must be >= 0");
  if (allin_threshold && !(*allin_threshold >= 0 && *allin_threshold <= 1)) bad("allin_threshold must be in [0, 1]");
  if (std::isnan(add_allin_max_pot) || !(add_allin_max_pot >= 0)) bad("add_allin_max_pot must be >= 0");
  if (min_bet < 0) bad("min_bet must be >= 0");
  if (limit != BetLimit::kNoLimit && limit != BetLimit::kPotLimit) bad("limit must be no-limit or pot-limit");
  // The per-kind ranges of TreeConfig::validate.
  auto check_list = [&](const std::vector<BetSize>& list, bool for_raise, const std::string& where) {
    for (const BetSize& b : list) {
      const std::string what = where + ": '" + to_string(b) + "' ";
      const bool raise_only =
          b.kind == BetSize::Kind::kPrevBetRelative || (b.kind == BetSize::Kind::kConstant && b.count);
      if (raise_only && !for_raise) bad(what + "is raise-only");
      switch (b.kind) {
        case BetSize::Kind::kPotRelative:
          if (!std::isfinite(b.value) || !(b.value > 0)) bad(what + "needs a finite pot fraction > 0");
          break;
        case BetSize::Kind::kPrevBetRelative:
          if (!std::isfinite(b.value) || !(b.value > 1)) bad(what + "needs a finite multiple > 1");
          break;
        case BetSize::Kind::kConstant:
          if (!(b.value >= 1) || b.value > double(1 << 30) || b.value != std::floor(b.value))
            bad(what + "needs a positive integer chip count");
          if (b.count < 0) bad(what + "needs a raise cap >= 0");
          break;
        case BetSize::Kind::kGeometric:
          if (std::isnan(b.value) || !(b.value > 0)) bad(what + "needs a maximum pot fraction > 0");
          if (b.count < 0) bad(what + "needs a street count >= 0");
          break;
        case BetSize::Kind::kAllIn:
          break;
      }
    }
  };
  for (int s = 0; s < kNumStreets; ++s) {
    if (max_raises[size_t(s)] < -1) bad("max_raises must be >= -1");
    const std::string sn = street_name(Street(s));
    for (int p = 0; p < players; ++p) {
      const std::string who = sn + " player " + std::to_string(p);
      check_list(sizes[size_t(s)][size_t(p)].bet, false, who + " bet sizes");
      check_list(sizes[size_t(s)][size_t(p)].raise, true, who + " raise sizes");
    }
    if (donk_sizes[size_t(s)]) check_list(*donk_sizes[size_t(s)], false, sn + " donk sizes");
  }
}

namespace {
// The heads-up configuration's fields that the multiway builder has (from_tree_config checks the others).
MultiwayConfig copy_config(const TreeConfig& tc) {
  const PioTreeOptions& p = tc.pio;
  MultiwayConfig c;
  c.initial_street = tc.initial_street;
  c.players = 2;
  c.starting_pot = tc.starting_pot;
  c.stack[0] = c.stack[1] = tc.effective_stack;
  for (int s = 0; s < kNumStreets; ++s) {
    for (int q = 0; q < 2; ++q) {
      c.sizes[size_t(s)][size_t(q)] = tc.sizes[size_t(s)][size_t(q)];
      c.add_allin[size_t(s)][size_t(q)] = p.add_allin[size_t(s)][size_t(q)];
    }
    c.donk_sizes[size_t(s)] = tc.donk_sizes[size_t(s)];
  }
  c.add_allin_threshold = tc.add_allin_threshold;
  c.force_allin_threshold = tc.force_allin_threshold;
  c.merging_threshold = tc.merging_threshold;
  c.max_raises = tc.max_raises;
  c.allin_threshold = p.allin_threshold;
  c.add_allin_max_pot = p.add_allin_max_pot;
  c.min_bet = p.min_bet;
  c.cap_allin = p.cap_allin;
  c.limit = tc.limit;
  return c;
}
}  // namespace

MultiwayConfig MultiwayConfig::from_tree_config(const TreeConfig& tc) {
  if (!tc.edits.empty()) throw std::invalid_argument("the multiway tree builder takes no tree edits");
  const PioTreeOptions& p = tc.pio;
  if (p.after_raise) throw std::invalid_argument("the multiway tree builder has no \"one size after a raise\"");
  if (p.force_flop != PioTreeOptions::ForceFlop::kNone)
    throw std::invalid_argument("the multiway tree builder has no forced flop actions");
  for (bool d : p.dont_3bet)
    if (d) throw std::invalid_argument("the multiway tree builder has no \"don't 3-bet\"");
  return copy_config(tc);
}

int32_t MultiwayConfig::effective_stack(int player) const {
  int32_t other = 0;
  for (int q = 0; q < players; ++q)
    if (q != player) other = std::max(other, stack[size_t(q)]);
  return std::min(stack[size_t(player)], other);
}

// ---------------------------------------------------------------------------------------------------------
// Amounts: gs::bet_amounts (src/core/action_tree.cpp) line for line, on the N-seat quantities of the header.

std::vector<int32_t> multiway_bet_amounts(const MultiwayConfig& cfg, Street street, int32_t base_pot, int32_t allin,
                                          int32_t committed, int32_t ref_stack, int32_t prev, int32_t last_raise,
                                          int num_raises, const std::vector<BetSize>& sizes, int player) {
  const double pot_after_call = double(base_pot) + 2.0 * prev;
  const double stack_after_call = double(allin) - prev;
  const bool raise = prev > 0;
  const int32_t min_to = prev + std::max({last_raise, int32_t{1}, cfg.min_bet});
  const double t = cfg.force_allin_threshold;
  auto forced = [&](int32_t amt) {
    return t > 0 && double(allin - amt) <= std::round(t * (double(base_pot) + 2.0 * amt));
  };
  const std::optional<double>& thr = cfg.allin_threshold;
  const double eff = double(ref_stack);
  auto over_threshold = [&](int32_t amt) { return thr && double(committed) + double(amt) > *thr * eff + 1e-9 * eff; };

  // Pot-limit (PL3): the maximum raise-to is the bet faced plus the pot after calling it, base_pot + 3 prev
  // (max_bet_to with the N-seat base pot); the all-in rules fire only where the effective all-in is legal.
  const int32_t cap_to = max_bet_to(cfg.limit, base_pot, allin, prev);
  const bool allin_legal = cap_to == allin;

  std::vector<int32_t> out;
  auto push = [&](double to) {
    int32_t amt = to >= double(cap_to) ? cap_to : std::min(cap_to, std::max(min_to, int32_t(to)));
    if (amt >= allin || (allin_legal && (forced(amt) || over_threshold(amt)))) amt = allin;
    out.push_back(amt);
  };
  for (const BetSize& b : sizes) {
    switch (b.kind) {
      case BetSize::Kind::kPotRelative:
        push(prev + std::round(b.value * pot_after_call));
        break;
      case BetSize::Kind::kPrevBetRelative:
        if (raise) push(std::round(b.value * prev));
        break;
      case BetSize::Kind::kConstant:
        if (b.count > 0 && num_raises >= b.count) break;
        push(prev + b.value);
        break;
      case BetSize::Kind::kGeometric: {
        int n = b.count > 0 ? b.count : kNumStreets - street_index(street);
        if (raise) n -= num_raises;
        n = std::max(n, 1);
        const double ratio = (pot_after_call + 2.0 * stack_after_call) / pot_after_call;
        const double f = std::min((std::pow(ratio, 1.0 / n) - 1.0) / 2.0, b.value);
        push(prev + std::round(f * pot_after_call));
        break;
      }
      case BetSize::Kind::kAllIn:
        push(double(allin));
        break;
    }
  }
  if (allin_legal && cfg.add_allin[size_t(street_index(street))][size_t(player)] && !out.empty() &&
      double(allin - prev) < cfg.add_allin_max_pot * pot_after_call)
    out.push_back(allin);
  if (allin_legal && cfg.add_allin_threshold > 0 &&
      double(allin) <= prev + std::round(cfg.add_allin_threshold * pot_after_call))
    out.push_back(allin);
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  if (cfg.merging_threshold > 0 && out.size() > 1) {
    constexpr double kTieEps = 1e-9;
    std::vector<int32_t> kept;
    double x = 0;
    for (auto it = out.rbegin(); it != out.rend(); ++it) {
      const double y = double(*it - prev) / pot_after_call;
      if (kept.empty() || (1.0 + x) / (1.0 + y) > 1.0 + cfg.merging_threshold + kTieEps) {
        kept.push_back(*it);
        x = y;
      }
    }
    out.assign(kept.rbegin(), kept.rend());
  }
  return out;
}

// ---------------------------------------------------------------------------------------------------------
// Builder

namespace {

using Arr = std::array<int32_t, kMwMaxPlayers>;

struct RawNode {
  MwNode n;
  std::vector<uint32_t> children;
  uint32_t dfs = 0;
};

struct State {
  Street street = Street::kFlop;
  int actor = 0;
  int32_t pot_start = 0;  // pot at the street's start
  Arr behind{};           // chips behind at the street's start
  Arr bet{};              // street bets (bet-to)
  Arr commit_before{};    // commitment since the root at the street's start
  uint32_t folded = 0;
  uint32_t to_act = 0;     // players who still have to act on this street
  uint32_t can_raise = 0;  // players to whom the betting is open
  int32_t last_raise = 0;  // the last full raise increment (0 before the first bet)
  int num_raises = 0;      // raises after the opening bet on this street
  bool street_root = true;
  int donk_player = -1;  // the player whose opening bet on this street uses the donk sizes
  int last_aggr = -1;    // the street's last bettor or raiser
};

struct BudgetExceeded {};

class Builder {
 public:
  explicit Builder(const MultiwayConfig& c) : cfg_(c), n_(c.players) {
    for (int p = 0; p < n_; ++p) ref_[size_t(p)] = c.effective_stack(p);
  }
  Builder(const MultiwayConfig& c, int64_t max_nodes) : Builder(c) {
    store_ = false;
    max_nodes_ = max_nodes;
  }
  std::vector<RawNode> nodes;
  int64_t count = 0;
  std::array<int64_t, kNumStreets> decisions{};

  uint32_t add(NodeKind kind, Street street, int player, int32_t parent, Action action, uint16_t depth,
               const Arr& commit, uint32_t folded) {
    if (!store_) {
      if (++count > max_nodes_) throw BudgetExceeded{};
      if (kind == NodeKind::kDecision) ++decisions[size_t(street_index(street))];
      return 0;
    }
    ++count;
    RawNode r;
    r.n.kind = kind;
    r.n.street = street;
    r.n.player = uint8_t(player);
    r.n.parent = parent;
    r.n.action = action;
    r.n.depth = depth;
    r.n.commit = commit;
    r.n.folded = uint16_t(folded);
    const uint32_t id = uint32_t(nodes.size());
    r.dfs = id;
    nodes.push_back(std::move(r));
    if (parent >= 0) nodes[size_t(parent)].children.push_back(id);
    return id;
  }

  State root() const {
    State s;
    s.street = cfg_.initial_street;
    s.pot_start = cfg_.starting_pot;
    s.behind = cfg_.stack;
    const uint32_t chips = with_chips(s);
    s.to_act = s.can_raise = chips;
    s.actor = next_from(chips, n_ - 1);
    return s;
  }

  // Live players with chips behind after their street bet.
  uint32_t with_chips(const State& s) const {
    uint32_t m = 0;
    for (int p = 0; p < n_; ++p)
      if (!((s.folded >> p) & 1) && s.behind[size_t(p)] - s.bet[size_t(p)] > 0) m |= 1u << p;
    return m;
  }
  // The first player of `set` after `from` in seat order (cyclic); -1 if none.
  int next_from(uint32_t set, int from) const {
    for (int k = 1; k <= n_; ++k) {
      const int p = (from + k) % n_;
      if ((set >> p) & 1) return p;
    }
    return -1;
  }
  Arr commit_of(const State& s) const {
    Arr c{};
    for (int p = 0; p < n_; ++p) c[size_t(p)] = s.commit_before[size_t(p)] + s.bet[size_t(p)];
    return c;
  }
  int32_t max_bet(const State& s) const {
    int32_t m = 0;
    for (int p = 0; p < n_; ++p) m = std::max(m, s.bet[size_t(p)]);
    return m;
  }
  // The actor's effective all-in, a street bet-to.
  int32_t allin_of(const State& s, int me) const {
    int32_t other = 0;
    for (int p = 0; p < n_; ++p)
      if (p != me && !((s.folded >> p) & 1)) other = std::max(other, s.behind[size_t(p)]);
    return std::min(s.behind[size_t(me)], other);
  }

  void decision(const State& st, int32_t parent, Action action, uint16_t depth) {
    const int me = st.actor;
    const Arr commit = commit_of(st);
    const uint32_t id = add(NodeKind::kDecision, st.street, me, parent, action, depth, commit, st.folded);
    const int s = street_index(st.street);
    const BetSizeOptions& opts = cfg_.sizes[size_t(s)][size_t(me)];
    const uint16_t d1 = uint16_t(depth + 1);
    const int32_t mb = max_bet(st);
    const bool facing = mb > st.bet[size_t(me)];
    const int cap = cfg_.max_raises[size_t(s)];
    const int32_t allin = allin_of(st, me);
    const int32_t committed = st.commit_before[size_t(me)];
    int32_t pot_now = st.pot_start;
    for (int p = 0; p < n_; ++p) pot_now += st.bet[size_t(p)];
    const int32_t base_pot = pot_now - st.bet[size_t(me)] - mb;
    size_t num_children = 0;
    if (facing) {
      fold(st, id, d1);
      State call = st;
      call.bet[size_t(me)] = std::min(mb, st.behind[size_t(me)]);
      after_passive(call, id, {ActionKind::kCall, 0}, d1);
      num_children += 2;
      // Someone else must be able to respond to a raise.
      const uint32_t others_with_chips = with_chips(st) & ~(1u << me);
      if (((st.can_raise >> me) & 1) && allin > mb && others_with_chips && (cap < 0 || st.num_raises < cap)) {
        std::vector<int32_t> amts =
            multiway_bet_amounts(cfg_, st.street, base_pot, allin, committed, ref_[size_t(me)], mb, st.last_raise,
                                 st.num_raises, opts.raise, me);
        // NL / max cap mode: the last allowed raise is the maximum legal amount.
        if (cfg_.cap_allin && cap >= 0 && st.num_raises == cap - 1 && !amts.empty())
          amts.assign(1, max_bet_to(cfg_.limit, base_pot, allin, mb));
        for (int32_t amt : amts) bet(st, id, amt, d1, true, allin);
        num_children += amts.size();
      }
    } else {
      State check = st;
      after_passive(check, id, {ActionKind::kCheck, 0}, d1);
      ++num_children;
      const auto& donk = cfg_.donk_sizes[size_t(s)];
      const bool use_donk = me == st.donk_player && st.street_root && donk.has_value();
      const uint32_t others_with_chips = with_chips(st) & ~(1u << me);
      if (allin > mb && others_with_chips) {
        std::vector<int32_t> amts = multiway_bet_amounts(cfg_, st.street, base_pot, allin, committed,
                                                         ref_[size_t(me)], mb, 0, 0, use_donk ? *donk : opts.bet, me);
        if (cfg_.cap_allin && cap == 0 && !amts.empty())
          amts.assign(1, max_bet_to(cfg_.limit, base_pot, allin, mb));
        for (int32_t amt : amts) bet(st, id, amt, d1, false, allin);
        num_children += amts.size();
      }
    }
    if (num_children > size_t(kMaxActions))
      throw std::invalid_argument("MultiwayTree: more than kMaxActions actions at node " + std::to_string(id));
    if (num_children == 0)
      throw std::invalid_argument("MultiwayTree: no legal action at node " + std::to_string(id));
  }

  void fold(const State& st, uint32_t parent, uint16_t depth) {
    const int me = st.actor;
    State next = st;
    next.folded |= 1u << me;
    next.to_act &= ~(1u << me);
    next.can_raise &= ~(1u << me);
    const uint32_t live = ((1u << n_) - 1) & ~next.folded;
    if (std::popcount(live) == 1) {
      add(NodeKind::kFold, st.street, me, int32_t(parent), {ActionKind::kFold, 0}, depth, commit_of(st), next.folded);
      return;
    }
    proceed(next, parent, {ActionKind::kFold, 0}, depth);
  }

  // A check or a call: the actor has acted.
  void after_passive(State& next, uint32_t parent, Action action, uint16_t depth) {
    const int me = next.actor;
    next.to_act &= ~(1u << me);
    next.can_raise &= ~(1u << me);
    next.street_root = false;
    proceed(next, parent, action, depth);
  }

  // Next actor, or the end of the street.
  void proceed(State& next, uint32_t parent, Action action, uint16_t depth) {
    const int me = next.actor;
    next.street_root = false;
    const uint32_t pending = next.to_act & with_chips(next);
    if (pending == 0) {
      end_street(next, parent, action, depth);
      return;
    }
    next.actor = next_from(pending, me);
    decision(next, int32_t(parent), action, depth);
  }

  void bet(const State& st, uint32_t parent, int32_t amt, uint16_t depth, bool raise, int32_t allin) {
    const int me = st.actor;
    const int32_t mb = max_bet(st);
    State next = st;
    const int32_t inc = amt - mb;
    const bool full = inc >= st.last_raise;
    next.bet[size_t(me)] = amt;
    next.num_raises += raise ? 1 : 0;
    next.street_root = false;
    next.last_aggr = me;
    const uint32_t others = with_chips(next) & ~(1u << me);
    next.to_act = others;
    if (full) {
      next.last_raise = inc;
      next.can_raise = others;
    } else {
      next.can_raise &= ~(1u << me);
    }
    next.can_raise &= ~(1u << me);
    const ActionKind k = amt == allin ? ActionKind::kAllIn : raise ? ActionKind::kRaise : ActionKind::kBet;
    proceed(next, parent, {k, amt}, depth);
  }

  void end_street(const State& st, uint32_t parent, Action action, uint16_t depth) {
    const Arr commit = commit_of(st);
    if (st.street == Street::kRiver) {
      add(NodeKind::kShowdown, Street::kRiver, 0, int32_t(parent), action, depth, commit, st.folded);
      return;
    }
    const uint32_t chips = with_chips(st);
    const uint32_t chance = add(NodeKind::kChance, st.street, 0, int32_t(parent), action, depth, commit, st.folded);
    if (std::popcount(chips) <= 1) {  // all-in: deal the remaining cards, then show down on the river
      if (store_) nodes[chance].n.runout = true;
      uint32_t at = chance;
      uint16_t d = depth;
      for (int s = street_index(st.street) + 1; s < kNumStreets - 1; ++s) {
        at = add(NodeKind::kChance, Street(s), 0, int32_t(at), {ActionKind::kDeal, 0}, ++d, commit, st.folded);
        if (store_) nodes[at].n.runout = true;
      }
      add(NodeKind::kShowdown, Street::kRiver, 0, int32_t(at), {ActionKind::kDeal, 0}, ++d, commit, st.folded);
      return;
    }
    State next;
    next.street = Street(street_index(st.street) + 1);
    next.folded = st.folded;
    next.pot_start = st.pot_start;
    for (int p = 0; p < n_; ++p) {
      next.pot_start += st.bet[size_t(p)];
      next.behind[size_t(p)] = st.behind[size_t(p)] - st.bet[size_t(p)];
    }
    next.commit_before = commit;
    const uint32_t c2 = with_chips(next);
    next.to_act = next.can_raise = c2;
    next.actor = next_from(c2, n_ - 1);
    // Donk sizes: the first player leads into the previous street's last aggressor (heads-up: OOP after calling).
    next.donk_player = st.last_aggr >= 0 && next.actor != st.last_aggr ? next.actor : -1;
    decision(next, int32_t(chance), {ActionKind::kDeal, 0}, uint16_t(depth + 1));
  }

 private:
  const MultiwayConfig& cfg_;
  int n_;
  Arr ref_{};
  bool store_ = true;
  int64_t max_nodes_ = 0;
};

constexpr int node_group_of(NodeKind k) { return node_group(k); }

}  // namespace

MultiwayTree::MultiwayTree(MultiwayConfig config) : config_(std::move(config)) {
  config_.validate();
  Builder b(config_);
  b.decision(b.root(), -1, {}, 0);
  std::vector<RawNode>& raw = b.nodes;
  std::vector<uint32_t> order(raw.size());
  std::iota(order.begin(), order.end(), 0u);
  std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t c) {
    const MwNode &x = raw[a].n, &y = raw[c].n;
    auto key = [](const MwNode& n) {
      return std::array<int, 3>{int(n.street), node_group_of(n.kind), int(n.depth)};
    };
    const auto kx = key(x), ky = key(y);
    return kx != ky ? kx < ky : raw[a].dfs < raw[c].dfs;
  });
  std::vector<uint32_t> new_id(raw.size());
  for (uint32_t i = 0; i < order.size(); ++i) new_id[order[i]] = i;
  nodes_.resize(raw.size());
  child_ids_.reserve(raw.size());
  for (uint32_t i = 0; i < order.size(); ++i) {
    const RawNode& r = raw[order[i]];
    MwNode n = r.n;
    n.parent = r.n.parent < 0 ? -1 : int32_t(new_id[size_t(r.n.parent)]);
    n.first_child = uint32_t(child_ids_.size());
    n.num_children = uint8_t(r.children.size());
    for (uint32_t c : r.children) child_ids_.push_back(new_id[c]);
    nodes_[i] = n;
  }
}

MultiwayTree MultiwayTree::from_action_tree(const ActionTree& at) {
  MultiwayTree t;
  t.config_ = copy_config(at.config());  // informational: the nodes are the ActionTree's (edits included)
  t.nodes_.resize(at.size());
  for (uint32_t i = 0; i < at.size(); ++i) {
    const TreeNode& s = at.node(i);
    MwNode& n = t.nodes_[i];
    n.kind = s.kind;
    n.street = s.street;
    n.player = s.player;
    n.num_children = s.num_children;
    n.depth = s.depth;
    n.runout = s.runout;
    n.parent = s.parent;
    n.first_child = s.first_child;
    n.action = s.action;
    n.commit[0] = s.commit[0];
    n.commit[1] = s.commit[1];
    n.folded = s.kind == NodeKind::kFold ? uint16_t(1u << s.player) : 0;
  }
  t.child_ids_ = at.child_ids();
  return t;
}

int64_t MultiwayTree::pot(uint32_t i) const {
  int64_t p = config_.starting_pot;
  for (int q = 0; q < config_.players; ++q) p += nodes_[i].commit[size_t(q)];
  return p;
}

int64_t MultiwayTree::uncalled(uint32_t i) const {
  const MwNode& n = nodes_[i];
  if (n.kind == NodeKind::kFold) return 0;
  int top = 0;
  for (int q = 1; q < config_.players; ++q)
    if (n.commit[size_t(q)] > n.commit[size_t(top)]) top = q;
  // The most any other player can have in: a live one its whole stack, a folded one what it put in.
  int64_t reach = 0;
  for (int q = 0; q < config_.players; ++q) {
    if (q == top) continue;
    const bool folded = (n.folded >> q) & 1;
    reach = std::max<int64_t>(reach, folded ? n.commit[size_t(q)] : config_.stack[size_t(q)]);
  }
  return std::max<int64_t>(0, int64_t(n.commit[size_t(top)]) - reach);
}

std::array<int32_t, kMwMaxPlayers> MultiwayTree::street_commit(uint32_t i) const {
  // The street's first node: walk up to the node below a chance node (or the root).
  uint32_t a = i;
  while (nodes_[a].parent >= 0 && nodes_[size_t(nodes_[a].parent)].kind != NodeKind::kChance)
    a = uint32_t(nodes_[a].parent);
  // (A chance node belongs to the street it ends, like its parent decision.)
  const std::array<int32_t, kMwMaxPlayers>& base = nodes_[a].commit;
  std::array<int32_t, kMwMaxPlayers> out{};
  for (int q = 0; q < config_.players; ++q) out[size_t(q)] = nodes_[i].commit[size_t(q)] - base[size_t(q)];
  return out;
}

int MultiwayTree::count(NodeKind k) const {
  int c = 0;
  for (const MwNode& n : nodes_) c += n.kind == k;
  return c;
}

std::array<int64_t, kNumStreets> MultiwayTree::decisions() const {
  std::array<int64_t, kNumStreets> d{};
  for (const MwNode& n : nodes_)
    if (n.kind == NodeKind::kDecision) ++d[size_t(street_index(n.street))];
  return d;
}

std::array<int64_t, kNumStreets> MultiwayTree::actions() const {
  std::array<int64_t, kNumStreets> d{};
  for (const MwNode& n : nodes_)
    if (n.kind == NodeKind::kDecision) d[size_t(street_index(n.street))] += n.num_children;
  return d;
}

std::string MultiwayTree::line(uint32_t i) const {
  std::vector<std::string> parts;
  for (uint32_t a = i; nodes_[a].parent >= 0; a = uint32_t(nodes_[a].parent)) {
    const MwNode& n = nodes_[a];
    parts.push_back(n.action.kind == ActionKind::kDeal ? std::string("/") : to_string(n.action));
  }
  std::string s;
  for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
    if (!s.empty()) s += ' ';
    s += *it;
  }
  return s;
}

MwTreeCount count_multiway_nodes(const MultiwayConfig& config, int64_t max_nodes) {
  config.validate();
  Builder b(config, max_nodes);
  MwTreeCount r;
  try {
    b.decision(b.root(), -1, {}, 0);
  } catch (const BudgetExceeded&) {
    r.exceeded = true;
  }
  r.nodes = b.count;
  r.decisions = b.decisions;
  return r;
}

}  // namespace gs::spot
