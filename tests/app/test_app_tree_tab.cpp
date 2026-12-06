// C3' S2 U3: TreeTabModel over a Workspace (stub engine): typing validates live and writes the document,
// one typing burst = one undo step, invalid drafts block Build and survive unrelated edits, Edit ▸ Undo
// reaches the fields, calculation fields, toggles, Load / Save range, templates, Paste Config, the board
// picker, the range sheet's OK, the estimate on edits, and Build / Go / Stop with the stale mark.
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>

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
  CHECK(r.m.flag("ui.same_sizes"));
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
  CHECK(r.spot()["ranges"]["BB"] != "AA,KQx");
  // An unrelated edit does not overwrite the draft.
  CHECK(r.m.edit("pot", "60"));
  CHECK(r.m.field("range.oop").text == "AA,KQx");
  CHECK(!r.m.can_build());
  // Fixing it commits.
  CHECK(r.m.edit("range.oop", "AA,KQs"));
  CHECK(r.m.can_build());
  CHECK(r.spot()["ranges"]["BB"] == "AA,KQs");
}

TEST(app_tree_tab_sizes_and_options) {
  Rig r;
  CHECK(r.m.edit("size.flop.oop.bet", "33, 75"));
  CHECK(r.spot()["tree"]["sizes"]["flop"][1]["bet"] == "33, 75");  // Same sizes
  CHECK(r.m.field("size.flop.ip.bet").text == "33, 75");
  CHECK(r.m.set_flag("ui.same_sizes", false));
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
  CHECK(r.spot()["ranges"]["BTN"] == "AA,KK");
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
  CHECK(r.spot()["players"][0]["id"] == "SB");
  CHECK(r.spot()["start"]["board"] == "Td9d4c");
  CHECK(r.m.field("range.oop").text.starts_with("QQ+"));
}

TEST(app_tree_tab_config_copy_paste) {
  Rig r;
  const std::string text = r.m.config_text();
  CHECK(json::parse(text)["schema"] == "gs.spot/1");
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
  // A gs.spotdoc/1 document's spot.
  const std::string doc = R"({"schema":"gs.spotdoc/1","spot":)" + r.ws.document().doc().spot_json + "}";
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
  CHECK(r.spot()["ranges"]["BTN"] == "KK+");
  CHECK(r.ws.document().undo_stack().undo_title() == "Undo Edit IP Range");
  CHECK(r.m.open_sheet(0));
  r.m.sheet()->clear();
  CHECK(!r.m.close_sheet(false));  // Cancel
  CHECK(r.spot()["ranges"]["BB"] != "");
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
