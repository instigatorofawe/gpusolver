#include "shell_catalog.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <initializer_list>

namespace isolver {

namespace {

using gs::app::Feature;
using gs::app::MenuRole;
using gs::app::Shortcut;
using M = ShellMenu;

constexpr Shortcut P(std::string_view k) { return {k, true, false, false, false}; }   // ⌘K
constexpr Shortcut PS(std::string_view k) { return {k, true, true, false, false}; }   // ⇧⌘K
constexpr Shortcut PA(std::string_view k) { return {k, true, false, true, false}; }   // ⌥⌘K
constexpr Shortcut PC(std::string_view k) { return {k, true, false, false, true}; }   // ⌃⌘K
constexpr Shortcut None() { return {}; }

struct Extra {
  std::string_view id;
  ShellMenu menu;
  std::string_view title;
  Shortcut shortcut;
  bool bare = false;
  Feature feature = Feature::kAlways;
  std::string_view owner = "";
  bool checkable = false;
  std::string_view extra_keys = "";
};

// Full screen: ⌃⌘F on macOS (Apple's), F11 elsewhere (the Linux / Windows convention).
#ifdef __APPLE__
constexpr Shortcut kFullScreen = {"F", true, false, false, true};  // ⌃⌘F
#else
constexpr Shortcut kFullScreen = {"F11", false, false, false, false};
#endif

// gui.md §2.12 items the core catalog does not have: feature-gated items (hidden until built; see
// src/app/features.hpp), the window items, Revert, the Open Recent / Load Range helpers, Analysis and
// Favorites. A core id never appears here: shell_catalog_no_shadowed_core_ids (apps/isolver/tests) fails on
// one, so the core entry is the only one.
constexpr std::array kExtras = {
    // File
    Extra{"file.revert", M::kFile, "Revert to Saved", None()},
    Extra{"file.recent.clear", M::kFile, "Clear Menu", None()},
    Extra{"file.ranges_folder", M::kFile, "Show Ranges Folder", None()},
    Extra{"file.export.csv", M::kFile, "Node as CSV...", PS("E")},  // U7
    Extra{"file.export.image", M::kFile, "Grid Image...", None(), false, Feature::kGridImageExport},
    // Edit
    Extra{"edit.copy_range", M::kEdit, "Copy Player Range", None()},
    Extra{"edit.copy_node_table", M::kEdit, "Copy Node Table", None(), false, Feature::kCopyNodeTable},
    Extra{"edit.clear_filter", M::kEdit, "Clear Hand Filter", None()},  // U7: the Range Explorer's filter
    // View (view.mode.eqr, view.mode.compare_ev, view.freq.*, view.cell.opacity, view.double_grid live in src/app/commands.cpp)
    Extra{"view.line_freq_overlay", M::kView, "Line Frequency Overlay", None(), false, Feature::kLineFreqOverlay, "", true},
    Extra{"view.runout_strip", M::kView, "Runout Strip", None(), false, Feature::kRunouts, "", true},
    Extra{"view.layout.auto", M::kView, "Auto", None(), false, Feature::kAdaptiveLayout, "", true},
    Extra{"view.layout.large", M::kView, "Large", None(), false, Feature::kAdaptiveLayout, "", true},
    Extra{"view.layout.small", M::kView, "Small", None(), false, Feature::kAdaptiveLayout, "", true},
    // PL7b (plo_ui.md §4.1): View ▸ Hand Layout for PLO hand views (⌃⌘1-3; PL7e Key Cards ⌃⌘4).
    Extra{"view.hand_layout.classes", M::kView, "Classes", PC("Digit1"), false, Feature::kPloHeadsUp, "", true},
    Extra{"view.hand_layout.top_two", M::kView, "Top Two", PC("Digit2"), false, Feature::kPloHeadsUp, "", true},
    Extra{"view.hand_layout.made_draw", M::kView, "Made x Draw", PC("Digit3"), false, Feature::kPloHeadsUp, "", true},
    Extra{"view.hand_layout.key_cards", M::kView, "Key Cards", PC("Digit4"), false, Feature::kPloHeadsUp, "", true},
    Extra{"view.fullscreen", M::kView, "Enter Full Screen", kFullScreen},
    // Tree
    Extra{"tree.editor", M::kTree, "Tree Editor...", PA("E"), false, Feature::kTreeEditor},
    // Solver
    Extra{"solver.abstractions", M::kSolver, "Card Abstractions...", None()},  // UA7 (unified_app.md §3.10)
    // Analysis
    Extra{"analysis.runouts", M::kAnalysis, "Runouts (Hotness)", PS("H"), false, Feature::kRunouts},
    Extra{"analysis.range_explorer", M::kAnalysis, "Range Explorer", PS("X")},  // U7
    Extra{"analysis.node_locking", M::kAnalysis, "Node Locking...", PS("L"), false, Feature::kNodeLocking},
    Extra{"analysis.compare_nodes", M::kAnalysis, "Compare Nodes...", None(), false, Feature::kNodeLocking},
    // UA2 (unified_app.md §3.5): a heads-up flop of a blueprint solved exactly, and the links between the two.
    Extra{"analysis.solve_exact", M::kAnalysis, "Solve This Flop Exactly", None()},
    Extra{"analysis.from_blueprint", M::kAnalysis, "From Blueprint", None()},
    Extra{"analysis.compare_blueprint", M::kAnalysis, "Compare with Blueprint...", None()},
    Extra{"analysis.solve_further", M::kAnalysis, "Solve Further", None()},
    Extra{"analysis.solve_subtree", M::kAnalysis, "Solve Subtree from Here...", None(), false, Feature::kSubtreeSolve},
    Extra{"analysis.round_strategies", M::kAnalysis, "Round Strategies...", None(), false, Feature::kRoundStrategies},
    Extra{"analysis.console", M::kAnalysis, "Console", PA("C"), false, Feature::kConsole},
    Extra{"analysis.trainer", M::kAnalysis, "Trainer...", None(), false, Feature::kTrainer},
    // Favorites
    Extra{"fav.add_node", M::kFavorites, "Add Current Node", P("D"), false, Feature::kFavorites},
    Extra{"fav.add_spot", M::kFavorites, "Add Current Spot", None(), false, Feature::kFavorites},
    Extra{"fav.manage", M::kFavorites, "Manage Favorites...", None(), false, Feature::kFavorites},
    // Window
    Extra{"window.minimize", M::kWindow, "Minimize", P("M")},
    Extra{"window.zoom", M::kWindow, "Zoom", None()},
    Extra{"window.library", M::kWindow, "Library", PA("L"), false, Feature::kLibraryWindow},
    Extra{"window.job_queue", M::kWindow, "Job Queue", PA("J"), false, Feature::kJobQueue},
};

// v0.1 core commands that a later S2 package implements: disabled until then (gui.md §6.2).
struct Owner {
  std::string_view id, owner;
};
// An initializer_list, not a deduced std::array: the list must still compile once the last entry goes live
// (`std::array kOwners = {}` cannot deduce its type). Every S1 owner is live after S2: U3's
// file.save_range_as and U4a's nav.rank_* / suit_* / outer_* / choose_card.
constexpr std::initializer_list<Owner> kOwners = {
};

// Extra keys of core commands (cheat sheet; gui.md §2.14). The reference product's keys where ours differ are
// in gui.md §2.14 only: the app names no other product (user decision at the Browser follow-up).
struct Note {
  std::string_view id, extra_keys;
};
constexpr std::array kNotes = {
    Note{"view.units", "Space (browser)"},
    Note{"nav.action", "1 ... 9 (browser)"},
    Note{"nav.choose_card", "type a card, e.g. 8d (at a chance node)"},
};

// The static shape of the menu bar (document_window.slint mirrors it). Order = menu order.
constexpr std::array kLayout = {
    // App menu (macOS application menu; the role items go to File / Edit / Help elsewhere)
    MenuSlot{"app.about", M::kApp, "s0"},
    MenuSlot{"app.settings", M::kApp, "s0"},
    MenuSlot{"app.quit", M::kApp, "s0"},
    // File
    MenuSlot{"file.new", M::kFile, "s0"},
    MenuSlot{"file.new_from_template", M::kFile, "sub:templates"},
    MenuSlot{"file.open", M::kFile, "s1"},
    MenuSlot{"file.recent.clear", M::kFile,
             "sub:recent"},  // after the recent files (file.open_recent: anchor)
    MenuSlot{"file.close", M::kFile, "s2"},
    MenuSlot{"file.save", M::kFile, "s2"},
    MenuSlot{"file.save_as", M::kFile, "s2"},
    MenuSlot{"file.revert", M::kFile, "s2"},
    MenuSlot{"file.save_solution", M::kFile, "s3"},
    MenuSlot{"file.edit_as_new", M::kFile, "s3"},
    MenuSlot{"file.find_abstraction", M::kFile, "s3"},
    MenuSlot{"file.ranges_folder", M::kFile,
             "sub:load_range"},  // after the range files (file.load_range: anchor)
    MenuSlot{"file.save_range_as", M::kFile, "s4"},
    MenuSlot{"file.export.csv", M::kFile, "sub:export"},
    MenuSlot{"file.export.image", M::kFile, "sub:export"},
    // Edit
    MenuSlot{"edit.undo", M::kEdit, "s0"},
    MenuSlot{"edit.redo", M::kEdit, "s0"},
    MenuSlot{"edit.cut", M::kEdit, "s1"},
    MenuSlot{"edit.copy", M::kEdit, "s1"},
    MenuSlot{"edit.paste", M::kEdit, "s1"},
    MenuSlot{"edit.select_all", M::kEdit, "s1"},
    MenuSlot{"edit.copy_range", M::kEdit, "s2"},
    MenuSlot{"edit.copy_node_table", M::kEdit, "s2"},
    MenuSlot{"edit.clear_filter", M::kEdit, "s2"},
    // Favorites (s1 is the dynamic favorites list, "fav:list")
    MenuSlot{"fav.add_node", M::kFavorites, "s0"},
    MenuSlot{"fav.add_spot", M::kFavorites, "s0"},
    MenuSlot{"fav.manage", M::kFavorites, "s2"},
    // View
    MenuSlot{"view.tab.browser", M::kView, "s0"},
    MenuSlot{"view.tab.tree", M::kView, "s0"},
    MenuSlot{"view.mode.strategy", M::kView, "s1"},
    MenuSlot{"view.mode.strategy_ev", M::kView, "s1"},
    MenuSlot{"view.mode.ev", M::kView, "s1"},
    MenuSlot{"view.mode.equity", M::kView, "s1"},
    MenuSlot{"view.mode.eqr", M::kView, "s1"},
    MenuSlot{"view.mode.range", M::kView, "s1"},
    MenuSlot{"view.mode.compare_ev", M::kView, "s1"},
    MenuSlot{"view.double_grid", M::kView, "s2"},
    MenuSlot{"view.units.chips", M::kView, "sub:units"},
    MenuSlot{"view.units.pct", M::kView, "sub:units"},
    MenuSlot{"view.units.bb", M::kView, "sub:units"},
    MenuSlot{"view.units", M::kView, "s3"},
    MenuSlot{"view.freq.combo", M::kView, "sub:freq"},
    MenuSlot{"view.freq.real", M::kView, "sub:freq"},
    MenuSlot{"view.folded_hands", M::kView, "s4"},
    MenuSlot{"view.cell.range_height", M::kView, "sub:cell"},
    MenuSlot{"view.cell.full", M::kView, "sub:cell"},
    MenuSlot{"view.cell.opacity", M::kView, "sub:cell"},
    MenuSlot{"view.panel.node", M::kView, "sub:panels"},
    MenuSlot{"view.panel.combo", M::kView, "sub:panels"},
    MenuSlot{"view.panel.dock", M::kView, "sub:panels"},
    MenuSlot{"view.line_freq_overlay", M::kView, "s5"},
    MenuSlot{"view.runout_strip", M::kView, "s5"},
    MenuSlot{"view.layout.auto", M::kView, "sub:layout"},
    MenuSlot{"view.layout.large", M::kView, "sub:layout"},
    MenuSlot{"view.layout.small", M::kView, "sub:layout"},
    MenuSlot{"view.hand_layout.classes", M::kView, "sub:hand_layout"},
    MenuSlot{"view.hand_layout.top_two", M::kView, "sub:hand_layout"},
    MenuSlot{"view.hand_layout.made_draw", M::kView, "sub:hand_layout"},
    MenuSlot{"view.hand_layout.key_cards", M::kView, "sub:hand_layout"},
    MenuSlot{"view.zoom_in", M::kView, "s6"},
    MenuSlot{"view.zoom_out", M::kView, "s6"},
    MenuSlot{"view.fullscreen", M::kView, "s7"},
    // Navigate
    MenuSlot{"nav.back", M::kNavigate, "s0"},
    MenuSlot{"nav.forward", M::kNavigate, "s0"},
    MenuSlot{"nav.up", M::kNavigate, "s0"},
    MenuSlot{"nav.root", M::kNavigate, "s0"},
    MenuSlot{"nav.action", M::kNavigate, "s1"},
    MenuSlot{"nav.clear", M::kNavigate, "s1"},
    MenuSlot{"nav.rank_next", M::kNavigate, "s2"},
    MenuSlot{"nav.rank_prev", M::kNavigate, "s2"},
    MenuSlot{"nav.suit_next", M::kNavigate, "s2"},
    MenuSlot{"nav.suit_prev", M::kNavigate, "s2"},
    MenuSlot{"nav.outer_rank_next", M::kNavigate, "s3"},
    MenuSlot{"nav.outer_rank_prev", M::kNavigate, "s3"},
    MenuSlot{"nav.outer_suit_next", M::kNavigate, "s3"},
    MenuSlot{"nav.outer_suit_prev", M::kNavigate, "s3"},
    MenuSlot{"nav.choose_card", M::kNavigate, "s4"},
    MenuSlot{"nav.random_flop", M::kNavigate, "s4"},
    MenuSlot{"nav.last_flop", M::kNavigate, "s4"},
    MenuSlot{"nav.go_to_node", M::kNavigate, "s4"},
    MenuSlot{"nav.refresh", M::kNavigate, "s4"},
    // Tree
    MenuSlot{"tree.build", M::kTree, "s0"},
    MenuSlot{"tree.editor", M::kTree, "s0"},
    MenuSlot{"tree.copy_config", M::kTree, "s1"},
    MenuSlot{"tree.paste_config", M::kTree, "s1"},
    // (Templates ▸ is the dynamic template list, "sub:tree_templates")
    // Solver
    MenuSlot{"solver.go", M::kSolver, "s0"},
    MenuSlot{"solver.stop", M::kSolver, "s0"},
    MenuSlot{"solver.reset", M::kSolver, "s0"},
    MenuSlot{"solver.perf.balanced", M::kSolver, "sub:perf"},
    MenuSlot{"solver.perf.background", M::kSolver, "sub:perf"},
    MenuSlot{"solver.perf.max", M::kSolver, "sub:perf"},
    MenuSlot{"solver.backend.hybrid", M::kSolver, "sub:backend"},
    MenuSlot{"solver.backend.cpu", M::kSolver, "sub:backend"},
    MenuSlot{"solver.show_log", M::kSolver, "s1"},
    MenuSlot{"solver.abstractions", M::kSolver, "s1"},  // UA7
    // Analysis
    MenuSlot{"analysis.runouts", M::kAnalysis, "s0"},
    MenuSlot{"analysis.range_explorer", M::kAnalysis, "s0"},
    MenuSlot{"analysis.node_locking", M::kAnalysis, "s1"},
    MenuSlot{"analysis.compare_nodes", M::kAnalysis, "s1"},
    MenuSlot{"analysis.solve_exact", M::kAnalysis, "s1"},  // UA2
    MenuSlot{"analysis.from_blueprint", M::kAnalysis, "s1"},
    MenuSlot{"analysis.compare_blueprint", M::kAnalysis, "s1"},
    MenuSlot{"analysis.solve_further", M::kAnalysis, "s1"},
    MenuSlot{"analysis.solve_subtree", M::kAnalysis, "s1"},
    MenuSlot{"analysis.round_strategies", M::kAnalysis, "s1"},
    MenuSlot{"analysis.console", M::kAnalysis, "s1"},
    MenuSlot{"analysis.trainer", M::kAnalysis, "s1"},
    // Window (s1 is the dynamic window list)
    MenuSlot{"window.minimize", M::kWindow, "s0"},
    MenuSlot{"window.zoom", M::kWindow, "s0"},
    MenuSlot{"window.library", M::kWindow, "s2"},
    MenuSlot{"window.job_queue", M::kWindow, "s2"},
    // Help
    MenuSlot{"help.help", M::kHelp, "s0"},
    MenuSlot{"help.shortcuts", M::kHelp, "s0"},
    MenuSlot{"help.numbers", M::kHelp, "s0"},
};

// A core command that names a dynamic submenu (kOpenRecentId, kLoadRangeId) is its anchor: the submenu is
// where it is placed, and it is no item of its own.
constexpr std::array kSubmenus = {
    SubmenuInfo{"sub:templates", M::kFile, "New from Template"},
    SubmenuInfo{"sub:recent", M::kFile, "Open Recent", gs::app::kOpenRecentId},
    SubmenuInfo{"sub:load_range", M::kFile, "Load Range", gs::app::kLoadRangeId},
    SubmenuInfo{"sub:export", M::kFile, "Export"},
    SubmenuInfo{"sub:units", M::kView, "Units"},
    SubmenuInfo{"sub:freq", M::kView, "Frequencies"},
    SubmenuInfo{"sub:cell", M::kView, "Cell Fill"},
    SubmenuInfo{"sub:panels", M::kView, "Panels"},
    SubmenuInfo{"sub:layout", M::kView, "Layout"},
    SubmenuInfo{"sub:hand_layout", M::kView, "Hand Layout"},
    SubmenuInfo{"sub:tree_templates", M::kTree, "Templates"},
    SubmenuInfo{"sub:perf", M::kSolver, "Performance"},
    SubmenuInfo{"sub:backend", M::kSolver, "Backend"},
};

// Sections per menu in the .slint shape (s0 .. s<N-1>).
// App, File, Edit, Favorites, View, Navigate, Tree, Solver, Analysis, Window, Help.
constexpr std::array<int, size_t(M::kCount)> kSections = {1, 5, 3, 3, 8, 5, 2, 2, 2, 3, 1};

// System items the platform provides (cheat sheet and duplicate audit).
struct SystemItem {
  ShellMenu menu;
  std::string_view title;
  Shortcut shortcut;
  bool mac_only;
};
constexpr std::array kSystem = {
    SystemItem{M::kApp, "Hide iSolver", P("H"), true},
    SystemItem{M::kApp, "Hide Others", PA("H"), true},
};

std::string lower(std::string s) {
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

ShellCommand from_extra(const Extra& e) {
  ShellCommand c;
  c.id = std::string(e.id);
  c.menu = e.menu;
  c.title = std::string(e.title);
  c.shortcut = e.shortcut;
  c.bare_key = e.bare;
  c.feature = e.feature;
  c.owner = std::string(e.owner);
  c.checkable = e.checkable;
  c.extra_keys = std::string(e.extra_keys);
  return c;
}

void apply_notes(ShellCommand& c) {
  for (const auto& n : kNotes)
    if (n.id == c.id && c.extra_keys.empty()) c.extra_keys = std::string(n.extra_keys);
}

bool same_shortcut(const Shortcut& a, const Shortcut& b) {
  return !a.empty() && !b.empty() && a.key == b.key && a.primary == b.primary && a.shift == b.shift &&
         a.alt == b.alt && a.control == b.control;
}

}  // namespace

std::string_view shell_menu_title(ShellMenu m) {
  static constexpr std::array<std::string_view, size_t(M::kCount)> kTitles = {
      "iSolver", "File", "Edit", "Favorites", "View", "Navigate", "Tree", "Solver", "Analysis", "Window",
      "Help"};
  return size_t(m) < kTitles.size() ? kTitles[size_t(m)] : "?";
}

ShellMenu shell_menu_of(gs::app::MenuId m) {
  using gs::app::MenuId;
  switch (m) {
    case MenuId::kApp:
      return M::kApp;
    case MenuId::kFile:
      return M::kFile;
    case MenuId::kEdit:
      return M::kEdit;
    case MenuId::kView:
      return M::kView;
    case MenuId::kNavigate:
      return M::kNavigate;
    case MenuId::kTree:
      return M::kTree;
    case MenuId::kSolver:
      return M::kSolver;
    case MenuId::kWindow:
      return M::kWindow;
    case MenuId::kHelp:
      return M::kHelp;
  }
  return M::kHelp;
}

std::string ShellCommand::menu_title() const {
  std::string t = title;
  if (id == "nav.action") t = "Take Action 1-9";
  if (bare_key) {
    const std::string k = gs::app::shortcut_text(shortcut, gs::app::current_platform());
    t += "    " + (id == "nav.action" ? std::string("1-9") : k);
  }
  return t;
}

// The tab strip (L1, gui.md §2.1 "Window chrome"): short functional tab labels.
constexpr std::array kTabs = {
    DocumentTab{"view.tab.browser", gs::app::Tab::kBrowser, "Browser", "Browse the strategies of the tree"},
    DocumentTab{"view.tab.tree", gs::app::Tab::kTree, "Postflop Tree Building and Calculations",
                "Spot setup, tree building and the solve"},
};

std::span<const DocumentTab> document_tabs() { return kTabs; }

std::span<const MenuSlot> menu_layout() { return kLayout; }
std::span<const SubmenuInfo> submenus() { return kSubmenus; }
int section_count(ShellMenu m) { return size_t(m) < kSections.size() ? kSections[size_t(m)] : 0; }

std::optional<ShellCommand> find_shell_command(std::string_view id) {
  if (const auto* c = gs::app::find_command(id)) {
    ShellCommand s;
    s.id = std::string(c->id);
    s.menu = shell_menu_of(c->menu);
    s.title = std::string(c->title);
    s.shortcut = c->shortcut;
    s.bare_key = c->bare_key;
    s.role = c->role;
    s.feature = c->feature;
    s.checkable = c->checkable;
    s.submenu = std::string(c->submenu);
    s.from_core = true;
    for (const auto& o : kOwners)
      if (o.id == id) s.owner = std::string(o.owner);
    apply_notes(s);
    return s;
  }
  for (const auto& e : kExtras)
    if (e.id == id) {
      ShellCommand s = from_extra(e);
      apply_notes(s);
      return s;
    }
  return std::nullopt;
}

std::vector<ShellCommand> all_commands() {
  std::vector<ShellCommand> out;
  for (const auto& slot : kLayout)
    if (auto c = find_shell_command(slot.id)) out.push_back(std::move(*c));
  return out;
}

std::optional<MenuSlot> slot_of(std::string_view id) {
  for (const auto& s : kLayout)
    if (s.id == id) return s;
  for (const auto& sub : kSubmenus)
    if (!sub.anchor.empty() && sub.anchor == id) return MenuSlot{sub.anchor, sub.menu, sub.slot};
  return std::nullopt;
}

bool is_submenu_anchor(std::string_view id) {
  return std::any_of(kSubmenus.begin(), kSubmenus.end(),
                     [&](const SubmenuInfo& s) { return !s.anchor.empty() && s.anchor == id; });
}

std::vector<std::string> unplaced_core_commands() {
  std::vector<std::string> out;
  for (const auto& c : gs::app::commands())
    if (!slot_of(c.id)) out.emplace_back(c.id);
  return out;
}

std::vector<std::string> misplaced_core_commands() {
  std::vector<std::string> out;
  for (const auto& c : gs::app::commands()) {
    const auto slot = slot_of(c.id);
    if (!slot) continue;
    std::string problem;
    if (slot->menu != shell_menu_of(c.menu)) problem = "menu";
    std::string_view sub_title;
    for (const auto& sub : kSubmenus)
      if (sub.slot == slot->slot) sub_title = sub.title;
    if (!c.submenu.empty() && c.submenu != sub_title) problem += " submenu";
    if (c.submenu.empty() && !sub_title.empty() && !is_submenu_anchor(c.id) && c.id != gs::app::kTemplatesId)
      problem += " not-a-submenu-item";
    if (!problem.empty()) out.push_back(std::string(c.id) + ":" + problem);
  }
  return out;
}

std::vector<std::string> shadowed_core_ids() {
  std::vector<std::string> out;
  for (const auto& e : kExtras)
    if (gs::app::find_command(e.id)) out.emplace_back(e.id);
  return out;
}

std::vector<std::pair<std::string, std::string>> merged_duplicate_shortcuts() {
  struct K {
    std::string id;
    Shortcut s;
  };
  std::vector<K> keys;
  for (const auto& c : all_commands())
    if (!c.shortcut.empty() && !(c.bare_key && c.id == "nav.action")) keys.push_back({c.id, c.shortcut});
  for (const auto& s : kSystem) {
#ifndef __APPLE__
    if (s.mac_only) continue;
#endif
    keys.push_back({"system:" + std::string(s.title), s.shortcut});
  }
  std::vector<std::pair<std::string, std::string>> out;
  for (size_t i = 0; i < keys.size(); ++i)
    for (size_t j = i + 1; j < keys.size(); ++j)
      if (same_shortcut(keys[i].s, keys[j].s)) out.emplace_back(keys[i].id, keys[j].id);
  return out;
}

bool shortcut_is_text_editing(const Shortcut& s) {
  if (s.empty() || !s.primary || s.alt || s.control) return false;
  static constexpr std::array<std::string_view, 9> kKeys = {
      "C", "V", "X", "A", "Z", "UpArrow", "DownArrow", "LeftArrow", "RightArrow"};
  return std::find(kKeys.begin(), kKeys.end(), s.key) != kKeys.end() &&
         (!s.shift || s.key == "Z" || s.key.find("Arrow") != std::string_view::npos);
}

std::string menu_path(std::string_view id, ShellMenu m, gs::app::Platform p) {
  if (p != gs::app::Platform::kMac) {
    if (id == "app.settings") return "Settings";
    if (id == "app.quit") return "File";
    if (id == "app.about") return "Help";
    if (m == M::kWindow) return "View ▸ Window";
  }
  return std::string(shell_menu_title(m));
}

std::vector<CheatRow> cheat_rows(std::string_view filter, int column, bool ascending, gs::app::Platform p) {
  std::vector<CheatRow> rows;
  for (const auto& s : kSystem) {
    if (s.mac_only && p != gs::app::Platform::kMac) continue;
    rows.push_back({menu_path("", s.menu, p), std::string(s.title), gs::app::shortcut_text(s.shortcut, p)});
  }
  for (const auto& c : all_commands()) {
    if (!c.available()) continue;
    if (c.shortcut.empty() && c.extra_keys.empty()) continue;
    std::string keys = c.id == "nav.action" ? "1 ... 9" : gs::app::shortcut_text(c.shortcut, p);
    if (!c.extra_keys.empty() && c.id != "nav.action") keys += keys.empty() ? c.extra_keys : "  /  " + c.extra_keys;
    rows.push_back({menu_path(c.id, c.menu, p), c.title, keys});
  }
  if (!filter.empty()) {
    const std::string f = lower(std::string(filter));
    std::erase_if(rows, [&](const CheatRow& r) {
      return lower(r.menu + " " + r.title + " " + r.keys).find(f) == std::string::npos;
    });
  }
  if (column >= 0 && column <= 2) {
    auto key = [column](const CheatRow& r) -> const std::string& {
      return column == 0 ? r.menu : column == 1 ? r.title : r.keys;
    };
    std::stable_sort(rows.begin(), rows.end(), [&](const CheatRow& a, const CheatRow& b) {
      return ascending ? key(a) < key(b) : key(b) < key(a);
    });
  }
  return rows;
}

}  // namespace isolver
