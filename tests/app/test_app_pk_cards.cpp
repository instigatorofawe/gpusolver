// PokerUI port (S1 components), cards: card faces, picker states from the C7 chance fixture, keyboard
// movement, typed entry, board slots, suit colours.
#include <nlohmann/json.hpp>
#include <set>

#include "app/cards.hpp"
#include "app/pk_cards.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

namespace {
api::ChanceView load_chance(const std::string& name) {
  const auto d = nlohmann::json::parse(test::read_text(test::source_path("tests/fixtures/api/" + name + ".json")));
  api::ChanceView v;
  v.path = d.at("path");
  for (const auto& c : d.at("cards")) {
    api::CardOutcome o;
    o.card = c.at("card");
    const std::string s = c.at("state");
    o.state = s == "dealt" ? api::CardState::kDealt : s == "isomorphic" ? api::CardState::kIsomorphic : api::CardState::kDead;
    o.representative = c.at("representative");
    v.cards.push_back(o);
  }
  return v;
}
int card(const char* s) { return *parse_card(s); }
}  // namespace

TEST(app_pk_card_faces) {
  CHECK(card_face(card("Qs")) == "Q♠");
  CHECK(card_face(card("8d")) == "8♦");
  CHECK(card_face(card("Th")) == "T♥");
  CHECK(card_face(card("2c")) == "2♣");
  CHECK(card_face(-1).empty() && card_face(52).empty());
  // Two-colour deck: hearts and diamonds share the red; four-colour: four distinct colours.
  CHECK(suit_color(1, false) == suit_color(2, false));
  CHECK(suit_color(0, false) == suit_color(3, false));
  std::set<uint32_t> four;
  for (int s = 0; s < 4; ++s) four.insert(suit_color(s, true).argb());
  CHECK_EQ(four.size(), size_t(4));
  const Rgb light{0.9, 0.9, 0.9};
  CHECK(suit_color(3, false, light) == light);  // the ink is the caller's (dark theme)
}

TEST(app_pk_picker_from_chance) {
  const api::ChanceView ch = load_chance("chance_X_B18_C");
  const auto cards = picker_cards(ch, card("8d"));
  CHECK_EQ(cards.size(), size_t(52));
  int avail = 0, iso = 0, dead = 0, current = 0;
  for (int c = 0; c < 52; ++c) {
    const PickerCard& p = cards[size_t(c)];
    CHECK_EQ(p.card, c);
    CHECK(p.label == card_face(c));
    avail += p.state == PickerState::kAvailable;
    iso += p.state == PickerState::kIsomorphic;
    dead += p.state == PickerState::kDead;
    current += p.state == PickerState::kCurrent;
    if (p.state == PickerState::kIsomorphic) {
      CHECK(p.representative >= 0 && p.representative != c);
      CHECK(p.description == p.label + ": solved as " + card_face(p.representative));
    }
    if (p.state == PickerState::kDead) CHECK(!p.pickable() && p.description == p.label + ": dead");
  }
  // The fixture: 36 dealt, 13 isomorphic, 3 dead (QsJh2h); 8d (isomorphic to 8c) is the current card.
  CHECK_EQ(dead, 3);
  CHECK_EQ(iso + current, 13);
  CHECK_EQ(avail, 36);
  CHECK_EQ(current, 1);
  CHECK(cards[size_t(card("8d"))].description == "8♦: current card, solved as 8♣");
  CHECK_EQ(cards[size_t(card("8d"))].representative, card("8c"));
  CHECK(cards[size_t(card("Qs"))].state == PickerState::kDead);
  CHECK(cards[size_t(card("2d"))].state == PickerState::kIsomorphic && cards[size_t(card("2d"))].representative == card("2c"));
  // A card missing from the view is dead.
  api::ChanceView partial;
  partial.cards = {{0, api::CardState::kDealt, 0}};
  const auto p = picker_cards(partial);
  CHECK(p[0].state == PickerState::kAvailable && p[1].state == PickerState::kDead);
}

TEST(app_pk_picker_for_board) {
  const int32_t board[] = {card("Qs"), card("Jh")};
  const int sel[] = {card("Qs"), card("Jh")};
  const auto cards = picker_cards(CardMask{1} << card("2c"), sel);
  CHECK(cards[size_t(card("2c"))].state == PickerState::kDead);
  CHECK(cards[size_t(card("Qs"))].state == PickerState::kCurrent);
  CHECK(cards[size_t(card("As"))].state == PickerState::kAvailable);
  (void)board;
}

TEST(app_pk_picker_keyboard) {
  CHECK_EQ(picker_column(card("As")), 0);
  CHECK_EQ(picker_row(card("As")), 0);
  CHECK_EQ(picker_column(card("2c")), 12);
  CHECK_EQ(picker_row(card("2c")), 3);
  CHECK_EQ(picker_step(-1, 0, 0), card("As"));
  CHECK_EQ(picker_step(card("As"), 0, 1), card("Ks"));   // right = one rank lower
  CHECK_EQ(picker_step(card("As"), 1, 0), card("Ah"));   // down = the next suit row (♠ ♥ ♦ ♣)
  CHECK_EQ(picker_step(card("As"), -1, -1), card("As"));  // clamped
  CHECK_EQ(picker_step(card("2c"), 1, 1), card("2c"));
  CHECK_EQ(picker_step(card("8d"), 1, 0), card("8c"));
}

TEST(app_pk_card_typing) {
  CardTyping t;
  CHECK(!t.feed("8"));
  CHECK(t.pending() == "8");
  auto c = t.feed("d");
  CHECK(c && *c == card("8d"));
  CHECK(t.pending().empty());
  CHECK(!t.feed("1") && !t.feed("0"));
  c = t.feed("H");
  CHECK(c && *c == card("Th"));
  c = t.feed("As");  // several characters in one event
  CHECK(c && *c == card("As"));
  CHECK(!t.feed("x"));  // not a rank: ignored
  CHECK(t.pending().empty());
  CHECK(!t.feed("k") && !t.feed("q"));  // "kq" cannot be a card: q starts over
  CHECK(t.pending() == "q");
  c = t.feed("c");
  CHECK(c && *c == card("Qc"));
  CHECK(!t.feed("9") && !t.feed(" "));  // space resets
  CHECK(t.pending().empty());
  // Non-printable key texts keep the pending rank: Shift (U+0010) between "8" and "D", Delete, F1 (U+F704).
  CHECK(!t.feed("8") && !t.feed("\x10"));
  CHECK(t.pending() == "8");
  CHECK(!t.feed("\x7f") && !t.feed("\xEF\x9C\x84"));
  CHECK(t.pending() == "8");
  c = t.feed("D");
  CHECK(c && *c == card("8d"));
  // Other non-ASCII text cannot be part of a card: it starts over.
  CHECK(!t.feed("k") && !t.feed("\xC3\xA9"));  // é
  CHECK(t.pending().empty());
}

TEST(app_pk_board_slots) {
  const int32_t flop[] = {card("Qs"), card("Jh"), card("2h")};
  const auto s = board_slots(flop);
  CHECK_EQ(s.size(), size_t(5));
  CHECK(s[0].label == "Q♠" && s[0].card == card("Qs"));
  CHECK(s[3].card == -1 && s[3].label.empty() && s[3].description == "Turn: empty");
  CHECK(s[2].description == "Flop 3: 2♥");
  CHECK_EQ(board_slots(flop, 3).size(), size_t(3));
  CHECK_EQ(board_slots({}, 3).size(), size_t(3));
  CHECK(board_description(flop) == "Board Q♠ J♥ 2♥");
  CHECK(board_description({}) == "No board");
}
