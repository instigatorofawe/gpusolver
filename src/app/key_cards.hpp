// C3' app core, PL7e-1 (docs/design/pl7e.md §2, plo_ui.md §4.7): the Key cards hand view.
//
// A 13 x 4 card grid (ranks A..2 across, suits ♠ ♥ ♦ ♣ down) on the StrategyGrid: each cell is "the seat's
// hands holding this card" under the hand view's filter, from one query_hands call with group_by = ["holds"]
// (an overlapping group key: a hand sits in the row of every card it holds). Board cards are dead (the card
// face on GridColors.blocked); a card no hand of the seat holds after the filter is "not in range".
//
// Cell: the StrategyCell bands of the card's hands (strategy views at the acting seat) or the heat of the
// active value view. Corner: the change against the whole range (the query's totals, the same filter) of
//   * strategy views: the chosen action's frequency in points ("+12", "−4"); the chosen action is the action
//     filter's (its actions summed) when one is set, else the most aggressive action; Strategy+EV shows the
//     change of the mean EV instead, as its other grids show EV in the corner;
//   * value views (EV, Equity, EQR, Range, Compare): the change of the mean, in the view's unit (EV and Compare
//     in the units of the number format, the others in points).
// A seat that does not act shows its share of the range in the corner (as the Top two grid does).
//
// Variant-neutral: nothing here reads the variant or the hand's card count except key_card_filter_text, which
// takes the count as an argument; hold'em's Blockers view (gui.md §2.9) can feed it from a 2-card hand space.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/filter_set.hpp"
#include "app/grid_model.hpp"
#include "app/palette.hpp"
#include "app/pk_grid.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

inline constexpr int kKeyCardColumns = 13;  // ranks A..2
inline constexpr int kKeyCardRows = 4;      // suits ♠ ♥ ♦ ♣
inline constexpr int kKeyCardCells = kKeyCardColumns * kKeyCardRows;

// Cell <-> card (card = 4 x rank + suit, cards.hpp). -1 when out of range.
int key_card_cell(int card);
int key_card_of_cell(int cell);
std::string key_card_row_key(int card);  // "holds:Ah"
// The card of a row key whose last segment is "holds:<card>" ("holds:Ah", "made:set/holds:Ah"); nullopt otherwise.
std::optional<int> key_card_of_key(std::string_view key);
std::string key_card_tip(int card);  // "Hands holding A♥" (the Hands tab title and the hover's label)

// Hand filter text (the PL2 hand syntax, plo_ui.md §6.1) for the hands holding the card, or without it:
// "{Ah***}" / "!{Ah***}" for 4-card hands (hand_cards - 1 wildcards).
std::string key_card_filter_text(int card, int hand_cards, bool holding);

// ⌘-click and the context menu: the Browser filter with the card's clause ANDed to the expression it shows (the
// picks' PLO form, else the typed text); unchanged when that clause is already the last one.
FilterSet with_key_card(const FilterSet& f, int card, int hand_cards, bool holding, const std::string& variant,
                        const CustomGroups& custom = {});

// The query behind the grid: group_by = ["holds"], label order, every row (at most 52).
gs::api::HandTableQuery key_cards_query(const std::string& path, int seat, const std::string& filter,
                                        uint32_t fields, uint64_t epoch = 0);

// The actions whose summed frequency the corner compares: the action filter's actions present at the node, else
// the most aggressive action (the first in the aggressive-first band order). Empty without actions.
std::vector<int> key_cards_corner_actions(const gs::api::NodeView& node, const ActionFilter& action_filter);

// Signed change in points ("+12", "−4", "0"; the minus sign U+2212).
std::string signed_points_text(double delta_fraction);

struct KeyCardsGrid {
  GridModel grid;        // 52 cells, columns = 13, row_labels = ♠ ♥ ♦ ♣, col_labels = A..2, cell_keys, cell_tips
  HeatScale scale;       // the value views' scale (the heat legend)
  std::vector<int> corner_actions;
};

KeyCardsGrid build_key_cards_grid(const gs::api::NodeView& node, const gs::api::HandTablePage& page,
                                  const GridOptions& options, int seat, const ActionFilter& action_filter = {});

// The stateful model the Browser keeps: the last page and the grid derived from it.
class KeyCardsModel {
 public:
  void clear();
  bool has_page() const { return page_.has_value(); }
  const std::optional<gs::api::HandTablePage>& page() const { return page_; }
  // A delivered page (status ok): rebuilds the grid.
  void set_page(const gs::api::NodeView& node, gs::api::HandTablePage page, const GridOptions& options, int seat,
                const ActionFilter& action_filter);
  // The view, appearance or action filter changed: re-derives the grid from the kept page.
  void rederive(const gs::api::NodeView& node, const GridOptions& options, int seat, const ActionFilter& action_filter);

  const GridModel& grid() const { return built_.grid; }
  const HeatScale& heat_scale() const { return built_.scale; }
  const std::vector<int>& corner_actions() const { return built_.corner_actions; }
  // The page row of a cell's card (nullptr: a dead or empty cell, or no page).
  const gs::api::HandTableRow* row_for_cell(int cell) const;
  // Copy row (TSV): a header line and the cell's row (Card, %Range, Hands, the action columns, EV, Equity);
  // "" for a cell without a row.
  std::string row_tsv(int cell, const gs::api::NodeView& node, const GridOptions& options) const;

 private:
  std::optional<gs::api::HandTablePage> page_;
  KeyCardsGrid built_;
};

}  // namespace gs::app
