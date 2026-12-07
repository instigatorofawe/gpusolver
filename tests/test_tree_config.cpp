#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>

#include "gpusolver/tree_config.hpp"
#include "test_framework.hpp"

using namespace gs;

// String equality with both values in the failure message (CHECK_EQ needs std::to_string).
#define CHECK_STR_EQ(a, b)                                                                \
  do {                                                                                    \
    const std::string gs_x_ = (a), gs_y_ = (b);                                           \
    if (gs_x_ != gs_y_)                                                                   \
      ::gs::test::report(__FILE__, __LINE__,                                              \
                         "CHECK_STR_EQ(" #a "): \"" + gs_x_ + "\" vs \"" + gs_y_ + "\""); \
  } while (0)

namespace {

bool throws(auto&& fn) {
  try {
    fn();
  } catch (const std::invalid_argument&) {
    return true;
  }
  return false;
}

}  // namespace

TEST(bet_size_parse_documented_example) {
  // postflop-solver's documented example ("50%, 100c, 2e, a", "2.5x").
  const auto o = BetSizeOptions::parse("50%, 100c, 2e, a", "2.5x");
  CHECK_EQ(o.bet.size(), 4u);
  CHECK(o.bet[0] == BetSize::pot(0.5));
  CHECK(o.bet[1] == BetSize::constant(100));
  CHECK(o.bet[2] == BetSize::geometric(2));
  CHECK(o.bet[3] == BetSize::all_in());
  CHECK_EQ(o.raise.size(), 1u);
  CHECK(o.raise[0] == BetSize::prev(2.5));
}

TEST(bet_size_parse_forms) {
  const auto v = parse_bet_sizes(" 33% ,75%,a, e, 3e200%, e50%, 2.25X, 20c3r, 33.3 %", true);
  CHECK_EQ(v.size(), 9u);
  CHECK_NEAR(v[0].value, 0.33, 1e-12);
  CHECK(v[0].kind == BetSize::Kind::kPotRelative);
  CHECK_NEAR(v[1].value, 0.75, 1e-12);
  CHECK(v[2] == BetSize::all_in());
  CHECK(v[3] == BetSize::geometric());
  CHECK(std::isinf(v[3].value) && v[3].count == 0);
  CHECK(v[4].kind == BetSize::Kind::kGeometric && v[4].count == 3);
  CHECK_NEAR(v[4].value, 2.0, 1e-12);
  CHECK(v[5].kind == BetSize::Kind::kGeometric && v[5].count == 0);
  CHECK_NEAR(v[5].value, 0.5, 1e-12);
  CHECK(v[6] == BetSize::prev(2.25));
  CHECK(v[7] == BetSize::constant(20, 3));
  CHECK_NEAR(v[8].value, 0.333, 1e-12);
  CHECK(parse_bet_sizes("", false).empty());
  CHECK(parse_bet_sizes("   ", true).empty());
}

TEST(bet_size_parse_errors) {
  CHECK(throws([] { parse_bet_sizes("3x", false); }));      // x only for raises
  CHECK(throws([] { parse_bet_sizes("20c3r", false); }));   // raise cap only for raises
  CHECK(throws([] { parse_bet_sizes("50", false); }));      // no suffix
  CHECK(throws([] { parse_bet_sizes("50%,,a", false); }));  // empty element
  CHECK(throws([] { parse_bet_sizes("50%,", false); }));    // trailing comma
  CHECK(throws([] { parse_bet_sizes("0%", false); }));      // non-positive
  CHECK(throws([] { parse_bet_sizes("-5%", false); }));
  CHECK(throws([] { parse_bet_sizes("1x", true); }));  // raise multiple must exceed 1
  CHECK(throws([] { parse_bet_sizes("0e", true); }));
  CHECK(throws([] { parse_bet_sizes("1.5e", true); }));  // street count must be an integer
  CHECK(throws([] { parse_bet_sizes("2.5c", true); }));  // chips are integers
  CHECK(throws([] { parse_bet_sizes("%", true); }));
  CHECK(throws([] { parse_bet_sizes("abc", true); }));
  CHECK(throws([] { parse_bet_sizes("1.2.3%", true); }));
  // The message names the offending element.
  try {
    parse_bet_sizes("33%, 7q", false);
    CHECK(false);
  } catch (const std::invalid_argument& e) {
    CHECK(std::string(e.what()).find("7q") != std::string::npos);
  }
}

TEST(bet_size_to_string_roundtrip) {
  const auto v = parse_bet_sizes("33%,2.5x,100c,20c3r,e,2e,3e150%,a", true);
  std::string joined;
  for (const auto& b : v) joined += (joined.empty() ? "" : ",") + to_string(b);
  CHECK_STR_EQ(joined, std::string("33%,2.5x,100c,20c3r,e,2e,3e150%,a"));
  CHECK(parse_bet_sizes(joined, true) == v);
}

TEST(tree_config_validate) {
  TreeConfig c;
  c.starting_pot = 100;
  c.effective_stack = 1000;
  c.validate();  // ok
  auto bad = [](TreeConfig x) { return throws([&] { x.validate(); }); };
  TreeConfig z = c;
  z.starting_pot = 0;
  CHECK(bad(z));
  z = c;
  z.effective_stack = -1;
  CHECK(bad(z));
  z = c;
  z.add_allin_threshold = -0.5;
  CHECK(bad(z));
  z = c;
  z.force_allin_threshold = std::nan("");
  CHECK(bad(z));
  z = c;
  z.merging_threshold = -1;
  CHECK(bad(z));
  z = c;
  z.max_raises[1] = -2;
  CHECK(bad(z));
  z = c;
  z.sizes[0][1].bet = {BetSize::prev(3)};  // raise-only size in a bet list
  CHECK(bad(z));
  z = c;
  z.donk_sizes[2] = std::vector<BetSize>{BetSize::constant(10, 2)};
  CHECK(bad(z));
  // Sizes built in code get the parser's range checks.
  for (BetSize b : {BetSize::pot(-0.5), BetSize::pot(0), BetSize::pot(std::nan("")),
                    BetSize::pot(std::numeric_limits<double>::infinity()), BetSize::constant(0),
                    BetSize{BetSize::Kind::kConstant, 2.5, 0, {}}, BetSize::geometric(-1),
                    BetSize::geometric(2, 0), BetSize::geometric(2, std::nan(""))}) {
    z = c;
    z.sizes[1][0].bet = {b};
    CHECK(bad(z));
    z = c;
    z.sizes[2][1].raise = {b};
    CHECK(bad(z));
  }
  for (BetSize b :
       {BetSize::prev(1.0), BetSize::prev(0.5), BetSize::prev(std::nan("")), BetSize::constant(10, -1)}) {
    z = c;
    z.sizes[0][0].raise = {b};
    CHECK(bad(z));
  }
  z = c;
  z.sizes[0][0].bet = {BetSize::pot(0.33), BetSize::geometric(), BetSize::constant(5), BetSize::all_in()};
  z.sizes[0][0].raise = {BetSize::prev(2.5), BetSize::constant(20, 3), BetSize::geometric(3, 1.5)};
  z.validate();  // ok
}
