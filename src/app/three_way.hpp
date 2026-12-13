// C3' app core, UA4 (docs/design/ua4.md; unified_app.md §3.1-§3.6, mc14.md §6, gui_contracts.md §4.18, §4.21): the
// NLHE 3-way postflop game.
//
// * The spot: a gs.spot/2 that starts on the flop, turn or river with three seats in postflop order (OOP, MID, IP),
//   solved by nlhe_mccfr over card buckets (MC14's standalone three-way spots; abstracted, so every strategy and
//   value is marked "≈"). File ▸ New's third game opens three_way_document().
// * The setup tab ("3-way Postflop Setup and Calculations"): board, pot, the three stacks and ranges, one bet menu for
//   every player (bets and raises per street, the betting cap), the card abstraction with its build state, and the
//   calculation column (stop conditions, engine mode, threads, the tree's size). Same three-column workflow and
//   field rules as the preflop tab (PreflopTabModel): a field keeps an invalid draft (shown with its message, Build
//   blocked) until it is fixed; every committed edit is one undo step.
//
// Toolkit-free; UI thread only (the model). The spot helpers are pure.
#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/preflop.hpp"
#include "app/spot_document.hpp"
#include "app/workspace.hpp"

namespace gs::app {

// A postflop spot (start.street flop, turn or river) with exactly three seats, or a gs.spotdoc/2 holding one.
bool is_three_way_spot(std::string_view spot_or_doc_json);

// The postflop roles of the three seats, in seat order.
inline constexpr std::array<std::string_view, 3> kThreeWayRoles = {"OOP", "MID", "IP"};

// What the setup tab reads from a three-way spot. Null members count as absent, members of another type make the
// spot (or its menu) read-only; nothing throws.
struct ThreeWaySpot {
  bool readable = false;  // a three-way postflop spot the tab reads
  std::string board;      // "QsJh2h"
  double bb = 100;        // chips per big blind (game.bb)
  double pot = 0;         // start.pot, chips
  std::array<std::string, 3> ids;     // seat ids ("SB", "BB", "BTN")
  std::array<double, 3> stacks{};     // chips behind
  std::array<std::string, 3> ranges;  // range text as written
  // The bet menu (tree.sizes), one for every player: bets and raises per street (flop, turn, river) in the spot's
  // syntax, the betting cap (tree.raise_cap: raises after the opening bet, -1 = none). Editable when every entry of a
  // street has the same bet and raise and only role / bet / raise keys, and the tree has no key the tab cannot keep
  // right (donk sizes, tree edits, one size after a raise, another cap mode, an unknown key).
  std::array<std::string, 3> bet, raise;
  std::array<int, 3> raise_cap{-1, -1, -1};
  bool pio_syntax = true;
  bool menu_editable = false;
  std::string menu_note;  // why the menu is shown only ("" when editable)
};
ThreeWaySpot read_three_way_spot(std::string_view spot_or_doc_json);
// Edits that keep every other key and the key order. nullopt when the spot is not a readable three-way spot (or the
// menu is not editable, for patch_three_way_menu).
std::optional<std::string> patch_three_way_board(std::string_view spot_json, const std::string& board);
std::optional<std::string> patch_three_way_pot(std::string_view spot_json, double chips);
std::optional<std::string> patch_three_way_stack(std::string_view spot_json, int seat, double chips);
std::optional<std::string> patch_three_way_range(std::string_view spot_json, int seat, const std::string& range);
std::optional<std::string> patch_three_way_menu(std::string_view spot_json, const std::array<std::string, 3>& bet,
                                                const std::array<std::string, 3>& raise,
                                                const std::array<int, 3>& raise_cap);

// The default 3-way game: SB, BB and the button after an open and two calls (pot 9bb, 90bb behind each), board
// QsJh2h, one bet of 50% pot a street and all-in raises (preflop_scope.md §2.5's coarse three-way menu), nlhe_mccfr
// on the default card abstraction, stop after two minutes.
SpotDocument three_way_document();

// The primary metric of a 3-way postflop job: sampled exploitability for nlhe_mccfr (mc14.md §6), or exact
// mean best-response gain for mw3_postflop (% of the starting pot).
MetricDisplay three_way_metric_display();
MetricDisplay three_way_metric_display(std::string_view engine_id);

// "OOP (SB)", "MID (BB)", "IP (BTN)": the role and the seat's id.
std::string three_way_seat_label(const ThreeWaySpot& s, int seat);

class ThreeWayTabModel {
 public:
  explicit ThreeWayTabModel(Workspace& ws);

  enum FieldId : int {
    kBoard = 0, kPot, kStack0, kStack1, kStack2, kRange0, kRange1, kRange2,      // the spot
    kFlopBet, kFlopRaise, kTurnBet, kTurnRaise, kRiverBet, kRiverRaise, kBettingCap,  // the bet menu
    kMaxSeconds, kMaxIterations, kTarget, kThreads,                              // the calculation
    kFieldCount
  };
  struct Field {
    std::string id, label, text, placeholder, tip, message;
    bool enabled = true;
    bool error = false;
    int rev = 0;  // moves when the text is pushed from the document (the view replaces its text then)
  };
  const std::vector<Field>& fields() const { return fields_; }
  void edit_field(int index, const std::string& text);  // typing: a draft, validated
  void commit_field(int index);                         // Return / focus loss: one undo step when valid

  // Choices: "tw.engine" (Abstracted nlhe_mccfr / Exact mw3_postflop), "tw.abstraction" (MC9 presets + document's),
  // "tw.mode" (engine default / Hogwild / deterministic), "tw.storage" (f32 / c16), "tw.isomorphism" (on / off),
  // "tw.perf" (Balanced / Background / Max).
  bool is_exact_engine() const;
  int choice(std::string_view id) const;
  std::vector<std::string> choice_items(std::string_view id) const;
  void set_choice(std::string_view id, int index);
  bool choice_enabled(std::string_view id) const;

  const ThreeWaySpot& spot() const { return spot_; }
  bool readable() const { return spot_.readable; }
  std::string seat_label(int seat) const { return three_way_seat_label(spot_, seat); }
  std::string spot_line() const;   // "SB 90bb · BB 90bb · BTN 90bb · pot 9bb · QsJh2h (flop)"
  std::string menu_note() const;   // what the menu edits, or why it is shown only
  std::string diagnostics_text() const { return diag_; }  // check_spot's first error or warning, "" when none
  // The card abstraction the engine options name and its state in the cache (as the preflop tab's Postflop section:
  // Cached / Missing / Building / Synthetic / None).
  struct AbstractionState {
    gs::api::AbstractionFileState state = gs::api::AbstractionFileState::kMissing;
    std::string label, detail;
  };
  AbstractionState abstraction_state() const;

  // The calculation column.
  std::string engine_line() const;
  MetricDisplay metric() const;  // the job's primary metric: the sampled exploitability (% pot)
  std::string target_label() const;
  struct InfoRow {
    std::string label, value;
  };
  std::vector<InfoRow> tree_rows() const;               // engine, tree size and store (estimate), memory, traversals
  std::vector<std::string> capability_notes() const;    // what the engine cannot do here

  bool can_build() const { return blocked_text().empty(); }
  std::string blocked_text() const;

  void sync();  // re-reads the document (undo, redo, paste); fields without a draft follow it
  uint64_t revision() const { return revision_; }

 private:
  std::string field_text_from_doc(int i) const;
  std::string validate(int i, const std::string& text) const;
  void set_field_text(int i, const std::string& text);
  bool commit_spot(int i, const std::string& text);
  bool commit_targets(int i, const std::string& text);
  bool menu_field(int i) const { return i >= kFlopBet && i <= kBettingCap; }
  bool spot_field(int i) const { return i <= kBettingCap; }

  Workspace& ws_;
  ThreeWaySpot spot_;
  std::vector<Field> fields_;
  std::vector<std::optional<std::string>> drafts_;
  uint64_t revision_ = 0;
  std::string diag_;
  mutable std::string est_key_, est_text_;
};

}  // namespace gs::app
