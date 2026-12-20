// The shell's pure C++ parts (no Slint): the merged menu catalog and its layout, the text-field shortcut
// hand-off, the cheat sheet and the template locations.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "about_info.hpp"
#include "shell_catalog.hpp"
#include "shell_store.hpp"
#include "status_text.hpp"
#include "test_framework.hpp"

using namespace isolver;
namespace fs = std::filesystem;

namespace {
const fs::path kExamples = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples";
}  // namespace

TEST(shell_catalog_layout_complete) {
  CHECK(unplaced_core_commands().empty());
  std::set<std::string> seen;
  for (const auto& slot : menu_layout()) {
    CHECK(seen.insert(std::string(slot.id)).second);  // each id once
    const auto c = find_shell_command(slot.id);
    CHECK(c.has_value());
    if (!c) continue;
    CHECK(c->menu == slot.menu);
    if (slot.slot.starts_with("sub:")) {
      bool found = false;
      for (const auto& s : submenus()) found |= s.slot == slot.slot && s.menu == slot.menu;
      CHECK(found);
    } else {
      CHECK(slot.slot.size() >= 2 && slot.slot[0] == 's');
      CHECK(std::stoi(std::string(slot.slot.substr(1))) < section_count(slot.menu));
    }
  }
  CHECK_EQ(all_commands().size(), seen.size());
}

// Integration: the core catalog and the shell's §2.12 layout agree. A core command sits in its own menu and
// in the submenu its Command::submenu names (Open Recent and Load Range are the dynamic submenus' anchors),
// and the shell never redefines a core id (its entry would be dead: the core entry wins).
TEST(shell_catalog_matches_core) {
  for (const auto& m : misplaced_core_commands()) ::gs::test::report(__FILE__, __LINE__, "misplaced " + m);
  for (const auto& id : shadowed_core_ids()) ::gs::test::report(__FILE__, __LINE__, "shadowed core id " + id);
  CHECK(is_submenu_anchor(gs::app::kOpenRecentId));
  CHECK(is_submenu_anchor(gs::app::kLoadRangeId));
  const auto recent = slot_of(gs::app::kOpenRecentId);
  CHECK(recent && recent->slot == "sub:recent");
  // Checkable core items stay checkable in the shell (radio / toggle menu items).
  for (const auto& c : gs::app::commands()) {
    const auto s = find_shell_command(c.id);
    CHECK(s && s->checkable == c.checkable);
  }
}

// L1 (gui.md §2.12 "Menu order"): the menu bar in the familiar order (Favorites after Edit), and the tab strip with
// Browser first, its ⌘1 / ⌘2 in strip order.
TEST(shell_menu_order_and_tabs) {
  std::string titles;
  for (int m = 0; m < int(ShellMenu::kCount); ++m) titles += std::string(shell_menu_title(ShellMenu(m))) + " ";
  if (titles != "iSolver File Edit Favorites View Navigate Tree Solver Analysis Window Help ")
    ::gs::test::report(__FILE__, __LINE__, "menu order: " + titles);
  const auto tabs = document_tabs();
  CHECK(tabs.size() == 2);
  CHECK(tabs[0].command == "view.tab.browser" && tabs[0].tab == gs::app::Tab::kBrowser && tabs[0].title == "Browser");
  CHECK(tabs[1].command == "view.tab.tree" && tabs[1].tab == gs::app::Tab::kTree &&
        tabs[1].title == "Postflop Tree Building and Calculations");
  for (size_t i = 0; i < tabs.size(); ++i) {
    const auto c = find_shell_command(tabs[i].command);
    CHECK(c && c->menu == ShellMenu::kView && c->title == tabs[i].title);
    CHECK(c && c->shortcut.primary && !c->shortcut.shift && !c->shortcut.alt &&
          c->shortcut.key == "Digit" + std::to_string(i + 1));
  }
  // The View menu lists the tabs in strip order, first.
  std::vector<std::string_view> view;
  for (const auto& slot : menu_layout())
    if (slot.menu == ShellMenu::kView) view.push_back(slot.id);
  CHECK(view.size() >= 2 && view[0] == "view.tab.browser" && view[1] == "view.tab.tree");
}

// L1: both menu bars of document_window.slint in the familiar order (the gate reads the native bar on macOS
// only), and the Keyboard Shortcuts window naming the menus each platform shows.
TEST(shell_menu_bar_per_platform) {
  std::ifstream in(std::string(GPUSOLVER_SOURCE_DIR) + "/apps/isolver/ui/document_window.slint");
  CHECK(in.good());
  std::string line, mac, other, pending;
  bool in_bar = false;
  int pending_for = 0;  // 1 both, 2 macOS only, 3 others only
  while (std::getline(in, line)) {
    if (line == "    MenuBar {") in_bar = true;
    else if (in_bar && line == "    }") break;
    if (!in_bar) continue;
    if (line.starts_with("        ") && !line.starts_with("         ") && line.ends_with("Menu {"))
      pending_for = line.find("if !PlatformInfo.macos:") != std::string::npos ? 3
                    : line.find("if PlatformInfo.macos:") != std::string::npos ? 2
                                                                               : 1;
    else if (pending_for && line.starts_with("            title: \"")) {
      const size_t a = line.find('"') + 1;
      const std::string t = line.substr(a, line.find('"', a) - a);
      if (pending_for != 3) mac += t + " ";
      if (pending_for != 2) other += t + " ";
      pending_for = 0;
    }
  }
  if (mac != "File Edit Favorites View Navigate Tree Solver Analysis Window Help ")
    ::gs::test::report(__FILE__, __LINE__, "macOS menu bar: " + mac);
  if (other != "File Edit Favorites View Navigate Tree Solver Analysis Settings Help ")
    ::gs::test::report(__FILE__, __LINE__, "Linux menu bar: " + other);

  auto menu_of = [](gs::app::Platform p, std::string_view title) {
    for (const auto& r : cheat_rows("", -1, true, p))
      if (r.title == title) return r.menu;
    return std::string("?");
  };
  using gs::app::Platform;
  CHECK(menu_of(Platform::kMac, "Settings...") == "iSolver");
  CHECK(menu_of(Platform::kMac, "Quit iSolver") == "iSolver");
  CHECK(menu_of(Platform::kMac, "Minimize") == "Window");
  CHECK(menu_of(Platform::kOther, "Settings...") == "Settings");
  CHECK(menu_of(Platform::kOther, "Quit iSolver") == "File");
  CHECK(menu_of(Platform::kOther, "Minimize") == "View ▸ Window");
  CHECK(menu_of(Platform::kOther, "Browser") == "View");
  for (const auto& r : cheat_rows("", -1, true, Platform::kOther)) CHECK(r.menu != "iSolver" && r.menu != "Window");
}

// L1: the status bar's texts.
TEST(shell_status_texts) {
  using gs::api::JobState;
  ConnectionInput c;
  c.planned_backend = "hybrid";
  CHECK(connection_text(c) == "Connected: hybrid,");
  c.estimate_backend = "hybrid (CPU + Apple M4 Pro)";
  CHECK(connection_text(c) == "Connected: hybrid (CPU + Apple M4 Pro),");
  c.job_backend = "hybrid";
  c.job_threads = 12;
  CHECK(connection_text(c) == "Connected: hybrid (CPU + Apple M4 Pro), 12 threads,");
  c.job_backend = "cpu";  // a CPU fallback at Build: the estimate's GPU description no longer applies
  CHECK(connection_text(c) == "Connected: cpu, 12 threads,");
  c.job_backend = "hybrid (stub)";  // an engine that names itself: shown as it is, not as the estimate's device
  CHECK(connection_text(c) == "Connected: hybrid (stub), 12 threads,");
  c = {};
  c.planned_backend = "cpu";
  c.planned_threads = 1;
  CHECK(connection_text(c) == "Connected: cpu, 1 thread,");

  ReadoutInput r;
  r.state = JobState::kEmpty;
  r.status_line = "No tree";
  CHECK(solve_readout(r) == "No tree");
  r.state = JobState::kFinished;
  r.iteration = "439";
  r.exploitability = "0.10% pot";
  r.elapsed = "4.7 s";
  CHECK(solve_readout(r) == "it 439 · 0.10% pot · 4.7 s · Finished");
  r.state = JobState::kRunning;
  r.phase = "warming GPU";
  r.saving = true;
  CHECK(solve_readout(r) == "it 439 · 0.10% pot · 4.7 s · Running (warming GPU) · saving");
}

TEST(shell_catalog_no_duplicate_shortcuts) {
  const auto d = merged_duplicate_shortcuts();
  for (const auto& [a, b] : d) std::cerr << "  duplicate shortcut: " << a << " / " << b << "\n";
  CHECK(d.empty());
}

TEST(shell_catalog_core_wins) {
  // A core id keeps the core's title and shortcut.
  const auto go = find_shell_command("solver.go");
  CHECK(go && go->from_core && go->available() && go->title == "Go" && go->shortcut.key == "R" && go->shortcut.primary);
  // Unbuilt items stay in the catalog (so shortcuts stay reserved) but are hidden until their switch flips on,
  // with no version suffix in menu_title().
  const auto console = find_shell_command("analysis.console");
  CHECK(console && !console->from_core && !console->available() &&
        console->menu_title().find("v0.") == std::string::npos);
  // All v0.2 UI packages (U5, U6, U8, U9, U10, U11, U15) are built and available.
  for (const char* id : {"fav.add_node", "fav.add_spot", "fav.manage", "window.library", "tree.editor",
                         "analysis.runouts", "view.line_freq_overlay", "view.runout_strip",
                         "view.double_grid", "view.layout.auto", "view.layout.large", "view.layout.small",
                         "analysis.node_locking", "analysis.compare_nodes", "view.mode.eqr", "view.mode.compare_ev",
                         "view.freq.combo", "view.freq.real", "view.cell.opacity", "edit.copy_node_table",
                         "file.export.image", "analysis.solve_exact", "analysis.from_blueprint",
                         "analysis.compare_blueprint", "analysis.solve_further",
                         "view.hand_layout.classes", "view.hand_layout.top_two", "view.hand_layout.made_draw",
                         "view.hand_layout.key_cards"}) {
    const auto live = find_shell_command(id);
    CHECK(live && live->available() && live->menu_title().find("v0.") == std::string::npos);
  }
  // v0.3+ items stay hidden until built.
  for (const char* id : {"file.new_from_template", "analysis.solve_subtree", "analysis.round_strategies",
                         "analysis.console", "window.job_queue"}) {
    const auto hidden = find_shell_command(id);
    CHECK(hidden && !hidden->available() && hidden->menu_title().find("v0.") == std::string::npos);
  }
  // Every unbuilt Feature-gated shell command is hidden by default and becomes available when its switch flips on.
  int gated_count = 0;
  for (const auto& c : all_commands()) {
    if (c.feature == gs::app::Feature::kAlways || gs::app::feature_available(c.feature)) continue;
    ++gated_count;
    CHECK(c.menu_title().find("v0.") == std::string::npos);
    CHECK(!c.available());
    gs::app::ScopedFeatureOverride ov(c.feature, true);
    const auto revealed = find_shell_command(c.id);
    CHECK(revealed && revealed->available());
  }
  CHECK(gated_count >= 5);
  {
    const auto nl = find_shell_command("analysis.node_locking");
    CHECK(nl && nl->available() && nl->menu_title() == "Node Locking...");
  }
  CHECK(!find_shell_command("file.recent:3"));
}

TEST(shell_catalog_text_editing_keys) {
  CHECK(shortcut_is_text_editing(find_shell_command("edit.copy")->shortcut));
  CHECK(shortcut_is_text_editing(find_shell_command("edit.paste")->shortcut));
  CHECK(shortcut_is_text_editing(find_shell_command("edit.undo")->shortcut));
  CHECK(shortcut_is_text_editing(find_shell_command("edit.redo")->shortcut));
  CHECK(shortcut_is_text_editing(find_shell_command("nav.rank_next")->shortcut));
  CHECK(!shortcut_is_text_editing(find_shell_command("solver.go")->shortcut));
  CHECK(!shortcut_is_text_editing(find_shell_command("tree.paste_config")->shortcut));  // ⇧⌘V
}

TEST(shell_cheat_sheet) {
  const auto all = cheat_rows("", -1, true, gs::app::Platform::kMac);
  CHECK(all.size() >= 35);  // built commands with keys, plus the system items
  // Hidden features are absent from the cheat sheet and no row carries a version suffix; U5, U8, U9 and U10 shortcuts are present.
  bool found_add_fav = false, found_library = false, found_tree_editor = false, found_runouts = false,
       found_double_grid = false;
  for (const auto& r : all) {
    CHECK(r.title.find("v0.") == std::string::npos);
    CHECK(r.title != "Console" && r.title != "Job Queue" &&
          r.title != "Cycle Grid Player" && r.title != "New from Template...");
    found_add_fav |= (r.title == "Add Current Node" && r.keys == "⌘D");
    found_library |= (r.title == "Library" && r.keys == "⌥⌘L");
    found_tree_editor |= (r.title == "Tree Editor..." && r.keys == "⌥⌘E");
    found_runouts |= (r.title == "Runouts (Hotness)" && r.keys == "⇧⌘H");
    found_double_grid |= (r.title == "Double Grid" && r.keys == "⌥⌘G");
  }
  CHECK(found_add_fav && found_library && found_tree_editor && found_runouts && found_double_grid);
  {
    const auto eqr = cheat_rows("EQR", -1, true, gs::app::Platform::kMac);
    CHECK_EQ(eqr.size(), size_t(1));
    CHECK(eqr[0].keys == "⌥⌘5");
    const auto cmp = cheat_rows("Compare", -1, true, gs::app::Platform::kMac);
    bool has_cmp = false;
    for (const auto& r : cmp) has_cmp |= (r.title == "Compare" && r.keys == "⌥⌘7");
    CHECK(has_cmp);
  }
  {
    const auto with_nl = cheat_rows("Node Locking", -1, true, gs::app::Platform::kMac);
    CHECK_EQ(with_nl.size(), size_t(1));
    CHECK(with_nl[0].title == "Node Locking..." && with_nl[0].keys == "⇧⌘L");
  }
  {
    const auto hl = cheat_rows("Top Two", -1, true, gs::app::Platform::kMac);
    CHECK_EQ(hl.size(), size_t(1));
    CHECK(hl[0].title == "Top Two" && hl[0].keys == "⌃⌘2");
  }
  const auto go = cheat_rows("Go", -1, true, gs::app::Platform::kMac);
  CHECK(!go.empty() && go.size() < all.size());
  bool found = false;
  for (const auto& r : cheat_rows("", -1, true, gs::app::Platform::kMac)) found |= r.title == "Go" && r.keys == "⌘R";
  CHECK(found);
  const auto other = cheat_rows("", -1, true, gs::app::Platform::kOther);
  found = false;
  for (const auto& r : other) found |= r.title == "Go" && r.keys == "Ctrl+R";
  CHECK(found);
  const auto sorted = cheat_rows("", 1, true, gs::app::Platform::kMac);
  CHECK(std::is_sorted(sorted.begin(), sorted.end(),
                       [](const CheatRow& a, const CheatRow& b) { return a.title < b.title; }));
}

// The built-in templates: the source tree's schemas/examples in a development build (the app core's
// list_templates reads them; tests/app covers it).
TEST(shell_templates) {
  const auto dirs = template_dirs("/opt/x/bin/isolver-gui", GPUSOLVER_SOURCE_DIR);
  CHECK(dirs.size() == 4);
  CHECK(dirs[1].lexically_normal() == fs::path("/opt/x/share/isolver/templates"));
  CHECK(dirs.back() == kExamples);
  const fs::path d = builtin_templates_dir("/opt/x/bin/isolver-gui", GPUSOLVER_SOURCE_DIR);
  std::error_code ec;
  CHECK(fs::equivalent(d, kExamples, ec));
  CHECK(builtin_templates_dir("/opt/x/bin/isolver-gui", "").empty());

  // ISOLVER_NO_SOURCE_FALLBACK disables the source-tree fallback.
  const char* prev = std::getenv("ISOLVER_NO_SOURCE_FALLBACK");
  const std::string saved = prev ? prev : "";
  ::setenv("ISOLVER_NO_SOURCE_FALLBACK", "1", 1);
  CHECK(effective_source_dir(GPUSOLVER_SOURCE_DIR).empty());
  ::setenv("ISOLVER_NO_SOURCE_FALLBACK", "0", 1);
  CHECK(effective_source_dir(GPUSOLVER_SOURCE_DIR) == fs::path(GPUSOLVER_SOURCE_DIR));
  if (prev)
    ::setenv("ISOLVER_NO_SOURCE_FALLBACK", saved.c_str(), 1);
  else
    ::unsetenv("ISOLVER_NO_SOURCE_FALLBACK");
}

TEST(shell_about_info) {
  const AboutInfo a = about_info();
  CHECK(a.app_name == "iSolver");
  CHECK(!a.version.empty());
  CHECK(a.license.find("PolyForm Noncommercial License 1.0.0") != std::string::npos);
  CHECK(a.license.find("Required Notice: Copyright 2026 Ran Liu") != std::string::npos);
  std::string joined;
  for (const auto& n : a.third_party) joined += n.component + " " + n.detail + "\n";
  for (const char* must : {"OMPEval", "libdivide", "Eigen", "zstd", "nlohmann/json", "SQLite", "Slint", "CUDA",
                           "Timo A.", "ridiculous_fish", "Meta Platforms", "Niels Lohmann", "SixtyFPS"})
    CHECK(joined.find(must) != std::string::npos);

  // Full notices file: contains verbatim license texts and copyright notices for every bundled dependency.
  fs::path nf;
  const std::string full = load_full_notices("/opt/x/bin/isolver-gui", GPUSOLVER_SOURCE_DIR, &nf);
  CHECK(!nf.empty());
  for (const char* must : {"Copyright (c) 2016, Timo A.",
                           "Copyright (C) 2010 ridiculous_fish",
                           "Mozilla Public License Version 2.0",
                           "Copyright (c) Meta Platforms, Inc. and affiliates.",
                           "Copyright (c) 2013-2022 Niels Lohmann",
                           "Slint Royalty-free Desktop, Mobile, and Web Applications License",
                           "Permission is hereby granted, free of charge",
                           "The author disclaims copyright to this source code"})
    CHECK(full.find(must) != std::string::npos);
}
