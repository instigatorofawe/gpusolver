// C3' card navigation (U4a, gui.md §2.8): the vertical-browsing rules on canonical paths, the card picker's
// deal path, ⌘K's target and the engine fallback cut (card_nav.hpp). Pure functions; no engine.
#include <array>

#include "app/card_nav.hpp"
#include "test_framework.hpp"

using namespace gs::app;

namespace {
int C(const char* s) { return *parse_card(s); }
const std::array<int32_t, 3> kFlop = {C("Qs"), C("Jh"), C("2h")};  // the stub's and S3's board
}  // namespace

TEST(app_card_nav_commands_and_moves) {
  CHECK(card_move_for("nav.rank_next") == std::make_pair(CardMove::kRankUp, false));
  CHECK(card_move_for("nav.rank_prev") == std::make_pair(CardMove::kRankDown, false));
  CHECK(card_move_for("nav.suit_next") == std::make_pair(CardMove::kSuitNext, false));
  CHECK(card_move_for("nav.suit_prev") == std::make_pair(CardMove::kSuitPrev, false));
  CHECK(card_move_for("nav.outer_rank_next") == std::make_pair(CardMove::kRankUp, true));
  CHECK(card_move_for("nav.outer_suit_prev") == std::make_pair(CardMove::kSuitPrev, true));
  CHECK(!card_move_for("nav.choose_card"));
  CHECK(!card_move_for("nav.up"));

  const CardMask none = 0;
  CHECK(moved_card(C("8d"), CardMove::kRankUp, none) == C("9d"));
  CHECK(moved_card(C("8d"), CardMove::kRankDown, none) == C("7d"));
  CHECK(moved_card(C("Ad"), CardMove::kRankUp, none) == C("2d"));  // wraps
  CHECK(moved_card(C("2d"), CardMove::kRankDown, none) == C("Ad"));
  CHECK(moved_card(C("8c"), CardMove::kSuitNext, none) == C("8d"));  // c d h s
  CHECK(moved_card(C("8s"), CardMove::kSuitNext, none) == C("8c"));
  CHECK(moved_card(C("8c"), CardMove::kSuitPrev, none) == C("8s"));
  // Dead cards are skipped.
  const CardMask dead = (CardMask{1} << C("9d")) | (CardMask{1} << C("Td"));
  CHECK(moved_card(C("8d"), CardMove::kRankUp, dead) == C("Jd"));
  const CardMask q = (CardMask{1} << C("Qs"));
  CHECK(moved_card(C("Qh"), CardMove::kSuitNext, q) == C("Qc"));
  CardMask all_d = 0;
  for (int r = 0; r < 13; ++r) all_d |= CardMask{1} << make_card(r, 1);
  CHECK(!moved_card(C("8d"), CardMove::kRankUp, all_d & ~(CardMask{1} << C("8d"))));
  CHECK(!moved_card(-1, CardMove::kRankUp, none));

  CHECK(path_steps("-").empty());
  CHECK(path_steps("X/B18/C").size() == 3);
  CHECK(join_steps(path_steps("X/B18/C/D8d"), 3) == "X/B18/C");
  CHECK(join_steps(path_steps("X"), 0) == "-");
  const auto deals = deal_steps("X/X/D8d/X/B41/C/D3c/X");
  CHECK_EQ(deals.size(), size_t(2));
  CHECK(deals[0].step == 2 && deals[0].card == C("8d"));
  CHECK(deals[1].step == 6 && deals[1].card == C("3c"));
  CHECK(dead_before("X/X/D8d/X/X/D3c", 5, kFlop) ==
        ((CardMask{1} << C("Qs")) | (CardMask{1} << C("Jh")) | (CardMask{1} << C("2h")) | (CardMask{1} << C("8d"))));
}

TEST(app_card_nav_vertical_paths) {
  // ⌘↑ / ⌘↓ / ⌘→ / ⌘← on the turn card, keeping the line below.
  auto r = vertical_path("X/B18/C/D8d/X", kFlop, CardMove::kRankUp, false);
  CHECK(r && r->path == "X/B18/C/D9d/X" && r->step == 3 && r->card == C("9d") && !r->truncated && r->note.empty());
  r = vertical_path("X/B18/C/D8d/X", kFlop, CardMove::kSuitNext, false);
  CHECK(r && r->path == "X/B18/C/D8h/X");
  r = vertical_path("X/B18/C/DJd", kFlop, CardMove::kSuitNext, false);  // Jh is on the board
  CHECK(r && r->path == "X/B18/C/DJs");
  r = vertical_path("X/B18/C/DTs", kFlop, CardMove::kRankUp, false);
  CHECK(r && r->path == "X/B18/C/DJs");
  r = vertical_path("X/B18/C/DJs", kFlop, CardMove::kRankUp, false);  // Qs on the board: Ks
  CHECK(r && r->path == "X/B18/C/DKs");
  // On the river the inner card is the river, the outer (⇧⌘) the turn.
  const char* river = "X/X/D8d/X/X/D3c/X";
  r = vertical_path(river, kFlop, CardMove::kRankUp, false);
  CHECK(r && r->path == "X/X/D8d/X/X/D4c/X");
  r = vertical_path(river, kFlop, CardMove::kRankUp, true);
  CHECK(r && r->path == "X/X/D9d/X/X/D3c/X" && r->step == 2);
  // The inner card skips the turn card (dead there).
  r = vertical_path("X/X/D8d/X/X/D7d", kFlop, CardMove::kRankUp, false);
  CHECK(r && r->path == "X/X/D8d/X/X/D9d");
  // The outer card becomes the river card: the line stops at the river chance node (deepest common node).
  r = vertical_path("X/X/D8d/X/X/D9d/B5", kFlop, CardMove::kRankUp, true);
  CHECK(r && r->path == "X/X/D9d/X/X" && r->truncated && !r->note.empty());
  // No chance node above: nothing to do.
  CHECK(!vertical_path("X/B18", kFlop, CardMove::kRankUp, false));
  CHECK(!vertical_path("-", kFlop, CardMove::kRankUp, false));
  CHECK(!vertical_path("X/X/D8d/X", kFlop, CardMove::kRankUp, true));  // no outer card on the turn
}

TEST(app_card_nav_deal_and_choose) {
  // At a chance node without a card: deal one.
  auto r = deal_path("X/B18/C", "X/B18/C", kFlop, C("8d"));
  CHECK(r && r->path == "X/B18/C/D8d" && r->step == 3);
  // Replace the card of an earlier chance box, keeping the line below.
  r = deal_path("X/B18/C/D8d/X/B30", "X/B18/C", kFlop, C("9c"));
  CHECK(r && r->path == "X/B18/C/D9c/X/B30");
  // The same card is fine (a no-op path).
  r = deal_path("X/B18/C/D8d/X", "X/B18/C", kFlop, C("8d"));
  CHECK(r && r->path == "X/B18/C/D8d/X");
  // Dead: a board card, or the turn card at the river chance node.
  CHECK(!deal_path("X/B18/C", "X/B18/C", kFlop, C("Qs")));
  CHECK(!deal_path("X/X/D8d/X/X", "X/X/D8d/X/X", kFlop, C("8d")));
  // The chance path must be on the line and followed by a deal (or be the node itself).
  CHECK(!deal_path("X/B18", "X", kFlop, C("8d")));
  CHECK(!deal_path("X/X/D8d", "B18/C", kFlop, C("8d")));
  CHECK(!deal_path("X/B18/C", "X/B18/C/D8d", kFlop, C("8d")));
  CHECK(!deal_path("X/B18/C", "X/B18/C", kFlop, 52));
  // Changing the turn to the river's card cuts the line at the river chance node.
  r = deal_path("X/X/D8d/X/X/D9d/X", "X/X", kFlop, C("9d"));
  CHECK(r && r->path == "X/X/D9d/X/X" && r->truncated);

  // ⌘K: the chance node itself, else the one before the last deal.
  CHECK(choose_card_target("X/B18/C", true) == std::optional<std::string>("X/B18/C"));
  CHECK(choose_card_target("X/B18/C/D8d/X", false) == std::optional<std::string>("X/B18/C"));
  CHECK(choose_card_target("X/X/D8d/X/X/D3c", false) == std::optional<std::string>("X/X/D8d/X/X"));
  CHECK(!choose_card_target("X/B18", false));

  // The engine fallback: cut before the token it could not follow, after the changed step.
  CHECK(cut_at_token("X/B18/C/D9d/B999/X", 3, "B999") == std::optional<std::string>("X/B18/C/D9d"));
  CHECK(cut_at_token("X/X/D8d/X/X", 2, "X") == std::optional<std::string>("X/X/D8d"));
  CHECK(!cut_at_token("X/B18/C/D9d", 3, "B999"));
  CHECK(!cut_at_token("B999/C/D9d", 2, "B999"));  // only after the changed step
}

// UA1 (unified_app.md §3.3): the 3-card flop step of a preflop-rooted tree ("DQsJh2h", node_paths.md §8).
TEST(app_card_nav_flop_steps) {
  const std::array<int32_t, 0> none{};
  const char* root = "F/F/F/R250/F/C";  // BTN opens, BB calls: the flop root
  // Deal steps: a flop has three cards (card = the last), turn and river one.
  const auto deals = deal_steps("C/X/DQsJh2h/X/X/D8d/B30");
  CHECK_EQ(deals.size(), size_t(2));
  CHECK(deals[0].step == 2 && deals[0].flop() && deals[0].card == C("2h"));
  CHECK(deals[0].cards == (std::vector<int>{C("Qs"), C("Jh"), C("2h")}));
  CHECK(deals[1].step == 5 && !deals[1].flop() && deals[1].cards == std::vector<int>{C("8d")});
  CHECK(!deal_step_cards("DQsJh"));    // two cards: not a deal step here
  CHECK(!deal_step_cards("DQsJhxx"));  // malformed
  CHECK(!deal_step_cards("B30"));
  CHECK(dead_before("C/X/DQsJh2h/X/X/D8d", 5, none) ==
        ((CardMask{1} << C("Qs")) | (CardMask{1} << C("Jh")) | (CardMask{1} << C("2h"))));
  // The flop step is written in canonical order (descending), whatever order the cards were picked in.
  CHECK(flop_step({C("2h"), C("Qs"), C("Jh")}) == std::optional<std::string>("DQsJh2h"));
  CHECK(flop_step({C("Ah"), C("Ac"), C("As")}) == std::optional<std::string>("DAsAhAc"));
  CHECK(!flop_step({C("2h"), C("2h"), C("Jh")}));
  CHECK(!flop_step({C("2h"), 52, C("Jh")}));

  // Deal a flop at the root; replace it on a longer line, keeping the line below.
  auto r = deal_flop_path(root, root, none, {C("2h"), C("Qs"), C("Jh")});
  CHECK(r && r->path == std::string(root) + "/DQsJh2h" && r->step == 6 && !r->truncated);
  r = deal_flop_path("C/X/DQsJh2h/X/B30", "C/X", none, {C("Kd"), C("7c"), C("7h")});
  CHECK(r && r->path == "C/X/DKd7h7c/X/B30");
  // The new flop holds the turn card: the line stops at the turn chance node.
  r = deal_flop_path("C/X/DQsJh2h/X/X/D8d/X", "C/X", none, {C("8d"), C("7c"), C("7h")});
  CHECK(r && r->path == "C/X/D8d7h7c/X/X" && r->truncated && !r->note.empty());
  // Repeated or dead cards; a one-card step is not a flop; a one-card deal never replaces a flop.
  CHECK(!deal_flop_path(root, root, none, {C("2h"), C("2h"), C("Jh")}));
  CHECK(!deal_flop_path("X/B18/C", "X/B18/C", kFlop, {C("Qs"), C("7c"), C("7h")}));
  CHECK(!deal_flop_path("X/B18/C/D8d", "X/B18/C", kFlop, {C("Ks"), C("7c"), C("7h")}));
  CHECK(!deal_path("C/X/DQsJh2h/X", "C/X", none, C("8d")));

  // Vertical browsing moves one card of the flop (slot 0-2 in canonical order; default the last), keeping the line.
  r = vertical_path("C/X/DQsJh2h/X", none, CardMove::kRankUp, false);
  CHECK(r && r->path == "C/X/DQsJh3h/X" && r->card == C("3h") && r->step == 2);
  r = vertical_path("C/X/DQsJh2h/X", none, CardMove::kRankUp, false, 0);
  CHECK(r && r->path == "C/X/DKsJh2h/X" && r->card == C("Ks"));
  r = vertical_path("C/X/DQsJh2h/X", none, CardMove::kRankDown, false, 1);  // Jh -> Th
  CHECK(r && r->path == "C/X/DQsTh2h/X");
  // The moved card is re-sorted: 2h down wraps to Ah, which becomes the first card.
  r = vertical_path("C/X/DQsJh2h", none, CardMove::kRankDown, false, 2);
  CHECK(r && r->path == "C/X/DAhQsJh" && r->card == C("Ah"));
  r = vertical_path("C/X/DQsJh2h", none, CardMove::kSuitNext, false, 0);  // Qs -> Qc (wraps)
  CHECK(r && r->path == "C/X/DQcJh2h");
  r = vertical_path("C/X/DQsJh2h", none, CardMove::kRankUp, false, 1);  // Jh -> Qh (Qs is another suit)
  CHECK(r && r->path == "C/X/DQsQh2h");
  r = vertical_path("C/X/DQhJh2h", none, CardMove::kRankUp, false, 1);  // the other flop cards are dead: Kh
  CHECK(r && r->path == "C/X/DKhQh2h");
  // On the turn the inner card is the turn, the outer (⇧⌘) the flop.
  r = vertical_path("C/X/DQsJh2h/X/X/D8d", none, CardMove::kRankUp, false);
  CHECK(r && r->path == "C/X/DQsJh2h/X/X/D9d");
  r = vertical_path("C/X/DQsJh2h/X/X/D8d", none, CardMove::kRankUp, true, 2);
  CHECK(r && r->path == "C/X/DQsJh3h/X/X/D8d");
  // ⌘K at a flop node picks the flop root.
  CHECK(choose_card_target("C/X/DQsJh2h/X", false) == std::optional<std::string>("C/X"));
}
