// The shell's pure C++ parts (no Slint): the merged menu catalog and its layout, the text-field shortcut
// hand-off, the cheat sheet, spot documents, recent files, window state and templates.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>

#include "shell_catalog.hpp"
#include "shell_store.hpp"
#include "test_framework.hpp"

using namespace isolver;
namespace fs = std::filesystem;

namespace {
fs::path scratch(const std::string& name) {
  const fs::path d = fs::temp_directory_path() / ("isolver_shell_tests_" + name);
  fs::remove_all(d);
  fs::create_directories(d);
  return d;
}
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

TEST(shell_spot_document_round_trip) {
  const auto d = scratch("spot");
  auto doc = SpotDocument::load(kExamples / "S3_QsJh2h.ispot");
  CHECK(doc.name() == "S3 SRP BB vs BTN 100bb - QsJh2h");
  CHECK(doc.board() == "QsJh2h");
  CHECK(!doc.spot_json().empty());
  doc.set_name("Renamed");
  doc.add_solution("/tmp/x.isol", "abc", 0.25);
  doc.save(d / "a.ispot");
  const auto back = SpotDocument::load(d / "a.ispot");
  CHECK(back == doc);
  CHECK(back.name() == "Renamed");
  // A bare gs.spot/1 is wrapped.
  const auto wrapped = SpotDocument::parse(doc.spot_json());
  CHECK(wrapped.doc.value("schema", "") == "gs.spotdoc/1");
  CHECK(wrapped.spot_json() == doc.spot_json());
  bool threw = false;
  try {
    SpotDocument::parse("{not json");
  } catch (const std::exception&) {
    threw = true;
  }
  CHECK(threw);
  CHECK(file_kind("a/b.ISPOT") == FileKind::kSpot);
  CHECK(file_kind("b.isol") == FileKind::kSolution);
  CHECK(file_kind("c.txt") == FileKind::kUnknown);
}

TEST(shell_engine_options_from_document) {
  const auto doc = SpotDocument::load(kExamples / "S3_QsJh2h.ispot");
  gs::app::Settings s;
  s.solver.backend = "cpu";
  const auto e = doc.engine_options(s);
  CHECK(e.engine_json.find("hybrid") != std::string::npos);  // the document's own options win
  const auto t = doc.targets(s);
  CHECK_NEAR(t.target_metric, 0.3, 1e-12);
  CHECK_EQ(t.max_iterations, 5000u);
}

TEST(shell_recent_files) {
  const auto d = scratch("recent");
  RecentFiles r(d / "recent.json");
  for (int i = 0; i < 12; ++i) {
    const fs::path f = d / ("f" + std::to_string(i) + ".ispot");
    write_text_atomic(f, "{}");
    r.add(f);
  }
  r.add(d / "f3.ispot");  // moves to the front
  r.save();
  RecentFiles back(d / "recent.json");
  back.load();
  const auto list = back.list();
  CHECK_EQ(list.size(), RecentFiles::kMax);
  CHECK(list.front().filename() == "f3.ispot");
  fs::remove(d / "f11.ispot");
  CHECK_EQ(back.list().size(), RecentFiles::kMax - 1);  // missing files are not listed
  back.clear();
  CHECK(back.list().empty());
}

TEST(shell_window_state_store) {
  const auto d = scratch("windows");
  WindowStateStore s(d / "windows.json");
  WindowState w;
  w.x = 10;
  w.y = 20;
  w.width = 1000;
  w.height = 700;
  w.has_position = true;
  w.tab = "browser";
  w.view = "tab=browser&mode=ev&grid=actor&units=chips";
  w.path = "X/B18";
  w.show_log = false;
  s.put(WindowStateStore::key_for(d / "a.ispot"), w);
  s.put(WindowStateStore::key_for({}), w);
  s.save();
  WindowStateStore back(d / "windows.json");
  back.load();
  CHECK(back.get(WindowStateStore::key_for(d / "a.ispot")) == std::optional<WindowState>(w));
  CHECK(back.get("untitled").has_value());
  CHECK(!back.get("nope").has_value());
  write_text_atomic(d / "windows.json", "garbage");
  WindowStateStore bad(d / "windows.json");
  bad.load();  // lenient
  CHECK_EQ(bad.size(), size_t(0));
}

TEST(shell_window_state_store_evicts_least_recently_used) {
  const auto d = scratch("windows_lru");
  WindowStateStore s(d / "windows.json");
  WindowState w;
  w.width = 800;
  w.height = 600;
  s.put("untitled", w);
  // Fill to the bound with paths that sort after "/a": the oldest one is "/m/0000.ispot".
  for (size_t i = 0; i + 1 < WindowStateStore::kMax; ++i) {
    char name[32];
    std::snprintf(name, sizeof name, "/m/%04zu.ispot", i);
    s.put(name, w);
  }
  CHECK_EQ(s.size(), WindowStateStore::kMax);
  s.put("/m/0000.ispot", w);  // used again: now the newest
  // A new path that sorts before every other is kept, and the least recently used entry goes.
  s.put("/a.ispot", w);
  CHECK_EQ(s.size(), WindowStateStore::kMax);
  CHECK(s.get("/a.ispot").has_value());
  CHECK(s.get("/m/0000.ispot").has_value());
  CHECK(!s.get("/m/0001.ispot").has_value());
  CHECK(s.get("untitled").has_value());
  // The order survives a save / load.
  s.save();
  WindowStateStore back(d / "windows.json");
  back.load();
  back.put("/b.ispot", w);
  CHECK(!back.get("/m/0002.ispot").has_value());
  CHECK(back.get("/m/0003.ispot").has_value());
  CHECK(back.get("/a.ispot").has_value());
  CHECK(back.get("/b.ispot").has_value());
}

TEST(shell_templates) {
  const auto t = list_templates({fs::path("/nonexistent"), kExamples});
  CHECK(t.size() >= 3);
  CHECK(std::is_sorted(t.begin(), t.end(), [](const Template& a, const Template& b) { return a.file < b.file; }));
  CHECK(!t.front().title.empty());
  const auto dirs = template_dirs("/opt/x/bin/isolver-gui", GPUSOLVER_SOURCE_DIR);
  CHECK(!dirs.empty() && dirs.back() == kExamples);
}
