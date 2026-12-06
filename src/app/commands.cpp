#include "app/commands.hpp"

#include <array>

namespace gs::app {

namespace {

constexpr Shortcut P(std::string_view k) { return {k, true, false, false, false}; }   // ⌘K
constexpr Shortcut PS(std::string_view k) { return {k, true, true, false, false}; }   // ⇧⌘K
constexpr Shortcut PA(std::string_view k) { return {k, true, false, true, false}; }   // ⌥⌘K
constexpr Shortcut PC(std::string_view k) { return {k, true, false, false, true}; }   // ⌃⌘K
constexpr Shortcut B(std::string_view k) { return {k, false, false, false, false}; }  // bare

using M = MenuId;

// gui.md §2.12, v0.1 items (v0.2+ items arrive with the package that implements them).
constexpr std::array kCommands = {
    Command{"app.about", M::kApp, "About iSolver", {}, false, MenuRole::kAbout, 0},
    Command{"app.settings", M::kApp, "Settings...", P("Comma"), false, MenuRole::kPreferences, 1},
    Command{"app.quit", M::kApp, "Quit iSolver", P("Q"), false, MenuRole::kQuit, 2},

    Command{"file.new", M::kFile, "New Spot", P("N"), false, MenuRole::kNone, 0},
    Command{"file.open", M::kFile, "Open...", P("O"), false, MenuRole::kNone, 0},
    Command{"file.close", M::kFile, "Close", P("W"), false, MenuRole::kNone, 1},
    Command{"file.save", M::kFile, "Save Spot", P("S"), false, MenuRole::kNone, 1},
    Command{"file.save_solution", M::kFile, "Save Solution...", PA("S"), false, MenuRole::kNone, 1},
    Command{"file.edit_as_new", M::kFile, "Edit Spot as New...", {}, false, MenuRole::kNone, 2},

    Command{"edit.undo", M::kEdit, "Undo", P("Z"), false, MenuRole::kNone, 0},
    Command{"edit.redo", M::kEdit, "Redo", PS("Z"), false, MenuRole::kNone, 0},
    Command{"edit.copy", M::kEdit, "Copy", P("C"), false, MenuRole::kNone, 1},
    Command{"edit.paste", M::kEdit, "Paste", P("V"), false, MenuRole::kNone, 1},

    Command{"view.tab.tree", M::kView, "Tree Building & Calculation", P("Digit1"), false, MenuRole::kNone, 0},
    Command{"view.tab.browser", M::kView, "Browser", P("Digit2"), false, MenuRole::kNone, 0},
    Command{"view.mode.strategy", M::kView, "Strategy", PA("Digit1"), false, MenuRole::kNone, 1},
    Command{"view.mode.strategy_ev", M::kView, "Strategy+EV", PA("Digit2"), false, MenuRole::kNone, 1},
    Command{"view.mode.ev", M::kView, "EV", PA("Digit3"), false, MenuRole::kNone, 1},
    Command{"view.mode.equity", M::kView, "Equity", PA("Digit4"), false, MenuRole::kNone, 1},
    Command{"view.mode.range", M::kView, "Range", PA("Digit6"), false, MenuRole::kNone, 1},
    Command{"view.grid_player", M::kView, "Cycle Grid Player", PA("G"), false, MenuRole::kNone, 2},
    Command{"view.units", M::kView, "Cycle Units", PC("U"), false, MenuRole::kNone, 2},
    Command{"view.zoom_in", M::kView, "Zoom In", P("Plus"), false, MenuRole::kNone, 3},
    Command{"view.zoom_out", M::kView, "Zoom Out", P("HyphenMinus"), false, MenuRole::kNone, 3},

    Command{"nav.back", M::kNavigate, "Back", P("OpenBracket"), false, MenuRole::kNone, 0},
    Command{"nav.forward", M::kNavigate, "Forward", P("CloseBracket"), false, MenuRole::kNone, 0},
    Command{"nav.up", M::kNavigate, "Up One Node", B("Backspace"), true, MenuRole::kNone, 0},
    Command{"nav.root", M::kNavigate, "Root", PA("UpArrow"), false, MenuRole::kNone, 0},
    Command{"nav.action", M::kNavigate, "Take Action 1-9", B("Digit1"), true, MenuRole::kNone, 1},
    Command{"nav.rank_next", M::kNavigate, "Next Rank", P("UpArrow"), false, MenuRole::kNone, 2},
    Command{"nav.rank_prev", M::kNavigate, "Previous Rank", P("DownArrow"), false, MenuRole::kNone, 2},
    Command{"nav.suit_next", M::kNavigate, "Next Suit", P("RightArrow"), false, MenuRole::kNone, 2},
    Command{"nav.suit_prev", M::kNavigate, "Previous Suit", P("LeftArrow"), false, MenuRole::kNone, 2},
    Command{"nav.choose_card", M::kNavigate, "Choose Card...", P("K"), false, MenuRole::kNone, 3},
    Command{"nav.go_to_node", M::kNavigate, "Go to Node...", P("L"), false, MenuRole::kNone, 3},
    Command{"nav.refresh", M::kNavigate, "Refresh Values", PS("R"), false, MenuRole::kNone, 3},

    Command{"tree.build", M::kTree, "Build Tree", P("B"), false, MenuRole::kNone, 0},
    Command{"tree.copy_config", M::kTree, "Copy Config", PS("C"), false, MenuRole::kNone, 1},
    Command{"tree.paste_config", M::kTree, "Paste Config", PS("V"), false, MenuRole::kNone, 1},

    Command{"solver.go", M::kSolver, "Go", P("R"), false, MenuRole::kNone, 0},
    Command{"solver.stop", M::kSolver, "Stop", P("Period"), false, MenuRole::kNone, 0},

    Command{"help.shortcuts", M::kHelp, "Keyboard Shortcuts", P("Slash"), false, MenuRole::kNone, 0},
};

std::string glyph_key(std::string_view k, Platform p) {
  struct G {
    std::string_view name, mac, other;
  };
  static constexpr std::array<G, 16> kGlyphs = {{
      {"UpArrow", "↑", "Up"},
      {"DownArrow", "↓", "Down"},
      {"LeftArrow", "←", "Left"},
      {"RightArrow", "→", "Right"},
      {"Backspace", "⌫", "Backspace"},
      {"Escape", "Esc", "Esc"},
      {"Space", "Space", "Space"},
      {"OpenBracket", "[", "["},
      {"CloseBracket", "]", "]"},
      {"Period", ".", "."},
      {"Comma", ",", ","},
      {"Slash", "/", "/"},
      {"Plus", "+", "+"},
      {"HyphenMinus", "−", "-"},
      {"Return", "↩", "Enter"},
      {"Tab", "⇥", "Tab"},
  }};
  for (const auto& g : kGlyphs)
    if (g.name == k) return std::string(p == Platform::kMac ? g.mac : g.other);
  if (k.size() == 6 && k.substr(0, 5) == "Digit") return std::string(k.substr(5));
  return std::string(k);
}

}  // namespace

std::string_view menu_title(MenuId m) {
  static constexpr std::array<std::string_view, 9> kTitles = {
      "iSolver", "File", "Edit", "View", "Navigate", "Tree", "Solver", "Window", "Help"};
  return kTitles[size_t(m)];
}

std::span<const Command> commands() { return kCommands; }

const Command* find_command(std::string_view id) {
  for (const auto& c : kCommands)
    if (c.id == id) return &c;
  return nullptr;
}

Platform current_platform() {
#ifdef __APPLE__
  return Platform::kMac;
#else
  return Platform::kOther;
#endif
}

std::vector<std::string> shortcut_parts(const Shortcut& s) {
  std::vector<std::string> parts;
  if (s.empty()) return parts;
  if (s.control) parts.emplace_back("Meta");
  if (s.alt) parts.emplace_back("Alt");
  if (s.shift) parts.emplace_back("Shift");
  if (s.primary) parts.emplace_back("Control");
  parts.emplace_back(s.key);
  return parts;
}

std::string shortcut_text(const Shortcut& s, Platform p) {
  if (s.empty()) return {};
  const std::string key = glyph_key(s.key, p);
  if (p == Platform::kMac) {  // Apple's order: ⌃ ⌥ ⇧ ⌘
    std::string t;
    if (s.control) t += "⌃";
    if (s.alt) t += "⌥";
    if (s.shift) t += "⇧";
    if (s.primary) t += "⌘";
    return t + key;
  }
  std::string t;
  if (s.control) t += "Super+";
  if (s.primary) t += "Ctrl+";
  if (s.alt) t += "Alt+";
  if (s.shift) t += "Shift+";
  return t + key;
}

std::vector<std::pair<std::string, std::string>> duplicate_shortcuts() {
  std::vector<std::pair<std::string, std::string>> out;
  for (size_t i = 0; i < kCommands.size(); ++i)
    for (size_t j = i + 1; j < kCommands.size(); ++j) {
      const Shortcut &a = kCommands[i].shortcut, &b = kCommands[j].shortcut;
      if (a.empty() || b.empty()) continue;
      if (a.key == b.key && a.primary == b.primary && a.shift == b.shift && a.alt == b.alt &&
          a.control == b.control)
        out.emplace_back(std::string(kCommands[i].id), std::string(kCommands[j].id));
    }
  return out;
}

}  // namespace gs::app
