// S2 U4b: the browser's content views (src/app/views.hpp): the VIEW column, the NODE values panel, the grid
// heading, the cell context menu and its clipboard texts, Show Folded Hands, the dock tabs; and the heat
// palettes of the value views (C6 §3, the red–green heat preset) with full-cell heat colours.
#include <algorithm>
#include <cmath>
#include <set>

#include "app/cards.hpp"
#include "app/grid_model.hpp"
#include "app/pk_grid.hpp"
#include "app/views.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/poker.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

namespace {

const ViewOption* find(const std::vector<ViewOption>& v, const std::string& id) {
  for (const auto& o : v)
    if (o.id == id) return &o;
  return nullptr;
}
const CellMenuItem* find(const std::vector<CellMenuItem>& v, const std::string& id) {
  for (const auto& o : v)
    if (o.id == id) return &o;
  return nullptr;
}
int cls_of(const std::string& name) {
  for (int k = 0; k < kNumClasses; ++k)
    if (class_table()[size_t(k)].name == name) return k;
  return -1;
}
std::string s3_spot() { return test::read_text(test::source_path("schemas/examples/S3_QsJh2h.ispot")); }

}  // namespace

TEST(app_views_view_column) {
  ViewColumnInput in;
  in.view.mode = ViewMode::kEv;
  in.view.units = Units::kPotPercent;
  in.view.grid = {GridSelection::Kind::kSeat, 1};
  in.seats = {{0, "BB", "OOP"}, {1, "BTN", "IP"}};
  in.platform = Platform::kMac;
  const ViewColumn c = view_column(in);
  // U15 shipped EQR, Compare and Frequencies; Both grid player remains hidden until U8.
  CHECK_EQ(c.modes.size(), size_t(7));
  const std::vector<std::string> ids = {"view.mode.strategy", "view.mode.strategy_ev", "view.mode.ev",
                                        "view.mode.equity",   "view.mode.eqr",         "view.mode.range",
                                        "view.mode.compare_ev"};
  for (size_t i = 0; i < ids.size(); ++i) CHECK(c.modes[i].id == ids[i]);
  int checked = 0;
  for (const auto& m : c.modes) checked += m.checked;
  CHECK_EQ(checked, 1);
  CHECK(find(c.modes, "view.mode.ev")->checked);
  CHECK(find(c.modes, "view.mode.ev")->shortcut == "⌥⌘3");
  CHECK(find(c.modes, "view.mode.eqr")->shortcut == "⌥⌘5");
  CHECK(find(c.modes, "view.mode.range")->shortcut == "⌥⌘6");
  CHECK(find(c.modes, "view.mode.compare_ev")->shortcut == "⌥⌘7");
  CHECK(find(c.modes, "view.mode.ev")->tip.find("(⌥⌘3)") != std::string::npos);
  // Grid player: Actor / OOP / IP with the seat ids, plus Double Grid (U8).
  CHECK_EQ(c.players.size(), size_t(4));
  CHECK(c.players[1].title == "OOP (BB)" && c.players[2].title == "IP (BTN)");
  CHECK(c.players[2].checked && !c.players[0].checked && !c.players[1].checked);
  CHECK(c.players[3].id == "view.double_grid" && c.players[3].enabled && !c.players[3].checked);
  CHECK(c.player_cycle == "⌥⌘G");
  // Units (D14): ⌃⌘U in the menu, Space in the browser.
  CHECK(find(c.units, "view.units.pct")->checked && !find(c.units, "view.units.chips")->checked);
  CHECK(c.units_cycle == "⌃⌘U, Space");
  CHECK_EQ(c.freqs.size(), size_t(2));
  CHECK(c.freqs[0].checked && !c.freqs[1].checked);
  CHECK(!c.folded.checked && c.folded.id == "view.folded_hands");
  // Hiding U8/U15 switches hides Double Grid, EQR, Compare, and Frequencies.
  {
    ScopedFeatureOverride eqr(Feature::kEqrView, false);
    ScopedFeatureOverride cmp(Feature::kCompareView, false);
    ScopedFeatureOverride dbl(Feature::kDoubleGrid, false);
    ScopedFeatureOverride freq(Feature::kRealFrequency, false);
    const ViewColumn ov = view_column(in);
    CHECK_EQ(ov.modes.size(), size_t(5));
    CHECK(find(ov.modes, "view.mode.eqr") == nullptr);
    CHECK(find(ov.modes, "view.mode.compare_ev") == nullptr);
    CHECK_EQ(ov.players.size(), size_t(3));
    CHECK(ov.player_cycle.empty());
    CHECK(ov.freqs.empty());
  }
  // Elsewhere the glyphs are Ctrl / Alt text; the actor default.
  in.platform = Platform::kOther;
  in.view.grid = {};
  in.show_folded_hands = true;
  const ViewColumn o = view_column(in);
  CHECK(find(o.modes, "view.mode.ev")->shortcut == "Ctrl+Alt+3");
  CHECK(o.players[0].checked);
  CHECK(o.folded.checked);
  in.seats.clear();
  CHECK(view_column(in).players[1].title == "OOP");
}

TEST(app_views_node_values) {
  const api::NavResult nav = test::load_nav("nav_root");
  NumberFormat f;
  const NodeValues v = node_values(&nav.node, f, 0, true);
  CHECK(v.has_node);
  CHECK(v.board == "Qs Jh 2h");
  CHECK(v.pot == "55");
  CHECK_EQ(v.seats.size(), size_t(2));
  CHECK(v.seats[0].name == "OOP (BB)" && v.seats[0].acting && v.seats[0].shown);
  CHECK(!v.seats[1].acting && !v.seats[1].shown);
  CHECK(v.seats[0].ev == NumberFormat::fixed(nav.node.seat_ev[0], 2));
  CHECK(!v.seats[0].equity.empty() && !v.seats[0].eqr.empty());
  CHECK(v.state == ValuesState::kCurrent);
  CHECK(v.values_note == "values @ it 370");
  CHECK(v.strategy_note == "strategy @ it 370");
  CHECK(v.refresh_enabled);
  CHECK(v.refresh_tip.find("(⇧⌘R)") != std::string::npos);
  CHECK(v.ev_header == "EV");
  // The pot shares of the two seats' EVs add up to the pot (C5, no rake in the fixture).
  CHECK_NEAR(nav.node.seat_ev[0] + nav.node.seat_ev[1], double(nav.node.header.pot), 0.5);

  // Values of an earlier iteration: stale; estimated: ≈.
  api::NodeView n = nav.node;
  n.iteration = 400;
  n.values_stale = true;
  const NodeValues stale = node_values(&n, f, 0, true);
  CHECK(stale.state == ValuesState::kStale);
  CHECK(stale.values_note == "values @ it 370 (stale)");
  n.values_estimated = true;
  CHECK(node_values(&n, f, 0, true).state == ValuesState::kEstimated);

  // Solved but no value pass yet: equity needs no pass (C5 §5), so a node with equity and no EV still says
  // "no values yet", not "values @ it 0 (stale)".
  api::NodeView np = nav.node;
  np.iteration = 100;
  np.values_iteration = 0;
  np.values_stale = false;
  np.values_estimated = false;
  np.seat_ev.clear();
  np.ev.clear();
  np.action_ev.clear();
  np.seat_eqr.clear();
  np.eqr.clear();
  CHECK(!np.seat_equity.empty());
  const NodeValues nopass = node_values(&np, f, 0, true);
  CHECK(nopass.state == ValuesState::kNone);
  CHECK(nopass.values_note == "no values yet: Refresh computes them");
  CHECK(!nopass.seats[0].equity.empty() && nopass.seats[0].ev.empty());

  // % pot units: the column header and the EV move with View ▸ Units.
  f.units = Units::kPotPercent;
  const NodeValues pct = node_values(&nav.node, f, 0, false);
  CHECK(pct.ev_header == "EV (% pot)");
  CHECK(pct.seats[0].ev.find('%') != std::string::npos);
  CHECK(!pct.refresh_enabled);

  // Unsolved tree (iteration 0, no values) and no node at all.
  const api::NavResult ready = test::load_nav("nav_root_ready");
  const NodeValues u = node_values(&ready.node, NumberFormat{}, 0, true);
  CHECK(u.state == ValuesState::kUnsolved);
  CHECK(u.seats[0].ev.empty());
  const NodeValues none = node_values(nullptr, NumberFormat{}, -1, false);
  CHECK(!none.has_node && none.seats.empty());
}

TEST(app_views_grid_heading) {
  const api::NavResult nav = test::load_nav("nav_root");
  GridOptions o;
  o.mode = ViewMode::kStrategyEv;
  const GridModel g = build_grid(nav.node, o);
  const std::string h = grid_heading(g, ViewMode::kStrategyEv, Units::kPotPercent);
  CHECK(h.find(g.title) == 0);
  CHECK(h.find("@ it 370") != std::string::npos);
  CHECK(h.find("EV in % pot") != std::string::npos);
  CHECK(grid_heading(g, ViewMode::kStrategy, Units::kChips).find("EV in") == std::string::npos);
  CHECK(grid_heading(GridModel{}, ViewMode::kStrategy, Units::kChips).empty());
}

TEST(app_views_cell_menu) {
  const api::NavResult nav = test::load_nav("nav_root");
  const GridModel g = build_grid(nav.node, GridOptions{});
  GridInteraction i;
  const int aj = cls_of("AJs"), kk = cls_of("KK"), qq = cls_of("QQ");
  auto m = cell_menu(g, &nav.node, i, aj, {});
  CHECK(find(m, "cell.copy_range")->title == "Copy Range of AJs (range text)");
  CHECK(find(m, "cell.copy_range")->enabled == (g.cells[size_t(aj)].state == CellState::kInRange));
  CHECK(find(m, "cell.copy_seat_range") != nullptr);
  CHECK(find(m, "cell.copy_seat_range")->title == "Copy Full Range (OOP (BB))" &&
        find(m, "cell.copy_seat_range")->enabled);
  CHECK(find(m, "cell.pin")->title == "Pin AJs");
  CHECK(find(m, "cell.select")->title == "Add AJs to Selection");
  CHECK(!find(m, "cell.clear_selection")->enabled);
  CHECK(find(m, "cell.range_explorer")->title == "Show AJs in Range Explorer");  // U7
  CHECK(find(m, "cell.range_explorer")->enabled == (g.cells[size_t(aj)].state == CellState::kInRange));
  CHECK(find(m, "cell.lock") != nullptr);  // U11 flipped kNodeLocking
  CHECK(find(m, "cell.lock")->title == "Lock Strategy…" && find(m, "cell.lock")->enabled);
  {
    ScopedFeatureOverride ov(Feature::kNodeLocking, false);
    const auto without_lock = cell_menu(g, &nav.node, i, aj, {});
    CHECK(find(without_lock, "cell.lock") == nullptr);
  }
  CHECK(find(m, "cell.copy_action_range") == nullptr);  // no filter
  // Groups ascend (separators between them).
  for (size_t k = 1; k < m.size(); ++k) CHECK(m[k].group >= m[k - 1].group);

  // A right click inside a multi-selection applies to all of it.
  i.click(aj, false);
  i.click(kk, true);
  i.click(qq, true);
  CHECK((menu_targets(i, kk) == std::vector<int>{kk, qq}));
  CHECK((menu_targets(i, aj) == std::vector<int>{aj}));
  CHECK(menu_targets(i, -1).empty());
  m = cell_menu(g, &nav.node, i, kk, {});
  CHECK(find(m, "cell.copy_range")->title == "Copy Range of 2 Selected Hands (range text)");
  CHECK(find(m, "cell.select")->title == "Remove KK from Selection");
  CHECK(find(m, "cell.clear_selection")->enabled);
  m = cell_menu(g, &nav.node, i, aj, {});
  CHECK(find(m, "cell.pin")->title == "Unpin AJs");

  // With the action filter: the range taking the filtered action.
  const int bet = g.actions.front().action;
  m = cell_menu(g, &nav.node, i, aj, {bet});
  CHECK(find(m, "cell.copy_action_range") != nullptr);
  CHECK(find(m, "cell.copy_action_range")->title.find("Taking " + g.actions.front().label) != std::string::npos);
  // No cell: everything disabled but the selection's Clear.
  m = cell_menu(g, &nav.node, i, -1, {});
  for (const auto& it : m)
    if (it.id != "cell.clear_selection") CHECK(!it.enabled);
}

TEST(app_views_class_range_text) {
  const api::NavResult nav = test::load_nav("nav_root");
  const api::NodeView& n = nav.node;
  const int seat = n.header.actor;
  // A class in range: the text parses back to exactly its reach on its own combos.
  int k = -1;
  for (int c = 0; c < kNumClasses && k < 0; ++c) {
    const auto& info = class_table()[size_t(c)];
    double r = 0;
    for (int j = 0; j < info.count; ++j) r += n.reach[size_t(seat) * kNumCombos + size_t(info.combos[size_t(j)])];
    if (r > 0.5 && info.kind == ClassKind::kSuited) k = c;
  }
  CHECK(k >= 0);
  const std::string text = class_range_text(n, seat, {k});
  CHECK(!text.empty());
  const api::RangeParse p = api::parse_range(text);
  CHECK(p.status.ok());
  const auto& info = class_table()[size_t(k)];
  std::set<int> mine(info.combos.begin(), info.combos.begin() + info.count);
  for (int c = 0; c < kNumCombos; ++c) {
    const float want = mine.count(c) ? std::min(1.0f, n.reach[size_t(seat) * kNumCombos + size_t(c)]) : 0.0f;
    CHECK_NEAR(p.weights[size_t(c)], want < 1e-6f ? 0.0f : want, 2e-3);
  }
  // The part taking one action is reach x that action's strategy, so the parts of all actions add up.
  const int na = int(n.header.actions.size());
  std::vector<float> sum(size_t(kNumCombos), 0.0f);
  for (int a = 0; a < na; ++a) {
    const std::string t = class_range_text(n, seat, {k}, {a});
    if (t.empty()) continue;
    const api::RangeParse q = api::parse_range(t);
    CHECK(q.status.ok());
    for (int c = 0; c < kNumCombos; ++c) sum[size_t(c)] += q.weights[size_t(c)];
  }
  for (const int c : mine) CHECK_NEAR(sum[size_t(c)], p.weights[size_t(c)], 5e-3);
  // The other seat cannot filter by actions; out-of-range input gives "".
  CHECK(class_range_text(n, 1 - seat, {k}, {0}).empty());
  CHECK(class_range_text(n, seat, {}).empty());
  CHECK(class_range_text(n, 7, {k}).empty());

  // Full seat range text round-trips every combo's reach for each seat.
  for (int s = 0; s < int(n.seats.size()); ++s) {
    const std::string full = seat_range_text(n, s);
    CHECK(!full.empty());
    const api::RangeParse fp = api::parse_range(full);
    CHECK(fp.status.ok());
    for (int c = 0; c < kNumCombos; ++c) {
      const float want = std::min(1.0f, n.reach[size_t(s) * kNumCombos + size_t(c)]);
      CHECK_NEAR(fp.weights[size_t(c)], want < 1e-6f ? 0.0f : want, 2e-3);
    }
  }
  CHECK(seat_range_text(n, 7).empty());
}

TEST(app_views_combo_tables_tsv) {
  const api::NavResult nav = test::load_nav("nav_root");
  ComboTableOptions o;
  const int aj = cls_of("AJs"), kk = cls_of("KK");
  const std::string one = combo_tables_tsv(nav.node, 0, {aj}, o);
  CHECK(one.rfind("combo\t", 0) == 0);
  CHECK(one == combo_table_tsv(combo_table(nav.node, 0, aj, o)));
  const std::string two = combo_tables_tsv(nav.node, 0, {aj, kk}, o);
  CHECK(two.rfind("class\tcombo\t", 0) == 0);
  size_t headers = 0, pos = 0;
  while ((pos = two.find("combo\t", pos)) != std::string::npos) ++headers, ++pos;
  CHECK_EQ(headers, size_t(1));
  CHECK(two.find("\nAJs\t") != std::string::npos && two.find("\nKK\t") != std::string::npos);

  // An out-of-range class first (AA: no per-action EV columns) and an in-range one with action values:
  // the header carries the per-action EV columns and every row lines up with it.
  const int aa = cls_of("AA");
  const ComboTable taa = combo_table(nav.node, 0, aa, o), taj = combo_table(nav.node, 0, aj, o);
  CHECK(!nav.node.action_ev.empty());
  CHECK(taa.class_row.state != 0 && taj.class_row.state == 0);
  CHECK(taa.columns.size() < taj.columns.size());
  const std::string mixed = combo_tables_tsv(nav.node, 0, {aa, aj}, o);
  auto split = [](const std::string& line) {
    std::vector<std::string> f;
    size_t p = 0;
    for (;;) {
      const size_t t = line.find('\t', p);
      f.push_back(line.substr(p, t == std::string::npos ? std::string::npos : t - p));
      if (t == std::string::npos) break;
      p = t + 1;
    }
    return f;
  };
  std::vector<std::vector<std::string>> lines;
  for (size_t p = 0; p < mixed.size();) {
    const size_t nl = mixed.find('\n', p);
    lines.push_back(split(mixed.substr(p, nl - p)));
    p = nl + 1;
  }
  const std::vector<std::string>& head = lines.front();
  CHECK_EQ(head.size(), taj.columns.size() + 2);
  CHECK(std::find(head.begin(), head.end(), "EV·Check") != head.end());
  const auto col = [&](const std::string& name) { return size_t(std::find(head.begin(), head.end(), name) - head.begin()); };
  size_t aj_rows = 0;
  for (size_t i = 1; i < lines.size(); ++i) {
    const auto& l = lines[i];
    CHECK(l.size() == head.size() || l.size() == head.size() + 1);  // + the status of an absent combo
    if (l[0] != "AJs" || l.size() != head.size()) continue;
    ++aj_rows;
    // Values under their own headings: the row's table cell for each named column.
    const ComboTable::Row* r = nullptr;
    for (const auto& row : taj.rows)
      if (row.name == l[1]) r = &row;
    if (l[1] == "class") r = &taj.class_row;
    CHECK(r != nullptr);
    if (!r) continue;
    for (size_t c = 0; c < taj.columns.size(); ++c) CHECK(l[col(taj.columns[c])] == r->values[c]);
  }
  CHECK(aj_rows > 0);
}

TEST(app_views_folded_hands) {
  const api::NavResult nav = test::load_nav("nav_X_B18");
  const api::NodeView& n = nav.node;
  const auto init = initial_weights(s3_spot(), n.seats);
  CHECK_EQ(init.size(), size_t(2));
  CHECK_EQ(init[0].size(), size_t(kNumCombos));
  CHECK_EQ(init[1].size(), size_t(kNumCombos));
  // A bare gs.spot/2 reads the same; unknown seats and bad JSON give empty vectors.
  CHECK(initial_weights("{nope", n.seats)[0].empty());
  api::SeatVec other = {{0, "SB", "OOP"}};
  CHECK(initial_weights(s3_spot(), other)[0].empty());

  // Folded = started in the range (a live combo with weight) but zero reach here; never a class that was not
  // in the starting range, never a board-blocked combo's doing, never a class still in range.
  for (int seat = 0; seat < 2; ++seat) {
    const auto folded = folded_classes(n, seat, init[size_t(seat)]);
    const auto agg = class_grid(n, seat);
    for (const int k : folded) {
      CHECK(!agg[size_t(k)].in_range());
      bool started = false;
      const auto& info = class_table()[size_t(k)];
      for (int j = 0; j < info.count; ++j) started |= init[size_t(seat)][size_t(info.combos[size_t(j)])] > 0;
      CHECK(started);
    }
  }
  // Synthetic: zero one in-range class's reach -> it is folded; restore -> it is not.
  api::NodeView m = n;
  const int seat = 0;
  const auto agg = class_grid(m, seat);
  int k = -1;
  for (int c = 0; c < kNumClasses && k < 0; ++c)
    if (agg[size_t(c)].in_range()) k = c;
  CHECK(k >= 0);
  auto before = folded_classes(m, seat, init[0]);
  CHECK(std::find(before.begin(), before.end(), k) == before.end());
  const auto& info = class_table()[size_t(k)];
  for (int j = 0; j < info.count; ++j) m.reach[size_t(seat) * kNumCombos + size_t(info.combos[size_t(j)])] = 0;
  const auto after = folded_classes(m, seat, init[0]);
  CHECK(std::find(after.begin(), after.end(), k) != after.end());
  CHECK(folded_classes(m, seat, {}).empty());
}

TEST(app_views_dock_tabs) {
  // L2: the right column's tabs; the log moved to the Tree tab.
  const auto t = dock_tabs();
  CHECK_EQ(t.size(), size_t(2));
  CHECK(t[kDockRangeExplorerTab].id == "dock.range_explorer" && t[kDockRangeExplorerTab].title == "Range Explorer");
  CHECK(t[kDockCombosTab].id == "dock.combos" && t[kDockCombosTab].title == "Combos");
  for (const auto& tab : t) CHECK(tab.enabled && !tab.tip.empty());
}

TEST(app_views_data_buttons) {
  // L2 "Select data to display": the strategy views, then one Range / Equity / EV row per seat of the node,
  // in the node's seat order (three seats here: nothing assumes two).
  const api::SeatVec seats = {{0, "SB", "OOP"}, {1, "BB", "MP"}, {2, "BTN", "IP"}};
  ViewState v;
  v.mode = ViewMode::kStrategy;
  DataButtons d = data_buttons(v, seats, 1);
  // U15 shipped S+R and Compare; Blockers remains hidden until v0.3.
  CHECK_EQ(d.strategy.size(), size_t(4));
  CHECK(d.strategy[0].id == "view.data:strategy" && d.strategy[0].checked && d.strategy[0].enabled);
  CHECK(d.strategy[0].shortcut == "⌥⌘1" && d.strategy[1].shortcut == "⌥⌘2");
  CHECK(d.strategy[1].title == "Strategy+EV" && !d.strategy[1].checked);
  CHECK(d.strategy[2].id == "view.data:strategy_react" && d.strategy[2].title == "S+R" && d.strategy[2].enabled);
  CHECK(d.strategy[3].id == "view.data:compare" && d.strategy[3].title == "Compare" && d.strategy[3].enabled);
  CHECK_EQ(d.seats.size(), size_t(3));
  CHECK(d.seats[0].label == "OOP (SB)" && d.seats[2].label == "IP (BTN)" && d.seats[1].seat == 1);
  for (const auto& r : d.seats) {
    CHECK_EQ(r.buttons.size(), size_t(3));
    CHECK(r.buttons[0].title == "Range" && r.buttons[1].title == "Eq" && r.buttons[2].title == "EV");
    CHECK(r.buttons[1].tip.rfind("Equity of " + r.label, 0) == 0);
    for (size_t k = 0; k < 3; ++k) CHECK(!r.buttons[k].checked && r.buttons[k].enabled);
  }
  CHECK(d.seats[2].buttons[2].id == "view.data:ev:2");
  {
    ScopedFeatureOverride blk(Feature::kBlockersView, true);
    const DataButtons full = data_buttons(v, seats, 1);
    for (const auto& r : full.seats) {
      CHECK_EQ(r.buttons.size(), size_t(4));
      CHECK(r.buttons[3].title == "Blockers" && r.buttons[3].enabled &&
            r.buttons[3].id == "view.data:blockers:" + std::to_string(r.seat));
    }
  }

  // EV of the actor (grid = actor): the actor's EV button is the checked one.
  v.mode = ViewMode::kEv;
  d = data_buttons(v, seats, 1);
  CHECK(d.seats[1].buttons[2].checked && !d.seats[0].buttons[2].checked && !d.strategy[0].checked);

  // The grid names the actor by its index: the same button is on (Workspace::is_on agrees, data_button_on).
  v.grid = {GridSelection::Kind::kSeat, 1};
  d = data_buttons(v, seats, 1);
  ViewState v_actor = v;
  v_actor.grid = {};
  CHECK(d.seats[1].buttons[2].checked && data_button_on(v, "view.data:ev:1", 1, 3) &&
        data_button_on(v_actor, "view.data:ev:1", 1, 3));
  // Strategy with the grid on a seat that does not act: Strategy is not on (the grid shows another seat).
  v.mode = ViewMode::kStrategy;
  v.grid = {GridSelection::Kind::kSeat, 2};
  d = data_buttons(v, seats, 1);
  CHECK(!d.strategy[0].checked && !data_button_on(v, "view.data:strategy", 1, 3));
  v.grid = {GridSelection::Kind::kSeat, 1};
  CHECK(data_buttons(v, seats, 1).strategy[0].checked && data_button_on(v, "view.data:strategy", 1, 3));
  CHECK(!data_button_on(v, "view.data:compare", 1, 3) && !data_button_on(v, "view.mode.strategy", 1, 3));
  v.mode = ViewMode::kEv;
  v.grid = {};

  // Applying a button: mode and grid seat at once; Strategy goes back to the actor; tab and units stay.
  v.tab = Tab::kBrowser;
  v.units = Units::kBigBlinds;
  const auto eq = data_button_view(v, "view.data:equity:2", 3);
  CHECK(eq && eq->mode == ViewMode::kEquity && eq->grid == (GridSelection{GridSelection::Kind::kSeat, 2}));
  CHECK(eq->tab == Tab::kBrowser && eq->units == Units::kBigBlinds);
  CHECK(data_buttons(*eq, seats, 1).seats[2].buttons[1].checked);
  const auto st = data_button_view(*eq, "view.data:strategy_ev", 3);
  CHECK(st && st->mode == ViewMode::kStrategyEv && st->grid.kind == GridSelection::Kind::kActor);
  const auto rg = data_button_view(v, "view.data:range:0", 3);
  CHECK(rg && rg->mode == ViewMode::kRange && rg->grid.seat == 0);
  const auto sr = data_button_view(v, "view.data:strategy_react", 3);
  CHECK(sr && sr->mode == ViewMode::kStrategyReact && sr->grid.kind == GridSelection::Kind::kActor);
  const auto cmp = data_button_view(v, "view.data:compare", 3);
  CHECK(cmp && cmp->mode == ViewMode::kCompareEv && cmp->grid.kind == GridSelection::Kind::kActor);
  for (const char* bad : {"view.data:ev:3", "view.data:ev:", "view.data:ev:x", "view.data:eqr:0", "view.mode.ev",
                          "view.data:ev:-1", "view.data:blockers:0"})
    CHECK(!data_button_view(v, bad, 3));
}

TEST(app_views_options) {
  // Options: refresh on click + U15 weight modes (Square size by weight, Normalize squares, Bar width by weight).
  Settings s;
  s.data.refresh_on_hover = true;
  std::vector<ViewOption> o = view_options(s);
  CHECK_EQ(o.size(), size_t(4));
  CHECK(o[0].id == "browser.option:refresh_on_click" && o[0].enabled && !o[0].checked);
  CHECK(o[0].title == "Update the tiles on click only" && !o[0].tip.empty());
  CHECK(o[1].title == "Square size by weight" && o[2].title == "Normalize squares" &&
        o[3].title == "Bar width by weight");
  for (size_t i = 1; i < o.size(); ++i)
    CHECK(o[i].enabled && !o[i].checked && o[i].tip.find("v0.2") == std::string::npos);
  s.data.refresh_on_hover = false;
  s.appearance.cell_fill = CellFill::kSquareSize;
  s.appearance.normalize_weights = true;
  const auto on = view_options(s);
  CHECK(on[0].checked && on[1].checked && on[2].checked && !on[3].checked);
  {
    ScopedFeatureOverride ov(Feature::kWeightModes, false);
    CHECK_EQ(view_options(s).size(), size_t(1));
  }
}

TEST(app_views_node_info) {
  // L2 node info box: heading, board cards, pot with each seat's chips in front on this street, stacks.
  const api::NavResult root = test::load_nav("nav_root");
  const NodeValues v = node_values(&root.node, NumberFormat{}, 0, true, Platform::kMac, root.line);
  CHECK(v.heading == "OOP (BB) Decision");
  CHECK(v.board_cards == (std::vector<int>{43, 38, 2}));
  // The root's committed 27 / 27 is the pre-spot share: nothing is in front on the flop yet.
  CHECK(v.pot_line == "Pot 55 (OOP 0 · IP 0)");
  CHECK(v.stacks_line == "Stacks OOP 975 · IP 975");
  // Without the line the per-seat part is left out rather than guessed.
  CHECK(node_values(&root.node, NumberFormat{}, 0, true).pot_line == "Pot 55");
  // X/B18: IP has bet 18 on the flop (committed 27 / 45 since the start of the hand).
  const api::NavResult bet = test::load_nav("nav_X_B18");
  CHECK(node_values(&bet.node, NumberFormat{}, -1, true, Platform::kMac, bet.line).pot_line ==
        "Pot 73 (OOP 0 · IP 18)");
  CHECK(street_chips(bet.line) == (std::vector<int64_t>{0, 18}));
  // The flop's chance node and the turn: the bets went into the pot, the new street has none in front.
  const api::NavResult turn = test::load_nav("nav_X_B18_C_D8d");
  const NodeValues t = node_values(&turn.node, NumberFormat{}, -1, true, Platform::kMac, turn.line);
  CHECK_EQ(t.board_cards.size(), size_t(4));
  CHECK(t.board_cards.back() == turn.node.header.board.back());
  CHECK(!t.heading.empty());
  CHECK(t.pot_line == "Pot 91 (OOP 0 · IP 0)");
  api::NodeHeaderVec to_chance(turn.line.begin(), turn.line.end() - 1);  // root .. X/B18/C (the deal)
  CHECK(to_chance.back().kind == api::NodeKind::kChance);
  CHECK(street_chips(to_chance) == (std::vector<int64_t>{0, 0}));
  // A bet on the turn counts from the deal: the turn's first node is the baseline, not the root.
  api::NodeHeaderVec turn_bet = turn.line;
  api::NodeHeader b = turn_bet.back();
  b.path += "/B30";
  b.committed = {45, 75};
  turn_bet.push_back(b);
  CHECK(street_chips(turn_bet) == (std::vector<int64_t>{0, 30}));
  CHECK(street_chips({}).empty());
}

TEST(app_views_heat_palettes) {
  const api::NavResult nav = test::load_nav("nav_root");
  GridOptions o;
  o.mode = ViewMode::kEv;
  // Standard: diverging around the range EV; the cells carry the heat colour over the full height.
  const GridModel g = build_grid(nav.node, o);
  const HeatScale s = value_scale(nav.node, o);
  CHECK(s.kind == HeatScale::Kind::kDiverging && s.palette == HeatScale::Palette::kStandard);
  int in_range = 0;
  for (const auto& c : g.cells) {
    if (c.state != CellState::kInRange) continue;
    ++in_range;
    CHECK_NEAR(c.fill, 1.0f, 1e-6f);
  }
  CHECK(in_range > 0);
  // Red–green heat: red -> yellow -> green from 0 to the pot; build_grid and the legend agree.
  o.palette.heat = HeatScale::Palette::kRedGreen;
  const HeatScale pio = value_scale(nav.node, o);
  CHECK(pio.palette == HeatScale::Palette::kRedGreen && pio.kind == HeatScale::Kind::kSequential);
  CHECK_NEAR(pio.lower, 0, 1e-12);
  CHECK_NEAR(pio.upper, double(nav.node.header.pot), 1e-9);
  CHECK(pio.color_at(0).hex() == "#EC2627" && pio.color_at(1).hex() == "#2AB44C");
  const GridModel gp = build_grid(nav.node, o);
  const auto agg = class_grid(nav.node, gp.seat);
  for (int k = 0; k < kNumClasses; ++k)
    if (gp.cells[size_t(k)].state == CellState::kInRange && agg[size_t(k)].ev)
      CHECK(gp.cells[size_t(k)].background == pio.color(*agg[size_t(k)].ev));
  const HeatLegend l = heat_legend(pio, ViewMode::kEv, NumberFormat{}, double(nav.node.header.pot));
  CHECK(l.low == "0.00" && l.mid.empty());
  // Equity under red–green heat: 0..100%. The Range view takes the grey -> yellow range scale with it
  // (ux_tokens.md decision 6), in the grid and the legend alike; under the standard heat the sequential map.
  o.mode = ViewMode::kEquity;
  CHECK_NEAR(value_scale(nav.node, o).upper, 1.0, 1e-12);
  o.mode = ViewMode::kRange;
  const HeatScale yr = value_scale(nav.node, o);
  CHECK(yr.palette == HeatScale::Palette::kYellowRange);
  CHECK(yr.color_at(0).hex() == "#999999" && yr.color_at(1).hex() == "#FFFF00");
  const GridModel gr = build_grid(nav.node, o);
  const auto ragg = class_grid(nav.node, gr.seat);
  for (int k = 0; k < kNumClasses; ++k)
    if (gr.cells[size_t(k)].state == CellState::kInRange)
      CHECK(gr.cells[size_t(k)].background == yr.color(ragg[size_t(k)].weight));
  o.palette.heat = HeatScale::Palette::kStandard;
  CHECK(value_scale(nav.node, o).palette == HeatScale::Palette::kStandard);
  // Strategy views keep the range-height fill (C6 §5): below the root, part of the range has gone.
  const api::NavResult deeper = test::load_nav("nav_X_B18");
  o.mode = ViewMode::kStrategy;
  bool partial = false;
  for (const auto& c : build_grid(deeper.node, o).cells) partial |= c.state == CellState::kInRange && c.fill < 0.99f;
  CHECK(partial);
  o.mode = ViewMode::kEv;
  for (const auto& c : build_grid(deeper.node, o).cells)
    if (c.state == CellState::kInRange) CHECK_NEAR(c.fill, 1.0f, 1e-6f);
}

TEST(app_views_palette_presets_reach_the_grid) {
  // §2.13: the classic and the Okabe-Ito presets colour the same action the same way at every node.
  const api::NavResult nav = test::load_nav("nav_root");
  GridOptions o;
  const GridModel classic = build_grid(nav.node, o);
  o.palette.preset = PalettePreset::kColourBlind;
  const GridModel cb = build_grid(nav.node, o);
  CHECK_EQ(classic.actions.size(), cb.actions.size());
  for (size_t i = 0; i < cb.actions.size(); ++i) {
    const auto& a = nav.node.header.actions[size_t(cb.actions[i].action)];
    CHECK(classic.actions[i].color == ActionPalette{}.color(ActionPalette::key(a)));
    CHECK(cb.actions[i].color == o.palette.color(ActionPalette::key(a)));
    CHECK(!(cb.actions[i].color == classic.actions[i].color));
  }
  // Check is #3DA35D classic, #009E73 Okabe-Ito (gui.md §2.13).
  for (size_t i = 0; i < cb.actions.size(); ++i)
    if (nav.node.header.actions[size_t(cb.actions[i].action)].kind == api::ActionKind::kCheck) {
      CHECK(classic.actions[i].color.hex() == "#3DA35D");
      CHECK(cb.actions[i].color.hex() == "#009E73");
    }
}

TEST(app_views_board_cards_and_link) {
  // The turn of X/B18/C/D8d was dealt by the line's chance box; the flop cards are the spot's own.
  const api::NavResult turn = test::load_nav("nav_X_B18_C_D8d");
  LineOptions lo;
  lo.seats = turn.node.seats;
  const std::vector<LineBox> line = build_line(turn.line, lo);
  const std::vector<int> board(turn.node.header.board.begin(), turn.node.header.board.end());
  const std::vector<int> boxes = board_card_boxes(board, line);
  CHECK_EQ(boxes.size(), size_t(4));
  CHECK(boxes[0] == -1 && boxes[1] == -1 && boxes[2] == -1);
  CHECK(boxes[3] >= 0 && line[size_t(boxes[3])].kind == LineBox::Kind::kChance);
  // The node link: percent-encoded values; none without a solution id.
  CHECK(node_link("", "x.isol", "X") == "");
  CHECK(node_link("abc123", "My Spot.isol", "X/B18/C/D8d") ==
        "isolver://open?sol=abc123&file=My%20Spot.isol&path=X/B18/C/D8d");
  CHECK(node_link("abc", "", "") == "isolver://open?sol=abc&path=-");
  // The suit filter's rows follow the hand size (hold'em 2, PLO 4).
  CHECK(suit_filter_rows(kHoldemHandCards) == std::vector<std::string>({"1st card", "2nd card"}));
  CHECK_EQ(suit_filter_rows(4).size(), size_t(4));
}
