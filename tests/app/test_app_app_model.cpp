// C3' AppModel: windows over the stub engine, open / find / close, recents, quit review (U1-5), settings
// pushed to every window (U1-8), session restore, crash recovery, favorites.
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

#include "app/app_model.hpp"
#include "app/file_io.hpp"
#include "app/preflop.hpp"
#include "fixtures.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;

namespace {
AppPaths paths_in(const test::TempDir& tmp) {
  AppPaths p = AppPaths::under(tmp / "config");
  p.templates_dir = test::source_path("schemas/examples");
  return p;
}
Settings with_library(const test::TempDir& tmp) {
  Settings s;
  s.files.library_root = (tmp / "lib").string();
  return s;
}
bool tick_until(Workspace& w, ManualPoster& ui, double seconds, const std::function<bool()>& pred) {
  return test::wait_until(seconds, [&] {
    ui.drain();
    w.tick();
    ui.drain();
    return pred();
  });
}
}  // namespace

TEST(app_model_windows_settings_and_state) {
  test::TempDir tmp("appmodel");
  ManualPoster ui;
  // A settings file pointing at a scratch library.
  CHECK(save_settings(with_library(tmp), tmp / "config/settings.json"));
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop_stub");
  app.load();
  CHECK(app.load_errors().empty());
  CHECK(fs::is_directory(tmp / "lib/Ranges"));

  // New from a template; save it; reopening the file finds the same window.
  const auto templates = list_templates(app.paths().templates_dir, app.library_root());
  CHECK(!templates.empty());
  Workspace* a = app.new_from_template(templates.front().path);
  CHECK(a != nullptr);
  if (!a) return;
  CHECK(a->document().untitled());
  const fs::path file = tmp / "lib/Trees/A.ispot";
  CHECK(a->document().save_as(file).ok());
  CHECK(app.find(file) == a);
  CHECK(app.open(file) == a);
  Workspace* b = app.new_window();
  CHECK_EQ(app.windows().size(), size_t(2));

  // U1-8: a presentation change reaches both windows, a solver change none.
  int applied = 0;
  app.on_settings_applied = [&](Workspace&) { ++applied; };
  Settings s = app.settings().current();
  s.appearance.band_order = BandOrder::kEngine;
  app.update_settings(s);
  CHECK_EQ(applied, 2);
  s.solver.max_iterations = 7;
  app.update_settings(s);
  CHECK_EQ(applied, 2);
  CHECK(load_settings(tmp / "config/settings.json").solver.max_iterations == 7);  // persisted

  // Quit review: only windows that would ask (an edited document here).
  CHECK(app.quit_review().empty());
  b->edit_spot("Edit", R"({"schema":"gs.spot/2","start":{"board":"AsKd7c"}})");
  const auto review = app.quit_review();
  CHECK(review.size() == 1 && review[0] == b);

  // Session state: open documents and the last node / view / panels per file.
  a->browser().set_units(Units::kBigBlinds);
  Workspace::Panels panels;
  panels.log = false;
  a->set_panels(panels);
  int recent_changes = 0;
  app.on_recent_changed = [&] { ++recent_changes; };
  CHECK(app.open(file) == a);  // a file use: Open Recent changed
  CHECK_EQ(recent_changes, 1);
  CHECK(app.save_state());
  AppModel again(paths_in(tmp), ui.poster(), "hu_postflop_stub");
  again.load();
  const auto reopen = again.documents_to_reopen();
  CHECK(reopen.size() == 1 && fs::equivalent(reopen[0], file));
  const auto st = again.ui_state().document(reopen.empty() ? file : reopen[0]);
  CHECK(st && st->view.find("units=bb") != std::string::npos);
  CHECK(!again.recent().items().empty());
  // Reopening the document brings its window back as it was left (the document itself has no ui block).
  Workspace* r = again.open(file);
  CHECK(r != nullptr);
  if (r && st) {
    CHECK(r->browser().view().units == Units::kBigBlinds);
    CHECK(r->panels() == panels);
    CHECK(r->document().doc().last_path == st->last_path);
    CHECK(r->document().doc().view == st->view);
    CHECK(!r->document().edited());
  }

  // Errors: a missing file and a non-spot file.
  api::Status err;
  CHECK(app.open(tmp / "missing.ispot", &err) == nullptr);
  CHECK(!err.ok());
  app.close_window(b);
  CHECK_EQ(app.windows().size(), size_t(1));
  app.close_window(a);
  CHECK(app.windows().empty());
}

TEST(app_model_library_root_change) {
  test::TempDir tmp("appmodel3");
  ManualPoster ui;
  Settings s;
  s.files.library_root = (tmp / "libA").string();
  CHECK(save_settings(s, tmp / "config/settings.json"));
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop_stub");
  app.load();
  Workspace* w = app.new_window();
  Outcome o = w->perform("file.save_as");
  CHECK(o.kind == Outcome::Kind::kNeedsPath && o.proposed.parent_path() == tmp / "libA/Trees");
  w->cancel_pending();
  CHECK(app.favorites().file() == tmp / "libA/favorites.json");

  // Settings ▸ Files ▸ library root (U1-8): the new library is created, favorites and windows follow it.
  s.files.library_root = (tmp / "libB").string();
  app.update_settings(s);
  CHECK(fs::is_directory(tmp / "libB/Ranges"));
  CHECK(app.favorites().file() == tmp / "libB/favorites.json");
  o = w->perform("file.save_as");
  CHECK(o.kind == Outcome::Kind::kNeedsPath && o.proposed.parent_path() == tmp / "libB/Trees");
  w->cancel_pending();
  CHECK(app.new_window()->perform("file.save_as").proposed.parent_path() == tmp / "libB/Trees");
}

TEST(app_model_recovery_and_favorites) {
  test::TempDir tmp("appmodel2");
  ManualPoster ui;
  CHECK(save_settings(with_library(tmp), tmp / "config/settings.json"));
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop_stub");
  app.load();

  // An edited document leaves a recovery copy when the app does not close it (a crash).
  {
    DocumentModel d(default_spot_document());
    CHECK(d.save_as(tmp / "lib/Trees/R.ispot").ok());
    CHECK(d.update("Rename", [](SpotDocument& x) { x.name = "Recovered name"; }));
    CHECK(d.autosave(app.paths().recovery_dir).ok());
  }
  const auto rec = app.recoveries();
  CHECK_EQ(rec.size(), size_t(1));
  if (rec.size() == 1) {
    Workspace* w = app.restore_recovery(rec[0]);
    CHECK(w != nullptr);
    if (w) {
      CHECK(w->document().doc().name == "Recovered name");
      CHECK(w->document().edited());  // Save writes it back to R.ispot
      CHECK(w->document().file().filename() == "R.ispot");
    }
    CHECK(app.recoveries().empty());
  }
  // MC0b: a copy left by an older version (gs.spotdoc/1) fails once with the older-version message and goes,
  // so the next launch does not offer it again.
  {
    std::ofstream(app.paths().recovery_dir / "old.ispot") << R"({"schema":"gs.spotdoc/1","spot":{}})";
    const auto old = app.recoveries();
    CHECK_EQ(old.size(), size_t(1));
    if (old.size() == 1) {
      api::Status st;
      CHECK(app.restore_recovery(old[0], &st) == nullptr);
      CHECK(st.code == api::Code::kFormat && st.message.find("older version") != std::string::npos);
      CHECK(app.recoveries().empty());
      CHECK(!fs::exists(app.paths().recovery_dir / "old.ispot"));
    }
  }

  // Favorites need a solution id: solve, save, then favorite the current node.
  SpotDocument doc = default_spot_document();
  doc.engine.reset();
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 10;
  doc.targets = t;
  Workspace* w = app.new_window(doc);
  CHECK(!app.add_favorite(*w));
  CHECK(w->perform("tree.build").ok());
  CHECK(tick_until(*w, ui, 10, [&] { return w->job().state() == api::JobState::kReady; }));
  CHECK(w->perform("solver.go").ok());
  CHECK(tick_until(*w, ui, 20, [&] { return w->job().state() == api::JobState::kFinished; }));
  CHECK(w->perform("file.save_solution").kind == Outcome::Kind::kNeedsPath);
  CHECK(w->save_to(tmp / "lib/Solutions/F.isol").ok());
  CHECK(tick_until(*w, ui, 10, [&] { return w->job().solution_saved(); }));
  CHECK(app.add_favorite(*w));
  CHECK(app.is_favorite(*w));
  CHECK(fs::exists(tmp / "lib/favorites.json"));
  // The saved solution is in Open Recent; opening it gives a browse window.
  CHECK(!app.recent().items().empty() && app.recent().items()[0].kind == RecentKind::kSolution);
  Workspace* b = app.open(tmp / "lib/Solutions/F.isol");
  CHECK(b != nullptr && b != w && b->browse_mode());
  if (b) {
    CHECK(tick_until(*b, ui, 10, [&] { return b->loader().phase() == SolutionLoader::Phase::kOpen; }));
    CHECK(b->solution_id() == w->solution_id());
    CHECK(app.is_favorite(*b) == (b->browser().path() == w->browser().path()));
  }
  CHECK(app.open(tmp / "lib/Solutions/F.isol") == b);
}

// MC7b: a saved preflop solution opens as a preflop window. The window's kind (preflop or heads-up tabs, the
// seat count) is fixed when the UI creates it, right after AppModel::open returns, so the header must be read
// by then: no tick, no helper-thread probe in between. Real engines: pushfold_exact on the HU class table in
// tests/data/equity.
TEST(app_model_opens_a_saved_preflop_solution) {
  if (!engine_listed("pushfold_exact")) return;
  test::TempDir tmp("appmodel_pf");
  ManualPoster ui;
  CHECK(save_settings(with_library(tmp), tmp / "config/settings.json"));
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop");
  app.load();
  SpotDocument doc = preflop_document(find_preflop_preset("pf_2_10bb")->setup);
  CHECK(doc.engine && doc.engine->engine_id == "pushfold_exact");
  doc.engine->options_json = nlohmann::json{{"tables_dir", test::source_path("tests/data/equity")}}.dump();
  doc.targets->max_iterations = 32;
  doc.targets->max_seconds = 0;
  doc.targets->target_metric = 0;
  Workspace* w = app.new_window(doc);
  CHECK(w->preflop() && w->seat_count() == 2);
  CHECK(w->perform("tree.build").ok());
  CHECK(tick_until(*w, ui, 20, [&] { return w->job().state() == api::JobState::kReady; }));
  CHECK(w->perform("solver.go").ok());
  CHECK(tick_until(*w, ui, 60, [&] { return w->job().state() == api::JobState::kFinished; }));
  const fs::path file = tmp / "lib/Solutions/pf2.isol";
  CHECK(w->perform("file.save_solution").kind == Outcome::Kind::kNeedsPath);
  CHECK(w->save_to(file).ok());
  CHECK(tick_until(*w, ui, 20, [&] { return w->job().solution_saved(); }));
  app.close_window(w);

  api::Status err;
  Workspace* b = app.open(file, &err);
  CHECK(b != nullptr && err.ok());
  if (!b) return;
  // Before any tick: the spot comes from the header the open read.
  CHECK(b->browse_mode() && b->preflop() && b->seat_count() == 2);
  CHECK(b->loader().phase() != SolutionLoader::Phase::kProbing);
  CHECK(!b->active_spot_json().empty());
  CHECK(tick_until(*b, ui, 20, [&] { return b->loader().phase() == SolutionLoader::Phase::kOpen; }));
  CHECK(tick_until(*b, ui, 20, [&] { return b->browser().snapshot() && !b->browser().loading(); }));
  const auto* s = b->browser().snapshot();
  CHECK(s && s->node().seats.size() == 2);
  // The next decision browses like a solved window: the first action of the root, then the node after it.
  if (s && !s->node().header.actions.empty()) {
    b->browser().go_to(s->node().header.actions[0].token);
    CHECK(tick_until(*b, ui, 20, [&] { return b->browser().snapshot() && !b->browser().loading(); }));
    CHECK(b->browser().path() != "-");
  }

  // A file whose header cannot be read: the window still opens, on its failure panel, at once.
  const fs::path bad = tmp / "lib/Solutions/bad.isol";
  std::ofstream(bad) << "not a solution";
  Workspace* f = app.open(bad, &err);
  CHECK(f != nullptr && f->browse_mode());
  if (f) CHECK(f->loader().phase() == SolutionLoader::Phase::kFailed);
}
