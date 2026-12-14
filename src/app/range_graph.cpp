#include "app/range_graph.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <unordered_map>

#include "app/filter_set.hpp"
#include "app/hand_math.hpp"
#include "app/live_seats.hpp"

namespace gs::app {

namespace {

// Marker sizes in logical px (the viewbox scales them by the plot's height).
constexpr double kMarkPx = 1.8;        // a combo's marker radius
constexpr double kWeightedMaxPx = 3.0;  // an action selection's marker at frequency 1
constexpr double kHoverPx = 2.1;
constexpr double kMinWeight = 0.02;     // frequencies below this get no marker

struct Points {
  std::vector<int> combos;  // ascending by value
  std::vector<double> xs, ys, ws;
};

Points curve(const gs::api::NodeView& n, int seat, bool ev) {
  Points p;
  const float* reach = hand_row(n.reach, seat);
  const float* vals = hand_row(ev ? n.ev : n.equity, seat);
  const double pot = double(n.header.pot);
  if (!reach || !vals || (ev && pot <= 0)) return p;
  const std::vector<double> mw = matchup_weights(n, seat);
  std::vector<int> cs;
  double total = 0, reach_total = 0;
  for (int c = 0; c < kNumCombos; ++c) {
    if (!present_at(n, seat, c) || reach[c] <= 0) continue;
    cs.push_back(c);
    total += mw[size_t(c)];
    reach_total += reach[c];
  }
  if (cs.empty()) return p;
  const bool use_reach = !(total > 0);  // a range blocking every opponent hand: reach weights
  auto weight = [&](int c) { return use_reach ? double(reach[c]) : mw[size_t(c)]; };
  const double sum = use_reach ? reach_total : total;
  auto value = [&](int c) { return ev ? 100.0 * double(vals[c]) / pot : 100.0 * double(vals[c]); };
  std::stable_sort(cs.begin(), cs.end(), [&](int a, int b) { return value(a) < value(b); });
  double cum = 0;
  for (const int c : cs) {
    const double w = weight(c) / sum;
    p.combos.push_back(c);
    p.ws.push_back(w);
    p.xs.push_back(100.0 * (cum + w / 2));
    p.ys.push_back(value(c));
    cum += w;
  }
  return p;
}

// A number with two decimals and a trailing space (the paths hold thousands of them: no snprintf).
void num2(std::string& s, double v) {
  long long k = std::llround(v * 100.0);
  if (k < 0) {
    s += '-';
    k = -k;
  }
  s += std::to_string(k / 100);
  s += '.';
  s += char('0' + (k / 10) % 10);
  s += char('0' + k % 10);
  s += ' ';
}

void append_circle(std::string& s, double x, double y, double r) {
  s += "M ";
  num2(s, x - r);
  num2(s, y);
  for (const double dx : {2 * r, -2 * r}) {
    s += "a ";
    num2(s, r);
    num2(s, r);
    s += "0 1 0 ";
    num2(s, dx);
    s += "0 ";
  }
  s += "Z ";
}

}  // namespace

RangeGraph range_graph(const gs::api::NodeView* node, const GraphInput& in) {
  RangeGraph g;
  g.equity = in.settings.equity;
  g.ev = in.settings.ev;
  const float pw = std::max(40.0f, in.plot_width), ph = std::max(40.0f, in.plot_height);
  g.view_height = 100;
  g.view_width = 100.0 * double(pw) / double(ph);
  const double unit_px = double(ph) / g.view_height;  // logical px per viewbox unit
  const double pad = kWeightedMaxPx / unit_px + 0.5;
  g.pad_x = float(pad / g.view_width);
  g.pad_y = float(pad / g.view_height);
  // x ticks: every 10 on a wide plot, every 25 on a narrow one.
  const int xstep = pw < 320 ? 25 : 10;
  for (int x = 0; x <= 100; x += xstep) g.x_ticks.push_back({std::to_string(x), float(x) / 100.0f});
  // UA1 (unified_app.md §3.2): a postflop node of an N-seat solution draws its two live seats; per-seat masks
  // given for every seat are narrowed to theirs.
  if (node && has_live_pair(*node)) {
    const gs::api::NodeView v = two_seat_view(*node);
    auto narrow = [&](const std::vector<std::vector<uint8_t>>* m, std::vector<std::vector<uint8_t>>& out) {
      if (!m || m->size() != node->seats.size()) return m;
      for (const int s : node->live_seats) out.push_back((*m)[size_t(s)]);
      return const_cast<const std::vector<std::vector<uint8_t>>*>(&out);
    };
    std::vector<std::vector<uint8_t>> f, h;
    GraphInput two = in;
    two.filter = narrow(in.filter, f);
    two.hover = narrow(in.hover, h);
    return range_graph(&v, two);
  }
  if (!node || node->seats.empty()) {
    g.note = "No node";
    for (int y = 0; y <= 100; y += 10) g.y_ticks.push_back({std::to_string(y), float(y) / 100.0f});
    return g;
  }
  const gs::api::NodeView& n = *node;
  const int nseats = int(n.seats.size());
  auto hidden = [&](int s) {
    return std::find(in.settings.hidden_seats.begin(), in.settings.hidden_seats.end(), s) != in.settings.hidden_seats.end();
  };
  for (int s = 0; s < nseats; ++s) {
    const auto& seat = n.seats[size_t(s)];
    g.seats.push_back({seat.role.empty() ? seat.id : seat.role, s, !hidden(s)});
  }
  const int actor = n.header.actor;
  const bool weighted = in.action_weights && in.action_weights->size() == size_t(kNumCombos) && actor >= 0;
  const bool filtered = in.filter && int(in.filter->size()) == nseats;

  // Series in legend order: the in-position seat first (reverse node order), EQ before EV.
  struct Pending {
    int seat;
    bool ev;
    Points pts;
  };
  std::vector<Pending> pend;
  bool missing_eq = false, missing_ev = false;
  for (int s = nseats; s-- > 0;) {
    if (hidden(s)) continue;
    for (const bool ev : {false, true}) {
      if (ev ? !in.settings.ev : !in.settings.equity) continue;
      Points p = curve(n, s, ev);
      if (p.combos.empty()) {
        const bool has_row = hand_row(ev ? n.ev : n.equity, s) != nullptr;
        if (!has_row) (ev ? missing_ev : missing_eq) = true;
        continue;
      }
      pend.push_back({s, ev, std::move(p)});
    }
  }
  if (missing_eq) g.note = "No equity at this node";
  if (missing_ev)
    g.note += std::string(g.note.empty() ? "" : "; ") +
              (n.values_iteration == 0 ? "No values yet: Refresh (" + in.refresh_shortcut + ")" : "No EV at this node");

  double vmax = 0;
  for (const auto& p : pend)
    for (const double y : p.pts.ys) vmax = std::max(vmax, y);
  // Above 100 the axis grows in steps of 25, coarser (50, 100, 250, 500, 1000, 2500, …) when that would make
  // more than 12 ticks.
  long long ystep = 10;
  if (vmax > 100.0 + 1e-9) {
    ystep = 25;
    for (int k = 0; k < 18 && vmax / double(ystep) > 12.0; ++k) ystep = k % 3 == 2 ? ystep * 5 / 2 : ystep * 2;
  }
  g.y_max = vmax <= 100.0 + 1e-9 ? 100.0 : std::ceil(vmax / double(ystep)) * double(ystep);
  const double tick_px = double(ph) * double(ystep) / g.y_max;
  const int label_every = std::max(1, int(std::ceil(14.0 / std::max(1.0, tick_px))));
  for (long long y = 0, i = 0; y <= (long long)(g.y_max + 0.5); y += ystep, ++i)
    g.y_ticks.push_back({i % label_every == 0 ? std::to_string(y) : std::string(), float(double(y) / g.y_max)});

  const double W = g.view_width, H = g.view_height;
  auto X = [&](double x) { return pad + x / 100.0 * (W - 2 * pad); };
  auto Y = [&](double y) { return H - pad - std::clamp(y, 0.0, g.y_max) / g.y_max * (H - 2 * pad); };
  const double r0 = kMarkPx / unit_px, rmax = kWeightedMaxPx / unit_px;
  g.pad = pad;
  g.hover_radius = kHoverPx / unit_px;

  const double pot = double(n.header.pot);
  NumberFormat f = in.format;
  for (auto& p : pend) {
    GraphSeries s;
    s.seat = p.seat;
    s.ev = p.ev;
    s.tone = p.seat * 2 + (p.ev ? 1 : 0);
    s.xs = p.pts.xs;
    s.ys = p.pts.ys;
    s.ws = p.pts.ws;
    s.combos = p.pts.combos;
    s.thin = filtered || weighted;
    // The line, thinned to the points that move it by a third of a unit (a few hundred per curve).
    double lx = -1e9, ly = -1e9;
    const size_t np = p.pts.xs.size();
    s.line.reserve(np * 14);
    s.marks.reserve(np * 40);
    for (size_t i = 0; i < np; ++i) {
      const double x = X(p.pts.xs[i]), y = Y(p.pts.ys[i]);
      if (i != 0 && i + 1 != np && std::abs(x - lx) < 0.33 && std::abs(y - ly) < 0.33) continue;
      s.line += s.line.empty() ? "M " : "L ";
      num2(s.line, x);
      num2(s.line, y);
      lx = x, ly = y;
    }
    if (np == 1) {
      s.line += "L ";
      num2(s.line, lx + 0.3);
      num2(s.line, ly);
    }
    // Markers: every combo, the filter's, or the action selection's (the actor's curve only).
    s.mark_radius.assign(np, 0);
    double mx = -1e9, my = -1e9, mr = 0;
    for (size_t i = 0; i < np; ++i) {
      const int c = p.pts.combos[i];
      const bool pass = !filtered || (*in.filter)[size_t(p.seat)][size_t(c)];
      double r = 0;
      if (weighted) {
        const double w = p.seat == actor ? (*in.action_weights)[size_t(c)] : 0.0;
        r = pass && w >= kMinWeight ? rmax * w : 0;
      } else {
        r = pass ? r0 : 0;
      }
      s.mark_radius[i] = r;
      const double x = X(p.pts.xs[i]), y = Y(p.pts.ys[i]);
      if (r > 0) {
        ++s.mark_count;
        // Circles that would cover the previous one add nothing: skip them (the count keeps them).
        if (std::abs(x - mx) >= 0.45 * std::min(r, mr) || std::abs(y - my) >= 0.45 * std::min(r, mr) ||
            std::abs(r - mr) > 0.25 * r0 || i + 1 == np) {
          append_circle(s.marks, x, y, r);
          mx = x, my = y, mr = r;
        }
      }
    }
    // Legend: "IP EQ: 45.42", "IP EV: 88.31" (current units); the tooltip has the combos and EQR.
    const RangeSummary sum = range_summary(n, p.seat);
    const std::string name = g.seats[size_t(p.seat)].name;
    GraphLegendLine l;
    l.tone = s.tone;
    if (p.ev) {
      const double v = size_t(p.seat) < n.seat_ev.size() ? n.seat_ev[size_t(p.seat)] : sum.ev.value_or(0);
      l.text = name + " EV: " + (n.values_estimated ? "≈" : "") + f.ev(v, pot);
    } else {
      const double v = size_t(p.seat) < n.seat_equity.size() ? n.seat_equity[size_t(p.seat)] : sum.equity.value_or(0);
      l.text = name + " EQ: " + NumberFormat::fixed(100.0 * v, 2);
    }
    const auto& seat = n.seats[size_t(p.seat)];
    l.tip = seat.role + " (" + seat.id + "): " + NumberFormat::fixed(sum.combos, 1) + " combos";
    if (sum.eqr) l.tip += " · EQR " + NumberFormat::percent(*sum.eqr, 0);
    if (p.ev) {
      l.tip += " · values @ it " + NumberFormat::thousands(int64_t(n.values_iteration));
      if (n.values_stale || n.values_iteration < n.iteration) l.tip += " (stale)";
      if (n.values_estimated) l.tip += " (estimated)";
    }
    g.legend.push_back(std::move(l));
    g.series.push_back(std::move(s));
  }
  g.description = "Graph";
  for (const auto& l : g.legend) g.description += ", " + l.text;
  if (!g.note.empty()) g.description += "; " + g.note;
  set_graph_hover(g, in.hover);
  return g;
}

void set_graph_hover(RangeGraph& g, const std::vector<std::vector<uint8_t>>* hover) {
  const double W = g.view_width, H = g.view_height, pad = g.pad, rh = g.hover_radius;
  for (auto& s : g.series) {
    s.hover.clear();
    s.hover_count = 0;
    if (!hover || size_t(s.seat) >= hover->size() || (*hover)[size_t(s.seat)].size() != size_t(kNumCombos)) continue;
    const std::vector<uint8_t>& m = (*hover)[size_t(s.seat)];
    double hx = -1e9, hy = -1e9;
    const size_t np = s.combos.size();
    for (size_t i = 0; i < np; ++i) {
      if (!m[size_t(s.combos[i])]) continue;
      ++s.hover_count;
      const double x = pad + s.xs[i] / 100.0 * (W - 2 * pad);
      const double y = H - pad - std::clamp(s.ys[i], 0.0, g.y_max) / g.y_max * (H - 2 * pad);
      if (std::abs(x - hx) >= 0.45 * rh || std::abs(y - hy) >= 0.45 * rh || i + 1 == np) {
        append_circle(s.hover, x, y, rh);
        hx = x, hy = y;
      }
    }
  }
}

std::string value_readout(const gs::api::NodeView* node, ViewMode mode, int seat, const NumberFormat& f) {
  if (!node || seat < 0 || seat >= int(node->seats.size())) return "";
  const gs::api::NodeView& n = *node;
  const std::string name = n.seats[size_t(seat)].role.empty() ? n.seats[size_t(seat)].id : n.seats[size_t(seat)].role;
  const RangeSummary sum = range_summary(n, seat);
  switch (mode) {
    case ViewMode::kEquity: {
      const std::optional<double> v = size_t(seat) < n.seat_equity.size() ? std::optional<double>(n.seat_equity[size_t(seat)]) : sum.equity;
      return v ? name + " Equity: " + NumberFormat::fixed(100.0 * *v, 2) : "";
    }
    case ViewMode::kEv: {
      const std::optional<double> v = size_t(seat) < n.seat_ev.size() ? std::optional<double>(n.seat_ev[size_t(seat)]) : sum.ev;
      return v ? name + " EV: " + f.ev(*v, double(n.header.pot)) : "";
    }
    case ViewMode::kEqr: {
      if (n.values_stale && n.seat_eqr.empty() && n.eqr.empty()) return name + " EQR: – (Refresh)";
      const std::optional<double> v = size_t(seat) < n.seat_eqr.size() ? std::optional<double>(n.seat_eqr[size_t(seat)]) : sum.eqr;
      return v ? name + " EQR: " + NumberFormat::percent(*v, 0) : name + " EQR: –";
    }
    case ViewMode::kRange: {
      const CardMask board = board_mask(n.header.board);
      int live = 0;
      for (int c = 0; c < kNumCombos; ++c) live += (combo_mask(c) & board) == 0;
      const double combos = size_t(seat) < n.seat_combos.size() ? n.seat_combos[size_t(seat)] : sum.combos;
      return NumberFormat::fixed(combos, 1) + " combos · " + NumberFormat::percent(live > 0 ? combos / live : 0, 2);
    }
    default:
      return "";
  }
}

// ---- PL7c: PLO DistributionGraph (`eqq:256` quantiles and hovered-group markers) ---------------------------

gs::api::HandTableQuery plo_graph_query(const std::string& path, int seat, const std::string& filter, uint64_t epoch,
                                        uint32_t bins) {
  gs::api::HandTableQuery q;
  q.path = path;
  q.seat = seat;
  q.group_by = {"eqq:" + std::to_string(std::clamp<uint32_t>(bins, 1, 5000))};
  q.filter = filter;
  q.sort_key = "label";
  q.descending = false;
  q.offset = 0;
  q.limit = std::clamp<uint32_t>(bins, 1, 5000);
  q.fields = uint32_t(gs::api::HandTableField::kEquity) | uint32_t(gs::api::HandTableField::kEv);
  q.epoch = epoch;
  return q;
}

PloGraphData query_plo_graph(const gs::api::Solution& sol, const gs::api::NodeView& node,
                             const std::string& filter_text, const std::string& hover_filter, uint64_t epoch,
                             uint32_t bins) {
  PloGraphData d;
  const int nseats = int(node.seats.size());
  const std::vector<int> active_seats = panel_seats(node);
  const std::string variant = node.hand_space.cards > 2 ? node.hand_space.variant : std::string("plo4");
  d.eqq.resize(size_t(nseats));
  if (!filter_text.empty()) d.eqq_filtered.resize(size_t(nseats));
  if (!hover_filter.empty()) d.eqq_hover.resize(size_t(nseats));
  for (const int s : active_seats) {
    if (s < 0 || s >= nseats) continue;
    d.eqq[size_t(s)] = sol.query_hands(plo_graph_query(node.header.path, s, "", epoch, bins));
    if (!filter_text.empty())
      d.eqq_filtered[size_t(s)] = sol.query_hands(plo_graph_query(node.header.path, s, filter_text, epoch, bins));
    if (!hover_filter.empty()) {
      const std::string hf = combine_plo_filters(filter_text, hover_filter, variant);
      d.eqq_hover[size_t(s)] = sol.query_hands(plo_graph_query(node.header.path, s, hf, epoch, bins));
    }
  }
  return d;
}

RangeGraph plo_range_graph(const gs::api::NodeView* node, const PloGraphData& data, const GraphInput& in) {
  RangeGraph g;
  g.equity = in.settings.equity;
  g.ev = in.settings.ev;
  const float pw = std::max(40.0f, in.plot_width), ph = std::max(40.0f, in.plot_height);
  g.view_height = 100;
  g.view_width = 100.0 * double(pw) / double(ph);
  const double unit_px = double(ph) / g.view_height;
  const double pad = kWeightedMaxPx / unit_px + 0.5;
  g.pad_x = float(pad / g.view_width);
  g.pad_y = float(pad / g.view_height);
  const int xstep = pw < 320 ? 25 : 10;
  for (int x = 0; x <= 100; x += xstep) g.x_ticks.push_back({std::to_string(x), float(x) / 100.0f});

  if (!node || node->seats.empty()) {
    g.note = "No node";
    for (int y = 0; y <= 100; y += 10) g.y_ticks.push_back({std::to_string(y), float(y) / 100.0f});
    return g;
  }
  const gs::api::NodeView& n = *node;
  const std::vector<int> active_seats = panel_seats(n);
  auto hidden = [&](int s) {
    return std::find(in.settings.hidden_seats.begin(), in.settings.hidden_seats.end(), s) != in.settings.hidden_seats.end();
  };
  for (const int s : active_seats) {
    if (s < 0 || size_t(s) >= n.seats.size()) continue;
    const auto& seat = n.seats[size_t(s)];
    g.seats.push_back({seat.role.empty() ? seat.id : seat.role, s, !hidden(s)});
  }

  const double pot = double(n.header.pot);
  const bool filtered = !data.eqq_filtered.empty();

  struct BinPoint {
    uint64_t bin = 0;
    double x = 0, y = 0, w = 0;
    double reach = 0;
  };
  struct Pending {
    int seat = 0;
    bool ev = false;
    std::vector<BinPoint> pts;
    double total_hands = 0;
    double mean_eq = 0, mean_ev = 0;
  };
  std::vector<Pending> pend;
  bool missing_eq = false, missing_ev = false;

  for (size_t si = active_seats.size(); si-- > 0;) {
    const int s = active_seats[si];
    if (s < 0 || size_t(s) >= n.seats.size() || hidden(s)) continue;
    const bool has_page = size_t(s) < data.eqq.size() && data.eqq[size_t(s)].status.ok() && !data.eqq[size_t(s)].rows.empty();
    for (const bool ev : {false, true}) {
      if (ev ? !in.settings.ev : !in.settings.equity) continue;
      if (!has_page) {
        (ev ? missing_ev : missing_eq) = true;
        continue;
      }
      const auto& page = data.eqq[size_t(s)];
      if (ev && (!(page.available & uint32_t(gs::api::HandTableField::kEv)) || pot <= 0)) {
        missing_ev = true;
        continue;
      }
      std::vector<const gs::api::HandTableRow*> rows;
      double total_reach = 0;
      for (const auto& r : page.rows) {
        if (!(r.reach > 0)) continue;
        if (ev ? !std::isfinite(r.ev) : !std::isfinite(r.equity)) continue;
        rows.push_back(&r);
        total_reach += r.reach;
      }
      if (rows.empty() || !(total_reach > 0)) {
        (ev ? missing_ev : missing_eq) = true;
        continue;
      }
      if (ev) {
        std::stable_sort(rows.begin(), rows.end(),
                         [](const auto* a, const auto* b) { return a->ev < b->ev; });
      } else {
        std::stable_sort(rows.begin(), rows.end(),
                         [](const auto* a, const auto* b) { return a->order < b->order; });
      }
      Pending p;
      p.seat = s;
      p.ev = ev;
      p.total_hands = page.totals.reach > 0 ? page.totals.reach : total_reach;
      p.mean_eq = std::isfinite(page.totals.equity) ? page.totals.equity : 0.0;
      p.mean_ev = std::isfinite(page.totals.ev) ? page.totals.ev : 0.0;
      double cum = 0.0;
      p.pts.reserve(rows.size());
      for (const auto* r : rows) {
        const double w = r->reach / total_reach;
        const double y = ev ? (100.0 * r->ev / pot) : (100.0 * r->equity);
        if (!std::isfinite(y)) continue;
        p.pts.push_back({r->order, 100.0 * (cum + 0.5 * w), y, w, r->reach});
        cum += w;
      }
      pend.push_back(std::move(p));
    }
  }

  if (missing_eq) g.note = "No equity at this node";
  if (missing_ev)
    g.note += std::string(g.note.empty() ? "" : "; ") +
              (n.values_iteration == 0 ? "No values yet: Refresh (" + in.refresh_shortcut + ")" : "No EV at this node");

  double vmax = 0;
  for (const auto& p : pend)
    for (const auto& pt : p.pts)
      if (std::isfinite(pt.y)) vmax = std::max(vmax, std::min(pt.y, 1e12));
  long long ystep = 10;
  if (vmax > 100.0 + 1e-9) {
    ystep = 25;
    for (int k = 0; k < 28 && vmax / double(ystep) > 12.0; ++k) ystep = k % 3 == 2 ? ystep * 5 / 2 : ystep * 2;
  }
  g.y_max = vmax <= 100.0 + 1e-9 ? 100.0 : std::ceil(vmax / double(ystep)) * double(ystep);
  const double tick_px = double(ph) * double(ystep) / g.y_max;
  const int label_every = std::max(1, int(std::ceil(14.0 / std::max(1.0, tick_px))));
  const long long y_lim = std::min<long long>(static_cast<long long>(g.y_max + 0.5), ystep * 1000LL);
  for (long long y = 0, i = 0; y <= y_lim; y += ystep, ++i)
    g.y_ticks.push_back({i % label_every == 0 ? std::to_string(y) : std::string(), float(double(y) / g.y_max)});

  const double W = g.view_width, H = g.view_height;
  auto X = [&](double x) { return pad + x / 100.0 * (W - 2 * pad); };
  auto Y = [&](double y) { return H - pad - std::clamp(y, 0.0, g.y_max) / g.y_max * (H - 2 * pad); };
  const double r0 = kMarkPx / unit_px;
  const double rh = kHoverPx / unit_px;
  g.pad = pad;
  g.hover_radius = rh;

  auto build_bin_map = [](const std::vector<gs::api::HandTablePage>& pages, int seat) {
    std::unordered_map<uint64_t, double> m;
    if (seat >= 0 && size_t(seat) < pages.size() && pages[size_t(seat)].status.ok()) {
      for (const auto& r : pages[size_t(seat)].rows)
        if (r.reach > 0) m[r.order] = r.reach;
    }
    return m;
  };

  NumberFormat f = in.format;
  for (const auto& p : pend) {
    GraphSeries s;
    s.seat = p.seat;
    s.ev = p.ev;
    s.tone = p.seat * 2 + (p.ev ? 1 : 0);
    s.thin = filtered;
    const size_t np = p.pts.size();
    s.xs.reserve(np);
    s.ys.reserve(np);
    s.ws.reserve(np);
    s.combos.reserve(np);
    s.mark_radius.assign(np, 0.0);

    const auto filt_bins = filtered ? build_bin_map(data.eqq_filtered, p.seat) : std::unordered_map<uint64_t, double>{};
    const auto hover_bins = !data.eqq_hover.empty() ? build_bin_map(data.eqq_hover, p.seat)
                                                    : std::unordered_map<uint64_t, double>{};

    double lx = -1e9, ly = -1e9;
    double mx = -1e9, my = -1e9, mr = 0;
    double hx = -1e9, hy = -1e9;
    for (size_t i = 0; i < np; ++i) {
      const auto& pt = p.pts[i];
      s.xs.push_back(pt.x);
      s.ys.push_back(pt.y);
      s.ws.push_back(pt.w);
      s.combos.push_back(int(pt.bin));
      const double x = X(pt.x), y = Y(pt.y);
      if (i == 0 || i + 1 == np || std::abs(x - lx) >= 0.33 || std::abs(y - ly) >= 0.33) {
        s.line += s.line.empty() ? "M " : "L ";
        num2(s.line, x);
        num2(s.line, y);
        lx = x;
        ly = y;
      }
      double r = 0.0;
      if (!filtered) {
        r = r0;
      } else if (const auto it = filt_bins.find(pt.bin); it != filt_bins.end() && it->second > 0) {
        const double frac = std::clamp(it->second / std::max(1e-12, pt.reach), 0.25, 1.0);
        r = r0 * std::sqrt(frac);
      }
      s.mark_radius[i] = r;
      if (r > 0) {
        ++s.mark_count;
        if (std::abs(x - mx) >= 0.45 * std::min(r, mr) || std::abs(y - my) >= 0.45 * std::min(r, mr) ||
            std::abs(r - mr) > 0.25 * r0 || i + 1 == np) {
          append_circle(s.marks, x, y, r);
          mx = x;
          my = y;
          mr = r;
        }
      }
      if (const auto it = hover_bins.find(pt.bin); it != hover_bins.end() && it->second > 0) {
        ++s.hover_count;
        if (std::abs(x - hx) >= 0.45 * rh || std::abs(y - hy) >= 0.45 * rh || i + 1 == np) {
          append_circle(s.hover, x, y, rh);
          hx = x;
          hy = y;
        }
      }
    }
    if (np == 1) {
      s.line += "L ";
      num2(s.line, lx + 0.3);
      num2(s.line, ly);
    }

    const std::string name = g.seats[size_t(p.seat)].name;
    GraphLegendLine l;
    l.tone = s.tone;
    if (p.ev) {
      const double v = size_t(p.seat) < n.seat_ev.size() ? n.seat_ev[size_t(p.seat)] : p.mean_ev;
      l.text = name + " EV: " + (n.values_estimated ? "≈" : "") + f.ev(v, pot);
    } else {
      const double v = size_t(p.seat) < n.seat_equity.size() ? n.seat_equity[size_t(p.seat)] : p.mean_eq;
      l.text = name + " EQ: " + NumberFormat::fixed(100.0 * v, 2);
    }
    const auto& seat = n.seats[size_t(p.seat)];
    l.tip = seat.role + " (" + seat.id + "): " + NumberFormat::thousands(int64_t(std::llround(p.total_hands))) + " hands";
    if (size_t(p.seat) < n.seat_eqr.size() && std::isfinite(n.seat_eqr[size_t(p.seat)]))
      l.tip += " · EQR " + NumberFormat::percent(n.seat_eqr[size_t(p.seat)], 0);
    if (p.ev) {
      l.tip += " · values @ it " + NumberFormat::thousands(int64_t(n.values_iteration));
      if (n.values_stale || n.values_iteration < n.iteration) l.tip += " (stale)";
      if (n.values_estimated) l.tip += " (estimated)";
    }
    g.legend.push_back(std::move(l));
    g.series.push_back(std::move(s));
  }
  g.description = "Graph";
  for (const auto& l : g.legend) g.description += ", " + l.text;
  if (!g.note.empty()) g.description += "; " + g.note;
  return g;
}

std::string plo_value_readout(const gs::api::NodeView* node, ViewMode mode, int seat, const NumberFormat& f) {
  if (!node || seat < 0 || seat >= int(node->seats.size())) return "";
  if (mode != ViewMode::kRange) return value_readout(node, mode, seat, f);
  const double hands = size_t(seat) < node->seat_combos.size() ? node->seat_combos[size_t(seat)] : 0.0;
  return NumberFormat::thousands(int64_t(std::llround(hands))) + " hands";
}

}  // namespace gs::app
