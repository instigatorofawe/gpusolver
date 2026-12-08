#include "app/node_export.hpp"

#include <cstdio>

#include "app/cards.hpp"
#include "app/hand_math.hpp"
#include "app/pk_combo.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

namespace {

std::string num(double v, int decimals) {
  char b[64];
  std::snprintf(b, sizeof b, "%.*f", decimals, v);
  return b;
}

std::string csv_field(const std::string& s) {
  if (s.find_first_of(",\"\n") == std::string::npos) return s;
  std::string o = "\"";
  for (const char c : s) o += c == '"' ? std::string("\"\"") : std::string(1, c);
  return o + "\"";
}

}  // namespace

int node_csv_rows(const gs::api::NodeView& n) {
  int rows = 0;
  for (int s = 0; s < int(n.seats.size()); ++s) {
    const float* reach = hand_row(n.reach, s);
    if (!reach) continue;
    for (int c = 0; c < kNumCombos; ++c) rows += present_at(n, s, c) && reach[c] > 0;
  }
  return rows;
}

std::string node_csv(const gs::api::NodeView& n, const HandFilter* filter, const NumberFormat& f) {
  const double pot = double(n.header.pot);
  auto ev_units = [&](double chips) {
    switch (f.units) {
      case Units::kPotPercent:
        return pot > 0 ? 100.0 * chips / pot : 0.0;
      case Units::kBigBlinds:
        return f.big_blind > 0 ? chips / f.big_blind : 0.0;
      case Units::kChips:
        break;
    }
    return chips;
  };
  const char* units = f.units == Units::kPotPercent ? "% of the pot" : f.units == Units::kBigBlinds ? "bb" : "chips";
  std::string out = "# node " + (n.header.path.empty() ? std::string("-") : n.header.path) + "\n";
  out += "# strategy @ it " + std::to_string(n.iteration) + ", values @ it " + std::to_string(n.values_iteration) +
         (n.values_stale ? " (stale)" : "") + (n.values_estimated ? " (estimated)" : "") + "\n";
  out += std::string("# EV in ") + units + "; pot " + num(pot, 2) + "\n";
  if (filter && filter->active()) out += "# filter " + csv_field(filter->expression().empty() ? "suits" : filter->expression()) + "\n";
  const auto& actions = n.header.actions;
  const int na = int(actions.size());
  const bool decision = n.header.actor >= 0 && na > 0 && n.strategy.size() == size_t(na) * size_t(kNumCombos);
  const bool has_aev = decision && n.action_ev.size() == size_t(na) * size_t(kNumCombos);
  out += "seat,combo,class,reach,matchups";
  if (decision) {
    for (const auto& a : actions) out += "," + csv_field("freq " + short_action(a));
    if (has_aev)
      for (const auto& a : actions) out += "," + csv_field("ev " + short_action(a));
  }
  out += ",ev,equity,eqr,made,draw,filter\n";
  const gs::api::CategoryDefs defs = gs::api::category_defs();
  for (int s = 0; s < int(n.seats.size()); ++s) {
    const float* reach = hand_row(n.reach, s);
    if (!reach) continue;
    const std::vector<double> mw = matchup_weights(n, s);
    const float* ev = hand_row(n.ev, s);
    const float* eq = hand_row(n.equity, s);
    const float* eqr = hand_row(n.eqr, s);
    const std::vector<uint8_t> mask = filter && filter->active() ? filter->mask(n, s) : std::vector<uint8_t>{};
    const ComboFacts facts(n, s);
    const bool actor = decision && s == n.header.actor;
    for (int c = 0; c < kNumCombos; ++c) {
      if (!present_at(n, s, c) || reach[c] <= 0) continue;
      const double r = reach[c];
      std::string line = csv_field(n.seats[size_t(s)].id) + "," + combo_name(c) + "," +
                         class_table()[class_of_combo()[size_t(c)]].name + "," + num(r, 6) + "," +
                         num(r > 0 ? mw[size_t(c)] / r : 0, 4);
      if (decision) {
        for (int a = 0; a < na; ++a)
          line += "," + (actor ? num(n.strategy[size_t(a) * kNumCombos + size_t(c)], 6) : std::string());
        if (has_aev)
          for (int a = 0; a < na; ++a)
            line += "," + (actor ? num(ev_units(n.action_ev[size_t(a) * kNumCombos + size_t(c)]), 4) : std::string());
      }
      line += "," + (ev ? num(ev_units(ev[c]), 4) : std::string());
      line += "," + (eq ? num(eq[c], 6) : std::string());
      std::string eqr_text;
      if (eqr) eqr_text = num(eqr[c], 4);
      else if (!n.values_stale && ev && eq && eq[c] > 0 && pot > 0) eqr_text = num(ev[c] / (eq[c] * pot), 4);
      line += "," + eqr_text;
      std::string made, draw;
      if (facts.has_categories() && facts.made(c) != gs::api::kNoCategory) {
        for (const auto& d : defs.made)
          if (d.id == facts.made(c)) made = d.key;
        for (const auto& d : draw_rows())
          if (d.row == facts.draw(c)) draw = d.key;
      }
      line += "," + made + "," + draw + "," + (mask.empty() ? "" : mask[size_t(c)] ? "1" : "0");
      out += line + "\n";
    }
  }
  return out;
}

std::string node_table_tsv(const gs::api::NodeView& n, const GridOptions& o) {
  if (n.seats.empty()) return "";
  int seat = o.seat >= 0 ? o.seat : n.header.actor;
  if (seat < 0 || seat >= int(n.seats.size())) seat = 0;
  const auto& actions = n.header.actions;
  const bool actor = n.header.actor == seat && !actions.empty() &&
                     n.strategy.size() == actions.size() * size_t(kNumCombos);
  const bool filtered = o.filter && o.filter->active();
  const std::vector<uint8_t> mask = filtered ? o.filter->mask(n, seat) : std::vector<uint8_t>{};
  const bool real_freq = o.frequency_mode == FrequencyMode::kReal;
  const std::vector<ClassAggregate> agg = class_grid(n, seat, nullptr, filtered ? &mask : nullptr, real_freq);
  const std::vector<ActionGroup> groups =
      actor ? group_actions(actions, o.palette, o.band_order, o.size_grouping, o.format, o.bucket_edges)
            : std::vector<ActionGroup>{};
  const double pot = double(n.header.pot);

  std::string out = "hand\tcombos\tweight";
  for (const auto& grp : groups) out += "\t" + grp.short_label;
  out += "\tEV\tEq\tEQR\n";

  for (int k = 0; k < kNumClasses; ++k) {
    const ClassAggregate& a = agg[size_t(k)];
    if (!a.in_range()) continue;
    out += class_table()[size_t(k)].name;
    out += "\t" + NumberFormat::fixed(a.combos, 2);
    out += "\t" + NumberFormat::percent(a.weight, 1);
    for (const auto& grp : groups) {
      double w = 0;
      for (const int ai : grp.actions)
        if (size_t(ai) < a.mix.size()) w += std::max(0.0, a.mix[size_t(ai)]);
      out += "\t" + NumberFormat::percent(w, 1);
    }
    out += "\t" + (a.ev ? o.format.ev(*a.ev, pot) : std::string());
    out += "\t" + (a.equity ? NumberFormat::percent(*a.equity, 1) : std::string());
    out += "\t" + (a.eqr ? NumberFormat::percent(*a.eqr, 0) : std::string());
    out += "\n";
  }
  return out;
}

}  // namespace gs::app
