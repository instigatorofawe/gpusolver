// C3' app core, S2 U3: the range editor sheet (gui.md §2.4, v0.1 scope): the 13 x 13 grid painted with
// click / drag / ⌥-drag / ⇧-rectangle (RangeStroke, pk_range.hpp), the brush weight with presets, a text box
// synced both ways with the engine's formatter (gs::api::format_range / parse_range: an exact round trip),
// the combo count, Invert, Clear and the sheet's own undo stack (D29: the sheet keeps its own stack; OK
// commits the result to the document as one undo step there). L4 (ui_layout_plan.md §3.4) adds Select All
// and the hovered class's combo tiles (read-only); the v0.2 parts of U6 (suit toggles and editable tiles,
// range arithmetic, hand orders and the top-X % slider, the paste importer) are not here. UI thread only.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "app/cards.hpp"
#include "app/pk_range.hpp"
#include "app/spot_setup.hpp"
#include "app/undo.hpp"

namespace gs::app {

class RangeSheet {
 public:
  // `text`: the range being edited (an invalid text opens as an empty range, with the text in the box).
  RangeSheet(int seat, std::string title, const std::string& text, CardMask board);
  RangeSheet(const RangeSheet&) = delete;  // the undo steps refer to this object
  RangeSheet& operator=(const RangeSheet&) = delete;

  int seat() const { return seat_; }
  const std::string& title() const { return title_; }  // "Range: OOP (BB)"
  CardMask board() const { return board_; }
  const std::vector<float>& weights() const { return weights_; }

  // ---- Painting (the RangeGrid's stroke / key callbacks). One stroke = one undo step.
  bool press(int cls, bool erase, bool rect);
  bool drag(int cls);
  bool release();  // ends the stroke; true when it changed the range
  bool key_paint(int cls, bool erase);
  float brush() const { return brush_; }
  void set_brush(float w);
  bool brush_preset(int index);  // keys 0-4: 0 / 25 / 50 / 75 / 100 %
  // L4: the "Weight for selection" field. step_brush(±1) is its − / +: 0.05 steps, kept on the hundredths
  // and in 0..1. set_brush_text takes what the user typed: a weight 0..1 ("0.5"), or a percentage above 1
  // ("50", "50%"); a text that is not a number changes nothing and returns false.
  void step_brush(int direction);
  bool set_brush_text(const std::string& text);
  std::string brush_field_text() const;  // what the field shows: "1", "0.55", "0"

  // ---- The text box. set_text parses live: a valid text replaces the weights (the grid follows); one
  // typing burst is one undo step (end_text closes it, as does any other edit).
  FieldCheck set_text(const std::string& text);
  void end_text();
  const std::string& text() const { return text_; }  // what the box shows
  const FieldCheck& text_check() const { return text_check_; }
  uint32_t text_revision() const { return text_rev_; }  // moves when the box must show text() again

  // ---- Buttons.
  bool invert();  // every combo: 1 - weight (the complement of the range; the board does not matter)
  bool clear();
  bool select_all();  // L4: every combo at weight 1 (the Select row's All; None is clear())
  // L4: a whole range from outside the box (a Ranges file, the clipboard) as one undo step `label`; the box
  // then shows it formatted. An invalid text changes nothing and returns the parse error.
  FieldCheck replace_text(const std::string& text, const std::string& label);

  // ---- L4: the combo tiles of one class (the hovered cell): one per combo (4 suited, 6 pairs, 12 offsuit)
  // in the Browser's tile order (tile_slot(), pk_combo.hpp), its cards, weight and whether the board blocks
  // it.
  struct ComboTile {
    int combo = -1;
    std::vector<int> cards;  // the hand's cards, high card first (card indices, cards.hpp): 2 in hold'em
    float weight = 0;
    bool blocked = false;
  };
  std::vector<ComboTile> combo_tiles(int cls) const;
  // Cards per hand in this editor's hand space (2: hold'em); the frame shows one suit-toggle row per card.
  int hand_cards() const { return 2; }

  // ---- L4: the editor's pull-down menus in the reference product's order (File, Copy / Paste, Preflop
  // orders, Selection, View, Range Arithmetic). `id` is a TreeTab action ("sheet.*"); items and menus of
  // unbuilt packages are omitted until their feature switches in features.hpp flip on. The frame draws the
  // menus it is given.
  struct MenuItem {
    std::string title;
    std::string id;
    bool enabled = true;
    bool checked = false;
  };
  struct Menu {
    std::string title;
    std::vector<MenuItem> items;
  };
  std::vector<Menu> menus() const;
  // View ▸ Weights in Cells: the weight number in each in-range cell (on when the editor opens).
  bool show_weights() const { return show_weights_; }
  void toggle_show_weights() { show_weights_ = !show_weights_; }
  bool undo();
  bool redo();
  bool can_undo() const { return undo_.can_undo(); }
  bool can_redo() const { return undo_.can_redo(); }
  std::string undo_title() const { return undo_.undo_title(); }
  std::string redo_title() const { return undo_.redo_title(); }

  std::string caption() const;  // "412.0 combos (31.1%)" (live combos: board-blocked ones excluded)
  // The result for OK: the formatted range (exact round trip of the weights).
  std::string result() const;
  bool changed() const;  // the result differs from the range the sheet opened with

 private:
  void replace(std::vector<float> w, const std::string& label);
  void refresh_text();
  int seat_;
  std::string title_;
  CardMask board_;
  std::vector<float> weights_, opened_;
  float brush_ = 1.0f;
  bool show_weights_ = true;
  RangeStroke stroke_;
  UndoStack undo_;
  std::string text_;
  FieldCheck text_check_;
  uint32_t text_rev_ = 0;
  std::optional<std::vector<float>> text_before_;  // weights at the start of a typing burst
};

}  // namespace gs::app
