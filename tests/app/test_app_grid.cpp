// C3' hand math and grid model over the C7 fixtures (tests/fixtures/api): class aggregates, range summaries
// equal to the engine's NodeView aggregates (C5), bands, view-state codec.
#include <cmath>

#include "app/grid_model.hpp"
#include "app/hand_math.hpp"
#include "app/view_state.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

TEST(app_hand_math_summary_matches_engine) {
  for (const char* name : {"nav_root", "nav_X_B18", "nav_X_B18_C_D8d"}) {
    const api::NavResult nav = test::load_nav(name);
    const api::NodeView& n = nav.node;
    CHECK(n.status.ok());
    for (int seat = 0; seat < 2; ++seat) {
      const RangeSummary s = range_summary(n, seat);
      CHECK_NEAR(s.combos, n.seat_combos[size_t(seat)], 1e-3 * std::max(1.0, s.combos));
      if (s.ev && !n.seat_ev.empty()) CHECK_NEAR(*s.ev, n.seat_ev[size_t(seat)], 2e-3);
      if (s.equity && !n.seat_equity.empty()) CHECK_NEAR(*s.equity, n.seat_equity[size_t(seat)], 2e-4);
      if (seat == n.header.actor) {
        CHECK_EQ(s.action_freq.size(), n.header.actions.size());
        for (size_t a = 0; a < s.action_freq.size(); ++a) {
          CHECK_NEAR(s.action_freq[a], n.action_freq[a], 1e-4);
          CHECK_NEAR(s.action_combos[a], n.action_combos[a], 1e-2);
          if (!s.action_ev.empty() && !n.action_ev_avg.empty())
            CHECK_NEAR(s.action_ev[a], n.action_ev_avg[a], 2e-3);
        }
      }
    }
  }
}

TEST(app_hand_math_class_grid) {
  const api::NavResult nav = test::load_nav("nav_root");
  const api::NodeView& n = nav.node;
  const int actor = n.header.actor;
  const auto grid = class_grid(n, actor);
  CHECK_EQ(grid.size(), size_t(kNumClasses));
  double combos = 0;
  for (const auto& a : grid) {
    combos += a.combos;
    CHECK(a.weight >= 0 && a.weight <= 1);
    if (!a.in_range()) continue;
    double sum = 0;
    for (const double m : a.mix) sum += m;
    CHECK_NEAR(sum, 1.0, 1e-4);
  }
  CHECK_NEAR(combos, range_summary(n, actor).combos, 1e-6 * combos);
  // QsJh2h: QQ has 3 live combos, no class is fully blocked on the flop.
  CHECK_EQ(grid[size_t(class_at(2, 2))].live_combos, 3);
  for (const auto& a : grid) CHECK(!a.blocked());
  // Combo detail of AKs: 4 rows, AsKs and KsQs-style blockers marked.
  const ClassDetail d = class_detail(n, actor, class_at(0, 1));
  CHECK_EQ(d.rows.size(), size_t(4));
  int blocked = 0;
  for (const auto& r : d.rows) blocked += r.state == ComboRow::State::kBoardBlocked;
  CHECK_EQ(blocked, 0);
  const ClassDetail qj = class_detail(n, actor, class_at(2, 3));  // QJs: QsJs and QhJh blocked
  blocked = 0;
  for (const auto& r : qj.rows) blocked += r.state == ComboRow::State::kBoardBlocked;
  CHECK_EQ(blocked, 2);
}

TEST(app_hand_math_matchups_inclusion_exclusion) {
  const api::NavResult nav = test::load_nav("nav_root");
  const api::NodeView& n = nav.node;
  const float* opp = hand_row(n.reach, 1);
  const CardMask board = board_mask(n.header.board);
  const auto m = matchups(opp, board);
  for (int c : {0, 100, 700, 1325}) {  // brute force at a few combos
    double want = 0;
    if (!(combo_mask(c) & board))
      for (int o = 0; o < kNumCombos; ++o)
        if (!(combo_mask(o) & combo_mask(c))) want += opp[o];
    CHECK_NEAR(m[size_t(c)], want, 1e-3);
  }
}

TEST(app_grid_model_strategy_bands) {
  const api::NavResult nav = test::load_nav("nav_root");
  GridOptions o;
  const GridModel g = build_grid(nav.node, o);
  CHECK_EQ(g.cells.size(), size_t(kNumClasses));
  CHECK(g.actor_shown);
  CHECK_EQ(g.seat, nav.node.header.actor);
  CHECK_EQ(g.actions.size(), nav.node.header.actions.size());
  CHECK(g.actions[0].label.rfind("Bet 18", 0) == 0);  // aggressive first
  // Browser follow-up: the box carries the size in % of the pot (18 into 55), and its hover line the combos,
  // the frequency and the matchup-weighted ("real") frequency, as the reference product's 3.8 action boxes.
  CHECK(g.actions[0].label == "Bet 18 (32.7%)");
  {
    const std::string h = action_hover_text(g.actions[0]);
    CHECK(h.rfind("Bet 18 (32.7%)  ", 0) == 0 && h.find(" combos (") != std::string::npos);
    CHECK(h.find("%)") != std::string::npos);
    // U15 / E2b: real (matchup-weighted) frequency is always computed when opponent reach or matchups exist.
    CHECK((h.find("  ·  real ") != std::string::npos) == g.actions[0].freq_real.has_value());
    CHECK(g.actions[0].freq_real.has_value());
    ActionChip c = g.actions[0];
    c.combos = 242.94;
    c.freq = 0.61084;
    c.freq_real = 0.59578;
    c.label = "Call";
    CHECK(action_hover_text(c) == "Call  242.9 combos (61.08%)  ·  real 59.58%");
    c.freq_real.reset();
    CHECK(action_hover_text(c) == "Call  242.9 combos (61.08%)");
  }
  double fsum = 0;
  for (const auto& a : g.actions) fsum += a.freq;
  CHECK_NEAR(fsum, 1.0, 1e-4);
  // Per in-range cell: bands tile [0, 1] in display order.
  size_t i = 0;
  for (int k = 0; k < kNumClasses; ++k) {
    const GridCell& c = g.cells[size_t(k)];
    CHECK(c.label == class_table()[k].name);
    float x = 0;
    size_t n = 0;
    while (i < g.bands.size() && g.bands[i].cell == k) {
      CHECK(g.bands[i].x0 >= x - 1e-6f);
      CHECK(g.bands[i].x1 > g.bands[i].x0);
      x = g.bands[i].x1;
      ++i, ++n;
    }
    if (c.state == CellState::kInRange) {
      CHECK(n >= 1);
      CHECK_NEAR(x, 1.0, 1e-6);
    } else {
      CHECK_EQ(n, size_t(0));
    }
  }
  CHECK_EQ(i, g.bands.size());
  CHECK(g.bands.size() <= size_t(kNumClasses) * 8);
  // L2: per-action numbers for the wide cells, one line per action in display order ("Bet 18 0.52").
  for (const GridCell& c : g.cells) {
    if (c.state != CellState::kInRange) {
      CHECK(c.numbers.empty());
      continue;
    }
    CHECK(c.numbers.rfind("Bet 18 ", 0) == 0);
    CHECK(c.numbers.find("\nCheck ") != std::string::npos);
  }
  // The non-acting seat has no numbers.
  o.seat = 1 - nav.node.header.actor;
  for (const GridCell& c : build_grid(nav.node, o).cells) CHECK(c.numbers.empty());
}

TEST(app_grid_model_value_modes) {
  const api::NavResult nav = test::load_nav("nav_root");
  GridOptions o;
  o.mode = ViewMode::kEv;
  const GridModel ev = build_grid(nav.node, o);
  CHECK(ev.bands.empty());
  int with_value = 0;
  for (const auto& c : ev.cells) with_value += c.state == CellState::kInRange && !c.corner.empty();
  CHECK(with_value > 0);
  o.mode = ViewMode::kStrategy;
  o.seat = 1 - nav.node.header.actor;  // the other seat: range only, no bands
  const GridModel other = build_grid(nav.node, o);
  CHECK(!other.actor_shown);
  CHECK(other.bands.empty());
  // The action boxes stay the actor's: the same chips as with the actor shown.
  o.seat = -1;
  const GridModel own = build_grid(nav.node, o);
  CHECK(own.actor_shown && !own.actions.empty());
  CHECK_EQ(other.actions.size(), own.actions.size());
  for (size_t i = 0; i < own.actions.size() && i < other.actions.size(); ++i)
    CHECK(other.actions[i].action == own.actions[i].action &&
          other.actions[i].label == own.actions[i].label && other.actions[i].freq == own.actions[i].freq &&
          other.actions[i].combos == own.actions[i].combos);
  // The pair shade and the column count come from the model.
  CHECK_EQ(own.columns, kGridSize);
  CHECK(own.cells[size_t(class_at(0, 0))].light_backdrop &&
        !own.cells[size_t(class_at(0, 1))].light_backdrop &&
        !own.cells[size_t(class_at(1, 0))].light_backdrop &&
        own.cells[size_t(class_at(12, 12))].light_backdrop);
}

TEST(app_view_state_codec) {
  ViewState v = ViewState::decode("tab=browser&mode=strategy&grid=actor&units=chips");
  CHECK(v.tab == Tab::kBrowser);
  CHECK(v.mode == ViewMode::kStrategy);
  CHECK(v.grid.kind == GridSelection::Kind::kActor);
  CHECK(v.encode() == "tab=browser&mode=strategy&grid=actor&units=chips");
  v = ViewState::decode("mode=equity&grid=1&units=bb&dock=log&tab=tree");
  CHECK(v.mode == ViewMode::kEquity);
  CHECK(v.grid.kind == GridSelection::Kind::kSeat);
  CHECK_EQ(v.grid.seat, 1);
  CHECK(v.units == Units::kBigBlinds);
  CHECK(v.encode() == "tab=tree&mode=equity&grid=1&units=bb&dock=log");
  CHECK(ViewState::decode(v.encode()) == v);
  v = ViewState::decode("mode=bogus&grid=-3&&");
  CHECK(v.mode == ViewMode::kStrategy);
  CHECK(v.grid.kind == GridSelection::Kind::kActor);
  CHECK_EQ(GridSelection{}.resolve(-1), 0);
}
