#include "app/pk_combo.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

#include "app/cards.hpp"
#include "app/live_fields.hpp"
#include "app/pk_cards.hpp"

namespace gs::app {

std::string short_action(const gs::api::Action& a) {
  using gs::api::ActionKind;
  switch (a.kind) {
    case ActionKind::kFold:
      return "Fold";
    case ActionKind::kCheck:
      return "Check";
    case ActionKind::kCall:
      return "Call";
    case ActionKind::kBet:
      return "Bet " + std::to_string(a.street_to);
    case ActionKind::kRaise:
      return "R" + std::to_string(a.street_to);
    case ActionKind::kAllIn:
      return "AI " + std::to_string(a.street_to);
  }
  return a.label;
}

namespace {

std::vector<GridBand> mix_bands(const std::vector<double>& mix, const std::vector<int>& order,
                                const std::vector<Rgb>& colors) {
  std::vector<GridBand> out;
  double total = 0;
  for (const int a : order)
    if (size_t(a) < mix.size() && mix[size_t(a)] > 0) total += mix[size_t(a)];
  if (total <= 0) return out;
  double x = 0;
  for (const int a : order) {
    const double w = size_t(a) < mix.size() ? std::max(0.0, mix[size_t(a)]) / total : 0;
    if (w < 0.002) {
      x += w;
      continue;
    }
    out.push_back({0, a, float(x), float(std::min(1.0, x + w)), colors[size_t(a)]});
    x += w;
  }
  if (!out.empty()) out.back().x1 = 1.0f;
  return out;
}

int matrix_slot(int combo) {
  const ComboCards cc = combo_table()[size_t(combo)];
  // hi is the higher card index: the higher rank, or for a pair the higher suit.
  return (3 - card_suit(cc.hi)) * 4 + (3 - card_suit(cc.lo));
}

}  // namespace

ComboTable combo_table(const gs::api::NodeView& node, int seat, int cls, const ComboTableOptions& o) {
  ComboTable t;
  t.matrix.fill(-1);
  if (cls < 0 || cls >= kNumClasses || node.seats.empty()) {
    t.empty_text = "Hover or click a hand in the grid";
    return t;
  }
  if (seat < 0 || seat >= int(node.seats.size())) seat = 0;
  const std::vector<uint8_t> mask =
      o.filter && o.filter->active() ? o.filter->mask(node, seat) : std::vector<uint8_t>{};
  const ClassDetail d = class_detail(node, seat, cls, mask.empty() ? nullptr : &mask);
  const auto& actions = node.header.actions;
  const bool actor = node.header.actor == seat && !actions.empty();
  const std::vector<Rgb> colors = o.palette.colors(actions);
  if (actor) t.order = band_permutation(actions, o.band_order);
  const double pot = double(node.header.pot);
  const HandClassInfo& info = class_table()[size_t(cls)];

  // Fixed columns (EV, Eq, EQR show "–" until the values exist); per-action EVs only when the solver has them.
  bool has_action_ev = false;
  for (const ComboRow& r : d.rows) has_action_ev |= !r.action_ev.empty();
  has_action_ev = has_action_ev && actor;
  for (const int a : t.order) t.columns.push_back(short_action(actions[size_t(a)]));
  t.columns.push_back("EV");
  if (has_action_ev)
    for (const int a : t.order) t.columns.push_back("EV·" + short_action(actions[size_t(a)]));
  t.columns.push_back("Eq");
  t.columns.push_back("EQR");
  t.columns.push_back("Weight");
  // UA1 (unified_app.md §3.4, preflop_scope.md §5.7(b)): at a blueprint's postflop decision each combo plays its
  // card bucket's strategy; the bucket id is the last column.
  const bool has_bucket = node.bucket.size() == size_t(kNumCombos);
  if (has_bucket) t.columns.push_back("Bucket");
  auto bucket_text = [&](int combo) {
    if (!has_bucket || combo < 0) return std::string();
    const uint16_t b = node.bucket[size_t(combo)];
    return b == 0xFFFF ? std::string() : std::to_string(b);
  };

  t.title = info.name;
  const auto& s = node.seats[size_t(seat)];
  t.caption = NumberFormat::fixed(d.aggregate.combos, 2) + " combos   " + s.role +
              (s.id.empty() ? "" : " (" + s.id + ")") + (actor ? " to act" : "");

  // MC19: an EV with a standard error reads "3.2 bb ±0.05 bb", "~" in front when it is uncertain.
  auto values = [&](const std::vector<double>& strategy, const std::vector<double>& action_ev,
                    const std::optional<double>& ev, const std::optional<double>& eq,
                    const std::optional<double>& eqr, const std::string& weight, bool show,
                    const std::optional<double>& ev_se, const std::vector<double>& action_ev_se) {
    std::vector<std::string> v;
    for (const int a : t.order)
      v.push_back(show && size_t(a) < strategy.size() ? NumberFormat::percent(strategy[size_t(a)], 0) : "");
    v.push_back(show && ev ? o.format.ev_pm(*ev, ev_se, pot) : "");
    if (has_action_ev)
      for (const int a : t.order)
        v.push_back(show && size_t(a) < action_ev.size()
                        ? o.format.ev_pm(action_ev[size_t(a)],
                                         size_t(a) < action_ev_se.size() ? std::optional<double>(action_ev_se[size_t(a)])
                                                                         : std::nullopt,
                                         pot)
                        : "");
    v.push_back(show && eq ? NumberFormat::percent(*eq) : "");
    v.push_back(show && eqr ? NumberFormat::percent(*eqr, 0) : "");
    v.push_back(weight);
    return v;
  };
  auto describe = [&](const std::string& name, const std::vector<double>& strategy,
                      const std::optional<double>& ev, const std::string& status,
                      const std::optional<double>& ev_se = std::nullopt) {
    std::string s = name + ": ";
    if (!status.empty()) return s + status;
    std::string parts;
    for (const int a : t.order) {
      if (size_t(a) >= strategy.size()) continue;
      if (!parts.empty()) parts += ", ";
      parts += actions[size_t(a)].label + " " + NumberFormat::percent(strategy[size_t(a)], 0);
    }
    if (ev) {
      parts += (parts.empty() ? "" : ", ") + std::string("EV ") + o.format.ev_pm(*ev, ev_se, pot);
      if (o.format.ev_uncertain(ev_se)) parts += " (uncertain)";
    }
    return s + (parts.empty() ? "in range" : parts);
  };

  for (size_t i = 0; i < d.rows.size(); ++i) {
    const ComboRow& r = d.rows[i];
    ComboTable::Row row;
    row.combo = r.combo;
    row.source = int(i);
    row.name = combo_name(r.combo);
    row.state = r.state == ComboRow::State::kPresent ? 0 : r.state == ComboRow::State::kNotInRange ? 1 : 2;
    if (r.state == ComboRow::State::kNotInRange) row.status = r.filtered ? "filtered" : "not in range";
    if (r.state == ComboRow::State::kBoardBlocked) row.status = "blocked by " + card_face(r.blocker);
    const bool present = r.state == ComboRow::State::kPresent;
    if (present && actor) row.bands = mix_bands(r.strategy, t.order, colors);
    row.values = values(r.strategy, r.action_ev, r.ev, r.equity, r.eqr,
                        present ? NumberFormat::fixed(r.reach, 2) : "", present, r.ev_se, r.action_ev_se);
    row.description = describe(row.name, present ? r.strategy : std::vector<double>{}, present ? r.ev : std::nullopt,
                               row.status, r.ev_se);
    if (has_bucket) {
      row.values.push_back(bucket_text(r.combo));
      if (!row.values.back().empty()) row.description += ", bucket " + row.values.back();
    }
    row.has_ev = present && r.ev.has_value();
    row.ev = row.has_ev ? *r.ev : 0;
    row.weight = present ? r.reach : 0;
    t.rows.push_back(std::move(row));
  }
  const ClassAggregate& a = d.aggregate;
  t.class_row.name = "class";
  t.class_row.combo = -1;
  t.class_row.state = a.in_range() ? 0 : a.blocked() ? 2 : 1;
  if (actor && a.in_range()) t.class_row.bands = mix_bands(a.mix, t.order, colors);
  t.class_row.values =
      values(a.mix, a.action_ev, a.ev, a.equity, a.eqr, NumberFormat::fixed(a.combos, 2), a.in_range(), a.ev_se,
             a.action_ev_se);
  t.class_row.description = describe(info.name, a.in_range() ? a.mix : std::vector<double>{}, a.ev,
                                     a.in_range() ? "" : a.blocked() ? "blocked by the board" : "not in range",
                                     a.ev_se);
  if (has_bucket) t.class_row.values.push_back("");

  const char hi = rank_char(12 - std::min(info.row, info.col)), lo = rank_char(12 - std::max(info.row, info.col));
  for (int i = 0; i < 4; ++i) {
    t.matrix_rows[size_t(i)] = std::string(1, hi) + suit_symbol(3 - i);
    t.matrix_columns[size_t(i)] = std::string(1, lo) + suit_symbol(3 - i);
  }
  sort_combo_table(t, o.sort, o.descending);
  return t;
}

void sort_combo_table(ComboTable& t, ComboSort sort, bool descending) {
  auto& rows = t.rows;
  switch (sort) {
    case ComboSort::kCombo:
      std::stable_sort(rows.begin(), rows.end(), [&](const auto& a, const auto& b) {
        return descending ? a.source > b.source : a.source < b.source;
      });
      break;
    case ComboSort::kEv:
      // Rows without an EV (not in range, blocked) go last either way.
      std::stable_sort(rows.begin(), rows.end(), [&](const auto& a, const auto& b) {
        if (a.has_ev != b.has_ev) return a.has_ev;
        if (!a.has_ev) return a.source < b.source;
        return descending ? a.ev > b.ev : a.ev < b.ev;
      });
      break;
    case ComboSort::kWeight:
      std::stable_sort(rows.begin(), rows.end(), [&](const auto& a, const auto& b) {
        return descending ? a.weight > b.weight : a.weight < b.weight;
      });
      break;
  }
  t.matrix.fill(-1);
  for (size_t i = 0; i < rows.size(); ++i)
    if (rows[i].combo >= 0) t.matrix[size_t(matrix_slot(rows[i].combo))] = int(i);
}

std::optional<ComboSort> sort_for_column(const ComboTable& t, int column) {
  if (column == 0) return ComboSort::kCombo;
  if (column < 1 || size_t(column - 1) >= t.columns.size()) return std::nullopt;
  const std::string& c = t.columns[size_t(column - 1)];
  if (c == "EV") return ComboSort::kEv;
  if (c == "Weight") return ComboSort::kWeight;
  return std::nullopt;
}

std::optional<SortChoice> sort_on_click(const ComboTable& t, int column, int current_column, bool current_descending) {
  const auto s = sort_for_column(t, column);
  if (!s) return std::nullopt;
  if (column == current_column) return SortChoice{*s, !current_descending};
  return SortChoice{*s, *s != ComboSort::kCombo};
}

int column_for_sort(const ComboTable& t, ComboSort sort) {
  for (int c = 0; c <= int(t.columns.size()); ++c)
    if (sort_for_column(t, c) == sort) return c;
  return -1;
}

std::string combo_table_tsv(const ComboTable& t) {
  std::string s = "combo";
  for (const auto& c : t.columns) s += "\t" + c;
  s += "\n";
  auto line = [&](const ComboTable::Row& r) {
    s += r.name;
    for (const auto& v : r.values) s += "\t" + v;
    if (!r.status.empty()) s += "\t" + r.status;
    s += "\n";
  };
  for (const auto& r : t.rows) line(r);
  if (!t.rows.empty()) line(t.class_row);
  return s;
}

// ---- Combo tiles ---------------------------------------------------------------------------------------------

int tile_slot(int combo) {
  const ComboCards cc = combo_table()[size_t(combo)];
  const int hi = 3 - card_suit(cc.hi), lo = 3 - card_suit(cc.lo);  // 0 = ♠ … 3 = ♣ (the matrix's order)
  if (hi == lo) return hi * 4 + lo;                                    // suited: ♠♠ ♥♥ ♦♦ ♣♣
  if (card_rank(cc.hi) == card_rank(cc.lo)) return lo * 4 + hi;        // pair: by the second suit, then the first
  return hi * 3 + (lo - (lo > hi ? 1 : 0));                            // offsuit: by the high card's suit
}

TileGrid tile_grid(int count) {
  if (count <= 0) return {};
  int columns = 1;
  while (columns < kTileMaxColumns && columns * columns < count) ++columns;  // ceil(√count), capped
  return {columns, (count + columns - 1) / columns};
}

ComboTiles combo_tiles(const gs::api::NodeView& node, int seat, int cls, const ComboTileOptions& o) {
  ComboTiles t;
  if (cls < 0 || cls >= kNumClasses || node.seats.empty()) {
    t.empty_text = "Hover a hand in the grid";
    return t;
  }
  if (seat < 0 || seat >= int(node.seats.size())) seat = 0;
  const std::vector<uint8_t> mask =
      o.filter && o.filter->active() ? o.filter->mask(node, seat) : std::vector<uint8_t>{};
  const ClassDetail d = class_detail(node, seat, cls, mask.empty() ? nullptr : &mask);
  const auto& actions = node.header.actions;
  const bool actor = node.header.actor == seat && !actions.empty();
  const std::vector<ActionGroup> groups =
      actor ? group_actions(actions, o.palette, o.band_order, o.size_grouping, o.format, o.bucket_edges)
            : std::vector<ActionGroup>{};
  const double pot = double(node.header.pot);
  const bool value_view = shows_heat_map(o.mode);
  int ca = -1, cb = -1;
  if (o.mode == ViewMode::kCompareEv && actor) {
    GridOptions go;
    go.band_order = o.band_order;
    go.compare_a = o.compare_a;
    go.compare_b = o.compare_b;
    std::tie(ca, cb) = resolve_compare_actions(node, go);
  }
  const bool has_react = o.mode == ViewMode::kStrategyReact && actor && o.react && o.react->actor == seat;
  t.title = class_table()[size_t(cls)].name;

  std::vector<const ComboRow*> rows;
  for (const ComboRow& r : d.rows) rows.push_back(&r);
  std::stable_sort(rows.begin(), rows.end(), [](const ComboRow* a, const ComboRow* b) {
    return tile_slot(a->combo) < tile_slot(b->combo);
  });
  t.grid = tile_grid(int(rows.size()));

  for (const ComboRow* rp : rows) {
    const ComboRow& r = *rp;
    ComboTile tile;
    tile.combo = r.combo;
    const ComboCards cc = combo_table()[size_t(r.combo)];
    tile.cards = {int(cc.hi), int(cc.lo)};
    tile.state = r.state == ComboRow::State::kPresent ? 0 : r.state == ComboRow::State::kNotInRange ? 1 : 2;
    if (r.state == ComboRow::State::kNotInRange) tile.status = r.filtered ? "filtered" : "not in range";
    if (r.state == ComboRow::State::kBoardBlocked) tile.status = "blocked by " + card_face(r.blocker);
    std::string name;
    for (const int c : tile.cards) name += card_face(c);
    if (tile.state != 0) {
      tile.description = name + ": " + tile.status;
      t.tiles.push_back(std::move(tile));
      continue;
    }
    std::optional<double> value;
    if (o.mode == ViewMode::kEv) value = r.ev;
    if (o.mode == ViewMode::kEquity) value = r.equity;
    if (o.mode == ViewMode::kEqr) value = r.eqr;
    if (o.mode == ViewMode::kRange) value = r.reach;
    if (o.mode == ViewMode::kCompareEv && ca >= 0 && cb >= 0 && size_t(ca) < r.action_ev.size() &&
        size_t(cb) < r.action_ev.size()) {
      value = r.action_ev[size_t(ca)] - r.action_ev[size_t(cb)];
    }
    if (value_view) {
      if (value && std::isfinite(*value)) {
        tile.heat = true;
        tile.fill = o.scale.color(*value);
        // MC19: an uncertain EV's colour is greyed, as in the grid.
        if (o.mode == ViewMode::kEv && o.format.ev_uncertain(r.ev_se))
          tile.fill = tile.fill.mix(*Rgb::from_hex("#3A3A3A"), 0.6);
      }
    } else if (actor) {
      double total = 0;
      for (const auto& grp : groups)
        for (const int a : grp.actions)
          if (size_t(a) < r.strategy.size() && r.strategy[size_t(a)] > 0) total += r.strategy[size_t(a)];
      if (total > 0) {
        double x = 0;
        for (const auto& grp : groups) {
          double w = 0;
          for (const int a : grp.actions)
            if (size_t(a) < r.strategy.size()) w += std::max(0.0, r.strategy[size_t(a)]);
          w /= total;
          if (w < 0.002) {
            x += w;
            continue;
          }
          tile.bands.push_back({0, grp.id, float(x), float(std::min(1.0, x + w)), grp.color});
          x += w;
        }
        if (!tile.bands.empty()) tile.bands.back().x1 = 1.0f;
      }
    }
    // Numbers: strategy views list the mix (Strategy+EV adds each action's EV; Strategy+React adds opponent
    // reaction summary); value views list their value.
    if (!value_view && actor) {
      for (const auto& grp : groups) {
        double p = 0;
        for (const int a : grp.actions)
          if (size_t(a) < r.strategy.size()) p += std::max(0.0, r.strategy[size_t(a)]);
        std::string sh = grp.short_label;
        if (grp.actions.size() == 1 && !actions[size_t(grp.actions.front())].token.empty())
          sh = actions[size_t(grp.actions.front())].token;
        TileLine line{grp.short_label, NumberFormat::percent(p, 0), true, grp.color, std::move(sh),
                      live::widest_like(NumberFormat::percent(p, 0), false)};
        if (o.mode == ViewMode::kStrategyEv && grp.actions.size() == 1 &&
            size_t(grp.actions.front()) < r.action_ev.size()) {
          const size_t ai = size_t(grp.actions.front());
          // A tile line has no room for the error: an uncertain EV only gets its "~" (the table has the ±).
          const bool has_se = ai < r.action_ev_se.size();
          const bool unsure = has_se && o.format.ev_uncertain(std::optional<double>(r.action_ev_se[ai]));
          const std::string ev = o.format.ev(r.action_ev[ai], pot);
          line.value += "  " + std::string(unsure ? "~" : "") + ev;
          // The "~" comes and goes with the error while a sampled solve runs: its place is kept.
          line.value_template += "  " + std::string(has_se ? "~" : "") + live::widest_like(ev, true);
        } else if (has_react && grp.actions.size() == 1) {
          const int ai = grp.actions.front();
          if (size_t(ai) < o.react->branches.size() && o.react->branches[size_t(ai)].has_react) {
            const ReactBranch& br = o.react->branches[size_t(ai)];
            std::string rs, rs_template;
            for (size_t ri = 0; ri < br.reactions.size(); ++ri) {
              const double rp_val = br.combo_prob[ri][size_t(r.combo)];
              // The template counts every reaction: one that crosses 0.5% while a solve runs keeps the form.
              rs_template += (ri ? "/" : "") + br.reactions[ri].short_label + " " +
                             live::widest_like(NumberFormat::percent(rp_val, 0), false);
              if (rp_val < 0.005) continue;
              if (!rs.empty()) rs += "/";
              rs += br.reactions[ri].short_label + " " + NumberFormat::percent(rp_val, 0);
            }
            if (!rs.empty()) line.value += "  (" + rs + ")";
            if (!rs_template.empty()) line.value_template += "  (" + rs_template + ")";
          }
        }
        tile.lines.push_back(std::move(line));
      }
    }
    // A value line; `can_be_negative`: its template keeps a sign place (EVs), not for frequencies and weights.
    const auto value_line = [&](std::string label, std::string value, std::string short_label, bool can_be_negative) {
      std::string t = live::widest_like(value, can_be_negative);
      tile.lines.push_back({std::move(label), std::move(value), false, {}, std::move(short_label), std::move(t)});
    };
    if (o.mode == ViewMode::kStrategyEv || o.mode == ViewMode::kEv || (!actor && !value_view))
      if (r.ev) {
        value_line("EV", o.format.ev_pm(*r.ev, r.ev_se, pot), "EV", true);
        // ev_pm: "~" before the EV only while its error is large; its place is kept (the error is positive).
        if (r.ev_se)
          tile.lines.back().value_template = "~" + live::widest_like(o.format.ev(*r.ev, pot), true) + " " +
                                             live::widest_like(o.format.ev_se(*r.ev_se, pot), false);
      }
    if (o.mode == ViewMode::kEquity || o.mode == ViewMode::kEv || (!actor && !value_view))
      if (r.equity) value_line("Eq", NumberFormat::percent(*r.equity), "Eq", false);
    if (o.mode == ViewMode::kEqr) {
      if (r.eqr)
        value_line("EQR", NumberFormat::percent(*r.eqr, 0), "EQR", true);  // a losing hand's EV makes it negative
      else
        value_line("EQR", "–", "EQR", false);
    }
    if (o.mode == ViewMode::kCompareEv && value && std::isfinite(*value)) {
      value_line("ΔEV", signed_ev_text(o.format, *value, pot), "ΔEV", true);
      if (ca >= 0 && size_t(ca) < r.action_ev.size())
        value_line(short_action(actions[size_t(ca)]), o.format.ev(r.action_ev[size_t(ca)], pot), "A", true);
      if (cb >= 0 && size_t(cb) < r.action_ev.size())
        value_line(short_action(actions[size_t(cb)]), o.format.ev(r.action_ev[size_t(cb)], pot), "B", true);
    }
    if (o.mode == ViewMode::kRange) value_line("Weight", NumberFormat::fixed(r.reach, 2), "W", false);
    // UA1 (unified_app.md §3.4): a blueprint's postflop decision plays per card bucket; the tile names it.
    if (node.bucket.size() == size_t(kNumCombos) && r.state == ComboRow::State::kPresent &&
        node.bucket[size_t(r.combo)] != 0xFFFF)
      value_line("Bucket", std::to_string(node.bucket[size_t(r.combo)]), "Bk", false);
    tile.description = name;
    for (size_t k = 0; k < tile.lines.size(); ++k)
      tile.description += (k ? ", " : ": ") + tile.lines[k].label + " " + tile.lines[k].value;
    t.tiles.push_back(std::move(tile));
  }
  return t;
}

}  // namespace gs::app
