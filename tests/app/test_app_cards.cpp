// C3' cards / combos / classes: the app core's tables equal C1's numbering.
#include "app/cards.hpp"
#include "gpusolver/api/poker.hpp"
#include "test_framework.hpp"

using namespace gs::app;

TEST(app_cards_names_and_parse) {
  CHECK(card_name(0) == "2c");
  CHECK(card_name(51) == "As");
  CHECK(card_name(make_card(8, 2)) == "Th");
  CHECK(parse_card("As") == 51);
  CHECK(parse_card("aS") == 51);
  CHECK(parse_card("10d") == make_card(8, 1));
  CHECK(!parse_card("1d").has_value());
  CHECK(!parse_card("Ax").has_value());
  CHECK(!parse_card("").has_value());
}

TEST(app_cards_combo_order_matches_c1) {
  CHECK_EQ(combo_index(0, 1), 0);       // {2c,2d}
  CHECK_EQ(combo_index(50, 51), 1325);  // {Ah,As}
  for (int c = 0; c < kNumCombos; ++c) {
    const ComboCards cc = combo_table()[c];
    CHECK(cc.lo < cc.hi);
    CHECK_EQ(combo_index(cc.lo, cc.hi), c);
  }
  CHECK(combo_name(1325) == "AsAh");
}

TEST(app_cards_classes_match_facade) {
  const auto names = gs::api::class_names();
  const auto of = gs::api::class_of_combo();
  CHECK_EQ(names.size(), size_t(kNumClasses));
  CHECK_EQ(of.size(), size_t(kNumCombos));
  for (int k = 0; k < kNumClasses && k < int(names.size()); ++k)
    CHECK(class_table()[k].name == names[size_t(k)]);
  for (int c = 0; c < kNumCombos && c < int(of.size()); ++c)
    CHECK_EQ(int(class_of_combo()[c]), of[size_t(c)]);
  CHECK(class_table()[1].name == "AKs");
  CHECK(class_table()[13].name == "AKo");
  CHECK(class_table()[168].name == "22");
  int total = 0;
  for (const auto& k : class_table()) total += k.count;
  CHECK_EQ(total, kNumCombos);
}

TEST(app_cards_board_mask) {
  const std::vector<int32_t> board = {*parse_card("Qs"), *parse_card("Jh"), *parse_card("2h")};
  const CardMask m = board_mask(board);
  int live_qq = 0;
  const auto& qq = class_table()[class_at(2, 2)];
  CHECK(qq.name == "QQ");
  for (int i = 0; i < qq.count; ++i) live_qq += (combo_mask(qq.combos[i]) & m) == 0;
  CHECK_EQ(live_qq, 3);
}
