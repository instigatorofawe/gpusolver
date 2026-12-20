// E9: runout reports, the line-frequency fallback and tree outlines over a SolveBackend (v02_queries.hpp;
// semantics in docs/design/gui_contracts.md §4.3-§4.4). The arithmetic of the runout report and of the
// fallbacks follows tools/dump_fixtures/compose_v02.cpp (the contract's reference) step for step, so on the
// same backend they give the same numbers bit for bit; the HU navigator computes line_freq itself (navigator.cpp).
#include "api/v02_queries.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include "gpusolver/api/hand_query.hpp"  // PL7e: the hand-space runout report
#include "gpusolver/api/poker.hpp"       // live_seat_view (UA1)
#include "gsol/gsol.hpp"
#include "nav/reach_mass.hpp"
#include "spot/spot.hpp"

namespace gs::api::detail {

namespace {

std::string card_name(int c) { return {"23456789TJQKA"[c / 4], "cdhs"[c % 4]}; }

std::vector<std::string> split_path(const std::string& path) {
  std::vector<std::string> out;
  if (path.empty() || path == "-") return out;
  size_t b = 0;
  for (;;) {
    const size_t e = path.find('/', b);
    out.push_back(path.substr(b, e == std::string::npos ? std::string::npos : e - b));
    if (e == std::string::npos) break;
    b = e + 1;
  }
  return out;
}
std::string join_steps(const std::vector<std::string>& steps, size_t from, size_t to) {
  std::string s;
  for (size_t i = from; i < to; ++i) s += (s.empty() ? "" : "/") + steps[i];
  return s.empty() ? "-" : s;
}
std::string child(const std::string& path, const std::string& step) { return path == "-" ? step : path + "/" + step; }

// Seat reach vectors restricted to present combos (C5: reach is meaningful where present is set).
std::array<std::vector<float>, 2> present_reach(const NodeView& v) {
  std::array<std::vector<float>, 2> r;
  if (v.reach.size() != size_t(2 * kNumCombos) || v.present.size() != size_t(2 * kNumCombos)) return r;
  for (int s = 0; s < 2; ++s) {
    r[size_t(s)].assign(size_t(kNumCombos), 0.f);
    for (int c = 0; c < kNumCombos; ++c) {
      const size_t i = size_t(s) * kNumCombos + size_t(c);
      if (v.present[i]) r[size_t(s)][size_t(c)] = v.reach[i];
    }
  }
  return r;
}
double mass(const std::array<std::vector<float>, 2>& r) {
  if (r[0].size() != size_t(kNumCombos) || r[1].size() != size_t(kNumCombos)) return 0;
  return nav::joint_reach_mass(r[0].data(), r[1].data());
}
double mass(const NodeView& v) { return mass(present_reach(v)); }

NodeQuery reach_query(const std::string& path) {
  NodeQuery q;
  q.path = path;
  q.fields = kReach;
  q.with_line = false;
  return q;
}

// The mean over the available rows weighted by weight x target_freq (the average row, §4.3).
void weighted_mean(DoubleVec& out, const RunoutRowVec& rows, DoubleVec RunoutRow::*field) {
  double wsum = 0;
  for (const RunoutRow& r : rows) {
    const DoubleVec& v = r.*field;
    if (!r.available || v.empty()) continue;
    const double w = r.weight * r.target_freq;
    if (out.empty()) out.assign(v.size(), 0.0);
    if (v.size() != out.size()) continue;
    for (size_t i = 0; i < v.size(); ++i) out[i] += w * v[i];
    wsum += w;
  }
  for (double& x : out) x = wsum > 0 ? x / wsum : 0;
}

RunoutReport failed(const std::string& templ, Status st) {
  RunoutReport r;
  r.template_path = templ;
  r.status = std::move(st);
  return r;
}

// Normalizes the rows' weights by `mass_total` and fills the average row (gui_contracts.md §4.3).
void finish_report(RunoutReport& r, double mass_total) {
  for (RunoutRow& row : r.rows)
    if (row.available) row.weight = mass_total > 0 ? row.weight / mass_total : 0;

  RunoutRow& a = r.average;
  a.card = -1;
  a.available = true;
  a.state = CardState::kDealt;
  a.representative = -1;
  a.path = r.template_path;
  a.weight = 1;
  for (const RunoutRow& row : r.rows) {
    if (!row.available) continue;
    a.target_freq += row.weight * row.target_freq;
    if (a.seat_combos.empty()) a.seat_combos.assign(row.seat_combos.size(), 0.0);
    for (size_t s = 0; s < row.seat_combos.size() && s < a.seat_combos.size(); ++s)
      a.seat_combos[s] += row.weight * row.seat_combos[s];
  }
  weighted_mean(a.action_freq, r.rows, &RunoutRow::action_freq);
  weighted_mean(a.seat_ev, r.rows, &RunoutRow::seat_ev);
  weighted_mean(a.seat_equity, r.rows, &RunoutRow::seat_equity);
  weighted_mean(a.action_ev_avg, r.rows, &RunoutRow::action_ev_avg);
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// Runout reports
// ---------------------------------------------------------------------------------------------------------
bool holdem_variant(const Capabilities& c) {
  return std::find(c.variants.begin(), c.variants.end(), "nlhe") != c.variants.end();
}

bool hand_space_runouts(const Capabilities& c) {
  return !c.preflop && c.max_seats <= 2 && c.hand_tables && !c.card_abstraction && !c.sampled;
}

namespace {

constexpr int kDeck = 52;

// PL7e (pl7e.md §3): the runout report of a solution whose node views carry no 1,326-combo arrays (exact PLO).
// Per next card the target's range-level NodeView aggregates (seat hand counts, action frequencies; seat EV,
// equity and action EVs from a query_hands total where the view leaves them out). The weight of card c is the
// product of the seats' reach at the chance node without the hands holding c, one query_hands
// group_by ["holds"] per seat: reach(all) - reach(holds:c). Unlike the hold'em report's joint reach mass it
// leaves out the card overlap between the two seats' hands; target_freq is the same product's ratio.
// A card whose target the backend cannot reach (kNotFound, kUnsupported) is an unavailable row.
RunoutReport hand_space_report(session::SolveBackend& b, const RunoutQuery& q, const std::function<bool()>& cancelled,
                               const std::string& deal_step, const std::string& prefix,
                               const std::vector<std::string>& suffix) {
  const std::string& t = q.path_template;
  const ChanceView cv = b.chance(prefix);
  if (!cv.status.ok()) return failed(t, cv.status);
  if (cv.cards_per_deal != 1)
    return failed(t, {Code::kUnsupported, "runout reports deal one card (the turn or the river), not a flop",
                      deal_step});
  const NodeView raw = b.node(reach_query(prefix));
  if (!raw.status.ok()) return failed(t, raw.status);
  if (raw.live_seats.size() > 2 || raw.flags.pot_players > 2)
    return failed(t, {Code::kUnsupported, "runout reports need a heads-up pot (a three-way pot is played here)",
                      deal_step});

  // The seats' reach at the chance node, and the part of it held by the hands holding each card.
  std::array<double, 2> total{};
  std::array<std::array<double, kDeck>, 2> holding{};
  for (int s = 0; s < 2; ++s) {
    if (cancelled && cancelled()) return failed(t, {Code::kCancelled, "cancelled", t});
    HandTableQuery hq;
    hq.path = cv.path.empty() ? prefix : cv.path;
    hq.seat = s;
    hq.group_by = {"holds"};
    hq.sort_key = "label";
    hq.descending = false;
    hq.limit = 64;
    const HandTablePage p = b.query_hands(hq);
    if (!p.status.ok()) return failed(t, p.status);
    total[size_t(s)] = p.totals.reach;
    for (const HandTableRow& row : p.rows)
      if (row.order < uint64_t(kDeck)) holding[size_t(s)][size_t(row.order)] = row.reach;
  }

  RunoutReport r;
  r.template_path = t;
  r.chance_path = cv.path.empty() ? prefix : cv.path;
  r.street = cv.street;
  uint32_t qf = kReach;
  if (q.fields & kStrategy) qf |= kStrategy;
  if (q.fields & kValues) qf |= kValues | kActionValues;
  if (q.fields & kEquity) qf |= kEquity;
  double mass_total = 0;
  bool first = true;
  uint32_t page_values_it = 0;  // the values iteration of the query_hands totals used below
  for (const CardOutcome& o : cv.cards) {
    RunoutRow row;
    row.card = o.card;
    row.state = o.state;
    row.representative = o.representative;
    if (o.state != CardState::kDead && o.card >= 0 && o.card < kDeck) {
      if (cancelled && cancelled()) return failed(t, {Code::kCancelled, "cancelled", t});
      std::string target = child(prefix, "D" + card_name(o.card));
      for (const std::string& s : suffix) target = child(target, s);
      NodeQuery nq;
      nq.path = target;
      nq.fields = qf;
      nq.allow_stale_values = q.allow_stale_values;
      nq.with_line = false;
      NavResult n = b.navigate(nq);
      if (!n.status.ok()) {
        if (n.status.code == Code::kNotFound || n.status.code == Code::kUnsupported) {
          r.rows.push_back(std::move(row));  // e.g. a target past the save's streets: no data for this card
          continue;
        }
        return failed(t, n.status);
      }
      n.node = live_seat_view(n.node);
      std::array<double, 2> dealt{};
      for (int s = 0; s < 2; ++s)
        dealt[size_t(s)] = std::max(0.0, total[size_t(s)] - holding[size_t(s)][size_t(o.card)]);
      const double m = dealt[0] * dealt[1];
      mass_total += m;
      row.available = true;
      row.path = n.node.header.path.empty() ? target : n.node.header.path;
      row.weight = m;  // normalized below
      const DoubleVec& sc = n.node.seat_combos;
      row.target_freq = suffix.empty() ? 1.0 : (m > 0 && sc.size() == 2) ? std::min(1.0, sc[0] * sc[1] / m) : 0;
      row.seat_combos = sc;
      const bool decision = n.node.header.kind == NodeKind::kDecision;
      const int actor = n.node.header.actor;
      if ((q.fields & kStrategy) && decision) row.action_freq = n.node.action_freq;
      const bool want_ev = (q.fields & kValues) != 0, want_eq = (q.fields & kEquity) != 0;
      if (want_ev) {
        if (n.node.seat_ev.size() == 2) row.seat_ev = n.node.seat_ev;
        if (decision && n.node.action_ev_avg.size() == n.node.header.actions.size())
          row.action_ev_avg = n.node.action_ev_avg;
      }
      if (want_eq && n.node.seat_equity.size() == 2) row.seat_equity = n.node.seat_equity;
      // The values the view leaves out: the seat totals of one query_hands per seat at the target.
      const bool need_ev = want_ev && (row.seat_ev.empty() || (decision && row.action_ev_avg.empty()));
      const bool need_eq = want_eq && row.seat_equity.empty();
      if (need_ev || need_eq) {
        DoubleVec ev(2, 0.0), eq(2, 0.0);
        int got_ev = 0, got_eq = 0;  // seats answered (both or none: a report row holds both seats)
        for (int s = 0; s < 2; ++s) {
          if (cancelled && cancelled()) return failed(t, {Code::kCancelled, "cancelled", t});
          HandTableQuery hq;
          hq.path = row.path;
          hq.seat = s;
          hq.limit = 1;
          if (need_ev) hq.fields |= uint32_t(HandTableField::kEv);
          if (need_ev && decision && s == actor) hq.fields |= uint32_t(HandTableField::kActionEv);
          if (need_eq) hq.fields |= uint32_t(HandTableField::kEquity);
          const HandTablePage p = b.query_hands(hq);
          if (!p.status.ok()) continue;
          page_values_it = std::max(page_values_it, p.values_iteration);
          if (p.available & uint32_t(HandTableField::kEv)) {
            ev[size_t(s)] = p.totals.ev;
            ++got_ev;
          }
          if (p.available & uint32_t(HandTableField::kEquity)) {
            eq[size_t(s)] = p.totals.equity;
            ++got_eq;
          }
          if ((p.available & uint32_t(HandTableField::kActionEv)) && decision && s == actor &&
              row.action_ev_avg.empty() && p.totals.action_ev.size() == n.node.header.actions.size())
            row.action_ev_avg = p.totals.action_ev;
        }
        if (need_ev && row.seat_ev.empty() && got_ev == 2) row.seat_ev = ev;
        if (need_eq && got_eq == 2) row.seat_equity = eq;
      }
      if (first) {
        first = false;
        r.target_kind = n.node.header.kind;
        r.actor = actor;
        if (decision) r.actions = n.node.header.actions;
        r.seats = n.node.seats;
        r.iteration = n.node.iteration;
        r.values_iteration = n.node.values_iteration;
        r.values_stale = n.node.values_stale;
        r.values_estimated = n.node.values_estimated;
      }
    }
    r.rows.push_back(std::move(row));
  }
  if (r.values_iteration == 0) r.values_iteration = page_values_it;
  finish_report(r, mass_total);
  return r;
}

}  // namespace

RunoutReport runout_report(session::SolveBackend& b, const RunoutQuery& q, const std::function<bool()>& cancelled) {
  const std::string& t = q.path_template;
  const std::vector<std::string> steps = split_path(t);
  size_t at = steps.size(), stars = 0;
  for (size_t i = 0; i < steps.size(); ++i)
    if (steps[i] == "D*") ++stars, at = i;
  if (stars != 1) return failed(t, {Code::kInvalidArgument, "a runout template needs exactly one D* step", t});
  const std::string prefix = join_steps(steps, 0, at);
  const std::vector<std::string> suffix(steps.begin() + std::ptrdiff_t(at) + 1, steps.end());
  if (!holdem_variant(b.capabilities())) {  // PL4b: a PLO solution's node views have no 1,326-combo arrays
    if (hand_space_runouts(b.capabilities()))  // PL7e: exact PLO, from its hand tables
      return hand_space_report(b, q, cancelled, steps[at], prefix, suffix);
    return failed(t,
                  {Code::kUnsupported, "runout reports are available for hold'em solutions only", steps[at]});
  }

  const ChanceView cv = b.chance(prefix);  // kNotFound (token), kInvalidArgument (not a chance node)
  if (!cv.status.ok()) return failed(t, cv.status);
  // UA1: one row per card. A flop dealt inside a preflop-rooted tree (3 cards per step) is not a runout row.
  if (cv.cards_per_deal != 1)
    return failed(t, {Code::kUnsupported, "runout reports deal one card (the turn or the river), not a flop",
                      steps[at]});
  // UA1: an N-seat postflop node in its two-seat form (live_seat_view; heads-up views are unchanged), so
  // the weights, seat_combos, values and seats below are the two live seats'.
  const NodeView raw = b.node(reach_query(prefix));
  if (!raw.status.ok()) return failed(t, raw.status);
  // MC14: a runout report weighs two seats' reach against each other; a three-way pot (nlhe_mccfr's abstracted
  // three-way postflop) has no two-seat form, nor has it after a postflop fold (NodeFlags::pot_players stays 3:
  // the folded hand's cards are dead; live_seat_view leaves such a view alone).
  if (raw.live_seats.size() > 2 || raw.flags.pot_players > 2)
    return failed(t, {Code::kUnsupported, "runout reports need a heads-up pot (a three-way pot is played here)",
                      steps[at]});
  const NodeView cn = live_seat_view(raw);
  if (!cn.status.ok()) return failed(t, cn.status);
  const std::array<std::vector<float>, 2> chance_reach = present_reach(cn);

  RunoutReport r;
  r.template_path = t;
  r.chance_path = cv.path.empty() ? prefix : cv.path;
  r.street = cv.street;
  uint32_t qf = kReach;
  if (q.fields & kStrategy) qf |= kStrategy;
  if (q.fields & kValues) qf |= kValues | kActionValues;  // the HU engine fills action_ev_avg with action values
  if (q.fields & kEquity) qf |= kEquity;
  double mass_total = 0;
  bool first = true;
  std::array<std::vector<float>, 2> dealt;
  for (const CardOutcome& o : cv.cards) {
    RunoutRow row;
    row.card = o.card;
    row.state = o.state;
    row.representative = o.representative;
    if (o.state != CardState::kDead) {
      if (cancelled && cancelled()) return failed(t, {Code::kCancelled, "cancelled", t});
      std::string target = child(prefix, "D" + card_name(o.card));
      for (const std::string& s : suffix) target = child(target, s);
      NodeQuery nq;
      nq.path = target;
      nq.fields = qf;
      nq.allow_stale_values = q.allow_stale_values;
      nq.with_line = false;
      NavResult n = b.navigate(nq);
      if (!n.status.ok()) return failed(t, n.status);
      n.node = live_seat_view(n.node);
      // M(chance path + D<c>): the chance node's reach without the combos holding c (a deal adds no factor
      // to reach, nodeview.md §3), so one chance-node query serves every card.
      const CardMask cm = card_bit(Card(o.card));
      for (int s = 0; s < 2; ++s) {
        dealt[size_t(s)] = chance_reach[size_t(s)];
        if (dealt[size_t(s)].size() == size_t(kNumCombos))
          for (int c = 0; c < kNumCombos; ++c)
            if (overlaps(combo_mask(c), cm)) dealt[size_t(s)][size_t(c)] = 0.f;
      }
      const double m = mass(dealt);
      mass_total += m;
      row.available = true;
      row.path = n.node.header.path.empty() ? target : n.node.header.path;
      row.weight = m;  // normalized below
      row.target_freq = suffix.empty() ? 1.0 : m > 0 ? mass(n.node) / m : 0;
      row.seat_combos = n.node.seat_combos;
      const bool decision = n.node.header.kind == NodeKind::kDecision;
      if ((q.fields & kStrategy) && decision) row.action_freq = n.node.action_freq;
      if (q.fields & kValues) {
        row.seat_ev = n.node.seat_ev;
        if (decision) row.action_ev_avg = n.node.action_ev_avg;
      }
      if (q.fields & kEquity) row.seat_equity = n.node.seat_equity;
      if (first) {
        first = false;
        r.target_kind = n.node.header.kind;
        r.actor = n.node.header.actor;
        if (decision) r.actions = n.node.header.actions;
        r.seats = n.node.seats;
        r.iteration = n.node.iteration;
        r.values_iteration = n.node.values_iteration;
        r.values_stale = n.node.values_stale;
        r.values_estimated = n.node.values_estimated;
      }
    }
    r.rows.push_back(std::move(row));
  }
  finish_report(r, mass_total);
  return r;
}

// ---------------------------------------------------------------------------------------------------------
// Line frequency fallback (backends whose navigate() leaves line_freq at -1: the W0 stub)
// ---------------------------------------------------------------------------------------------------------
namespace {
std::vector<double> line_freqs_of(session::SolveBackend& b, const NodeHeaderVec& line) {
  std::vector<double> out;
  const double root = mass(b.node(reach_query("-")));
  double chance = 1;
  for (const NodeHeader& h : line) {
    const double m = mass(b.node(reach_query(h.path)));
    out.push_back(root > 0 ? m / root * chance : 0);
    if (h.kind == NodeKind::kChance) chance /= nav::deal_outcomes(h.board.size());
  }
  return out;
}
}  // namespace

void fill_line_freq(session::SolveBackend& b, const std::string& path, NavResult& r) {
  if (!r.status.ok()) return;
  const NodeHeaderVec& line = r.line.empty() ? b.line(path).nodes : r.line;
  const std::vector<double> f = line_freqs_of(b, line);
  for (size_t i = 0; i < r.line.size() && i < f.size(); ++i) r.line[i].line_freq = f[i];
  if (!f.empty()) r.node.header.line_freq = f.back();
}

void fill_line_freq(session::SolveBackend& b, const std::string& path, NodeView& v) {
  if (!v.status.ok()) return;
  const std::vector<double> f = line_freqs_of(b, b.line(path).nodes);
  if (!f.empty()) v.header.line_freq = f.back();
}

// ---------------------------------------------------------------------------------------------------------
// Outlines
// ---------------------------------------------------------------------------------------------------------
TreeOutline compose_outline(session::SolveBackend& b, const std::string& from_path, int32_t depth) {
  TreeOutline out;
  out.from_path = from_path;
  auto first_dealt = [&](const std::string& path) {
    const ChanceView cv = b.chance(path);
    for (const CardOutcome& o : cv.cards)
      if (o.state == CardState::kDealt) return o.card;
    return -1;
  };
  std::string concrete = "-", templ = "-";
  for (const std::string& s : split_path(from_path)) {
    if (!s.empty() && s[0] == 'D') {
      const int c = s == "D*" ? first_dealt(concrete) : -2;
      if (c == -1) {
        out.status = {Code::kNotFound, "no chance node here", s};
        return out;
      }
      concrete = child(concrete, "D" + (c >= 0 ? card_name(c) : s.substr(1)));
      templ = child(templ, "D*");
    } else {
      concrete = child(concrete, s);
      templ = child(templ, s);
    }
  }
  const NavResult start = b.navigate(reach_query(concrete));
  if (!start.status.ok()) {
    out.status = start.status;
    return out;
  }
  out.from_path = templ;
  // Pre-order walk; `emit` returns false to cut the subtree. A chance node's dealt child may not exist: a
  // flop root of a preflop solution without postflop (mccfr.md §7: navigating past it answers kNotFound) is a
  // leaf of the outline (child_count 0). `walk` returns false only for such an absent child.
  std::function<bool(const std::string&, const std::string&, int32_t, int32_t, int32_t, bool,
                      const std::function<bool(OutlineNode&&)>&)>
      walk = [&](const std::string& path, const std::string& tpath, int32_t d, int32_t parent, int32_t index,
                 bool dealt, const std::function<bool(OutlineNode&&)>& emit) -> bool {
        const NavResult n = b.navigate(reach_query(path));
        if (!n.status.ok()) {
          if (dealt && n.status.code == Code::kNotFound) return false;
          out.status = n.status;
          return true;
        }
        const NodeHeader& h = n.node.header;
        OutlineNode o;
        o.path = tpath;
        o.kind = h.kind;
        o.actor = h.actor;
        o.pot = h.pot;
        if (h.kind == NodeKind::kDecision) o.actions = h.actions;
        o.depth = d;
        o.street = h.street;
        o.parent = parent;
        o.index_in_parent = index;
        o.stacks = h.stacks;
        o.committed = h.committed;
        o.child_count = h.kind == NodeKind::kDecision ? int32_t(h.actions.size()) : h.kind == NodeKind::kChance ? 1 : 0;
        const int32_t self = int32_t(out.nodes.size());
        if (!emit(std::move(o))) return true;
        if (h.kind == NodeKind::kDecision) {
          for (size_t a = 0; a < h.actions.size(); ++a)
            walk(child(path, h.actions[a].token), child(tpath, h.actions[a].token), d + 1, self, int32_t(a),
                 false, emit);
        } else if (h.kind == NodeKind::kChance) {
          const int c = first_dealt(path);
          const bool has_child =
              c >= 0 && walk(child(path, "D" + card_name(c)), child(tpath, "D*"), d + 1, self, 0, true, emit);
          if (!has_child && self < int32_t(out.nodes.size()) && out.nodes[size_t(self)].path == tpath)
            out.nodes[size_t(self)].child_count = 0;
        }
        return true;
      };
  int64_t total = 0;
  walk("-", "-", 0, -1, -1, false, [&](OutlineNode&&) { return ++total < int64_t(1) << 40; });
  out.total_nodes = total;
  walk(concrete, templ, 0, -1, -1, false, [&](OutlineNode&& o) {
    if (depth >= 0 && o.depth > depth) return false;
    if (int32_t(out.nodes.size()) >= kOutlineMaxNodes) {
      out.truncated = true;
      return false;
    }
    out.nodes.push_back(std::move(o));
    return true;
  });
  return out;
}

std::shared_ptr<const SpotTree> spot_tree(const std::string& spot_json, Status& out,
                                          const std::string& tree_provenance_json) {
  out = {};
  const spot::CheckResult c = spot::check(spot_json);
  if (const Diagnostic* e = c.first_error()) {
    out = {c.legacy ? Code::kFormat : Code::kInvalidArgument, e->message, e->pointer};
    return nullptr;
  }
  if (c.hu && c.hu->variant != Variant::kNlhe) {  // PL4b: the hold'em template tree (compile_hu_spot)
    out = {Code::kInvalidArgument, spot::hu_variant_message(c.hu->variant), "/game/variant"};
    return nullptr;
  }
  auto t = std::make_shared<SpotTree>();
  t->spot = session::compile_hu_spot(spot_json);
  t->tree = std::make_unique<ActionTree>(t->spot.config);
  if (!tree_provenance_json.empty()) {
    try {
      solfile::load_tree_provenance(tree_provenance_json, *t->tree);
    } catch (const std::exception&) {
      // Fallback to the spot-compiled provenance if the cached provenance does not apply.
    }
  }
  nav::SpotMeta meta;  // as HuBackend::attach_navigator, so outline numbers equal the solve's headers
  for (int s = 0; s < 2; ++s) {
    nav::SeatMeta& m = meta.seats[size_t(s)];
    m.id = t->spot.seat_ids[size_t(s)];
    m.role = t->spot.roles[size_t(s)];
    m.stack = t->tree->config().effective_stack;
    m.start_committed = t->spot.start_committed[size_t(s)];
  }
  t->nav = std::make_unique<nav::Navigator>(*t->tree, t->spot.board, std::array<std::vector<Hole>, 2>{},
                                            std::array<std::vector<float>, 2>{}, false, std::move(meta));
  return t;
}

TreeDescription describe_tree_impl(const std::string& spot_json, const std::string& from_path, int32_t depth) {
  if (preflop_rooted_spot(spot_json)) return describe_preflop(spot_json, from_path, depth);  // MC21a
  TreeDescription d;
  d.outline.from_path = from_path;
  const spot::CheckResult c = spot::check(spot_json);
  if (const Diagnostic* e = c.first_error()) {
    d.status = {c.legacy ? Code::kFormat : Code::kInvalidArgument, e->message, e->pointer};
    d.outline.status = d.status;
    return d;
  }
  const spot::HuSpot& hs = *c.hu;
  const ActionTree tree(hs.tree);
  nav::SpotMeta meta;
  for (int s = 0; s < 2; ++s) {
    nav::SeatMeta& m = meta.seats[size_t(s)];
    m.id = hs.seat_id[size_t(s)];
    m.role = s == 0 ? "OOP" : "IP";
    m.stack = tree.config().effective_stack;
    m.start_committed = hs.start_committed[size_t(s)] / hs.chip_unit;
  }
  const nav::Navigator nav(tree, hs.board, std::array<std::vector<Hole>, 2>{}, std::array<std::vector<float>, 2>{},
                           false, std::move(meta));
  d.outline = nav.outline(from_path, depth);
  d.status = d.outline.status;
  d.total_nodes = int64_t(tree.size());
  d.decision_nodes = int64_t(tree.count(gs::NodeKind::kDecision));
  d.chance_nodes = int64_t(tree.count(gs::NodeKind::kChance));
  d.fold_nodes = int64_t(tree.count(gs::NodeKind::kFold));
  d.showdown_nodes = int64_t(tree.count(gs::NodeKind::kShowdown));
  d.max_depth = int32_t(tree.max_depth());
  for (int st = street_index(hs.tree.initial_street); st < kNumStreets; ++st)
    d.streets.push_back({Street(st + 1), int64_t(tree.count(gs::Street(st), gs::NodeKind::kDecision)), 0});
  d.spot_key = c.spot_key;
  d.normalized_json = c.normalized_json;
  return d;
}

}  // namespace gs::api::detail
