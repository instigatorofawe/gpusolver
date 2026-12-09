// C3' app core: card navigation in the browser (gui.md §2.8 "Vertical browsing", the card picker of the line
// view, typing a card at a chance node). Pure functions over canonical paths (C4, node_paths.md §1): the
// dealt cards are the path's "D" steps, so a burst of ⌘↓ presses works on the requested path before any
// answer has arrived (D7: latest wins).
//
// Rules (U4a):
// * ⌘↑ / ⌘↓ change the rank, ⌘→ / ⌘← the suit of the card dealt at the nearest chance node above the
//   current node; ⇧⌘ + arrows the same for the outer chance node (the turn while on the river). The action
//   line below the card is kept. Ranks and suits wrap around (2 after A, ♣ after ♠) and skip dead cards
//   (the root board and the cards dealt before it on the path).
// * If a card dealt later on the line is the new card (a river 8c when the turn becomes 8c), the line stops
//   at that later chance node, "the deepest common node", and the result carries a note for the status bar.
// * Picking a card in the line view's card picker replaces the card of that chance box the same way; at a
//   chance node without a card yet it deals one (typing "8d" does the same).
// * UA1 (unified_app.md §3.3): a flop dealt inside a preflop-rooted tree is one 3-card step ("DQsJh2h",
//   node_paths.md §8). The flop's cards are written in the engine's canonical order (descending card index), so
//   the requested path is the one the engine answers with; their suits are the user's. ⌘ arrows move one card
//   of the flop (`flop_slot`, 0-2 in that order), the other two flop cards being dead for it.
#pragma once

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/cards.hpp"

namespace gs::app {

enum class CardMove : uint8_t { kRankUp, kRankDown, kSuitNext, kSuitPrev };

// nav.rank_next / rank_prev / suit_next / suit_prev and nav.outer_* -> (move, outer). nullopt otherwise.
std::optional<std::pair<CardMove, bool>> card_move_for(std::string_view command_id);

// The live card after `card` in the direction of `m` (wrapping), skipping `dead`; nullopt when none is live.
std::optional<int> moved_card(int card, CardMove m, CardMask dead);

// Steps of a canonical path ("-" -> none), and back.
std::vector<std::string> path_steps(std::string_view path);
std::string join_steps(const std::vector<std::string>& steps, size_t count);

// The path's deal steps: step index and card(s), in path order. A flop step (3 cards) has `card` = its last card
// and every card in `cards`; a one-card step has cards == {card}.
struct DealStep {
  size_t step = 0;
  int card = -1;
  std::vector<int> cards;
  bool flop() const { return cards.size() == 3; }
};
std::vector<DealStep> deal_steps(std::string_view path);
// The cards of a deal step ("D8d" -> {8d}, "DQsJh2h" -> {Qs, Jh, 2h}); nullopt when it is not a 1- or 3-card deal.
std::optional<std::vector<int>> deal_step_cards(std::string_view step);
// The flop step of three distinct cards in canonical order ("DQsJh2h": descending card index); nullopt when a card
// repeats or is out of range.
std::optional<std::string> flop_step(std::array<int, 3> cards);

struct CardNavResult {
  std::string path;     // the new canonical path
  int card = -1;        // the card dealt at the changed chance node (a flop: the card that changed, else its last)
  size_t step = 0;      // its step index in `path`
  bool truncated = false;
  std::string note;     // why the line stops early ("" when it is kept whole)
};

// ⌘ / ⇧⌘ + arrows from `path` (root board `root_board`). nullopt: no such chance node above, or no other
// live card in that direction. At a flop step the card in `flop_slot` (0-2, canonical order; out of range: the
// last) moves.
std::optional<CardNavResult> vertical_path(std::string_view path, std::span<const int32_t> root_board,
                                           CardMove m, bool outer, int flop_slot = 2);

// Replaces (or, when `chance_path` is the node itself, adds) the card dealt at the chance node `chance_path`
// on the line `path` with `card`, keeping the line below it. `chance_path` must be `path` or a prefix of it
// followed by a deal step. nullopt when `card` is dead there (board or an earlier deal) or the paths do not
// fit.
std::optional<CardNavResult> deal_path(std::string_view path, std::string_view chance_path,
                                       std::span<const int32_t> root_board, int card);
// UA1: the same for the 3-card flop deal at `chance_path` (the node itself, or a flop step of the line): the three
// cards in canonical order. nullopt when a card repeats or is dead there, or the step there is not a flop.
std::optional<CardNavResult> deal_flop_path(std::string_view path, std::string_view chance_path,
                                            std::span<const int32_t> root_board, std::array<int, 3> cards);

// The chance node whose card ⌘K (Choose Card…) changes: `path` itself when it is a chance node
// (`at_chance`), else the node before its last deal step; nullopt when there is none.
std::optional<std::string> choose_card_target(std::string_view path, bool at_chance);

// Dead cards at the chance node reached after `steps` steps of `path`: the root board and earlier deals.
CardMask dead_before(std::string_view path, size_t steps, std::span<const int32_t> root_board);

// UA1 (unified_app.md §3.3, "random flop"): the 1,755 flop classes under suit isomorphism, each as a representative
// in canonical order (suits given in order of appearance: ♠, then ♥, ♦, ♣; "QsJh2d") and the number of flops in the
// class (they sum to 22,100). Built once.
struct FlopClass {
  std::array<int, 3> cards{};
  int count = 0;
};
const std::vector<FlopClass>& flop_classes();
// A class drawn with probability proportional to its size (so every flop is equally likely up to suits), as its
// representative; classes whose representative holds a `dead` card are left out. nullopt when none is left.
std::optional<std::array<int, 3>> random_flop(uint64_t seed, CardMask dead = 0);

// A navigation that the engine answered kNotFound at `token`, made by a card change at step `changed_step`:
// the deepest common node, the path cut before the first step at or after `changed_step` + 1 that equals
// `token`. nullopt when the token is not there.
std::optional<std::string> cut_at_token(std::string_view path, size_t changed_step, std::string_view token);

}  // namespace gs::app
