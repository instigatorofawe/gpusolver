// C3' number formatting (gui.md §2.13).
#include "app/format.hpp"
#include "test_framework.hpp"

using namespace gs::app;

TEST(app_format_numbers) {
  CHECK(NumberFormat::fixed(12.345, 2) == "12.35");
  CHECK(NumberFormat::fixed(-0.0001, 1) == "0.0");
  CHECK(NumberFormat::fixed(0.0 / 0.0, 1) == "-");
  CHECK(NumberFormat::percent(0.271) == "27.1%");
  CHECK(NumberFormat::thousands(1980) == "1,980");
  CHECK(NumberFormat::thousands(-1234567) == "-1,234,567");
  CHECK(NumberFormat::thousands(999) == "999");
  CHECK(NumberFormat::bytes(1720000000) == "1.72 GB");
  CHECK(NumberFormat::seconds(31.44) == "31.4 s");
  CHECK(NumberFormat::seconds(125) == "2 min 05 s");
  CHECK(NumberFormat::fraction(0.39) == "0.39");
}

TEST(app_format_units) {
  NumberFormat f;
  CHECK(f.amount(18, 55) == "18");
  CHECK(f.amount(27.5, 55) == "27.5");
  CHECK(f.ev(24.6, 55) == "24.60");
  f.units = Units::kPotPercent;
  CHECK(f.amount(18, 55) == "33%");
  CHECK(f.ev(27.5, 55) == "50.0%");
  f.units = Units::kBigBlinds;
  CHECK(f.amount(18, 55) == "9.0 bb");
}

TEST(app_format_spot_big_blind) {
  CHECK_EQ(spot_big_blind(R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":5}})"), 5.0);
  CHECK_EQ(spot_big_blind(R"({"schema":"gs.spotdoc/2","spot":{"game":{"bb":0.5}}})"), 0.5);
  CHECK_EQ(spot_big_blind(R"({"game":{"bb":0}})", 2), 2.0);    // not positive: fallback
  CHECK_EQ(spot_big_blind(R"({"game":{"bb":"x"}})", 3), 3.0);  // not a number
  CHECK_EQ(spot_big_blind(R"({"game":{}})"), 2.0);
  CHECK_EQ(spot_big_blind("not json", 7), 7.0);
  CHECK_EQ(spot_big_blind(""), 2.0);
}
