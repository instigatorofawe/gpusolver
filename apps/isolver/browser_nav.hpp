// S2 U4a: the browser navigation of one document window, toolkit side (gui.md §2.5, §2.8, §3.6). Writes
// the window's BrowserNav global (ui/browser/nav_state.slint) from the app core's BrowserModel and handles
// its callbacks:
// * history: Back / Forward buttons (through the nav.back / nav.forward commands), "3 / 5";
// * the progress-bar-and-dim rule: BrowserModel::busy(); a single-shot timer re-checks at 150 ms;
// * the line view's card picker (a chance box click or ⌘K): ChanceView on the query thread, picker_cards,
//   pick = re-deal keeping the line below; Escape / ✕ closes;
// * typing a card at a chance node or into the open picker ("8" "d"; digits arrive as take-action keys);
// * the vertical-browsing hint and the last card navigation's note.
// The commands (nav.rank_* / suit_* / outer_* through the menus, nav.choose_card) run in Document::command.
// All methods run on the Slint event-loop thread; Document owns this and outlives it.
#pragma once

#include <string>

#include "app.h"
#include "app/pk_cards.hpp"
#include "component_adapters.hpp"

namespace isolver {

class Document;

class NavController {
 public:
  explicit NavController(Document& doc);
  ~NavController();  // unbinds the BrowserNav callbacks (the window outlives the Document by a turn)
  NavController(const NavController&) = delete;
  NavController& operator=(const NavController&) = delete;

  // From Document::apply_browser: refreshes the global; returns whether the grid is dimmed.
  bool apply();
  void chance_clicked(int box);   // a chance box of the line view
  // UA1: a flop card of the board strip: the flop's picker with that card's slot open (the other two kept).
  void flop_card_clicked(int box, int slot);
  void choose_card();             // ⌘K, Navigate ▸ Choose Card…
  // A take-action key (display index 0..8): consumed as a card digit while typing is active.
  bool take_digit(int display);
  void typed(const std::string& text);
  bool escape();  // closes an open card picker; false when none was open
  void set_pick_description_suffixes(const std::vector<std::string>& suffixes);  // U10: metric hover values

 private:
  void open_pick(const std::string& chance_path, int box, int flop_slot = -1);
  void apply_pick();
  std::string card_hint() const;

  Document& doc_;
  pk::CardPickerFeed pick_feed_;
  std::vector<std::string> pick_base_descriptions_;
  std::vector<std::string> pick_suffixes_;
  gs::app::CardTyping typing_;
  slint::Timer busy_timer_;
  int pick_box_ = -1;
  bool pick_was_open_ = false;
  const void* pick_applied_ = nullptr;
  bool pick_loading_applied_ = false;
  std::vector<int> pick_slots_applied_;  // UA1: the flop's picked cards last shown
  bool was_busy_ = false;
  std::string shown_notice_;
};

}  // namespace isolver
