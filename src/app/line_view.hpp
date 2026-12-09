// C3' app core: display data of the browser's line view and node panel (gui.md §2.5 "Line view", node
// panel; D16 frequencies in every box; D15 v0.1 cut on re-branch). The Slint components only draw these;
// the poker logic (labels in the current units, Pio band order, the taken action, isomorphic cards) is
// here, where it is tested. Port of the SwiftUI LineView / ValueDisplay logic (b845c16 PokerUI).
//
// The one line model of the app: BrowserModel::line_boxes() builds it and the LineView component's feed
// (apps/isolver component_adapters, pk::LineFeed) draws it. s1/core and s1/components each had a LineBox
// in gs::app, which broke the ODR (two layouts behind one mangled name); they were merged here.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "app/format.hpp"
#include "app/node_path.hpp"
#include "app/palette.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

struct LockDoc;

// "Bet 18" / "Bet 33%" / "Bet 9.0 bb" per View ▸ Units; check / call / fold keep the engine label.
std::string action_label(const gs::api::Action& a, const NumberFormat& f);
// A bet, raise or all-in's size as a share of the pot (Action::pot_fraction), one decimal with a whole number
// kept whole: "32.7%", "100%". "" for check / call / fold.
std::string pot_share_text(const gs::api::Action& a);
// The line's chips and the action boxes (the reference product's 3.8 browser shows the size as % of the pot
// beside the amount): action_label() plus " (32.7%)" for a sized action, "Bet 18 (32.7%)" / "Bet 9.0 bb
// (32.7%)"; in % pot units the label already is the share ("Bet 33%"), so nothing is added.
std::string sized_action_label(const gs::api::Action& a, const NumberFormat& f);
// Tooltip: "Bet 18 · 33% pot · 45.5 total".
std::string action_help(const gs::api::Action& a, const NumberFormat& f);
// "OOP", "IP", else the seat id, else "Seat n".
std::string seat_name(const gs::api::SeatVec& seats, int seat);

struct LineItem {
  int32_t action = 0;  // engine index
  std::string label;   // in the current units, with the size in % of the pot (sized_action_label)
  std::string freq_text;
  double freq = 0;     // range frequency at the node (0..1)
  bool taken = false;  // the action taken on this line (never in the current box)
  Rgb color;
  std::string help;
};

struct LineBox {
  enum class Kind : uint8_t { kDecision, kChance, kFold, kShowdown };
  Kind kind = Kind::kDecision;
  std::string path;   // canonical path of the box's node
  std::string pio_id;
  std::string title;  // "OOP 55" (actor and pot before acting), "TURN", "RIVER", "FOLD", "SHOWDOWN"
  std::string help;   // "r:0:c:b18  ·  pot 73  ·  stacks OOP 957 / IP 957"
  // Accessible text: "OOP 55: Bet 18 27%, Check 73% (taken)"; chance: "Turn 8♦, solved as 8♣"
  std::string description;
  bool current = false;         // the last box (the node shown)
  std::vector<LineItem> items;  // decisions: actions in display (band) order
  std::string card;             // chance: the card dealt on this line ("8d"), "" when none yet
  int card_index = -1;          // chance: that card (cards.hpp numbering), -1 when none yet (or a flop)
  std::vector<int> cards;       // UA1: every card dealt there (three at a flop root; `card` is then their faces)
  std::string solved_as;        // chance: the isomorphic card it was solved as ("8c"), "" when the same
  double line_freq = -1.0;      // U10 (E9 kLineFreq): cumulative probability from root in [0, 1], -1 = absent
  std::string line_freq_text;   // formatted line_freq ("34.2%"), "" when not computed
  bool isomorphic() const { return !solved_as.empty(); }  // "~" in the line view (gui.md §2.5)
  // U11: locked-node marks on the line chips (ui_layout_plan.md §3.6).
  bool locked = false;          // a persistent lock applies directly to this node
  bool subtree_locked = false;  // a persistent lock applies to a descendant below this node
};

struct LineOptions {
  NumberFormat format;
  ActionPalette palette;
  BandOrder band_order = BandOrder::kAggressiveFirst;
  gs::api::SeatVec seats;     // the node's seats (NodeView::seats)
  std::string resolved_path;  // the current node's solved instance (NodeView::resolved_path)
  const LockDoc* locks = nullptr;  // U11: active locks for line-chip padlock marks
};

// One box per header of `line` (root .. current node).
std::vector<LineBox> build_line(const gs::api::NodeHeaderVec& line, const LineOptions& o);

// The path reached by taking action `action` at the node of line box `box` (v0.1: the rest of the line is
// cut, D15). "" when out of range.
std::string rebranch_path(const gs::api::NodeHeaderVec& line, size_t box, int action);

// ---- Node panel (gui.md §2.5 "NODE": board, pot, stacks, per-seat EV / equity / EQR, values stamp).
struct SeatValues {
  std::string name;  // "OOP (BB)"
  bool acting = false;
  std::string combos, ev, equity, eqr;  // "" when the node has no such value (e.g. no value pass yet)
};
struct NodePanel {
  std::string node_id;  // Pio or canonical form (Settings ▸ Data presentation)
  std::string board;    // "Qs Jh 2h 8d"
  std::string pot;      // in the current units
  std::string stacks;   // "OOP 943 / IP 943"
  std::string to_act;   // "OOP (BB) to act", "Turn card", "Showdown", "OOP folds"
  std::vector<SeatValues> seats;
  std::string values_note;  // "values @ it 400", "values @ it 400 (stale)", "≈ estimated", "not solved"
  bool values_stale = false;
};
NodePanel build_node_panel(const gs::api::NodeView& node, const NumberFormat& f, NodeIdForm form);

}  // namespace gs::app
