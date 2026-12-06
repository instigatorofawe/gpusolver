#include "compose_v02.hpp"

#include <array>
#include <functional>
#include <vector>

namespace gs::api::compose {

namespace {

std::string card_name(int c) { return {"23456789TJQKA"[c / 4], "cdhs"[c % 4]}; }

// combos.hpp order: lexicographic by (lower card, higher card).
const std::vector<std::array<int, 2>>& combo_cards() {
  static const std::vector<std::array<int, 2>> t = [] {
    std::vector<std::array<int, 2>> v;
    for (int lo = 0; lo < 52; ++lo)
      for (int hi = lo + 1; hi < 52; ++hi) v.push_back({lo, hi});
    return v;
  }();
  return t;
}

// Joint reach mass of a node: sum over card-disjoint combo pairs of reach0 x reach1 (present combos only),
// by inclusion-exclusion. Proportional to the probability of reaching the node with the chance factors of
// the deals left out (gui_contracts.md §4.3).
double joint_mass(const NodeView& v) {
  if (v.reach.size() != size_t(2 * kNumCombos) || v.present.size() != size_t(2 * kNumCombos)) return 0;
  const auto& cc = combo_cards();
  double tot[2] = {0, 0}, same = 0;
  std::array<double, 52> per[2] = {};
  for (int s = 0; s < 2; ++s)
    for (int c = 0; c < kNumCombos; ++c) {
      const double r = v.present[size_t(s) * kNumCombos + c] ? double(v.reach[size_t(s) * kNumCombos + c]) : 0.0;
      tot[s] += r;
      per[s][size_t(cc[size_t(c)][0])] += r;
      per[s][size_t(cc[size_t(c)][1])] += r;
    }
  for (int c = 0; c < kNumCombos; ++c)
    if (v.present[size_t(c)] && v.present[size_t(kNumCombos + c)])
      same += double(v.reach[size_t(c)]) * double(v.reach[size_t(kNumCombos + c)]);
  double shared = 0;
  for (int k = 0; k < 52; ++k) shared += per[0][size_t(k)] * per[1][size_t(k)];
  const double m = tot[0] * tot[1] - shared + same;
  return m > 0 ? m : 0;
}

std::vector<std::string> split(const std::string& path) {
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
std::string join(const std::vector<std::string>& steps, size_t from, size_t to) {
  std::string s;
  for (size_t i = from; i < to; ++i) s += (s.empty() ? "" : "/") + steps[i];
  return s.empty() ? "-" : s;
}
std::string child(const std::string& path, const std::string& step) { return path == "-" ? step : path + "/" + step; }

NavResult nav(Solution& sol, const std::string& path, uint32_t fields, bool with_line = false) {
  NodeQuery q;
  q.path = path;
  q.fields = fields;
  q.with_line = with_line;
  return sol.navigate(q);
}

// The first solved card at a chance node (outline walks one card per chance node).
int first_dealt(Solution& sol, const std::string& path) {
  const ChanceView cv = sol.chance(path);
  for (const CardOutcome& o : cv.cards)
    if (o.state == CardState::kDealt) return o.card;
  return -1;
}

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

}  // namespace

RunoutReport runouts(Solution& sol, const std::string& t, uint32_t fields) {
  RunoutReport r;
  r.template_path = t;
  const std::vector<std::string> steps = split(t);
  size_t at = steps.size(), stars = 0;
  for (size_t i = 0; i < steps.size(); ++i)
    if (steps[i] == "D*") ++stars, at = i;
  if (stars != 1) {
    r.status = {Code::kInvalidArgument, "a runout template needs exactly one D* step", t};
    return r;
  }
  const std::string prefix = join(steps, 0, at);
  const std::vector<std::string> suffix(steps.begin() + std::ptrdiff_t(at) + 1, steps.end());
  const ChanceView cv = sol.chance(prefix);
  if (!cv.status.ok()) {
    r.status = cv.status;
    return r;
  }
  r.chance_path = prefix;
  r.street = cv.street;
  uint32_t qf = kReach;
  if (fields & kStrategy) qf |= kStrategy;
  if (fields & kValues) qf |= kValues;
  if (fields & kEquity) qf |= kEquity;
  double mass_total = 0;
  bool first = true;
  for (const CardOutcome& o : cv.cards) {
    RunoutRow row;
    row.card = o.card;
    row.state = o.state;
    row.representative = o.representative;
    if (o.state != CardState::kDead) {
      const std::string deal = child(prefix, "D" + card_name(o.card));
      std::string target = deal;
      for (const std::string& s : suffix) target = child(target, s);
      const NavResult d = nav(sol, deal, kReach);
      const NavResult n = nav(sol, target, qf);
      if (!d.status.ok() || !n.status.ok()) {
        r = RunoutReport{};
        r.template_path = t;
        r.status = d.status.ok() ? n.status : d.status;
        return r;
      }
      const double m = joint_mass(d.node), j = joint_mass(n.node);
      mass_total += m;
      row.available = true;
      row.path = target;
      row.weight = m;  // normalized below
      row.target_freq = m > 0 ? j / m : 0;
      row.seat_combos = n.node.seat_combos;
      const bool decision = n.node.header.kind == NodeKind::kDecision;
      if ((fields & kStrategy) && decision) row.action_freq = n.node.action_freq;
      if (fields & kValues) {
        row.seat_ev = n.node.seat_ev;
        if (decision) row.action_ev_avg = n.node.action_ev_avg;
      }
      if (fields & kEquity) row.seat_equity = n.node.seat_equity;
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
  for (RunoutRow& row : r.rows)
    if (row.available) row.weight = mass_total > 0 ? row.weight / mass_total : 0;
  RunoutRow& a = r.average;
  a.card = -1;
  a.available = true;
  a.state = CardState::kDealt;
  a.path = t;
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
  return r;
}

NavResult navigate_with_line_freq(Solution& sol, NodeQuery q) {
  q.with_line = true;
  NavResult r = sol.navigate(q);
  if (!r.status.ok()) return r;
  const double root = joint_mass(nav(sol, "-", kReach).node);
  double chance = 1;
  for (NodeHeader& h : r.line) {
    const double m = joint_mass(nav(sol, h.path, kReach).node);
    h.line_freq = root > 0 ? m / root * chance : 0;
    // A deal at this chance node: each card has probability 1 / (cards not on the board nor in either hand).
    if (h.kind == NodeKind::kChance) chance /= double(52 - int(h.board.size()) - 4);
  }
  if (!r.line.empty()) r.node.header.line_freq = r.line.back().line_freq;
  return r;
}

TreeOutline outline(Solution& sol, const std::string& from_path, int32_t depth) {
  TreeOutline out;
  // Template form and a concrete path for the start (each D* reads as the first solved card).
  std::string concrete = "-", templ = "-";
  for (const std::string& s : split(from_path)) {
    if (!s.empty() && s[0] == 'D') {
      const std::string card = s == "D*" ? card_name(first_dealt(sol, concrete)) : s.substr(1);
      concrete = child(concrete, "D" + card);
      templ = child(templ, "D*");
    } else {
      concrete = child(concrete, s);
      templ = child(templ, s);
    }
  }
  out.from_path = templ;
  // Walk the subtree under `path` (pre-order, children in action order). `emit` receives each node.
  std::function<void(const std::string&, const std::string&, int32_t, int32_t, int32_t,
                     const std::function<bool(OutlineNode&&)>&)>
      walk = [&](const std::string& path, const std::string& tpath, int32_t d, int32_t parent, int32_t index,
                 const std::function<bool(OutlineNode&&)>& emit) {
        const NavResult n = nav(sol, path, kReach);
        if (!n.status.ok()) {
          out.status = n.status;
          return;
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
        if (!emit(std::move(o))) return;
        if (h.kind == NodeKind::kDecision) {
          for (size_t a = 0; a < h.actions.size(); ++a)
            walk(child(path, h.actions[a].token), child(tpath, h.actions[a].token), d + 1, self, int32_t(a), emit);
        } else if (h.kind == NodeKind::kChance) {
          const int c = first_dealt(sol, path);
          if (c >= 0) walk(child(path, "D" + card_name(c)), child(tpath, "D*"), d + 1, self, 0, emit);
        }
      };
  // Total template nodes of the whole tree.
  int64_t total = 0;
  walk("-", "-", 0, -1, -1, [&](OutlineNode&&) { return ++total < int64_t(1) << 40; });
  out.total_nodes = total;
  // The listed part.
  walk(concrete, templ, 0, -1, -1, [&](OutlineNode&& o) {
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

}  // namespace gs::api::compose
