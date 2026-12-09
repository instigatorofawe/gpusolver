#include "app/range_explorer.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <optional>

#include "app/hand_math.hpp"
#include "app/line_view.hpp"
#include "app/live_seats.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

namespace {

std::string num(double v) {
  if (std::abs(v - std::round(v)) < 1e-9) return std::to_string(int64_t(std::llround(v)));
  return NumberFormat::fixed(v, 1);
}

// The bucket rows of one value group, high to low: ids "eq:75-", "eq:50-75", "eq:-25" and labels.
struct Bucket {
  std::string id, label;
  double lo = -1e300, hi = 1e300;  // lo <= x < hi (percent)
};
std::vector<Bucket> buckets(const std::string& g, const std::string& title, const std::vector<double>& edges) {
  std::vector<Bucket> out;
  if (edges.empty()) return out;
  for (size_t i = edges.size(); i-- > 0;) {
    Bucket b;
    b.lo = edges[i];
    if (i + 1 < edges.size()) b.hi = edges[i + 1];
    b.id = g + ":" + num(b.lo) + "-" + (i + 1 < edges.size() ? num(b.hi) : "");
    b.label = title + " " + num(b.lo) + (i + 1 < edges.size() ? "-" + num(b.hi) : "+");
    out.push_back(std::move(b));
  }
  Bucket low;
  low.hi = edges.front();
  low.id = g + ":-" + num(low.hi);
  low.label = title + " " + num(low.hi) + "-";
  out.push_back(std::move(low));
  return out;
}
int bucket_of(const std::vector<Bucket>& b, double x) {
  for (size_t i = 0; i < b.size(); ++i)
    if (x >= b[i].lo && x < b[i].hi) return int(i);
  return int(b.size()) - 1;
}

const char* kTip = ": click to select, right-click to exclude";

}  // namespace

std::optional<std::vector<double>> parse_edges(std::string_view text) {
  std::vector<double> out;
  size_t a = 0;
  while (a <= text.size()) {
    const size_t c = text.find(',', a);
    std::string_view item = text.substr(a, c == std::string_view::npos ? std::string_view::npos : c - a);
    while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
    while (!item.empty() && (item.back() == ' ' || item.back() == '%')) item.remove_suffix(1);
    if (!item.empty()) {
      double v = 0;
      const auto r = std::from_chars(item.data(), item.data() + item.size(), v);
      if (r.ec != std::errc() || r.ptr != item.data() + item.size() || !(v >= 0 && v <= 1000)) return std::nullopt;
      out.push_back(v);
    }
    if (c == std::string_view::npos) break;
    a = c + 1;
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

std::string edges_text(const std::vector<double>& edges) {
  std::string s;
  for (const double e : edges) s += (s.empty() ? "" : ", ") + num(e);
  return s;
}

size_t RangeExplorer::row_count() const {
  size_t n = 0;
  for (const auto& g : groups) n += g.rows.size();
  return n;
}

RangeExplorer range_explorer(const gs::api::NodeView* node, const ExplorerInput& in) {
  // UA1 (unified_app.md §3.2): a postflop node of an N-seat solution lists its two live seats.
  if (node && has_live_pair(*node)) {
    const gs::api::NodeView v = two_seat_view(*node);
    return range_explorer(&v, in);
  }
  RangeExplorer x;
  if (!node || node->seats.empty()) {
    x.empty_text = "No node";
    return x;
  }
  const gs::api::NodeView& n = *node;
  const int nseats = int(n.seats.size());
  for (const auto& s : n.seats) x.seat_names.push_back(s.role.empty() ? s.id : s.role);
  const auto& actions = n.header.actions;
  const int na = int(actions.size());
  x.actor = n.header.actor >= 0 && n.header.actor < nseats && na > 0 &&
                    n.strategy.size() == size_t(na) * size_t(kNumCombos)
                ? n.header.actor
                : -1;
  const std::vector<double>* aw =
      in.action_weights && in.action_weights->size() == size_t(kNumCombos) && x.actor >= 0 ? in.action_weights : nullptr;
  x.weighted = aw != nullptr;
  x.filtered = in.filter && in.filter->active();
  const ExplorerSettings& st = in.settings;

  // Groups and their rows (made / draw only with categories; buckets only with the values they test).
  const bool cats = n.made_category.size() == size_t(kNumCombos);
  bool has_eq = false, has_ev = false;
  for (int s = 0; s < nseats; ++s) {
    has_eq |= hand_row(n.equity, s) != nullptr;
    has_ev |= hand_row(n.ev, s) != nullptr && n.header.pot > 0;
  }
  const gs::api::CategoryDefs defs = gs::api::category_defs();
  enum G { kMade, kDraw, kEq, kEv, kCustom, kGroups };
  std::vector<ExplorerGroup> groups(kGroups);
  groups[kMade] = {"made", "Made hands", {}};
  groups[kDraw] = {"draw", "Draws", {}};
  groups[kEq] = {"eq", "Equity", {}};
  groups[kEv] = {"ev", "EV (% of pot)", {}};
  groups[kCustom] = {"custom", "Custom", {}};
  // made: by id strongest first; row index per made id.
  std::vector<int> made_row(gs::api::kNumMadeCategories, -1), draw_row_index(size_t(DrawRow::kCount), -1);
  if (cats) {
    std::vector<gs::api::CategoryDef> made = defs.made;
    std::sort(made.begin(), made.end(), [](const auto& a, const auto& b) { return a.order > b.order; });
    for (const auto& d : made) {
      if (d.id < 0 || d.id >= gs::api::kNumMadeCategories) continue;
      made_row[size_t(d.id)] = int(groups[kMade].rows.size());
      groups[kMade].rows.push_back({"made:" + d.key, d.label, d.key + kTip, 0, {}});
    }
    for (const auto& d : draw_rows()) {
      draw_row_index[size_t(d.row)] = int(groups[kDraw].rows.size());
      groups[kDraw].rows.push_back({"draw:" + d.key, d.label, d.key + kTip, 0, {}});
    }
  }
  const std::vector<Bucket> eqb = st.show_eq && has_eq ? buckets("eq", "Equity", st.eq_edges) : std::vector<Bucket>{};
  const std::vector<Bucket> evb = st.show_ev && has_ev ? buckets("ev", "EV", st.ev_edges) : std::vector<Bucket>{};
  for (const auto& b : eqb) groups[kEq].rows.push_back({b.id, b.label, "equity" + std::string(kTip), 0, {}});
  for (const auto& b : evb)
    groups[kEv].rows.push_back({b.id, b.label, "EV in % of the pot" + std::string(kTip), 0, {}});
  std::vector<std::optional<FilterNode>> custom_expr;
  for (const auto& g : st.custom) {
    FilterParse p = parse_filter("\"" + g.name + "\"", st.custom);
    custom_expr.push_back(std::move(p.expr));
    groups[kCustom].rows.push_back(
        {"custom:" + g.name, g.name, g.expression + (p.ok() ? std::string(kTip) : "  (" + p.error + ")"), 0, {}});
  }

  // One pass per seat: per row, the unfiltered combos (visibility) and the counted ones (filter, weights).
  struct Acc {
    std::vector<double> base, count;
    std::vector<std::vector<double>> act;  // actor only: per action
  };
  std::vector<std::vector<Acc>> acc(kGroups, std::vector<Acc>(size_t(nseats)));
  for (int g = 0; g < kGroups; ++g)
    for (int s = 0; s < nseats; ++s) {
      Acc& a = acc[size_t(g)][size_t(s)];
      a.base.assign(groups[size_t(g)].rows.size(), 0);
      a.count.assign(groups[size_t(g)].rows.size(), 0);
      if (s == x.actor) a.act.assign(groups[size_t(g)].rows.size(), std::vector<double>(size_t(na), 0));
    }
  std::vector<double> seat_total(size_t(nseats), 0), seat_counted(size_t(nseats), 0);
  for (int s = 0; s < nseats; ++s) {
    const float* reach = hand_row(n.reach, s);
    if (!reach) continue;
    const ComboFacts f(n, s);
    const bool actor = s == x.actor;
    const bool blank = aw && !actor;
    for (int c = 0; c < kNumCombos; ++c) {
      if (!present_at(n, s, c)) continue;
      const double r = reach[c];
      if (r <= 0) continue;
      seat_total[size_t(s)] += r;
      const bool pass = !x.filtered || in.filter->passes(f, c);
      const double k = blank || !pass ? 0.0 : actor && aw ? (*aw)[size_t(c)] : 1.0;
      const double rc = r * k;
      seat_counted[size_t(s)] += rc;
      auto add = [&](int g, int row) {
        if (row < 0) return;
        Acc& a = acc[size_t(g)][size_t(s)];
        a.base[size_t(row)] += r;
        if (rc <= 0) return;
        a.count[size_t(row)] += rc;
        if (actor)
          for (int ai = 0; ai < na; ++ai)
            a.act[size_t(row)][size_t(ai)] += rc * n.strategy[size_t(ai) * kNumCombos + size_t(c)];
      };
      if (cats && f.made(c) != gs::api::kNoCategory) {
        if (f.made(c) < made_row.size()) add(kMade, made_row[f.made(c)]);
        add(kDraw, draw_row_index[size_t(f.draw(c))]);
      }
      if (!eqb.empty() && f.has_equity()) add(kEq, bucket_of(eqb, f.equity_pct(c)));
      if (!evb.empty() && f.has_ev()) add(kEv, bucket_of(evb, f.ev_pct(c)));
      for (size_t i = 0; i < custom_expr.size(); ++i)
        if (custom_expr[i] && eval_filter(*custom_expr[i], f, c)) add(kCustom, int(i));
    }
  }

  // Bars scale to the seat's largest row as counted (over every group).
  std::vector<double> scale(size_t(nseats), 0);
  for (int g = 0; g < kGroups; ++g)
    for (int s = 0; s < nseats; ++s)
      for (const double v : acc[size_t(g)][size_t(s)].count) scale[size_t(s)] = std::max(scale[size_t(s)], v);
  const std::vector<ActionGroup> action_groups =
      group_actions(actions, in.palette, in.band_order, in.size_grouping, NumberFormat{}, in.bucket_edges);

  std::vector<RowPick> picks = in.state ? in.state->picks : std::vector<RowPick>{};
  for (int g = 0; g < kGroups; ++g) {
    ExplorerGroup out{groups[size_t(g)].id, groups[size_t(g)].title, {}};
    for (size_t r = 0; r < groups[size_t(g)].rows.size(); ++r) {
      ExplorerRow row = groups[size_t(g)].rows[r];
      bool any = g == kCustom;  // custom rows always show (the user's own)
      for (int s = 0; s < nseats; ++s) any |= acc[size_t(g)][size_t(s)].base[r] > 0;
      if (!any) continue;
      for (const auto& p : picks)
        if (p.row == row.id) row.pick = p.negated ? 2 : 1;
      for (int s = 0; s < nseats; ++s) {
        const Acc& a = acc[size_t(g)][size_t(s)];
        ExplorerCell cell;
        cell.blank = aw && s != x.actor;
        if (!cell.blank) {
          cell.combos = a.count[r];
          cell.share = seat_counted[size_t(s)] > 0 ? cell.combos / seat_counted[size_t(s)] : 0;
          cell.text = st.percent ? NumberFormat::percent(cell.share, 1) : NumberFormat::fixed(cell.combos, 1) + "c";
          cell.bar = st.full_bars ? (cell.combos > 1e-9 ? 1.0f : 0.0f)
                                  : scale[size_t(s)] > 0 ? float(std::min(1.0, cell.combos / scale[size_t(s)])) : 0.0f;
          if (s == x.actor && cell.combos > 1e-12) {
            cell.split = true;
            double at = 0;
            for (const auto& grp : action_groups) {
              double w = 0;
              for (const int ai : grp.actions)
                if (size_t(ai) < a.act[r].size()) w += a.act[r][size_t(ai)];
              w /= cell.combos;
              if (w > 1e-4) cell.segments.push_back({grp.id, float(at), float(std::min(1.0, at + w)), grp.color});
              at += w;
            }
            if (!cell.segments.empty()) cell.segments.back().x1 = 1.0f;
          }
        }
        row.seats.push_back(std::move(cell));
      }
      out.rows.push_back(std::move(row));
    }
    if (!out.rows.empty()) x.groups.push_back(std::move(out));
  }
  for (int s = 0; s < nseats; ++s) {
    if (!x.filtered) {
      x.footer.push_back("-");
      continue;
    }
    const double c = seat_counted[size_t(s)], t = seat_total[size_t(s)];
    const std::string pc = NumberFormat::percent(t > 0 ? c / t : 0, 1), cc = NumberFormat::fixed(c, 1) + "c";
    x.footer.push_back(aw && s != x.actor ? "-" : st.percent ? pc + " (" + cc + ")" : cc + " (" + pc + ")");
  }
  for (size_t i = 0; i < x.footer.size(); ++i) {
    const std::string cell = x.seat_names[i] + ": " + x.footer[i];
    if (x.footer.size() == 2)
      x.footer_line += i == 0 ? cell + "   Filtered   " : cell;
    else
      x.footer_line += (i == 0 ? "Filtered   " : "   ") + cell;
  }
  if (x.groups.empty()) x.empty_text = "No hands at this node";
  return x;
}

std::vector<uint8_t> explorer_row_mask(const gs::api::NodeView& n, int seat, std::string_view row_id,
                                       const CustomGroups& custom) {
  const std::string t = row_term(row_id);
  if (t.empty()) return {};
  const FilterParse p = parse_filter(t, custom);
  if (!p.expr) return {};
  std::vector<uint8_t> m(size_t(kNumCombos), 0);
  const ComboFacts f(n, seat);
  for (int c = 0; c < kNumCombos; ++c) m[size_t(c)] = eval_filter(*p.expr, f, c) ? 1 : 0;
  return m;
}

}  // namespace gs::app
