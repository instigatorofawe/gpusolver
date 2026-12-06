// PokerUI port (S1 components), line view and sparkline: boxes from the C7 navigation fixture (decision
// boxes in band order with frequencies and the taken action, a chance box with an isomorphic card), unit
// labels, and the sparkline geometry (port of PokerUITests' sparklineGeometry and valueDisplayLabels).
#include <cmath>

#include "app/pk_cards.hpp"
#include "app/pk_line.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

TEST(app_pk_line_boxes) {
  const api::NavResult nav = test::load_nav("nav_X_B18_C_D8d");
  const auto boxes = line_boxes(nav.line, nav.node.seats, nav.node.resolved_path, ActionPalette{},
                                BandOrder::kAggressiveFirst, NumberFormat{});
  CHECK_EQ(boxes.size(), nav.line.size());
  CHECK_EQ(boxes.size(), size_t(5));
  // Root: OOP to act at pot 55, bet first (band order), check taken.
  CHECK(boxes[0].kind == LineBox::Kind::kDecision);
  CHECK(boxes[0].title == "OOP 55");
  CHECK_EQ(boxes[0].entries.size(), size_t(2));
  CHECK(boxes[0].entries[0].label == "Bet 18" && boxes[0].entries[1].label == "Check");
  CHECK(boxes[0].entries[1].taken && !boxes[0].entries[0].taken);
  CHECK_EQ(boxes[0].entries[1].action, 0);
  CHECK(!boxes[0].entries[0].freq_text.empty());
  CHECK(boxes[0].description.find("(taken)") != std::string::npos);
  CHECK(boxes[1].title == "IP 55");
  CHECK(boxes[2].title == "OOP 73");
  // The turn: 8d dealt, solved through 8c (resolved path X/B18/C/D8c).
  CHECK(boxes[3].kind == LineBox::Kind::kChance);
  CHECK(boxes[3].title == "TURN");
  CHECK(boxes[3].card == "8♦");
  CHECK(boxes[3].isomorphic);
  CHECK(boxes[3].description == "Turn 8♦, solved as 8♣");
  // The current node: no action marked taken.
  CHECK(boxes[4].current && !boxes[3].current);
  for (const auto& e : boxes[4].entries) CHECK(!e.taken);
  // Without isomorphism the chance box is plain.
  const auto plain = line_boxes(nav.line, nav.node.seats, "X/B18/C/D8d", ActionPalette{}, BandOrder::kEngine,
                                NumberFormat{});
  CHECK(!plain[3].isomorphic && plain[3].description == "Turn 8♦");
  CHECK(plain[0].entries[0].label == "Check");  // engine order
  // A line ending at the chance node asks for a card.
  api::NodeHeaderVec cut(nav.line.begin(), nav.line.begin() + 4);
  const auto at_chance = line_boxes(cut, nav.node.seats, "", ActionPalette{}, BandOrder::kEngine, NumberFormat{});
  CHECK(at_chance[3].card.empty() && at_chance[3].current);
}

TEST(app_pk_unit_labels) {
  api::Action a;
  a.kind = api::ActionKind::kBet;
  a.street_to = 41;
  a.total_commit = 59;
  a.pot_fraction = 0.745;
  a.label = "Bet 41";
  NumberFormat f;
  CHECK(unit_action_label(a, f, 55) == "Bet 41");
  f.units = Units::kPotPercent;
  CHECK(unit_action_label(a, f, 55) == "Bet 75%");
  f.units = Units::kBigBlinds;
  f.big_blind = 2;
  CHECK(unit_action_label(a, f, 55) == "Bet 20.5 bb");
  a.kind = api::ActionKind::kCheck;
  a.label = "Check";
  CHECK(unit_action_label(a, f, 55) == "Check");
}

TEST(app_pk_sparkline) {
  const auto p = sparkline_points({10, 20, 30}, {10, 1, 0.1}, true);
  CHECK_EQ(p.size(), size_t(3));
  CHECK(p[0].x == 0 && p[1].x == 0.5 && p[2].x == 1);
  CHECK(std::fabs(p[1].y - 0.5) < 1e-12 && p[0].y == 1 && p[2].y == 0);
  CHECK(sparkline_points({}, {}, true).empty());
  const auto lin = sparkline_points({0, 1}, {-1, 1}, true);  // non-positive: linear
  CHECK(lin[0].y == 0 && lin[1].y == 1);
  // Path: starts with a move, ends at the last point, target on the same scale.
  const double target = 0.3;
  const SparklinePath sp = sparkline_path({0, 1, 2, 3}, {4.1, 2.5, 1.9, 0.9}, true, &target);
  CHECK(sp.commands.rfind("M 0.00 ", 0) == 0);
  CHECK_NEAR(sp.last_x, 100, 1e-9);
  CHECK(sp.target_y > sp.last_y);  // the target is below the last value (y down)
  CHECK_NEAR(sp.target_y, 99, 1e-9);
  CHECK(sp.description == "Trend, latest 0.9");
  const SparklinePath none = sparkline_path({}, {}, true);
  CHECK(none.commands.empty() && none.description == "No data");
  const SparklinePath one = sparkline_path({5}, {1}, false);
  CHECK(one.commands.rfind("M ", 0) == 0 && one.commands.find(" L ") != std::string::npos);
  // A wide component: the viewbox widens with it.
  const SparklinePath wide = sparkline_path({0, 1}, {1, 2}, false, nullptr, 4.0);
  CHECK_NEAR(wide.view_width, 400, 1e-9);
  CHECK_NEAR(wide.last_x, 400, 1e-9);
}
