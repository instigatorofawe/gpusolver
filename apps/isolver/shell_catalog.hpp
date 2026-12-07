// The shell's view of the command catalog (gui.md §2.12 "Interaction model: menus and shortcuts").
//
// The C3' catalog (src/app/commands.hpp) holds every v0.1 command, with its title, shortcut, submenu and
// whether it is checkable. The shell adds the rest of the §2.12 menu bar here: the v0.2 / v0.3 items (shown
// disabled, never hidden), the window items, Revert, the Open Recent / Load Range helpers and the Analysis
// and Favorites menus. The shell never redefines a core id (tested), and the layout places every core
// command where its Command::submenu says (tested). Pure C++: no Slint, unit-tested in apps/isolver/tests.
//
// menu_layout() says where every item sits: which top-level menu, which section ("s0", "s1", ...: a
// separator between sections) or which submenu ("sub:units"). The .slint menu bar has the same static shape
// (document_window.slint), and the adapter (menus.cpp) fills each section / submenu model from this table.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/commands.hpp"
#include "app/view_state.hpp"  // gs::app::Tab

namespace isolver {

// Top-level menus in menu-bar order (the core's MenuId lacks Analysis and Favorites). L1 (gui.md §2.12 "Menu order"):
// Favorites follows Edit (the familiar order); the macOS bar ends Window | Help, the Linux bar (drawn in the
// window) Settings | Help, with the Window items in View ▸ Window (document_window.slint).
enum class ShellMenu : uint8_t {
  kApp,
  kFile,
  kEdit,
  kFavorites,
  kView,
  kNavigate,
  kTree,
  kSolver,
  kAnalysis,
  kWindow,
  kHelp,
  kCount
};
std::string_view shell_menu_title(ShellMenu m);  // "iSolver", "File", ...
ShellMenu shell_menu_of(gs::app::MenuId m);

struct ShellCommand {
  std::string id;
  ShellMenu menu = ShellMenu::kFile;
  std::string title;            // menu title without the version suffix
  gs::app::Shortcut shortcut;   // key is a string_view into static storage
  bool bare_key = false;        // shown in the title / cheat sheet, handled by the browser's FocusScope
  gs::app::MenuRole role = gs::app::MenuRole::kNone;
  std::string since = "v0.1";   // "v0.2" / "v0.3": always disabled, title gets " (v0.2)"
  std::string owner;            // the later package that implements a v0.1 item ("U3", "U4a"): disabled
  std::string pio;              // Pio's key where ours differs (gui.md §2.14), for the cheat sheet
  std::string extra_keys;       // more keys handled by the browser ("Space (browser)")
  bool checkable = false;       // a radio / toggle item (core: Command::checkable)
  std::string submenu;          // core: Command::submenu (the submenu title it belongs in)
  bool from_core = false;       // found in gs::app::commands()
  bool later() const { return since != "v0.1"; }
  std::string menu_title() const;  // title + bare-key glyph + version suffix
};

// Where an item sits: `slot` is "s<N>" (section N of the menu) or "sub:<name>" (a submenu).
struct MenuSlot {
  std::string_view id;
  ShellMenu menu;
  std::string_view slot;
};
std::span<const MenuSlot> menu_layout();

// Submenus of the static menu-bar shape, with their titles ("sub:units" -> "Units").
struct SubmenuInfo {
  std::string_view slot;
  ShellMenu menu;
  std::string_view title;
  std::string_view anchor = "";  // the core command this dynamic submenu stands for (file.open_recent, ...)
};
std::span<const SubmenuInfo> submenus();
// The number of sections ("s0".."s<N-1>") the .slint shape has for a menu.
int section_count(ShellMenu m);

// A command by id: the core's entry when it has one, else the shell's. nullopt for unknown ids (dynamic
// items such as "file.recent:3" are not in the catalog).
std::optional<ShellCommand> find_shell_command(std::string_view id);
// Every catalog command in menu-layout order (core and shell), each once.
std::vector<ShellCommand> all_commands();
// Core commands the layout does not place (must be empty: tested; a new core command needs a slot).
std::vector<std::string> unplaced_core_commands();
// Where an id sits: its layout slot, or for a submenu anchor (file.open_recent) the submenu itself.
std::optional<MenuSlot> slot_of(std::string_view id);
bool is_submenu_anchor(std::string_view id);
// Core commands whose slot disagrees with the core catalog: another top-level menu, a Command::submenu other
// than the slot's submenu title, or a plain item placed in a submenu ("id:problem"; must be empty: tested).
std::vector<std::string> misplaced_core_commands();
// Shell extras that reuse a core id (must be empty: tested; the shell's entry would be dead).
std::vector<std::string> shadowed_core_ids();
// Pairs of ids that share a shortcut across the merged catalog, platform system items included (must be
// empty: tested; run in the gate as well so an integration that adds a core shortcut is caught).
std::vector<std::pair<std::string, std::string>> merged_duplicate_shortcuts();

// Commands whose key is also an editing key in a text field (⌘C, ⌘V, ⌘Z, ⌘A, ⌘X, ⌘←/→/↑/↓ and their ⇧
// variants). Slint processes menu-bar shortcuts before the focused widget (and on macOS NSMenu key
// equivalents come first anyway), so while a text field has focus the shell drops these shortcuts from
// the menu models and the key reaches the field (gui.md D9, U1-4).
bool shortcut_is_text_editing(const gs::app::Shortcut& s);

// The document window's tabs in tab-strip order (L1, gui.md §2.1 "Window chrome": Browser first, ⌘1 / ⌘2 in that order).
// The strip is drawn from this list (Document::apply_view), so a Preflop tab or a game-specific tree-building
// tab is one more row here, a gs::app::Tab value and a pane in document_window.slint.
struct DocumentTab {
  std::string_view command;  // the View-menu command that selects it ("view.tab.browser")
  gs::app::Tab tab;
  std::string_view title;    // the strip's label (the View-menu item says the same)
  std::string_view tip;      // tooltip text; the shell appends the shortcut
};
std::span<const DocumentTab> document_tabs();

// Rows of the Keyboard Shortcuts window: menu, title (+ version), keys, Pio equivalent; filtered by a
// case-insensitive substring over all columns; sorted by `column` (-1 = menu order).
struct CheatRow {
  std::string menu, title, keys, pio;
};
std::vector<CheatRow> cheat_rows(std::string_view filter, int column, bool ascending,
                                 gs::app::Platform p = gs::app::current_platform());
// Where an item sits in the platform's menu bar, for the Keyboard Shortcuts window: the shell menu's title on
// macOS; elsewhere the in-window bar has no app or Window menu (document_window.slint), so Settings… shows
// under "Settings", Quit under "File", About under "Help" and the window items under "View ▸ Window".
std::string menu_path(std::string_view id, ShellMenu m, gs::app::Platform p);

}  // namespace isolver
