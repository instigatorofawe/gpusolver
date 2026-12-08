// C3' app core: canonical node paths and Pio node ids (contract C4, docs/design/node_paths.md; gui.md §5.1
// "Path grammar", D20). Port of the SwiftUI app's SuiteCore NodePath.swift and PioNodeID.swift (b845c16).
//
//   path  := "-" | step ("/" step)*
//   step  := [seat ":"] act | "D" card+
//   act   := "F" | "X" | "C" | ("B" | "R" | "A") chips      chips = street "bet-to", integer chip units
//
// The engine converts with the tree (Solution::canonical_path, gs::api::convert_path). These are the
// tree-free fallbacks for the places without a solution at hand: the node field before a query answers,
// history, favorites, pasted ids. The Pio conversion replays the HU postflop betting rules:
//   * seat 0 (OOP) acts first on every street and the actor alternates after each action;
//   * B / R / A carry the street bet-to, Pio's b<n> the actor's cumulative chips since the spot root;
//   * Pio's `c` is a check when the actor faces no bet, else a call;
//   * b<n> is A when it puts the actor all-in (n == effective stack; needs `stacks`), R when the actor faces
//     a bet, else B.
// tests/app/test_app_node_path.cpp checks every C4 vector (tests/fixtures/path/*.json).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/api/types.hpp"

namespace gs::app {

// Node id form shown in the node field (Settings ▸ Data presentation; D20).
enum class NodeIdForm : uint8_t { kPio, kCanonical };

struct PathStep {
  enum class Kind : uint8_t { kAction, kDeal };
  Kind kind = Kind::kAction;
  std::string seat;        // optional seat prefix ("BB" in "BB:X")
  char act = 'X';          // 'F', 'X', 'C', 'B', 'R', 'A'
  int64_t chips = 0;       // B / R / A: street bet-to
  std::vector<int> cards;  // kDeal: card indices (cards.hpp)
  bool operator==(const PathStep&) const = default;
};

// nullopt on a grammar error; "-" gives no steps.
std::optional<std::vector<PathStep>> parse_path(std::string_view path);
bool is_valid_path(std::string_view path);
std::string format_path(const std::vector<PathStep>& steps);  // "-" when empty
std::string format_step(const PathStep& step);
std::vector<int> dealt_cards(std::string_view path);  // in order; empty on a bad path
int path_depth(std::string_view path);                // number of steps ("-" = 0, bad = -1)

// "r:0:c:b18:c:8d" for "X/B18/C/D8d"; seat prefixes are dropped. "" on a bad path, and for a path of a
// preflop-rooted tree (a flop deal "D" step with three cards): Pio ids exist only for HU postflop spots
// (node_paths.md §8, the C4 addendum). The betting replay is heads-up: N-seat and preflop paths never reach it.
std::string pio_node_id(std::string_view path);
// MC7: whether Pio ids exist at a node (HU postflop spots only): two seats, a postflop street, and no flop
// deal inside the path (a preflop-rooted tree).
bool has_pio_ids(std::string_view path, gs::api::Street street, size_t seats);
// The canonical path of a Pio node id ("r:0" prefix optional). `stacks` (chips behind at the spot root, per
// seat) lets a b<n> that puts the actor all-in come back as A. nullopt on a malformed id or an impossible
// amount (at or below the street's current bet).
std::optional<std::string> path_from_pio(std::string_view pio, const std::vector<int64_t>* stacks = nullptr);
// The node field's input in either form (canonical path, Pio id with or without "r:0"); trims whitespace.
std::optional<std::string> parse_node_input(std::string_view text, const std::vector<int64_t>* stacks = nullptr);
// The node field's text for `path`: the Pio form or the canonical form. `pio_ids` false (a preflop-rooted or
// N-seat tree; has_pio_ids) always gives the canonical form.
std::string display_node_id(std::string_view path, NodeIdForm form, bool pio_ids = true);

}  // namespace gs::app
