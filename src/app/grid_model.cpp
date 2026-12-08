#include "app/grid_model.hpp"

#include <algorithm>
#include <cmath>

#include "app/line_view.hpp"
#include "app/pk_combo.hpp"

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
      return "Compare";  // L2 B10: Pio's word
  }
  return "";
}

}  // namespace

std::string action_hover_text(const ActionChip& c) {
  std::string s =
      c.label + "  " + NumberFormat::fixed(c.combos, 1) + " combos (" + NumberFormat::percent(c.freq, 2) + ")";
  if (c.freq_real) s += "  ·  real " + NumberFormat::percent(*c.freq_real, 2);
  return s;
}

bool shows_heat_map(ViewMode m) {
  return m == ViewMode::kEv || m == ViewMode::kEquity || m == ViewMode::kEqr || m == ViewMode::kRange;
}

HeatScale value_heat_scale(ViewMode mode, const std::vector<double>& values, double range_ev, double pot,
                           HeatScale::Palette palette) {
  using K = HeatScale::Kind;
  using P = HeatScale::Palette;
  // Range: the weight 0..1. With the red–green heat (the light theme's data colours) Pio's grey -> yellow
  // range scale (ux_tokens.md decision 6, wired by L2); otherwise the standard sequential map.
  if (mode == ViewMode::kRange) return {K::kSequential, 0, 1, 0, palette == P::kRedGreen ? P::kYellowRange : P::kStandard};
  if (palette == P::kRedGreen) {
    switch (mode) {
      case ViewMode::kEv:
        return {K::kSequential, 0, pot > 0 ? pot : 1, 0, P::kRedGreen};
      case ViewMode::kEquity:
        return {K::kSequential, 0, 1, 0, P::kRedGreen};
      case ViewMode::kEqr:
        return {K::kSequential, 0, 2, 1, P::kRedGreen};
      default:
        break;
    }
  }
  switch (mode) {
    case ViewMode::kEquity:
      return HeatScale::fitting(values, K::kDiverging, 0.5);
    case ViewMode::kEqr:
      return HeatScale::fitting(values, K::kDiverging, 1.0);
    case ViewMode::kEv:
      return HeatScale::fitting(values, K::kDiverging, range_ev);
    default:
      return {K::kSequential, 0, 1, 0, P::kStandard};
  }
}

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

  const bool filtered = o.filter && o.filter->active();
  const std::vector<uint8_t> mask = filtered ? o.filter->mask(node, seat) : std::vector<uint8_t>{};
  const std::vector<ClassAggregate> agg = class_grid(node, seat, nullptr, filtered ? &mask : nullptr);
  const RangeSummary sum = range_summary(node, seat, filtered ? &mask : nullptr);
  g.combos = sum.combos;
  const std::vector<Rgb> colors = o.palette.colors(actions);
  const std::vector<int> order = band_permutation(actions, o.band_order);
  const double pot = double(node.header.pot);
  std::vector<std::string> short_names;
  short_names.reserve(actions.size());
  for (const auto& act : actions) short_names.push_back(short_action(act));

  // Value modes: one scale per node (C6 §3); EV diverging around the seat's range EV (U2-6).
  const bool value_mode = shows_heat_map(o.mode);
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
    scale = value_heat_scale(o.mode, vals, sum.ev.value_or(0), pot, o.palette.heat);
  }

  if (g.actor_shown && !value_mode)
    for (const int ai : order)
      g.numbers_sample += (g.numbers_sample.empty() ? "" : "\n") + short_names[size_t(ai)] + " " +
                          NumberFormat::fixed(0.0, 2);
  g.cells.resize(kNumClasses);
  g.columns = kGridSize;
  g.bands.reserve(size_t(kNumClasses) * std::max<size_t>(1, actions.size()));
  const Rgb grey = *Rgb::from_hex("#3A3A3A");
  for (int k = 0; k < kNumClasses; ++k) {
    const ClassAggregate& a = agg[size_t(k)];
    GridCell& c = g.cells[size_t(k)];
    c.cls = k;
    c.label = class_table()[k].name;
    c.light_backdrop = class_table()[k].kind == ClassKind::kPair;
    c.combos = a.combos;
    c.state = a.blocked() ? CellState::kBlocked : a.in_range() ? CellState::kInRange : CellState::kNotInRange;
    c.filtered = !a.blocked() && a.present_combos == 0 && a.filtered_combos > 0;
    // Value views colour the whole cell (S2 U4b: the fill height would hide the heat colour of a thin class,
    // and the Range view shows the weight as its value).
    c.fill = o.fill_by_weight && !value_mode && c.state == CellState::kInRange
                 ? float(std::clamp(a.weight, 0.0, 1.0))
                 : 1.0f;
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
      // Per-action numbers (C6 §5; drawn only in cells wide enough): "Bet 18 0.52" per line, display order.
      c.numbers += (c.numbers.empty() ? "" : "\n") + short_names[size_t(ai)] + " " + NumberFormat::fixed(std::max(0.0, w), 2);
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

  // The node's actions (the action boxes, the number keys' order) are the actor's whichever seat the grid
  // shows: Pio keeps them on screen in every data view.
  const int actor = node.header.actor;
  if (actor == seat) {
    g.actions = action_chips(node, o, filtered ? &mask : nullptr);
  } else if (actor >= 0 && actor < nseats) {
    const std::vector<uint8_t> amask = filtered ? o.filter->mask(node, actor) : std::vector<uint8_t>{};
    g.actions = action_chips(node, o, filtered ? &amask : nullptr);
  }
  const auto& s = node.seats[size_t(seat)];
  // "BTN to act" when the seat id is its position (preflop spots), "OOP (BB) to act" otherwise.
  const std::string who = s.id.empty() || s.id == s.role ? s.role
                          : s.role.empty()               ? s.id
                                                         : s.role + " (" + s.id + ")";
  g.title = who + (g.actor_shown ? " to act" : "") + "   " + mode_title(o.mode) + "   " +
            NumberFormat::fixed(sum.combos, 1) + " combos";
  return g;
}

std::vector<ActionChip> action_chips(const gs::api::NodeView& node, const GridOptions& o,
                                     const std::vector<uint8_t>* mask, const std::vector<double>* weights) {
  std::vector<ActionChip> out;
  const auto& actions = node.header.actions;
  const int actor = node.header.actor;
  if (actor < 0 || actor >= int(node.seats.size()) || actions.empty() ||
      node.strategy.size() != actions.size() * size_t(kNumCombos))
    return out;
  const RangeSummary asum = range_summary(node, actor, mask, weights);
  const std::vector<Rgb> colors = o.palette.colors(actions);
  for (const int ai : band_permutation(actions, o.band_order)) {
    ActionChip chip;
    chip.action = ai;
    chip.label = sized_action_label(actions[size_t(ai)], o.format);
    chip.color = colors[size_t(ai)];
    chip.freq = ai < int(asum.action_freq.size()) ? asum.action_freq[size_t(ai)] : 0;
    chip.combos = ai < int(asum.action_combos.size()) ? asum.action_combos[size_t(ai)] : 0;
    if (ai < int(asum.action_ev.size())) chip.ev = asum.action_ev[size_t(ai)];
    // The engine's real frequency is the whole range's: left out for a part of it (a filter, a selection).
    if (!mask && !weights && ai < int(node.action_freq_real.size())) chip.freq_real = node.action_freq_real[size_t(ai)];
    out.push_back(std::move(chip));
  }
  return out;
}

}  // namespace gs::app
