#include "app/range_explorer.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <optional>

#include "app/hand_math.hpp"
#include "app/line_view.hpp"
#include "app/live_seats.hpp"
#include "app/preflop.hpp"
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

// ---- PL7c: PLO Range Explorer (`plo/1` categories, Flags, Equity/EV, per-family Custom groups) -------------

namespace {

const gs::api::CategoryDefs& plo_cat_defs() {
  static const gs::api::CategoryDefs d = gs::api::category_defs("plo/1");
  return d;
}

std::string compact_edges(const std::vector<double>& edges) {
  std::string s;
  for (const double e : edges) s += (s.empty() ? "" : ",") + num(e);
  return s;
}

std::string format_plo_count(double v) {
  if (v < 0.05) return "0";
  if (v >= 100.0 || std::abs(v - std::round(v)) < 0.05)
    return NumberFormat::thousands(int64_t(std::llround(v)));
  return NumberFormat::fixed(v, 1);
}

const gs::api::HandTableRow* find_row_by_key(const std::vector<gs::api::HandTablePage>& pages, int seat,
                                             std::string_view key) {
  if (seat < 0 || size_t(seat) >= pages.size()) return nullptr;
  for (const auto& r : pages[size_t(seat)].rows)
    if (r.key == key) return &r;
  return nullptr;
}

const gs::api::HandTableRow* find_row_by_order(const std::vector<gs::api::HandTablePage>& pages, int seat,
                                               uint64_t order) {
  if (seat < 0 || size_t(seat) >= pages.size()) return nullptr;
  for (const auto& r : pages[size_t(seat)].rows)
    if (r.order == order) return &r;
  return nullptr;
}

}  // namespace

gs::api::CustomHandGroupVec to_api_custom_groups(const CustomGroups& groups) {
  gs::api::CustomHandGroupVec out;
  out.reserve(groups.size());
  for (const auto& g : groups) out.push_back({g.name, g.expression});
  return out;
}

std::string plo_explorer_row_filter(std::string_view row_id, const CustomGroups& custom, const std::string& variant) {
  if (row_id.empty()) return "";
  FilterSet f;
  f.picks.push_back({std::string(row_id), false});
  const PloFilterText compiled = plo_filter_text(f, variant.empty() ? "plo4" : variant, custom);
  return compiled.error.empty() ? compiled.text : "";
}

std::vector<PloExplorerQuerySpec> plo_explorer_queries(const gs::api::NodeView& node, const std::string& filter_text,
                                                       const ExplorerSettings& settings, uint64_t epoch) {
  std::vector<PloExplorerQuerySpec> out;
  const std::vector<int> active_seats = panel_seats(node);
  if (active_seats.empty()) return out;
  const bool postflop = postflop_node(node);
  const bool is_river = node.header.street == gs::api::Street::kRiver;
  const uint32_t kFields = uint32_t(gs::api::HandTableField::kFreq);
  const auto api_custom = to_api_custom_groups(settings.plo_custom);
  const bool has_filter = !filter_text.empty();

  auto push_group = [&](PloExplorerQuerySpec::Group grp, int seat, const std::string& gkey, bool base,
                        uint32_t fields, bool with_custom) {
    PloExplorerQuerySpec spec;
    spec.group = grp;
    spec.seat = seat;
    spec.base = base;
    spec.query.path = node.header.path;
    spec.query.seat = seat;
    spec.query.group_by = {gkey};
    spec.query.filter = base ? "" : filter_text;
    spec.query.sort_key = "reach";
    spec.query.descending = true;
    spec.query.offset = 0;
    spec.query.limit = 256;
    spec.query.fields = fields;
    spec.query.epoch = epoch;
    if (with_custom) spec.query.custom_groups = api_custom;
    out.push_back(std::move(spec));
  };

  for (const int s : active_seats) {
    if (postflop) {
      push_group(PloExplorerQuerySpec::Group::kMade, s, "made", false, kFields, false);
      if (has_filter) push_group(PloExplorerQuerySpec::Group::kMade, s, "made", true, 0u, false);
      if (!is_river) {
        push_group(PloExplorerQuerySpec::Group::kDraw, s, "draw", false, kFields, false);
        if (has_filter) push_group(PloExplorerQuerySpec::Group::kDraw, s, "draw", true, 0u, false);
      }
      push_group(PloExplorerQuerySpec::Group::kFlag, s, "flag", false, kFields, false);
      if (has_filter) push_group(PloExplorerQuerySpec::Group::kFlag, s, "flag", true, 0u, false);
    } else {
      push_group(PloExplorerQuerySpec::Group::kPair, s, "pair", false, kFields, false);
      if (has_filter) push_group(PloExplorerQuerySpec::Group::kPair, s, "pair", true, 0u, false);
      push_group(PloExplorerQuerySpec::Group::kSuits, s, "suits", false, kFields, false);
      if (has_filter) push_group(PloExplorerQuerySpec::Group::kSuits, s, "suits", true, 0u, false);
    }
    if (settings.show_eq && !settings.eq_edges.empty()) {
      const std::string key = "eq:" + compact_edges(settings.eq_edges);
      push_group(PloExplorerQuerySpec::Group::kEq, s, key, false, kFields | uint32_t(gs::api::HandTableField::kEquity),
                 false);
      if (has_filter)
        push_group(PloExplorerQuerySpec::Group::kEq, s, key, true, uint32_t(gs::api::HandTableField::kEquity), false);
    }
    if (settings.show_ev && !settings.ev_edges.empty() && node.header.pot > 0) {
      const std::string key = "ev:" + compact_edges(settings.ev_edges);
      push_group(PloExplorerQuerySpec::Group::kEv, s, key, false, kFields | uint32_t(gs::api::HandTableField::kEv),
                 false);
      if (has_filter)
        push_group(PloExplorerQuerySpec::Group::kEv, s, key, true, uint32_t(gs::api::HandTableField::kEv), false);
    }
    if (!api_custom.empty()) {
      push_group(PloExplorerQuerySpec::Group::kCustom, s, "custom", false, kFields, true);
    }
  }
  return out;
}

PloExplorerData query_plo_explorer(const gs::api::Solution& sol, const gs::api::NodeView& node,
                                   const std::string& filter_text, const ExplorerSettings& settings, uint64_t epoch) {
  PloExplorerData d;
  const size_t nseats = node.seats.size();
  d.made.resize(nseats);
  d.draw.resize(nseats);
  d.flag.resize(nseats);
  d.pair.resize(nseats);
  d.suits.resize(nseats);
  d.eq.resize(nseats);
  d.ev.resize(nseats);
  d.custom.resize(nseats);
  const bool has_filter = !filter_text.empty();
  if (has_filter) {
    d.base_made.resize(nseats);
    d.base_draw.resize(nseats);
    d.base_flag.resize(nseats);
    d.base_pair.resize(nseats);
    d.base_suits.resize(nseats);
    d.base_eq.resize(nseats);
    d.base_ev.resize(nseats);
  }
  d.seat_total_reach.assign(nseats, 0.0);
  const auto queries = plo_explorer_queries(node, filter_text, settings, epoch);
  for (const auto& q : queries) {
    gs::api::HandTablePage p = sol.query_hands(q.query);
    if (!p.status.ok()) continue;
    const size_t s = size_t(q.seat);
    using G = PloExplorerQuerySpec::Group;
    if (q.base) {
      if (q.group == G::kMade) {
        d.base_made[s] = std::move(p);
        d.seat_total_reach[s] = d.base_made[s].totals.reach;
      } else if (q.group == G::kDraw) {
        d.base_draw[s] = std::move(p);
      } else if (q.group == G::kFlag) {
        d.base_flag[s] = std::move(p);
      } else if (q.group == G::kPair) {
        d.base_pair[s] = std::move(p);
        d.seat_total_reach[s] = d.base_pair[s].totals.reach;
      } else if (q.group == G::kSuits) {
        d.base_suits[s] = std::move(p);
      } else if (q.group == G::kEq) {
        d.base_eq[s] = std::move(p);
      } else if (q.group == G::kEv) {
        d.base_ev[s] = std::move(p);
      }
    } else {
      if (q.group == G::kMade) {
        d.made[s] = std::move(p);
        if (!has_filter) d.seat_total_reach[s] = d.made[s].totals.reach;
      } else if (q.group == G::kDraw) {
        d.draw[s] = std::move(p);
      } else if (q.group == G::kFlag) {
        d.flag[s] = std::move(p);
      } else if (q.group == G::kPair) {
        d.pair[s] = std::move(p);
        if (!has_filter) d.seat_total_reach[s] = d.pair[s].totals.reach;
      } else if (q.group == G::kSuits) {
        d.suits[s] = std::move(p);
      } else if (q.group == G::kEq) {
        d.eq[s] = std::move(p);
      } else if (q.group == G::kEv) {
        d.ev[s] = std::move(p);
      } else if (q.group == G::kCustom) {
        d.custom[s] = std::move(p);
      }
    }
  }
  return d;
}

RangeExplorer plo_range_explorer(const gs::api::NodeView* node, const PloExplorerData& data,
                                 const PloExplorerInput& in) {
  RangeExplorer x;
  if (!node || node->seats.empty()) {
    x.empty_text = "No node";
    return x;
  }
  const gs::api::NodeView& n = *node;
  const std::vector<int> active_seats = panel_seats(n);
  const int nseats = int(active_seats.size());
  if (nseats == 0) {
    x.empty_text = "No node";
    return x;
  }
  x.actor = -1;
  for (int i = 0; i < nseats; ++i) {
    const int s = active_seats[size_t(i)];
    const auto& seat = n.seats[size_t(s)];
    x.seat_names.push_back(seat.role.empty() ? seat.id : seat.role);
    if (s == n.header.actor && !n.header.actions.empty()) x.actor = i;
  }
  const auto& actions = n.header.actions;
  const bool weighted = !in.action_filter.empty() && x.actor >= 0;
  x.weighted = weighted;
  x.filtered = in.filtered;
  const ExplorerSettings& st = in.settings;
  const bool postflop = postflop_node(n);

  auto in_action_filter = [&](int ai) {
    return std::find(in.action_filter.begin(), in.action_filter.end(), ai) != in.action_filter.end();
  };
  auto row_weight_for = [&](const gs::api::HandTableRow* r, int col) -> double {
    if (!r || !(r->reach > 0)) return 0.0;
    if (!weighted) return r->reach;
    if (col != x.actor) return 0.0;
    double af = 0.0;
    for (const int ai : in.action_filter)
      if (ai >= 0 && size_t(ai) < r->freq.size()) af += std::max(0.0, r->freq[size_t(ai)]);
    return r->reach * af;
  };

  // Compute per-seat total (unfiltered) and counted (filtered) reach.
  std::vector<double> seat_total(size_t(nseats), 0.0), seat_counted(size_t(nseats), 0.0);
  const auto& primary_pages = postflop ? data.made : data.pair;
  const auto& primary_base = postflop ? data.base_made : data.base_pair;
  for (int i = 0; i < nseats; ++i) {
    const int s = active_seats[size_t(i)];
    if (size_t(s) < primary_pages.size() && primary_pages[size_t(s)].status.ok())
      seat_counted[size_t(i)] = row_weight_for(&primary_pages[size_t(s)].totals, i);
    if (size_t(s) < data.seat_total_reach.size() && data.seat_total_reach[size_t(s)] > 0)
      seat_total[size_t(i)] = data.seat_total_reach[size_t(s)];
    else if (size_t(s) < primary_base.size() && primary_base[size_t(s)].status.ok() &&
             primary_base[size_t(s)].totals.reach > 0)
      seat_total[size_t(i)] = primary_base[size_t(s)].totals.reach;
    else if (size_t(s) < n.seat_combos.size() && n.seat_combos[size_t(s)] > 0)
      seat_total[size_t(i)] = n.seat_combos[size_t(s)];
    else
      seat_total[size_t(i)] = seat_counted[size_t(i)];
  }

  struct RawRow {
    std::string id, label, tip;
    bool always_show = false;
    std::vector<const gs::api::HandTableRow*> rows;  // per seat
    bool any_base = false;
  };
  struct RawGroup {
    std::string id, title;
    std::vector<RawRow> rows;
  };
  std::vector<RawGroup> raw_groups;

  auto populate_group_from_defs = [&](std::string gid, std::string title, const std::string& prefix,
                                      const gs::api::CategoryDefVec& defs_in,
                                      const std::vector<gs::api::HandTablePage>& pages,
                                      const std::vector<gs::api::HandTablePage>& base_pages) {
    RawGroup rg{std::move(gid), std::move(title), {}};
    gs::api::CategoryDefVec sorted = defs_in;
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.order > b.order; });
    for (const auto& d : sorted) {
      RawRow rr;
      rr.id = prefix + ":" + d.key;
      rr.label = d.label;
      rr.tip = d.key + std::string(kTip);
      rr.rows.resize(size_t(nseats), nullptr);
      for (int i = 0; i < nseats; ++i) {
        const int s = active_seats[size_t(i)];
        const auto* r = find_row_by_key(pages, s, rr.id);
        rr.rows[size_t(i)] = r;
        if (r && r->reach > 0) rr.any_base = true;
        if (const auto* br = find_row_by_key(base_pages, s, rr.id); br && br->reach > 0) rr.any_base = true;
      }
      if (rr.any_base) rg.rows.push_back(std::move(rr));
    }
    if (!rg.rows.empty()) raw_groups.push_back(std::move(rg));
  };

  if (postflop) {
    const auto& defs = plo_cat_defs();
    populate_group_from_defs("made", "Made hands", "made", defs.made, data.made, data.base_made);
    populate_group_from_defs("draw", "Draws", "draw", defs.draw_classes, data.draw, data.base_draw);
    gs::api::CategoryDefVec flags_only;
    for (const auto& d : defs.draw_flags)
      if (d.group == "flag") flags_only.push_back(d);
    populate_group_from_defs("flag", "Flags", "flag", flags_only, data.flag, data.base_flag);
  } else {
    static const std::vector<std::pair<std::string, std::string>> kPairs = {
        {"quads", "Quads"}, {"trips", "Trips"}, {"two_pair", "Two pair"}, {"one_pair", "One pair"}, {"no_pair", "No pair"},
    };
    RawGroup pg{"pair", "Pairs", {}};
    for (const auto& [k, lbl] : kPairs) {
      RawRow rr{"pair:" + k, lbl, k + std::string(kTip), false, std::vector<const gs::api::HandTableRow*>(size_t(nseats), nullptr), false};
      for (int i = 0; i < nseats; ++i) {
        const int s = active_seats[size_t(i)];
        rr.rows[size_t(i)] = find_row_by_key(data.pair, s, rr.id);
        if (rr.rows[size_t(i)] && rr.rows[size_t(i)]->reach > 0) rr.any_base = true;
        if (const auto* br = find_row_by_key(data.base_pair, s, rr.id); br && br->reach > 0) rr.any_base = true;
      }
      if (rr.any_base) pg.rows.push_back(std::move(rr));
    }
    if (!pg.rows.empty()) raw_groups.push_back(std::move(pg));

    static const std::vector<std::pair<std::string, std::string>> kSuits = {
        {"double_suited", "Double-suited"}, {"triple_suited", "Triple-suited"}, {"single_suited", "Single-suited"},
        {"rainbow", "Rainbow"},             {"three_suited", "Three-suited"},   {"monotone", "Monotone"},
    };
    RawGroup sg{"suits", "Suits", {}};
    for (const auto& [k, lbl] : kSuits) {
      RawRow rr{"suits:" + k, lbl, k + std::string(kTip), false, std::vector<const gs::api::HandTableRow*>(size_t(nseats), nullptr), false};
      for (int i = 0; i < nseats; ++i) {
        const int s = active_seats[size_t(i)];
        rr.rows[size_t(i)] = find_row_by_key(data.suits, s, rr.id);
        if (rr.rows[size_t(i)] && rr.rows[size_t(i)]->reach > 0) rr.any_base = true;
        if (const auto* br = find_row_by_key(data.base_suits, s, rr.id); br && br->reach > 0) rr.any_base = true;
      }
      if (rr.any_base) sg.rows.push_back(std::move(rr));
    }
    if (!sg.rows.empty()) raw_groups.push_back(std::move(sg));
  }

  auto populate_buckets = [&](std::string gid, std::string title, const std::string& row_title, const std::string& tip_base,
                              const std::vector<double>& edges, const std::vector<gs::api::HandTablePage>& pages,
                              const std::vector<gs::api::HandTablePage>& base_pages) {
    if (edges.empty()) return;
    RawGroup rg{std::move(gid), std::move(title), {}};
    for (const auto& b : buckets(rg.id, row_title, edges)) {
      RawRow rr{b.id, b.label, tip_base + std::string(kTip), false,
                std::vector<const gs::api::HandTableRow*>(size_t(nseats), nullptr), false};
      for (int i = 0; i < nseats; ++i) {
        const int s = active_seats[size_t(i)];
        rr.rows[size_t(i)] = find_row_by_key(pages, s, b.id);
        if (rr.rows[size_t(i)] && rr.rows[size_t(i)]->reach > 0) rr.any_base = true;
        if (const auto* br = find_row_by_key(base_pages, s, b.id); br && br->reach > 0) rr.any_base = true;
      }
      if (rr.any_base) rg.rows.push_back(std::move(rr));
    }
    if (!rg.rows.empty()) raw_groups.push_back(std::move(rg));
  };

  if (st.show_eq) populate_buckets("eq", "Equity", "Equity", "equity", st.eq_edges, data.eq, data.base_eq);
  if (st.show_ev) populate_buckets("ev", "EV (% of pot)", "EV", "EV in % of the pot", st.ev_edges, data.ev, data.base_ev);

  if (!st.plo_custom.empty()) {
    RawGroup cg{"custom", "Custom", {}};
    for (size_t ci = 0; ci < st.plo_custom.size(); ++ci) {
      const auto& g = st.plo_custom[ci];
      RawRow rr{"custom:" + g.name, g.name, g.expression + std::string(kTip), true,
                std::vector<const gs::api::HandTableRow*>(size_t(nseats), nullptr), true};
      for (int i = 0; i < nseats; ++i)
        rr.rows[size_t(i)] = find_row_by_order(data.custom, active_seats[size_t(i)], uint64_t(ci));
      cg.rows.push_back(std::move(rr));
    }
    raw_groups.push_back(std::move(cg));
  }

  // Max counted reach per seat across all rows (for bar scaling).
  std::vector<double> scale(size_t(nseats), 0.0);
  for (const auto& rg : raw_groups)
    for (const auto& rr : rg.rows)
      for (int s = 0; s < nseats; ++s) scale[size_t(s)] = std::max(scale[size_t(s)], row_weight_for(rr.rows[size_t(s)], s));

  const std::vector<ActionGroup> action_groups =
      group_actions(actions, in.palette, in.band_order, in.size_grouping, NumberFormat{}, in.bucket_edges);
  const std::vector<RowPick> picks = in.state ? in.state->picks : std::vector<RowPick>{};

  for (const auto& rg : raw_groups) {
    ExplorerGroup out{rg.id, rg.title, {}};
    for (const auto& rr : rg.rows) {
      ExplorerRow row{rr.id, rr.label, rr.tip, 0, {}};
      for (const auto& p : picks)
        if (p.row == row.id) row.pick = p.negated ? 2 : 1;
      for (int s = 0; s < nseats; ++s) {
        ExplorerCell cell;
        cell.blank = weighted && s != x.actor;
        if (!cell.blank) {
          const gs::api::HandTableRow* hr = rr.rows[size_t(s)];
          cell.combos = row_weight_for(hr, s);
          cell.share = seat_counted[size_t(s)] > 0 ? cell.combos / seat_counted[size_t(s)] : 0.0;
          cell.text = st.percent ? NumberFormat::percent(cell.share, 1) : format_plo_count(cell.combos);
          cell.bar = st.full_bars ? (cell.combos > 1e-9 ? 1.0f : 0.0f)
                                  : scale[size_t(s)] > 0 ? float(std::min(1.0, cell.combos / scale[size_t(s)])) : 0.0f;
          if (s == x.actor && hr && cell.combos > 1e-12 && !hr->freq.empty()) {
            cell.split = true;
            double at = 0.0;
            const double denom = weighted ? (cell.combos / std::max(1e-12, hr->reach)) : 1.0;
            for (const auto& grp : action_groups) {
              double w = 0.0;
              for (const int ai : grp.actions) {
                if (weighted && !in_action_filter(ai)) continue;
                if (size_t(ai) < hr->freq.size()) w += std::max(0.0, hr->freq[size_t(ai)]);
              }
              if (denom > 1e-12) w /= denom;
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
    const std::string pc = NumberFormat::percent(t > 0 ? c / t : 0, 1);
    const std::string cc = format_plo_count(c);
    x.footer.push_back(weighted && s != x.actor ? "-" : st.percent ? pc + " (" + cc + ")" : cc + " (" + pc + ")");
  }
  const std::string mid = in.using_last_valid ? "Filtered (last valid filter)" : "Filtered";
  for (size_t i = 0; i < x.footer.size(); ++i) {
    const std::string cell = x.seat_names[i] + ": " + x.footer[i];
    if (x.footer.size() == 2)
      x.footer_line += i == 0 ? cell + "   " + mid + "   " : cell;
    else
      x.footer_line += (i == 0 ? mid + "   " : "   ") + cell;
  }
  if (x.groups.empty()) x.empty_text = "No hands at this node";
  return x;
}

}  // namespace gs::app
