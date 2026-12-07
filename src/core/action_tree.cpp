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
  bool operator==(const NodeOverrides&) const = default;
};

struct ExpandError : std::invalid_argument {
  bool facing = false;
  ExpandError(bool f, const std::string& m) : std::invalid_argument(m), facing(f) {}
};

bool is_canonical_action_step(std::string_view a) {
  if (a == "F" || a == "X" || a == "C") return true;
  return is_removable_action_token(a);
}

int effective_cap(const TreeConfig& cfg, const NodeOverrides* ov, Street street) {
  if (ov && ov->street_cap != -2 && ov->cap_street == street) return ov->street_cap;
  return cfg.max_raises[street_index(street)];
}

const std::vector<BetSize>& pick_bet_sizes(const TreeConfig& cfg, const State& st, const NodeOverrides* ov) {
  const int s = street_index(st.street);
  const int me = st.player;
  if (ov && ov->bet[s][me].has_value()) return *ov->bet[s][me];
  const auto& donk = cfg.donk_sizes[s];
  const bool use_donk = me == 0 && st.street_root && st.donk_ok && donk.has_value();
  const auto& regular = use_donk ? *donk : cfg.sizes[s][me].bet;
  if (cfg.pio.after_raise && st.raised && !regular.empty()) return cfg.pio.after_raise->bet;
  return regular;
}

const std::vector<BetSize>& pick_raise_sizes(const TreeConfig& cfg, const State& st, const NodeOverrides* ov) {
  const int s = street_index(st.street);
  const int me = st.player;
  if (ov && ov->raise[s][me].has_value()) return *ov->raise[s][me];
  const auto& regular = cfg.sizes[s][me].raise;
  if (cfg.pio.after_raise && st.raised && !regular.empty()) return cfg.pio.after_raise->raise;
  return regular;
}

State bet_child_state(const State& st, int32_t amt, bool raise, ActionKind& kind_out) {
  const int me = st.player;
  State next = st;
  next.last_raise = amt - st.bet[1 - me];
  next.bet[me] = amt;
  next.num_raises += raise ? 1 : 0;
  next.raised = st.raised || raise;
  next.player = 1 - me;
  next.street_root = false;
  kind_out = amt == st.stack ? ActionKind::kAllIn : raise ? ActionKind::kRaise : ActionKind::kBet;
  return next;
}

State next_street_state(const State& st, bool oop_called) {
  const int32_t b = st.bet[0];
  const std::array<int32_t, 2> commit = {st.commit_before[0] + b, st.commit_before[1] + b};
  State next;
  next.street = Street(street_index(st.street) + 1);
  next.player = 0;
  next.pot_start = st.pot_start + 2 * b;
  next.stack = st.stack - b;
  next.commit_before = commit;
  next.donk_ok = oop_called;
  next.raised = st.raised;
  return next;
}

// Computes the single target street commitment for `add_size`, subject to the same all-in, raise-cap,
// don't-3bet, force-flop, and min-bet/min-raise rules as a size in the node's size list (m1).
int32_t single_size_amount(const TreeConfig& cfg, const State& st, int cap, const BetSize& b, size_t edit_idx,
                           const std::string& at_path) {
  const int me = st.player, opp = 1 - me;
  const int s = street_index(st.street);
  const bool facing = st.bet[opp] > st.bet[me];
  const PioTreeOptions& pio = cfg.pio;

  if (facing) {
    if (st.bet[opp] >= st.stack)
      throw TreeEditError(edit_idx, TreeEditError::Field::kAt,
                          "cannot add a size at \"" + at_path + "\" (facing an all-in)");
    if (cap >= 0 && st.num_raises >= cap)
      throw TreeEditError(edit_idx, TreeEditError::Field::kAt,
                          "cannot add a raise at \"" + at_path + "\" (raise cap reached)");
    const bool no_3bet = pio.dont_3bet[s] && me == 1 && st.oop_checked && st.num_raises == 1;
    if (no_3bet)
      throw TreeEditError(edit_idx, TreeEditError::Field::kAt,
                          "cannot add a raise at \"" + at_path + "\" (blocked by don't 3-bet)");
  } else {
    const bool forced_street = pio.force_flop != PioTreeOptions::ForceFlop::kNone &&
                               cfg.initial_street == Street::kFlop && st.street == Street::kFlop;
    const bool oop_bet = pio.force_flop == PioTreeOptions::ForceFlop::kOopBet;
    if (forced_street && !oop_bet && me == 0)
      throw TreeEditError(edit_idx, TreeEditError::Field::kAt,
                          "cannot add a bet at \"" + at_path + "\" (blocked by force_flop)");
  }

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
  const int32_t min_to = prev + std::max({st.last_raise, int32_t{1}, pio.min_bet});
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
      int n = b.count > 0 ? b.count : kNumStreets - s;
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

  const double t = cfg.force_allin_threshold;
  auto forced = [&](int32_t amt) {
    return t > 0 && double(st.stack - amt) <= std::round(t * (double(st.pot_start) + 2.0 * amt));
  };
  const std::optional<double>& thr = pio.allin_threshold;
  const double eff = double(cfg.effective_stack);
  auto over_threshold = [&](int32_t amt) {
    return thr && double(cfg.effective_stack - st.stack) + double(amt) > *thr * eff + 1e-9 * eff;
  };

  int32_t amt = to >= double(st.stack) ? st.stack : std::max(min_to, int32_t(to));
  if (amt >= st.stack || forced(amt) || over_threshold(amt)) amt = st.stack;
  // Pio NL cap mode: the last allowed raise (or opening bet when cap == 0) is all-in.
  if (pio.cap_allin && cap >= 0 && ((facing && st.num_raises == cap - 1) || (!facing && cap == 0)))
    amt = st.stack;
  return amt;
}

// Zero-allocation subtree counter / RawNode emitter for unexpanded subtrees of SparseEditBuilder.
// Identical semantics to Builder (with optional read-only NodeOverrides passed by const pointer).
class FastSubtreeWalker {
 public:
  FastSubtreeWalker(const TreeConfig& cfg, int64_t max_nodes) : cfg_(cfg), max_nodes_(max_nodes) {}
  FastSubtreeWalker(const TreeConfig& cfg, std::vector<RawNode>* out) : cfg_(cfg), out_(out) {}

  int64_t count = 0;
  std::array<int64_t, kNumStreets> decisions{};

  uint32_t add(NodeKind kind, Street street, int player, int32_t parent, Action action, uint16_t depth,
               std::array<int32_t, 2> commit, bool runout = false) {
    if (!out_) {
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
    r.n.runout = runout;
    const uint32_t id = uint32_t(out_->size());
    r.dfs = id;
    out_->push_back(std::move(r));
    if (parent >= 0) (*out_)[size_t(parent)].children.push_back(id);
    return id;
  }

  void decision(const State& st, const NodeOverrides* ov, int32_t parent, Action action, uint16_t depth) {
    const int me = st.player, opp = 1 - me;
    const std::array<int32_t, 2> commit = {st.commit_before[0] + st.bet[0], st.commit_before[1] + st.bet[1]};
    const uint32_t id = add(NodeKind::kDecision, st.street, me, parent, action, depth, commit);
    const int s = street_index(st.street);
    const PioTreeOptions& pio = cfg_.pio;
    const uint16_t d1 = uint16_t(depth + 1);
    const bool facing = st.bet[opp] > st.bet[me];
    const int cap = effective_cap(cfg_, ov, st.street);
    size_t num_children = 0;

    if (facing) {
      add(NodeKind::kFold, st.street, me, int32_t(id), {ActionKind::kFold, 0}, d1, commit);
      State call = st;
      call.bet[me] = st.bet[opp];
      end_street(call, ov, id, {ActionKind::kCall, 0}, d1, /*oop_called=*/me == 0);
      num_children += 2;
      const bool no_3bet = pio.dont_3bet[s] && me == 1 && st.oop_checked && st.num_raises == 1;
      if (st.bet[opp] < st.stack && (cap < 0 || st.num_raises < cap) && !no_3bet) {
        std::vector<int32_t> amts = bet_amounts(cfg_, st.street, st.pot_start, st.stack, st.bet[opp],
                                                st.last_raise, st.num_raises, pick_raise_sizes(cfg_, st, ov), me);
        if (pio.cap_allin && cap >= 0 && st.num_raises == cap - 1 && !amts.empty()) amts.assign(1, st.stack);
        for (int32_t amt : amts) bet(st, ov, id, amt, d1, true);
        num_children += amts.size();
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
        decision(next, ov, int32_t(id), {ActionKind::kCheck, 0}, d1);
        ++num_children;
      } else if (!skip_check) {
        end_street(st, ov, id, {ActionKind::kCheck, 0}, d1, false);
        ++num_children;
      }
      if (!skip_bets) {
        std::vector<int32_t> amts =
            bet_amounts(cfg_, st.street, st.pot_start, st.stack, 0, 0, 0, pick_bet_sizes(cfg_, st, ov), me);
        if (pio.cap_allin && cap == 0 && !amts.empty()) amts.assign(1, st.stack);
        for (int32_t amt : amts) bet(st, ov, id, amt, d1, false);
        num_children += amts.size();
      }
    }
    if (num_children > size_t(kMaxActions))
      throw ExpandError{facing, "ActionTree: more than kMaxActions actions at node " + std::to_string(id)};
    if (num_children == 0)
      throw ExpandError{facing, "ActionTree: no legal action at node " + std::to_string(id) +
                                    " (forced flop action without sizes?)"};
  }

  void runout_chain(Street start_street, std::array<int32_t, 2> commit, int32_t parent, Action action,
                    uint16_t depth) {
    uint32_t at = add(NodeKind::kChance, start_street, 0, parent, action, depth, commit, true);
    uint16_t d = depth;
    for (int s = street_index(start_street) + 1; s < kNumStreets - 1; ++s)
      at = add(NodeKind::kChance, Street(s), 0, int32_t(at), {ActionKind::kDeal, 0}, ++d, commit, true);
    add(NodeKind::kShowdown, Street::kRiver, 0, int32_t(at), {ActionKind::kDeal, 0}, ++d, commit, false);
  }

  void chance_subtree(const TreeNode& n, const State& next_st, const NodeOverrides* ov, int32_t parent) {
    if (n.runout) {
      runout_chain(n.street, n.commit, parent, n.action, n.depth);
      return;
    }
    const uint32_t ch = add(NodeKind::kChance, n.street, 0, parent, n.action, n.depth, n.commit, false);
    decision(next_st, ov, int32_t(ch), {ActionKind::kDeal, 0}, uint16_t(n.depth + 1));
  }

 private:
  void bet(const State& st, const NodeOverrides* ov, uint32_t parent, int32_t amt, uint16_t depth, bool raise) {
    ActionKind k = ActionKind::kBet;
    const State next = bet_child_state(st, amt, raise, k);
    decision(next, ov, int32_t(parent), {k, amt}, depth);
  }

  void end_street(const State& st, const NodeOverrides* ov, uint32_t parent, Action action, uint16_t depth,
                  bool oop_called) {
    const int32_t b = st.bet[0];
    const std::array<int32_t, 2> commit = {st.commit_before[0] + b, st.commit_before[1] + b};
    if (st.street == Street::kRiver) {
      add(NodeKind::kShowdown, Street::kRiver, 0, int32_t(parent), action, depth, commit);
      return;
    }
    const int32_t stack = st.stack - b;
    if (stack == 0) {
      runout_chain(st.street, commit, int32_t(parent), action, depth);
      return;
    }
    const uint32_t ch = add(NodeKind::kChance, st.street, 0, int32_t(parent), action, depth, commit, false);
    // Note: street only advances, so ov->cap_street == next.street is automatically false for any earlier street cap.
    decision(next_street_state(st, oop_called), ov, int32_t(ch), {ActionKind::kDeal, 0}, uint16_t(depth + 1));
  }

  const TreeConfig& cfg_;
  int64_t max_nodes_ = 0;
  std::vector<RawNode>* out_ = nullptr;
};

struct SparseNode {
  TreeNode n;
  State st;  // decision: own state; non-runout chance: next street's root decision state
  uint32_t ov_id = 0;
  int32_t origin_edit = -1;
  TreeEditError::Field origin_field = TreeEditError::Field::kEdit;
  bool expanded = false;
  std::vector<uint32_t> children;
};

bool path_is_strictly_under(std::string_view child, std::string_view ancestor) {
  if (ancestor == "-") return child != "-";
  return child.size() > ancestor.size() && child.substr(0, ancestor.size()) == ancestor &&
         child[ancestor.size()] == '/';
}

// Sparse / lazy edit builder (M1 & M2): materializes explicit nodes ONLY along edit paths (sharing
// NodeOverrides through `ov_pool_`), replays earlier edits underneath any regenerated subtree in order,
// and delegates all untouched subtrees to FastSubtreeWalker (zero-allocation counting with live budget
// enforcement for count_tree_nodes, or direct RawNode emission for ActionTree).
class SparseEditBuilder {
 public:
  explicit SparseEditBuilder(const TreeConfig& c) : cfg_(c), ov_pool_(1), resolved_paths_(c.edits.size()) {
    const State root = root_state(cfg_);
    add_sparse(NodeKind::kDecision, root.street, root.player, -1, {}, 0, {0, 0}, false, root, 0, -1,
               TreeEditError::Field::kEdit, /*expanded=*/false);
  }

  std::vector<SparseNode> nodes;

  void apply_all_edits() {
    for (size_t i = 0; i < cfg_.edits.size(); ++i) apply_edit(i, /*is_replay=*/false, i);
  }

  void count_all(int64_t max_nodes, int64_t& nodes_out, std::array<int64_t, kNumStreets>& decisions_out) const {
    FastSubtreeWalker w(cfg_, max_nodes);
    walk_sparse(0, -1, w);
    nodes_out = w.count;
    decisions_out = w.decisions;
  }

  std::vector<RawNode> emit_all() const {
    std::vector<RawNode> raw;
    FastSubtreeWalker w(cfg_, &raw);
    walk_sparse(0, -1, w);
    return raw;
  }

 private:
  const NodeOverrides* ov_ptr(uint32_t ov_id) const { return ov_id == 0 ? nullptr : &ov_pool_[ov_id]; }

  uint32_t intern_ov(const NodeOverrides& ov) {
    for (size_t i = 0; i < ov_pool_.size(); ++i)
      if (ov_pool_[i] == ov) return uint32_t(i);
    ov_pool_.push_back(ov);
    return uint32_t(ov_pool_.size() - 1);
  }

  uint32_t next_street_ov(uint32_t ov_id) {
    if (ov_pool_[ov_id].street_cap == -2) return ov_id;
    NodeOverrides next = ov_pool_[ov_id];
    next.street_cap = -2;
    return intern_ov(next);
  }

  [[noreturn]] void rethrow_expand_error(const ExpandError& e, int32_t origin_edit,
                                         TreeEditError::Field origin_field) const {
    if (origin_edit < 0) throw std::invalid_argument(e.what());
    const size_t idx = size_t(origin_edit);
    const TreeEdit& ed = cfg_.edits[idx];
    TreeEditError::Field f = origin_field;
    if (ed.op == TreeEdit::Op::kReplaceSizes) {
      f = e.facing ? (ed.raise ? TreeEditError::Field::kRaise : TreeEditError::Field::kBet)
                   : (ed.bet ? TreeEditError::Field::kBet : TreeEditError::Field::kRaise);
    } else if (ed.op == TreeEdit::Op::kAddSize) {
      f = TreeEditError::Field::kSize;
    } else if (ed.op == TreeEdit::Op::kRaiseCap) {
      f = TreeEditError::Field::kCap;
    }
    throw TreeEditError(idx, f, e.what());
  }

  uint32_t add_sparse(NodeKind kind, Street street, int player, int32_t parent, Action action, uint16_t depth,
                      std::array<int32_t, 2> commit, bool runout, const State& st, uint32_t ov_id,
                      int32_t origin_edit, TreeEditError::Field origin_field, bool expanded) {
    SparseNode sn;
    sn.n.kind = kind;
    sn.n.street = street;
    sn.n.player = uint8_t(player);
    sn.n.parent = parent;
    sn.n.action = action;
    sn.n.depth = depth;
    sn.n.commit = commit;
    sn.n.runout = runout;
    sn.st = st;
    sn.ov_id = ov_id;
    sn.origin_edit = origin_edit;
    sn.origin_field = origin_field;
    sn.expanded = expanded;
    const uint32_t id = uint32_t(nodes.size());
    nodes.push_back(std::move(sn));
    if (parent >= 0) nodes[size_t(parent)].children.push_back(id);
    return id;
  }

  uint32_t add_end_street_child(const State& st, uint32_t ov_id, uint32_t parent, Action action, uint16_t depth,
                                bool oop_called, int32_t origin_edit, TreeEditError::Field origin_field) {
    const int32_t b = st.bet[0];
    const std::array<int32_t, 2> commit = {st.commit_before[0] + b, st.commit_before[1] + b};
    if (st.street == Street::kRiver) {
      return add_sparse(NodeKind::kShowdown, Street::kRiver, 0, int32_t(parent), action, depth, commit, false, st,
                        ov_id, origin_edit, origin_field, /*expanded=*/true);
    }
    const int32_t stack = st.stack - b;
    const uint32_t next_ov = next_street_ov(ov_id);
    if (stack == 0) {
      return add_sparse(NodeKind::kChance, st.street, 0, int32_t(parent), action, depth, commit, true, st, next_ov,
                        origin_edit, origin_field, /*expanded=*/false);
    }
    const State next = next_street_state(st, oop_called);
    return add_sparse(NodeKind::kChance, st.street, 0, int32_t(parent), action, depth, commit, false, next, next_ov,
                      origin_edit, origin_field, /*expanded=*/false);
  }

  uint32_t add_bet_child(const State& st, uint32_t ov_id, uint32_t parent, int32_t amt, uint16_t depth, bool raise,
                         int32_t origin_edit, TreeEditError::Field origin_field) {
    ActionKind k = ActionKind::kBet;
    const State next = bet_child_state(st, amt, raise, k);
    const std::array<int32_t, 2> commit = {next.commit_before[0] + next.bet[0], next.commit_before[1] + next.bet[1]};
    return add_sparse(NodeKind::kDecision, next.street, next.player, int32_t(parent), {k, amt}, depth, commit, false,
                      next, ov_id, origin_edit, origin_field, /*expanded=*/false);
  }

  // Materializes ONLY the direct children of `id` (leaving each child unexpanded unless terminal).
  void ensure_expanded(uint32_t id) {
    if (nodes[id].expanded) return;
    const TreeNode n = nodes[id].n;
    const State st = nodes[id].st;
    const uint32_t ov_id = nodes[id].ov_id;
    const int32_t origin_edit = nodes[id].origin_edit;
    const TreeEditError::Field origin_field = nodes[id].origin_field;
    const uint16_t d1 = uint16_t(n.depth + 1);
    nodes[id].expanded = true;

    if (n.kind == NodeKind::kFold || n.kind == NodeKind::kShowdown) return;

    if (n.kind == NodeKind::kChance) {
      if (n.runout) {
        const int next_s = street_index(n.street) + 1;
        if (next_s < kNumStreets - 1) {
          add_sparse(NodeKind::kChance, Street(next_s), 0, int32_t(id), {ActionKind::kDeal, 0}, d1, n.commit, true, st,
                     ov_id, origin_edit, origin_field, /*expanded=*/false);
        } else {
          add_sparse(NodeKind::kShowdown, Street::kRiver, 0, int32_t(id), {ActionKind::kDeal, 0}, d1, n.commit, false,
                     st, ov_id, origin_edit, origin_field, /*expanded=*/true);
        }
      } else {
        const std::array<int32_t, 2> commit = {st.commit_before[0] + st.bet[0], st.commit_before[1] + st.bet[1]};
        add_sparse(NodeKind::kDecision, st.street, st.player, int32_t(id), {ActionKind::kDeal, 0}, d1, commit, false,
                   st, ov_id, origin_edit, origin_field, /*expanded=*/false);
      }
      return;
    }

    // kDecision: expand direct children only.
    const int me = st.player, opp = 1 - me;
    const int s = street_index(st.street);
    const PioTreeOptions& pio = cfg_.pio;
    const bool facing = st.bet[opp] > st.bet[me];
    const NodeOverrides* ov = ov_ptr(ov_id);
    const int cap = effective_cap(cfg_, ov, st.street);

    if (facing) {
      add_sparse(NodeKind::kFold, st.street, me, int32_t(id), {ActionKind::kFold, 0}, d1, n.commit, false, st, ov_id,
                 origin_edit, origin_field, /*expanded=*/true);
      State call = st;
      call.bet[me] = st.bet[opp];
      add_end_street_child(call, ov_id, id, {ActionKind::kCall, 0}, d1, /*oop_called=*/me == 0, origin_edit,
                           origin_field);
      const bool no_3bet = pio.dont_3bet[s] && me == 1 && st.oop_checked && st.num_raises == 1;
      if (st.bet[opp] < st.stack && (cap < 0 || st.num_raises < cap) && !no_3bet) {
        std::vector<int32_t> amts = bet_amounts(cfg_, st.street, st.pot_start, st.stack, st.bet[opp], st.last_raise,
                                                st.num_raises, pick_raise_sizes(cfg_, st, ov), me);
        if (pio.cap_allin && cap >= 0 && st.num_raises == cap - 1 && !amts.empty()) amts.assign(1, st.stack);
        for (int32_t amt : amts) add_bet_child(st, ov_id, id, amt, d1, true, origin_edit, origin_field);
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
        add_sparse(NodeKind::kDecision, next.street, 1, int32_t(id), {ActionKind::kCheck, 0}, d1, n.commit, false, next,
                   ov_id, origin_edit, origin_field, /*expanded=*/false);
      } else if (!skip_check) {
        add_end_street_child(st, ov_id, id, {ActionKind::kCheck, 0}, d1, false, origin_edit, origin_field);
      }
      if (!skip_bets) {
        std::vector<int32_t> amts =
            bet_amounts(cfg_, st.street, st.pot_start, st.stack, 0, 0, 0, pick_bet_sizes(cfg_, st, ov), me);
        if (pio.cap_allin && cap == 0 && !amts.empty()) amts.assign(1, st.stack);
        for (int32_t amt : amts) add_bet_child(st, ov_id, id, amt, d1, false, origin_edit, origin_field);
      }
    }
    const size_t nc = nodes[id].children.size();
    if (nc > size_t(kMaxActions))
      rethrow_expand_error(ExpandError{facing, "ActionTree: more than kMaxActions actions at node " + std::to_string(id)},
                           origin_edit, origin_field);
    if (nc == 0)
      rethrow_expand_error(ExpandError{facing, "ActionTree: no legal action at node " + std::to_string(id) +
                                                   " (forced flop action without sizes?)"},
                           origin_edit, origin_field);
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

  std::string canonical_path_of(uint32_t id) const {
    if (id == 0) return "-";
    std::vector<std::string> parts;
    for (int32_t cur = int32_t(id); cur > 0; cur = nodes[size_t(cur)].n.parent) {
      const Action& a = nodes[size_t(cur)].n.action;
      parts.push_back(a.kind == ActionKind::kDeal ? "D*" : to_string(a));
    }
    std::string out;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
      if (!out.empty()) out += '/';
      out += *it;
    }
    return out;
  }

  uint32_t resolve_path(const std::string& path, size_t edit_idx) {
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
      ensure_expanded(cur);
      const SparseNode& sn = nodes[cur];
      if (step == "D*") {
        if (sn.n.kind != NodeKind::kChance) bad("no chance node for \"D*\" in path \"" + path + "\"");
        cur = sn.children[0];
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
        if (sn.n.kind != NodeKind::kDecision)
          bad(sn.n.kind == NodeKind::kChance ? "expected D* at chance node in path \"" + path + "\""
                                             : "path continues past a terminal node: \"" + path + "\"");
        if (expected_player >= 0 && int(sn.n.player) != expected_player)
          bad("seat prefix does not match acting player at \"" + std::string(step) + "\"");
        uint32_t found = UINT32_MAX;
        for (uint32_t c : sn.children) {
          if (to_string(nodes[c].n.action) == act) {
            found = c;
            break;
          }
        }
        if (found == UINT32_MAX) bad("action \"" + std::string(act) + "\" does not exist in path \"" + path + "\"");
        cur = found;
      }
      if (slash == std::string::npos) break;
      pos = slash + 1;
    }
    return cur;
  }

  // Replays earlier edits (indices < `limit_idx`) whose canonical path lies under `regen_path` (or equals
  // `regen_path` for non-conflicting same-node edits when `replay_same_node` is true), in original order (M1).
  void replay_under(const std::string& regen_path, size_t limit_idx, bool replay_same_node, size_t error_edit_idx) {
    for (size_t j = 0; j < limit_idx; ++j) {
      const std::string& jp = resolved_paths_[j];
      if (jp.empty()) continue;
      if (path_is_strictly_under(jp, regen_path)) {
        apply_edit(j, /*is_replay=*/true, error_edit_idx);
      } else if (replay_same_node && jp == regen_path) {
        const TreeEdit& ej = cfg_.edits[j];
        if (ej.op == TreeEdit::Op::kAddSize || ej.op == TreeEdit::Op::kRemoveAction ||
            (ej.op == TreeEdit::Op::kReplaceSizes && ej.scope == TreeEdit::Scope::kNode)) {
          apply_edit(j, /*is_replay=*/true, error_edit_idx);
        }
      }
    }
  }

  void apply_edit(size_t edit_idx, bool is_replay, size_t error_edit_idx) {
    const TreeEdit& edit = cfg_.edits[edit_idx];
    uint32_t id = 0;
    try {
      id = resolve_path(edit.at, error_edit_idx);
    } catch (const TreeEditError&) {
      if (is_replay) return;  // ancestor edit legitimately replaced/removed this path
      throw;
    }
    if (!is_replay) resolved_paths_[edit_idx] = canonical_path_of(id);
    const std::string regen_path = resolved_paths_[edit_idx];

    switch (edit.op) {
      case TreeEdit::Op::kAddSize: {
        if (nodes[id].n.kind != NodeKind::kDecision) {
          if (is_replay) return;
          throw TreeEditError(error_edit_idx, TreeEditError::Field::kAt,
                              "add_size requires a decision node (\"" + edit.at + "\")");
        }
        ensure_expanded(id);
        const State st = nodes[id].st;
        const uint32_t ov_id = nodes[id].ov_id;
        const uint16_t d1 = uint16_t(nodes[id].n.depth + 1);
        const bool facing = st.bet[1 - st.player] > st.bet[st.player];
        const int cap = effective_cap(cfg_, ov_ptr(ov_id), st.street);
        int32_t amt = 0;
        try {
          amt = single_size_amount(cfg_, st, cap, edit.size, error_edit_idx, edit.at);
        } catch (const TreeEditError&) {
          if (is_replay) return;  // ancestor edit's new cap/rules disallowed this earlier add_size
          throw;
        }
        const ActionKind k = amt == st.stack ? ActionKind::kAllIn : facing ? ActionKind::kRaise : ActionKind::kBet;
        const Action want{k, amt};
        for (uint32_t c : nodes[id].children)
          if (nodes[c].n.action == want) return;  // already present: idempotent no-op
        if (nodes[id].children.size() + 1 > size_t(kMaxActions))
          throw TreeEditError(error_edit_idx, TreeEditError::Field::kSize,
                              "adding \"" + to_string(want) + "\" at \"" + edit.at +
                                  "\" exceeds kMaxActions (" + std::to_string(kMaxActions) + ")");
        add_bet_child(st, ov_id, id, amt, d1, facing, int32_t(error_edit_idx), TreeEditError::Field::kSize);
        sort_bet_children(id);
        return;
      }
      case TreeEdit::Op::kRemoveAction: {
        if (nodes[id].n.kind != NodeKind::kDecision) {
          if (is_replay) return;
          throw TreeEditError(error_edit_idx, TreeEditError::Field::kAt,
                              "remove_action requires a decision node (\"" + edit.at + "\")");
        }
        ensure_expanded(id);
        size_t pos = nodes[id].children.size();
        for (size_t i = 0; i < nodes[id].children.size(); ++i) {
          if (to_string(nodes[nodes[id].children[i]].n.action) == edit.action) {
            pos = i;
            break;
          }
        }
        if (pos == nodes[id].children.size()) {
          if (is_replay) return;
          throw TreeEditError(error_edit_idx, TreeEditError::Field::kAction,
                              "action \"" + edit.action + "\" does not exist at \"" + edit.at + "\"");
        }
        if (nodes[id].children.size() <= 1)
          throw TreeEditError(error_edit_idx, TreeEditError::Field::kAction,
                              "removing \"" + edit.action + "\" at \"" + edit.at + "\" leaves no legal action");
        nodes[id].children.erase(nodes[id].children.begin() + std::ptrdiff_t(pos));
        return;
      }
      case TreeEdit::Op::kReplaceSizes: {
        if (edit.scope == TreeEdit::Scope::kNode) {
          if (nodes[id].n.kind != NodeKind::kDecision) {
            if (is_replay) return;
            throw TreeEditError(error_edit_idx, TreeEditError::Field::kAt,
                                "replace_sizes with scope \"node\" requires a decision node (\"" + edit.at + "\")");
          }
          ensure_expanded(id);
          const State st = nodes[id].st;
          const uint32_t ov_id = nodes[id].ov_id;
          const uint16_t d1 = uint16_t(nodes[id].n.depth + 1);
          const int me = st.player, opp = 1 - me, s = street_index(st.street);
          // m2: node-scope replace_sizes that matches nothing reports an error at /tree/edits/<i>.
          if (edit.player >= 0 && edit.player != me) {
            if (is_replay) return;
            throw TreeEditError(error_edit_idx, TreeEditError::Field::kEdit,
                                "replace_sizes with scope \"node\" targets a different seat than the actor at \"" +
                                    edit.at + "\"");
          }
          if (!edit.streets[s]) {
            if (is_replay) return;
            throw TreeEditError(error_edit_idx, TreeEditError::Field::kEdit,
                                "replace_sizes with scope \"node\" does not include \"" + edit.at + "\"'s street (" +
                                    street_name(st.street) + ")");
          }
          const bool facing = st.bet[opp] > st.bet[me];
          const int cap = effective_cap(cfg_, ov_ptr(ov_id), st.street);
          const PioTreeOptions& pio = cfg_.pio;
          std::vector<int32_t> amts;
          TreeEditError::Field err_field = TreeEditError::Field::kBet;
          if (facing) {
            if (!edit.raise) {
              if (is_replay) return;
              throw TreeEditError(error_edit_idx, TreeEditError::Field::kEdit,
                                  "replace_sizes with scope \"node\" at facing node \"" + edit.at +
                                      "\" must specify \"raise\"");
            }
            err_field = TreeEditError::Field::kRaise;
            const bool no_3bet = pio.dont_3bet[s] && me == 1 && st.oop_checked && st.num_raises == 1;
            if (st.bet[opp] < st.stack && (cap < 0 || st.num_raises < cap) && !no_3bet) {
              amts = bet_amounts(cfg_, st.street, st.pot_start, st.stack, st.bet[opp], st.last_raise, st.num_raises,
                                 *edit.raise, me);
              if (pio.cap_allin && cap >= 0 && st.num_raises == cap - 1 && !amts.empty()) amts.assign(1, st.stack);
            }
          } else {
            if (!edit.bet) {
              if (is_replay) return;
              throw TreeEditError(error_edit_idx, TreeEditError::Field::kEdit,
                                  "replace_sizes with scope \"node\" at opening node \"" + edit.at +
                                      "\" must specify \"bet\"");
            }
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
            throw TreeEditError(error_edit_idx, err_field,
                                "replace_sizes leaves no legal action at \"" + edit.at + "\"");
          if (non_bet_count + amts.size() > size_t(kMaxActions))
            throw TreeEditError(error_edit_idx, err_field,
                                "replace_sizes exceeds kMaxActions (" + std::to_string(kMaxActions) + ") at \"" +
                                    edit.at + "\"");
          for (size_t i = nodes[id].children.size(); i-- > 0;) {
            const uint32_t c = nodes[id].children[i];
            if (!is_bet_kind(nodes[c].n.action.kind)) continue;
            if (std::find(amts.begin(), amts.end(), nodes[c].n.action.amount) == amts.end())
              nodes[id].children.erase(nodes[id].children.begin() + std::ptrdiff_t(i));
          }
          for (int32_t amt : amts) {
            bool exists = false;
            for (uint32_t c : nodes[id].children) {
              if (is_bet_kind(nodes[c].n.action.kind) && nodes[c].n.action.amount == amt) {
                exists = true;
                break;
              }
            }
            if (!exists) add_bet_child(st, ov_id, id, amt, d1, facing, int32_t(error_edit_idx), err_field);
          }
          sort_bet_children(id);
          return;
        }
        // scope == kSubtree
        if (nodes[id].n.kind == NodeKind::kFold || nodes[id].n.kind == NodeKind::kShowdown) {
          if (is_replay) return;
          throw TreeEditError(error_edit_idx, TreeEditError::Field::kAt,
                              "cannot replace sizes at terminal node \"" + edit.at + "\"");
        }
        if (nodes[id].n.kind == NodeKind::kChance && nodes[id].n.runout) {
          if (is_replay) return;
          throw TreeEditError(error_edit_idx, TreeEditError::Field::kAt,
                              "cannot replace sizes at all-in runout chance node \"" + edit.at + "\"");
        }
        NodeOverrides updated = ov_pool_[nodes[id].ov_id];
        for (int s = 0; s < kNumStreets; ++s) {
          if (!edit.streets[s]) continue;
          for (int p = 0; p < 2; ++p) {
            if (edit.player >= 0 && edit.player != p) continue;
            if (edit.bet) updated.bet[s][p] = *edit.bet;
            if (edit.raise) updated.raise[s][p] = *edit.raise;
          }
        }
        bool replaces_self = false;
        if (nodes[id].n.kind == NodeKind::kDecision) {
          const State& st = nodes[id].st;
          const int me = st.player, s = street_index(st.street);
          const bool facing = st.bet[1 - me] > st.bet[me];
          replaces_self = (edit.player < 0 || edit.player == me) && edit.streets[s] &&
                          (facing ? edit.raise.has_value() : edit.bet.has_value());
        }
        nodes[id].ov_id = intern_ov(updated);
        nodes[id].origin_edit = int32_t(error_edit_idx);
        nodes[id].origin_field = edit.bet ? TreeEditError::Field::kBet : TreeEditError::Field::kRaise;
        nodes[id].children.clear();
        nodes[id].expanded = false;
        // M1: replay earlier edits under this regenerated subtree (and non-conflicting same-node edits when
        // this replace_sizes did not replace this node's own active size list).
        replay_under(regen_path, edit_idx, /*replay_same_node=*/!replaces_self, error_edit_idx);
        return;
      }
      case TreeEdit::Op::kRaiseCap: {
        if (nodes[id].n.kind != NodeKind::kDecision) {
          if (is_replay) return;
          throw TreeEditError(error_edit_idx, TreeEditError::Field::kAt,
                              "raise_cap requires a decision node (\"" + edit.at + "\")");
        }
        NodeOverrides updated = ov_pool_[nodes[id].ov_id];
        updated.street_cap = nodes[id].st.num_raises + edit.cap;
        updated.cap_street = nodes[id].st.street;
        nodes[id].ov_id = intern_ov(updated);
        nodes[id].origin_edit = int32_t(error_edit_idx);
        nodes[id].origin_field = TreeEditError::Field::kCap;
        nodes[id].children.clear();
        nodes[id].expanded = false;
        // M1: replay earlier edits under this regenerated subtree (and same-node add/remove/node-replace).
        replay_under(regen_path, edit_idx, /*replay_same_node=*/true, error_edit_idx);
        return;
      }
    }
  }

  void walk_sparse(uint32_t id, int32_t out_parent, FastSubtreeWalker& w) const {
    const SparseNode& sn = nodes[id];
    if (!sn.expanded) {
      const NodeOverrides* ov = ov_ptr(sn.ov_id);
      try {
        if (sn.n.kind == NodeKind::kDecision) {
          w.decision(sn.st, ov, out_parent, sn.n.action, sn.n.depth);
        } else if (sn.n.kind == NodeKind::kChance) {
          w.chance_subtree(sn.n, sn.st, ov, out_parent);
        } else {
          w.add(sn.n.kind, sn.n.street, sn.n.player, out_parent, sn.n.action, sn.n.depth, sn.n.commit, sn.n.runout);
        }
      } catch (const ExpandError& e) {
        rethrow_expand_error(e, sn.origin_edit, sn.origin_field);
      }
      return;
    }
    const uint32_t me =
        w.add(sn.n.kind, sn.n.street, sn.n.player, out_parent, sn.n.action, sn.n.depth, sn.n.commit, sn.n.runout);
    for (uint32_t c : sn.children) walk_sparse(c, int32_t(me), w);
  }

  const TreeConfig& cfg_;
  std::vector<NodeOverrides> ov_pool_;
  std::vector<std::string> resolved_paths_;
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
  SparseEditBuilder seb(config);
  seb.apply_all_edits();
  TreeCount r;
  r.materialized_nodes = int64_t(seb.nodes.size());
  try {
    seb.count_all(max_nodes, r.nodes, r.decisions);
  } catch (const BudgetExceeded&) {
    r.exceeded = true;
    r.nodes = max_nodes + 1;
    return r;
  }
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
    SparseEditBuilder seb(config_);
    seb.apply_all_edits();
    raw = seb.emit_all();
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
  std::vector<int32_t> street_start(n, 0);  // common cumulative commitment at the start of node i's street
  const int init_st = street_index(tree.config_.initial_street);
  const int32_t eff = tree.config_.effective_stack;

  auto order_key = [](const TreeNode& tn) {
    return std::array<int, 3>{int(tn.street), node_group(tn.kind), int(tn.depth)};
  };

  for (size_t i = 0; i < n; ++i) {
    const StoredTreeNode& r = records[i];
    const std::string at = "node " + std::to_string(i) + ": ";
    const int st = street_index(r.street);
    if (st < 0 || st >= kNumStreets || st < init_st) bad(at + "bad street");
    if (r.commit[0] < 0 || r.commit[0] > eff || r.commit[1] < 0 || r.commit[1] > eff)
      bad(at + "commit out of [0, effective_stack]");
    if (int64_t(tree.config_.starting_pot) + int64_t(r.commit[0]) + int64_t(r.commit[1]) != int64_t(r.pot))
      bad(at + "pot does not equal starting_pot + commit[0] + commit[1]");

    switch (r.kind) {
      case NodeKind::kDecision:
        if (r.player > 1) bad(at + "decision actor must be 0 or 1");
        if (r.num_children < 1 || r.num_children > kMaxActions)
          bad(at + "decision num_children out of [1, kMaxActions]");
        if (r.runout) bad(at + "decision cannot have runout flag");
        if (r.commit[r.player] > r.commit[1 - r.player])
          bad(at + "decision actor commit cannot exceed opponent commit");
        if (r.commit[0] == eff && r.commit[1] == eff) bad(at + "decision cannot occur when both players are all-in");
        break;
      case NodeKind::kChance:
        if (r.player != 0) bad(at + "chance node must have player 0");
        if (r.num_children != 1) bad(at + "chance node must have exactly 1 child");
        if (r.street == Street::kRiver) bad(at + "chance node cannot be on river");
        if (r.commit[0] != r.commit[1]) bad(at + "chance node commits must be equal");
        if (r.runout != (r.commit[0] == eff))
          bad(at + "chance node runout flag must match commit == effective_stack");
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
      street_start[0] = 0;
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
        street_start[i] = r.commit[0];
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
        const int32_t ss = street_start[size_t(r.parent)];
        street_start[i] = ss;
        const int act_p = par.player, opp_p = 1 - act_p;
        const bool facing = par.commit[opp_p] > par.commit[act_p];
        switch (r.action.kind) {
          case ActionKind::kFold:
            if (!facing || r.kind != NodeKind::kFold || r.player != act_p || r.commit != par.commit ||
                r.action.amount != 0)
              bad(at + "bad fold transition");
            break;
          case ActionKind::kCheck:
            if (facing || r.action.amount != 0 || r.commit != par.commit) bad(at + "bad check transition");
            if (act_p == 0) {
              if (r.kind != NodeKind::kDecision || r.player != 1) bad(at + "OOP check must lead to IP decision");
            } else {
              const NodeKind expect = r.street == Street::kRiver ? NodeKind::kShowdown : NodeKind::kChance;
              if (r.kind != expect || r.runout) bad(at + "IP check must end street");
            }
            break;
          case ActionKind::kCall: {
            const NodeKind expect = r.street == Street::kRiver ? NodeKind::kShowdown : NodeKind::kChance;
            const bool expect_runout = r.street != Street::kRiver && r.commit[0] == eff;
            if (!facing || r.action.amount != 0 || r.kind != expect || r.runout != expect_runout ||
                r.commit[0] != r.commit[1] || r.commit[act_p] != par.commit[opp_p] ||
                r.commit[opp_p] != par.commit[opp_p])
              bad(at + "bad call transition");
            break;
          }
          case ActionKind::kBet:
          case ActionKind::kRaise:
          case ActionKind::kAllIn: {
            if (r.kind != NodeKind::kDecision || r.player != opp_p || r.commit[opp_p] != par.commit[opp_p] ||
                r.commit[act_p] <= par.commit[opp_p] || r.commit[act_p] > eff)
              bad(at + "bad bet/raise/all-in transition");
            const int32_t expected_amt = r.commit[act_p] - ss;
            if (r.action.amount != expected_amt)
              bad(at + "bet/raise/all-in amount must equal bettor's street commitment");
            const bool is_allin = (r.commit[act_p] == eff);
            const ActionKind expected_kind =
                is_allin ? ActionKind::kAllIn : facing ? ActionKind::kRaise : ActionKind::kBet;
            if (r.action.kind != expected_kind)
              bad(at + "action kind must match facing/all-in state");
            // Legal NLHE min-raise: non-all-in raises must raise by at least the previous raise increment.
            if (facing && !is_allin &&
                (r.commit[act_p] - par.commit[opp_p]) < (par.commit[opp_p] - par.commit[act_p]))
              bad(at + "non-all-in raise below minimum raise");
            break;
          }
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
      const TreeNode& par = tree.nodes_[i];
      const bool facing = par.commit[1 - par.player] > par.commit[par.player];
      size_t bet_start = 0;
      if (facing) {
        if (ch[i].size() < 2 || tree.nodes_[ch[i][0]].action.kind != ActionKind::kFold ||
            tree.nodes_[ch[i][1]].action.kind != ActionKind::kCall)
          bad("node " + std::to_string(i) + ": facing decision must start with F, C");
        bet_start = 2;
      } else {
        if (tree.nodes_[ch[i][0]].action.kind == ActionKind::kCheck) bet_start = 1;
      }
      int32_t prev_amt = 0;
      for (size_t a = bet_start; a < ch[i].size(); ++a) {
        const Action& act = tree.nodes_[ch[i][a]].action;
        const bool ok_kind =
            facing ? (act.kind == ActionKind::kRaise || act.kind == ActionKind::kAllIn)
                   : (act.kind == ActionKind::kBet || act.kind == ActionKind::kAllIn);
        if (!ok_kind) bad("node " + std::to_string(i) + ": non-canonical child action order");
        if (a > bet_start && act.amount <= prev_amt)
          bad("node " + std::to_string(i) + ": bet/raise amounts must be strictly ascending");
        prev_amt = act.amount;
      }
    }
  }

  // Verify DFS tie-break ordering within each (street, group, depth) level and full reachability from root.
  std::vector<uint32_t> dfs_ord(n, UINT32_MAX);
  uint32_t timer = 0;
  std::vector<uint32_t> stack;
  stack.reserve(64);
  stack.push_back(0);
  while (!stack.empty()) {
    const uint32_t u = stack.back();
    stack.pop_back();
    if (dfs_ord[u] != UINT32_MAX) bad("cycle in tree");
    dfs_ord[u] = timer++;
    const auto& uc = ch[u];
    for (size_t k = uc.size(); k-- > 0;) stack.push_back(uc[k]);
  }
  if (timer != n) bad("unreachable nodes in tree");
  for (size_t i = 1; i < n; ++i) {
    if (order_key(tree.nodes_[i]) == order_key(tree.nodes_[i - 1]) && dfs_ord[i] < dfs_ord[i - 1])
      bad("node " + std::to_string(i) + ": nodes within (street, group, depth) must be in DFS order");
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
