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

// The tile grid's shape comes from the combo count alone: hold'em's suited, pair and offsuit classes as the
// reference product's 3.8 browser lays them out (2 x 2, 3 x 2, 3 x 4), and the shape a larger class would get.
TEST(app_pk_combo_tile_grid) {
  CHECK(tile_grid(4) == (TileGrid{2, 2}));
  CHECK(tile_grid(6) == (TileGrid{3, 2}));
  CHECK(tile_grid(12) == (TileGrid{3, 4}));
  CHECK(tile_grid(0) == (TileGrid{0, 0}));
  CHECK(tile_grid(-3) == (TileGrid{0, 0}));
  CHECK(tile_grid(1) == (TileGrid{1, 1}));
  CHECK(tile_grid(2) == (TileGrid{2, 1}));
  CHECK(tile_grid(9) == (TileGrid{3, 3}));
  CHECK(tile_grid(16) == (TileGrid{3, 6}));
  CHECK(tile_grid(24) == (TileGrid{3, 8}));
  // Every count fits its grid with less than one row to spare; never more than kTileMaxColumns across; below
  // the cap the grid is as square as it can be (columns = ceil(√n)).
  for (int n = 1; n <= 300; ++n) {
    const TileGrid g = tile_grid(n);
    CHECK(g.columns * g.rows >= n && g.columns * (g.rows - 1) < n && g.columns <= kTileMaxColumns);
    CHECK(g.columns == kTileMaxColumns || (g.columns * g.columns >= n && (g.columns - 1) * (g.columns - 1) < n));
  }
}

// L2: the combo tiles of the Browser's middle column, every combo of the class in one grid.
TEST(app_pk_combo_tiles) {
  const api::NavResult nav = test::load_nav("nav_root");
  const api::NodeView& n = nav.node;
  ComboTileOptions o;
  // A suited class in the acting range (AKs is not: BB 3-bet it before the flop): four tiles in 2 x 2,
  // ♠♠ ♥♥ ♦♦ ♣♣, each with its strategy bar and one line per action.
  const int suited = class_at(4, 5);  // T9s
  const ComboTiles aks = combo_tiles(n, n.header.actor, suited, o);
  CHECK(aks.title == "T9s");
  CHECK(aks.grid == (TileGrid{2, 2}));
  CHECK_EQ(aks.tiles.size(), size_t(4));
  int present = 0;
  for (size_t i = 0; i < aks.tiles.size(); ++i) {
    const ComboTile& t = aks.tiles[i];
    CHECK_EQ(t.cards.size(), size_t(2));
    CHECK_EQ(card_suit(t.cards[0]), 3 - int(i));
    CHECK_EQ(card_suit(t.cards[1]), 3 - int(i));
    CHECK_EQ(card_rank(t.cards[0]), 8);
    if (t.state != 0) {
      CHECK(t.status == "not in range" && t.lines.empty() && t.bands.empty());
      continue;
    }
    ++present;
    CHECK(!t.bands.empty() && !t.heat);
    CHECK_EQ(t.lines.size(), n.header.actions.size());
    // Display order (the bet first); action lines carry the action's colour, the value is the frequency.
    CHECK(t.lines.front().label == "Bet 18" && t.lines.front().swatch);
    CHECK(t.lines.front().short_label == "B18");  // the action's token, for a narrow tile
    CHECK(t.lines.front().value.ends_with("%"));
    // UA6: a frequency is never negative: its template has no sign place.
    CHECK(t.lines.front().value_template == "888%");
    CHECK(t.lines.front().color == t.bands.front().color);
  }
  CHECK(present > 0);
  CHECK(aks.tiles[0].description.rfind("T♠9♠", 0) == 0);
  // QQ on QsJh2h: all six combos at once (3 x 2); the Q♠ ones are blocked and say so.
  const ComboTiles qq = combo_tiles(n, n.header.actor, class_at(2, 2), o);
  CHECK(qq.grid == (TileGrid{3, 2}));
  CHECK_EQ(qq.tiles.size(), size_t(6));
  int blocked = 0;
  for (const auto& t : qq.tiles)
    if (t.state == 2) {
      ++blocked;
      CHECK(t.status == "blocked by Q♠" && t.lines.empty() && t.bands.empty());
    }
  CHECK_EQ(blocked, 3);
  // AKo: all twelve at once (3 x 4), each combo once.
  const ComboTiles ako = combo_tiles(n, n.header.actor, class_at(1, 0), o);
  CHECK(ako.grid == (TileGrid{3, 4}));
  CHECK_EQ(ako.tiles.size(), size_t(12));
  std::vector<int> seen;
  for (const auto& t : ako.tiles) seen.push_back(t.combo);
  std::sort(seen.begin(), seen.end());
  CHECK(std::adjacent_find(seen.begin(), seen.end()) == seen.end());
  // Filled row by row, each of the 4 rows is one suit of the ace (♠ ♥ ♦ ♣), its 3 columns the king's other
  // three suits in the matrix's order: A♠K♥ A♠K♦ A♠K♣ / A♥K♠ A♥K♦ A♥K♣ / A♦K♠ A♦K♥ A♦K♣ / A♣K♠ A♣K♥ A♣K♦.
  for (size_t i = 0; i < ako.tiles.size(); ++i) {
    const auto& c = ako.tiles[i].cards;
    const int col = int(i) % ako.grid.columns, row = int(i) / ako.grid.columns;
    CHECK_EQ(card_rank(c[0]), 12);
    CHECK_EQ(card_suit(c[0]), 3 - row);
    const int lo = 3 - card_suit(c[1]);  // 0 = ♠
    CHECK_EQ(lo - (lo > row ? 1 : 0), col);
  }
  CHECK(ako.tiles[1].description.rfind("A♠K♦", 0) == 0);
  CHECK(ako.tiles[3].description.rfind("A♥K♠", 0) == 0);
  // The pair's 3 x 2 by the second suit, then the first: Q♠Q♥ Q♠Q♦ Q♥Q♦ / Q♠Q♣ Q♥Q♣ Q♦Q♣.
  const int pair_suits[6][2] = {{3, 2}, {3, 1}, {2, 1}, {3, 0}, {2, 0}, {1, 0}};
  for (size_t i = 0; i < qq.tiles.size(); ++i) {
    CHECK_EQ(card_suit(qq.tiles[i].cards[0]), pair_suits[i][0]);
    CHECK_EQ(card_suit(qq.tiles[i].cards[1]), pair_suits[i][1]);
  }
  // Strategy+EV: each action's line adds its EV to the frequency.
  o.mode = ViewMode::kStrategyEv;
  for (const auto& t : combo_tiles(n, n.header.actor, suited, o).tiles)
    if (t.state == 0 && !t.lines.empty()) {
      CHECK(t.lines.front().value.find("%  ") != std::string::npos);
      // UA6: the frequency unsigned, the EV with a sign place ("888%  -888.88" in chips).
      CHECK(t.lines.front().value_template.rfind("888%  ", 0) == 0);
      CHECK(t.lines.front().value_template.find("  -8") != std::string::npos);
    }
  // The EV view: heat-filled tiles on the grid's scale with the EV line (no swatch).
  o.mode = ViewMode::kEv;
  o.scale = HeatScale{HeatScale::Kind::kSequential, 0, double(n.header.pot), 0, HeatScale::Palette::kRedGreen};
  const ComboTiles ev = combo_tiles(n, n.header.actor, suited, o);
  for (const auto& t : ev.tiles) {
    if (t.state != 0) continue;
    CHECK(t.heat && t.bands.empty());
    CHECK(!t.lines.empty() && t.lines.front().label == "EV" && !t.lines.front().swatch);
    CHECK(t.lines.front().value_template.find('-') != std::string::npos);  // an EV can be negative
    for (const auto& l : t.lines) CHECK(!l.short_label.empty() && l.short_label.size() <= l.label.size());
  }
  // No class: the hint, an empty grid.
  const ComboTiles none = combo_tiles(n, 0, -1, o);
  CHECK(none.tiles.empty() && none.grid == (TileGrid{0, 0}) && !none.empty_text.empty());
}
