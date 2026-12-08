// C3' Workspace over the stub engine: Build / Go / browse, the close guard and the rebuild question (D25,
// U1-5), Save Solution on its helper thread, Stop and Save, browse mode from the saved .isol, text-input
// key rules (U1-4), settings pushes (U1-8), spot edits and undo, every catalog command answered.
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include "app/commands.hpp"
#include "app/file_io.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;
using K = Outcome::Kind;

namespace {

SpotDocument stub_doc(uint32_t iterations) {
  SpotDocument d = default_spot_document();
  d.engine.reset();  // the env's engine (the stub)
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  d.targets = t;
  return d;
}

struct Harness {
  ManualPoster ui;
  std::vector<fs::path> used;
  WorkspaceEnv env(const fs::path& root) {
    WorkspaceEnv e;
    e.engine_id = "hu_postflop_stub";
    e.post_to_ui = ui.poster();
    e.library_root = root;
    e.on_file_used = [this](const fs::path& p) { used.push_back(p); };
    return e;
  }
};

// Ticks until `pred` holds (draining the UI queue), collecting the last tick.
bool run_until(Workspace& w, ManualPoster& ui, double seconds, const std::function<bool(const Workspace::Tick&)>& pred) {
  return test::wait_until(seconds, [&] {
    ui.drain();
    const auto t = w.tick();
    ui.drain();
    return pred(t);
  });
}

bool solve(Workspace& w, ManualPoster& ui) {
  if (!w.perform("tree.build").ok()) return false;
  if (!run_until(w, ui, 10, [&](const auto&) { return w.job().state() == api::JobState::kReady; })) return false;
  if (!w.perform("solver.go").ok()) return false;
  return run_until(w, ui, 20, [&](const auto&) {
    return w.job().state() == api::JobState::kFinished && w.browser().snapshot() && !w.browser().loading();
  });
}

}  // namespace

TEST(app_workspace_build_go_browse) {
  test::TempDir tmp("ws1");
  Harness h;
  SpotDocument d = stub_doc(30);
  d.view = "tab=browser&mode=ev&grid=actor&units=chips";  // a spot saved on the Browser tab
  Workspace w(h.env(tmp / "lib"), Settings{}, d);
  CHECK(w.tab() == Tab::kTree);  // a spot opens on Tree building (gui.md §2.14); the rest of the view stays
  CHECK(w.browser().view().mode == ViewMode::kEv);
  CHECK(!w.can("solver.go"));
  CHECK(w.can("tree.build"));
  CHECK(!w.can("nav.root"));  // nothing to browse yet
  CHECK(solve(w, h.ui));
  CHECK(w.browser().source() != nullptr);
  CHECK(!w.can("solver.go") || w.job().can(JobCommand::kGo));  // Go resumes only when the engine allows
  CHECK(w.can("file.save_solution"));
  CHECK(w.job().has_unsaved_solve());

  // Browser: units cycle, the node field, actions by key in display order, the line and the node panel.
  CHECK(w.perform("view.tab.browser").ok());
  CHECK(w.is_on("view.tab.browser") && !w.is_on("view.tab.tree"));
  CHECK(w.is_on("view.units.chips"));
  CHECK(w.perform("view.units").ok());
  CHECK(w.is_on("view.units.pct"));
  CHECK(w.perform("view.units.bb").ok());
  CHECK(w.is_on("view.units.bb"));
  // L2 / UIHIDE: the data buttons pick the seat; View ▸ Grid Player and ⌥⌘G are gated on Feature::kDoubleGrid until U8.
  CHECK(!w.can("view.grid.ip") && !w.can("view.grid_player") && !w.perform("view.grid.ip").ok());
  {
    ScopedFeatureOverride ov(Feature::kDoubleGrid, true);
    CHECK(w.can("view.grid.ip") && w.can("view.grid_player"));
  }
  CHECK(!w.can("view.grid.ip") && !w.can("view.grid_player"));
  CHECK(w.perform("view.data:range:1").ok());
  CHECK(w.is_on("view.data:range:1") && w.is_on("view.mode.range") && !w.is_on("view.data:range:0"));
  // Strategy (menu or button) brings the grid back to the actor; both agree on what is checked.
  CHECK(w.perform("view.mode.strategy").ok());
  CHECK(w.browser().view().grid.kind == GridSelection::Kind::kActor);
  CHECK(w.is_on("view.mode.strategy") && w.is_on("view.data:strategy"));
  CHECK(w.perform("view.data:range:1").ok());
  CHECK(w.perform("view.mode.ev").ok() && w.is_on("view.mode.ev") && w.is_on("view.data:ev:1"));
  CHECK(w.browser().go_to_input("r:0:c"));
  CHECK(run_until(w, h.ui, 10, [&](const auto&) { return !w.browser().loading(); }));
  CHECK(w.browser().path() == "X");
  CHECK(!w.browser().go_to_input("nonsense"));
  CHECK(!w.browser().error().ok());
  CHECK(w.take_action_key(1).ok());
  CHECK(run_until(w, h.ui, 10, [&](const auto&) { return !w.browser().loading(); }));
  CHECK_EQ(path_depth(w.browser().path()), 2);
  const auto boxes = w.browser().line_boxes();
  CHECK_EQ(boxes.size(), size_t(3));
  if (boxes.size() == 3) {
    CHECK(boxes[0].kind == LineBox::Kind::kDecision && !boxes[0].items.empty());
    bool taken = false;
    for (const auto& it : boxes[0].items) taken |= it.taken;
    CHECK(taken);
    CHECK(boxes[2].current);
  }
  const NodePanel p = w.browser().node_panel(NodeIdForm::kPio);
  CHECK(p.node_id.rfind("r:0:c", 0) == 0);
  CHECK(!p.board.empty() && !p.pot.empty());
  CHECK(p.values_note != "not solved");
  CHECK(w.browser().node_id(NodeIdForm::kCanonical) == w.browser().path());
  CHECK(w.perform("nav.back").ok());
  CHECK(w.perform("nav.root").ok());
  CHECK(run_until(w, h.ui, 10, [&](const auto&) { return !w.browser().loading(); }));
  CHECK(w.browser().path() == "-");
  CHECK(!w.can("nav.up"));

  // U1-4: a focused text field owns the bare keys.
  w.set_text_input_active(true);
  CHECK(!w.can("nav.action"));
  CHECK(w.take_action_key(1).kind == K::kDisabled);
  CHECK(w.can("nav.root"));  // ⌥⌘↑ is not a bare key
  w.set_text_input_active(false);
  // Settings ▸ Shortcuts: number keys 1-9 can be turned off.
  Settings no_keys;
  no_keys.shortcuts.number_keys_take_actions = false;
  w.apply_settings(no_keys);
  CHECK(!w.can("nav.action"));
  CHECK(w.take_action_key(1).kind == K::kDisabled);
  w.apply_settings(Settings{});
  CHECK(w.can("nav.action"));

  // L2: Solver ▸ Show Log is a plain command that brings up the Tree tab (the log's home); the data buttons
  // need a node with that seat.
  w.set_tab(Tab::kBrowser);
  CHECK(w.can("solver.show_log") && !w.is_on("solver.show_log"));
  CHECK(w.perform("solver.show_log").ok() && w.tab() == Tab::kTree);
  CHECK(!w.can("view.data:ev:9") && !w.perform("view.data:ev:9").ok());
  // The data buttons are window commands (not catalog entries): disabled here, never "unhandled".
  CHECK(w.perform("view.data:ev:9").kind == K::kDisabled && w.perform("view.data:strategy").kind != K::kUnhandled);
  // Panels and zoom.
  CHECK(w.is_on("view.panel.node"));
  CHECK(w.perform("view.panel.node").ok() && !w.is_on("view.panel.node"));
  for (int i = 0; i < 5; ++i) w.perform("view.zoom_in");
  CHECK_EQ(w.zoom(), 3);
  CHECK(!w.can("view.zoom_in"));

  // UI state goes into the document (not an edit).
  w.remember_ui_state();
  CHECK(w.document().doc().last_path == "-");
  CHECK(w.document().doc().view.find("units=bb") != std::string::npos);
  CHECK(!w.document().edited());
  CHECK(w.favorite_title().find("-") != std::string::npos);
}

TEST(app_workspace_close_guard_and_save_solution) {
  test::TempDir tmp("ws2");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, stub_doc(20));
  CHECK(!w.close_prompt());  // nothing to lose yet
  CHECK(solve(w, h.ui));

  // Close with an unsaved solve: Save… asks for a file, saves on the helper thread, then closes.
  Outcome o = w.perform("file.close");
  CHECK(o.kind == K::kPrompt);
  CHECK(o.prompt.kind == Prompt::Kind::kCloseUnsaved);
  CHECK(o.prompt.buttons.front() == Answer::kSave);
  CHECK(w.has_pending());
  o = w.answer(Answer::kSave);
  CHECK(o.kind == K::kNeedsPath);
  CHECK(o.save_kind == SaveKind::kSolution);
  CHECK(o.proposed.parent_path() == tmp / "lib/Solutions");
  const fs::path file = tmp / "out/QsJh2h.isol";
  fs::create_directories(file.parent_path());
  o = w.save_to(file);
  CHECK(o.ok());
  bool closed = false;
  CHECK(run_until(w, h.ui, 10, [&](const Workspace::Tick& t) {
    closed |= t.close;
    return closed;
  }));
  CHECK(fs::exists(file));
  CHECK(w.job().solution_saved());
  CHECK(!w.job().has_unsaved_solve());
  CHECK_EQ(w.document().doc().solutions.size(), size_t(1));
  CHECK(!w.document().doc().solutions.empty() && !w.document().doc().solutions[0].solution_id.empty());
  CHECK(!h.used.empty() && h.used.back() == file);
  CHECK(w.status_message().empty() || w.status_message().rfind("Saved", 0) == 0);
}

TEST(app_workspace_save_in_progress) {
  test::TempDir tmp("ws6");
  Harness h;
  fs::create_directories(tmp / "out");

  // Discard while a save runs: the window closes at once (the save thread keeps its own job reference).
  {
    Workspace w(h.env(tmp / "lib"), Settings{}, stub_doc(20));
    CHECK(solve(w, h.ui));
    CHECK(w.perform("file.save_solution").kind == K::kNeedsPath);
    CHECK(w.save_to(tmp / "out/discard.isol").ok());
    CHECK(w.job().saving());  // until the next tick collects it
    Outcome o = w.perform("file.close");
    CHECK(o.kind == K::kPrompt && o.prompt.kind == Prompt::Kind::kCloseUnsaved);
    CHECK(o.prompt.title.find("still saving") != std::string::npos);
    CHECK(w.answer(Answer::kDiscard).kind == K::kClose);
    CHECK(!w.job().saving());
  }
  // The detached save ends on its own (Job::close() answers it kStale, or the stub writes it in
  // milliseconds), long before the solve below is done and the temp dir goes.

  Workspace w(h.env(tmp / "lib"), Settings{}, stub_doc(20));
  CHECK(solve(w, h.ui));
  CHECK(w.perform("file.save_solution").kind == K::kNeedsPath);
  const fs::path file = tmp / "out/a.isol";
  CHECK(w.save_to(file).ok());
  CHECK(w.job().saving());
  // Go, Build and Reset wait for the save, so the solve it records is the one the file holds.
  CHECK(!w.can("solver.go"));
  CHECK(!w.can("tree.build"));
  CHECK(!w.can("solver.reset"));
  CHECK(w.perform("solver.go").kind == K::kDisabled);
  CHECK(w.job().go({}).code == api::Code::kBusy);
  CHECK(w.job().build("{}", {}).code == api::Code::kBusy);
  // Close during the save: Save… waits for it, then the window closes without another question.
  Outcome o = w.perform("file.close");
  CHECK(o.kind == K::kPrompt);
  CHECK(w.answer(Answer::kSave).ok());
  bool closed = false;
  CHECK(run_until(w, h.ui, 10, [&](const Workspace::Tick& t) {
    closed |= t.close;
    return closed;
  }));
  CHECK(fs::exists(file));
  CHECK(w.job().solution_saved());
}

TEST(app_workspace_save_then_go_is_unsaved) {
  test::TempDir tmp("ws7");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, stub_doc(20));
  CHECK(solve(w, h.ui));
  CHECK(w.perform("file.save_solution").kind == K::kNeedsPath);
  CHECK(w.save_to(tmp / "a.isol").ok());
  CHECK(run_until(w, h.ui, 10, [&](const auto&) { return !w.job().saving(); }));
  CHECK(w.job().solution_saved());
  CHECK(!w.close_prompt());
  // More iterations after the save: the newer solve is unsaved again and Close asks.
  CHECK(w.can("solver.go"));
  api::Targets more;
  more.target_metric = 0;
  more.max_iterations = 40;
  CHECK(w.job().go(more).ok());
  CHECK(!w.job().solution_saved());
  CHECK(run_until(w, h.ui, 20, [&](const auto&) { return w.job().state() == api::JobState::kFinished; }));
  CHECK(w.close_prompt().has_value());
}

TEST(app_workspace_rebuild_question) {
  test::TempDir tmp("ws3");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, stub_doc(20));
  CHECK(solve(w, h.ui));
  Outcome o = w.perform("tree.build");
  CHECK(o.kind == K::kPrompt);
  CHECK(o.prompt.kind == Prompt::Kind::kRebuildUnsaved);
  CHECK(o.prompt.discard_title == "Discard and Rebuild");
  CHECK(w.answer(Answer::kCancel).ok());
  CHECK(!w.has_pending());
  CHECK(w.job().state() == api::JobState::kFinished);  // nothing happened
  o = w.perform("solver.reset");
  CHECK(o.kind == K::kPrompt && o.prompt.discard_title == "Discard and Reset");
  o = w.answer(Answer::kDiscard);
  CHECK(o.ok());
  CHECK(run_until(w, h.ui, 10, [&](const auto&) { return w.job().state() == api::JobState::kReady; }));
  CHECK(!w.job().has_unsaved_solve());
  CHECK(!w.close_prompt());
}

TEST(app_workspace_stop_and_save_then_browse) {
  test::TempDir tmp("ws4");
  Harness h;
  const fs::path file = tmp / "run.isol";
  {
    Workspace w(h.env(tmp / "lib"), Settings{}, stub_doc(100000000));
    CHECK(w.perform("tree.build").ok());
    CHECK(run_until(w, h.ui, 10, [&](const auto&) { return w.job().state() == api::JobState::kReady; }));
    CHECK(w.perform("solver.go").ok());
    CHECK(run_until(w, h.ui, 10, [&](const auto&) { return w.job().state() == api::JobState::kRunning; }));
    Outcome o = w.perform("file.close");
    CHECK(o.kind == K::kPrompt);
    CHECK(o.prompt.kind == Prompt::Kind::kCloseRunning);
    CHECK(o.prompt.buttons.front() == Answer::kStopAndSave);
    o = w.answer(Answer::kStopAndSave);
    CHECK(o.kind == K::kNeedsPath);
    CHECK(w.save_to(file).ok());
    bool closed = false;
    CHECK(run_until(w, h.ui, 20, [&](const Workspace::Tick& t) {
      closed |= t.close;
      return closed;
    }));
    CHECK(fs::exists(file));
  }

  // Browse mode: the .isol opens on the helper thread; no Build / Go; Edit Spot as New keeps the spot.
  Workspace b(h.env(tmp / "lib"), Settings{}, {});
  CHECK(b.open_solution(file).ok());
  CHECK(b.browse_mode());
  bool changed = false;
  CHECK(run_until(b, h.ui, 10, [&](const Workspace::Tick& t) {
    changed |= t.loader_changed;
    return b.loader().phase() == SolutionLoader::Phase::kOpen && b.browser().snapshot() && !b.browser().loading();
  }));
  CHECK(changed);
  CHECK(b.tab() == Tab::kBrowser);
  CHECK(!b.can("tree.build") && !b.can("solver.go") && !b.can("file.save_solution"));
  CHECK(b.can("nav.root"));
  CHECK(!b.solution_id().empty());
  CHECK(b.window_title() == "run.isol");
  CHECK(!b.spot_as_new().spot_json.empty());
  CHECK(!b.close_prompt());
  CHECK(b.perform("file.close").kind == K::kClose);

  // Closing a window while its .isol is still opening never waits for the open: the loader abandons the
  // helper thread, which releases what it opened. Many times, at every phase, under ASan in Debug runs.
  for (int i = 0; i < 20; ++i) {
    SolutionLoader l;
    CHECK(l.start(file).ok());
    for (int k = 0; k < i % 4; ++k) l.poll();
  }

  // A file that is not a solution fails with a message.
  Workspace bad(h.env(tmp / "lib"), Settings{}, {});
  fs::create_directories(tmp / "x");
  CHECK(write_file_atomic(tmp / "x/bad.isol", "not a solution"));
  CHECK(bad.open_solution(tmp / "x/bad.isol").ok());
  CHECK(run_until(bad, h.ui, 10, [&](const auto&) { return bad.loader().phase() == SolutionLoader::Phase::kFailed; }));
  CHECK(bad.status_message().rfind("Cannot open", 0) == 0);
}

TEST(app_workspace_edits_settings_and_catalog) {
  test::TempDir tmp("ws5");
  Harness h;
  Settings s;
  s.files.autosave_solution = true;  // D25 makes it opt-in
  Workspace w(h.env(tmp / "lib"), s, stub_doc(10));
  CHECK(solve(w, h.ui));
  // The finished solve was saved into Library/Solutions.
  CHECK(run_until(w, h.ui, 10, [&](const auto&) { return w.job().solution_saved(); }));
  CHECK(!w.job().has_unsaved_solve());
  CHECK(fs::exists(tmp / "lib/Solutions"));
  CHECK(!fs::is_empty(tmp / "lib/Solutions"));

  // Edits: the backend is a document edit (undoable) that makes the tree stale.
  CHECK(w.is_on("solver.backend.hybrid"));
  CHECK(w.perform("solver.backend.cpu").ok());
  CHECK(w.is_on("solver.backend.cpu"));
  CHECK(w.document().edited());
  CHECK(w.job().stale());
  CHECK(!w.can("solver.go"));
  CHECK(w.can("edit.undo"));
  CHECK(w.perform("edit.undo").ok());
  CHECK(w.is_on("solver.backend.hybrid"));
  CHECK(!w.document().edited());
  CHECK(w.edit_spot("Edit Ranges", R"({"schema":"gs.spot/2","start":{"board":"AsKd7c"}})"));
  CHECK(w.document().undo_stack().undo_title() == "Undo Edit Ranges");
  CHECK(w.window_title().find("Edited") != std::string::npos);
  // Close with edits only: asks to save the spot.
  const auto q = w.close_prompt();
  CHECK(q && q->kind == Prompt::Kind::kCloseUnsaved && q->discard_title == "Don't Save");

  // Performance follows the job.
  CHECK(w.is_on("solver.perf.balanced"));
  CHECK(w.perform("solver.perf.background").ok());
  CHECK(w.is_on("solver.perf.background"));
  CHECK(w.job().solver_thread_class() == api::ThreadClass::kUtility);

  // U1-8: settings apply only when presentation values differ.
  CHECK(!w.apply_settings(s));
  Settings t = s;
  t.appearance.palette = PalettePreset::kColourBlind;
  CHECK(w.apply_settings(t));
  CHECK(!w.apply_settings(t));
  t.appearance.four_colour_deck = !t.appearance.four_colour_deck;
  CHECK(w.apply_settings(t));
  t.solver.max_iterations = 5;  // not a presentation value
  CHECK(!w.apply_settings(t));

  // Every catalog command is answered: window commands are performed, enabled or not; the rest are the app's.
  for (const auto& c : commands()) {
    if (c.id == "file.close") continue;
    const bool window = is_window_command(c.id);
    if (!window) {
      CHECK(w.perform(c.id).kind == K::kUnhandled);
      continue;
    }
    if (c.bare_key && c.id != "nav.action") continue;  // ⌫ etc. need a browser target; covered above
    const Outcome o = w.perform(c.id);
    if (o.kind == K::kPrompt || o.kind == K::kNeedsPath) w.cancel_pending();
    if (o.kind == K::kUnhandled) gs::test::report(__FILE__, __LINE__, "unhandled window command " + std::string(c.id));
    CHECK(o.kind != K::kUnhandled);
  }
  CHECK(w.perform("nope").kind == K::kUnhandled);
  CHECK(answer_title(Answer::kStopAndSave) == "Stop and Save…");
}

// Integration (gui_s1_integration.md): File ▸ Save on a bare gs.spot/2 .json asks for an .ispot (the .json
// keeps its schema), the launch overrides reach Build and Go, and the panels encode and decode.
TEST(app_workspace_json_save_overrides_panels) {
  test::TempDir tmp("ws_json");
  Harness h;
  SpotDocument d = default_spot_document();
  d.engine = SpotDocument::Engine{};  // names hu_postflop: the override must win
  const fs::path json_file = tmp / "bare.json";
  CHECK(write_file_atomic(json_file, d.spot_json + "\n"));
  WorkspaceEnv env = h.env(tmp / "lib");
  int adjusted = 0;
  env.force_engine_id = true;
  env.adjust_options = [&](api::EngineOptions& o) {
    ++adjusted;
    o.threads = 1;
  };
  env.adjust_targets = [](api::Targets& t) {
    t.target_metric = 0;
    t.max_iterations = 7;
  };
  Workspace w(env, Settings{}, d, json_file);
  CHECK(w.job().engine_id() == "hu_postflop_stub");
  CHECK_EQ(w.go_targets().max_iterations, 7u);
  CHECK(solve(w, h.ui));
  CHECK(adjusted > 0);
  CHECK_EQ(w.job().progress().iteration, 7u);

  const Outcome o = w.perform("file.save");
  CHECK(o.kind == K::kNeedsPath && o.save_kind == SaveKind::kSpot);
  CHECK(o.proposed == tmp / "bare.ispot");
  CHECK(w.save_to(tmp / "bare.ispot").ok());
  const auto text = read_file(json_file);
  CHECK(text && text->find("gs.spotdoc/2") == std::string::npos);  // the .json is untouched
  CHECK(w.document().file() == tmp / "bare.ispot");
  CHECK(w.perform("file.save").ok());  // an .ispot saves in place

  Workspace::Panels p;
  CHECK(p.log && p.node && p.combo && p.dock);
  p.log = false;
  p.combo = false;
  CHECK(Workspace::encode_panels(p) == "node,dock");
  CHECK(Workspace::decode_panels("node,dock") == p);
  CHECK(Workspace::decode_panels("") == Workspace::Panels{});
  CHECK(Workspace::decode_panels(Workspace::encode_panels(Workspace::Panels{false, false, false, false})) ==
        (Workspace::Panels{false, false, false, false}));
}

// S3c: the live grid feed while solving: at most one re-query per tick (the window's 100 ms poll), none while
// the previous one is in flight, none on Tab 1 once a snapshot exists; switching to Browser and stopping
// refresh at once.
TEST(app_workspace_live_refresh_pacing_and_tabs) {
  test::TempDir tmp("ws_live");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, stub_doc(100000000));
  CHECK(w.tab() == Tab::kTree);
  CHECK(w.perform("tree.build").ok());
  CHECK(run_until(w, h.ui, 10, [&](const auto&) {
    return w.job().state() == api::JobState::kReady && w.browser().snapshot() && !w.browser().loading();
  }));
  CHECK(w.perform("solver.go").ok());
  CHECK(run_until(w, h.ui, 10, [&](const auto&) {
    return w.job().state() == api::JobState::kRunning && w.job().progress().iteration > 0 && !w.browser().loading();
  }));

  // Tab 1 (Tree) with a snapshot: the iterations move, no query is sent.
  const uint64_t q_tree = w.browser().queries_sent();
  const uint32_t it_tree = w.job().progress().iteration;
  CHECK(run_until(w, h.ui, 10, [&](const auto&) { return w.job().progress().iteration > it_tree + 2; }));
  CHECK_EQ(w.browser().queries_sent(), q_tree);

  // Switching to Browser re-queries at once (the iteration moved while on Tree).
  w.set_tab(Tab::kBrowser);
  CHECK_EQ(w.browser().queries_sent(), q_tree + 1);
  CHECK(w.browser().loading());

  // While that query is in flight, ticks send nothing more even though the iteration moves.
  const uint32_t it_flight = w.job().progress().iteration;
  CHECK(test::wait_until(10, [&] {
    w.tick();
    return w.job().progress().iteration > it_flight;
  }));
  CHECK_EQ(w.browser().queries_sent(), q_tree + 1);
  h.ui.drain();  // the answer lands
  CHECK(test::wait_until(10, [&] {
    h.ui.drain();
    return !w.browser().loading();
  }));

  // On Browser: one query per tick once the iteration moved and the previous answer landed.
  for (int i = 0; i < 3; ++i) {
    const uint32_t it = w.job().progress().iteration;
    CHECK(test::wait_until(10, [&] {
      w.job().poll();
      return w.job().progress().iteration > it;
    }));
    const uint64_t q = w.browser().queries_sent();
    w.tick();
    CHECK_EQ(w.browser().queries_sent(), q + 1);
    w.tick();  // in flight: nothing more
    CHECK_EQ(w.browser().queries_sent(), q + 1);
    CHECK(test::wait_until(10, [&] {
      h.ui.drain();
      return !w.browser().loading();
    }));
  }

  // Stopping on Tab 1 refreshes once stopped (the solve's final strategies).
  w.set_tab(Tab::kTree);
  const uint64_t q_stop = w.browser().queries_sent();
  CHECK(w.perform("solver.stop").ok());
  CHECK(run_until(w, h.ui, 10, [&](const auto&) {
    return w.job().state() == api::JobState::kStopped && w.browser().queries_sent() > q_stop &&
           !w.browser().loading();
  }));
}
