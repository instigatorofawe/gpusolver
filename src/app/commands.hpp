// C3' app core: the command catalog (gui.md §2.12 "Interaction model: menus and shortcuts"; principle 8:
// every shortcut is in a menu and in the ⌘/ cheat sheet). One table drives the Slint menu bar (the adapter
// turns each Shortcut into slint::Keys via shortcut_parts()), the cheat sheet and the duplicate-shortcut
// audit (U1-6's MenuAudit, now a unit test over this table).
//
// Modifier vocabulary follows Slint's @keys: `primary` is Slint's Control (⌘ on macOS, Ctrl elsewhere),
// `control` is Slint's Meta (⌃ on macOS, the Windows / Super key elsewhere). Glyphs follow the platform
// (R3.1): "⌥⌘1" on macOS, "Ctrl+Alt+1" elsewhere.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gs::app {

enum class MenuId : uint8_t { kApp, kFile, kEdit, kView, kNavigate, kTree, kSolver, kWindow, kHelp };
std::string_view menu_title(MenuId m);  // "File", ...; kApp = "iSolver"

// Platform menu roles (Slint MenuItemRole): placed in the macOS application menu, plain items elsewhere.
enum class MenuRole : uint8_t { kNone, kAbout, kPreferences, kQuit };

struct Shortcut {
  std::string_view key;  // a Slint Key name: "B", "Digit1", "UpArrow", "OpenBracket", "Period", "Backspace"
  bool primary = false, shift = false, alt = false, control = false;
  bool empty() const { return key.empty(); }
};

struct Command {
  std::string_view id;  // stable: "solver.go", "view.mode.strategy"
  MenuId menu = MenuId::kFile;
  std::string_view title;  // menu title ("Go")
  Shortcut shortcut;
  bool bare_key = false;  // a key without modifiers (⌫, 1-9, Esc, Space): handled by the focused browser,
                          // shown in the menu title and the cheat sheet but not bound as a menu shortcut
  MenuRole role = MenuRole::kNone;
  int group = 0;  // menu section; a separator goes between groups
  std::string_view since = "v0.1";
};

std::span<const Command> commands();  // in menu order
const Command* find_command(std::string_view id);

enum class Platform : uint8_t { kMac, kOther };
Platform current_platform();
std::vector<std::string> shortcut_parts(
    const Shortcut& s);                                    // {"Control", "Alt", "Digit1"} (Keys::from_parts)
std::string shortcut_text(const Shortcut& s, Platform p);  // "⌥⌘1" / "Ctrl+Alt+1"; "" when empty

// Pairs of command ids that share a shortcut (must be empty: tested).
std::vector<std::pair<std::string, std::string>> duplicate_shortcuts();

}  // namespace gs::app
