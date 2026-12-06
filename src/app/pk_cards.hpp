// C3' app core, PokerUI port (S1 components): data of the CardPicker and BoardSlots components (gui.md §2.8,
// §2.3 "Board", §5.2): card faces with suit symbols, picker states (available, isomorphic, dead, current),
// descriptions for tooltips and screen readers, suit colours (two- or four-colour deck, gui.md §2.13),
// keyboard movement and typed card entry. Port of the SwiftUI app's PokerUI Cards.swift / Styling.swift
// (git show b845c16:apps/mac/Packages/SuiteKit/Sources/PokerUI/...).
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "app/cards.hpp"
#include "app/palette.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

std::string suit_symbol(int suit);  // 0 c -> "♣", 1 d -> "♦", 2 h -> "♥", 3 s -> "♠"
std::string card_face(int card);    // "Q♠"; "" for -1 or out of range
// Suit colours: two-colour deck = red hearts and diamonds on a dark ink; four-colour deck = green clubs,
// blue diamonds, red hearts, dark spades. `ink` is the spade (and two-colour club) colour.
Rgb suit_color(int suit, bool four_color, const Rgb& ink = Rgb{0.07, 0.07, 0.07});

// Picker state; the numbers are the CardData.state values of the C10' contract (types.slint).
enum class PickerState : uint8_t { kAvailable = 0, kIsomorphic = 1, kDead = 2, kCurrent = 3 };

struct PickerCard {
  int card = 0;
  std::string label;  // "8♦"
  PickerState state = PickerState::kAvailable;
  int representative = -1;   // kIsomorphic: the card it is solved as
  std::string description;   // "8♦", "8♦: dead", "8♦: solved as 8♣", "8♦: current card"
  bool pickable() const { return state != PickerState::kDead; }
};

// 52 entries in card-index order (2c 2d 2h 2s 3c ...), as the CardPicker's `cards` input.
// A chance node's cards (C1 ChanceView), `current` = the card dealt on the current line (-1 = none). Cards
// the view does not list are dead.
std::vector<PickerCard> picker_cards(const gs::api::ChanceView& chance, int current = -1);
// A setup board picker: `dead` cards cannot be picked, `selected` cards are drawn as current.
std::vector<PickerCard> picker_cards(CardMask dead, std::span<const int> selected);

// Keyboard movement in the picker's 13 x 4 layout (columns A..2 left to right, rows ♠ ♥ ♦ ♣ top to bottom):
// `dcol` +1 = one rank lower (to the right), `drow` +1 = the next suit row down. Clamped at the edges.
// card < 0 starts at A♠.
int picker_step(int card, int drow, int dcol);
// Grid position of a card in that layout.
int picker_column(int card);  // 0 = A .. 12 = 2
int picker_row(int card);     // 0 = ♠ .. 3 = ♣

// Typed card entry ("8d", "Td", "10d", "as"): feed one key's text at a time. Returns the card once a rank
// and a suit have been typed, then starts over. A key that cannot continue a card resets the buffer and is
// tried as the start of a new one; whitespace resets it. Non-printable key texts (Slint's modifier keys such
// as Shift = U+0010, Delete, and the private-use arrow / function keys) are ignored and keep the buffer, so
// "8" then Shift+"D" types 8d.
class CardTyping {
 public:
  std::optional<int> feed(std::string_view text);
  const std::string& pending() const { return buf_; }
  void reset() { buf_.clear(); }

 private:
  std::string buf_;
};

// BoardSlots: `slot_count` slots (5 for a postflop board, 3 for a flop picker), the dealt cards first.
struct BoardSlot {
  int card = -1;      // -1 = empty
  std::string label;  // "Q♠", "" when empty
  std::string description;  // "Flop 1: Q♠", "Turn: empty"
};
std::vector<BoardSlot> board_slots(std::span<const int32_t> board, int slot_count = 5);
std::string board_description(std::span<const int32_t> board);  // "Board Q♠ J♥ 2♥" or "No board"

}  // namespace gs::app
