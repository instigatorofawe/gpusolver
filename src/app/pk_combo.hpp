// C3' app core, PokerUI port (S1 components): the combo detail table of one hand class (gui.md §2.6
// "Combo detail", D19) for the ComboDetail component: the 4 x 4 suit matrix, one row per combo (strategy
// bands, per-action frequency, EV, per-action EV, equity, EQR, weight), the class row, sorting and the
// clipboard text. Port of the SwiftUI app's PokerUI ComboDetail.swift (git show b845c16:apps/mac/...).
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "app/format.hpp"
#include "app/grid_model.hpp"
#include "app/hand_math.hpp"
#include "app/palette.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// Column header of an action: "Check", "Call", "Fold", "Bet 18", "R54", "AI 975".
std::string short_action(const gs::api::Action& a);

enum class ComboSort : uint8_t { kCombo, kEv, kWeight };

struct ComboTableOptions {
  ComboSort sort = ComboSort::kEv;  // the Swift app's default
  bool descending = true;           // EV / weight: highest first; combo: as listed when false
  BandOrder band_order = BandOrder::kAggressiveFirst;
  ActionPalette palette;
  NumberFormat format;  // EV units
  std::shared_ptr<const HandFilter> filter;  // U7: combos it leaves out read "filtered" (not in range)
};

struct ComboTable {
  struct Row {
    int combo = -1;                 // -1 for the class row
    std::string name;               // "AsKs", or "class"
    int state = 0;                  // 0 present, 1 not in range, 2 board-blocked (ComboRowData.state)
    std::string status;             // "", "not in range", "blocked by Q♠"
    std::vector<GridBand> bands;    // the strategy as bands (cell = 0), display order; empty without one
    std::vector<std::string> values;  // one per `columns` entry after "combo" (see below)
    std::string description;        // accessibility: "AsKs: Bet 18 52%, Check 48%, EV 24.10"
    // Sort keys: position in the engine's combo order, EV (NaN = none) and reach.
    int source = 0;
    double ev = 0, weight = 0;
    bool has_ev = false;
  };
  std::string title;    // "AKs"
  std::string caption;  // "3.5 combos   OOP (BB) to act"
  // Value columns, in order: per-action frequency (display order), "EV", per-action EV ("EV·Bet 18") when
  // the node has action values, "Eq", "EQR", "Weight".
  std::vector<std::string> columns;
  std::vector<int> order;  // display order of the actions (engine indices)
  std::vector<Row> rows;   // sorted
  Row class_row;
  // Suit matrix: 4 x 4, row = suit of the high card, column = suit of the low card, both ♠ ♥ ♦ ♣. Entry =
  // index into `rows`, or -1 for an impossible combo (6 pair, 4 suited or 12 offsuit cells are used).
  std::array<int, 16> matrix{};
  std::array<std::string, 4> matrix_rows, matrix_columns;  // "A♠" .. / "K♠" ..
  std::string empty_text;  // set when there is no class: "Hover or click a hand in the grid"
};

// The table of class `cls` for `seat` at `node`; cls < 0 gives an empty table with `empty_text`.
ComboTable combo_table(const gs::api::NodeView& node, int seat, int cls, const ComboTableOptions& options);
// Re-sorts `t.rows` (and remaps `t.matrix`) in place.
void sort_combo_table(ComboTable& t, ComboSort sort, bool descending);
// The column a header click sorts by: 0 = combo, a value column's EV / Weight -> kEv / kWeight; other
// columns -> nullopt (not sortable).
std::optional<ComboSort> sort_for_column(const ComboTable& t, int column);
// A header click on `column` while the table is sorted by `current_column` (-1 = none): the same column
// flips the direction; a new one starts ascending for the combo column and descending for values.
struct SortChoice {
  ComboSort sort;
  bool descending;
};
std::optional<SortChoice> sort_on_click(const ComboTable& t, int column, int current_column, bool current_descending);
// The column showing `sort` (for the header's arrow), -1 when none.
int column_for_sort(const ComboTable& t, ComboSort sort);
// Tab-separated text of the table with a header line (Copy, gui.md §2.6).
std::string combo_table_tsv(const ComboTable& t);

// ---- Combo tiles (L2: the Browser's middle column, ui_layout_plan.md §3.2 B8) -----------------------------
// The hovered (or pinned) class as one small tile per combo, every combo at once (no paging; user decision at
// the L2 + L4 integration): the cards, the combo's strategy bar (strategy views at the acting seat) or its
// heat colour (value views), and a few short lines of numbers. The grid's shape is tile_grid(count): suited
// 2 x 2, pairs 3 x 2, offsuit 3 x 4 (columns x rows, as the reference product's 3.8 browser). Tile order:
// tile_slot().

// Columns and rows of a tile grid holding `count` tiles in one view: columns = ceil(√count), but at most
// kTileMaxColumns, and as many rows as the count needs (4 → 2 x 2, 6 → 3 x 2, 12 → 3 x 4, 9 → 3 x 3, 24 → 3 x
// 8). The cap keeps a tile about a third of the panel wide, room for one line of numbers ("Bet 18  52%") beside
// the swatch; a taller grid only costs lines per tile, which the tile folds into "+N". The shape depends only
// on the class's combo count, never on a hand kind or the 13 x 13 grid. A hand space with many combos per
// class (PLO: hundreds) needs another view (scrolling or summarised tiles), not a bigger grid here; count <= 0
// gives 0 x 0.
inline constexpr int kTileMaxColumns = 3;
struct TileGrid {
  int columns = 0, rows = 0;
  bool operator==(const TileGrid&) const = default;
};
TileGrid tile_grid(int count);

// One line of numbers on a tile: a label and a value that is kept whole. A tile too narrow for the label
// shows `short_label` (an action's token), and an action's line too narrow for that leaves the label out (the
// swatch in front, in the action's colour, still names it; the tooltip has every line in full).
struct TileLine {
  std::string label;  // "Bet 18", "EV", "Eq", "Weight"
  std::string value;  // "52%", "52%  24.10", "24.10", "61.2%"
  bool swatch = false;
  Rgb color{};
  std::string short_label;  // "B18", "X", "EV", "Eq", "W"
  // UA6: the widest value of this line's shape (live::widest_like, a sign place only where a part can be
  // negative: "888%  -888.88"); the tile picks the label's form for it, so the form holds while a solve runs.
  std::string value_template;
};

// A combo's place among its class's tiles (a sort key; the tiles fill tile_grid() row by row), as the reference
// product lays them out. Suited: ♠♠ ♥♥ / ♦♦ ♣♣. Pairs: by the second suit, then the first (Q♠Q♥ Q♠Q♦ Q♥Q♦ /
// Q♠Q♣ Q♥Q♣ Q♦Q♣). Offsuit: one row per suit of the high card (♠ ♥ ♦ ♣), its columns the low card's other
// three suits in that order (A♠J♥ A♠J♦ A♠J♣ / A♥J♠ A♥J♦ A♥J♣ / …). The Browser's tiles and the range editor's
// share it.
int tile_slot(int combo);

struct ComboTile {
  int combo = -1;
  std::vector<int> cards;       // card indices (cards.hpp), the higher rank first (a pair: the higher suit)
  int state = 0;                // 0 present, 1 not in range, 2 board-blocked (as ComboTable::Row)
  std::string status;           // "", "not in range", "blocked by Q♠"
  std::vector<GridBand> bands;  // strategy views at the acting seat: the combo's mix, display order
  bool heat = false;            // value views: the tile is filled with `fill`
  Rgb fill{};
  std::vector<TileLine> lines;  // Bet 18 52%, EV 24.10, Eq 61.2%; empty when not present
  std::string description;      // accessibility: "K♠8♠: Bet 18 52%, Check 48%"
};

struct ComboTiles {
  std::string title;             // "AKs"
  std::vector<ComboTile> tiles;  // every combo of the class
  TileGrid grid;                 // tile_grid(tiles.size()); 0 x 0 without a class
  std::string empty_text;        // "Hover a hand in the grid" without a class
};

struct ComboTileOptions {
  ViewMode mode = ViewMode::kStrategy;
  BandOrder band_order = BandOrder::kAggressiveFirst;
  ActionPalette palette;
  NumberFormat format;
  HeatScale scale;  // value views: the grid's scale (value_scale()), so a tile matches its cell
  std::shared_ptr<const HandFilter> filter;  // U7: combos it leaves out draw as not in range ("filtered")
  // U15: browser extras.
  SizeGrouping size_grouping = SizeGrouping::kAll;
  std::vector<double> bucket_edges = default_bucket_edges();
  int compare_a = -1, compare_b = -1;
  std::shared_ptr<const ReactData> react;
};
ComboTiles combo_tiles(const gs::api::NodeView& node, int seat, int cls, const ComboTileOptions& options);

}  // namespace gs::app
