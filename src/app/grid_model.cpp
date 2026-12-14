#include "app/grid_model.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

#include "app/cards.hpp"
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
    case ViewMode::kStrategyReact:
      return "Strategy+React";
    case ViewMode::kEv:
      return "EV";
    case ViewMode::kEquity:
      return "Equity";
    case ViewMode::kEqr:
      return "EQR";
    case ViewMode::kRange:
      return "Range";
    case ViewMode::kCompareEv:
      return "Compare";
  }
  return "";
}

void apply_cell_fill(GridCell& c, CellFill fill_mode, double weight, bool allow_weight_fill) {
  c.fill_x = 0.0f;
  c.fill_y = 0.0f;
  c.fill_w = 1.0f;
  c.fill_h = 1.0f;
  c.fill = 1.0f;
  c.fill_alpha = 1.0f;
  if (!allow_weight_fill || c.state != CellState::kInRange) return;
  const double w = std::clamp(weight, 0.0, 1.0);
  switch (fill_mode) {
    case CellFill::kFull:
      break;
    case CellFill::kRangeHeight:
      c.fill_h = float(w);
      c.fill = c.fill_h;
      c.fill_y = 1.0f - c.fill_h;
      break;
    case CellFill::kOpacity:
      c.fill_alpha = 0.15f + 0.85f * float(w);
      break;
    case CellFill::kSquareSize: {
      const float s = float(std::sqrt(w));
      c.fill_w = s;
      c.fill_h = s;
      c.fill = s;
      c.fill_x = 0.5f * (1.0f - s);
      c.fill_y = 0.5f * (1.0f - s);
      break;
    }
    case CellFill::kBarWidth:
      c.fill_w = float(w);
      break;
  }
}

}  // namespace

std::string action_hover_text(const ActionChip& c, std::string_view hand_noun) {
  std::string s = c.label + "  " + NumberFormat::fixed(c.combos, 1) + " " + std::string(hand_noun) + " (" +
                  NumberFormat::percent(c.freq, 2) + ")";
  if (c.freq_real) s += "  ·  real " + NumberFormat::percent(*c.freq_real, 2);
  if (!c.react_note.empty()) s += "  ·  " + c.react_note;
  return s;
}

bool shows_heat_map(ViewMode m) {
  return m == ViewMode::kEv || m == ViewMode::kEquity || m == ViewMode::kEqr || m == ViewMode::kRange ||
         m == ViewMode::kCompareEv;
}

std::string signed_ev_text(const NumberFormat& format, double chips, double pot) {
  std::string s = format.ev(chips, pot);
  if (chips > 1e-9 && !s.empty() && s[0] != '+' && s[0] != '-' && s != "-") s.insert(s.begin(), '+');
  return s;
}

std::pair<int, int> resolve_compare_actions(const gs::api::NodeView& node, const GridOptions& o) {
  const int na = int(node.header.actions.size());
  if (na < 2) return {-1, -1};
  const std::vector<int> order = band_permutation(node.header.actions, o.band_order);
  const bool a_ok = o.compare_a >= 0 && o.compare_a < na;
  const bool b_ok = o.compare_b >= 0 && o.compare_b < na;
  if (a_ok && b_ok && o.compare_a != o.compare_b) return {o.compare_a, o.compare_b};

  // Rank candidate actions by frequency (ties broken by display order).
  std::vector<double> freq(size_t(na), 0.0);
  const bool dense_1326 = node.strategy.size() == size_t(na) * size_t(kNumCombos);
  if (dense_1326 && node.header.actor >= 0 && node.header.actor < int(node.seats.size())) {
    const RangeSummary sum = range_summary(node, node.header.actor);
    if (sum.action_freq.size() == size_t(na)) freq = sum.action_freq;
  } else if (node.action_freq.size() == size_t(na)) {
    freq = node.action_freq;
  } else if (node.header.action_freq.size() == size_t(na)) {
    freq = node.header.action_freq;
  }
  std::vector<int> by_freq = order;
  std::stable_sort(by_freq.begin(), by_freq.end(), [&](int i, int j) { return freq[size_t(i)] > freq[size_t(j)]; });
  int a = a_ok ? o.compare_a : by_freq[0];
  int b = b_ok && o.compare_b != a ? o.compare_b : -1;
  if (b < 0) {
    for (const int idx : by_freq) {
      if (idx != a) {
        b = idx;
        break;
      }
    }
  }
  return {a, b};
}

ViewMode double_grid_seat_mode(ViewMode mode, int seat, int actor) {
  if (shows_heat_map(mode) && mode != ViewMode::kCompareEv) return mode;
  if (actor >= 0 && seat == actor) return mode;
  return ViewMode::kRange;
}

HeatScale value_heat_scale(ViewMode mode, const std::vector<double>& values, double range_ev, double pot,
                           HeatScale::Palette palette) {
  using K = HeatScale::Kind;
  using P = HeatScale::Palette;
  if (mode == ViewMode::kRange) return {K::kSequential, 0, 1, 0, palette == P::kRedGreen ? P::kYellowRange : P::kStandard};
  if (mode == ViewMode::kCompareEv) {
    HeatScale sc =
        HeatScale::fitting(values, K::kDiverging, 0.0, palette == P::kRedGreen ? P::kRedGreen : P::kStandard);
    const double floor_r = pot > 0 ? 0.01 * pot : 1.0;
    const double r = std::max(sc.upper, floor_r);
    sc.lower = -r;
    sc.upper = r;
    return sc;
  }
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

  const bool dense_1326 = !actions.empty() && node.strategy.size() == actions.size() * size_t(kNumCombos);
  const bool filtered = dense_1326 && o.filter && o.filter->active();
  const std::vector<uint8_t> mask = filtered ? o.filter->mask(node, seat) : std::vector<uint8_t>{};
  const bool use_real_freq = o.frequency_mode == FrequencyMode::kReal;
  const std::vector<ClassAggregate> agg =
      class_grid(node, seat, nullptr, filtered ? &mask : nullptr, use_real_freq);
  const RangeSummary sum = range_summary(node, seat, filtered ? &mask : nullptr);
  g.combos = sum.combos;
  const std::vector<ActionGroup> groups =
      group_actions(actions, o.palette, o.band_order, o.size_grouping, o.format, o.bucket_edges);
  const double pot = double(node.header.pot);

  // Compare EV setup (always compares two actions of the acting seat).
  std::vector<std::optional<double>> compare_vals;
  if (o.mode == ViewMode::kCompareEv) {
    const auto [ca, cb] = resolve_compare_actions(node, o);
    g.compare_a = ca;
    g.compare_b = cb;
    if (g.actor_shown && ca >= 0 && cb >= 0)
      compare_vals = class_compare_ev(node, seat, ca, cb, filtered ? &mask : nullptr);
  }

  // Value modes: one scale per node (C6 §3); EV diverging around the seat's range EV (U2-6).
  const bool value_mode = shows_heat_map(o.mode);
  HeatScale scale;
  if (value_mode) {
    if (o.scale_override) {
      scale = *o.scale_override;
    } else {
      std::vector<double> vals;
      for (int k = 0; k < kNumClasses; ++k) {
        const auto& a = agg[size_t(k)];
        if (!a.in_range()) continue;
        if (o.mode == ViewMode::kEv && a.ev) vals.push_back(*a.ev);
        if (o.mode == ViewMode::kEquity && a.equity) vals.push_back(*a.equity);
        if (o.mode == ViewMode::kEqr && a.eqr) vals.push_back(*a.eqr);
        if (o.mode == ViewMode::kRange) vals.push_back(a.weight);
        if (o.mode == ViewMode::kCompareEv && size_t(k) < compare_vals.size() && compare_vals[size_t(k)])
          vals.push_back(*compare_vals[size_t(k)]);
      }
      scale = value_heat_scale(o.mode, vals, sum.ev.value_or(0), pot, o.palette.heat);
    }
  }

  double max_weight = 0.0;
  if (o.normalize_weights) {
    for (const auto& a : agg)
      if (a.in_range()) max_weight = std::max(max_weight, a.weight);
  }
  const CellFill fill_mode = o.effective_cell_fill();
  // Range view always fills the whole cell (weight is its value); default RangeHeight keeps value heat maps
  // full so thin classes stay legible (S2 U4b). Explicit SquareSize / BarWidth / Opacity also apply on value views.
  const bool allow_weight_fill =
      o.mode != ViewMode::kRange && (!value_mode || fill_mode != CellFill::kRangeHeight);

  if (g.actor_shown && !value_mode)
    for (const auto& grp : groups)
      g.numbers_sample +=
          (g.numbers_sample.empty() ? "" : "\n") + grp.short_label + " " + NumberFormat::fixed(0.0, 2);

  const float* reach = hand_row(node.reach, seat);
  const CardMask board = board_mask(node.header.board);
  const bool has_react =
      o.mode == ViewMode::kStrategyReact && o.react && o.react->actor == seat && !o.react->empty() && reach != nullptr;

  g.cells.resize(kNumClasses);
  g.columns = kGridSize;
  g.bands.reserve(size_t(kNumClasses) * std::max<size_t>(1, groups.size()));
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
    const double eff_w = o.normalize_weights && max_weight > 0 ? a.weight / max_weight : a.weight;
    apply_cell_fill(c, fill_mode, eff_w, allow_weight_fill);
    c.background = grey;
    c.text_color = Rgb{1, 1, 1};
    if (c.state != CellState::kInRange) continue;

    if (value_mode) {
      std::optional<double> v;
      if (o.mode == ViewMode::kEv) v = a.ev;
      if (o.mode == ViewMode::kEquity) v = a.equity;
      if (o.mode == ViewMode::kEqr) v = a.eqr;
      if (o.mode == ViewMode::kRange) v = a.weight;
      if (o.mode == ViewMode::kCompareEv && size_t(k) < compare_vals.size()) v = compare_vals[size_t(k)];
      if (v) {
        c.background = scale.color(*v);
        if (o.mode == ViewMode::kEv && a.ev_se) {
          c.ev_se = o.format.ev_se(*a.ev_se, pot);
          c.uncertain = o.format.ev_uncertain(a.ev_se);
          if (c.uncertain) c.background = c.background.mix(grey, 0.6);  // greyed: the colour is not to be trusted
        }
        c.text_color = c.background.legible_text();
        if (o.mode == ViewMode::kEv)
          c.corner = (c.uncertain ? "~" : "") + o.format.ev(*v, pot);
        else if (o.mode == ViewMode::kCompareEv)
          c.corner = signed_ev_text(o.format, *v, pot);
        else if (o.mode == ViewMode::kRange)
          c.corner = NumberFormat::fixed(a.combos, 1);
        else
          c.corner = NumberFormat::percent(*v, 0);
      } else if (o.mode == ViewMode::kEqr) {
        c.corner = "–";
      }
      continue;
    }
    // Strategy modes: bands in display order, widths = the reach-weighted (or real) mix.
    if (!g.actor_shown || a.mix.size() != actions.size()) {
      c.background = *Rgb::from_hex("#5A6B7D");  // the non-acting seat: range only
      c.text_color = c.background.legible_text();
      continue;
    }
    double x = 0, best_area = -1;
    const HandClassInfo& cinfo = class_table()[size_t(k)];
    for (const auto& grp : groups) {
      double w = 0;
      for (const int ai : grp.actions)
        if (size_t(ai) < a.mix.size()) w += std::max(0.0, a.mix[size_t(ai)]);
      c.numbers +=
          (c.numbers.empty() ? "" : "\n") + grp.short_label + " " + NumberFormat::fixed(std::max(0.0, w), 2);
      if (w < o.min_band) {
        x += w;
        continue;
      }
      const float x0 = float(x);
      const float x1 = float(std::min(1.0, x + w));

      // Strategy+React: split hero's action stripe vertically by card-removal-weighted opponent responses.
      bool emitted_react = false;
      if (has_react && grp.actions.size() == 1) {
        const int ai = grp.actions.front();
        if (size_t(ai) < o.react->branches.size() && o.react->branches[size_t(ai)].has_react) {
          const ReactBranch& br = o.react->branches[size_t(ai)];
          const size_t nr = br.reactions.size();
          std::vector<double> rsum(nr, 0.0);
          double total_mass = 0.0;
          for (int ci = 0; ci < cinfo.count; ++ci) {
            const int combo = cinfo.combos[size_t(ci)];
            if (combo_mask(combo) & board) continue;
            if (filtered && !mask[size_t(combo)]) continue;
            const double hw =
                double(reach[combo]) * double(node.strategy[size_t(ai) * size_t(kNumCombos) + size_t(combo)]);
            if (hw <= 0) continue;
            const double m = hw * br.combo_mass[size_t(combo)];
            if (m <= 0) continue;
            total_mass += m;
            for (size_t r = 0; r < nr; ++r) rsum[r] += m * double(br.combo_prob[r][size_t(combo)]);
          }
          if (total_mass > 0) {
            double y = 0.0;
            size_t before = g.bands.size();
            for (size_t r = 0; r < nr; ++r) {
              const double ry = rsum[r] / total_mass;
              if (ry < o.min_band) {
                y += std::max(0.0, ry);
                continue;
              }
              const Rgb col = br.reactions[r].color;
              if (w * ry > best_area) {
                best_area = w * ry;
                c.text_color = col.legible_text();
              }
              g.bands.push_back({k, grp.id, x0, x1, col, float(y), float(std::min(1.0, y + ry))});
              y += ry;
            }
            if (g.bands.size() > before) {
              g.bands.back().y1 = 1.0f;
              emitted_react = true;
            }
          }
        }
      }

      if (!emitted_react) {
        if (w > best_area) {
          best_area = w;
          c.text_color = grp.color.legible_text();
        }
        g.bands.push_back({k, grp.id, x0, x1, grp.color, 0.0f, 1.0f});
      }
      x += w;
    }
    if (!g.bands.empty() && g.bands.back().cell == k) {
      // Close rounding gap on the rightmost stripe(s) of this cell.
      const float right_x0 = g.bands.back().x0;
      for (size_t bi = g.bands.size(); bi-- > 0 && g.bands[bi].cell == k && g.bands[bi].x0 == right_x0;)
        g.bands[bi].x1 = 1.0f;
    }
    if (o.mode == ViewMode::kStrategyEv && a.ev) {
      if (a.ev_se) {
        c.ev_se = o.format.ev_se(*a.ev_se, pot);
        c.uncertain = o.format.ev_uncertain(a.ev_se);
      }
      c.corner = (c.uncertain ? "~" : "") + o.format.ev(*a.ev, pot);
    }
  }

  // The node's actions (the action boxes, the number keys' order) are the actor's whichever seat the grid
  // shows.
  const int actor = node.header.actor;
  if (actor == seat) {
    g.actions = action_chips(node, o, filtered ? &mask : nullptr);
  } else if (actor >= 0 && actor < nseats) {
    const std::vector<uint8_t> amask = filtered ? o.filter->mask(node, actor) : std::vector<uint8_t>{};
    g.actions = action_chips(node, o, filtered ? &amask : nullptr);
  }
  const auto& s = node.seats[size_t(seat)];
  std::string mtitle = mode_title(o.mode);
  if (o.mode == ViewMode::kCompareEv && g.compare_a >= 0 && g.compare_b >= 0 &&
      size_t(g.compare_a) < actions.size() && size_t(g.compare_b) < actions.size()) {
    mtitle += " (" + short_action(actions[size_t(g.compare_a)]) + " − " +
              short_action(actions[size_t(g.compare_b)]) + ")";
  }
  // "BTN to act" when the seat id is its position (preflop spots), "OOP (BB) to act" otherwise.
  const std::string who = s.id.empty() || s.id == s.role ? s.role
                          : s.role.empty()               ? s.id
                                                         : s.role + " (" + s.id + ")";
  g.title = who + (g.actor_shown ? " to act" : "") + "   " + mtitle + "   " +
            NumberFormat::fixed(sum.combos, 1) + " combos";
  return g;
}

std::vector<ActionChip> action_chips(const gs::api::NodeView& node, const GridOptions& o,
                                     const std::vector<uint8_t>* mask, const std::vector<double>* weights) {
  std::vector<ActionChip> out;
  const auto& actions = node.header.actions;
  const int actor = node.header.actor;
  if (actor < 0 || actor >= int(node.seats.size()) || actions.empty()) return out;
  const bool dense_1326 = node.strategy.size() == actions.size() * size_t(kNumCombos);
  const bool range_only = !dense_1326 && !weights && node.action_freq.size() == actions.size();
  if (!dense_1326 && !range_only) return out;
  const RangeSummary asum = dense_1326 ? range_summary(node, actor, mask, weights) : RangeSummary{};
  const std::vector<ActionGroup> groups =
      group_actions(actions, o.palette, o.band_order, o.size_grouping, o.format, o.bucket_edges);
  const bool engine_real = !mask && !weights && node.action_freq_real.size() == actions.size();
  const bool computed_real = dense_1326 && !engine_real && asum.action_freq_real.size() == actions.size();
  const bool use_react = dense_1326 && o.mode == ViewMode::kStrategyReact && o.react && o.react->actor == actor;

  const auto& freq_src = dense_1326 ? asum.action_freq : node.action_freq;
  const auto& combos_src = dense_1326 ? asum.action_combos : node.action_combos;
  const auto& ev_src = dense_1326 ? asum.action_ev : node.action_ev_avg;

  for (const auto& grp : groups) {
    ActionChip chip;
    chip.action = grp.id;
    chip.label = grp.label;
    chip.color = grp.color;
    chip.group_actions = grp.actions;
    double ev_num = 0, ev_den = 0;
    double real_sum = 0;
    bool has_real = engine_real || computed_real;
    for (const int ai : grp.actions) {
      if (size_t(ai) < freq_src.size()) chip.freq += freq_src[size_t(ai)];
      const double ac = size_t(ai) < combos_src.size() ? combos_src[size_t(ai)] : 0.0;
      chip.combos += ac;
      if (size_t(ai) < ev_src.size() && std::isfinite(ev_src[size_t(ai)])) {
        if (ac > 0) {
          ev_num += ac * ev_src[size_t(ai)];
          ev_den += ac;
        } else if (grp.actions.size() == 1) {
          chip.ev = ev_src[size_t(ai)];
        }
      }
      if (engine_real)
        real_sum += node.action_freq_real[size_t(ai)];
      else if (computed_real)
        real_sum += asum.action_freq_real[size_t(ai)];
    }
    if (ev_den > 0) chip.ev = ev_num / ev_den;
    if (has_real) chip.freq_real = real_sum;
    chip.show_real = o.frequency_mode == FrequencyMode::kReal && chip.freq_real.has_value();
    if (use_react && grp.actions.size() == 1) {
      const int ai = grp.actions.front();
      if (size_t(ai) < o.react->branches.size() && o.react->branches[size_t(ai)].has_react)
        chip.react_note = o.react->branches[size_t(ai)].summary;
    }
    out.push_back(std::move(chip));
  }
  return out;
}

}  // namespace gs::app
