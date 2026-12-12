// The rule compiler: a gs.spot/2 rules tree -> the N-seat public preflop tree (MC3; docs/design/mc3.md).
//
// The semantics are docs/design/spot_v2.md §5 exactly as tools/mccfr/rules_tree.py executes them (the
// interpreter is the arbiter): the betting state of §5.1, the predicates of §5.2, the cap and rules 1-7 of
// §5.3, the actions and sizes of §5.4 and the end of the round of §5.5. Each helper names its interpreter
// counterpart. The state is fixed-size (at most 10 seats: arrays and bit masks), so expanding 10-max with
// two sizes per level (58k nodes) takes milliseconds.
//
// MC21a (spot_v2.md §5.9, docs/design/mc21.md): tree.edits change a decision's menu (allowed kinds and raise
// sizes), never its actions: base_menu() (the cap, the first matching rule or the default), then the pattern
// edits whose target holds and the node edits at the node, then build() (rules 1, 4-7 and §5.4) and last the
// node's raise removes. Node edits are found by following their selectors down the line as it is expanded
// (Frame::pending), so every selector is resolved against the final edited tree in the one pass. Without edits
// none of that runs and the tree is the rules' tree bit for bit.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <tuple>

#include "gpusolver/mccfr/preflop_tree.hpp"

namespace gs::mccfr::rules {

namespace {

// The betting state while the tree is expanded (rules_tree.py State). Antes are constant
// (PreflopTree::dead_).
struct State {
  std::array<int64_t, kMaxSeats> commit{}, behind{};
  uint16_t folded = 0, vol = 0, acted = 0, can_raise = 0;
  int level = 0, last_aggressor = -1, callers = 0, limpers = 0, to_act = 0;
  int opener = -1;  // MC21a: the seat that made the first raise (opener_position)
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

// Allowed-kind bits in AllowBit order: fold, check, call, raise, allin.
constexpr int kBits = 5;
constexpr int kBitFold = 0, kBitCheck = 1, kBitCall = 2, kBitRaise = 3, kBitAllIn = 4;

// rules_tree.py Menu: the input of build() at one decision.
struct SizeRef {
  const RaiseSize* z = nullptr;
  ActionSource src;
};
struct Menu {
  uint8_t allow = 0;  // AllowBit set
  int n = 0;          // sizes
  std::array<SizeRef, kMaxRaiseSizes> sizes;
  int32_t allow_src = -1;  // the edit whose set_menu `allow` is the menu's (-1: the base)
  std::array<ActionSource, kBits> kind_src;
};

// What build() made of one menu size.
struct SizeOut {
  int64_t to = 0;  // the raise-to it became (when not dropped)
  bool clamped_min = false, clamped_max = false, dropped = false;
};

// build()'s result: the actions and how each menu size fared.
struct Built {
  int k = 0;
  std::array<Act, 4 + kMaxRaiseSizes> acts;
  bool evaluated = false;  // the sizes were evaluated (raise allowed, betting open, all-in above the bet)
  std::array<SizeOut, kMaxRaiseSizes> out;
  int64_t max_raise_to = -1;  // pot-limit: the raise to the maximum that "allin" / "max" became
  bool rule7_fold = false;    // fold offered by rule 7 although the menu has none
  bool rule7_allin = false;   // all-in (or the maximum) offered by rule 7 although the menu has none
  bool same_actions(const Built& o) const {
    if (k != o.k) return false;
    for (int i = 0; i < k; ++i)
      if (acts[size_t(i)].kind != o.acts[size_t(i)].kind || acts[size_t(i)].to != o.acts[size_t(i)].to) return false;
    return true;
  }
};

// A node edit or anchored pattern whose selector has matched the line down to this node (matched steps).
struct Pending {
  int32_t edit;
  int32_t matched;
  bool followed;  // a child continues it
};

}  // namespace

class RuleCompiler {
 public:
  RuleCompiler(const RulesSpot& sp, const CompileOptions& opts, PreflopTree& out)
      : sp_(sp), opts_(opts), t_(out), n_(sp.seats()), sb_(sb_seat(n_)), bb_(bb_seat(n_)) {
    all_ = uint16_t((1u << n_) - 1);
    names_ = position_names(n_);
    // Per rule: the seats its position / seat predicates admit (both must hold when both are given).
    rule_masks_.reserve(sp.preflop.size());
    for (const PreflopRule& r : sp.preflop) rule_masks_.push_back(masks_of(r.when));
    rule_used_.assign(sp.preflop.size(), 0);
    // MC21a: the edits' predicates, the patterns without an anchor (in list order), per edit its bookkeeping.
    const size_t ne = sp.edits.size();
    edit_masks_.resize(ne);
    for (size_t i = 0; i < ne; ++i) {
      const PreflopEdit& e = sp.edits[i];
      if (e.has_when) edit_masks_[i] = masks_of(e.when);
      if (e.pattern() && !e.has_at) global_patterns_.push_back(int32_t(i));
    }
    matched_.assign(ne, 0);
    changed_.assign(ne, 0);
    fail_step_.assign(ne, -1);
    target_.assign(ne, -1);
    action_stale_.assign(ne, 0);
    refused_.assign(ne, 0);
    edit_msg_.assign(ne, {});
    scopes_.emplace_back();  // scope 0: no anchored pattern active
  }

  void run() {
    t_.n_ = n_;
    t_.spot_ = sp_;
    t_.positions_ = position_names(n_);
    t_.dead_.assign(size_t(n_), 0);
    std::vector<Pending> pending;
    for (size_t i = 0; i < sp_.edits.size(); ++i)
      if (sp_.edits[i].has_at) pending.push_back({int32_t(i), 0, false});
    expand(initial_state(), std::move(pending));
    // Dense decision indices and action offsets (node-id order).
    t_.action_offset_.push_back(0);
    for (size_t id = 0; id < t_.nodes_.size(); ++id) {
      Node& nd = t_.nodes_[id];
      if (nd.kind != NodeKind::kDecision) continue;
      nd.decision = int32_t(t_.decisions_.size());
      t_.decisions_.push_back(int32_t(id));
      t_.action_offset_.push_back(t_.action_offset_.back() + nd.num_edges);
    }
    if (opts_.provenance) {
      t_.node_edit_off_.push_back(uint32_t(t_.node_edits_.size()));
      t_.base_off_.push_back(uint32_t(t_.base_edges_.size()));
      t_.src_off_.push_back(uint32_t(t_.src_.size()));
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

  // MC21a: per edit its status and diagnostic (stale, refused, unmatched, no effect), then the aggregated notes
  // (actions an edit asks for that are not offered, sizes clamped or dropped). rules_tree.py EditReport.finish.
  void edit_report(Diagnostics& d, std::vector<EditStatus>& st) const {
    st.assign(sp_.edits.size(), {});
    for (size_t i = 0; i < sp_.edits.size(); ++i) {
      const PreflopEdit& e = sp_.edits[i];
      const std::string base = "/tree/edits/" + std::to_string(i);
      EditStatus& s = st[i];
      s.decisions = matched_[i];
      s.changed = changed_[i];
      if (e.has_at && fail_step_[i] < 0 && target_[i] >= 0) s.node = target_[i];
      std::string ptr;
      int32_t sev = Diagnostic::kError;
      if (refused_[i]) {
        s.status = EditStatus::kError;
        s.message = edit_msg_[i];
        ptr = base + "/size";
      } else if (e.has_at && (fail_step_[i] >= 0 || not_decision(i))) {
        s.status = EditStatus::kStale;
        if (fail_step_[i] >= 0) {
          const SelectorWalk w = t_.walk_selector(e.at);
          s.stale_step = fail_step_[i];
          s.message = w.ok ? "the selector does not resolve" : w.message;
        } else {
          s.stale_step = int32_t(e.at.size());
          const NodeKind k = t_.node(target_[i]).kind;
          s.message = "the selector names " +
                      std::string(k == NodeKind::kFold       ? "a fold terminal"
                                  : k == NodeKind::kShowdown ? "an all-in showdown"
                                                             : "a flop root") +
                      " (" + t_.path(target_[i]) + "), not a decision";
        }
        ptr = base + "/at";
      } else if (action_stale_[i]) {
        s.status = EditStatus::kStale;
        s.message = edit_msg_[i];
        ptr = base + "/action";
      } else if (e.pattern() && matched_[i] == 0) {
        s.status = EditStatus::kUnmatched;
        s.message = "the pattern matches no decision of this tree";
        ptr = base;
        sev = Diagnostic::kWarning;
      } else if (changed_[i] == 0) {
        s.status = EditStatus::kNoEffect;
        s.message = "no effect: the " + std::to_string(matched_[i]) +
                    (matched_[i] == 1 ? " decision it applies at offers" : " decisions it applies at offer") +
                    " the same actions without it";
        ptr = base;
        sev = Diagnostic::kInfo;
      } else {
        s.status = EditStatus::kApplied;
      }
      if (!ptr.empty()) d.push_back({sev, ptr, s.message});
    }
    for (const auto& [key, n] : notes_) {
      const auto& [i, suffix, code] = key;
      const std::string where = n.count == 1 ? " at " + t_.path(n.first_node)
                                             : " at " + std::to_string(n.count) + " decisions (first at " +
                                                   t_.path(n.first_node) + ")";
      d.push_back({n.severity, "/tree/edits/" + std::to_string(i) + suffix, note_text(code) + where});
    }
  }

  bool edit_errors() const {
    for (size_t i = 0; i < sp_.edits.size(); ++i)
      if (refused_[i] || action_stale_[i] || (sp_.edits[i].has_at && (fail_step_[i] >= 0 || not_decision(i))))
        return true;
    return false;
  }

 private:
  struct WhenMasks {
    uint16_t seat = 0;      // the actor's position / seat predicates
    uint16_t aggressor = 0;  // aggressor_position (MC21a); all seats when unset
    uint16_t opener = 0;     // opener_position (MC21a)
  };

  // Seats whose canonical position is listed (heads-up the SB also answers to BTN).
  uint16_t position_mask(const std::vector<std::string>& names) const {
    uint16_t m = 0;
    for (int q = 0; q < n_; ++q) {
      const bool alias = n_ == 2 && q == sb_ && contains(names, "BTN");
      if (alias || contains(names, names_[size_t(q)])) m |= uint16_t(1u << q);
    }
    return m;
  }
  WhenMasks masks_of(const When& w) const {
    WhenMasks k;
    uint16_t m = all_;
    if (!w.position.empty()) m &= position_mask(w.position);
    if (!w.seat.empty()) {
      uint16_t sm = 0;
      for (int q = 0; q < n_; ++q)
        if (contains(w.seat, sp_.ids[size_t(q)])) sm |= uint16_t(1u << q);
      m &= sm;
    }
    k.seat = m;
    k.aggressor = w.aggressor_position.empty() ? all_ : position_mask(w.aggressor_position);
    k.opener = w.opener_position.empty() ? all_ : position_mask(w.opener_position);
    return k;
  }

  static bool contains(const std::vector<std::string>& v, const char* x) {
    return std::find(v.begin(), v.end(), x) != v.end();
  }
  static bool contains(const std::vector<std::string>& v, const std::string& x) {
    return std::find(v.begin(), v.end(), x) != v.end();
  }

  bool not_decision(size_t i) const {
    return target_[i] >= 0 && t_.node(target_[i]).kind != NodeKind::kDecision;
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
  // rules_tree.py limp_refused: rule 4a refuses this passive action.
  bool limp_refused(const State& s, int p, int64_t to) const {
    return !sp_.open_limps && is_limp(s, p, to) && !folded_to_sb(s, p);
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

  // rules_tree.py matches: the predicates of §5.2 (and MC21a's aggressor_position, opener_position).
  bool matches(const State& s, int p, const When& w, const WhenMasks& mk) const {
    if (!((mk.seat >> p) & 1)) return false;
    if (w.level >= 0 && s.level != w.level) return false;
    if (w.level_gte >= 0 && s.level < w.level_gte) return false;
    if (w.level_lte >= 0 && s.level > w.level_lte) return false;
    if (w.facing && !((w.facing >> int(facing_of(s))) & 1)) return false;
    if (!w.aggressor_position.empty() && (s.last_aggressor < 0 || !((mk.aggressor >> s.last_aggressor) & 1)))
      return false;
    if (!w.opener_position.empty() && (s.opener < 0 || !((mk.opener >> s.opener) & 1))) return false;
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

  // rules_tree.py base_menu: step 1 of the menu pipeline. The cap (rule 1, with MC20a's sizes under
  // capped_raises "rules"), else the first matching rule, else the default (rule 3).
  void base_menu(const State& s, int p, bool capped, Menu& m, int16_t& rule) const {
    m = Menu{};
    m.allow = kAllowFold | kAllowCheck | kAllowCall;  // rule 3: no match, passive options only
    rule = kRuleDefault;
    for (size_t r = 0; r < sp_.preflop.size(); ++r)
      if (matches(s, p, sp_.preflop[r].when, rule_masks_[r])) {
        const PreflopRule& pr = sp_.preflop[r];
        m.allow = pr.allow;
        m.n = int(pr.raise.size());  // validate(): at most kMaxRaiseSizes
        for (int j = 0; j < m.n; ++j)
          m.sizes[size_t(j)] = {&pr.raise[size_t(j)], {ActionSource::kRule, int16_t(r), int8_t(j)}};
        rule = int16_t(r);
        break;
      }
    ActionSource ks;
    ks.kind = rule >= 0 ? ActionSource::kRule : ActionSource::kDefault;
    ks.index = rule;
    if (capped) {
      // Rule 1: fold, check or all-in. With capped_raises "rules" (MC20a) also the raise sizes of the
      // matching rule when it allows `raise` (the node keeps that rule's index): a raise never closes the
      // round, so it cannot make a multiway flop, and the calls stay capped (rules 1, 5, 6).
      if (sp_.capped_raises == CappedRaises::kRules && rule >= 0 && (m.allow & kAllowRaise)) {
        m.allow = kAllowFold | kAllowCheck | kAllowAllIn | kAllowRaise;
      } else {
        m.allow = kAllowFold | kAllowCheck | kAllowAllIn;
        m.n = 0;
        rule = kRuleCap;
      }
      m.kind_src.fill({ActionSource::kCap});
      if (m.allow & kAllowRaise) m.kind_src[kBitRaise] = ks;
    } else {
      m.kind_src.fill(ks);
    }
  }

  // rules_tree.py build_actions: canonical order fold, check, call, raises ascending, all-in. Pure: the
  // caller records what the sizes did (pot-limit clamps of rule sizes, the edits' notes).
  void build(const State& s, int p, const Menu& m, bool capped, Built& b) const {
    b.k = 0;
    b.evaluated = false;
    b.max_raise_to = -1;
    b.rule7_fold = b.rule7_allin = false;
    const int64_t cur = s.current_bet;
    const int64_t to_call = cur - s.commit[size_t(p)];
    const int64_t allin_to = eff_allin(s, p);
    uint8_t allow = m.allow;
    if (capped) allow &= uint8_t(~kAllowCall);  // rule 1: a capped seat never calls by its menu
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
      b.rule7_allin = allin_ok && !(allow & kAllowAllIn);
    }
    if (call_ok && !passive_ok(s, p, to, capped)) {
      call_ok = false;
      b.rule7_fold = !(allow & kAllowFold);
      fold_ok = true;
    }
    auto& acts = b.acts;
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
    if ((allow & kAllowRaise) && m.n > 0 && can_raise && allin_to > cur) {
      b.evaluated = true;
      const int64_t min_to = cur + s.min_raise_inc;
      for (int j = 0; j < m.n; ++j) {
        const RaiseSize& z = *m.sizes[size_t(j)].z;
        SizeOut& o = b.out[size_t(j)];
        o = SizeOut{};
        double r = z.unit == RaiseSize::Unit::kBb      ? z.value * double(sp_.bb)
                   : z.unit == RaiseSize::Unit::kTimes ? z.value * double(cur)
                                                       : z.value;
        r += z.per_caller_bb * double(sp_.bb) * double(s.callers);
        const int64_t rounded = round_chips(r);
        int64_t t = std::max(rounded, min_to);
        o.clamped_min = rounded < min_to;
        if (pl_capped) {
          o.clamped_max = rounded > pmax;
          t = std::min(t, pmax);
        } else if (t >= allin_to) {
          o.dropped = true;
          continue;  // the all-in, if allowed, covers it
        }
        o.to = t;
        add_raise(t);
      }
    }
    if (allin_ok && pl_capped) {
      add_raise(pmax);
      b.max_raise_to = pmax;
      allin_ok = false;
    }
    std::sort(acts.begin() + first, acts.begin() + k, [](const Act& a, const Act& c) { return a.to < c.to; });
    if (allin_ok) acts[size_t(k++)] = {ActKind::kAllIn, allin_to};  // may be an incomplete raise
    b.k = k;
  }

  // A rule size above the pot-limit maximum at a decision (the plo.md §5.3 warning; pl3r.md §4). Called while the
  // node being expanded is the last one created.
  void note_clamp(size_t rule, size_t j) {
    Clamp& c = clamps_[{rule, j}];
    if (c.count++ == 0) c.first_node = int32_t(t_.nodes_.size()) - 1;
  }

  // ---- MC21a: the edits (rules_tree.py apply_menu_op, edited_actions) ----

  ActionSource edit_source(int32_t i, PreflopEdit::Op op) const {
    ActionSource a;
    a.kind = sp_.edits[size_t(i)].pattern()        ? ActionSource::kEditPattern
             : op == PreflopEdit::Op::kAddSize      ? ActionSource::kEditAddSize
                                                    : ActionSource::kEditSetMenu;
    a.index = int16_t(i);
    return a;
  }

  // Steps 2-3 of the menu pipeline: one set_menu, add_size or kind remove.
  void apply_menu_op(int32_t i, Menu& m, int32_t node) {
    const PreflopEdit& e = sp_.edits[size_t(i)];
    const ActionSource src = edit_source(i, e.op);
    switch (e.op) {
      case PreflopEdit::Op::kSetMenu:
        if (e.has_allow) {
          m.allow = e.allow;
          m.allow_src = i;
          m.kind_src.fill(src);
        }
        if (e.has_raise) {
          m.n = int(e.raise.size());  // parse: at most kMaxRaiseSizes
          for (int j = 0; j < m.n; ++j) {
            ActionSource z = src;
            z.size = int8_t(j);
            m.sizes[size_t(j)] = {&e.raise[size_t(j)], z};
          }
          if (m.n > 0) {
            m.allow |= kAllowRaise;
            m.kind_src[kBitRaise] = src;
          }
        }
        break;
      case PreflopEdit::Op::kAddSize: {
        bool dup = false;
        for (int j = 0; j < m.n; ++j) {
          const RaiseSize& z = *m.sizes[size_t(j)].z;
          dup |= z.unit == e.size.unit && z.value == e.size.value && z.per_caller_bb == e.size.per_caller_bb;
        }
        if (!dup) {
          if (m.n >= kMaxRaiseSizes) {
            if (!refused_[size_t(i)]) {
              refused_[size_t(i)] = 1;
              edit_msg_[size_t(i)] = "more than " + std::to_string(kMaxRaiseSizes) + " raise sizes at " + t_.path(node) +
                                     ": the size is not added";
            }
            return;
          }
          ActionSource z = src;
          z.size = 0;
          m.sizes[size_t(m.n++)] = {&e.size, z};
        }
        if (!(m.allow & kAllowRaise)) m.kind_src[kBitRaise] = src;
        m.allow |= kAllowRaise;
        break;
      }
      case PreflopEdit::Op::kRemoveAction: {  // a kind remove; raise removes act on the built list
        static const uint8_t kBit[] = {kAllowFold, kAllowCheck, kAllowCall, 0, kAllowAllIn};
        m.allow &= uint8_t(~kBit[e.action.kind]);
        break;
      }
    }
  }

  // An edit's note at a node, aggregated per (edit, pointer, condition).
  void note(int32_t i, std::string suffix, int code, int32_t sev, int32_t node) {
    Note& n = notes_[{i, std::move(suffix), code}];
    if (n.count++ == 0) {
      n.first_node = node;
      n.severity = sev;
    }
  }
  enum NoteCode : int { kNoteFold, kNoteCap, kNoteLimp, kNoteReopen, kNoteMin, kNoteMax, kNoteDropped };
  static std::string note_text(int code) {
    switch (code) {
      case kNoteFold: return "fold is not offered: nothing to fold to";
      case kNoteCap:
        return "call is not offered: the cap (a seat that would put more than max_postflop_players in the pot "
               "never calls; raises and the all-in stay)";
      case kNoteLimp: return "not offered: a limp needs tree.open_limps (rule 4a)";
      case kNoteReopen: return "raise is not offered: betting is not reopened (an incomplete all-in raise)";
      case kNoteMin: return "below the minimum raise: raised to it";
      case kNoteMax: return "above the pot-limit maximum: it plays as the maximum";
      case kNoteDropped: return "at or above the effective all-in: dropped (the all-in covers it)";
    }
    return "?";
  }

  // Per-edge sources of a decision's actions (provenance).
  void record_sources(const Menu& m, const Built& b, const bool* removed, bool capped) {
    const uint8_t allow = capped ? uint8_t(m.allow & ~kAllowCall) : m.allow;
    for (int a = 0; a < b.k; ++a) {
      if (removed[a]) continue;
      t_.src_off_.push_back(uint32_t(t_.src_.size()));
      const Act& x = b.acts[size_t(a)];
      switch (x.kind) {
        case ActKind::kFold:
          t_.src_.push_back(b.rule7_fold ? ActionSource{ActionSource::kCap} : m.kind_src[kBitFold]);
          break;
        case ActKind::kCheck:
          t_.src_.push_back(m.kind_src[kBitCheck]);
          break;
        case ActKind::kCall:
          // a call by the menu, else the all-in that is a call (not above the bet, or betting not reopened)
          t_.src_.push_back((allow & kAllowCall) ? m.kind_src[kBitCall] : m.kind_src[kBitAllIn]);
          break;
        case ActKind::kAllIn:
          t_.src_.push_back(b.rule7_allin ? ActionSource{ActionSource::kCap} : m.kind_src[kBitAllIn]);
          break;
        case ActKind::kRaise: {
          bool first = true;
          if (b.evaluated)
            for (int j = 0; j < m.n; ++j) {
              const SizeOut& o = b.out[size_t(j)];
              if (o.dropped || o.to != x.to) continue;
              ActionSource z = m.sizes[size_t(j)].src;
              z.merged = !first;
              z.clamped_min = o.clamped_min;
              z.clamped_max = o.clamped_max;
              t_.src_.push_back(z);
              first = false;
            }
          if (b.max_raise_to == x.to) {
            ActionSource z = b.rule7_allin ? ActionSource{ActionSource::kCap} : m.kind_src[kBitAllIn];
            z.merged = !first;
            t_.src_.push_back(z);
          }
          break;
        }
      }
    }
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
        if (s.level == 0) s.opener = p;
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
    if (opts_.provenance) {
      t_.node_edit_off_.push_back(uint32_t(t_.node_edits_.size()));
      t_.base_off_.push_back(uint32_t(t_.base_edges_.size()));
    }
    return id;
  }

  // One decision on the current line whose children are still being expanded.
  struct Frame {
    State s;
    int32_t id;
    int8_t actor;
    uint8_t next;                  // the next child (edge index) to expand
    std::vector<Pending> pending;  // MC21a: selectors that go on below this node
    int32_t scope;                 // MC21a: scopes_ index of the anchored patterns active here
  };

  // rules_tree.py walk (rec): depth-first, children in action order, so node ids are pre-order. Iterative,
  // with the open decisions of the current line on an explicit stack: a rule list that re-raises by the
  // minimum can make a line as long as the stack / min-raise, which must not overflow a thread's call stack
  // (GUI workers run check_spot); past CompileOptions::max_depth actions it stops with a diagnostic.
  void expand(const State& root, std::vector<Pending> pending) {
    std::vector<Frame> line;
    open(root, -1, 0xFF, line, std::move(pending), 0);
    while (!line.empty()) {
      Frame& f = line.back();
      const Node& nd = t_.nodes_[size_t(f.id)];
      if (f.next == nd.num_edges) {
        for (const Pending& x : f.pending)  // a selector step no child matched
          if (!x.followed) fail_step_[size_t(x.edit)] = x.matched;
        line.pop_back();
        continue;
      }
      const uint8_t i = f.next++;
      Edge& e = t_.edges_[size_t(nd.first_edge) + i];
      e.child = int32_t(t_.nodes_.size());
      std::vector<Pending> next;
      if (!f.pending.empty()) {
        const auto es = std::span<const Edge>(t_.edges_.data() + nd.first_edge, nd.num_edges);
        int nraise = 0, rank = 0;
        for (int a = 0; a < int(es.size()); ++a)
          if (es[size_t(a)].kind == ActKind::kRaise) {
            ++nraise;
            if (a <= int(i)) ++rank;
          }
        const std::string& actor = sp_.ids[size_t(f.actor)];
        for (Pending& x : f.pending)
          if (step_matches(sp_.edits[size_t(x.edit)].at[size_t(x.matched)], actor, e,
                           e.kind == ActKind::kRaise ? rank : 0, nraise)) {
            next.push_back({x.edit, x.matched + 1, false});
            x.followed = true;
          }
      }
      const State child = apply(f.s, f.actor, Act{e.kind, e.to});
      open(child, f.id, i, line, std::move(next), f.scope);  // may grow `line`: f, nd and e are not used past this point
    }
  }

  // Adds the node of state s; a decision goes onto `line` for its children.
  void open(const State& s, int32_t parent, uint8_t index, std::vector<Frame>& line, std::vector<Pending> pending,
            int32_t scope) {
    const int32_t id = new_node(s, parent, index);
    TreeCounts& c = t_.counts_;
    // MC21a: selectors that end here (node edits apply here, anchored patterns from here down).
    std::vector<int32_t> done;
    if (!pending.empty()) {
      std::vector<Pending> moving;
      bool anchors = false;
      for (const Pending& x : pending) {
        if (size_t(x.matched) == sp_.edits[size_t(x.edit)].at.size()) {
          done.push_back(x.edit);
          target_[size_t(x.edit)] = id;
          anchors |= sp_.edits[size_t(x.edit)].pattern();
        } else {
          moving.push_back(x);
        }
      }
      pending = std::move(moving);
      if (anchors) {
        std::vector<int32_t> sc = scopes_[size_t(scope)];
        for (int32_t i : done)
          if (sp_.edits[size_t(i)].pattern()) sc.push_back(i);
        std::sort(sc.begin(), sc.end());
        scope = int32_t(scopes_.size());
        scopes_.push_back(std::move(sc));
      }
    }
    const Node& nd0 = t_.nodes_[size_t(id)];
    if (nd0.live == 1) {
      t_.nodes_[size_t(id)].kind = NodeKind::kFold;
      ++c.fold_terminals;
      for (const Pending& x : pending) fail_step_[size_t(x.edit)] = x.matched;  // a step past a terminal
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
      for (const Pending& x : pending) fail_step_[size_t(x.edit)] = x.matched;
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
    const bool capped = in_pot_after(s, p) > sp_.max_postflop_players;
    Menu m;
    int16_t rule = kRuleDefault;
    base_menu(s, p, capped, m, rule);
    if (rule >= 0) rule_used_[size_t(rule)] = 1;
    // MC21a: the edits at this decision, in pipeline order: patterns whose target holds (list order), node
    // menu ops (list order), node raise removes.
    std::vector<int32_t> ops, removes;
    if (!sp_.edits.empty()) {
      const std::vector<int32_t>& anchored = scopes_[size_t(scope)];
      auto pattern_here = [&](int32_t i) {
        return matches(s, p, sp_.edits[size_t(i)].when, edit_masks_[size_t(i)]);
      };
      // merge the unanchored and the active anchored patterns in index order
      size_t a = 0, g = 0;
      while (a < anchored.size() || g < global_patterns_.size()) {
        const int32_t i = g < global_patterns_.size() && (a == anchored.size() || global_patterns_[g] < anchored[a])
                              ? global_patterns_[g++]
                              : anchored[a++];
        if (pattern_here(i)) ops.push_back(i);
      }
      std::sort(done.begin(), done.end());
      for (int32_t i : done) {
        const PreflopEdit& e = sp_.edits[size_t(i)];
        if (e.pattern()) continue;
        (e.raise_remove() ? removes : ops).push_back(i);
      }
    }
    Built b;
    bool removed[4 + kMaxRaiseSizes] = {};
    int kept = 0;
    std::vector<int32_t> applied;
    Built base;
    bool changed_node = false;
    if (ops.empty() && removes.empty()) {
      build(s, p, m, capped, b);
      kept = b.k;
    } else {
      build(s, p, m, capped, base);
      b = base;
      for (int32_t i : ops) {
        apply_menu_op(i, m, id);
        Built nb;
        build(s, p, m, capped, nb);
        ++matched_[size_t(i)];
        if (!nb.same_actions(b)) ++changed_[size_t(i)];
        b = nb;
        applied.push_back(i);
      }
      // Step 5: raise removes, each naming a raise of the built list by rank of count.
      int raise_idx[4 + kMaxRaiseSizes];
      int nraise = 0;
      for (int a = 0; a < b.k; ++a)
        if (b.acts[size_t(a)].kind == ActKind::kRaise) raise_idx[nraise++] = a;
      for (int32_t i : removes) {
        ++matched_[size_t(i)];
        applied.push_back(i);
        const SelStep& st = sp_.edits[size_t(i)].action;
        if (nraise == st.count) {
          removed[raise_idx[st.rank - 1]] = true;
          ++changed_[size_t(i)];
        } else if (!action_stale_[size_t(i)]) {
          action_stale_[size_t(i)] = 1;
          std::string offers;
          for (int a = 0; a < b.k; ++a) offers += (offers.empty() ? "" : ", ") + PreflopTree::token(Edge{b.acts[size_t(a)].kind, b.acts[size_t(a)].to, -1});
          edit_msg_[size_t(i)] = "`" + st.text() + "`: the node has " +
                                 (nraise == 0 ? std::string("no sized raise") : std::to_string(nraise) + (nraise == 1 ? " sized raise" : " sized raises")) +
                                 " (" + offers + " at " + t_.path(id) + ")";
        }
      }
      for (int a = 0; a < b.k; ++a) kept += !removed[a];
      edit_notes(s, p, capped, m, b, id);
      changed_node = kept != base.k;
      for (int a = 0, x = 0; !changed_node && a < b.k; ++a) {
        if (removed[a]) continue;
        changed_node = b.acts[size_t(a)].kind != base.acts[size_t(x)].kind || b.acts[size_t(a)].to != base.acts[size_t(x)].to;
        ++x;
      }
    }
    // Rule sizes that played as the pot-limit maximum (the existing warning; edits' sizes are noted above).
    if (b.evaluated)
      for (int j = 0; j < m.n; ++j)
        if (m.sizes[size_t(j)].src.kind == ActionSource::kRule && b.out[size_t(j)].clamped_max)
          note_clamp(size_t(m.sizes[size_t(j)].src.index), size_t(m.sizes[size_t(j)].src.size));
    if (kept == 0) {
      if (!applied.empty())
        throw TreeError{"/tree/edits/" + std::to_string(applied.back()),
                        "no legal action at " + t_.path(id) + " (seat " + sp_.ids[size_t(p)] +
                            ") after the tree edits there"};
      throw TreeError{"/tree/preflop", "no legal action at " + t_.path(id) + " (seat " + sp_.ids[size_t(p)] +
                                           "; the matching rule offers nothing legal there)"};
    }
    {
      Node& nd = t_.nodes_[size_t(id)];
      nd.kind = NodeKind::kDecision;
      nd.actor = int8_t(p);
      nd.rule = rule;
      nd.first_edge = int32_t(t_.edges_.size());
      nd.num_edges = uint8_t(kept);
    }
    for (int i = 0; i < b.k; ++i)
      if (!removed[i]) t_.edges_.push_back({b.acts[size_t(i)].kind, b.acts[size_t(i)].to, -1});
    if (opts_.provenance) {
      for (int32_t i : applied) t_.node_edits_.push_back(int16_t(i));
      if (changed_node)
        for (int i = 0; i < base.k; ++i) t_.base_edges_.push_back({base.acts[size_t(i)].kind, base.acts[size_t(i)].to, -1});
      record_sources(m, b, removed, capped);
    }
    ++c.decisions;
    c.actions += kept;
    c.max_actions = std::max(c.max_actions, kept);
    line.push_back({s, id, int8_t(p), 0, std::move(pending), scope});
  }

  // rules_tree.py edited_actions (its diagnostics): what the menu's edit asked for and the node does not offer,
  // and the edits' sizes that were clamped or dropped.
  void edit_notes(const State& s, int p, bool capped, const Menu& m, const Built& b, int32_t id) {
    const int64_t to_call = s.current_bet - s.commit[size_t(p)];
    const int64_t allin_to = eff_allin(s, p);
    bool has[5] = {};
    for (int a = 0; a < b.k; ++a) has[int(b.acts[size_t(a)].kind)] = true;
    if (m.allow_src >= 0) {
      const int32_t k = m.allow_src;
      const PreflopEdit& ek = sp_.edits[size_t(k)];
      const int32_t sev = ek.pattern() ? Diagnostic::kInfo : Diagnostic::kWarning;
      for (size_t j = 0; j < ek.allow_tokens.size(); ++j) {
        const uint8_t bit = ek.allow_tokens[j];
        if (!(m.allow & bit)) continue;
        int code = -1;
        if (bit == kAllowFold && to_call == 0)
          code = kNoteFold;
        else if (bit == kAllowCall && to_call > 0 && !has[int(ActKind::kCall)])
          code = capped ? kNoteCap : limp_refused(s, p, call_to(s, p)) ? kNoteLimp : -1;
        else if (bit == kAllowCheck && to_call == 0 && !has[int(ActKind::kCheck)] &&
                 limp_refused(s, p, s.commit[size_t(p)]))
          code = kNoteLimp;
        else if (bit == kAllowRaise && !s.bit(s.can_raise, p) && allin_to > s.current_bet)
          code = kNoteReopen;
        if (code >= 0) note(k, "/allow/" + std::to_string(j), code, sev, id);
      }
    }
    if (!b.evaluated) return;
    for (int j = 0; j < m.n; ++j) {
      const ActionSource& src = m.sizes[size_t(j)].src;
      if (src.kind == ActionSource::kRule) continue;
      const SizeOut& o = b.out[size_t(j)];
      const std::string ptr = sp_.edits[size_t(src.index)].op == PreflopEdit::Op::kSetMenu
                                  ? "/raise/" + std::to_string(src.size)
                                  : "/size";
      if (o.dropped) {
        note(src.index, ptr, kNoteDropped, has[int(ActKind::kAllIn)] ? Diagnostic::kInfo : Diagnostic::kWarning, id);
      } else {
        if (o.clamped_min) note(src.index, ptr, kNoteMin, Diagnostic::kInfo, id);
        if (o.clamped_max) note(src.index, ptr, kNoteMax, Diagnostic::kWarning, id);
      }
    }
  }

  const RulesSpot& sp_;
  const CompileOptions& opts_;
  PreflopTree& t_;
  const int n_, sb_, bb_;
  uint16_t all_ = 0;
  std::vector<std::string> names_;
  std::vector<WhenMasks> rule_masks_;
  mutable std::vector<uint8_t> rule_used_;
  struct Clamp {
    int64_t count = 0;
    int32_t first_node = 0;
  };
  std::map<std::pair<size_t, size_t>, Clamp> clamps_;  // (rule, size index), ordered for the diagnostics
  // MC21a
  std::vector<WhenMasks> edit_masks_;
  std::vector<int32_t> global_patterns_;          // patterns without `at`, in list order
  std::vector<std::vector<int32_t>> scopes_;      // sets of active anchored patterns (sorted)
  std::vector<int32_t> matched_, changed_, fail_step_, target_;
  std::vector<uint8_t> action_stale_, refused_;
  std::vector<std::string> edit_msg_;
  struct Note {
    int64_t count = 0;
    int32_t first_node = 0;
    int32_t severity = Diagnostic::kInfo;
  };
  std::map<std::tuple<int32_t, std::string, int>, Note> notes_;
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
  res.built = true;
  if (!spot.edits.empty()) {
    rc.edit_report(res.diagnostics, res.edits);
    res.ok = !rc.edit_errors();
    return res;
  }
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
