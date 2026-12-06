#include "app/pk_cards.hpp"

#include <algorithm>
#include <cctype>

namespace gs::app {

std::string suit_symbol(int suit) {
  static const char* const symbols[] = {"♣", "♦", "♥", "♠"};  // ♣ ♦ ♥ ♠
  return suit >= 0 && suit < 4 ? symbols[suit] : "?";
}

std::string card_face(int card) {
  if (card < 0 || card >= kNumCards) return "";
  return std::string(1, rank_char(card_rank(card))) + suit_symbol(card_suit(card));
}

Rgb suit_color(int suit, bool four_color, const Rgb& ink) {
  static const Rgb red = *Rgb::from_hex("#D0312D");
  static const Rgb green = *Rgb::from_hex("#2E8B3A");
  static const Rgb blue = *Rgb::from_hex("#2F6FD0");
  switch (suit) {
    case 0:
      return four_color ? green : ink;
    case 1:
      return four_color ? blue : red;
    case 2:
      return red;
    default:
      return ink;
  }
}

namespace {
PickerCard make(int card, PickerState state, int representative) {
  PickerCard p;
  p.card = card;
  p.label = card_face(card);
  p.state = state;
  p.representative = representative;
  switch (state) {
    case PickerState::kAvailable:
      p.description = p.label;
      break;
    case PickerState::kDead:
      p.description = p.label + ": dead";
      break;
    case PickerState::kIsomorphic:
      p.description = p.label + ": solved as " + card_face(representative);
      break;
    case PickerState::kCurrent:
      p.description = p.label + ": current card";
      if (representative >= 0 && representative != card) p.description += ", solved as " + card_face(representative);
      break;
  }
  return p;
}
}  // namespace

std::vector<PickerCard> picker_cards(const gs::api::ChanceView& chance, int current) {
  std::vector<PickerCard> out;
  out.reserve(kNumCards);
  for (int c = 0; c < kNumCards; ++c) {
    PickerState s = PickerState::kDead;
    int rep = -1;
    for (const auto& o : chance.cards) {
      if (o.card != c) continue;
      if (o.state == gs::api::CardState::kDealt) s = PickerState::kAvailable, rep = c;
      if (o.state == gs::api::CardState::kIsomorphic) {
        s = o.representative >= 0 && o.representative != c ? PickerState::kIsomorphic : PickerState::kAvailable;
        rep = o.representative >= 0 ? o.representative : c;
      }
      break;
    }
    if (c == current && s != PickerState::kDead) s = PickerState::kCurrent;
    out.push_back(make(c, s, rep));
  }
  return out;
}

std::vector<PickerCard> picker_cards(CardMask dead, std::span<const int> selected) {
  std::vector<PickerCard> out;
  out.reserve(kNumCards);
  for (int c = 0; c < kNumCards; ++c) {
    PickerState s = (dead >> c) & 1 ? PickerState::kDead : PickerState::kAvailable;
    if (std::find(selected.begin(), selected.end(), c) != selected.end()) s = PickerState::kCurrent;
    out.push_back(make(c, s, s == PickerState::kDead ? -1 : c));
  }
  return out;
}

int picker_column(int card) { return 12 - card_rank(card); }
int picker_row(int card) { return 3 - card_suit(card); }

int picker_step(int card, int drow, int dcol) {
  if (card < 0 || card >= kNumCards) return make_card(12, 3);
  const int col = std::clamp(picker_column(card) + dcol, 0, 12);
  const int row = std::clamp(picker_row(card) + drow, 0, 3);
  return make_card(12 - col, 3 - row);
}

namespace {

// Bytes of the UTF-8 sequence starting with `lead` (1 for ASCII and stray continuation bytes).
size_t utf8_length(unsigned char lead) {
  return lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
}

}  // namespace

std::optional<int> CardTyping::feed(std::string_view text) {
  for (size_t i = 0; i < text.size();) {
    const auto lead = static_cast<unsigned char>(text[i]);
    const size_t len = std::min(utf8_length(lead), text.size() - i);
    if (len > 1) {
      // Private use U+E000..U+F8FF (UTF-8 EE xx xx, EF 80..A3 xx): Slint's arrow, function and editing
      // keys. Not typing: ignored, the pending rank stays. Any other non-ASCII character cannot be part of
      // a card: start over.
      const bool private_use = lead == 0xEE || (lead == 0xEF && static_cast<unsigned char>(text[i + 1]) <= 0xA3);
      if (!private_use) buf_.clear();
      i += len;
      continue;
    }
    ++i;
    const char ch = char(std::tolower(lead));
    if (std::isspace(lead)) {  // Space, Tab, Return: start over
      buf_.clear();
      continue;
    }
    if (lead < 0x20 || lead == 0x7F) continue;  // modifier and editing keys (Shift = U+0010, Delete): ignored
    const std::string next = buf_ + ch;
    // A rank ("8", "t", "1" of "10"), a rank and a suit ("8d", "10d").
    if (auto c = parse_card(next)) {
      buf_.clear();
      return c;
    }
    const bool prefix = next == "1" || next == "10" ||
                        (next.size() == 1 && std::string_view("23456789tjqka").find(ch) != std::string_view::npos);
    if (prefix) {
      buf_ = next;
      continue;
    }
    // Cannot continue: start over with this key.
    buf_.clear();
    const std::string one(1, ch);
    if (one == "1" || std::string_view("23456789tjqka").find(ch) != std::string_view::npos) buf_ = one;
  }
  return std::nullopt;
}

std::vector<BoardSlot> board_slots(std::span<const int32_t> board, int slot_count) {
  slot_count = std::max<int>(slot_count, int(board.size()));
  static const char* const names[] = {"Flop 1", "Flop 2", "Flop 3", "Turn", "River"};
  std::vector<BoardSlot> out(size_t(std::max(0, slot_count)));
  for (int i = 0; i < slot_count; ++i) {
    BoardSlot& s = out[size_t(i)];
    s.card = i < int(board.size()) ? board[size_t(i)] : -1;
    s.label = card_face(s.card);
    const std::string name = i < 5 ? names[i] : "Card " + std::to_string(i + 1);
    s.description = name + ": " + (s.card >= 0 ? s.label : "empty");
  }
  return out;
}

std::string board_description(std::span<const int32_t> board) {
  if (board.empty()) return "No board";
  std::string s = "Board";
  for (const int c : board) s += " " + card_face(c);
  return s;
}

}  // namespace gs::app
