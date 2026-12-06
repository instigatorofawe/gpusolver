#include "gpusolver/action_tree.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace gs {

std::string to_string(const Action& a) {
  switch (a.kind) {
    case ActionKind::kNone:
      return "";
    case ActionKind::kDeal:
      return "/";
    case ActionKind::kFold:
      return "F";
    case ActionKind::kCheck:
      return "X";
    case ActionKind::kCall:
      return "C";
    case ActionKind::kBet:
      return "B" + std::to_string(a.amount);
    case ActionKind::kRaise:
      return "R" + std::to_string(a.amount);
    case ActionKind::kAllIn:
      return "A" + std::to_string(a.amount);
  }
  return "?";
}

std::vector<int32_t> bet_amounts(const TreeConfig& cfg, Street street, int32_t pot_start, int32_t stack,
                                 int32_t prev, int32_t last_raise, int num_raises,
                                 const std::vector<BetSize>& sizes, int player) {
  // Everything is measured "after the bettor calls": pot P' and stack behind S'. For an opening bet
  // (prev == 0) these are just the current pot and stack.
  const double pot_after_call = double(pot_start) + 2.0 * prev;
  const double stack_after_call = double(stack) - prev;
  const bool raise = prev > 0;
  // Min bet 1 chip (or Pio's minimum bet), min raise = last raise.
  const int32_t min_to = prev + std::max({last_raise, int32_t{1}, cfg.pio.min_bet});

  // Force all-in when the SPR after the opponent calls would be <= threshold t, i.e. when the stack left,
  // stack - amt, is <= t x (pot_start + 2 amt) rounded to whole chips (the rounding matches
  // postflop-solver; black-box verified).
  const double t = cfg.force_allin_threshold;
  auto forced = [&](int32_t amt) {
    return t > 0 && double(stack - amt) <= std::round(t * (double(pot_start) + 2.0 * amt));
  };

  // Pio all-in threshold: the bettor's total since the root (both players committed effective_stack - stack
  // before this street) would exceed the fraction of the starting stack.
  const std::optional<double>& thr = cfg.pio.allin_threshold;
  const double eff = double(cfg.effective_stack);
  auto over_threshold = [&](int32_t amt) {
    return thr && double(cfg.effective_stack - stack) + double(amt) > *thr * eff + 1e-9 * eff;
  };

  std::vector<int32_t> out;
  auto push = [&](double to) {  // `to` already rounded; clamp to [min_to, stack]
    int32_t amt = to >= double(stack) ? stack : std::max(min_to, int32_t(to));
    if (amt >= stack || forced(amt) || over_threshold(amt)) amt = stack;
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
        if (b.count > 0 && num_raises >= b.count) break;  // per-size raise cap
        push(prev + b.value);
        break;
      case BetSize::Kind::kGeometric: {
        int n = b.count > 0 ? b.count : kNumStreets - street_index(street);
        if (raise) n -= num_raises;
        n = std::max(n, 1);  // one street left: the all-in fraction S'/P' (still subject to the cap)
        const double ratio = (pot_after_call + 2.0 * stack_after_call) / pot_after_call;
        const double f = std::min((std::pow(ratio, 1.0 / n) - 1.0) / 2.0, b.value);
        push(prev + std::round(f * pot_after_call));
        break;
      }
      case BetSize::Kind::kAllIn:
        push(double(stack));
        break;
    }
  }
  // Pio "Add all-in": only where the player has a size here, and only if the all-in (over the call) is less
  // than add_allin_max_pot x P'.
  if (cfg.pio.add_allin[street_index(street)][player] && !out.empty() &&
      double(stack - prev) < cfg.pio.add_allin_max_pot * pot_after_call)
    out.push_back(stack);
  // Add all-in when it is at most `add_allin_threshold` x P' over the call; the boundary amount is rounded
  // like a pot-relative size (black-box verified against postflop-solver).
  if (cfg.add_allin_threshold > 0 &&
      double(stack) <= prev + std::round(cfg.add_allin_threshold * pot_after_call))
    out.push_back(stack);

  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());

  if (cfg.merging_threshold > 0 && out.size() > 1) {
    // PioSOLVER-style: keep the largest size X (as a fraction of P'), drop every smaller size Y with
    // (1 + X) / (1 + Y) <= 1 + threshold, then continue from the next kept size. Exact ties are merged
    // (postflop-solver documents '<' but merges ties in black-box tests; sizes on a 5% grid tie often).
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

namespace {

struct RawNode {
  TreeNode n;
  std::vector<uint32_t> children;
  uint32_t dfs = 0;
};

struct State {
  Street street = Street::kFlop;
  int player = 0;
  int32_t pot_start = 0;  // pot at the start of the street
  int32_t stack = 0;      // chips behind at the start of the street
  std::array<int32_t, 2> bet{};
  std::array<int32_t, 2> commit_before{};
  int32_t last_raise = 0;
  int num_raises = 0;
  bool street_root = true;
  bool donk_ok = false;      // previous street ended with OOP calling
  bool oop_checked = false;  // OOP checked at this street's root (Pio "don't 3-bet")
  bool raised = false;       // a raise was made since the root (Pio "one size after a raise")
};

// Thrown by a counting Builder once it passes its node budget.
struct BudgetExceeded {};

class Builder {
 public:
  explicit Builder(const TreeConfig& c) : cfg_(c) {}
  // Counting mode (count_tree_nodes): no node is stored; the builder only counts and stops (BudgetExceeded)
  // once the count passes `max_nodes`.
  Builder(const TreeConfig& c, int64_t max_nodes) : cfg_(c), store_(false), max_nodes_(max_nodes) {}
  std::vector<RawNode> nodes;
  int64_t count = 0;
  std::array<int64_t, kNumStreets> decisions{};

  uint32_t add(NodeKind kind, Street street, int player, int32_t parent, Action action, uint16_t depth,
               std::array<int32_t, 2> commit) {
    if (!store_) {
      if (++count > max_nodes_) throw BudgetExceeded{};
      if (kind == NodeKind::kDecision) ++decisions[street_index(street)];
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
    const uint32_t id = uint32_t(nodes.size());
    r.dfs = id;
    nodes.push_back(std::move(r));
    if (parent >= 0) nodes[parent].children.push_back(id);
    return id;
  }

  void decision(const State& st, int32_t parent, Action action, uint16_t depth) {
    const int me = st.player, opp = 1 - me;
    const std::array<int32_t, 2> commit = {st.commit_before[0] + st.bet[0], st.commit_before[1] + st.bet[1]};
    const uint32_t id = add(NodeKind::kDecision, st.street, me, parent, action, depth, commit);
    const int s = street_index(st.street);
    const auto& opts = cfg_.sizes[s][me];
    const PioTreeOptions& pio = cfg_.pio;
    const uint16_t d1 = uint16_t(depth + 1);
    const bool facing = st.bet[opp] > st.bet[me];
    const int cap = cfg_.max_raises[s];
    size_t num_children = 0;  // direct children added below (each call adds exactly one child of `id`)
    // Pio "one size after a raise": replaces a non-empty regular list once a raise was made.
    auto pick = [&](const std::vector<BetSize>& regular, bool raise) -> const std::vector<BetSize>& {
      if (pio.after_raise && st.raised && !regular.empty())
        return raise ? pio.after_raise->raise : pio.after_raise->bet;
      return regular;
    };

    if (facing) {
      add(NodeKind::kFold, st.street, me, int32_t(id), {ActionKind::kFold, 0}, d1, commit);
      State call = st;
      call.bet[me] = st.bet[opp];
      end_street(call, id, {ActionKind::kCall, 0}, d1, /*oop_called=*/me == 0);
      num_children += 2;
      // Pio "don't 3-bet": IP facing OOP's raise after OOP check, IP bet.
      const bool no_3bet = pio.dont_3bet[s] && me == 1 && st.oop_checked && st.num_raises == 1;
      if (st.bet[opp] < st.stack && (cap < 0 || st.num_raises < cap) && !no_3bet) {
        std::vector<int32_t> amts = bet_amounts(cfg_, st.street, st.pot_start, st.stack, st.bet[opp],
                                                st.last_raise, st.num_raises, pick(opts.raise, true), me);
        // Pio NL cap mode: the last allowed raise is all-in.
        if (pio.cap_allin && cap >= 0 && st.num_raises == cap - 1 && !amts.empty()) amts.assign(1, st.stack);
        for (int32_t amt : amts) bet(st, id, amt, d1, true);
        num_children += amts.size();
      }
    } else {
      // Pio "force flop actions" (flop-rooted trees, flop only).
      const bool forced_street = pio.force_flop != PioTreeOptions::ForceFlop::kNone &&
                                 cfg_.initial_street == Street::kFlop && st.street == Street::kFlop;
      const bool oop_bet = pio.force_flop == PioTreeOptions::ForceFlop::kOopBet;
      const bool skip_check = forced_street && (oop_bet ? me == 0 : me == 1);
      const bool skip_bets = forced_street && !oop_bet && me == 0;
      if (!skip_check && me == 0) {
        State next = st;
        next.player = 1;
        next.street_root = false;
        next.oop_checked = true;
        decision(next, int32_t(id), {ActionKind::kCheck, 0}, d1);
        ++num_children;
      } else if (!skip_check) {
        end_street(st, id, {ActionKind::kCheck, 0}, d1, false);
        ++num_children;
      }
      const auto& donk = cfg_.donk_sizes[s];
      const bool use_donk = me == 0 && st.street_root && st.donk_ok && donk.has_value();
      if (!skip_bets) {
        std::vector<int32_t> amts = bet_amounts(cfg_, st.street, st.pot_start, st.stack, 0, 0, 0,
                                                pick(use_donk ? *donk : opts.bet, false), me);
        // Pio NL cap mode with a cap of one bet: the opening bet is all-in.
        if (pio.cap_allin && cap == 0 && !amts.empty()) amts.assign(1, st.stack);
        for (int32_t amt : amts) bet(st, id, amt, d1, false);
        num_children += amts.size();
      }
    }
    if (num_children > size_t(kMaxActions))
      throw std::invalid_argument("ActionTree: more than kMaxActions actions at node " + std::to_string(id));
    if (num_children == 0)
      throw std::invalid_argument("ActionTree: no legal action at node " + std::to_string(id) +
                                  " (forced flop action without sizes?)");
  }

  void bet(const State& st, uint32_t parent, int32_t amt, uint16_t depth, bool raise) {
    const int me = st.player;
    State next = st;
    next.last_raise = amt - st.bet[1 - me];
    next.bet[me] = amt;
    next.num_raises += raise ? 1 : 0;
    next.raised = st.raised || raise;
    next.player = 1 - me;
    next.street_root = false;
    const ActionKind k = amt == st.stack ? ActionKind::kAllIn : raise ? ActionKind::kRaise : ActionKind::kBet;
    decision(next, int32_t(parent), {k, amt}, depth);
  }

  // Both players have matched st.bet; close the street.
  void end_street(const State& st, uint32_t parent, Action action, uint16_t depth, bool oop_called) {
    const int32_t b = st.bet[0];
    const std::array<int32_t, 2> commit = {st.commit_before[0] + b, st.commit_before[1] + b};
    if (st.street == Street::kRiver) {
      add(NodeKind::kShowdown, Street::kRiver, 0, int32_t(parent), action, depth, commit);
      return;
    }
    const int32_t stack = st.stack - b;
    const uint32_t chance = add(NodeKind::kChance, st.street, 0, int32_t(parent), action, depth, commit);
    if (stack == 0) {  // all-in: deal the remaining cards, then show down on the river
      if (store_) nodes[chance].n.runout = true;
      uint32_t at = chance;
      uint16_t d = depth;
      for (int s = street_index(st.street) + 1; s < kNumStreets - 1; ++s) {
        at = add(NodeKind::kChance, Street(s), 0, int32_t(at), {ActionKind::kDeal, 0}, ++d, commit);
        if (store_) nodes[at].n.runout = true;
      }
      add(NodeKind::kShowdown, Street::kRiver, 0, int32_t(at), {ActionKind::kDeal, 0}, ++d, commit);
      return;
    }
    State next;
    next.street = Street(street_index(st.street) + 1);
    next.player = 0;
    next.pot_start = st.pot_start + 2 * b;
    next.stack = stack;
    next.commit_before = commit;
    next.donk_ok = oop_called;
    next.raised = st.raised;
    decision(next, int32_t(chance), {ActionKind::kDeal, 0}, uint16_t(depth + 1));
  }

 private:
  const TreeConfig& cfg_;
  bool store_ = true;
  int64_t max_nodes_ = 0;
};

State root_state(const TreeConfig& c) {
  State root;
  root.street = c.initial_street;
  root.pot_start = c.starting_pot;
  root.stack = c.effective_stack;
  return root;
}

}  // namespace

TreeCount count_tree_nodes(const TreeConfig& config, int64_t max_nodes) {
  config.validate();
  Builder b(config, max_nodes);
  TreeCount r;
  try {
    b.decision(root_state(config), -1, {}, 0);
  } catch (const BudgetExceeded&) {
    r.exceeded = true;
  }
  r.nodes = b.count;
  r.decisions = b.decisions;
  return r;
}

ActionTree::ActionTree(TreeConfig config) : config_(std::move(config)) {
  config_.validate();
  Builder b(config_);
  b.decision(root_state(config_), -1, {}, 0);

  auto& raw = b.nodes;
  std::vector<uint32_t> order(raw.size());
  std::iota(order.begin(), order.end(), 0u);
  std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t c) {
    const TreeNode &x = raw[a].n, &y = raw[c].n;
    auto key = [](const TreeNode& n) {
      return std::array<int, 3>{int(n.street), node_group(n.kind), int(n.depth)};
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
    TreeNode n = r.n;
    n.parent = r.n.parent < 0 ? -1 : int32_t(new_id[r.n.parent]);
    n.first_child = uint32_t(child_ids_.size());
    n.num_children = uint8_t(r.children.size());
    for (uint32_t c : r.children) child_ids_.push_back(new_id[c]);
    nodes_[i] = n;
    counts_[street_index(n.street)][int(n.kind)]++;
    max_depth_ = std::max<int>(max_depth_, n.depth);
  }
}

int ActionTree::count(NodeKind k) const {
  int c = 0;
  for (const auto& s : counts_) c += s[int(k)];
  return c;
}

double ActionTree::payoff(uint32_t i, int player) const {
  const TreeNode& n = nodes_[i];
  const double half = 0.5 * config_.starting_pot;
  switch (n.kind) {
    case NodeKind::kFold:
      return (player == n.player ? -1.0 : 1.0) * (half + n.commit[n.player]);
    case NodeKind::kShowdown:
      return half + n.commit[0];
    default:
      throw std::logic_error("ActionTree::payoff: not a terminal node");
  }
}

std::string ActionTree::line(uint32_t i) const {
  std::vector<std::string> parts;
  for (int32_t at = int32_t(i); at >= 0 && nodes_[at].parent >= 0; at = nodes_[at].parent)
    parts.push_back(to_string(nodes_[at].action));
  std::string s;
  for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
    if (!s.empty()) s += ' ';
    s += *it;
  }
  return s;
}

}  // namespace gs
