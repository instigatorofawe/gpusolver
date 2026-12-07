// The shell's pure C++ parts (no Slint): the merged menu catalog and its layout, the text-field shortcut
// hand-off, the cheat sheet and the template locations.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <string>

#include "about_info.hpp"
#include "shell_catalog.hpp"
#include "shell_store.hpp"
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

TEST(shell_catalog_no_duplicate_shortcuts) {
  const auto d = merged_duplicate_shortcuts();
  for (const auto& [a, b] : d) std::cerr << "  duplicate shortcut: " << a << " / " << b << "\n";
  CHECK(d.empty());
}

TEST(shell_catalog_core_wins) {
  // A core id keeps the core's title and shortcut.
  const auto go = find_shell_command("solver.go");
  CHECK(go && go->from_core && go->title == "Go" && go->shortcut.key == "R" && go->shortcut.primary);
  const auto later = find_shell_command("analysis.node_locking");
  CHECK(later && !later->from_core && later->later() && later->menu_title().find("(v0.3)") != std::string::npos);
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
  CHECK(all.size() >= 50);  // the commands that have keys, plus the system items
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
