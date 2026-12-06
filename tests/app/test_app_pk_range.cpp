// PokerUI port (S1 components), RangeGrid side: painting, strokes (click toggle, drag, erase, rectangle,
// one undo step), display cells and captions. Ports PokerUITests' rangePainting (b845c16).
#include <algorithm>
#include <vector>

#include "app/cards.hpp"
#include "app/pk_range.hpp"
#include "test_framework.hpp"

using namespace gs::app;

namespace {
CardMask qsjh2h() {
  const int32_t b[] = {make_card(10, 3), make_card(9, 2), make_card(0, 2)};
  return board_mask(b);
}
std::vector<float> empty_range() { return std::vector<float>(size_t(kNumCombos), 0.0f); }
}  // namespace

TEST(app_pk_range_painting) {
  const CardMask board = qsjh2h();
  auto w = empty_range();
  const int qq = class_at(2, 2);
  CHECK(paint_class(w, qq, 1, board));
  int painted = 0;
  for (int i = 0; i < class_table()[qq].count; ++i) painted += w[size_t(class_table()[qq].combos[size_t(i)])] == 1;
  CHECK_EQ(painted, 3);  // only the QQ combos without the Qs
  CHECK_NEAR(class_weights(w, board)[size_t(qq)], 1.0, 1e-9);
  CHECK_NEAR(range_combos(w, board), 3.0, 1e-9);
  // Locks are respected.
  const int aks = class_at(0, 1);
  std::vector<uint8_t> locked(size_t(kNumCombos), 0);
  locked[size_t(class_table()[aks].combos[0])] = 1;
  CHECK(paint_class(w, aks, 0.5f, board, &locked));
  CHECK_EQ(w[size_t(class_table()[aks].combos[0])], 0.0f);
  for (int i = 1; i < class_table()[aks].count; ++i) CHECK_EQ(w[size_t(class_table()[aks].combos[size_t(i)])], 0.5f);
  CHECK(!paint_class(w, aks, 0.5f, board, &locked));
  CHECK(!paint_class(w, -1, 1, board));
  CHECK_EQ(clamp_weight(2.0f), 1.0f);
  CHECK_EQ(clamp_weight(-1.0f), 0.0f);
  CHECK(brush_preset(2) && *brush_preset(2) == 0.5f);
  CHECK(!brush_preset(5));
}

TEST(app_pk_range_stroke) {
  const CardMask board = 0;
  auto w = empty_range();
  RangeStroke s;
  // Click (press + release on one class): paints it, one undo step.
  CHECK(s.press(w, 0, 1.0f, false, false, board));
  CHECK(s.active());
  auto u = s.end(w);
  CHECK(u.has_value() && u->before == empty_range() && u->after == w);
  CHECK(!s.active());
  // A click on a class already at the brush weight clears it (the Swift toggle).
  CHECK(s.press(w, 0, 1.0f, false, false, board));
  CHECK_NEAR(class_weights(w, board)[0], 0.0, 1e-9);
  CHECK(s.end(w).has_value());
  // Drag: each entered class once, at the stroke's weight.
  CHECK(s.press(w, class_at(0, 0), 0.5f, false, false, board));
  CHECK(s.drag(w, class_at(0, 1), board));
  CHECK(!s.drag(w, class_at(0, 1), board));  // same class again: nothing
  CHECK(s.drag(w, class_at(0, 2), board));
  for (const int k : {class_at(0, 0), class_at(0, 1), class_at(0, 2)}) CHECK_NEAR(class_weights(w, board)[size_t(k)], 0.5, 1e-6);
  const auto before = s.end(w);
  CHECK(before.has_value());
  // ⌥: erase.
  CHECK(s.press(w, class_at(0, 1), 1.0f, true, false, board));
  CHECK_NEAR(class_weights(w, board)[size_t(class_at(0, 1))], 0.0, 1e-9);
  CHECK_EQ(s.weight(), 0.0f);
  s.end(w);
  // ⇧: a rectangle that follows the pointer and shrinks back.
  auto r = empty_range();
  CHECK(s.press(r, class_at(1, 1), 1.0f, false, true, board));
  CHECK(s.rectangle());
  CHECK(s.drag(r, class_at(3, 3), board));
  for (int row = 1; row <= 3; ++row)
    for (int col = 1; col <= 3; ++col) CHECK_NEAR(class_weights(r, board)[size_t(class_at(row, col))], 1.0, 1e-9);
  CHECK(s.drag(r, class_at(2, 1), board));  // smaller rectangle: the rest is restored
  CHECK_NEAR(class_weights(r, board)[size_t(class_at(3, 3))], 0.0, 1e-9);
  CHECK_NEAR(class_weights(r, board)[size_t(class_at(2, 1))], 1.0, 1e-9);
  const auto ru = s.end(r);
  CHECK(ru && ru->before == empty_range());
  // A stroke that changes nothing has no undo step; end() without a stroke neither.
  auto z = empty_range();
  CHECK(!s.press(z, 5, 0.0f, false, false, board));
  CHECK(!s.end(z).has_value());
  CHECK(!s.end(z).has_value());
}

TEST(app_pk_range_rect_and_cells) {
  const auto rect = classes_in_rect(class_at(3, 4), class_at(1, 2));
  CHECK_EQ(rect.size(), size_t(9));
  CHECK_EQ(rect.front(), class_at(1, 2));
  CHECK_EQ(rect.back(), class_at(3, 4));
  CHECK(classes_in_rect(-1, 3).empty());

  // A board with three aces (Ac Ad Ah): AA is blocked, AKs has 1 live combo (AsKs).
  const int32_t board[] = {make_card(12, 0), make_card(12, 1), make_card(12, 2)};
  const CardMask bm = board_mask(board);
  auto w = empty_range();
  for (int k = 0; k < kNumClasses; ++k) paint_class(w, k, k % 3 == 0 ? 1.0f : k % 3 == 1 ? 0.5f : 0.0f, bm);
  const auto cells = range_cells(w, bm);
  CHECK_EQ(cells.size(), size_t(169));
  CHECK(cells[0].blocked && cells[0].description == "AA: blocked by the board");
  const auto live = live_combo_counts(bm);
  CHECK_EQ(live[0], 0);
  CHECK_EQ(live[size_t(class_at(0, 1))], 1);  // AsKs only
  CHECK(cells[1].label == "AKs");
  CHECK(cells[size_t(class_at(1, 0))].weight_text == "0.50");  // AKo: k = 13 -> 0.5
  CHECK(cells[size_t(class_at(1, 0))].description == "AKo: weight 50.0%, 1.5 of 3 combos");
  CHECK(cells[size_t(class_at(1, 1))].description == "KK: weight 0.0%, 0.0 of 6 combos");  // k = 14 -> 0
  CHECK(cells[size_t(class_at(0, 3))].weight_text.empty());  // AJs: k = 3 -> 1.0, no partial text
  CHECK_EQ(cells[size_t(class_at(0, 3))].weight, 1.0f);
  const std::string cap = range_caption(w, bm);
  CHECK(cap.find(" combos (") != std::string::npos && cap.back() == ')');
  CHECK(range_caption(empty_range(), 0) == "0.0 combos (0.0%)");
}
