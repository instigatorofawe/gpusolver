#include "app/grid_model.hpp"

#include <algorithm>
#include <cmath>

namespace gs::app {

namespace {
const char* mode_title(ViewMode m) {
  switch (m) {
    case ViewMode::kStrategy:
      return "Strategy";
    case ViewMode::kStrategyEv:
      return "Strategy+EV";
    case ViewMode::kEv:
      return "EV";
    case ViewMode::kEquity:
      return "Equity";
    case ViewMode::kEqr:
      return "EQR";
    case ViewMode::kRange:
      return "Range";
    case ViewMode::kCompareEv:
      return "Compare EV";
  }
  return "";
}

std::string action_label(const gs::api::Action& a, double pot, const NumberFormat& f) {
  using gs::api::ActionKind;
  if (a.kind == ActionKind::kBet || a.kind == ActionKind::kRaise || a.kind == ActionKind::kAllIn)
    return a.label + " (" + NumberFormat::fixed(a.pot_fraction * 100, 0) + "%)";
  (void)pot;
  (void)f;
  return a.label;
}
}  // namespace

GridModel build_grid(const gs::api::NodeView& node, const GridOptions& o) {
  GridModel g;
  const int nseats = int(node.seats.size());
  if (nseats == 0) return g;
  int seat = o.seat >= 0 ? o.seat : node.header.actor;
  if (seat < 0 || seat >= nseats) seat = 0;
  g.seat = seat;
  g.iteration = node.iteration;
  const auto& actions = node.header.actions;
  g.actor_shown = node.header.actor == seat && !actions.empty() &&
                  node.strategy.size() == actions.size() * size_t(kNumCombos);

  const std::vector<ClassAggregate> agg = class_grid(node, seat);
  const RangeSummary sum = range_summary(node, seat);
  g.combos = sum.combos;
  const std::vector<Rgb> colors = o.palette.colors(actions);
  const std::vector<int> order = band_permutation(actions, o.band_order);
  const double pot = double(node.header.pot);

  // Value modes: one scale per node (C6 §3); EV diverging around the seat's range EV (U2-6).
  const bool value_mode = o.mode == ViewMode::kEv || o.mode == ViewMode::kEquity ||
                          o.mode == ViewMode::kEqr || o.mode == ViewMode::kRange;
  HeatScale scale;
  if (value_mode) {
    std::vector<double> vals;
    for (const auto& a : agg) {
      if (!a.in_range()) continue;
      if (o.mode == ViewMode::kEv && a.ev) vals.push_back(*a.ev);
      if (o.mode == ViewMode::kEquity && a.equity) vals.push_back(*a.equity);
      if (o.mode == ViewMode::kEqr && a.eqr) vals.push_back(*a.eqr);
      if (o.mode == ViewMode::kRange) vals.push_back(a.weight);
    }
    if (o.mode == ViewMode::kRange)
      scale = {HeatScale::Kind::kSequential, 0, 1, 0, HeatScale::Palette::kStandard};
    else if (o.mode == ViewMode::kEquity)
      scale = HeatScale::fitting(vals, HeatScale::Kind::kDiverging, 0.5);
    else if (o.mode == ViewMode::kEqr)
      scale = HeatScale::fitting(vals, HeatScale::Kind::kDiverging, 1.0);
    else
      scale = HeatScale::fitting(vals, HeatScale::Kind::kDiverging, sum.ev.value_or(0));
  }

  g.cells.resize(kNumClasses);
  g.bands.reserve(size_t(kNumClasses) * std::max<size_t>(1, actions.size()));
  const Rgb grey = *Rgb::from_hex("#3A3A3A");
  for (int k = 0; k < kNumClasses; ++k) {
    const ClassAggregate& a = agg[size_t(k)];
    GridCell& c = g.cells[size_t(k)];
    c.cls = k;
    c.label = class_table()[k].name;
    c.combos = a.combos;
    c.state = a.blocked() ? CellState::kBlocked : a.in_range() ? CellState::kInRange : CellState::kNotInRange;
    c.fill =
        o.fill_by_weight && c.state == CellState::kInRange ? float(std::clamp(a.weight, 0.0, 1.0)) : 1.0f;
    c.background = grey;
    c.text_color = Rgb{1, 1, 1};
    if (c.state != CellState::kInRange) continue;

    if (value_mode) {
      std::optional<double> v;
      if (o.mode == ViewMode::kEv) v = a.ev;
      if (o.mode == ViewMode::kEquity) v = a.equity;
      if (o.mode == ViewMode::kEqr) v = a.eqr;
      if (o.mode == ViewMode::kRange) v = a.weight;
      if (v) {
        c.background = scale.color(*v);
        c.text_color = c.background.legible_text();
        c.corner = o.mode == ViewMode::kEv      ? o.format.ev(*v, pot)
                   : o.mode == ViewMode::kRange ? NumberFormat::fixed(a.combos, 1)
                   : o.mode == ViewMode::kEqr   ? NumberFormat::percent(*v, 0)
                                                : NumberFormat::percent(*v, 0);
      }
      continue;
    }
    // Strategy modes: bands in display order, widths = the reach-weighted mix.
    if (!g.actor_shown || a.mix.size() != actions.size()) {
      c.background = *Rgb::from_hex("#5A6B7D");  // the non-acting seat: range only
      c.text_color = c.background.legible_text();
      continue;
    }
    double x = 0, best = -1;
    for (const int ai : order) {
      const double w = a.mix[size_t(ai)];
      if (w > best) best = w, c.text_color = colors[size_t(ai)].legible_text();
      if (w < o.min_band) {
        x += std::max(0.0, w);
        continue;
      }
      g.bands.push_back({k, ai, float(x), float(std::min(1.0, x + w)), colors[size_t(ai)]});
      x += w;
    }
    if (!g.bands.empty() && g.bands.back().cell == k) g.bands.back().x1 = 1.0f;  // close rounding gaps
    if (o.mode == ViewMode::kStrategyEv && a.ev) c.corner = o.format.ev(*a.ev, pot);
  }

  if (g.actor_shown) {
    for (const int ai : order) {
      ActionChip chip;
      chip.action = ai;
      chip.label = action_label(actions[size_t(ai)], pot, o.format);
      chip.color = colors[size_t(ai)];
      chip.freq = ai < int(sum.action_freq.size()) ? sum.action_freq[size_t(ai)] : 0;
      chip.combos = ai < int(sum.action_combos.size()) ? sum.action_combos[size_t(ai)] : 0;
      if (ai < int(sum.action_ev.size())) chip.ev = sum.action_ev[size_t(ai)];
      g.actions.push_back(std::move(chip));
    }
  }
  const auto& s = node.seats[size_t(seat)];
  g.title = s.role + " (" + s.id + ")" + (g.actor_shown ? " to act" : "") + "   " + mode_title(o.mode) +
            "   " + NumberFormat::fixed(sum.combos, 1) + " combos";
  return g;
}

}  // namespace gs::app
