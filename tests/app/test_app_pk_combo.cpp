// PokerUI port (S1 components), combo detail: columns, rows, suit matrix, sorting, clipboard text.
#include <algorithm>

#include "app/cards.hpp"
#include "app/pk_combo.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

TEST(app_pk_combo_table_suited) {
  const api::NavResult nav = test::load_nav("nav_root");
  const api::NodeView& n = nav.node;
  ComboTableOptions o;
  const ComboTable t = combo_table(n, n.header.actor, class_at(0, 1), o);  // AKs
  CHECK(t.title == "AKs");
  CHECK(t.caption.find("OOP (BB) to act") != std::string::npos);
  CHECK_EQ(t.rows.size(), size_t(4));
  // Columns: actions in band order (bet first), EV, per-action EV, Eq, EQR, Weight.
  CHECK(t.columns.front() == "Bet 18" && t.columns[1] == "Check");
  CHECK(t.columns[2] == "EV");
  CHECK(t.columns.back() == "Weight");
  CHECK(std::find(t.columns.begin(), t.columns.end(), "Eq") != t.columns.end());
  for (const auto& r : t.rows) {
    CHECK_EQ(r.values.size(), t.columns.size());
    if (r.state == 0) {
      CHECK(!r.bands.empty());
      CHECK_NEAR(r.bands.back().x1, 1.0, 1e-6);
      CHECK(r.status.empty());
    } else if (r.state == 2) {
      CHECK(r.status.rfind("blocked by ", 0) == 0);  // AsKs on QsJh2h? no: no A or K on the board
    }
  }
  // Suited: the four combos sit on the matrix diagonal; the rest is empty.
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) CHECK_EQ(t.matrix[size_t(i * 4 + j)] >= 0, i == j);
  CHECK(t.matrix_rows[0] == "A♠" && t.matrix_columns[3] == "K♣");
  // Matrix entries point at the right rows.
  for (int s = 0; s < 4; ++s) {
    const int row = t.matrix[size_t(s * 4 + s)];
    const int combo = t.rows[size_t(row)].combo;
    CHECK_EQ(card_suit(combo_table()[size_t(combo)].hi), 3 - s);
  }
  CHECK(t.class_row.name == "class" && t.class_row.values.size() == t.columns.size());
  CHECK(t.empty_text.empty());
}

TEST(app_pk_combo_table_pairs_offsuit_blocked) {
  const api::NavResult nav = test::load_nav("nav_root");
  const api::NodeView& n = nav.node;
  ComboTableOptions o;
  // QQ on QsJh2h: 6 combos in the upper triangle; the three with the Qs are blocked by it.
  const ComboTable qq = combo_table(n, n.header.actor, class_at(2, 2), o);
  CHECK_EQ(qq.rows.size(), size_t(6));
  int used = 0, blocked = 0;
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j)
      if (qq.matrix[size_t(i * 4 + j)] >= 0) {
        CHECK(i < j);
        ++used;
      }
  CHECK_EQ(used, 6);
  for (const auto& r : qq.rows)
    if (r.state == 2) {
      ++blocked;
      CHECK(r.status == "blocked by Q♠");
      CHECK(r.bands.empty() && r.values.back().empty());
    }
  CHECK_EQ(blocked, 3);
  // Blocked rows have no EV and sort last.
  CHECK(qq.rows.back().state != 0);
  // AKo: 12 off-diagonal cells.
  const ComboTable ako = combo_table(n, n.header.actor, class_at(1, 0), o);
  CHECK_EQ(ako.rows.size(), size_t(12));
  used = 0;
  for (int i = 0; i < 16; ++i) used += ako.matrix[size_t(i)] >= 0 && i / 4 != i % 4;
  CHECK_EQ(used, 12);
  // The non-acting seat: no action columns or bands.
  const ComboTable ip = combo_table(n, 1 - n.header.actor, class_at(0, 1), o);
  CHECK(ip.columns.front() == "EV");
  for (const auto& r : ip.rows) CHECK(r.bands.empty());
  // No class: the hint.
  CHECK(combo_table(n, 0, -1, o).empty_text == "Hover or click a hand in the grid");
}

TEST(app_pk_combo_table_sorting) {
  const api::NavResult nav = test::load_nav("nav_root");
  const api::NodeView& n = nav.node;
  ComboTableOptions o;
  ComboTable t = combo_table(n, n.header.actor, class_at(1, 0), o);  // AKo, by EV descending
  for (size_t i = 1; i < t.rows.size(); ++i)
    if (t.rows[i].has_ev && t.rows[i - 1].has_ev) CHECK(t.rows[i - 1].ev >= t.rows[i].ev);
  sort_combo_table(t, ComboSort::kEv, false);
  for (size_t i = 1; i < t.rows.size(); ++i)
    if (t.rows[i].has_ev && t.rows[i - 1].has_ev) CHECK(t.rows[i - 1].ev <= t.rows[i].ev);
  sort_combo_table(t, ComboSort::kCombo, false);
  for (size_t i = 0; i < t.rows.size(); ++i) CHECK_EQ(t.rows[i].source, int(i));
  // The matrix follows the rows.
  for (int i = 0; i < 16; ++i)
    if (t.matrix[size_t(i)] >= 0) {
      const auto cc = combo_table()[size_t(t.rows[size_t(t.matrix[size_t(i)])].combo)];
      CHECK_EQ((3 - card_suit(cc.hi)) * 4 + (3 - card_suit(cc.lo)), i);
    }
  sort_combo_table(t, ComboSort::kWeight, true);
  for (size_t i = 1; i < t.rows.size(); ++i) CHECK(t.rows[i - 1].weight >= t.rows[i].weight);
  // Header clicks: combo, EV and Weight sort; others do not.
  CHECK(sort_for_column(t, 0) == ComboSort::kCombo);
  const auto ev_col = int(std::find(t.columns.begin(), t.columns.end(), "EV") - t.columns.begin()) + 1;
  CHECK(sort_for_column(t, ev_col) == ComboSort::kEv);
  CHECK(sort_for_column(t, int(t.columns.size())) == ComboSort::kWeight);
  CHECK(!sort_for_column(t, 1));
  CHECK(!sort_for_column(t, 99));
  CHECK_EQ(column_for_sort(t, ComboSort::kEv), ev_col);
  CHECK_EQ(column_for_sort(t, ComboSort::kCombo), 0);
  // Clicks: a new value column sorts descending, the combo column ascending, the same column flips.
  const auto weight_col = int(t.columns.size());
  auto c1 = sort_on_click(t, weight_col, ev_col, true);
  CHECK(c1 && c1->sort == ComboSort::kWeight && c1->descending);
  auto c2 = sort_on_click(t, 0, weight_col, true);
  CHECK(c2 && c2->sort == ComboSort::kCombo && !c2->descending);
  auto c3 = sort_on_click(t, weight_col, weight_col, true);
  CHECK(c3 && !c3->descending);
  CHECK(!sort_on_click(t, 1, weight_col, true));
  // Clipboard text: a header and one line per row plus the class row.
  const std::string tsv = combo_table_tsv(t);
  CHECK(tsv.rfind("combo\t", 0) == 0);
  CHECK_EQ(size_t(std::count(tsv.begin(), tsv.end(), '\n')), t.rows.size() + 2);
  CHECK(tsv.find("\nclass\t") != std::string::npos);
  CHECK(short_action(n.header.actions[1]) == "Bet 18");
}
