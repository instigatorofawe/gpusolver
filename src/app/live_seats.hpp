// C3' app core, UA1 (docs/design/unified_app.md §3.1, §3.2; gui_contracts.md §4.15): the node's street and the
// two live seats, in one place.
//
// * The document keeps its kind (Workspace::preflop(): the setup tab, the tab title, template filtering); the
//   Browser follows the node: postflop_node() decides the board, the suit rows and the two-seat panels, the seat
//   strip shows at every node of a preflop document, and node_badge() marks abstracted or estimated nodes.
// * At a postflop node of an N-seat solution (a blueprint's flop, turn or river) NodeView::live_seats holds the two
//   seats still in, [OOP, IP]. The consumers written for heads-up see those two only: the panels list
//   panel_seats(), and hand math over both players (Compare Nodes, the vs-frequency box) runs on two_seat_view()
//   (gs::api::live_seat_view). The grid, the line and the seat strip keep the solution's seat numbers.
//
// gs::api and the standard library only.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/api/types.hpp"

namespace gs::app {

// A node on the flop, turn or river: a decision or terminal there, or a turn or river deal (a chance node carries
// the street it ends). A preflop node, and the flop root (the chance node that ends the preflop), are not.
bool postflop_node(const gs::api::NodeView& n);
// The chance node that deals the flop inside a preflop-rooted tree (NodeFlags::postflop says what it offers).
bool flop_root_node(const gs::api::NodeView& n);
bool flop_root_header(const gs::api::NodeHeader& h);

// Exactly two live seats in an N-seat view (N > 2, or the two not being seats 0 and 1): the view two_seat_view maps.
// Never inside a three-way pot (NodeFlags::pot_players 3, MC14): two seats left after a postflop fold are no
// heads-up pot (the folded hand's cards are dead), so the panels and hand math see every seat as at 3 live seats.
bool has_live_pair(const gs::api::NodeView& n);
// UA4 (gui_contracts.md §4.21): a postflop node inside a pot of three (NodeFlags::pot_players 3): a blueprint's
// three-handed flop, turn or river, or any node of a standalone 3-way solve, also after a postflop fold.
bool three_way_pot(const gs::api::NodeView& n);
// The three seats of that pot in postflop order [OOP, MID, IP] (NodeView::pot_seats; when the engine leaves it empty,
// a three-seat view's seats 0, 1, 2); empty elsewhere, and for an older file's N-seat view without pot_seats (every
// seat is listed then, as in MC14).
std::vector<int> pot_seat_list(const gs::api::NodeView& n);
// Seat `seat` is one of the pot's three but folded on this street or before (its cards are dead, its equity 0).
bool folded_in_pot(const gs::api::NodeView& n, int seat);
// The seats the panels list: the pot's three seats in a three-way pot (UA4; a folded one too, marked), live_seats
// [OOP, IP] at a postflop node with exactly two of them, else every seat.
std::vector<int> panel_seats(const gs::api::NodeView& n);
// UA4: why a heads-up-only view (runouts, the runout strip, node locking) is off at this node: "" when the node
// is not in a three-way pot, else a sentence for the status line and tooltips. heads_up_only_suffix() is the menu
// title's short form, " (heads-up pots only)".
std::string heads_up_only_reason(const gs::api::NodeView& n, std::string_view view_name);
std::string heads_up_only_suffix(const gs::api::NodeView& n);
// The two-seat view (gs::api::live_seat_view): rows [OOP, IP], Seat::index the solution's seat. Any other view is
// returned as it is.
gs::api::NodeView two_seat_view(const gs::api::NodeView& n);
// The three-seat pot view for a three-way pot inside an N-seat solution: rows [OOP, MID, IP] (pot_seat_list(n)) at
// indices {0, 1, 2}, with Seat::index kept as the solution's seat and actor / action seats / live_seats remapped to
// {0, 1, 2}. Returned as it is when not a three-way pot, pot_seat_list(n) is not 3 seats, or already {0, 1, 2} of 3.
gs::api::NodeView three_seat_pot_view(const gs::api::NodeView& n);
// The row of solution seat `seat` in two_seat_view(n): 0 or 1, -1 when that seat is not live there; `seat` itself
// when the view is not mapped.
int live_row(const gs::api::NodeView& n, int seat);

// The node's badge (unified_app.md §3.1, §3.4): "≈ abstracted" where strategies are per card bucket, "≈ estimates
// (sampled)" where values are estimated, and "3-way pot" in a three-way pot (NodeFlags::pot_players 3), joined by
// " · "; "" otherwise.
std::string node_badge(const gs::api::NodeView& n);

// The street word of a node header for the seat strip and the line ("Preflop", "Flop", "Turn", "River").
const char* street_word(gs::api::Street s);

}  // namespace gs::app
