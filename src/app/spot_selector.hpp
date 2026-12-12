// C3' app core: the preflop browser's spot selector (MC7; gui.md §2.11 "Study", preflop_scope.md §7.6).
//
// * SeatStrip: one chip per seat in preflop action order (UTG ... BTN, SB, BB; heads-up SB, BB) with what the
//   seat did on the line to the shown node (folded, called, raised to 2.5bb, all-in), who acts now and who is
//   still to act, its chips behind, and whether the grid shows it. A click selects that seat in the grid:
//   the actor's strategy, another seat's range at this node (the data buttons' "view.data:" ids).
// * Spot list: the common preflop decisions of a solution, found by walking its tree along folds, raises,
//   all-ins, the first limp and the first call of an open all-in: unopened (first in), facing a limp, raised
//   after a limp (limp-raise lines), an open, a 3-bet, a 4-bet, ... A call of an open all-in is listed ("BB
//   vs BTN all-in, SB call": the 3-way push / fold chart spots); lines with other cold calls are left out
//   (under the heads-up cap they lead to fold-or-all-in spots; the line view still reaches them).
//   Engine-neutral: it reads Solution::line answers only.
//
// gs::api and the standard library only.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "app/format.hpp"
#include "app/view_state.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

struct SeatChip {
  enum class State : uint8_t { kWaiting, kToAct, kActed, kFolded, kAllIn };
  int seat = -1;
  std::string position;  // canonical position (Seat::role), "UTG"
  std::string id;        // the spot's seat id when it differs from the position, else ""
  std::string stack;     // chips behind at the shown node, in bb ("97.5bb")
  std::string action;    // the seat's last action on the line ("Raise 2.5", "Call", "Fold"); "" = none yet
  State state = State::kWaiting;
  bool selected = false;  // the grid shows this seat
  bool live = false;      // UA1: one of the two seats still in at a postflop node (NodeView::live_seats)
  std::string command;    // the click: "view.data:strategy" (the actor) or "view.data:range:<seat>"
  std::string tip;
};

struct SeatStrip {
  std::vector<SeatChip> seats;  // preflop action order
  std::string summary;          // "UTG raises to 2.5bb, HJ folds; CO to act" (accessibility, gate)
  std::string pot;              // "Pot 4bb"
  std::string state;            // "CO to act", "Hand over: folds", "Flop: BTN vs BB", "All-in: 3 players";
                                // postflop (UA1) with the street: "Turn: BB to act", "River: BB vs BTN"
};

// `line` is the navigation line (root .. node, as BrowserModel's snapshot has it), `node` the shown node.
// Amounts in bb (`big_blind` chips per bb).
SeatStrip build_seat_strip(const gs::api::NodeHeaderVec& line, const gs::api::NodeView& node, const ViewState& view,
                           double big_blind);

// UA1 (unified_app.md §3.3, §3.4): what the strip offers at a flop root (NodeFlags::postflop). kDeal: the flop can
// be dealt (Choose Flop…, Random Flop, Last Flop); kNoFlop: why the line ends here ("Multiway: ends at equity",
// "This solution has no postflop"); kAbstractionMissing: the blueprint's card abstraction file was not found
// ("Find Abstraction File…" reopens the solution with one). kNone anywhere else.
struct FlopRootPanel {
  enum class Kind : uint8_t { kNone, kDeal, kNoFlop, kAbstractionMissing };
  Kind kind = Kind::kNone;
  std::string text;
};
FlopRootPanel flop_root_panel(const gs::api::NodeView& node);

// Short preflop action text: "Fold", "Check", "Call", "Limp", "Raise 2.5", "All-in 100" (amounts in bb).
std::string preflop_action_text(const gs::api::Action& a, double big_blind);

struct SpotEntry {
  // "Unopened", "Facing a limp", "Raised after a limp", "Facing an open", "Facing a 3-bet", ...
  std::string group;
  std::string title;  // "UTG first in", "BB vs SB limp", "SB vs BB raise over limp", "BTN vs CO open",
                      // "CO vs BTN 3-bet", "BB vs BTN all-in, SB call"
  std::string path;   // canonical path of the decision node
  int actor = -1;
  int raises = 0;     // raises (and all-ins) before the node
};

// Walks the tree from the root with `line_of` (Solution::line), along folds, raises / all-ins (up to
// `max_raises`), one limp and the first call of an open all-in, and lists the decision nodes of the common
// lines in group order (unopened, limp, raised after a limp, open, 3-bet, ...), each group in walk order. At
// most `max_nodes` line queries; `cancelled` is polled between them (a closing window, a rebuilt tree).
// Errors end the walk with what was found. MC21b (mc21.md §7.3): with `big_blind` (chips per bb) > 0, a raise that
// was one of several sizes at its node is named with its size ("BTN vs BB 3-bet 13bb", "BB vs BTN open 2bb").
std::vector<SpotEntry> preflop_spot_list(const std::function<gs::api::LineResult(const std::string&)>& line_of,
                                         int max_raises = 4, size_t max_nodes = 4000,
                                         const std::function<bool()>& cancelled = {}, double big_blind = 0);

}  // namespace gs::app
