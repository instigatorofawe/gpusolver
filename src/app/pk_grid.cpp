#include "app/pk_grid.hpp"

#include <algorithm>
#include <cmath>

#include "app/cards.hpp"
#include "app/hand_math.hpp"

namespace gs::app {

int grid_step(int cls, int drow, int dcol) {
  if (cls < 0 || cls >= kNumClasses) return 0;
  const int r = std::clamp(cls / kGridSize + drow, 0, kGridSize - 1);
  const int c = std::clamp(cls % kGridSize + dcol, 0, kGridSize - 1);
  return class_at(r, c);
}

// ---- GridInteraction ----------------------------------------------------------------------------------------

int GridInteraction::detail_class() const {
  if (hovered >= 0) return hovered;
  if (focused >= 0) return focused;
  return pinned;
}

bool GridInteraction::hover(int cls) {
  if (frozen) return false;
  if (cls < -1 || cls >= kNumClasses) cls = -1;
  if (cls == hovered) return false;
  hovered = cls;
  return true;
}

void GridInteraction::click(int cls, bool additive) {
  if (cls < 0 || cls >= kNumClasses) return;
  if (additive) {
    auto it = std::lower_bound(selection.begin(), selection.end(), cls);
    if (it != selection.end() && *it == cls)
      selection.erase(it);
    else
      selection.insert(it, cls);
    return;
  }
  pinned = pinned == cls ? -1 : cls;
  focused = pinned;
  selection.clear();
}

void GridInteraction::activate(int cls) {
  if (cls < 0 || cls >= kNumClasses) return;
  pinned = cls;
  focused = cls;
}

int GridInteraction::move_focus(int drow, int dcol) {
  const int from = focused >= 0 ? focused : pinned;
  focused = from < 0 ? 0 : grid_step(from, drow, dcol);
  return focused;
}

bool GridInteraction::clear() {
  if (pinned >= 0 || focused >= 0) {
    pinned = -1;
    focused = -1;
    return true;
  }
  if (!selection.empty()) {
    selection.clear();
    return true;
  }
  return false;
}

bool GridInteraction::is_selected(int cls) const {
  return std::binary_search(selection.begin(), selection.end(), cls);
}

// ---- Action filter ----------------------------------------------------------------------------------------

ActionFilter toggled(const ActionFilter& filter, int action, bool additive) {
  ActionFilter f = filter;
  std::sort(f.begin(), f.end());
  f.erase(std::unique(f.begin(), f.end()), f.end());
  auto it = std::lower_bound(f.begin(), f.end(), action);
  const bool present = it != f.end() && *it == action;
  if (additive) {
    if (present)
      f.erase(it);
    else
      f.insert(it, action);
    return f;
  }
  if (present && f.size() == 1) return {};
  return {action};
}

FilterView filter_view(const GridModel& g, const ActionFilter& filter, double min_share) {
  FilterView v;
  v.active = !filter.empty();
  auto in_filter = [&](int a) { return std::find(filter.begin(), filter.end(), a) != filter.end(); };
  v.band_dimmed.assign(g.bands.size(), 0);
  v.chip_state.assign(g.actions.size(), 0);
  if (!g.cells.empty()) v.cell_dimmed.assign(g.cells.size(), 0);
  if (!v.active) return v;
  for (size_t i = 0; i < g.actions.size(); ++i) v.chip_state[i] = in_filter(g.actions[i].action) ? 1 : 2;
  if (g.cells.empty()) return v;
  std::vector<double> share(g.cells.size(), 0.0);
  std::vector<uint8_t> has_bands(g.cells.size(), 0);
  for (size_t i = 0; i < g.bands.size(); ++i) {
    const GridBand& b = g.bands[i];
    if (b.cell < 0 || size_t(b.cell) >= g.cells.size()) continue;
    has_bands[size_t(b.cell)] = 1;
    if (in_filter(b.action))
      share[size_t(b.cell)] += double(b.x1 - b.x0);
    else
      v.band_dimmed[i] = 1;
  }
  // Only cells that show a strategy are filtered; value modes, empty and blocked cells stay as they are.
  for (size_t k = 0; k < g.cells.size(); ++k)
    v.cell_dimmed[k] = has_bands[k] && share[k] < min_share ? 1 : 0;
  return v;
}

// ---- Accessibility ----------------------------------------------------------------------------------------

std::vector<std::string> cell_descriptions(const GridModel& g) {
  std::vector<std::string> out;
  if (g.cells.empty()) return out;
  out.resize(g.cells.size());
  std::vector<std::string> parts(g.cells.size());
  for (const GridBand& b : g.bands) {
    if (b.cell < 0 || size_t(b.cell) >= g.cells.size()) continue;
    std::string name = "action " + std::to_string(b.action + 1);
    for (const ActionChip& c : g.actions)
      if (c.action == b.action) name = c.label;
    std::string& p = parts[size_t(b.cell)];
    if (!p.empty()) p += ", ";
    p += name + " " + NumberFormat::percent(double(b.x1 - b.x0));
  }
  for (size_t k = 0; k < g.cells.size(); ++k) {
    const GridCell& c = g.cells[k];
    std::string s = c.label + ": ";
    switch (c.state) {
      case CellState::kBlocked:
        s += "blocked by the board";
        break;
      case CellState::kNotInRange:
        s += "not in range";
        break;
      case CellState::kInRange: {
        if (!parts[k].empty()) s += parts[k] + ", ";
        if (!c.corner.empty()) s += "value " + c.corner + ", ";
        s += NumberFormat::fixed(c.combos, 1) + " combos";
        break;
      }
    }
    out[k] = std::move(s);
  }
  return out;
}

// ---- Heat legend ------------------------------------------------------------------------------------------

HeatScale value_scale(const gs::api::NodeView& node, const GridOptions& o) {
  if (o.mode == ViewMode::kRange || node.seats.empty())
    return {HeatScale::Kind::kSequential, 0, 1, 0, HeatScale::Palette::kStandard};
  int seat = o.seat >= 0 ? o.seat : node.header.actor;
  if (seat < 0 || seat >= int(node.seats.size())) seat = 0;
  std::vector<double> vals;
  for (const ClassAggregate& a : class_grid(node, seat)) {
    if (!a.in_range()) continue;
    if (o.mode == ViewMode::kEv && a.ev) vals.push_back(*a.ev);
    if (o.mode == ViewMode::kEquity && a.equity) vals.push_back(*a.equity);
    if (o.mode == ViewMode::kEqr && a.eqr) vals.push_back(*a.eqr);
  }
  switch (o.mode) {
    case ViewMode::kEquity:
      return HeatScale::fitting(vals, HeatScale::Kind::kDiverging, 0.5);
    case ViewMode::kEqr:
      return HeatScale::fitting(vals, HeatScale::Kind::kDiverging, 1.0);
    case ViewMode::kEv:
      return HeatScale::fitting(vals, HeatScale::Kind::kDiverging, range_summary(node, seat).ev.value_or(0));
    default:
      return {HeatScale::Kind::kSequential, 0, 1, 0, HeatScale::Palette::kStandard};
  }
}

HeatLegend heat_legend(const HeatScale& scale, ViewMode mode, const NumberFormat& format, double pot) {
  HeatLegend l;
  for (int i = 0; i < kLegendStops; ++i) l.stops.push_back(scale.color_at(double(i) / (kLegendStops - 1)));
  auto label = [&](double v) {
    switch (mode) {
      case ViewMode::kEquity:
      case ViewMode::kEqr:
        return NumberFormat::percent(v, 0);
      case ViewMode::kRange:
        return NumberFormat::fraction(v);
      default:
        return format.ev(v, pot);
    }
  };
  l.low = label(scale.lower);
  l.high = label(scale.upper);
  if (scale.kind == HeatScale::Kind::kDiverging) l.mid = label(scale.centre);
  l.description = "Scale from " + l.low + " to " + l.high + (l.mid.empty() ? "" : ", centre " + l.mid);
  return l;
}

}  // namespace gs::app
