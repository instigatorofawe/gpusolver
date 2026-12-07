// PokerUI port (S1 components), grid side: hover / pin / selection / focus, the action filter, cell
// descriptions, value scales and heat legends, the colour-blind palette on 8 actions.
// Ports PokerUITests' gridInteractionEsc, actionFilterToggling and actionFilterDims (b845c16).
#include <algorithm>
#include <cmath>
#include <set>

#include "app/cards.hpp"
#include "app/grid_model.hpp"
#include "app/pk_grid.hpp"
#include "app/pk_samples.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

TEST(app_pk_grid_step) {
  CHECK_EQ(grid_step(-1, 0, 1), 0);  // an unfocused grid starts at AA
  CHECK_EQ(grid_step(0, -1, 0), 0);  // clamped at the edges
  CHECK_EQ(grid_step(0, 0, -1), 0);
  CHECK_EQ(grid_step(0, 0, 1), 1);    // AA -> AKs
  CHECK_EQ(grid_step(0, 1, 0), 13);   // AA -> AKo
  CHECK_EQ(grid_step(168, 1, 1), 168);
  CHECK_EQ(grid_step(class_at(5, 5), 2, -3), class_at(7, 2));
}

TEST(app_pk_grid_interaction) {
  GridInteraction i;
  CHECK_EQ(i.detail_class(), -1);
  i.click(3, false);
  CHECK_EQ(i.pinned, 3);
  i.click(4, true);  // ⇧/⌘-click: selection, the pin stays
  i.click(7, true);
  CHECK(i.is_selected(4) && i.is_selected(7) && !i.is_selected(3));
  CHECK_EQ(i.pinned, 3);
  i.click(4, true);  // toggles out
  CHECK(!i.is_selected(4));
  CHECK_EQ(i.detail_class(), 3);
  CHECK(i.hover(5));
  CHECK_EQ(i.detail_class(), 5);  // hover wins
  CHECK(!i.hover(5));
  i.frozen = true;  // ⌥ held: hover is ignored
  CHECK(!i.hover(9));
  CHECK_EQ(i.hovered, 5);
  i.frozen = false;
  CHECK(i.hover(-1));
  // Esc: unpin first (keeps the selection), then the selection, then nothing to do.
  CHECK(i.clear() && i.pinned == -1 && !i.selection.empty());
  CHECK(i.clear() && i.selection.empty());
  CHECK(!i.clear());
  // A plain click on the pinned cell unpins it and clears the selection.
  i.click(10, true);
  i.click(20, false);
  CHECK(i.selection.empty() && i.pinned == 20);
  i.click(20, false);
  CHECK_EQ(i.pinned, -1);
  // Keyboard: arrows from the pin, Return pins the focus cell.
  i.click(class_at(2, 2), false);
  CHECK_EQ(i.move_focus(0, 1), class_at(2, 3));
  CHECK_EQ(i.move_focus(1, 0), class_at(3, 3));
  CHECK_EQ(i.detail_class(), class_at(3, 3));  // focus before the pin
  i.activate(i.focused);
  CHECK_EQ(i.pinned, class_at(3, 3));
  GridInteraction fresh;
  CHECK_EQ(fresh.move_focus(0, 1), 0);  // first arrow on an unfocused grid: AA
}

TEST(app_pk_action_filter_toggling) {
  CHECK(toggled({}, 1, false) == ActionFilter{1});
  CHECK(toggled({1}, 1, false).empty());
  CHECK(toggled({1}, 2, false) == ActionFilter{2});
  CHECK(toggled({1}, 2, true) == (ActionFilter{1, 2}));
  CHECK(toggled({1, 2}, 2, true) == ActionFilter{1});
  CHECK(toggled({2, 1, 1}, 0, true) == (ActionFilter{0, 1, 2}));  // normalised
}

TEST(app_pk_action_filter_dims) {
  const api::NavResult nav = test::load_nav("nav_root");
  GridOptions o;
  const GridModel g = build_grid(nav.node, o);
  CHECK(!g.actions.empty());
  // Nothing filtered: nothing dimmed.
  const FilterView none = filter_view(g, {});
  CHECK(!none.active);
  CHECK(std::all_of(none.band_dimmed.begin(), none.band_dimmed.end(), [](uint8_t d) { return d == 0; }));
  CHECK(std::all_of(none.cell_dimmed.begin(), none.cell_dimmed.end(), [](uint8_t d) { return d == 0; }));
  CHECK(std::all_of(none.chip_state.begin(), none.chip_state.end(), [](uint8_t d) { return d == 0; }));
  // Filter to the bet (engine index 1).
  const FilterView v = filter_view(g, {1});
  CHECK(v.active);
  CHECK_EQ(v.band_dimmed.size(), g.bands.size());
  std::vector<double> share(169, 0.0);
  for (size_t i = 0; i < g.bands.size(); ++i) {
    CHECK_EQ(v.band_dimmed[i] != 0, g.bands[i].action != 1);
    if (g.bands[i].action == 1) share[size_t(g.bands[i].cell)] += g.bands[i].x1 - g.bands[i].x0;
  }
  int dimmed = 0;
  for (int k = 0; k < 169; ++k) {
    const bool has = std::any_of(g.bands.begin(), g.bands.end(), [&](const GridBand& b) { return b.cell == k; });
    CHECK_EQ(v.cell_dimmed[size_t(k)] != 0, has && share[size_t(k)] < 0.005);
    dimmed += v.cell_dimmed[size_t(k)];
  }
  CHECK(dimmed < 169);
  for (size_t i = 0; i < g.actions.size(); ++i) CHECK_EQ(int(v.chip_state[i]), g.actions[i].action == 1 ? 1 : 2);
}

TEST(app_pk_cell_descriptions) {
  const api::NavResult nav = test::load_nav("nav_root");
  const GridModel g = build_grid(nav.node, GridOptions{});
  const auto d = cell_descriptions(g);
  CHECK_EQ(d.size(), size_t(169));
  int in_range = 0, out = 0;
  for (int k = 0; k < 169; ++k) {
    const GridCell& c = g.cells[size_t(k)];
    CHECK(d[size_t(k)].rfind(c.label + ": ", 0) == 0);
    if (c.state == CellState::kInRange) {
      ++in_range;
      // Pio band order: the bet chip comes first and is named first.
      CHECK(d[size_t(k)].find(g.actions[0].label) != std::string::npos);
      CHECK(d[size_t(k)].find("combos") != std::string::npos);
    } else if (c.state == CellState::kNotInRange) {
      ++out;
      CHECK(d[size_t(k)] == c.label + ": not in range");
    }
  }
  CHECK(in_range > 50 && out > 0);
  CHECK(cell_descriptions(GridModel{}).empty());
  // A board with three aces blocks AA.
  const int32_t board[] = {make_card(12, 0), make_card(12, 1), make_card(12, 2)};
  const GridModel b = build_grid(sample_node(board, SampleNodeOptions{}), GridOptions{});
  CHECK(cell_descriptions(b)[0] == "AA: blocked by the board");
}

TEST(app_pk_value_scale_matches_grid) {
  for (const char* name : {"nav_root", "nav_X_B18"}) {
    const api::NavResult nav = test::load_nav(name);
    for (const ViewMode m : {ViewMode::kEv, ViewMode::kEquity, ViewMode::kRange}) {
      GridOptions o;
      o.mode = m;
      const GridModel g = build_grid(nav.node, o);
      const HeatScale s = value_scale(nav.node, o);
      const auto agg = class_grid(nav.node, g.seat);
      int checked = 0;
      for (int k = 0; k < 169; ++k) {
        if (g.cells[size_t(k)].state != CellState::kInRange) continue;
        const auto& a = agg[size_t(k)];
        std::optional<double> v = m == ViewMode::kEv ? a.ev : m == ViewMode::kEquity ? a.equity : a.weight;
        if (!v) continue;
        CHECK(s.color(*v) == g.cells[size_t(k)].background);
        ++checked;
      }
      CHECK(checked > 20);
      CHECK_EQ(int(s.kind), int(m == ViewMode::kRange ? HeatScale::Kind::kSequential : HeatScale::Kind::kDiverging));
    }
  }
}

TEST(app_pk_heat_legend) {
  const HeatScale div{HeatScale::Kind::kDiverging, -20, 40, 10, HeatScale::Palette::kStandard};
  NumberFormat f;
  HeatLegend l = heat_legend(div, ViewMode::kEv, f, 55);
  CHECK_EQ(l.stops.size(), size_t(kLegendStops));
  CHECK(l.stops.front() == div.color_at(0) && l.stops.back() == div.color_at(1));
  CHECK(l.low == "-20.00" && l.mid == "10.00" && l.high == "40.00");
  f.units = Units::kPotPercent;
  l = heat_legend(div, ViewMode::kEv, f, 50);
  CHECK(l.high == "80.0%");
  const HeatScale seq{HeatScale::Kind::kSequential, 0, 1, 0, HeatScale::Palette::kStandard};
  l = heat_legend(seq, ViewMode::kRange, f, 50);
  CHECK(l.mid.empty() && l.low == "0.00" && l.high == "1.00");
  CHECK(l.description == "Scale from 0.00 to 1.00");
  l = heat_legend(HeatScale{HeatScale::Kind::kDiverging, 0.2, 0.8, 0.5, HeatScale::Palette::kRedGreen}, ViewMode::kEquity, f, 0);
  CHECK(l.low == "20%" && l.mid == "50%" && l.high == "80%");
}

TEST(app_pk_eight_actions_colour_blind) {
  const int32_t board[] = {make_card(10, 3), make_card(9, 2), make_card(0, 2)};  // QsJh2h
  SampleNodeOptions so;
  so.actions = 8;
  const api::NodeView n = sample_node(board, so);
  CHECK_EQ(n.header.actions.size(), size_t(8));
  for (const PalettePreset preset : {PalettePreset::kClassic, PalettePreset::kColourBlind}) {
    GridOptions o;
    o.palette.preset = preset;
    const GridModel g = build_grid(n, o);
    CHECK_EQ(g.actions.size(), size_t(8));
    std::set<uint32_t> colours;
    for (const auto& c : g.actions) colours.insert(c.color.argb());
    // Colour is keyed by (kind, pot fraction): the 33% and 50% bets share the <=50% shade (C6 §1).
    CHECK_EQ(colours.size(), size_t(7));
    const auto expect = o.palette.colors(n.header.actions);
    int max_bands = 0;
    for (int k = 0; k < 169; ++k) {
      float x = 0;
      int bands = 0;
      for (const auto& b : g.bands) {
        if (b.cell != k) continue;
        CHECK(b.color == expect[size_t(b.action)]);
        CHECK(b.x0 >= x - 1e-5f);
        x = b.x1;
        ++bands;
      }
      if (bands) CHECK_NEAR(x, 1.0, 1e-5);
      max_bands = std::max(max_bands, bands);
    }
    CHECK(max_bands >= 4 && max_bands <= 8);
  }
  // The colour-blind preset differs from the classic one.
  ActionPalette cb;
  cb.preset = PalettePreset::kColourBlind;
  CHECK(!(cb.colors(n.header.actions)[0] == ActionPalette{}.colors(n.header.actions)[0]));
  // An empty range: every cell is out of range, and the summary has zero frequencies.
  so.range_share = 0;
  const GridModel e = build_grid(sample_node(board, so), GridOptions{});
  CHECK(std::all_of(e.cells.begin(), e.cells.end(), [](const GridCell& c) { return c.state != CellState::kInRange; }));
  CHECK(e.bands.empty());
}
