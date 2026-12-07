// PokerUI port (S1 components), line view and sparkline: boxes of the app core's line model
// (line_view.hpp) from the C7 navigation fixture (decision boxes in band order with frequencies and the taken
// action, a chance box with an isomorphic card), unit labels, and the sparkline geometry (port of
// PokerUITests' sparklineGeometry and valueDisplayLabels).
#include <cmath>

#include "app/line_view.hpp"
#include "app/pk_cards.hpp"
#include "app/pk_line.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

namespace {
std::vector<LineBox> boxes_of(const api::NodeHeaderVec& line, const api::SeatVec& seats,
                              const std::string& resolved, BandOrder order) {
  LineOptions o;
  o.band_order = order;
  o.seats = seats;
  o.resolved_path = resolved;
  return build_line(line, o);
}
}  // namespace

// The unified line model (line_view.hpp; the components' LineView draws it through pk::LineFeed).
TEST(app_pk_line_boxes) {
  const api::NavResult nav = test::load_nav("nav_X_B18_C_D8d");
  const auto boxes = boxes_of(nav.line, nav.node.seats, nav.node.resolved_path, BandOrder::kAggressiveFirst);
  CHECK_EQ(boxes.size(), nav.line.size());
  CHECK_EQ(boxes.size(), size_t(5));
  // Root: OOP to act at pot 55, bet first (band order), check taken.
  CHECK(boxes[0].kind == LineBox::Kind::kDecision);
  CHECK(boxes[0].title == "OOP 55");
  CHECK_EQ(boxes[0].items.size(), size_t(2));
  // The chips carry a bet's size in % of the pot (18 into 55), as the reference product's 3.8 line view.
  CHECK(boxes[0].items[0].label == "Bet 18 (32.7%)" && boxes[0].items[1].label == "Check");
  CHECK(boxes[0].items[1].taken && !boxes[0].items[0].taken);
  CHECK_EQ(boxes[0].items[1].action, 0);
  CHECK(!boxes[0].items[0].freq_text.empty());
  CHECK(boxes[0].description.find("(taken)") != std::string::npos);
  CHECK(boxes[1].title == "IP 55");
  CHECK(boxes[2].title == "OOP 73");
  // The turn: 8d dealt, solved through 8c (resolved path X/B18/C/D8c).
  CHECK(boxes[3].kind == LineBox::Kind::kChance);
  CHECK(boxes[3].title == "TURN");
  CHECK(boxes[3].card == "8d" && boxes[3].card_index == *parse_card("8d"));
  CHECK(card_face(boxes[3].card_index) == "8♦");
  CHECK(boxes[3].isomorphic() && boxes[3].solved_as == "8c");
  CHECK(boxes[3].description == "Turn 8♦, solved as 8♣");
  // The current node: no action marked taken.
  CHECK(boxes[4].current && !boxes[3].current);
  for (const auto& e : boxes[4].items) CHECK(!e.taken);
  // Without isomorphism the chance box is plain.
  const auto plain = boxes_of(nav.line, nav.node.seats, "X/B18/C/D8d", BandOrder::kEngine);
  CHECK(!plain[3].isomorphic() && plain[3].description == "Turn 8♦");
  CHECK(plain[0].items[0].label == "Check");  // engine order
  // A line ending at the chance node asks for a card.
  api::NodeHeaderVec cut(nav.line.begin(), nav.line.begin() + 4);
  const auto at_chance = boxes_of(cut, nav.node.seats, "", BandOrder::kEngine);
  CHECK(at_chance[3].card.empty() && at_chance[3].card_index == -1 && at_chance[3].current);
  CHECK(at_chance[3].description == "Turn: choose a card");
}

TEST(app_pk_unit_labels) {
  api::Action a;
  a.kind = api::ActionKind::kBet;
  a.street_to = 41;
  a.total_commit = 59;
  a.pot_fraction = 0.745;
  a.label = "Bet 41";
  NumberFormat f;
  CHECK(action_label(a, f) == "Bet 41");
  f.units = Units::kPotPercent;
  CHECK(action_label(a, f) == "Bet 75%");
  f.units = Units::kBigBlinds;
  f.big_blind = 2;
  CHECK(action_label(a, f) == "Bet 20.5 bb");
  a.kind = api::ActionKind::kCheck;
  a.label = "Check";
  CHECK(action_label(a, f) == "Check");
}

// Browser follow-up: the line's chips and the action boxes add a sized action's share of the pot, one decimal,
// a whole number kept whole; nothing in % pot units (the label already is the share) or for check / call /
// fold.
TEST(app_pk_sized_action_labels) {
  api::Action a;
  a.kind = api::ActionKind::kBet;
  a.street_to = 96;
  a.total_commit = 96;
  a.pot_fraction = 96.0 / 185.0;
  a.label = "Bet 96";
  NumberFormat f;
  CHECK(pot_share_text(a) == "51.9%");
  CHECK(sized_action_label(a, f) == "Bet 96 (51.9%)");
  f.units = Units::kBigBlinds;
  f.big_blind = 2;
  CHECK(sized_action_label(a, f) == "Bet 48.0 bb (51.9%)");
  f.units = Units::kPotPercent;
  CHECK(sized_action_label(a, f) == "Bet 52%");
  f.units = Units::kChips;
  a.pot_fraction = 1.0;
  a.label = "Bet 100";
  CHECK(pot_share_text(a) == "100%" && sized_action_label(a, f) == "Bet 100 (100%)");
  a.kind = api::ActionKind::kRaise;
  a.pot_fraction = 0.8;
  a.label = "Raise to 260";
  CHECK(sized_action_label(a, f) == "Raise to 260 (80%)");
  a.kind = api::ActionKind::kAllIn;
  a.pot_fraction = 4.52;
  a.label = "All-in 910";
  CHECK(sized_action_label(a, f) == "All-in 910 (452%)");
  a.kind = api::ActionKind::kCall;
  a.label = "Call";
  CHECK(pot_share_text(a).empty() && sized_action_label(a, f) == "Call");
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
