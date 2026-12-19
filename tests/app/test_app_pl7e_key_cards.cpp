// PL7e-1 (docs/design/pl7e.md §2, plo_ui.md §4.7): the Key cards hand view.
// * Cell <-> card mapping (ranks A..2 across, suits ♠ ♥ ♦ ♣ down), row keys, filter texts, the corner's text and
//   chosen action.
// * build_key_cards_grid on a hand-made page (variant-neutral: a 2-card page builds the same way).
// * PloBrowserState's fourth layout on hu_postflop_omaha_stub: 52 cells, board cards dead, the overlapping rows
//   (each hand in its 4 card rows), hover / pin through `within = holds:<card>`, the filter texts the menu applies,
//   the action filter moving the corner, value views, Copy row (TSV), drill-down, postflop only.
// * One real hu_postflop_omaha turn spot (small ranges: well under 300 MB).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "app/browser_model.hpp"
#include "app/cards.hpp"
#include "app/filter_set.hpp"
#include "app/key_cards.hpp"
#include "app/live_seats.hpp"
#include "app/pk_cards.hpp"
#include "app/plo_browser.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

namespace {

// `small`: ranges of a few hundred hands each (the real engine's turn solve stays far below 300 MB).
std::string plo4_turn_spot(bool small = false) {
  const std::string bb = small ? "AAQ*,KKJ*,QQT*" : "AA**,KK**,QQ**,JT98";
  const std::string btn = small ? "AAJ*,KKT*,JJ9*" : "AA**,KK**,JJ**,T987";
  return R"({
    "schema": "gs.spot/2",
    "game": {"variant": "plo4", "limit": "pl", "chip_unit": 1, "bb": 2},
    "start": {"street": "turn", "board": "Kh7d2c9s", "pot": 20},
    "seats": [
      {"id": "BB", "stack": 90, "committed": 10, "range": ")" + bb + R"("},
      {"id": "BTN", "stack": 90, "committed": 10, "range": ")" + btn + R"("}
    ],
    "tree": {
      "kind": "sizes",
      "sizes": {
        "turn": [{"seat": "BB", "bet": "75%", "raise": "pot"}, {"seat": "BTN", "bet": "75%", "raise": "pot"}],
        "river": [{"seat": "BB", "bet": "75%", "raise": "pot"}, {"seat": "BTN", "bet": "75%", "raise": "pot"}]
      }
    }
  })";
}

api::Progress wait_state(api::Job& job, api::JobState want, double timeout_s = 60.0) {
  const auto t0 = std::chrono::steady_clock::now();
  for (;;) {
    api::Progress p = job.progress(0);
    if (p.state == want || p.state == api::JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > timeout_s) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

struct Solved {
  api::Job* job = nullptr;
  SolutionRef sol;
  Solved() = default;
  Solved(const Solved&) = delete;
  Solved& operator=(const Solved&) = delete;
  ~Solved() {
    sol.reset();
    if (job) gs_api_job_release(job);
  }
};

void solve(Solved& out, const char* engine, int iterations, int threads = 1, bool small = false) {
  api::Status st;
  out.job = api::job_create(engine, st);
  if (!out.job || !st.ok()) return;
  api::EngineOptions eo{engine, threads, api::Performance::kBalanced, "{}"};
  if (!out.job->build(plo4_turn_spot(small), eo).ok()) return;
  if (wait_state(*out.job, api::JobState::kReady).state != api::JobState::kReady) return;
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = uint32_t(iterations);
  if (!out.job->go(t).ok()) return;
  if (wait_state(*out.job, api::JobState::kFinished).state != api::JobState::kFinished) return;
  out.sol = SolutionRef(out.job->solution(), gs_api_solution_release);
}

int card_of(const char* s) { return *parse_card(s); }

// Every check on a key-cards grid that holds for any postflop node with a page from query_hands.
void check_grid_invariants(const GridModel& g, const api::NodeView& node, const api::HandTablePage& page) {
  CHECK_EQ(g.columns, kKeyCardColumns);
  CHECK_EQ(g.cells.size(), size_t(kKeyCardCells));
  CHECK_EQ(g.cell_keys.size(), size_t(kKeyCardCells));
  CHECK_EQ(g.row_labels.size(), size_t(4));
  CHECK_EQ(g.col_labels.size(), size_t(13));
  CHECK(g.col_labels.front() == "A" && g.col_labels.back() == "2");
  CHECK(g.row_labels[0] == suit_symbol(3) && g.row_labels[3] == suit_symbol(0));
  const CardMask dead = board_mask(node.header.board);
  uint64_t held = 0;
  for (int k = 0; k < kKeyCardCells; ++k) {
    const int card = key_card_of_cell(k);
    const GridCell& c = g.cells[size_t(k)];
    CHECK(c.label == card_face(card));
    if ((dead >> card) & 1u) {
      CHECK(c.state == CellState::kBlocked);
      CHECK(g.cell_keys[size_t(k)].empty());
      continue;
    }
    CHECK(c.state != CellState::kBlocked);
    if (c.state == CellState::kInRange) CHECK(g.cell_keys[size_t(k)] == key_card_row_key(card));
  }
  for (const auto& r : page.rows) {
    CHECK(!((dead >> r.order) & 1u));
    held += r.hands;
  }
  CHECK_EQ(held, uint64_t(node.hand_space.cards) * page.totals.hands);
}

}  // namespace

TEST(app_pl7e_key_cards_mapping_and_texts) {
  // Ranks A..2 across, suits ♠ ♥ ♦ ♣ down.
  CHECK_EQ(key_card_cell(card_of("As")), 0);
  CHECK_EQ(key_card_cell(card_of("2s")), 12);
  CHECK_EQ(key_card_cell(card_of("Ah")), 13);
  CHECK_EQ(key_card_cell(card_of("Kd")), 27);
  CHECK_EQ(key_card_cell(card_of("2c")), 51);
  CHECK_EQ(key_card_cell(-1), -1);
  CHECK_EQ(key_card_cell(52), -1);
  CHECK_EQ(key_card_of_cell(52), -1);
  for (int c = 0; c < kNumCards; ++c) CHECK_EQ(key_card_of_cell(key_card_cell(c)), c);
  CHECK(key_card_row_key(card_of("Ah")) == "holds:Ah");
  CHECK(key_card_of_key("holds:Ah") == card_of("Ah"));
  CHECK(key_card_of_key("made:set/holds:Td") == card_of("Td"));
  CHECK(!key_card_of_key("holds:Ah/made:set"));
  CHECK(!key_card_of_key("top2s:AK"));
  CHECK(key_card_tip(card_of("Ah")) == "Hands holding " + card_face(card_of("Ah")));
  // Filter texts (PL2 hand syntax; K - 1 wildcards: nothing assumes 4 cards).
  CHECK(key_card_filter_text(card_of("Ah"), 4, true) == "{Ah***}");
  CHECK(key_card_filter_text(card_of("Ah"), 4, false) == "!{Ah***}");
  CHECK(key_card_filter_text(card_of("7c"), 5, true) == "{7c****}");
  CHECK(key_card_filter_text(card_of("7c"), 2, true) == "{7c*}");
  CHECK(key_card_filter_text(-1, 4, true).empty());
  // Every text parses as a PLO filter.
  for (const char* v : {"plo4", "plo5", "plo6"}) {
    const int k = hand_cards_for_variant(v);
    CHECK(api::check_hand_filter(v, key_card_filter_text(card_of("Ah"), k, true)).status.ok());
    CHECK(api::check_hand_filter(v, key_card_filter_text(card_of("Ah"), k, false)).status.ok());
  }
  // ⌘-click / the menu: the card's clause ANDed to the shown expression, once.
  {
    const FilterSet f1 = with_key_card({}, card_of("Ah"), 4, true, "plo4");
    CHECK(f1.typed == "{Ah***}" && f1.picks.empty());
    CHECK(with_key_card(f1, card_of("Ah"), 4, true, "plo4") == f1);
    const FilterSet f2 = with_key_card(with_typed({}, "AA** "), card_of("Kd"), 4, false, "plo4");
    CHECK(f2.typed == "(AA**) && !{Kd***}");
    CHECK(with_key_card(f2, card_of("Kd"), 4, false, "plo4") == f2);
    CHECK(plo_filter_text(f2, "plo4").error.empty());
    FilterSet picked = toggled_pick({}, "made:top_set", false);
    const FilterSet f3 = with_key_card(picked, card_of("Ah"), 4, true, "plo4");
    CHECK(f3.picks.empty());
    CHECK(f3.typed.find("{Ah***}") != std::string::npos && f3.typed.front() == '(');
    CHECK(plo_filter_text(f3, "plo4").error.empty());
    CHECK(with_key_card({}, -1, 4, true, "plo4") == FilterSet{});
  }
  // The corner's points text.
  CHECK(signed_points_text(0.123) == "+12");
  CHECK(signed_points_text(-0.04) == "\xE2\x88\x92" "4");
  CHECK(signed_points_text(0.001) == "0");
  CHECK(signed_points_text(-0.004) == "0");
  // Breadcrumb / chain labels of the key.
  CHECK(format_within_segment("holds:Ah") == "Holding " + card_face(card_of("Ah")));
  CHECK(group_key_label("holds") == "Key card");
}

TEST(app_pl7e_key_cards_corner_actions) {
  api::NodeView n;
  n.header.actions.resize(3);
  n.header.actions[0].kind = api::ActionKind::kCheck;
  n.header.actions[0].token = "X";
  n.header.actions[1].kind = api::ActionKind::kBet;
  n.header.actions[1].street_to = 10;
  n.header.actions[1].token = "B10";
  n.header.actions[1].pot_fraction = 0.33;
  n.header.actions[2].kind = api::ActionKind::kBet;
  n.header.actions[2].street_to = 30;
  n.header.actions[2].token = "B30";
  n.header.actions[2].pot_fraction = 1.0;
  // No action filter: the most aggressive action (the largest bet).
  CHECK(key_cards_corner_actions(n, {}) == std::vector<int>{2});
  // The action filter's actions (deduplicated, out-of-range dropped).
  CHECK(key_cards_corner_actions(n, {1}) == std::vector<int>{1});
  CHECK(key_cards_corner_actions(n, {0, 1, 1, 7}) == (std::vector<int>{0, 1}));
  api::NodeView none;
  CHECK(key_cards_corner_actions(none, {}).empty());
}

// A hand-made page: the grid is a function of rows and totals only (no variant, no card count).
TEST(app_pl7e_key_cards_grid_from_page) {
  api::NodeView n;
  n.status = {};
  n.header.street = api::Street::kFlop;
  n.header.actor = 0;
  n.header.pot = 100;
  n.header.board = {card_of("Kh"), card_of("7d"), card_of("2c")};
  n.hand_space = {"nlhe", 2, 1326, "combo"};
  n.seats.resize(2);
  n.header.actions.resize(2);
  n.header.actions[0].kind = api::ActionKind::kCheck;
  n.header.actions[0].token = "X";
  n.header.actions[1].kind = api::ActionKind::kBet;
  n.header.actions[1].street_to = 50;
  n.header.actions[1].token = "B50";
  n.header.actions[1].pot_fraction = 0.5;
  api::HandTablePage p;
  p.available = uint32_t(api::HandTableField::kFreq) | uint32_t(api::HandTableField::kEv);
  p.overlapping = true;
  p.totals.hands = 10;
  p.totals.reach = 10;
  p.totals.combos = 10;
  p.totals.freq = {0.6, 0.4};
  p.totals.ev = 20;
  auto row = [](int card, uint32_t hands, double bet, double ev) {
    api::HandTableRow r;
    r.key = "holds:" + card_name(card);
    r.order = uint64_t(card);
    r.hands = hands;
    r.reach = hands;
    r.combos = hands;
    r.freq = {1.0 - bet, bet};
    r.ev = ev;
    return r;
  };
  p.rows = {row(card_of("Ah"), 4, 0.52, 30), row(card_of("2s"), 3, 0.36, 10), row(card_of("Qc"), 2, 0.4, 20)};
  GridOptions o;
  o.mode = ViewMode::kStrategy;
  const KeyCardsGrid kg = build_key_cards_grid(n, p, o, 0);
  const GridModel& g = kg.grid;
  CHECK_EQ(g.cells.size(), size_t(52));
  CHECK(g.actor_shown);
  CHECK(kg.corner_actions == std::vector<int>{1});
  const GridCell& ah = g.cells[size_t(key_card_cell(card_of("Ah")))];
  CHECK(ah.state == CellState::kInRange);
  CHECK(ah.corner == "+12");  // 52% vs 40%
  CHECK(g.cells[size_t(key_card_cell(card_of("2s")))].corner == "\xE2\x88\x92" "4");
  CHECK(g.cells[size_t(key_card_cell(card_of("Qc")))].corner == "0");
  CHECK(g.cells[size_t(key_card_cell(card_of("Kh")))].state == CellState::kBlocked);
  CHECK(g.cells[size_t(key_card_cell(card_of("Jd")))].state == CellState::kNotInRange);
  CHECK(g.cell_keys[size_t(key_card_cell(card_of("Ah")))] == "holds:Ah");
  CHECK(g.cell_tips[size_t(key_card_cell(card_of("Ah")))] == key_card_tip(card_of("Ah")));
  CHECK(g.cell_tips[size_t(key_card_cell(card_of("Kh")))] == card_face(card_of("Kh")));
  int banded = 0;
  for (const auto& b : g.bands) banded += b.cell == key_card_cell(card_of("Ah"));
  CHECK_EQ(banded, 2);
  // The action filter on check: the corner follows it.
  const KeyCardsGrid kx = build_key_cards_grid(n, p, o, 0, {0});
  CHECK(kx.grid.cells[size_t(key_card_cell(card_of("Ah")))].corner == "\xE2\x88\x92" "12");
  // EV view: the change of the mean EV, in the format's units (chips here); a heat scale for the legend.
  o.mode = ViewMode::kEv;
  const KeyCardsGrid ke = build_key_cards_grid(n, p, o, 0);
  const std::string ev_corner = ke.grid.cells[size_t(key_card_cell(card_of("Ah")))].corner;
  CHECK(!ev_corner.empty() && ev_corner.front() == '+');
  CHECK(ev_corner == signed_ev_text(o.format, 10.0, 100.0));
  CHECK(ke.grid.bands.empty());
  // A seat that does not act: its share of the range in the corner.
  o.mode = ViewMode::kStrategy;
  const KeyCardsGrid k1 = build_key_cards_grid(n, p, o, 1);
  CHECK(!k1.grid.actor_shown);
  CHECK(k1.grid.cells[size_t(key_card_cell(card_of("Ah")))].corner == NumberFormat::percent(0.4, 1));
  // The model keeps the page: Copy row, row_for_cell, rederive.
  KeyCardsModel m;
  CHECK(m.grid().cells.empty() && !m.has_page());
  m.set_page(n, p, o, 0, {});
  CHECK(m.has_page() && m.grid().cells.size() == 52);
  CHECK(m.row_for_cell(key_card_cell(card_of("Ah"))) != nullptr);
  CHECK(m.row_for_cell(key_card_cell(card_of("Kh"))) == nullptr);
  const std::string tsv = m.row_tsv(key_card_cell(card_of("Ah")), n, o);
  CHECK(tsv.rfind("Card\t%Range\tHands\t", 0) == 0);
  CHECK(tsv.find("\nAh\t40.0%\t4\t") != std::string::npos);
  CHECK(std::count(tsv.begin(), tsv.end(), '\n') == 2);
  CHECK(m.row_tsv(key_card_cell(card_of("Jd")), n, o).empty());
  m.rederive(n, o, 0, {0});
  CHECK(m.grid().cells[size_t(key_card_cell(card_of("Ah")))].corner == "\xE2\x88\x92" "12");
  m.clear();
  CHECK(!m.has_page());
}

TEST(app_pl7e_key_cards_stub_browser) {
  Solved s;
  solve(s, "hu_postflop_omaha_stub", 2);
  CHECK(bool(s.sol));
  if (!s.sol) return;
  const api::Capabilities caps = s.sol->capabilities();
  const api::NodeView nv = s.sol->node({"-", api::kStrategy | api::kEquity | api::kValues});
  CHECK(nv.status.ok());
  CHECK(postflop_node(nv));
  CHECK_EQ(nv.header.board.size(), size_t(4));

  GridOptions o;
  PloBrowserState st;
  st.sync_node("stub", nv, &caps, o, "", false);
  CHECK(plo_layout_available(PloHandLayout::kKeyCards, nv));
  CHECK(st.set_layout(PloHandLayout::kKeyCards));
  CHECK(st.layout() == PloHandLayout::kKeyCards);
  CHECK(st.run_sync(*s.sol) > 0);
  CHECK(st.key_cards().has_page());
  const GridModel& g = st.key_cards().grid();
  CHECK(&st.active_grid() == &g);
  check_grid_invariants(g, nv, *st.key_cards().page());
  CHECK(g.actor_shown);
  CHECK(g.title.find("Key cards") != std::string::npos);
  // Strategy corners: signed points (or "0").
  int in_range = 0;
  for (const auto& c : g.cells) {
    if (c.state != CellState::kInRange) continue;
    ++in_range;
    CHECK(!c.corner.empty());
    CHECK(c.corner == "0" || c.corner[0] == '+' || c.corner.rfind("\xE2\x88\x92", 0) == 0);
  }
  CHECK(in_range > 0);

  // Hover lists the card's hands (the Hands tab and tiles query within = holds:<card>); pin keeps them.
  int ace = -1;
  for (int k = 0; k < kKeyCardCells; ++k)
    if (g.cells[size_t(k)].state == CellState::kInRange && card_rank(key_card_of_cell(k)) == 12) {
      ace = k;
      break;
    }
  CHECK(ace >= 0);
  if (ace < 0) return;
  const std::string key = g.cell_keys[size_t(ace)];
  // A copy: the model's page (and so the row) is replaced whenever the grid re-queries below.
  const api::HandTableRow* row_ptr = st.key_cards().row_for_cell(ace);
  CHECK(row_ptr != nullptr);
  const std::optional<api::HandTableRow> row_copy =
      row_ptr ? std::optional<api::HandTableRow>(*row_ptr) : std::nullopt;
  const api::HandTableRow* row = row_copy ? &*row_copy : nullptr;
  st.set_hovered(key, g.cell_tips[size_t(ace)], false);
  CHECK(st.run_sync(*s.sol) > 0);
  CHECK(st.detail_within() == key);
  CHECK(row && st.hands_page().total_hands == row->hands);
  const std::string face = card_face(key_card_of_cell(ace));
  const std::string name = card_name(key_card_of_cell(ace));
  for (const auto& t : st.hover_tiles().tiles) {
    CHECK_EQ(t.cards.size(), size_t(4));
    CHECK(std::find(t.cards.begin(), t.cards.end(), key_card_of_cell(ace)) != t.cards.end());
  }
  st.set_pinned(key, g.cell_tips[size_t(ace)], false);
  st.set_hovered("", "", false);
  st.run_sync(*s.sol);
  CHECK(st.detail_within() == key && st.pinned_key() == key);
  st.clear_pin();

  // The menu's filters ("Filter to hands holding / without"): the filtered totals match the row.
  const std::string with = key_card_filter_text(key_card_of_cell(ace), 4, true);
  const std::string without = key_card_filter_text(key_card_of_cell(ace), 4, false);
  api::HandTableQuery q = key_cards_query(nv.header.path, st.seat(), with, uint32_t(api::HandTableField::kFreq));
  const api::HandTablePage pw = s.sol->query_hands(q);
  CHECK(pw.status.ok());
  CHECK(row && pw.totals.hands == row->hands);
  q.filter = without;
  const api::HandTablePage pn = s.sol->query_hands(q);
  CHECK(pn.status.ok());
  CHECK(row && pn.totals.hands + row->hands == st.key_cards().page()->totals.hands);
  for (const auto& r : pn.rows) CHECK(r.order != uint64_t(key_card_of_cell(ace)));  // nobody holds it now
  // Under the filter the browser re-queries: the card's cell holds every filtered hand.
  st.sync_node("stub", nv, &caps, o, with, false);
  CHECK(st.run_sync(*s.sol) > 0);
  const api::HandTableRow* only = st.key_cards().row_for_cell(ace);
  CHECK(only && st.key_cards().page()->totals.hands == only->hands);
  st.sync_node("stub", nv, &caps, o, "", false);
  st.run_sync(*s.sol);

  // The action filter moves the corner to that action.
  const std::string before = st.key_cards().grid().cells[size_t(ace)].corner;
  const std::vector<int> corner0 = st.key_cards().corner_actions();
  CHECK_EQ(corner0.size(), size_t(1));
  const int other = corner0[0] == 0 ? 1 : 0;
  st.set_action_filter({other});
  CHECK(st.key_cards().corner_actions() == std::vector<int>{other});
  if (nv.header.actions.size() == 2) {
    // Two actions: the other action's change is the negation.
    const std::string after = st.key_cards().grid().cells[size_t(ace)].corner;
    if (before == "0")
      CHECK(after == "0");
    else if (before[0] == '+')
      CHECK(after == "\xE2\x88\x92" + before.substr(1));
    else
      CHECK(after == "+" + before.substr(3));
  }
  st.set_action_filter({});

  // Copy row (TSV).
  const std::string tsv = st.key_cards().row_tsv(ace, nv, o);
  CHECK(tsv.find("\n" + name + "\t") != std::string::npos);

  // Value view: heat, the change of the mean in the corner.
  o.mode = ViewMode::kEquity;
  st.sync_node("stub", nv, &caps, o, "", false);
  st.run_sync(*s.sol);
  const GridModel& ge = st.key_cards().grid();
  CHECK(ge.bands.empty());
  int heat = 0;
  for (const auto& c : ge.cells)
    if (c.state == CellState::kInRange && !c.corner.empty() && c.corner != "–") ++heat;
  CHECK(heat > 0);

  // Drill-down (Return / double-click): Classes scoped to the card.
  st.drill_into(key, PloHandLayout::kKeyCards);
  CHECK(st.layout() == PloHandLayout::kClasses);
  CHECK(st.root_within() == key);
  CHECK(st.breadcrumb().back().label == "Holding " + face);
  CHECK(st.run_sync(*s.sol) > 0);
  CHECK(st.table().totals().has_value() && row && st.table().totals()->hands == row->hands);

  // Preflop nodes have no Key cards tab.
  api::NodeView pf = nv;
  pf.header.street = api::Street::kPreflop;
  pf.header.board.clear();
  CHECK(!plo_layout_available(PloHandLayout::kKeyCards, pf));
}

// The real engine, a small turn spot (a few hundred hands a seat: well under the 300 MB CI budget).
TEST(app_pl7e_key_cards_real_omaha_turn) {
  Solved s;
  solve(s, "hu_postflop_omaha", 4, 2, true);
  CHECK(bool(s.sol));
  if (!s.sol) return;
  const api::Capabilities caps = s.sol->capabilities();
  const api::NodeView nv = s.sol->node({"-", api::kStrategy});
  CHECK(nv.status.ok() && nv.hand_space.cards == 4);
  GridOptions o;
  PloBrowserState st;
  st.sync_node("real", nv, &caps, o, "", false);
  CHECK(st.set_layout(PloHandLayout::kKeyCards));
  CHECK(st.run_sync(*s.sol) > 0);
  CHECK(st.key_cards().has_page());
  if (!st.key_cards().has_page()) return;
  const api::HandTablePage& p = *st.key_cards().page();
  CHECK(p.status.ok() && p.overlapping);
  check_grid_invariants(st.key_cards().grid(), nv, p);
  // Per-card frequency: reach-weighted mean of the card's hands; the four suits of a rank sum (with
  // multiplicity) to the rank's share, so the reach of all rows is 4 x the range's reach.
  double reach = 0;
  for (const auto& r : p.rows) reach += r.reach;
  CHECK_NEAR(reach, 4.0 * p.totals.reach, 1e-6 * std::max(1.0, p.totals.reach));
  // The non-acting seat (seat options): its share of the range in the corner.
  o.seat = nv.header.actor == 0 ? 1 : 0;
  st.sync_node("real", nv, &caps, o, "", false);
  st.run_sync(*s.sol);
  CHECK(!st.key_cards().grid().actor_shown);
  for (const auto& c : st.key_cards().grid().cells)
    if (c.state == CellState::kInRange) CHECK(c.corner.find('%') != std::string::npos);
}

// The action filter names one node's actions: navigating drops it (as the Browser's chips do), so the corner goes
// back to the most aggressive action of the new node and the Classes table leaves the action_reach sort.
TEST(app_pl7e_key_cards_action_filter_follows_navigation) {
  Solved s;
  solve(s, "hu_postflop_omaha_stub", 2);
  CHECK(bool(s.sol));
  if (!s.sol) return;
  const api::Capabilities caps = s.sol->capabilities();
  const uint32_t f = api::kStrategy | api::kEquity | api::kValues;
  const api::NodeView root = s.sol->node({"-", f});
  CHECK(root.status.ok());
  CHECK(root.header.actions.size() >= 2);
  if (root.header.actions.size() < 2) return;

  GridOptions o;
  PloBrowserState st;
  st.sync_node("stub", root, &caps, o, "", false);
  CHECK(st.set_layout(PloHandLayout::kKeyCards));
  CHECK(st.run_sync(*s.sol) > 0);
  const std::vector<int> def = key_cards_corner_actions(root, {});
  CHECK(st.key_cards().corner_actions() == def);
  CHECK_EQ(def.size(), size_t(1));
  const int other = def[0] == 0 ? 1 : 0;
  const std::string sort_before = st.sort_key();
  st.set_action_filter({other});
  CHECK(st.action_filter() == ActionFilter{other});
  CHECK(st.key_cards().corner_actions() == std::vector<int>{other});
  CHECK(st.sort_key() == "action_reach:" + std::to_string(other));

  // Same node again (a values refresh): the filter stays.
  st.sync_node("stub", root, &caps, o, "", false);
  CHECK(st.action_filter() == ActionFilter{other});

  // Navigate to the most aggressive action's child (a decision node facing the bet).
  const api::NodeView child = s.sol->node({root.header.actions[size_t(def[0])].token, f});
  CHECK(child.status.ok());
  if (!child.status.ok()) return;
  CHECK(child.header.path != root.header.path);
  st.sync_node("stub", child, &caps, o, "", false);
  CHECK(st.action_filter().empty());
  CHECK(st.sort_key() == sort_before);
  if (postflop_node(child) && child.header.actor >= 0 && !child.header.actions.empty()) {
    CHECK(st.layout() == PloHandLayout::kKeyCards);
    CHECK(st.run_sync(*s.sol) > 0);
    CHECK(st.key_cards().has_page());
    CHECK(st.key_cards().corner_actions() == key_cards_corner_actions(child, {}));
  }

  // Back at the root: still no filter, the corner is the default again.
  st.sync_node("stub", root, &caps, o, "", false);
  CHECK(st.action_filter().empty());
  st.run_sync(*s.sol);
  CHECK(st.key_cards().corner_actions() == def);
}
