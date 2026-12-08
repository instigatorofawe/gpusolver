// C3' app core, S2 U3: the Template chooser of Tab 1 (gui.md §2.3 "Template [SRP BB vs BTN 100bb v]", §6.2
// "built-in templates"). Two kinds:
//  * built-in setups (here, in code): a preflop situation at 100bb (seats, ranges, pot, stacks, bet sizes).
//    Applying one keeps the spot's board and rake, so a user picks the situation for the flop they typed;
//  * spot files: the bundled examples (schemas/examples) and the user's Library/Trees (library.hpp
//    list_templates). Applying one replaces the whole spot, board included.
// The ranges are our own approximations of common 100bb cash ranges, not Pio's or anyone else's charts.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "app/library.hpp"

namespace gs::app {

struct BuiltinSetup {
  std::string id;     // "srp_bb_btn"
  std::string title;  // "SRP BB vs BTN 100bb"
  std::string oop_id, ip_id;
  std::string oop_range, ip_range;
  double pot = 0, stack = 0, big_blind = 10;  // chips (10 chips = 1 bb)
  // tree.sizes as {flop, turn, river} x {bet, raise}, the same for both seats.
  std::string sizes[3][2];
};
const std::vector<BuiltinSetup>& builtin_setups();

struct SetupTemplate {
  std::string id;     // "builtin:srp_bb_btn" or "file:<stem>"
  std::string title;  // shown in the chooser
  std::filesystem::path file;  // the spot document of a file template
  bool builtin = false;        // a built-in setup (keeps the board)
};
// The chooser's list: the built-in setups first, then `files` (list_templates()).
std::vector<SetupTemplate> setup_templates(const std::vector<SpotTemplate>& files);

// `spot_json` with the template applied (a new gs.spot/2 text), or nullopt with `error`.
std::optional<std::string> apply_setup_template(const std::string& spot_json, const SetupTemplate& t,
                                                std::string* error = nullptr);
// The built-in setup as a whole spot on `board` ("QsJh2h"): what applying it to an empty spot gives.
std::string builtin_spot_json(const BuiltinSetup& s, const std::string& board);

}  // namespace gs::app
