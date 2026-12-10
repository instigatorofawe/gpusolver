// MC19 (gui_contracts.md §4.17): EV standard errors in the app: the "±" text, aggregates' errors, and the
// greyed / "~"-marked uncertain EVs in the grid, the combo table, the tiles and the line view.
#include <cmath>
#include <limits>

#include "app/cards.hpp"
#include "app/format.hpp"
#include "app/grid_model.hpp"
#include "app/hand_math.hpp"
#include "app/line_view.hpp"
#include "app/node_path.hpp"
#include "app/pk_combo.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

namespace {
// The root fixture with errors on the actor's values: `base` chips everywhere, `big` on the combos of `cls`
// (and an infinite one on one of its action values).
api::NodeView with_errors(float base, float big, int cls) {
  api::NodeView n = test::load_nav("nav_root").node;
  const int seats = int(n.ev.size()) / kNumCombos;
  n.ev_se.assign(n.ev.size(), base);
  n.action_ev_se.assign(n.action_ev.size(), base);
  const HandClassInfo& info = class_table()[size_t(cls)];
  const int actor = n.header.actor;
  for (int i = 0; i < info.count; ++i) {
    const int c = info.combos[i];
    if (actor < seats) n.ev_se[size_t(actor) * kNumCombos + size_t(c)] = big;
    for (size_t a = 0; a < n.header.actions.size(); ++a) n.action_ev_se[a * kNumCombos + size_t(c)] = big;
  }
  return n;
}
// The k-th class (grid order) in the actor's range at the root fixture, with values.
int in_range_class(int k) {
  const api::NodeView n = test::load_nav("nav_root").node;
  for (const ClassAggregate& a : class_grid(n, n.header.actor))
    if (a.in_range() && a.ev && k-- == 0) return a.cls;
  return 0;
}
}  // namespace

TEST(app_ev_se_format) {
  NumberFormat f;  // chips, 2 chips per bb: uncertain above 0.4 chips
  CHECK(f.ev_se(0.05, 55) == "±0.05");
  CHECK(f.ev_se(std::numeric_limits<double>::infinity(), 55) == "±?");
  CHECK(f.ev_pm(24.6, std::nullopt, 55) == "24.60");
  CHECK(f.ev_pm(24.6, 0.05, 55) == "24.60 ±0.05");
  CHECK(f.ev_pm(24.6, 0.5, 55) == "~24.60 ±0.50");
  CHECK(!f.ev_uncertain(std::nullopt) && !f.ev_uncertain(0.4) && f.ev_uncertain(0.41));
  CHECK(f.ev_uncertain(std::numeric_limits<double>::infinity()));
  f.units = Units::kBigBlinds;
  CHECK(f.ev_pm(6.4, 0.1, 55) == "3.2 bb ±0.05 bb");
  f.units = Units::kPotPercent;
  CHECK(f.ev_se(0.55, 55) == "±1.00%");
}

TEST(app_ev_se_aggregates) {
  const int aks = in_range_class(0);  // the class given the large errors
  const api::NodeView n = with_errors(0.1f, 3.0f, aks);
  const int actor = n.header.actor;
  const std::vector<ClassAggregate> g = class_grid(n, actor);
  int checked = 0;
  for (const ClassAggregate& a : g) {
    if (!a.in_range() || !a.ev) continue;
    CHECK(a.ev_se.has_value());
    if (!a.ev_se) continue;
    CHECK_NEAR(*a.ev_se, a.cls == aks ? 3.0 : 0.1, 1e-6);  // a weighted mean of equal errors
    CHECK_EQ(a.action_ev_se.size(), a.action_ev.size());
    ++checked;
  }
  CHECK(checked > 50);
  // The range's error lies between its combos' smallest and largest.
  const RangeSummary s = range_summary(n, actor);
  CHECK(s.ev_se && *s.ev_se >= 0.1 - 1e-6 && *s.ev_se < 3.0);
  CHECK_EQ(s.action_ev_se.size(), s.action_ev.size());
  // The other seat's errors come with its values too.
  const RangeSummary o = range_summary(n, 1 - actor);
  CHECK(o.ev_se && std::abs(*o.ev_se - 0.1) < 1e-6);
  // Without errors on the node: none in the aggregates (the HU engine's exact values).
  const api::NodeView plain = test::load_nav("nav_root").node;
  CHECK(!range_summary(plain, actor).ev_se && class_grid(plain, actor)[size_t(aks)].action_ev_se.empty());
}

TEST(app_ev_se_grid_and_table) {
  const int aks = in_range_class(0);  // the class given the large errors
  const api::NodeView n = with_errors(0.1f, 3.0f, aks);
  GridOptions o;
  o.mode = ViewMode::kEv;
  const GridModel g = build_grid(n, o);
  const GridCell& bad = g.cells[size_t(aks)];
  CHECK(bad.uncertain && bad.corner.rfind("~", 0) == 0 && bad.ev_se == "±3.00");
  // The same cell without the error: the greyed colour differs from the plain one.
  const GridModel plain = build_grid(test::load_nav("nav_root").node, o);
  CHECK(!plain.cells[size_t(aks)].uncertain && plain.cells[size_t(aks)].ev_se.empty());
  CHECK(!(plain.cells[size_t(aks)].background == bad.background));
  int sure = 0;
  for (const GridCell& c : g.cells)
    if (c.state == CellState::kInRange && int(c.cls) != aks && !c.corner.empty()) {
      CHECK(!c.uncertain && c.corner[0] != '~' && c.ev_se == "±0.10");
      ++sure;
    }
  CHECK(sure > 50);
  // Strategy+EV: the corner is marked too.
  o.mode = ViewMode::kStrategyEv;
  CHECK(build_grid(n, o).cells[size_t(aks)].corner.rfind("~", 0) == 0);

  // The combo table: "EV" and the action EVs carry "±", "~" in front when uncertain.
  ComboTableOptions to;
  const ComboTable t = combo_table(n, n.header.actor, aks, to);
  size_t ev_col = 0;
  for (size_t i = 0; i < t.columns.size(); ++i)
    if (t.columns[i] == "EV") ev_col = i;
  int present = 0;
  for (const auto& r : t.rows) {
    if (r.state != 0) continue;
    ++present;
    CHECK(r.values[ev_col].rfind("~", 0) == 0 && r.values[ev_col].find(" ±3.00") != std::string::npos);
    CHECK(r.description.find("(uncertain)") != std::string::npos);
  }
  CHECK(present > 0);
  CHECK(t.class_row.values[ev_col].rfind("~", 0) == 0);
  const ComboTable good = combo_table(n, n.header.actor, in_range_class(1), to);
  for (const auto& r : good.rows)
    if (r.state == 0) CHECK(r.values[ev_col].find(" ±0.10") != std::string::npos && r.values[ev_col][0] != '~');

  // Tiles: the EV line has the error; the EV view greys an uncertain tile.
  ComboTileOptions ko;
  ko.mode = ViewMode::kEv;
  const ComboTiles tiles = combo_tiles(n, n.header.actor, aks, ko);
  bool saw = false;
  for (const ComboTile& tile : tiles.tiles)
    for (const TileLine& l : tile.lines)
      if (l.label == "EV") saw = saw || l.value.find("±3.00") != std::string::npos;
  CHECK(saw);

  // The node panel (line view): each seat's EV with its range's error.
  const NodePanel p = build_node_panel(n, NumberFormat{}, NodeIdForm::kCanonical);
  int with_se = 0;
  for (const SeatValues& v : p.seats) with_se += v.ev.find(" ±") != std::string::npos;
  CHECK(with_se == int(p.seats.size()) && with_se > 0);
}

// An action the class never plays: the class row shows its combos' action EV and error (the engine's estimate), not
// "~0.00 ±?" (review fix). A played action keeps the EV of the combos that play it.
TEST(app_ev_se_unplayed_action) {
  const int cls = in_range_class(0);
  api::NodeView n = with_errors(0.1f, 0.1f, cls);
  const int na = int(n.header.actions.size());
  CHECK(na >= 2);
  const HandClassInfo& info = class_table()[size_t(cls)];
  for (int i = 0; i < info.count; ++i) {
    const size_t c = size_t(info.combos[i]);
    for (int a = 0; a < na; ++a) n.strategy[size_t(a) * kNumCombos + c] = a == 1 ? 1.0f : 0.0f;
    n.action_ev[c] = -3.0f;  // action 0, never played
    n.action_ev[size_t(kNumCombos) + c] = 2.0f;
  }
  const ClassAggregate a = class_grid(n, n.header.actor)[size_t(cls)];
  CHECK(a.in_range() && a.action_ev.size() == size_t(na) && a.action_ev_se.size() == size_t(na));
  CHECK_NEAR(a.action_ev[0], -3.0, 1e-6);
  CHECK_NEAR(a.action_ev_se[0], 0.1, 1e-6);
  CHECK_NEAR(a.action_ev[1], 2.0, 1e-6);
  ComboTableOptions to;
  const ComboTable t = combo_table(n, n.header.actor, cls, to);
  size_t col = t.columns.size();
  for (size_t i = 0; i < t.columns.size(); ++i)
    if (t.columns[i] == "EV·" + std::string(short_action(n.header.actions[0]))) col = i;
  CHECK(col < t.columns.size());
  if (col < t.columns.size()) CHECK(t.class_row.values[col] == "-3.00 ±0.10");
}
