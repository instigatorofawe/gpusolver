// The rule compiler: a gs.spot/2 rules tree -> the N-seat public preflop tree (MC3; docs/design/mc3.md).
//
// The semantics are docs/design/spot_v2.md §5 exactly as tools/mccfr/rules_tree.py executes them (the
// interpreter is the arbiter): the betting state of §5.1, the predicates of §5.2, the cap and rules 1-7 of
// §5.3, the actions and sizes of §5.4 and the end of the round of §5.5. Each helper names its interpreter
// counterpart. The state is fixed-size (at most 10 seats: arrays and bit masks), so expanding 10-max with
// two sizes per level (58k nodes) takes milliseconds.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>

#include "gpusolver/mccfr/preflop_tree.hpp"

namespace gs::mccfr::rules {

namespace {

// The betting state while the tree is expanded (rules_tree.py State). Antes are constant
// (PreflopTree::dead_).
struct State {
  std::array<int64_t, kMaxSeats> commit{}, behind{};
  uint16_t folded = 0, vol = 0, acted = 0, can_raise = 0;
  int level = 0, last_aggressor = -1, callers = 0, limpers = 0, to_act = 0;
  int64_t current_bet = 0, min_raise_inc = 0;
  bool allin_bet = false;  // the current bet was set by an all-in action

  bool bit(uint16_t m, int q) const { return (m >> q) & 1; }
  bool is_folded(int q) const { return bit(folded, q); }
  // In the pot for the cap: live and entered voluntarily, or all-in (a blind or ante can do that).
  bool counted(int q) const { return !is_folded(q) && (bit(vol, q) || behind[size_t(q)] == 0); }
};

struct Act {
  ActKind kind;
  int64_t to;
};

struct TreeError {
  std::string pointer, message;
  bool too_large = false;
};

}  // namespace

class RuleCompiler {
 public:
  RuleCompiler(const RulesSpot& sp, const CompileOptions& opts, PreflopTree& out)
      : sp_(sp), opts_(opts), t_(out), n_(sp.seats()), sb_(sb_seat(n_)), bb_(bb_seat(n_)) {
    all_ = uint16_t((1u << n_) - 1);
    // Per rule: the seats its position / seat predicates admit (both must hold when both are given).
    const std::vector<std::string> names = position_names(n_);
    seat_mask_.resize(sp.preflop.size(), all_);
    for (size_t r = 0; r < sp.preflop.size(); ++r) {
      const When& w = sp.preflop[r].when;
      uint16_t m = all_;
      if (!w.position.empty()) {
        uint16_t pm = 0;
        for (int q = 0; q < n_; ++q) {
          const bool alias = n_ == 2 && q == sb_ && contains(w.position, "BTN");
          if (alias || contains(w.position, names[size_t(q)])) pm |= uint16_t(1u << q);
        }
        m &= pm;
      }
      if (!w.seat.empty()) {
        uint16_t sm = 0;
        for (int q = 0; q < n_; ++q)
          if (contains(w.seat, sp.ids[size_t(q)])) sm |= uint16_t(1u << q);
        m &= sm;
      }
      seat_mask_[r] = m;
    }
    rule_used_.assign(sp.preflop.size(), 0);
  }

  void run() {
    t_.n_ = n_;
    t_.spot_ = sp_;
    t_.positions_ = position_names(n_);
    t_.dead_.assign(size_t(n_), 0);
    expand(initial_state());
    // Dense decision indices and action offsets (node-id order).
    t_.action_offset_.push_back(0);
    for (size_t id = 0; id < t_.nodes_.size(); ++id) {
      Node& nd = t_.nodes_[id];
      if (nd.kind != NodeKind::kDecision) continue;
      nd.decision = int32_t(t_.decisions_.size());
      t_.decisions_.push_back(int32_t(id));
      t_.action_offset_.push_back(t_.action_offset_.back() + nd.num_edges);
    }
  }

  // Pot-limit: rule sizes that played as the maximum somewhere (warnings, one per size).
  void clamped_sizes(Diagnostics& d) const {
    for (const auto& [key, c] : clamps_)
      d.push_back({Diagnostic::kWarning,
                   "/tree/preflop/" + std::to_string(key.first) + "/raise/" + std::to_string(key.second),
                   "above the pot-limit maximum at " + std::to_string(c.count) + " decision" +
                       (c.count == 1 ? "" : "s") + " (first at " + t_.path(c.first_node) +
                       "); it plays as the maximum there"});
  }

  // Rules no node uses (an informational diagnostic: the rules editor can grey them out).
  void unused_rules(Diagnostics& d) const {
    for (size_t r = 0; r < rule_used_.size(); ++r)
      if (!rule_used_[r])
        d.push_back({Diagnostic::kInfo, "/tree/preflop/" + std::to_string(r),
                     "no decision of this spot uses the rule"});
  }

 private:
  static bool contains(const std::vector<std::string>& v, const char* x) {
    return std::find(v.begin(), v.end(), x) != v.end();
  }
  static bool contains(const std::vector<std::string>& v, const std::string& x) {
    return std::find(v.begin(), v.end(), x) != v.end();
  }

  State initial_state() {
    State st;
    std::array<int64_t, kMaxSeats> behind{};
    for (int q = 0; q < n_; ++q) behind[size_t(q)] = sp_.stacks[size_t(q)];
    if (sp_.ante_mode == AnteMode::kEach) {
      for (int q = 0; q < n_; ++q) {
        t_.dead_[size_t(q)] = std::min(sp_.ante, behind[size_t(q)]);
        behind[size_t(q)] -= t_.dead_[size_t(q)];
      }
    } else if (sp_.ante_mode == AnteMode::kBb) {
      // The BB posts the ante first (a short BB: the ante before the blind).
      t_.dead_[size_t(bb_)] = std::min(sp_.ante, behind[size_t(bb_)]);
      behind[size_t(bb_)] -= t_.dead_[size_t(bb_)];
    }
    for (const auto& [seat, amt] : {std::pair{sb_, sp_.sb}, std::pair{bb_, sp_.bb}}) {
      const int64_t c = std::min(amt, behind[size_t(seat)]);
      st.commit[size_t(seat)] += c;
      behind[size_t(seat)] -= c;
    }
    st.behind = behind;
    st.can_raise = all_;
    // A short blind is all-in for less; the bet to call stays the full big blind (spot_v2.md §5.1).
    st.current_bet = sp_.bb;
    for (int q = 0; q < n_; ++q) st.current_bet = std::max(st.current_bet, st.commit[size_t(q)]);
    st.min_raise_inc = sp_.bb;
    st.to_act = (bb_ + 1) % n_;
    return st;
  }

  int in_pot(const State& s) const {
    int k = 0;
    for (int q = 0; q < n_; ++q) k += s.counted(q);
    return k;
  }
  int in_pot_after(const State& s, int p) const { return in_pot(s) + (s.counted(p) ? 0 : 1); }

  // rules_tree.py eff_allin: street bet-to of the actor's effective all-in.
  int64_t eff_allin(const State& s, int p) const {
    int64_t other = 0;
    for (int q = 0; q < n_; ++q)
      if (q != p && !s.is_folded(q)) other = std::max(other, s.commit[size_t(q)] + s.behind[size_t(q)]);
    return std::min(s.commit[size_t(p)] + s.behind[size_t(p)], other);
  }
  // rules_tree.py pot_limit_max: the street bet-to of the pot-limit maximum raise (plo.md §5.1); unbounded under
  // no-limit, so every no-limit comparison below is the one it was before PL3r.
  int64_t pl_max(const State& s, int p) const {
    if (sp_.limit != Limit::kPotLimit) return std::numeric_limits<int64_t>::max();
    int64_t pot = 0;
    for (int q = 0; q < n_; ++q) pot += s.commit[size_t(q)] + t_.dead_[size_t(q)];
    return pot_limit_max(s.current_bet, pot, s.commit[size_t(p)]);
  }

  // rules_tree.py call_to: a call never puts in chips nobody can match.
  int64_t call_to(const State& s, int p) const { return std::min(s.current_bet, eff_allin(s, p)); }

  static Facing facing_of(const State& s) {
    if (s.allin_bet) return Facing::kAllIn;
    if (s.level >= 1) return Facing::kRaise;
    return s.limpers > 0 ? Facing::kLimp : Facing::kUnopened;
  }

  // rules_tree.py entry_after (rule 4b): in_pot_after plus every other live seat not yet counted that has
  // matched the bet, because it can still check (the big blind; the SB too when sb = bb).
  int entry_after(const State& s, int p) const {
    int pending = 0;
    for (int q = 0; q < n_; ++q)
      pending += q != p && !s.is_folded(q) && !s.counted(q) && s.commit[size_t(q)] >= s.current_bet;
    return in_pot_after(s, p) + pending;
  }

  // rules_tree.py is_limp (rule 4a): a level-0 call or check by a seat other than the big blind after which
  // the actor and at least one other live seat keep chips.
  bool is_limp(const State& s, int p, int64_t to) const {
    if (s.level != 0 || p == bb_ || s.behind[size_t(p)] - (to - s.commit[size_t(p)]) <= 0) return false;
    for (int q = 0; q < n_; ++q)
      if (q != p && !s.is_folded(q) && s.behind[size_t(q)] > 0) return true;
    return false;
  }
  // The actor is the small blind and every seat other than the two blinds has folded.
  bool folded_to_sb(const State& s, int p) const {
    if (p != sb_) return false;
    for (int q = 0; q < n_; ++q)
      if (q != sb_ && q != bb_ && !s.is_folded(q)) return false;
    return true;
  }

  // rules_tree.py passive_ok: may the actor call or check to street bet-to `to`? Rules 4-6 of §5.3.
  bool passive_ok(const State& s, int p, int64_t to, bool capped) const {
    // Rule 4a: without open_limps the only limp is the SB completing when folded to.
    if (!sp_.open_limps && is_limp(s, p, to) && !folded_to_sb(s, p)) return false;
    // Rule 4b: a passive entry at level 0 counts the seats that can still check. Without open limps only
    // limps and checks (MC3, mc3.md §3): an all-in call or a call nobody can follow cannot open a flop
    // itself. With open limps every passive entry (MC0's reading), so the big blind is never left with only a
    // jam behind a limp and a short all-in call (user decision 2026-12-07, mc3.md §6).
    if (s.level == 0 && !s.counted(p) && (sp_.open_limps || to == s.commit[size_t(p)] || is_limp(s, p, to)) &&
        entry_after(s, p) > sp_.max_postflop_players)
      return false;
    if (!capped) return true;
    int matched = 0;  // other live seats with chips behind that have matched the current bet
    for (int q = 0; q < n_; ++q)
      matched += q != p && !s.is_folded(q) && s.behind[size_t(q)] > 0 && s.commit[size_t(q)] >= s.current_bet;
    // Rule 5: a capped call or check that keeps chips needs no such seat (the later deep stack is restricted,
    // preflop_scope.md §9.1 #15). Rule 6: a capped all-in call allows at most one.
    if (s.commit[size_t(p)] + s.behind[size_t(p)] > to) return matched == 0;
    return matched <= 1;
  }

  // rules_tree.py matches: the predicates of §5.2.
  bool matches(const State& s, int p, size_t r) const {
    if (!((seat_mask_[r] >> p) & 1)) return false;
    const When& w = sp_.preflop[r].when;
    if (w.level >= 0 && s.level != w.level) return false;
    if (w.level_gte >= 0 && s.level < w.level_gte) return false;
    if (w.level_lte >= 0 && s.level > w.level_lte) return false;
    if (w.facing && !((w.facing >> int(facing_of(s))) & 1)) return false;
    if (w.ip_vs_aggressor >= 0) {
      if (s.last_aggressor < 0) return false;
      if ((p > s.last_aggressor) != (w.ip_vs_aggressor == 1)) return false;
    }
    const int after = in_pot_after(s, p);
    if (w.in_pot_after_gte >= 0 && after < w.in_pot_after_gte) return false;
    if (w.in_pot_after_lte >= 0 && after > w.in_pot_after_lte) return false;
    if (w.limpers_gte >= 0 && s.limpers < w.limpers_gte) return false;
    if (w.callers_gte >= 0 && s.callers < w.callers_gte) return false;
    if (w.eff_bb_lte >= 0 || w.eff_bb_gte >= 0) {
      int64_t other = 0;  // starting stacks: min(own, largest other live) / bb
      for (int q = 0; q < n_; ++q)
        if (q != p && !s.is_folded(q)) other = std::max(other, sp_.stacks[size_t(q)]);
      const double eff = double(std::min(sp_.stacks[size_t(p)], other)) / double(sp_.bb);
      if (w.eff_bb_lte >= 0 && eff > w.eff_bb_lte) return false;
      if (w.eff_bb_gte >= 0 && eff < w.eff_bb_gte) return false;
    }
    return true;
  }

  // Nearest multiple of the chip unit, halves up. A size beyond any stack (the schema allows any number of
  // digits; inf or NaN from a huge value) saturates at 2^53 chips, past every effective all-in, so it is
  // dropped as the interpreter drops it: never an out-of-range float-to-integer conversion (undefined
  // behaviour that wraps on x86-64 and saturates on arm64).
  int64_t round_chips(double x) const {
    constexpr double kHuge = 9007199254740992.0;  // 2^53
    const double unit = double(sp_.chip_unit);
    const double q = std::floor(x / unit + 0.5);
    if (!(q * unit < kHuge)) return int64_t(kHuge);
    return int64_t(q) * sp_.chip_unit;
  }

  // rules_tree.py legal_actions: canonical order fold, check, call, raises ascending, all-in.
  int legal(const State& s, int p, std::array<Act, 4 + kMaxRaiseSizes>& acts, int16_t& rule) {
    const int64_t cur = s.current_bet;
    const int64_t to_call = cur - s.commit[size_t(p)];
    const int64_t allin_to = eff_allin(s, p);
    const bool capped = in_pot_after(s, p) > sp_.max_postflop_players;
    uint8_t allow = kAllowFold | kAllowCheck | kAllowCall;  // rule 3: no match, passive options only
    const std::vector<RaiseSize>* sizes = nullptr;
    rule = kRuleDefault;
    for (size_t r = 0; r < sp_.preflop.size(); ++r)
      if (matches(s, p, r)) {
        allow = sp_.preflop[r].allow;
        sizes = &sp_.preflop[r].raise;
        rule = int16_t(r);
        break;
      }
    if (capped) {
      // Rule 1: fold, check or all-in. With capped_raises "rules" (MC20a) also the raise sizes of the
      // matching rule when it allows `raise` (the node keeps that rule's index): a raise never closes the
      // round, so it cannot make a multiway flop, and the calls stay capped (rules 1, 5, 6).
      if (sp_.capped_raises == CappedRaises::kRules && rule >= 0 && (allow & kAllowRaise)) {
        allow = kAllowFold | kAllowCheck | kAllowAllIn | kAllowRaise;
      } else {
        allow = kAllowFold | kAllowCheck | kAllowAllIn;
        sizes = nullptr;
        rule = kRuleCap;
      }
    }
    if (rule >= 0) rule_used_[size_t(rule)] = 1;
    const bool can_raise = s.bit(s.can_raise, p);
    bool fold_ok = (allow & kAllowFold) && to_call > 0;
    bool check_ok = (allow & kAllowCheck) && to_call == 0;
    // A call, or an allowed all-in that does not exceed the current bet (the all-in *is* the call); when
    // betting is not reopened for the actor an allowed all-in degrades to the call as well.
    bool call_ok =
        to_call > 0 && ((allow & kAllowCall) || ((allow & kAllowAllIn) && (allin_to <= cur || !can_raise)));
    bool allin_ok = (allow & kAllowAllIn) && can_raise && allin_to > cur;
    const int64_t to = call_to(s, p);
    // Rules 4-6 remove a passive action; rule 7 keeps the cap's options: fold facing a bet, else the all-in.
    if (check_ok && !passive_ok(s, p, s.commit[size_t(p)], capped)) {
      check_ok = false;
      allin_ok = can_raise && allin_to > cur;
    }
    if (call_ok && !passive_ok(s, p, to, capped)) {
      call_ok = false;
      fold_ok = true;
    }
    int k = 0;
    if (fold_ok) acts[size_t(k++)] = {ActKind::kFold, s.commit[size_t(p)]};
    if (check_ok) acts[size_t(k++)] = {ActKind::kCheck, s.commit[size_t(p)]};
    if (call_ok) acts[size_t(k++)] = {ActKind::kCall, to};
    // Pot-limit (pl3r.md §3-4): below the effective all-in the maximum is a raise; sizes above it play as it and
    // the allowed maximum ("max" / "allin") is the raise to it. Never true under no-limit.
    const int64_t pmax = pl_max(s, p);
    const bool pl_capped = pmax < allin_to;
    const int first = k;
    auto add_raise = [&](int64_t t) {
      bool dup = false;
      for (int i = first; i < k; ++i) dup |= acts[size_t(i)].to == t;
      if (!dup) acts[size_t(k++)] = {ActKind::kRaise, t};
    };
    if ((allow & kAllowRaise) && sizes && can_raise && allin_to > cur) {
      const int64_t min_to = cur + s.min_raise_inc;
      for (size_t j = 0; j < sizes->size(); ++j) {
        const RaiseSize& z = (*sizes)[j];
        double r = z.unit == RaiseSize::Unit::kBb      ? z.value * double(sp_.bb)
                   : z.unit == RaiseSize::Unit::kTimes ? z.value * double(cur)
                                                       : z.value;
        r += z.per_caller_bb * double(sp_.bb) * double(s.callers);
        const int64_t rounded = round_chips(r);
        int64_t t = std::max(rounded, min_to);
        if (pl_capped) {
          if (rounded > pmax) note_clamp(size_t(rule), j);
          t = std::min(t, pmax);
        } else if (t >= allin_to) {
          continue;  // the all-in, if allowed, covers it
        }
        add_raise(t);
      }
    }
    if (allin_ok && pl_capped) {
      add_raise(pmax);
      allin_ok = false;
    }
    std::sort(acts.begin() + first, acts.begin() + k, [](const Act& a, const Act& b) { return a.to < b.to; });
    if (allin_ok) acts[size_t(k++)] = {ActKind::kAllIn, allin_to};  // may be an incomplete raise
    return k;
  }

  // A rule size above the pot-limit maximum at a decision (the plo.md §5.3 warning; pl3r.md §4). Called while the
  // node being expanded is the last one created.
  void note_clamp(size_t rule, size_t j) {
    Clamp& c = clamps_[{rule, j}];
    if (c.count++ == 0) c.first_node = int32_t(t_.nodes_.size()) - 1;
  }

  // rules_tree.py apply.
  State apply(const State& s0, int p, const Act& a) const {
    State s = s0;
    const uint16_t pb = uint16_t(1u << p);
    if (a.kind == ActKind::kFold) {
      s.folded |= pb;
    } else {
      s.behind[size_t(p)] -= a.to - s.commit[size_t(p)];
      s.commit[size_t(p)] = a.to;
      s.vol |= pb;
      if (a.to > s.current_bet) {  // a raise (sized or all-in, complete or not)
        const int64_t inc = a.to - s.current_bet;
        const bool full = inc >= s.min_raise_inc;
        const uint16_t others = uint16_t(all_ & ~pb);
        if (full)
          s.can_raise |= others;
        else
          s.can_raise &= uint16_t(~(s.acted & others));  // no reopening for those who already acted
        s.acted &= pb;                                   // everyone else has to respond
        if (full) s.min_raise_inc = inc;
        ++s.level;
        s.last_aggressor = p;
        s.callers = 0;
        s.current_bet = a.to;
        s.allin_bet = a.kind == ActKind::kAllIn;  // the effective all-in, even when it keeps chips behind
      } else if (a.kind == ActKind::kCall) {
        ++s.callers;
        if (s.level == 0) ++s.limpers;
      }
    }
    s.acted |= pb;
    s.to_act = (p + 1) % n_;
    return s;
  }

  // rules_tree.py next_actor: the next seat to act from to_act on, or -1 when the round is closed.
  int next_actor(const State& s) const {
    for (int i = 0; i < n_; ++i) {
      const int q = (s.to_act + i) % n_;
      if (s.is_folded(q) || s.behind[size_t(q)] == 0) continue;
      if (!s.bit(s.acted, q) || s.commit[size_t(q)] < s.current_bet) return q;
    }
    return -1;
  }

  int32_t new_node(const State& s, int32_t parent, uint8_t index) {
    if (t_.nodes_.size() >= opts_.max_nodes)
      throw TreeError{"/tree/preflop",
                      "the preflop tree has more than " + std::to_string(opts_.max_nodes) +
                          " nodes (CompileOptions::max_nodes); fewer raise sizes per rule",
                      true};
    const int32_t id = int32_t(t_.nodes_.size());
    Node nd;
    nd.parent = parent;
    nd.index_in_parent = index;
    nd.level = uint8_t(std::min(s.level, 255));
    nd.facing = facing_of(s);
    nd.live_mask = uint16_t(all_ & ~s.folded);
    nd.live = uint8_t(__builtin_popcount(nd.live_mask));
    t_.nodes_.push_back(nd);
    t_.commit_.insert(t_.commit_.end(), s.commit.begin(), s.commit.begin() + n_);
    return id;
  }

  // One decision on the current line whose children are still being expanded.
  struct Frame {
    State s;
    int32_t id;
    int8_t actor;
    uint8_t next;  // the next child (edge index) to expand
  };

  // rules_tree.py walk (rec): depth-first, children in action order, so node ids are pre-order. Iterative,
  // with the open decisions of the current line on an explicit stack: a rule list that re-raises by the
  // minimum can make a line as long as the stack / min-raise, which must not overflow a thread's call stack
  // (GUI workers run check_spot); past CompileOptions::max_depth actions it stops with a diagnostic.
  void expand(const State& root) {
    std::vector<Frame> line;
    open(root, -1, 0xFF, line);
    while (!line.empty()) {
      Frame& f = line.back();
      const Node& nd = t_.nodes_[size_t(f.id)];
      if (f.next == nd.num_edges) {
        line.pop_back();
        continue;
      }
      const uint8_t i = f.next++;
      Edge& e = t_.edges_[size_t(nd.first_edge) + i];
      e.child = int32_t(t_.nodes_.size());
      const State child = apply(f.s, f.actor, Act{e.kind, e.to});
      open(child, f.id, i, line);  // may grow `line`: f, nd and e are not used past this point
    }
  }

  // Adds the node of state s; a decision goes onto `line` for its children.
  void open(const State& s, int32_t parent, uint8_t index, std::vector<Frame>& line) {
    const int32_t id = new_node(s, parent, index);
    TreeCounts& c = t_.counts_;
    const Node& nd0 = t_.nodes_[size_t(id)];
    if (nd0.live == 1) {
      t_.nodes_[size_t(id)].kind = NodeKind::kFold;
      ++c.fold_terminals;
      return;
    }
    int p = next_actor(s);
    // Everyone else folded or all-in and the actor already matches: nothing left to decide.
    if (p >= 0) {
      bool others = false;
      for (int q = 0; q < n_; ++q) others |= q != p && !s.is_folded(q) && s.behind[size_t(q)] > 0;
      if (!others && s.commit[size_t(p)] >= call_to(s, p)) p = -1;
    }
    if (p < 0) {
      int with_chips = 0;
      for (int q = 0; q < n_; ++q) with_chips += !s.is_folded(q) && s.behind[size_t(q)] > 0;
      Node& nd = t_.nodes_[size_t(id)];
      if (with_chips <= 1) {
        nd.kind = NodeKind::kShowdown;
        ++c.allin_terminals;
        ++c.allin_by_players[nd.live];
        return;
      }
      if (nd.live > sp_.max_postflop_players)
        throw TreeError{"/tree", "a flop root with " + std::to_string(nd.live) +
                                     " live seats under max_postflop_players " +
                                     std::to_string(sp_.max_postflop_players) + " at " + t_.path(id) +
                                     " (internal error: spot_v2.md §5.5)"};
      nd.kind = NodeKind::kFlopRoot;
      nd.pot_type = pot_type_of_level(s.level);
      for (size_t r = 0; r < sp_.postflop.size(); ++r) {
        const PostflopRule& pr = sp_.postflop[r];
        if ((pr.pot_types == 0 || ((pr.pot_types >> int(nd.pot_type)) & 1)) &&
            (pr.players == 0 || pr.players == nd.live)) {
          nd.postflop = int16_t(r);
          break;
        }
      }
      ++c.flop_roots;
      ++c.flop_by_pot_type[size_t(nd.pot_type)];
      return;
    }
    if (line.size() >= opts_.max_depth)  // every node above this one on the line is a decision
      throw TreeError{"/tree/preflop",
                      "a line of the preflop tree has more than " + std::to_string(opts_.max_depth) +
                          " actions (CompileOptions::max_depth): the rules keep re-raising by the minimum "
                          "(a size below the minimum raise with neither fold nor call, or `raise` alone)",
                      true};
    std::array<Act, 4 + kMaxRaiseSizes> acts;
    int16_t rule = kRuleDefault;
    const int k = legal(s, p, acts, rule);
    if (k == 0)
      throw TreeError{"/tree/preflop", "no legal action at " + t_.path(id) + " (seat " + sp_.ids[size_t(p)] +
                                           "; the matching rule offers nothing legal there)"};
    {
      Node& nd = t_.nodes_[size_t(id)];
      nd.kind = NodeKind::kDecision;
      nd.actor = int8_t(p);
      nd.rule = rule;
      nd.first_edge = int32_t(t_.edges_.size());
      nd.num_edges = uint8_t(k);
    }
    for (int i = 0; i < k; ++i) t_.edges_.push_back({acts[size_t(i)].kind, acts[size_t(i)].to, -1});
    ++c.decisions;
    c.actions += k;
    c.max_actions = std::max(c.max_actions, k);
    line.push_back({s, id, int8_t(p), 0});
  }

  const RulesSpot& sp_;
  const CompileOptions& opts_;
  PreflopTree& t_;
  const int n_, sb_, bb_;
  uint16_t all_ = 0;
  std::vector<uint16_t> seat_mask_;
  mutable std::vector<uint8_t> rule_used_;
  struct Clamp {
    int64_t count = 0;
    int32_t first_node = 0;
  };
  std::map<std::pair<size_t, size_t>, Clamp> clamps_;  // (rule, size index), ordered for the diagnostics
};

CompileResult compile(const RulesSpot& spot, const CompileOptions& opts) {
  CompileResult res;
  for (Diagnostic& d : validate(spot))
    if (d.severity >= Diagnostic::kError) res.diagnostics.push_back(std::move(d));
  if (!res.diagnostics.empty()) return res;
  RuleCompiler rc(spot, opts, res.tree);
  try {
    rc.run();
  } catch (const TreeError& e) {
    res.tree = PreflopTree{};
    res.too_large = e.too_large;
    res.diagnostics.push_back({Diagnostic::kError, e.pointer, e.message});
    return res;
  }
  rc.clamped_sizes(res.diagnostics);
  rc.unused_rules(res.diagnostics);
  res.ok = true;
  return res;
}

CompileResult compile_json(std::string_view spot_json, const CompileOptions& opts) {
  ParsedSpot p = parse_rules_spot(spot_json);
  if (!p.ok()) {
    CompileResult res;
    res.diagnostics = std::move(p.diagnostics);
    return res;
  }
  CompileResult res = compile(p.spot, opts);
  p.diagnostics.insert(p.diagnostics.end(), std::make_move_iterator(res.diagnostics.begin()),
                       std::make_move_iterator(res.diagnostics.end()));
  res.diagnostics = std::move(p.diagnostics);
  return res;
}

}  // namespace gs::mccfr::rules
