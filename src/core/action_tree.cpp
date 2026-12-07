#include "gpusolver/action_tree.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string_view>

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

// ---------------------------------------------------------------------------------------------------------
// Editable tree builder (used only when !config.edits.empty(); empty edit lists take Builder above verbatim)
// ---------------------------------------------------------------------------------------------------------

struct NodeOverrides {
  std::array<std::array<std::optional<std::vector<BetSize>>, 2>, kNumStreets> bet;
  std::array<std::array<std::optional<std::vector<BetSize>>, 2>, kNumStreets> raise;
  int street_cap = -2;  // -2 = inherit cfg.max_raises; >= 0 = cap on cap_street
  Street cap_street = Street::kFlop;
};

struct EditNode {
  TreeNode n;
  std::vector<uint32_t> children;
  State st;  // decision: own state; non-runout chance: next street's root decision state
  NodeOverrides ov;
};

bool is_canonical_action_step(std::string_view a) {
  if (a == "F" || a == "X" || a == "C") return true;
  return is_removable_action_token(a);
}

int32_t single_size_amount(const TreeConfig& cfg, const State& st, const BetSize& b, size_t edit_idx) {
  const int me = st.player, opp = 1 - me;
  const bool facing = st.bet[opp] > st.bet[me];
  const bool raise_only =
      b.kind == BetSize::Kind::kPrevBetRelative || (b.kind == BetSize::Kind::kConstant && b.count > 0);
  if (raise_only && !facing)
    throw TreeEditError(edit_idx, TreeEditError::Field::kSize,
                        "size \"" + to_string(b) + "\" is raise-only (node does not face a bet)");
  if (b.kind == BetSize::Kind::kConstant && b.count > 0 && st.num_raises >= b.count)
    throw TreeEditError(edit_idx, TreeEditError::Field::kSize,
                        "size \"" + to_string(b) + "\" per-size raise cap already reached at this node");
  const int32_t prev = facing ? st.bet[opp] : 0;
  const double pot_after_call = double(st.pot_start) + 2.0 * prev;
  const double stack_after_call = double(st.stack) - prev;
  const int32_t min_to = prev + std::max({st.last_raise, int32_t{1}, cfg.pio.min_bet});
  double to = 0;
  switch (b.kind) {
    case BetSize::Kind::kPotRelative:
      to = prev + std::round(b.value * pot_after_call);
      break;
    case BetSize::Kind::kPrevBetRelative:
      to = std::round(b.value * prev);
      break;
    case BetSize::Kind::kConstant:
      to = prev + b.value;
      break;
    case BetSize::Kind::kGeometric: {
      int n = b.count > 0 ? b.count : kNumStreets - street_index(st.street);
      if (facing) n -= st.num_raises;
      n = std::max(n, 1);
      const double ratio = (pot_after_call + 2.0 * stack_after_call) / pot_after_call;
      const double f = std::min((std::pow(ratio, 1.0 / n) - 1.0) / 2.0, b.value);
      to = prev + std::round(f * pot_after_call);
      break;
    }
    case BetSize::Kind::kAllIn:
      to = double(st.stack);
      break;
  }
  int32_t amt = to >= double(st.stack) ? st.stack : std::max(min_to, int32_t(to));
  if (amt >= st.stack) amt = st.stack;
  return amt;
}

class EditBuilder {
 public:
  EditBuilder(const TreeConfig& c, int64_t max_nodes = 0) : cfg_(c), max_nodes_(max_nodes) {}
  std::vector<EditNode> nodes;
  int64_t live_nodes = 0;

  void build_and_apply() {
    create_decision(root_state(cfg_), NodeOverrides{}, -1, {}, 0);
    for (size_t i = 0; i < cfg_.edits.size(); ++i) {
      apply_edit(cfg_.edits[i], i);
      compact_if_needed();
    }
  }

  // Extracts live reachable nodes in DFS order into RawNode array ready for canonical sorting.
  std::vector<RawNode> extract_live() const {
    std::vector<RawNode> out;
    out.reserve(size_t(live_nodes));
    std::function<uint32_t(uint32_t, int32_t)> dfs = [&](uint32_t old_id, int32_t new_parent) -> uint32_t {
      const EditNode& src = nodes[old_id];
      const uint32_t id = uint32_t(out.size());
      RawNode r;
      r.n = src.n;
      r.n.parent = new_parent;
      r.dfs = id;
      out.push_back(std::move(r));
      for (uint32_t ch : src.children) {
        const uint32_t cid = dfs(ch, int32_t(id));
        out[id].children.push_back(cid);
      }
      return id;
    };
    if (!nodes.empty()) dfs(0, -1);
    return out;
  }

  std::array<int64_t, kNumStreets> count_live_decisions() const {
    std::array<int64_t, kNumStreets> d{};
    std::function<void(uint32_t)> walk = [&](uint32_t id) {
      const EditNode& e = nodes[id];
      if (e.n.kind == NodeKind::kDecision) ++d[street_index(e.n.street)];
      for (uint32_t c : e.children) walk(c);
    };
    if (!nodes.empty()) walk(0);
    return d;
  }

 private:
  uint32_t add_node(NodeKind kind, Street street, int player, int32_t parent, Action action, uint16_t depth,
                    std::array<int32_t, 2> commit, const State& st, const NodeOverrides& ov) {
    if (max_nodes_ > 0 && live_nodes + 1 > max_nodes_) {
      live_nodes = max_nodes_ + 1;
      throw BudgetExceeded{};
    }
    ++live_nodes;
    EditNode e;
    e.n.kind = kind;
    e.n.street = street;
    e.n.player = uint8_t(player);
    e.n.parent = parent;
    e.n.action = action;
    e.n.depth = depth;
    e.n.commit = commit;
    e.st = st;
    e.ov = ov;
    const uint32_t id = uint32_t(nodes.size());
    nodes.push_back(std::move(e));
    if (parent >= 0) nodes[size_t(parent)].children.push_back(id);
    return id;
  }

  int64_t subtree_size(uint32_t id) const {
    int64_t s = 1;
    for (uint32_t c : nodes[id].children) s += subtree_size(c);
    return s;
  }

  void drop_children(uint32_t id) {
    for (uint32_t c : nodes[id].children) live_nodes -= subtree_size(c);
    nodes[id].children.clear();
  }

  void drop_child(uint32_t id, size_t pos) {
    live_nodes -= subtree_size(nodes[id].children[pos]);
    nodes[id].children.erase(nodes[id].children.begin() + std::ptrdiff_t(pos));
  }

  void compact_if_needed() {
    if (nodes.empty() || nodes.size() <= 65536 || nodes.size() <= size_t(std::max<int64_t>(live_nodes, 1)) * 3) return;
    std::vector<EditNode> fresh;
    fresh.reserve(size_t(live_nodes));
    std::function<uint32_t(uint32_t, int32_t)> copy = [&](uint32_t old_id, int32_t new_parent) -> uint32_t {
      const uint32_t nid = uint32_t(fresh.size());
      fresh.push_back(nodes[old_id]);
      fresh[nid].n.parent = new_parent;
      fresh[nid].children.clear();
      const std::vector<uint32_t> old_ch = nodes[old_id].children;
      for (uint32_t c : old_ch) {
        const uint32_t nc = copy(c, int32_t(nid));
        fresh[nid].children.push_back(nc);
      }
      return nid;
    };
    copy(0, -1);
    nodes = std::move(fresh);
  }

  uint32_t create_decision(const State& st, const NodeOverrides& ov, int32_t parent, Action action,
                           uint16_t depth) {
    const std::array<int32_t, 2> commit = {st.commit_before[0] + st.bet[0], st.commit_before[1] + st.bet[1]};
    const uint32_t id = add_node(NodeKind::kDecision, st.street, st.player, parent, action, depth, commit, st, ov);
    expand_decision(id);
    return id;
  }

  void expand_decision(uint32_t id) {
    // Copy state/overrides by value before mutating `nodes` (push_back may reallocate).
    const State st = nodes[id].st;
    const NodeOverrides ov = nodes[id].ov;
    const uint16_t depth = nodes[id].n.depth;
    const int me = st.player, opp = 1 - me;
    const std::array<int32_t, 2> commit = nodes[id].n.commit;
    const int s = street_index(st.street);
    const auto& opts = cfg_.sizes[s][me];
    const PioTreeOptions& pio = cfg_.pio;
    const uint16_t d1 = uint16_t(depth + 1);
    const bool facing = st.bet[opp] > st.bet[me];
    const int cap = (ov.street_cap != -2 && ov.cap_street == st.street) ? ov.street_cap : cfg_.max_raises[s];

    auto pick_bet = [&]() -> const std::vector<BetSize>& {
      if (ov.bet[s][me].has_value()) return *ov.bet[s][me];
      const auto& donk = cfg_.donk_sizes[s];
      const bool use_donk = me == 0 && st.street_root && st.donk_ok && donk.has_value();
      const auto& regular = use_donk ? *donk : opts.bet;
      if (pio.after_raise && st.raised && !regular.empty()) return pio.after_raise->bet;
      return regular;
    };
    auto pick_raise = [&]() -> const std::vector<BetSize>& {
      if (ov.raise[s][me].has_value()) return *ov.raise[s][me];
      if (pio.after_raise && st.raised && !opts.raise.empty()) return pio.after_raise->raise;
      return opts.raise;
    };

    if (facing) {
      add_node(NodeKind::kFold, st.street, me, int32_t(id), {ActionKind::kFold, 0}, d1, commit, st, ov);
      State call = st;
      call.bet[me] = st.bet[opp];
      end_street(call, ov, id, {ActionKind::kCall, 0}, d1, /*oop_called=*/me == 0);
      const bool no_3bet = pio.dont_3bet[s] && me == 1 && st.oop_checked && st.num_raises == 1;
      if (st.bet[opp] < st.stack && (cap < 0 || st.num_raises < cap) && !no_3bet) {
        std::vector<int32_t> amts = bet_amounts(cfg_, st.street, st.pot_start, st.stack, st.bet[opp],
                                                st.last_raise, st.num_raises, pick_raise(), me);
        if (pio.cap_allin && cap >= 0 && st.num_raises == cap - 1 && !amts.empty()) amts.assign(1, st.stack);
        for (int32_t amt : amts) bet(st, ov, id, amt, d1, true);
      }
    } else {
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
        create_decision(next, ov, int32_t(id), {ActionKind::kCheck, 0}, d1);
      } else if (!skip_check) {
        end_street(st, ov, id, {ActionKind::kCheck, 0}, d1, false);
      }
      if (!skip_bets) {
        std::vector<int32_t> amts = bet_amounts(cfg_, st.street, st.pot_start, st.stack, 0, 0, 0, pick_bet(), me);
        if (pio.cap_allin && cap == 0 && !amts.empty()) amts.assign(1, st.stack);
        for (int32_t amt : amts) bet(st, ov, id, amt, d1, false);
      }
    }
    const size_t nc = nodes[id].children.size();
    if (nc > size_t(kMaxActions))
      throw ExpandError{facing, "ActionTree: more than kMaxActions actions at node " + std::to_string(id)};
    if (nc == 0)
      throw ExpandError{facing, "ActionTree: no legal action at node " + std::to_string(id) +
                                    " (forced flop action without sizes?)"};
  }

  struct ExpandError : std::invalid_argument {
    bool facing = false;
    ExpandError(bool f, const std::string& m) : std::invalid_argument(m), facing(f) {}
  };

  void expand_chance(uint32_t id) {
    const State next = nodes[id].st;
    const NodeOverrides ov = nodes[id].ov;
    const uint16_t d1 = uint16_t(nodes[id].n.depth + 1);
    create_decision(next, ov, int32_t(id), {ActionKind::kDeal, 0}, d1);
  }

  void bet(const State& st, const NodeOverrides& ov, uint32_t parent, int32_t amt, uint16_t depth, bool raise) {
    const int me = st.player;
    State next = st;
    next.last_raise = amt - st.bet[1 - me];
    next.bet[me] = amt;
    next.num_raises += raise ? 1 : 0;
    next.raised = st.raised || raise;
    next.player = 1 - me;
    next.street_root = false;
    const ActionKind k = amt == st.stack ? ActionKind::kAllIn : raise ? ActionKind::kRaise : ActionKind::kBet;
    create_decision(next, ov, int32_t(parent), {k, amt}, depth);
  }

  void end_street(const State& st, const NodeOverrides& ov, uint32_t parent, Action action, uint16_t depth,
                  bool oop_called) {
    const int32_t b = st.bet[0];
    const std::array<int32_t, 2> commit = {st.commit_before[0] + b, st.commit_before[1] + b};
    if (st.street == Street::kRiver) {
      add_node(NodeKind::kShowdown, Street::kRiver, 0, int32_t(parent), action, depth, commit, st, ov);
      return;
    }
    const int32_t stack = st.stack - b;
    // Clear street-local raise_cap when moving to the next street.
    NodeOverrides next_ov = ov;
    next_ov.street_cap = -2;
    if (stack == 0) {
      const uint32_t chance =
          add_node(NodeKind::kChance, st.street, 0, int32_t(parent), action, depth, commit, st, next_ov);
      nodes[chance].n.runout = true;
      uint32_t at = chance;
      uint16_t d = depth;
      for (int s = street_index(st.street) + 1; s < kNumStreets - 1; ++s) {
        at = add_node(NodeKind::kChance, Street(s), 0, int32_t(at), {ActionKind::kDeal, 0}, ++d, commit, st, next_ov);
        nodes[at].n.runout = true;
      }
      add_node(NodeKind::kShowdown, Street::kRiver, 0, int32_t(at), {ActionKind::kDeal, 0}, ++d, commit, st, next_ov);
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
    const uint32_t chance =
        add_node(NodeKind::kChance, st.street, 0, int32_t(parent), action, depth, commit, next, next_ov);
    expand_chance(chance);
  }

  void sort_bet_children(uint32_t id) {
    auto& ch = nodes[id].children;
    auto is_bet = [&](uint32_t c) {
      const ActionKind k = nodes[c].n.action.kind;
      return k == ActionKind::kBet || k == ActionKind::kRaise || k == ActionKind::kAllIn;
    };
    auto first_bet = std::stable_partition(ch.begin(), ch.end(), [&](uint32_t c) { return !is_bet(c); });
    std::sort(first_bet, ch.end(),
              [&](uint32_t a, uint32_t b) { return nodes[a].n.action.amount < nodes[b].n.action.amount; });
  }

  uint32_t resolve_path(const std::string& path, size_t edit_idx) const {
    auto bad = [&](const std::string& m) { throw TreeEditError(edit_idx, TreeEditError::Field::kAt, m); };
    if (path.empty()) bad("empty path");
    if (path == "-") return 0;
    uint32_t cur = 0;
    size_t pos = 0;
    for (;;) {
      const size_t slash = path.find('/', pos);
      const std::string_view step =
          std::string_view(path).substr(pos, slash == std::string::npos ? std::string_view::npos : slash - pos);
      if (step.empty()) bad("empty step in path \"" + path + "\"");
      const EditNode& en = nodes[cur];
      if (step == "D*") {
        if (en.n.kind != NodeKind::kChance)
          bad("no chance node for \"D*\" in path \"" + path + "\"");
        cur = en.children[0];
      } else if (step[0] == 'D' && step.find(':') == std::string_view::npos) {
        bad("template paths use D* for chance steps, not \"" + std::string(step) + "\"");
      } else {
        int expected_player = -1;
        std::string_view act = step;
        if (const size_t colon = step.find(':'); colon != std::string_view::npos) {
          const std::string_view pre = step.substr(0, colon);
          act = step.substr(colon + 1);
          if (pre == "0")
            expected_player = 0;
          else if (pre == "1")
            expected_player = 1;
          else
            bad("malformed seat prefix in \"" + std::string(step) + "\"");
        }
        if (!is_canonical_action_step(act)) bad("malformed action step \"" + std::string(step) + "\"");
        if (en.n.kind != NodeKind::kDecision)
          bad(en.n.kind == NodeKind::kChance ? "expected D* at chance node in path \"" + path + "\""
                                             : "path continues past a terminal node: \"" + path + "\"");
        if (expected_player >= 0 && int(en.n.player) != expected_player)
          bad("seat prefix does not match acting player at \"" + std::string(step) + "\"");
        uint32_t found = UINT32_MAX;
        for (uint32_t c : en.children) {
          if (to_string(nodes[c].n.action) == act) {
            found = c;
            break;
          }
        }
        if (found == UINT32_MAX)
          bad("action \"" + std::string(act) + "\" does not exist in path \"" + path + "\"");
        cur = found;
      }
      if (slash == std::string::npos) break;
      pos = slash + 1;
    }
    return cur;
  }

  void apply_edit(const TreeEdit& edit, size_t edit_idx) {
    const uint32_t id = resolve_path(edit.at, edit_idx);
    switch (edit.op) {
      case TreeEdit::Op::kAddSize: {
        if (nodes[id].n.kind != NodeKind::kDecision)
          throw TreeEditError(edit_idx, TreeEditError::Field::kAt,
                              "add_size requires a decision node (\"" + edit.at + "\")");
        const State st = nodes[id].st;
        const NodeOverrides ov = nodes[id].ov;
        const uint16_t d1 = uint16_t(nodes[id].n.depth + 1);
        const int me = st.player, opp = 1 - me;
        const bool facing = st.bet[opp] > st.bet[me];
        if (facing && st.bet[opp] >= st.stack)
          throw TreeEditError(edit_idx, TreeEditError::Field::kAt,
                              "cannot add a size at \"" + edit.at + "\" (facing an all-in)");
        const int32_t amt = single_size_amount(cfg_, st, edit.size, edit_idx);
        const ActionKind k = amt == st.stack ? ActionKind::kAllIn : facing ? ActionKind::kRaise : ActionKind::kBet;
        const Action want{k, amt};
        for (uint32_t c : nodes[id].children)
          if (nodes[c].n.action == want) return;  // already present: idempotent no-op
        if (nodes[id].children.size() + 1 > size_t(kMaxActions))
          throw TreeEditError(edit_idx, TreeEditError::Field::kSize,
                              "adding \"" + to_string(want) + "\" at \"" + edit.at +
                                  "\" exceeds kMaxActions (" + std::to_string(kMaxActions) + ")");
        bet(st, ov, id, amt, d1, facing);
        sort_bet_children(id);
        return;
      }
      case TreeEdit::Op::kRemoveAction: {
        if (nodes[id].n.kind != NodeKind::kDecision)
          throw TreeEditError(edit_idx, TreeEditError::Field::kAt,
                              "remove_action requires a decision node (\"" + edit.at + "\")");
        size_t pos = nodes[id].children.size();
        for (size_t i = 0; i < nodes[id].children.size(); ++i) {
          if (to_string(nodes[nodes[id].children[i]].n.action) == edit.action) {
            pos = i;
            break;
          }
        }
        if (pos == nodes[id].children.size())
          throw TreeEditError(edit_idx, TreeEditError::Field::kAction,
                              "action \"" + edit.action + "\" does not exist at \"" + edit.at + "\"");
        if (nodes[id].children.size() <= 1)
          throw TreeEditError(edit_idx, TreeEditError::Field::kAction,
                              "removing \"" + edit.action + "\" at \"" + edit.at + "\" leaves no legal action");
        drop_child(id, pos);
        return;
      }
      case TreeEdit::Op::kReplaceSizes: {
        if (edit.scope == TreeEdit::Scope::kNode) {
          if (nodes[id].n.kind != NodeKind::kDecision)
            throw TreeEditError(edit_idx, TreeEditError::Field::kAt,
                                "replace_sizes with scope \"node\" requires a decision node (\"" + edit.at + "\")");
          const State st = nodes[id].st;
          const NodeOverrides ov = nodes[id].ov;
          const uint16_t d1 = uint16_t(nodes[id].n.depth + 1);
          const int me = st.player, opp = 1 - me, s = street_index(st.street);
          if ((edit.player >= 0 && edit.player != me) || !edit.streets[s]) return;
          const bool facing = st.bet[opp] > st.bet[me];
          const int cap = (ov.street_cap != -2 && ov.cap_street == st.street) ? ov.street_cap : cfg_.max_raises[s];
          const PioTreeOptions& pio = cfg_.pio;
          std::vector<int32_t> amts;
          TreeEditError::Field err_field = TreeEditError::Field::kBet;
          if (facing) {
            if (!edit.raise) return;
            err_field = TreeEditError::Field::kRaise;
            const bool no_3bet = pio.dont_3bet[s] && me == 1 && st.oop_checked && st.num_raises == 1;
            if (st.bet[opp] < st.stack && (cap < 0 || st.num_raises < cap) && !no_3bet) {
              amts = bet_amounts(cfg_, st.street, st.pot_start, st.stack, st.bet[opp], st.last_raise, st.num_raises,
                                 *edit.raise, me);
              if (pio.cap_allin && cap >= 0 && st.num_raises == cap - 1 && !amts.empty()) amts.assign(1, st.stack);
            }
          } else {
            if (!edit.bet) return;
            err_field = TreeEditError::Field::kBet;
            const bool forced_street = pio.force_flop != PioTreeOptions::ForceFlop::kNone &&
                                       cfg_.initial_street == Street::kFlop && st.street == Street::kFlop;
            const bool oop_bet = pio.force_flop == PioTreeOptions::ForceFlop::kOopBet;
            const bool skip_bets = forced_street && !oop_bet && me == 0;
            if (!skip_bets) {
              amts = bet_amounts(cfg_, st.street, st.pot_start, st.stack, 0, 0, 0, *edit.bet, me);
              if (pio.cap_allin && cap == 0 && !amts.empty()) amts.assign(1, st.stack);
            }
          }
          auto is_bet_kind = [](ActionKind k) {
            return k == ActionKind::kBet || k == ActionKind::kRaise || k == ActionKind::kAllIn;
          };
          size_t non_bet_count = 0;
          for (uint32_t c : nodes[id].children)
            if (!is_bet_kind(nodes[c].n.action.kind)) ++non_bet_count;
          if (non_bet_count + amts.size() == 0)
            throw TreeEditError(edit_idx, err_field,
                                "replace_sizes leaves no legal action at \"" + edit.at + "\"");
          if (non_bet_count + amts.size() > size_t(kMaxActions))
            throw TreeEditError(edit_idx, err_field,
                                "replace_sizes exceeds kMaxActions (" + std::to_string(kMaxActions) + ") at \"" +
                                    edit.at + "\"");
          // Drop bet/raise/all-in children whose amounts are no longer in `amts`.
          for (size_t i = nodes[id].children.size(); i-- > 0;) {
            const uint32_t c = nodes[id].children[i];
            if (!is_bet_kind(nodes[c].n.action.kind)) continue;
            if (std::find(amts.begin(), amts.end(), nodes[c].n.action.amount) == amts.end()) drop_child(id, i);
          }
          // Add new amounts not already present (their subtrees inherit `ov`, NOT this node-scoped edit).
          for (int32_t amt : amts) {
            bool exists = false;
            for (uint32_t c : nodes[id].children) {
              if (is_bet_kind(nodes[c].n.action.kind) && nodes[c].n.action.amount == amt) {
                exists = true;
                break;
              }
            }
            if (!exists) bet(st, ov, id, amt, d1, facing);
          }
          sort_bet_children(id);
          return;
        }
        // scope == kSubtree
        if (nodes[id].n.kind == NodeKind::kFold || nodes[id].n.kind == NodeKind::kShowdown)
          throw TreeEditError(edit_idx, TreeEditError::Field::kAt,
                              "cannot replace sizes at terminal node \"" + edit.at + "\"");
        if (nodes[id].n.kind == NodeKind::kChance && nodes[id].n.runout)
          throw TreeEditError(edit_idx, TreeEditError::Field::kAt,
                              "cannot replace sizes at all-in runout chance node \"" + edit.at + "\"");
        for (int s = 0; s < kNumStreets; ++s) {
          if (!edit.streets[s]) continue;
          for (int p = 0; p < 2; ++p) {
            if (edit.player >= 0 && edit.player != p) continue;
            if (edit.bet) nodes[id].ov.bet[s][p] = *edit.bet;
            if (edit.raise) nodes[id].ov.raise[s][p] = *edit.raise;
          }
        }
        drop_children(id);
        try {
          if (nodes[id].n.kind == NodeKind::kDecision)
            expand_decision(id);
          else
            expand_chance(id);
        } catch (const ExpandError& e) {
          const auto field =
              e.facing ? (edit.raise ? TreeEditError::Field::kRaise : TreeEditError::Field::kBet)
                       : (edit.bet ? TreeEditError::Field::kBet : TreeEditError::Field::kRaise);
          throw TreeEditError(edit_idx, field, e.what());
        } catch (const std::invalid_argument& e) {
          throw TreeEditError(edit_idx, edit.bet ? TreeEditError::Field::kBet : TreeEditError::Field::kRaise,
                              e.what());
        }
        return;
      }
      case TreeEdit::Op::kRaiseCap: {
        if (nodes[id].n.kind != NodeKind::kDecision)
          throw TreeEditError(edit_idx, TreeEditError::Field::kAt,
                              "raise_cap requires a decision node (\"" + edit.at + "\")");
        nodes[id].ov.street_cap = nodes[id].st.num_raises + edit.cap;
        nodes[id].ov.cap_street = nodes[id].st.street;
        drop_children(id);
        try {
          expand_decision(id);
        } catch (const std::invalid_argument& e) {
          throw TreeEditError(edit_idx, TreeEditError::Field::kCap, e.what());
        }
        return;
      }
    }
  }

  const TreeConfig& cfg_;
  int64_t max_nodes_ = 0;
};

}  // namespace

TreeCount count_tree_nodes(const TreeConfig& config, int64_t max_nodes) {
  config.validate();
  if (config.edits.empty()) {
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
  EditBuilder eb(config, max_nodes);
  TreeCount r;
  try {
    eb.build_and_apply();
  } catch (const BudgetExceeded&) {
    r.exceeded = true;
    r.nodes = max_nodes + 1;
    return r;
  }
  r.nodes = eb.live_nodes;
  r.decisions = eb.count_live_decisions();
  return r;
}

ActionTree::ActionTree(TreeConfig config) : config_(std::move(config)) {
  config_.validate();
  std::vector<RawNode> raw;
  if (config_.edits.empty()) {
    Builder b(config_);
    b.decision(root_state(config_), -1, {}, 0);
    raw = std::move(b.nodes);
  } else {
    EditBuilder eb(config_);
    eb.build_and_apply();
    raw = eb.extract_live();
  }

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

ActionTree ActionTree::from_stored(TreeConfig config, std::span<const StoredTreeNode> records) {
  auto bad = [](const std::string& m) { throw std::invalid_argument("ActionTree::from_stored: " + m); };
  if (config.starting_pot <= 0) bad("starting_pot must be > 0");
  if (config.effective_stack <= 0) bad("effective_stack must be > 0");
  if (int64_t(config.starting_pot) + 2 * int64_t(config.effective_stack) > (int64_t{1} << 30))
    bad("pot + stacks too large");
  if (!(config.rake_rate >= 0 && config.rake_rate <= 1)) bad("rake_rate must be in [0, 1]");
  if (!(config.rake_cap >= 0)) bad("rake_cap must be >= 0");
  if (records.empty()) bad("empty tree");
  if (records.size() > size_t(std::numeric_limits<uint32_t>::max())) bad("too many nodes");

  const size_t n = records.size();
  ActionTree tree;
  tree.config_ = std::move(config);
  tree.nodes_.resize(n);
  std::vector<std::vector<uint32_t>> ch(n);
  const int init_st = street_index(tree.config_.initial_street);

  auto order_key = [](const TreeNode& tn) {
    return std::array<int, 3>{int(tn.street), node_group(tn.kind), int(tn.depth)};
  };

  for (size_t i = 0; i < n; ++i) {
    const StoredTreeNode& r = records[i];
    const std::string at = "node " + std::to_string(i) + ": ";
    const int st = street_index(r.street);
    if (st < 0 || st >= kNumStreets || st < init_st) bad(at + "bad street");
    if (r.commit[0] < 0 || r.commit[0] > tree.config_.effective_stack || r.commit[1] < 0 ||
        r.commit[1] > tree.config_.effective_stack)
      bad(at + "commit out of [0, effective_stack]");
    if (int64_t(tree.config_.starting_pot) + int64_t(r.commit[0]) + int64_t(r.commit[1]) != int64_t(r.pot))
      bad(at + "pot does not equal starting_pot + commit[0] + commit[1]");

    switch (r.kind) {
      case NodeKind::kDecision:
        if (r.player > 1) bad(at + "decision actor must be 0 or 1");
        if (r.num_children < 1 || r.num_children > kMaxActions)
          bad(at + "decision num_children out of [1, kMaxActions]");
        if (r.runout) bad(at + "decision cannot have runout flag");
        break;
      case NodeKind::kChance:
        if (r.player != 0) bad(at + "chance node must have player 0");
        if (r.num_children != 1) bad(at + "chance node must have exactly 1 child");
        if (r.street == Street::kRiver) bad(at + "chance node cannot be on river");
        if (r.commit[0] != r.commit[1]) bad(at + "chance node commits must be equal");
        break;
      case NodeKind::kFold:
        if (r.player > 1) bad(at + "fold player must be 0 or 1");
        if (r.num_children != 0) bad(at + "fold terminal must have 0 children");
        if (r.runout) bad(at + "fold cannot have runout flag");
        if (r.action.kind != ActionKind::kFold || r.action.amount != 0) bad(at + "fold must have kFold action");
        break;
      case NodeKind::kShowdown:
        if (r.player != 0) bad(at + "showdown must have player 0");
        if (r.num_children != 0) bad(at + "showdown terminal must have 0 children");
        if (r.runout) bad(at + "showdown cannot have runout flag");
        if (r.street != Street::kRiver) bad(at + "showdown must be on river");
        if (r.commit[0] != r.commit[1]) bad(at + "showdown commits must be equal");
        break;
    }

    TreeNode tn;
    tn.kind = r.kind;
    tn.street = r.street;
    tn.player = r.player;
    tn.num_children = r.num_children;
    tn.runout = r.runout;
    tn.parent = r.parent;
    tn.action = r.action;
    tn.commit = r.commit;

    if (i == 0) {
      if (r.parent != -1 || r.child_index != 0xFF) bad("root must have parent -1 and child_index 0xFF");
      if (r.kind != NodeKind::kDecision || r.street != tree.config_.initial_street || r.player != 0)
        bad("root must be initial-street OOP decision");
      if (r.action.kind != ActionKind::kNone || r.action.amount != 0) bad("root action must be kNone");
      if (r.commit[0] != 0 || r.commit[1] != 0) bad("root commit must be 0");
      tn.depth = 0;
    } else {
      if (r.parent < 0 || size_t(r.parent) >= i) bad(at + "parent must precede child");
      const TreeNode& par = tree.nodes_[size_t(r.parent)];
      if (r.child_index >= par.num_children) bad(at + "child_index out of parent's range");
      if (par.depth == std::numeric_limits<uint16_t>::max()) bad(at + "depth overflow");
      tn.depth = uint16_t(par.depth + 1);
      if (par.kind == NodeKind::kChance) {
        if (r.action.kind != ActionKind::kDeal || r.action.amount != 0)
          bad(at + "child of chance node must have kDeal action");
        if (street_index(r.street) != street_index(par.street) + 1)
          bad(at + "child of chance node must advance street by 1");
        if (r.commit != par.commit) bad(at + "deal cannot change commit");
        if (par.runout) {
          if (r.street == Street::kRiver) {
            if (r.kind != NodeKind::kShowdown) bad(at + "river child of runout chance must be showdown");
          } else {
            if (r.kind != NodeKind::kChance || !r.runout)
              bad(at + "turn child of runout chance must be runout chance");
          }
        } else {
          if (r.kind != NodeKind::kDecision || r.player != 0)
            bad(at + "child of non-runout chance must be OOP decision");
        }
      } else if (par.kind == NodeKind::kDecision) {
        if (r.street != par.street) bad(at + "child of decision must stay on same street");
        const int act_p = par.player, opp_p = 1 - act_p;
        switch (r.action.kind) {
          case ActionKind::kFold:
            if (r.kind != NodeKind::kFold || r.player != act_p || r.commit != par.commit || r.action.amount != 0)
              bad(at + "bad fold transition");
            break;
          case ActionKind::kCheck:
            if (r.action.amount != 0 || r.commit != par.commit) bad(at + "bad check transition");
            if (act_p == 0) {
              if (r.kind != NodeKind::kDecision || r.player != 1) bad(at + "OOP check must lead to IP decision");
            } else {
              const NodeKind expect = r.street == Street::kRiver ? NodeKind::kShowdown : NodeKind::kChance;
              if (r.kind != expect || r.runout) bad(at + "IP check must end street");
            }
            break;
          case ActionKind::kCall: {
            const NodeKind expect = r.street == Street::kRiver ? NodeKind::kShowdown : NodeKind::kChance;
            const bool expect_runout = r.street != Street::kRiver && r.commit[0] == tree.config_.effective_stack;
            if (r.action.amount != 0 || r.kind != expect || r.runout != expect_runout ||
                r.commit[0] != r.commit[1] || r.commit[act_p] <= par.commit[act_p] ||
                r.commit[opp_p] != par.commit[opp_p])
              bad(at + "bad call transition");
            break;
          }
          case ActionKind::kBet:
          case ActionKind::kRaise:
          case ActionKind::kAllIn:
            if (r.kind != NodeKind::kDecision || r.player != opp_p || r.action.amount <= 0 ||
                r.action.amount > tree.config_.effective_stack || r.commit[act_p] <= par.commit[act_p] ||
                r.commit[opp_p] != par.commit[opp_p])
              bad(at + "bad bet/raise/all-in transition");
            break;
          default:
            bad(at + "invalid action kind below decision");
        }
      } else {
        bad(at + "terminal cannot have children");
      }
      if (order_key(tn) < order_key(tree.nodes_[i - 1]))
        bad(at + "nodes must be ordered by (street, group, depth)");
      if (ch[size_t(r.parent)][r.child_index] != UINT32_MAX) bad(at + "duplicate child_index");
      ch[size_t(r.parent)][r.child_index] = uint32_t(i);
    }

    ch[i].assign(r.num_children, UINT32_MAX);
    tree.nodes_[i] = tn;
    tree.counts_[st][int(tn.kind)]++;
    tree.max_depth_ = std::max<int>(tree.max_depth_, tn.depth);
  }

  tree.child_ids_.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    tree.nodes_[i].first_child = uint32_t(tree.child_ids_.size());
    for (uint32_t c : ch[i]) {
      if (c == UINT32_MAX) bad("node " + std::to_string(i) + ": missing child");
      tree.child_ids_.push_back(c);
    }
    if (tree.nodes_[i].kind == NodeKind::kDecision) {
      for (size_t a = 0; a < ch[i].size(); ++a) {
        for (size_t b = a + 1; b < ch[i].size(); ++b) {
          if (tree.nodes_[ch[i][a]].action == tree.nodes_[ch[i][b]].action)
            bad("node " + std::to_string(i) + ": duplicate child action");
        }
      }
    }
  }
  return tree;
}

TreeSummary describe_tree(const ActionTree& tree) {
  TreeSummary out;
  out.total_nodes = int64_t(tree.size());
  out.max_depth = tree.max_depth();
  for (int s = 0; s < kNumStreets; ++s) out.decisions[s] = tree.count(Street(s), NodeKind::kDecision);
  out.nodes.reserve(tree.size());
  auto join = [](const std::string& base, const std::string& step) {
    return base == "-" ? step : base + "/" + step;
  };
  std::function<void(uint32_t, const std::string&, int32_t, int32_t)> visit =
      [&](uint32_t id, const std::string& path, int32_t parent_idx, int32_t idx_in_parent) {
        const TreeNode& n = tree.node(id);
        TreeNodeSummary s;
        s.id = id;
        s.parent = parent_idx;
        s.index_in_parent = idx_in_parent;
        s.kind = n.kind;
        s.street = n.street;
        s.player = n.player;
        s.depth = n.depth;
        s.runout = n.runout;
        s.pot = tree.pot(id);
        s.commit = n.commit;
        s.path = path;
        const auto ch = tree.children(id);
        if (n.kind == NodeKind::kDecision) {
          s.actions.reserve(ch.size());
          for (uint32_t c : ch) s.actions.push_back(tree.node(c).action);
        }
        const int32_t self = int32_t(out.nodes.size());
        out.nodes.push_back(std::move(s));
        for (size_t a = 0; a < ch.size(); ++a) {
          const Action& act = tree.node(ch[a]).action;
          const std::string step = act.kind == ActionKind::kDeal ? "D*" : to_string(act);
          visit(ch[a], join(path, step), self, int32_t(a));
        }
      };
  if (tree.size() > 0) visit(0, "-", -1, -1);
  return out;
}

TreeSummary describe_tree(const TreeConfig& config) {
  const ActionTree tree(config);
  return describe_tree(tree);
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
