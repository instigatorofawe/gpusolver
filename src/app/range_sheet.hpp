// C3' app core, S2 U3 / L4 / U6: the full range editor sheet (gui.md §2.4, ui_layout_plan.md §3.4):
//   - 13 x 13 grid painted with click / drag / ⌥-drag / ⇧-rectangle (RangeStroke, pk_range.hpp), respecting
//     per-card suit toggles and per-combo locks;
//   - brush weight with −/+ field, slider and 0/25/50/75/100 presets;
//   - select presets (All, None, More presets… with Replace / Add mode);
//   - range arithmetic with the clipboard (+, −, Max, Min);
//   - preflop hand orders (built-in + saved library orders, Copy / Paste / Save / Reset) and the Top-X % /
//     From–To percentile slider;
//   - suit toggles + interactive combo tiles (2x2 suited, 3x2 pairs, 3x4 offsuit) with pin-to-paint,
//     per-combo weight painting and per-combo / per-class locking;
//   - clipboard importer supporting standard syntax and `[w]hand,hand[/w]` bracket weights;
//   - Swap with the other seat (staged locally in the sheet's own undo stack, committed atomically on OK).
// Toolkit-free; UI thread only.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/cards.hpp"
#include "app/hand_orders.hpp"
#include "app/pk_range.hpp"
#include "app/range_import.hpp"
#include "app/spot_setup.hpp"
#include "app/undo.hpp"

namespace gs::app {

class RangeSheet {
 public:
  // `text`: the range being edited (an invalid text opens as an empty range, with the text in the box).
  // `other_text` / `other_label`: the other seat's range and label, for Swap inside the editor (U6).
  RangeSheet(int seat, std::string title, const std::string& text, CardMask board, const std::string& other_text = {},
             std::string other_label = {});
  RangeSheet(const RangeSheet&) = delete;  // the undo steps refer to this object
  RangeSheet& operator=(const RangeSheet&) = delete;

  int seat() const { return seat_; }
  const std::string& title() const { return title_; }  // "Range: OOP (BB)"
  CardMask board() const { return board_; }
  const std::vector<float>& weights() const { return weights_; }
  const std::vector<uint8_t>& locked() const { return locked_; }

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
  // typing burst is one undo step (end_text closes it, as does any other edit). Accepts standard syntax
  // and `[w]hand[/w]` bracket weights.
  FieldCheck set_text(const std::string& text);
  void end_text();
  const std::string& text() const { return text_; }  // what the box shows
  const FieldCheck& text_check() const { return text_check_; }
  uint32_t text_revision() const { return text_rev_; }  // moves when the box must show text() again

  // ---- Buttons.
  bool invert();      // every unlocked combo: 1 - weight
  bool clear();       // every unlocked combo: 0
  bool select_all();  // every unlocked combo: 1
  // A whole range from outside the box (a Ranges file, the clipboard) as one undo step `label`; accepts
  // standard syntax and `[w]hand[/w]` bracket weights. An invalid text changes nothing and returns the error.
  FieldCheck replace_text(const std::string& text, const std::string& label);

  // ---- U6: Select presets (More presets…).
  struct Preset {
    std::string id;
    std::string title;
  };
  static const std::vector<Preset>& presets();
  bool preset_add() const { return preset_add_; }
  void toggle_preset_add() { preset_add_ = !preset_add_; }
  // Applies `preset_id` to unlocked, suit-matching combos (replaces unless `preset_add()` is true).
  bool apply_preset(std::string_view preset_id);

  // ---- U6: Range arithmetic (+, −, Max, Min) with clipboard range text.
  FieldCheck apply_arithmetic(RangeArithOp op, std::string_view clipboard_text);

  // ---- U6: Suit toggles (one 4-bit mask per hole card: bit 0=♣, 1=♦, 2=♥, 3=♠).
  const std::array<uint8_t, 2>& suit_masks() const { return suit_masks_; }
  bool suit_on(int row, int suit) const;
  bool suits_filtered() const { return suit_masks_[0] != 0x0Fu || suit_masks_[1] != 0x0Fu; }
  void toggle_suit(int row, int suit, bool solo = false);
  void reset_suits();

  // ---- L4 + U6: combo tiles of one class (hovered or pinned), pin-to-paint, per-combo weights & locks.
  struct ComboTile {
    int combo = -1;
    std::vector<int> cards;  // the hand's cards, high card first (card indices, cards.hpp): 2 in hold'em
    float weight = 0;
    bool blocked = false;
    bool locked = false;
    bool suit_match = true;
  };
  std::vector<ComboTile> combo_tiles(int cls) const;
  // Cards per hand in this editor's hand space (2: hold'em); the frame shows one suit-toggle row per card.
  int hand_cards() const { return 2; }
  int pinned_class() const { return pinned_class_; }
  void set_pinned_class(int cls);
  void toggle_pin(int cls);
  // Click on one combo tile: paints that single live unlocked combo with the brush (or toggles to 0 if already
  // at the brush weight; `erase` always paints 0). One undo step.
  bool click_combo(int combo, bool erase = false);
  bool toggle_combo_lock(int combo);
  bool toggle_class_lock(int cls);
  void lock_in_range();
  void unlock_all();
  int locked_count() const;
  bool class_has_lock(int cls) const;
  bool class_all_locked(int cls) const;
  std::array<bool, kNumClasses> locked_classes() const;

  // ---- U6: Preflop hand orders and Top-X % / From–To slider.
  const std::array<int, kNumClasses>& hand_order() const { return hand_order_; }
  const std::string& hand_order_id() const { return hand_order_id_; }
  const std::string& hand_order_title() const { return hand_order_title_; }
  bool set_hand_order(std::string id, std::string title, const std::array<int, kNumClasses>& order);
  // Updates active order id/title without changing weights (e.g., after saving the current order to disk).
  void set_hand_order_identity(std::string id, std::string title);
  bool reset_hand_order();
  std::string copy_hand_order() const { return format_hand_order(hand_order_); }
  FieldCheck paste_hand_order(std::string_view text, int* parsed_count = nullptr);

  bool from_to_mode() const { return from_to_mode_; }
  void set_from_to_mode(bool on);
  double top_from() const { return top_from_; }
  double top_to() const { return top_to_; }
  bool slider_applied() const { return slider_applied_; }
  std::string top_from_text() const;
  std::string top_to_text() const;
  // Updates the Top-X % or From–To range. `coalesce = true` (slider drag) coalesces until end_slider().
  void set_top_range(double from_pct, double to_pct, bool coalesce = false);
  void end_slider();
  void step_top(bool is_from, int direction);
  bool set_top_text(bool is_from, const std::string& text);

  // ---- U6: Swap with the other seat (staged locally in the sheet; committed atomically on OK).
  bool has_other_seat() const { return !other_label_.empty(); }
  const std::string& other_label() const { return other_label_; }
  bool swap_with_other();
  bool other_changed() const { return other_weights_ != other_opened_; }
  const std::vector<float>& other_weights() const { return other_weights_; }
  std::string other_result() const;

  // ---- L4 + U6: the editor's pull-down menus (File, Copy / Paste, Preflop orders, Selection, View, Range
  // Arithmetic) and the Select presets dropdown. `id` is a TreeTab action ("sheet.*").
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
  std::vector<MenuItem> preset_menu_items() const;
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
  bool changed() const;  // edited range or swapped other range differs from when the sheet opened

 private:
  void keep_locked(std::vector<float>& w) const;  // w[c] = weights_[c] for every locked combo
  struct SliderState {
    double from = 0.0;
    double to = 100.0;
    bool applied = false;
    bool from_to = false;
  };
  SliderState current_slider_state() const { return {top_from_, top_to_, slider_applied_, from_to_mode_}; }
  void apply_slider_state(const SliderState& s);
  void replace(std::vector<float> w, const std::string& label, std::optional<SliderState> after_slider = std::nullopt,
               std::optional<SliderState> before_slider = std::nullopt);
  void refresh_text();
  std::string top_undo_label() const;

  int seat_;
  std::string title_;
  CardMask board_;
  std::vector<float> weights_, opened_;
  std::vector<float> other_weights_, other_opened_;
  std::string other_label_;
  std::vector<uint8_t> locked_;
  std::array<uint8_t, 2> suit_masks_ = {0x0Fu, 0x0Fu};
  int pinned_class_ = -1;
  bool preset_add_ = false;
  std::array<int, kNumClasses> hand_order_;
  std::string hand_order_id_;
  std::string hand_order_title_;
  bool from_to_mode_ = false;
  double top_from_ = 0.0;
  double top_to_ = 100.0;
  bool slider_applied_ = false;
  std::optional<std::vector<float>> slider_before_;
  SliderState slider_before_state_;
  SliderState stroke_before_state_;
  float brush_ = 1.0f;
  bool show_weights_ = true;
  RangeStroke stroke_;
  UndoStack undo_;
  std::string text_;
  FieldCheck text_check_;
  uint32_t text_rev_ = 0;
  std::optional<std::vector<float>> text_before_;  // weights at the start of a typing burst
  SliderState text_before_state_;
};

}  // namespace gs::app
