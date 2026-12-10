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
using R = MenuRole;

// A plain item, a submenu item and a checkable item.
constexpr Command C(std::string_view id, M m, std::string_view title, Shortcut k, int group, bool bare = false,
                    R role = R::kNone) {
  Command c{};
  c.id = id;
  c.menu = m;
  c.title = title;
  c.shortcut = k;
  c.bare_key = bare;
  c.role = role;
  c.group = group;
  return c;
}
constexpr Command SUB(std::string_view id, M m, std::string_view sub, std::string_view title, int group,
                      bool checkable = true) {
  Command c = C(id, m, title, {}, group);
  c.submenu = sub;
  c.checkable = checkable;
  return c;
}
constexpr Command CHK(Command c) {
  c.checkable = true;
  return c;
}
constexpr Command EXTRA(Command c, std::string_view key) {
  c.browser_key = key;
  return c;
}
constexpr Command FEAT(Command c, Feature f) {
  c.feature = f;
  return c;
}

// gui.md §2.12, v0.1 items (v0.2+ items arrive with the package that implements them). Menu order.
constexpr std::array kCommands = {
    C("app.about", M::kApp, "About iSolver", {}, 0, false, R::kAbout),
    C("app.settings", M::kApp, "Settings...", P("Comma"), 1, false, R::kPreferences),
    C("app.quit", M::kApp, "Quit iSolver", P("Q"), 2, false, R::kQuit),

    C("file.new", M::kFile, "New...", P("N"), 0),  // UA3: the game chooser (unified_app.md §3.6)
    FEAT(C("file.new_from_template", M::kFile, "New from Template...", PS("N"), 0), Feature::kTemplateChooser),
    C("file.open", M::kFile, "Open...", P("O"), 0),
    C("file.open_recent", M::kFile, "Open Recent", {}, 0),
    C("file.close", M::kFile, "Close", P("W"), 1),
    C("file.save", M::kFile, "Save Spot", P("S"), 1),
    C("file.save_as", M::kFile, "Save Spot As...", PS("S"), 1),
    C("file.save_solution", M::kFile, "Save Solution...", PA("S"), 1),
    C("file.edit_as_new", M::kFile, "Edit Spot as New...", {}, 2),
    C("file.find_abstraction", M::kFile, "Find Abstraction File...", {}, 2),  // UA1 (unified_app.md §3.4)
    C("file.load_range", M::kFile, "Load Range", {}, 3),
    C("file.save_range_as", M::kFile, "Save Range As...", {}, 3),

    C("edit.undo", M::kEdit, "Undo", P("Z"), 0),
    C("edit.redo", M::kEdit, "Redo", PS("Z"), 0),
    C("edit.cut", M::kEdit, "Cut", P("X"), 1),
    C("edit.copy", M::kEdit, "Copy", P("C"), 1),
    C("edit.paste", M::kEdit, "Paste", P("V"), 1),
    C("edit.select_all", M::kEdit, "Select All", P("A"), 1),

    // The tab strip's order (L1, gui.md §2.1 "Window chrome"): Browser first, ⌘1 / ⌘2 follow it.
    CHK(C("view.tab.browser", M::kView, "Browser", P("Digit1"), 0)),
    CHK(C("view.tab.tree", M::kView, "Postflop Tree Building and Calculations", P("Digit2"), 0)),
    CHK(C("view.mode.strategy", M::kView, "Strategy", PA("Digit1"), 1)),
    CHK(C("view.mode.strategy_ev", M::kView, "Strategy+EV", PA("Digit2"), 1)),
    CHK(C("view.mode.ev", M::kView, "EV", PA("Digit3"), 1)),
    CHK(C("view.mode.equity", M::kView, "Equity", PA("Digit4"), 1)),
    FEAT(CHK(C("view.mode.eqr", M::kView, "EQR", PA("Digit5"), 1)), Feature::kEqrView),
    CHK(C("view.mode.range", M::kView, "Range", PA("Digit6"), 1)),
    FEAT(CHK(C("view.mode.compare_ev", M::kView, "Compare", PA("Digit7"), 1)), Feature::kCompareView),
    // U8 (D44, gui.md §2.12): Grid Player submenu dropped; ⌥⌘G toggles View ▸ Double Grid.
    FEAT(CHK(C("view.double_grid", M::kView, "Double Grid", PA("G"), 2)), Feature::kDoubleGrid),
    SUB("view.units.chips", M::kView, "Units", "Chips", 2),
    SUB("view.units.pct", M::kView, "Units", "% Pot", 2),
    SUB("view.units.bb", M::kView, "Units", "Big Blinds", 2),
    EXTRA(C("view.units", M::kView, "Cycle Units", PC("U"), 2), "Space"),
    FEAT(SUB("view.freq.combo", M::kView, "Frequencies", "Combo", 2), Feature::kRealFrequency),
    FEAT(SUB("view.freq.real", M::kView, "Frequencies", "Real", 2), Feature::kRealFrequency),
    CHK(C("view.folded_hands", M::kView, "Show Folded Hands", {}, 3)),
    SUB("view.cell.range_height", M::kView, "Cell Fill", "Range Height", 3),
    SUB("view.cell.full", M::kView, "Cell Fill", "Full Cell", 3),
    FEAT(SUB("view.cell.opacity", M::kView, "Cell Fill", "Opacity", 3), Feature::kWeightModes),
    SUB("view.panel.node", M::kView, "Panels", "Graph", 3),
    SUB("view.panel.combo", M::kView, "Panels", "Combo Tiles", 3),
    SUB("view.panel.dock", M::kView, "Panels", "Range Explorer and Combos", 3),
    C("view.zoom_in", M::kView, "Zoom In", P("Plus"), 3),
    C("view.zoom_out", M::kView, "Zoom Out", P("HyphenMinus"), 3),

    C("nav.back", M::kNavigate, "Back", P("OpenBracket"), 0),
    C("nav.forward", M::kNavigate, "Forward", P("CloseBracket"), 0),
    C("nav.up", M::kNavigate, "Up One Node", B("Backspace"), 0, true),
    C("nav.root", M::kNavigate, "Root", PA("UpArrow"), 0),
    C("nav.action", M::kNavigate, "Take Action 1-9", B("Digit1"), 1, true),
    C("nav.clear", M::kNavigate, "Clear Selection", B("Escape"), 1, true),
    C("nav.rank_next", M::kNavigate, "Next Rank", P("UpArrow"), 2),
    C("nav.rank_prev", M::kNavigate, "Previous Rank", P("DownArrow"), 2),
    C("nav.suit_next", M::kNavigate, "Next Suit", P("RightArrow"), 2),
    C("nav.suit_prev", M::kNavigate, "Previous Suit", P("LeftArrow"), 2),
    C("nav.outer_rank_next", M::kNavigate, "Outer Card: Next Rank", PS("UpArrow"), 2),
    C("nav.outer_rank_prev", M::kNavigate, "Outer Card: Previous Rank", PS("DownArrow"), 2),
    C("nav.outer_suit_next", M::kNavigate, "Outer Card: Next Suit", PS("RightArrow"), 2),
    C("nav.outer_suit_prev", M::kNavigate, "Outer Card: Previous Suit", PS("LeftArrow"), 2),
    C("nav.choose_card", M::kNavigate, "Choose Card...", P("K"), 3),
    C("nav.random_flop", M::kNavigate, "Random Flop", PA("K"), 3),  // UA1 (unified_app.md §3.3)
    C("nav.last_flop", M::kNavigate, "Last Flop", {}, 3),
    C("nav.go_to_node", M::kNavigate, "Go to Node...", P("L"), 3),
    C("nav.refresh", M::kNavigate, "Refresh Values", PS("R"), 3),

    C("tree.build", M::kTree, "Build Tree", P("B"), 0),
    C("tree.copy_config", M::kTree, "Copy Config", PS("C"), 1),
    C("tree.paste_config", M::kTree, "Paste Config", PS("V"), 1),

    C("solver.go", M::kSolver, "Go", P("R"), 0),
    C("solver.stop", M::kSolver, "Stop", P("Period"), 0),
    C("solver.reset", M::kSolver, "Reset Solution", {}, 0),
    SUB("solver.perf.background", M::kSolver, "Performance", "Background", 1),
    SUB("solver.perf.balanced", M::kSolver, "Performance", "Balanced", 1),
    SUB("solver.perf.max", M::kSolver, "Performance", "Max", 1),
    SUB("solver.backend.hybrid", M::kSolver, "Backend", "hybrid", 1),
    SUB("solver.backend.cpu", M::kSolver, "Backend", "cpu", 1),
    C("solver.show_log", M::kSolver, "Show Log", {}, 2),

    C("help.help", M::kHelp, "iSolver Help", {}, 0),
    C("help.shortcuts", M::kHelp, "Keyboard Shortcuts", P("Slash"), 0),
    C("help.numbers", M::kHelp, "What the Numbers Mean", {}, 0),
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
