#include "app/compare_nodes.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "app/cards.hpp"
#include "app/hand_math.hpp"
#include "app/live_seats.hpp"
#include "app/line_view.hpp"
#include "app/pk_combo.hpp"

namespace gs::app {

namespace {

std::string full_seat(const gs::api::SeatVec& seats, int s) {
  if (s >= 0 && size_t(s) < seats.size()) {
    const auto& x = seats[size_t(s)];
    if (!x.role.empty() && !x.id.empty() && x.role != x.id) return x.role + " (" + x.id + ")";
    if (!x.role.empty()) return x.role;
    if (!x.id.empty()) return x.id;
  }
  return "Seat " + std::to_string(s);
}

std::string signed_ev(double d, double pot, const NumberFormat& f) {
  const std::string v = f.ev(std::abs(d), pot);
  if (d > 1e-4) return "+" + v;
  if (d < -1e-4) return "-" + v;
  return v;
}

std::string signed_pct(double d) {
  const std::string v = NumberFormat::fixed(std::abs(d) * 100.0, 1) + "%";
  if (d > 1e-4) return "+" + v;
  if (d < -1e-4) return "-" + v;
  return "0.0%";
}

std::string combo_strat_summary(const gs::api::NodeView& n, int combo, const std::vector<int>& order,
                                const NumberFormat& f) {
  const int k = int(n.header.actions.size());
  if (k <= 0 || n.strategy.size() < size_t(k) * size_t(kNumCombos)) return "–";
  std::string out;
  for (int a : order) {
    const double p = double(n.strategy[size_t(a) * size_t(kNumCombos) + size_t(combo)]);
    if (p < 0.005) continue;
    if (!out.empty()) out += " · ";
    out += short_action(n.header.actions[size_t(a)]) + " " + NumberFormat::percent(p, 0);
  }
  return out.empty() ? "–" : out;
}

}  // namespace

void CompareNodesModel::set_nodes(const gs::api::NodeView& before, const gs::api::NodeView& after,
                                  std::string before_label, std::string after_label) {
  // UA1 (unified_app.md §3.2): at a postflop node of an N-seat solution both nodes are compared in their two-seat
  // form, [OOP, IP], so one seat index means the same live seat on both sides.
  before_raw_ = before;
  map_pair(after);
  before_label_ = std::move(before_label);
  after_label_ = std::move(after_label);
  valid_ = !before_.header.path.empty() && !after_.header.path.empty();
  seat_ = -1;
}

void CompareNodesModel::update_after(const gs::api::NodeView& after, std::string after_label) {
  // UA4 review fix: when the after node moves the pair between the two-seat form [OOP, IP] and the solution's seat
  // numbers, the chosen seat is carried over as the same solution seat (the actor when it has no row in the new
  // form), so the comparison never silently shows another player.
  const bool was_mapped = before_mapped_;
  const int solution_seat = seat_ < 0                ? -1
                            : !was_mapped            ? seat_
                            : size_t(seat_) < before_.seats.size() ? int(before_.seats[size_t(seat_)].index)
                                                                   : -1;
  map_pair(after);
  if (seat_ >= 0 && was_mapped != before_mapped_)
    seat_ = solution_seat < 0 ? -1 : before_mapped_ ? live_row(before_raw_, solution_seat) : solution_seat;
  after_label_ = std::move(after_label);
  valid_ = !before_.header.path.empty() && !after_.header.path.empty();
}

void CompareNodesModel::map_pair(const gs::api::NodeView& after) {
  // UA4 (gui_contracts.md §4.21): a node in a three-way pot keeps the solution's seat numbers (the pot's three seats
  // are compared seat by seat), so when either side is one, neither is mapped to [OOP, IP].
  const bool map = !three_way_pot(before_raw_) && !three_way_pot(after);
  before_mapped_ = map && has_live_pair(before_raw_);
  before_ = map ? two_seat_view(before_raw_) : before_raw_;
  after_ = map ? two_seat_view(after) : after;
}

void CompareNodesModel::set_appearance(const ActionPalette& palette, BandOrder band_order, const NumberFormat& format) {
  palette_ = palette;
  band_order_ = band_order;
  format_ = format;
}

int CompareNodesModel::resolved_seat() const {
  if (seat_ >= 0 && size_t(seat_) < before_.seats.size()) return seat_;
  if (before_.header.actor >= 0) return before_.header.actor;
  return 0;
}

std::string CompareNodesModel::heading() const {
  if (!valid_) return "Compare Nodes";
  return "Compare: " + before_.header.path + " (" + full_seat(before_.seats, resolved_seat()) + ")";
}

std::vector<std::string> CompareNodesModel::seat_labels() const {
  std::vector<std::string> out;
  for (size_t i = 0; i < before_.seats.size(); ++i) out.push_back(full_seat(before_.seats, int(i)));
  return out;
}

GridModel CompareNodesModel::before_grid() const {
  if (!valid_) return {};
  GridOptions opt;
  opt.mode = mode_ == CompareMode::kEv ? ViewMode::kEv : ViewMode::kStrategy;
  opt.seat = resolved_seat();
  opt.band_order = band_order_;
  opt.palette = palette_;
  opt.format = format_;
  if (mode_ == CompareMode::kEv) opt.scale_override = diff_scale();
  return build_grid(before_, opt);
}

GridModel CompareNodesModel::after_grid() const {
  if (!valid_) return {};
  GridOptions opt;
  opt.mode = mode_ == CompareMode::kEv ? ViewMode::kEv : ViewMode::kStrategy;
  opt.seat = resolved_seat();
  opt.band_order = band_order_;
  opt.palette = palette_;
  opt.format = format_;
  if (mode_ == CompareMode::kEv) opt.scale_override = diff_scale();
  return build_grid(after_, opt);
}

HeatScale CompareNodesModel::diff_scale() const {
  HeatScale sc;
  sc.palette = palette_.heat;
  if (!valid_) return sc;
  const int s = resolved_seat();
  if (mode_ == CompareMode::kEv) {
    const auto b_cls = class_grid(before_, s);
    const auto a_cls = class_grid(after_, s);
    std::vector<double> vals;
    vals.reserve(size_t(kNumClasses) * 2);
    for (int cl = 0; cl < kNumClasses; ++cl) {
      if (b_cls[size_t(cl)].combos > 0 && b_cls[size_t(cl)].ev) vals.push_back(*b_cls[size_t(cl)].ev);
      if (a_cls[size_t(cl)].combos > 0 && a_cls[size_t(cl)].ev) vals.push_back(*a_cls[size_t(cl)].ev);
    }
    const double pot = double(before_.header.pot);
    const double range_ev =
        size_t(s) < before_.seat_ev.size()   ? before_.seat_ev[size_t(s)]
        : size_t(s) < after_.seat_ev.size()  ? after_.seat_ev[size_t(s)]
                                             : pot * 0.5;
    return value_heat_scale(ViewMode::kEv, vals, range_ev, pot, palette_.heat);
  }
  if (mode_ == CompareMode::kEvDiff) {
    const auto b_cls = class_grid(before_, s);
    const auto a_cls = class_grid(after_, s);
    double max_abs = 0;
    for (int cl = 0; cl < kNumClasses; ++cl) {
      if (b_cls[size_t(cl)].combos <= 0 && a_cls[size_t(cl)].combos <= 0) continue;
      if (b_cls[size_t(cl)].ev && a_cls[size_t(cl)].ev)
        max_abs = std::max(max_abs, std::abs(*a_cls[size_t(cl)].ev - *b_cls[size_t(cl)].ev));
    }
    if (max_abs < 1e-4) max_abs = std::max(1.0, double(before_.header.pot) * 0.05);
    sc.kind = HeatScale::Kind::kDiverging;
    sc.lower = -max_abs;
    sc.centre = 0.0;
    sc.upper = max_abs;
    return sc;
  }
  sc.kind = HeatScale::Kind::kSequential;
  sc.lower = 0.0;
  sc.centre = 0.5;
  sc.upper = 1.0;
  return sc;
}

GridModel CompareNodesModel::diff_grid() const {
  if (!valid_) return {};
  const int s = resolved_seat();
  const auto b_cls = class_grid(before_, s);
  const auto a_cls = class_grid(after_, s);
  const HeatScale sc = diff_scale();
  const double pot = double(before_.header.pot);
  const auto& ctab = class_table();

  GridModel g;
  g.columns = kGridSize;
  g.seat = s;
  g.actor_shown = s == before_.header.actor;
  g.iteration = after_.iteration;
  g.title = mode_ == CompareMode::kEvDiff ? "EV Difference (After - Before)" : "Max Strategy Shift";
  g.cells.resize(kNumClasses);

  for (int cl = 0; cl < kNumClasses; ++cl) {
    GridCell& cell = g.cells[size_t(cl)];
    cell.cls = cl;
    cell.label = ctab[size_t(cl)].name;
    cell.light_backdrop = (cl / kGridSize) == (cl % kGridSize);
    cell.combos = a_cls[size_t(cl)].combos;
    if (b_cls[size_t(cl)].live_combos == 0) {
      cell.state = CellState::kBlocked;
      cell.text_color = {0, 0, 0};
      continue;
    }
    if (b_cls[size_t(cl)].combos <= 0 && a_cls[size_t(cl)].combos <= 0) {
      cell.state = CellState::kNotInRange;
      cell.text_color = {0, 0, 0};
      continue;
    }
    cell.state = CellState::kInRange;
    cell.fill = 1.0f;
    if (mode_ == CompareMode::kEvDiff) {
      if (b_cls[size_t(cl)].ev && a_cls[size_t(cl)].ev) {
        const double d = *a_cls[size_t(cl)].ev - *b_cls[size_t(cl)].ev;
        cell.background = sc.color(d);
        cell.text_color = cell.background.legible_text();
        cell.corner = signed_ev(d, pot, format_);
      } else {
        cell.background = {140, 140, 140};
        cell.text_color = {0, 0, 0};
        cell.corner = "–";
      }
    } else {
      double shift = 0;
      const size_t k = std::min(b_cls[size_t(cl)].mix.size(), a_cls[size_t(cl)].mix.size());
      for (size_t a = 0; a < k; ++a)
        shift = std::max(shift, std::abs(a_cls[size_t(cl)].mix[a] - b_cls[size_t(cl)].mix[a]));
      cell.background = sc.color(shift);
      cell.text_color = cell.background.legible_text();
      cell.corner = NumberFormat::percent(shift, 0);
    }
  }
  return g;
}

std::vector<CompareSeatDelta> CompareNodesModel::seat_deltas() const {
  std::vector<CompareSeatDelta> out;
  if (!valid_) return out;
  const double pot = double(before_.header.pot);
  for (size_t s = 0; s < before_.seats.size(); ++s) {
    CompareSeatDelta d;
    d.name = full_seat(before_.seats, int(s));
    const bool has_b = s < before_.seat_ev.size();
    const bool has_a = s < after_.seat_ev.size();
    d.before_ev = has_b ? format_.ev(before_.seat_ev[s], pot) : "–";
    d.after_ev = has_a ? format_.ev(after_.seat_ev[s], pot) : "–";
    if (has_b && has_a) {
      const double diff = after_.seat_ev[s] - before_.seat_ev[s];
      d.delta_ev = signed_ev(diff, pot, format_);
      d.positive = diff > 1e-4;
      d.negative = diff < -1e-4;
    } else {
      d.delta_ev = "–";
    }
    d.before_eq = s < before_.seat_equity.size() ? NumberFormat::percent(before_.seat_equity[s]) : "–";
    d.after_eq = s < after_.seat_equity.size() ? NumberFormat::percent(after_.seat_equity[s]) : "–";
    out.push_back(std::move(d));
  }
  return out;
}

std::vector<CompareActionDelta> CompareNodesModel::action_deltas() const {
  std::vector<CompareActionDelta> out;
  if (!valid_) return out;
  const auto& acts = before_.header.actions;
  if (acts.empty()) return out;
  const auto colors = palette_.colors(acts);
  const auto inks = palette_.label_inks(acts);
  const auto order = band_permutation(acts, band_order_);
  for (int a : order) {
    CompareActionDelta d;
    d.label = sized_action_label(acts[size_t(a)], format_);
    d.color = size_t(a) < colors.size() ? colors[size_t(a)] : Rgb{};
    d.ink = size_t(a) < inks.size() ? inks[size_t(a)] : Rgb{};
    d.before_freq = size_t(a) < before_.action_freq.size() ? before_.action_freq[size_t(a)] : 0.0;
    d.after_freq = size_t(a) < after_.action_freq.size() ? after_.action_freq[size_t(a)] : 0.0;
    d.before_pct = NumberFormat::percent(d.before_freq);
    d.after_pct = NumberFormat::percent(d.after_freq);
    d.delta_pct = signed_pct(d.after_freq - d.before_freq);
    out.push_back(std::move(d));
  }
  return out;
}

std::vector<CompareComboDelta> CompareNodesModel::combo_deltas(int cls) const {
  std::vector<CompareComboDelta> out;
  if (!valid_ || cls < 0 || cls >= kNumClasses) return out;
  const int s = resolved_seat();
  const double pot = double(before_.header.pot);
  const auto order = band_permutation(before_.header.actions, band_order_);
  const size_t base = size_t(s) * size_t(kNumCombos);
  const bool has_b_ev = before_.ev.size() >= base + size_t(kNumCombos);
  const bool has_a_ev = after_.ev.size() >= base + size_t(kNumCombos);

  const auto& coc = class_of_combo();
  std::vector<int> combos;
  for (int c = 0; c < kNumCombos; ++c)
    if (coc[size_t(c)] == cls) combos.push_back(c);
  std::sort(combos.begin(), combos.end(), [](int a, int b) { return tile_slot(a) < tile_slot(b); });

  for (int c : combos) {
    const bool in_b = base + size_t(c) < before_.reach.size() && before_.reach[base + size_t(c)] > 0.0f &&
                      (base + size_t(c) >= before_.present.size() || before_.present[base + size_t(c)]);
    const bool in_a = base + size_t(c) < after_.reach.size() && after_.reach[base + size_t(c)] > 0.0f &&
                      (base + size_t(c) >= after_.present.size() || after_.present[base + size_t(c)]);
    if (!in_b && !in_a) continue;
    CompareComboDelta row;
    row.combo = combo_name(c);
    row.before_str = combo_strat_summary(before_, c, order, format_);
    row.after_str = combo_strat_summary(after_, c, order, format_);
    if (has_b_ev && has_a_ev) {
      const double bv = double(before_.ev[base + size_t(c)]);
      const double av = double(after_.ev[base + size_t(c)]);
      row.has_ev = true;
      row.before_ev = format_.ev(bv, pot);
      row.after_ev = format_.ev(av, pot);
      row.delta_val = av - bv;
      row.delta_ev = signed_ev(row.delta_val, pot, format_);
    } else {
      row.before_ev = "–";
      row.after_ev = "–";
      row.delta_ev = "–";
    }
    out.push_back(std::move(row));
  }
  return out;
}

}  // namespace gs::app
