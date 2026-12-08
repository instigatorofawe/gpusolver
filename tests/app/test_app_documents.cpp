// C3' documents and files: .ispot round trips (schemas/examples), DocumentModel (undo, the Edited state,
// save / save as, crash-recovery copies, saved solutions), file helpers, Open Recent, UI state, library
// folders, ranges, templates and favorites. Plain files in a scratch directory; no engine.
#include <chrono>
#include <filesystem>
#include <string>

#include "app/file_io.hpp"
#include "app/library.hpp"
#include "app/recent_files.hpp"
#include "app/spot_document.hpp"
#include "app/ui_state.hpp"
#include "fixtures.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace fs = std::filesystem;

TEST(app_spot_document_examples_round_trip) {
  int n = 0;
  for (const auto& e : fs::directory_iterator(test::source_path("schemas/examples"))) {
    if (e.path().extension() != ".ispot") continue;
    ++n;
    gs::api::Status st;
    const auto d = load_spot_document(e.path(), &st);
    CHECK(d.has_value());
    if (!d) {
      gs::test::report(__FILE__, __LINE__, e.path().string() + ": " + st.message);
      continue;
    }
    CHECK(!d->spot_json.empty());
    CHECK(!d->board().empty());
    const auto again = SpotDocument::parse(d->to_json());
    CHECK(again.has_value());
    if (again) CHECK(*again == *d);
    CHECK(d->to_json() == again->to_json());  // stable output
  }
  CHECK(n >= 3);
  // A bare gs.spot/2 becomes a document; garbage is an error; a gs.spot/1 or gs.spotdoc/1 is refused (kFormat).
  const auto bare = SpotDocument::parse(R"({"schema":"gs.spot/2","start":{"board":"AsKd7c"}})");
  CHECK(bare && bare->board() == "AsKd7c" && bare->title() == "AsKd7c");
  gs::api::Status err;
  CHECK(!SpotDocument::parse("{nope", &err));
  CHECK(!err.ok());
  CHECK(!SpotDocument::parse(R"({"schema":"gs.other/1"})"));
  for (const char* old : {R"({"schema":"gs.spot/1","players":[]})", R"({"schema":"gs.spotdoc/1","spot":{}})"}) {
    gs::api::Status st;
    CHECK(!SpotDocument::parse(old, &st));
    CHECK(st.code == gs::api::Code::kFormat && st.message.find("older version") != std::string::npos);
  }
  CHECK(!default_spot_document().spot_json.empty());
}

TEST(app_document_model_edits_save_and_recovery) {
  test::TempDir tmp("doc");
  SpotDocument d = default_spot_document();
  DocumentModel m(d);
  int changes = 0, spot_changes = 0;
  m.on_changed = [&](bool spot) {
    ++changes;
    spot_changes += spot;
  };
  CHECK(m.untitled());
  CHECK(!m.edited());
  const uint64_t rev0 = m.spot_revision();
  CHECK(m.update("Rename", [](SpotDocument& x) { x.name = "Renamed"; }));
  CHECK(!m.update("Nothing", [](SpotDocument&) {}));  // no change, no undo step
  CHECK(m.edited());
  CHECK(m.window_title() == "Renamed - Edited");
  CHECK_EQ(m.spot_revision(), rev0);
  CHECK(m.update("Edit Spot", [](SpotDocument& x) { x.spot_json = R"({"schema":"gs.spot/2"})"; }));
  CHECK(m.spot_revision() > rev0);
  CHECK_EQ(spot_changes, 1);
  // UI state is neither an edit nor undoable, and undo keeps it.
  m.set_ui_state("X/B18", "tab=browser");
  CHECK(m.undo());
  CHECK(m.doc().last_path == "X/B18");
  CHECK(m.doc().spot_json == d.spot_json);
  CHECK(m.undo());
  CHECK(!m.edited());  // back at the opened state
  CHECK(m.redo());
  CHECK(m.edited());

  // Save: untitled refuses, Save As writes and cleans; reopening gives the same document.
  CHECK(!m.save().ok());
  const fs::path file = tmp / "Trees/My Spot.ispot";
  CHECK(m.save_as(file).ok());
  CHECK(!m.edited());
  CHECK(m.display_name() == "My Spot");
  const auto back = load_spot_document(file);
  CHECK(back && *back == m.doc());

  // Crash recovery: after the interval, an edited document leaves a copy; saving removes it.
  const fs::path rec = tmp / "Recovery";
  CHECK(m.update("Rename", [](SpotDocument& x) { x.name = "Again"; }));
  const auto later = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  CHECK(m.autosave_due(later, std::chrono::seconds(30)));
  CHECK(m.autosave(rec, later).ok());
  CHECK(!m.autosave_due(later, std::chrono::seconds(30)));  // nothing new since the copy
  auto list = list_recoveries(rec);
  CHECK_EQ(list.size(), size_t(1));
  if (!list.empty()) CHECK(fs::path(list[0].original) == file);
  CHECK(m.save().ok());
  CHECK(list_recoveries(rec).empty());

  // A saved solution is recorded relative to the document and saved without an "Edited" state.
  SavedSolution s;
  s.file = (tmp / "Trees/My Spot.isol").string();
  s.solution_id = "0190-abc";
  m.add_solution(s);
  CHECK(!m.edited());
  CHECK_EQ(m.doc().solutions.size(), size_t(1));
  CHECK(m.doc().solutions[0].file == "My Spot.isol");
  CHECK(resolve_solution_file(file, "My Spot.isol") == tmp / "Trees/My Spot.isol");
  const auto reread = load_spot_document(file);
  CHECK(reread && reread->solutions.size() == 1);
  // Save As into another folder re-bases the relative reference.
  const fs::path moved = tmp / "Elsewhere/Copy.ispot";
  CHECK(m.save_as(moved).ok());
  CHECK(resolve_solution_file(moved, m.doc().solutions[0].file) == tmp / "Trees/My Spot.isol");

  // reset(): browse mode's document, clean and without undo.
  m.reset(default_spot_document());
  CHECK(!m.edited());
  CHECK(m.untitled());
  CHECK(!m.undo_stack().can_undo());
  CHECK(changes > 0);
}

TEST(app_file_helpers) {
  test::TempDir tmp("files");
  CHECK(sanitize_file_name("a/b:c*?") .find('/') == std::string::npos);
  CHECK(!sanitize_file_name("").empty());
  CHECK(write_file_atomic(tmp / "sub/x.txt", "hello"));
  CHECK(read_file(tmp / "sub/x.txt") == std::optional<std::string>("hello"));
  CHECK(!read_file(tmp / "missing.txt"));
  CHECK(unique_path(tmp / "sub", "x", ".txt") == tmp / "sub/x-2.txt");
  CHECK(unique_path(tmp / "sub", "y", ".txt") == tmp / "sub/y.txt");
}

TEST(app_recent_files) {
  test::TempDir tmp("recent");
  RecentFiles r(tmp / "recent.json", 3);
  CHECK(r.load());  // missing = empty
  CHECK(r.items().empty());
  for (const char* n : {"a/x.ispot", "b/x.ispot", "c.isol", "d.ispot"}) {
    write_file_atomic(tmp / n, "{}");
    r.add(tmp / n, 100);
  }
  CHECK_EQ(r.items().size(), size_t(3));  // trimmed to the limit
  CHECK(r.items()[0].path.filename() == "d.ispot");
  CHECK(r.items()[1].kind == RecentKind::kSolution);
  r.add(tmp / "b/x.ispot");  // moves to the front, no duplicate
  CHECK_EQ(r.items().size(), size_t(3));
  CHECK(r.items()[0].path.filename() == "x.ispot");
  CHECK(r.save());
  RecentFiles again(tmp / "recent.json", 3);
  CHECK(again.load());
  CHECK(again.items() == r.items());
  // Titles: colliding names get their folder.
  r.add(tmp / "a/x.ispot");
  const auto titles = r.titles();
  CHECK(titles[0] != titles[1]);
  CHECK(titles[0].find("x.ispot") != std::string::npos);
  fs::remove(tmp / "d.ispot");
  CHECK_EQ(r.prune_missing(), size_t(1));
  CHECK(r.remove(tmp / "a/x.ispot"));
  r.clear();
  CHECK(r.items().empty());
}

TEST(app_ui_state_store) {
  test::TempDir tmp("uistate");
  UiStateStore s(tmp / "state.json");
  CHECK(s.load());
  CHECK(!s.frame("spot"));
  s.set_frame("spot", {100, 80, 1280, 800, false, false});
  s.set_split("browser", 1.7);  // clamped
  s.set_document(tmp / "a.ispot", {"X/B18", "tab=browser&mode=ev", 0, "node,dock", "", 0, 0, 0});
  s.set_open_documents({tmp / "a.ispot"});
  CHECK(s.dirty());
  CHECK(s.save());
  UiStateStore t(tmp / "state.json");
  CHECK(t.load());
  CHECK(t.frame("spot") == std::optional<WindowFrame>(WindowFrame{100, 80, 1280, 800, false, false}));
  CHECK_NEAR(t.split("browser", 0.5), 1.0, 1e-9);
  CHECK_NEAR(t.split("other", 0.25), 0.25, 1e-9);
  const auto d = t.document(tmp / "a.ispot");
  CHECK(d && d->last_path == "X/B18" && d->at > 0 && d->panels == "node,dock");
  CHECK_EQ(t.open_documents().size(), size_t(1));
  // A frame off every screen comes back on the main one; a cascaded one moves.
  const std::vector<ScreenRect> screens = {{0, 0, 1440, 900}};
  const WindowFrame off{5000, 5000, 800, 600, false, false};
  const WindowFrame fit = fit_to_screens(off, screens, {40, 40, 800, 600, false, false});
  CHECK(fit.x >= 0 && fit.x + fit.width <= 1440 && fit.y + fit.height <= 900);
  const WindowFrame big{0, 0, 4000, 3000, false, false};
  const WindowFrame shrunk = fit_to_screens(big, screens, {});
  CHECK(shrunk.width <= 1440 && shrunk.height <= 900);
  CHECK(cascade(fit, 2).x == fit.x + 48);
}

TEST(app_library_ranges_templates_favorites) {
  test::TempDir tmp("library");
  const fs::path root = tmp / "iSolver";
  CHECK(ensure_library(root));
  CHECK(fs::is_directory(root / "Trees") && fs::is_directory(root / "Ranges") && fs::is_directory(root / "Solutions"));
  // Ranges: save into subfolders, list as a tree (folders first), load folds lines.
  const auto f = save_range_file(root, "SRP/BTN open", "AA,KK,\nQQ");
  CHECK(f.has_value());
  CHECK(save_range_file(root, "zeta", "22+").has_value());
  CHECK(save_range_file(root, "../escape", "AA").has_value());  // ".." is dropped: stays inside Ranges
  CHECK(!fs::exists(root / "escape.txt"));
  const auto tree = list_ranges(root);
  CHECK(!tree.empty() && tree[0].folder && tree[0].title == "SRP");
  if (!tree.empty()) CHECK(tree[0].children.size() == 1 && tree[0].children[0].title == "BTN open");
  if (f) CHECK(load_range_file(*f) == std::optional<std::string>("AA,KK,QQ"));
  // Templates: built-in examples plus the user's Trees.
  const auto builtin = list_templates(test::source_path("schemas/examples"), {});
  CHECK(builtin.size() >= 3);
  CHECK(builtin[0].builtin);
  DocumentModel doc(default_spot_document());
  CHECK(doc.save_as(root / "Trees/Mine.ispot").ok());
  const auto all = list_templates(test::source_path("schemas/examples"), root);
  CHECK_EQ(all.size(), builtin.size() + 1);
  CHECK(!all.back().builtin && all.back().id == "Mine");
  CHECK(proposed_spot_path(root, "Mine") == root / "Trees/Mine-2.ispot");
  CHECK(proposed_solution_path(root, "A/B") .parent_path() == root / "Solutions");

  // Favorites (D36): keyed by solution id + path; persisted.
  Favorites favs(root / "favorites.json");
  CHECK(favs.load());
  CHECK(!favs.add({"", "f.isol", "X", "", "t", 0}));
  CHECK(favs.add({"sol-1", "f.isol", "X/B18", "mode=ev", "QsJh2h  X/B18", 0}));
  CHECK(favs.add({"sol-1", "f.isol", "-", "", "root", 0}));
  CHECK(favs.add({"sol-1", "f.isol", "X/B18", "", "renamed", 0}));  // same key: replaced
  CHECK_EQ(favs.items().size(), size_t(2));
  CHECK(favs.contains("sol-1", "X/B18"));
  CHECK(favs.items()[0].title == "renamed" && favs.items()[0].created > 0);
  CHECK(favs.save());
  Favorites again(root / "favorites.json");
  CHECK(again.load());
  CHECK(again.items() == favs.items());
  CHECK(again.remove("sol-1", "-"));
  CHECK_EQ(again.for_solution("sol-1").size(), size_t(1));
}
