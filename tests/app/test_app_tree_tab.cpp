// C3' S2 U3: TreeTabModel over a Workspace (stub engine): typing validates live and writes the document,
// one typing burst = one undo step, invalid drafts block Build and survive unrelated edits, Edit ▸ Undo
// reaches the fields, calculation fields, toggles, Load / Save range, templates, Paste Config, the board
// picker, the range sheet's OK, the estimate on edits, and Build / Go / Stop with the stale mark.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <regex>
#include <string>

#include "app/file_io.hpp"
#include "app/library.hpp"
#include "app/tree_tab_model.hpp"
#include "app/workspace.hpp"
#include "gpusolver/api/poker.hpp"
#include "fixtures.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

struct Rig {
  test::TempDir tmp{"tree"};
  ManualPoster ui;
  Workspace ws;
  TreeTabModel m;
  explicit Rig(uint32_t iterations = 50)
      : ws(env(), Settings{}, doc(iterations)), m(ws, Settings{}, ui.poster()) {}
  WorkspaceEnv env() {
    WorkspaceEnv e;
    e.engine_id = "hu_postflop_stub";
    e.post_to_ui = ui.poster();
    e.library_root = tmp / "lib";
    return e;
  }
  static SpotDocument doc(uint32_t iterations) {
    SpotDocument d = default_spot_document();
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = iterations;
    d.targets = t;
    return d;
  }
  json spot() const { return json::parse(ws.document().doc().spot_json); }
  bool run_until(double s, const std::function<bool()>& pred) {
    return test::wait_until(s, [&] {
      ui.drain();
      ws.tick();
      m.tick(std::chrono::steady_clock::now() + std::chrono::seconds(1));
      ui.drain();
      return pred();
    });
  }
};

}  // namespace

TEST(app_tree_tab_fields_follow_the_document) {
  Rig r;
  CHECK(r.m.field("board").text == "QsJh2h");
  CHECK(r.m.field("pot").text == "55");
  CHECK(r.m.field("range.oop").check.summary.find("combos") != std::string::npos);
  CHECK(r.m.can_build());
  CHECK(r.m.notes().empty());
  CHECK(r.m.spr_text() == "SPR 17.7");
  CHECK(r.m.field("calc.max_iter").text == "50");
  CHECK(!r.m.flag("ui.same_sizes"));  // L3: Pio has no "same for both"
}

TEST(app_tree_tab_typing_is_one_undo_step) {
  Rig r;
  UndoStack& u = r.ws.document().undo_stack();
  CHECK(!u.can_undo());
  CHECK(r.m.edit("pot", "6"));
  CHECK(r.m.edit("pot", "60"));
  CHECK(r.spot()["start"]["pot"] == 60);
  CHECK(r.ws.document().edited());
  // One step for the burst.
  CHECK(u.undo_title() == "Undo Edit Pot");
  CHECK(r.ws.perform("edit.undo").ok());
  CHECK(r.spot()["start"]["pot"] == 55);
  CHECK(!u.can_undo());
  CHECK(r.m.sync());
  CHECK(r.m.field("pot").text == "55");
  // A new burst after end_edit is a new step.
  CHECK(r.m.edit("pot", "70"));
  r.m.end_edit();
  CHECK(r.m.edit("pot", "80"));
  CHECK(r.ws.perform("edit.undo").ok());
  r.m.sync();
  CHECK(r.m.field("pot").text == "70");
  // The field shows what the user typed until it loses focus, then the document's form.
  CHECK(r.m.edit("board", "qs jh 3h"));
  CHECK(r.m.field("board").text == "qs jh 3h");
  CHECK(r.spot()["start"]["board"] == "QsJh3h");
  r.m.end_edit();
  CHECK(r.m.field("board").text == "QsJh3h");
}

TEST(app_tree_tab_invalid_text_blocks_build) {
  Rig r;
  const uint32_t rev0 = r.m.field("range.oop").rev;
  CHECK(!r.m.edit("range.oop", "AA,KQx"));
  const auto& f = r.m.field("range.oop");
  CHECK(f.check.state == FieldState::kError);
  CHECK(f.check.message.find("KQx") != std::string::npos);
  CHECK(f.text == "AA,KQx");
  CHECK(f.rev == rev0);  // the widget keeps the user's text
  CHECK(!r.m.can_build());
  CHECK(r.m.invalid_fields().size() == 1 && r.m.invalid_fields()[0] == "OOP Range");
  CHECK(r.spot()["seats"][0]["range"] != "AA,KQx");
  // An unrelated edit does not overwrite the draft.
  CHECK(r.m.edit("pot", "60"));
  CHECK(r.m.field("range.oop").text == "AA,KQx");
  CHECK(!r.m.can_build());
  // Fixing it commits.
  CHECK(r.m.edit("range.oop", "AA,KQs"));
  CHECK(r.m.can_build());
  CHECK(r.spot()["seats"][0]["range"] == "AA,KQs");
}

TEST(app_tree_tab_sizes_and_options) {
  Rig r;
  CHECK(r.m.edit("size.flop.oop.bet", "33, 75"));
  CHECK(r.spot()["tree"]["sizes"]["flop"][1]["bet"] == "33");  // each seat's box is its own (L3)
  CHECK(r.m.field("size.flop.ip.bet").text == "33");
  CHECK(r.m.edit("size.flop.ip.bet", "50"));
  CHECK(r.spot()["tree"]["sizes"]["flop"][0]["bet"] == "33, 75");
  CHECK(r.m.copy_sizes(0));
  CHECK(r.spot()["tree"]["sizes"]["flop"][1]["bet"] == "33, 75");
  CHECK(!r.m.edit("size.turn.oop.bet", "75, bogus"));
  CHECK(r.m.field("size.turn.oop.bet").check.state == FieldState::kError);
  CHECK(!r.m.edit("size.turn.oop.bet", "75"));  // back to the document's value: nothing to record
  CHECK(r.m.field("size.turn.oop.bet").check.ok());
  CHECK(r.m.set_flag("opt.dont_3bet", true));
  CHECK(r.spot()["tree"]["dont_3bet"] == true);
  CHECK(r.m.set_choice("opt.force_flop", "oop_bet"));
  CHECK(r.m.choice("opt.force_flop") == "oop_bet");
  CHECK(r.m.swap_ranges());
  CHECK(r.m.field("range.oop").text.starts_with("22+"));
  // Each action above is one undo step; undo all of them.
  int steps = 0;
  while (r.ws.document().undo_stack().can_undo() && steps < 50) {
    r.ws.perform("edit.undo");
    ++steps;
  }
  r.m.sync();
  CHECK(r.ws.document().doc().spot_json == Rig::doc(50).spot_json);
  CHECK(r.m.field("size.flop.oop.bet").text == "33");
}

TEST(app_tree_tab_calc_fields) {
  Rig r;
  CHECK(r.m.edit("calc.max_iter", "200"));
  CHECK(r.ws.go_targets().max_iterations == 200);
  CHECK(r.m.edit("calc.accuracy", "0.5"));
  CHECK_NEAR(r.ws.go_targets().target_metric, 0.5, 1e-12);
  CHECK(r.m.field("calc.accuracy").check.summary == "= 0.28 chips");
  CHECK(!r.m.edit("calc.threads", "-1"));
  CHECK(!r.m.can_build());
  CHECK(r.m.edit("calc.threads", "2"));
  CHECK(r.ws.document().doc().engine && r.ws.document().doc().engine->threads == 2);
  const bool iso = r.m.flag("calc.isomorphism");
  CHECK(r.m.set_flag("calc.isomorphism", !iso));
  CHECK(r.m.flag("calc.isomorphism") == !iso);
  CHECK(r.ws.build_options().engine_json.find("isomorphism") != std::string::npos);
}

TEST(app_tree_tab_ranges_folder_and_templates) {
  Rig r;
  const fs::path lib = r.tmp / "lib";
  std::string err;
  const auto saved = r.m.save_range(0, lib, "sub/BB test", &err);
  CHECK(saved && fs::exists(*saved));
  CHECK(r.m.proposed_range_name(0) == "BB QsJh2h");
  CHECK(save_range_file(lib, "x", "AA,KK"));
  bool found = false;
  for (const auto& e : list_ranges(lib))
    if (e.folder && e.title == "sub")
      for (const auto& c : e.children) found |= c.title == "BB test";
  CHECK(found);
  CHECK(r.m.load_range(1, lib / "Ranges" / "x.txt", &err));
  CHECK(r.spot()["seats"][1]["range"] == "AA,KK");
  CHECK(r.ws.document().undo_stack().undo_title() == "Undo Load Range");
  CHECK(r.m.active_seat() == 1);
  CHECK(save_range_file(lib, "bad", "AA,zz"));
  CHECK(!r.m.load_range(0, lib / "Ranges" / "bad.txt", &err));
  CHECK(!err.empty());
  r.m.edit("range.oop", r.m.field("range.oop").value);  // a valid text clears the error
  CHECK(r.m.can_build());
  // A built-in template keeps the board.
  r.m.end_edit();
  CHECK(r.m.edit("board", "Td9d4c"));
  r.m.end_edit();
  const auto list = setup_templates({});
  CHECK(r.m.apply_template(list[2], &err));
  CHECK(r.spot()["seats"][0]["id"] == "SB");
  CHECK(r.spot()["start"]["board"] == "Td9d4c");
  CHECK(r.m.field("range.oop").text.starts_with("QQ+"));
}

TEST(app_tree_tab_config_copy_paste) {
  Rig r;
  const std::string text = r.m.config_text();
  CHECK(json::parse(text)["schema"] == "gs.spot/2");
  CHECK(r.m.edit("pot", "60"));
  r.m.end_edit();
  std::string msg;
  CHECK(r.m.paste_config(text, &msg));
  CHECK(r.spot()["start"]["pot"] == 55);
  CHECK(r.ws.document().undo_stack().undo_title() == "Undo Paste Config");
  CHECK(!r.m.paste_config("{\"schema\":\"other\"}", &msg));
  CHECK(!msg.empty());
  // Pio's tree configuration text.
  const api::PioConfigText pio = api::export_pio_config(r.ws.document().doc().spot_json);
  CHECK(pio.status.ok());
  CHECK(r.m.edit("pot", "70"));
  r.m.end_edit();
  CHECK(r.m.paste_config(pio.text, &msg));
  CHECK(r.spot()["start"]["pot"] == 55);
  // A gs.spotdoc/2 document's spot.
  const std::string doc = R"({"schema":"gs.spotdoc/2","spot":)" + r.ws.document().doc().spot_json + "}";
  CHECK(r.m.edit("pot", "80"));
  r.m.end_edit();
  CHECK(r.m.paste_config(doc, &msg));
  CHECK(r.spot()["start"]["pot"] == 55);
}

TEST(app_tree_tab_board_picker_and_sheet) {
  Rig r;
  r.m.open_board_picker();
  CHECK(r.m.board_picker_open());
  CHECK(r.m.picked().size() == 3);
  r.m.type_board("");
  CHECK(r.m.picked().empty());
  for (int c : {*parse_card("Ad"), *parse_card("Kd"), *parse_card("7c"), *parse_card("2s")}) r.m.pick_card(c);
  CHECK(r.m.picked().size() == 4);
  r.m.pick_card(*parse_card("2s"));  // toggles off
  CHECK(r.m.picked().size() == 3);
  int selected = 0;
  for (const auto& c : r.m.picker_cards()) selected += c.state == PickerState::kCurrent ? 1 : 0;
  CHECK_EQ(selected, 3);
  CHECK(r.m.close_board_picker(true));
  CHECK(r.spot()["start"]["board"] == "AdKd7c");
  CHECK(r.m.field("board").text == "AdKd7c");
  // Too few cards: nothing changes.
  r.m.open_board_picker();
  r.m.type_board("Ad");
  CHECK(!r.m.close_board_picker(true));
  CHECK(r.spot()["start"]["board"] == "AdKd7c");
  // The sheet: its own undo; OK is one document step.
  CHECK(r.m.open_sheet(1));
  RangeSheet* s = r.m.sheet();
  CHECK(s && s->seat() == 1);
  CHECK(s->title() == "Range: IP (BTN)");
  CHECK(s->clear());
  CHECK(s->set_text("AA,KK").ok());
  s->end_text();
  CHECK(r.m.close_sheet(true));
  CHECK(!r.m.sheet());
  CHECK(r.spot()["seats"][1]["range"] == "KK+");
  CHECK(r.ws.document().undo_stack().undo_title() == "Undo Edit IP Range");
  CHECK(r.m.open_sheet(0));
  r.m.sheet()->clear();
  CHECK(!r.m.close_sheet(false));  // Cancel
  CHECK(r.spot()["seats"][0]["range"] != "");
}

// L4: Save Current Range in the editor saves the editor's range, not the document's.
TEST(app_tree_tab_sheet_saves_its_range) {
  Rig r;
  test::TempDir tmp("l4_sheet_save");
  CHECK(r.m.open_sheet(0));
  CHECK(r.m.sheet()->set_text("AA,KK").ok());
  r.m.sheet()->end_text();
  std::string err;
  const auto p = r.m.save_range(0, tmp.path(), "l4/editor", &err);
  CHECK(p.has_value());
  const auto text = load_range_file(*p);
  CHECK(text && *text == "KK+");
  CHECK(r.spot()["seats"][0]["range"] != "KK+");  // the document is unchanged until OK
  CHECK(!r.m.close_sheet(false));
  const auto q = r.m.save_range(0, tmp.path(), "l4/document", &err);
  CHECK(q && load_range_file(*q) && *load_range_file(*q) == r.spot()["seats"][0]["range"].get<std::string>());
}

TEST(app_tree_tab_estimate) {
  Rig r;
  CHECK(r.run_until(10, [&] { return r.m.estimate().state == EstimateView::State::kOk; }));
  CHECK(!r.m.estimate().rows.empty());
  const uint64_t n = r.m.estimator().answered();
  CHECK(r.m.edit("board", "QsJh2h7c"));  // a turn spot: a smaller tree
  CHECK(r.run_until(10, [&] { return r.m.estimator().answered() > n && !r.m.estimator().waiting() && !r.m.estimator().running(); }));
  CHECK(r.m.estimate().state == EstimateView::State::kOk);
  CHECK(r.m.estimate().rows[0].label == "decisions T/R");
}

TEST(app_tree_tab_build_go_stop_and_stale) {
  Rig r(1'000'000);
  JobModel& job = r.ws.job();
  CHECK(r.ws.perform("tree.build").ok());
  CHECK(r.run_until(10, [&] { return job.state() == api::JobState::kReady; }));
  CHECK(r.ws.perform("solver.go").ok());
  CHECK(r.run_until(10, [&] { return job.state() == api::JobState::kRunning; }));
  CHECK(r.ws.perform("solver.stop").ok());
  CHECK(r.run_until(10, [&] { return job.state() == api::JobState::kStopped; }));
  CHECK(!job.stale());
  // An edit after Build marks the job stale (the stale bar); Rebuild clears it.
  CHECK(r.m.edit("pot", "60"));
  CHECK(job.stale());
  r.m.end_edit();
  // Isomorphism is chosen at Build: also stale.
  Rig r2(1'000'000);
  CHECK(r2.ws.perform("tree.build").ok());
  CHECK(r2.run_until(10, [&] { return r2.ws.job().state() == api::JobState::kReady; }));
  CHECK(r2.m.set_flag("calc.isomorphism", !r2.m.flag("calc.isomorphism")));
  CHECK(r2.ws.job().stale());
}

// ---- S2 U3 review fixes.

TEST(app_tree_tab_typing_back_to_the_start_leaves_no_step) {
  Rig r;
  UndoStack& u = r.ws.document().undo_stack();
  CHECK(r.m.edit("pot", "555"));
  CHECK(r.m.edit("pot", "55"));  // Backspace: the burst ends where it began
  CHECK(r.spot()["start"]["pot"] == 55);
  CHECK(!u.can_undo());
  CHECK(!u.can_redo());  // no stale "Redo Edit Pot" back to 555
  CHECK(!r.ws.document().edited());
  // The next keystroke starts a fresh step.
  CHECK(r.m.edit("pot", "56"));
  CHECK(u.undo_title() == "Undo Edit Pot");
  CHECK(r.ws.perform("edit.undo").ok());
  CHECK(r.spot()["start"]["pot"] == 55);
}

TEST(app_tree_tab_calc_fields_are_bounded) {
  Rig r;
  CHECK(!r.m.edit("calc.max_iter", "5000000000"));
  CHECK(r.m.field("calc.max_iter").check.state == FieldState::kError);
  CHECK(r.ws.go_targets().max_iterations == 50);
  CHECK(!r.m.can_build());
  CHECK(r.m.edit("calc.max_iter", "4294967295"));
  CHECK(r.ws.go_targets().max_iterations == 4294967295u);
  CHECK(!r.m.edit("calc.threads", "3000000000"));
  CHECK(r.m.field("calc.threads").check.state == FieldState::kError);
  CHECK(!r.m.edit("calc.threads", "1025"));
  CHECK(r.m.edit("calc.threads", "1024"));
  CHECK(r.ws.document().doc().engine && r.ws.document().doc().engine->threads == 1024);
  CHECK(r.m.can_build());
}

TEST(app_tree_tab_paste_config_reports_every_note) {
  Rig r;
  const api::PioConfigText pio = api::export_pio_config(r.ws.document().doc().spot_json);
  CHECK(pio.status.ok());
  CHECK(r.m.edit("pot", "70"));
  r.m.end_edit();
  std::string msg;
  std::vector<std::string> log;
  CHECK(r.m.paste_config(pio.text + "\nset_bogus_option 12\n#Foo#Bar\n", &msg, &log));
  CHECK(r.spot()["start"]["pot"] == 55);
  CHECK(!log.empty());
  bool foo = false;
  for (const auto& l : log) foo |= l.find("Foo") != std::string::npos;
  CHECK(foo);
  CHECK(msg.find(std::to_string(log.size())) != std::string::npos);
  CHECK(msg.find("in the log") != std::string::npos);
  // A gs.spot/2 paste has no importer notes.
  const std::string json_text = r.m.config_text();
  CHECK(r.m.edit("pot", "70"));
  r.m.end_edit();
  CHECK(r.m.paste_config(json_text, &msg, &log));
  CHECK(log.empty());
}

TEST(app_tree_tab_sheet_ok_refuses_an_empty_range) {
  Rig r;
  const std::string before = r.spot()["seats"][0]["range"];
  CHECK(r.m.open_sheet(0));
  CHECK(r.m.sheet()->clear());
  std::string err;
  CHECK(!r.m.close_sheet(true, &err));
  CHECK(!err.empty());
  CHECK(r.m.sheet() != nullptr);  // still open, the edits kept
  CHECK(r.m.sheet_error() == err);
  CHECK(r.m.field("range.oop").check.ok());
  CHECK(r.m.can_build());
  CHECK(r.spot()["seats"][0]["range"] == before);
  // Editing the sheet again clears the reason; a valid result closes it.
  CHECK(r.m.sheet()->undo());
  CHECK(r.m.sheet_error().empty());
  CHECK(r.m.sheet()->invert());
  CHECK(r.m.close_sheet(true, &err));
  CHECK(!r.m.sheet());
  CHECK(r.ws.document().undo_stack().undo_title() == "Undo Edit OOP Range");
}

TEST(app_tree_tab_save_range_asks_before_replacing) {
  Rig r;
  const fs::path lib = r.tmp / "lib";
  std::string err;
  bool exists = true;
  const auto first = r.m.save_range(0, lib, "same", &err, false, &exists);
  CHECK(first && !exists);
  CHECK(r.m.edit("range.oop", "AA"));
  r.m.end_edit();
  err.clear();
  CHECK(!r.m.save_range(0, lib, "same", &err, false, &exists));
  CHECK(exists);
  CHECK(err.find("exists") != std::string::npos);
  CHECK(load_range_file(*first) != std::optional<std::string>("AA"));  // not replaced
  const auto again = r.m.save_range(0, lib, "same.txt", &err, true, &exists);
  CHECK(again && *again == *first && !exists);
  CHECK(load_range_file(*first) == std::optional<std::string>("AA"));
}

// Stale estimate arriving during the 150 ms debounce window of a newer edit must not be cached under the
// new request's key (nor overwrite the pending view).
TEST(app_tree_tab_stale_estimate_during_debounce_not_cached) {
  Rig r;
  // Switch to a fast river spot (Request A) and submit it past the debounce, without draining UI yet.
  CHECK(r.m.edit("board", "QsJh2h7c2d"));
  r.m.end_edit();
  const std::string spot_a = r.ws.document().doc().spot_json;
  CHECK(r.m.tick(TreeTabModel::Clock::now() + std::chrono::seconds(1)));
  // Wait for Request A's worker computation to finish and post to `r.ui` (still undrained).
  CHECK(test::wait_until(10, [&] { return !r.m.estimator().running(); }));

  // Before Request A's callback runs on the UI thread, edit to a flop spot (Request B).
  // Request B is now waiting in the 150 ms debounce window (EstimateWorker::latest has NOT been bumped yet).
  CHECK(r.m.edit("board", "QsJh2h"));
  r.m.end_edit();
  const std::string spot_b = r.ws.document().doc().spot_json;
  CHECK(spot_a != spot_b);
  CHECK(r.m.estimator().waiting());

  // Now Request A's posted callback arrives on the UI thread during Request B's debounce window.
  r.ui.drain();
  CHECK(!r.ws.has_cached_estimate(spot_b, r.ws.build_options()));
  CHECK(r.m.estimate().state != EstimateView::State::kOk);

  // Once Request B's debounce passes and B finishes, B IS cached and shown.
  CHECK(r.run_until(10, [&] { return r.m.estimate().state == EstimateView::State::kOk; }));
  CHECK(r.ws.has_cached_estimate(spot_b, r.ws.build_options()));
  CHECK(!r.m.estimate().rows.empty() && r.m.estimate().rows[0].label == "decisions F/T/R");
}

// L3: option toggles with fields, force flop boxes, Clear all, the Trees folder and its loads.
TEST(app_tree_tab_l3_toggles) {
  Rig r;
  // Merging is on (0.1 in the template): off parks "10" and writes 0; on restores it.
  CHECK(r.m.flag("opt.merging.on"));
  CHECK(r.m.field("opt.merging_pct").text == "10");
  CHECK(r.m.set_flag("opt.merging.on", false));
  CHECK(r.spot()["tree"]["merging"] == 0);
  CHECK(!r.m.flag("opt.merging.on"));
  CHECK(r.m.field("opt.merging_pct").text == "10" && !r.m.field("opt.merging_pct").enabled);
  CHECK(r.ws.document().undo_stack().undo_title() == "Undo Toggle Merging");
  CHECK(r.m.set_flag("opt.merging.on", true));
  CHECK(r.spot()["tree"]["merging"] == 0.1);
  // The betting cap: on with Pio's 3 bets per street (raise cap 2), off = no cap.
  CHECK(!r.m.flag("opt.cap.on") && !r.m.field("opt.bets.flop").enabled);
  CHECK(r.m.set_flag("opt.cap.on", true));
  CHECK(r.spot()["tree"]["raise_cap"] == json::array({2, 2, 2}));
  CHECK(r.m.field("opt.bets.turn").text == "3" && r.m.field("opt.bets.turn").enabled);
  CHECK(r.m.edit("opt.bets.river", "4"));
  r.m.end_edit();
  CHECK(r.spot()["tree"]["raise_cap"][2] == 3);
  CHECK(r.m.set_flag("opt.cap.on", false));
  CHECK(r.spot()["tree"]["raise_cap"].is_null());
  CHECK(r.m.field("opt.bets.river").text == "4");
  CHECK(r.m.set_flag("opt.cap.on", true));
  CHECK(r.spot()["tree"]["raise_cap"] == json::array({2, 2, 3}));
  // One size after a raise: on without a parked text only enables the field.
  CHECK(!r.m.flag("opt.one_size.bet.on"));
  const std::string before = r.ws.document().doc().spot_json;
  CHECK(r.m.set_flag("opt.one_size.bet.on", true));
  CHECK(r.m.flag("opt.one_size.bet.on") && r.m.field("opt.one_size.bet").enabled);
  CHECK(r.ws.document().doc().spot_json == before);
  CHECK(r.m.edit("opt.one_size.bet", "50"));
  r.m.end_edit();
  CHECK(r.spot()["tree"]["one_size_after_raise"]["bet"] == "50");
  // Stop conditions: accuracy off = target 0; stop after seconds -> targets.max_seconds.
  CHECK(r.m.flag("calc.accuracy.on") == (r.ws.go_targets().target_metric > 0));
  CHECK(!r.m.flag("calc.max_seconds.on"));
  CHECK(r.m.set_flag("calc.max_seconds.on", true));
  CHECK(r.m.edit("calc.max_seconds", "30"));
  r.m.end_edit();
  CHECK_NEAR(r.ws.go_targets().max_seconds, 30.0, 1e-12);
  CHECK(r.m.set_flag("calc.max_seconds.on", false));
  CHECK(r.ws.go_targets().max_seconds == 0);
  CHECK(r.m.field("calc.max_seconds").text == "30");
  // A committed value that means "off" turns the checkbox off again.
  CHECK(r.m.set_flag("calc.accuracy.on", true));
  CHECK(r.m.flag("calc.accuracy.on"));
  CHECK(r.m.edit("calc.accuracy", "0"));
  CHECK(r.m.flag("calc.accuracy.on"));  // still typing
  r.m.end_edit();
  CHECK(!r.m.flag("calc.accuracy.on") && r.ws.go_targets().target_metric == 0);
  CHECK(!r.m.field("calc.accuracy").enabled);
  CHECK(r.m.edit("opt.one_size.raise", "50"));
  CHECK(r.m.edit("opt.one_size.raise", ""));
  r.m.end_edit();
  CHECK(!r.m.flag("opt.one_size.raise.on"));
  // Force flop: two exclusive boxes.
  CHECK(r.m.set_flag("opt.force_flop.oop_bet", true));
  CHECK(r.m.flag("opt.force_flop.oop_bet") && !r.m.flag("opt.force_flop.oop_check_ip_bet"));
  CHECK(r.m.set_flag("opt.force_flop.oop_check_ip_bet", true));
  CHECK(!r.m.flag("opt.force_flop.oop_bet") && r.m.flag("opt.force_flop.oop_check_ip_bet"));
  CHECK(r.spot()["tree"]["force_flop"] == "oop_check_ip_bet");
  CHECK(!r.m.set_flag("opt.force_flop.oop_bet", false));  // not the one that is on: nothing to do
  CHECK(r.m.set_flag("opt.force_flop.oop_check_ip_bet", false));
  CHECK(r.spot()["tree"]["force_flop"] == "none");
  // Box flags through the model.
  CHECK(r.m.set_flag("opt.add_allin.river.oop", true));
  CHECK(r.m.flag("opt.add_allin.river.oop") && !r.m.flag("opt.add_allin.river.ip"));
  // Clear all: one step.
  CHECK(r.m.clear_sizes());
  CHECK(r.m.field("size.flop.oop.bet").text.empty() && r.m.field("size.river.ip.raise").text.empty());
  CHECK(r.ws.document().undo_stack().undo_title() == "Undo Clear Bet Sizes");
  CHECK(r.m.can_build());
  CHECK(r.m.extra_lines_text() == "No extra lines");
  CHECK(!r.m.has_extra_lines());
}

TEST(app_tree_tab_l3_trees_folder) {
  Rig r;
  const fs::path lib = r.tmp / "lib";
  std::string err;
  bool exists = false;
  CHECK(r.m.edit("size.flop.oop.bet", "25"));
  r.m.end_edit();
  CHECK(r.m.set_flag("calc.max_seconds.on", true));
  CHECK(r.m.edit("calc.max_seconds", "45"));
  r.m.end_edit();
  const auto saved = r.m.save_tree_config(lib, "mine/small cbet", &err);
  CHECK(saved && fs::exists(*saved) && saved->filename() == "small cbet.ispot");
  CHECK(!r.m.save_tree_config(lib, "mine/small cbet", &err, false, &exists) && exists);
  CHECK(r.m.save_tree_config(lib, "mine/small cbet", &err, true));
  CHECK(gs::app::write_file_atomic(lib / "Trees" / "pio.txt", "#Type#NoLimit\n#Pot#100\n#EffectiveStacks#900\n"));
  const auto list = TreeTabModel::tree_configs(list_templates(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples", lib), lib);
  using K = TreeTabModel::TreeConfig::Kind;
  CHECK(list.size() > 4 && list[0].kind == K::kFolder && list[0].title == "Templates");
  const TreeTabModel::TreeConfig* mine = nullptr;
  const TreeTabModel::TreeConfig* builtin3 = nullptr;
  bool folder = false, bundled = false, pio = false;
  for (const auto& c : list) {
    if (c.kind == K::kSpot && c.title == "small cbet") mine = &c;
    if (c.kind == K::kBuiltin && c.template_id == "builtin:3bp_sb_btn") builtin3 = &c;
    folder |= c.kind == K::kFolder && c.title == "mine" && c.depth == 0;
    bundled |= c.kind == K::kSpot && c.depth == 1;
    pio |= c.kind == K::kPioText && c.title == "pio";
  }
  CHECK(mine && builtin3 && folder && bundled && pio);
  CHECK(mine->depth == 1);
  // Change only the betting structure: the 3-bet pot's sizes on this spot's seats, board and ranges.
  CHECK(r.m.edit("pot", "60"));
  r.m.end_edit();
  CHECK(r.m.set_flag("ui.tree_only", true));
  CHECK(r.m.load_tree_config(*builtin3, &err));
  CHECK(r.spot()["seats"][0]["id"] == "BB" && r.spot()["start"]["pot"] == 60);
  CHECK(r.m.field("size.river.ip.bet").text == "75, a");
  CHECK(r.ws.document().undo_stack().undo_title() == "Undo Load Betting Structure");
  // The whole setup.
  CHECK(r.m.set_flag("ui.tree_only", false));
  CHECK(r.m.load_tree_config(*builtin3, &err));
  CHECK(r.spot()["seats"][0]["id"] == "SB");
  CHECK(r.m.edit("calc.max_seconds", "90"));
  r.m.end_edit();
  CHECK_NEAR(r.ws.go_targets().max_seconds, 90.0, 1e-12);
  CHECK(r.m.load_tree_config(*mine, &err));
  CHECK(r.spot()["seats"][0]["id"] == "BB" && r.m.field("size.flop.oop.bet").text == "25");
  CHECK_NEAR(r.ws.go_targets().max_seconds, 45.0, 1e-12);  // the saved stop conditions come back
  CHECK(r.ws.document().undo_stack().undo_title() == "Undo Load Tree Configuration");
  CHECK(!r.m.proposed_config_name().empty());
}

TEST(app_tree_tab_l3_slint_field_indices) {
  // tree_tab.slint binds some setup fields by their row in setup_fields(); each such line names the field
  // ("// field: <id>"), so a reordered table fails here instead of showing the wrong field.
  std::ifstream in(fs::path(GPUSOLVER_SOURCE_DIR) / "apps" / "isolver" / "ui" / "tree_tab.slint");
  CHECK(in.good());
  const std::regex num(R"((?:index: |fields\[)(\d+))"), tag(R"(// field: (\S+))");
  std::string line;
  int lines = 0, bad = 0;
  while (std::getline(in, line)) {
    std::smatch t;
    const bool tagged = std::regex_search(line, t, tag);
    for (auto it = std::sregex_iterator(line.begin(), line.end(), num); it != std::sregex_iterator(); ++it) {
      const int idx = std::stoi((*it)[1].str());
      const bool ok = tagged && gs::app::field_index(t[1].str()) == idx;
      if (!ok) std::fprintf(stderr, "tree_tab.slint: field index %d does not match its tag: %s\n", idx, line.c_str());
      bad += !ok;
      ++lines;
    }
  }
  CHECK(lines >= 20 && bad == 0);
}
