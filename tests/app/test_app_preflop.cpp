// MC7: the preflop browser's app core over the synthetic N-seat engine (nlhe_mccfr_stub): spot shape and
// engine routing, positions, the presets and their gs.spot/2 rules, the setup tab model with undo, the seat
// strip and the spot list, N-seat fixes (no Pio ids, the metric readout, the seat list).
#include <algorithm>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "app/browser_model.hpp"
#include "app/file_io.hpp"
#include "app/line_view.hpp"
#include "app/node_path.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/spot_selector.hpp"
#include "app/views.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

struct Harness {
  ManualPoster ui;
  WorkspaceEnv env(const fs::path& root, std::string engine = "hu_postflop_stub") {
    WorkspaceEnv e;
    e.engine_id = std::move(engine);
    e.force_engine_id = true;  // as the app: --engine runs every HU document
    e.post_to_ui = ui.poster();
    e.library_root = root;
    return e;
  }
};

SpotDocument preflop_doc(const std::string& key, uint32_t iterations) {
  SpotDocument d = preflop_document(find_preflop_preset(key)->setup);
  d.targets->max_iterations = iterations;
  d.targets->max_seconds = 0;
  return d;
}

bool run_until(Workspace& w, ManualPoster& ui, double seconds, const std::function<bool()>& pred) {
  return test::wait_until(seconds, [&] {
    ui.drain();
    w.tick();
    ui.drain();
    return pred();
  });
}

bool solve(Workspace& w, ManualPoster& ui) {
  if (!w.perform("tree.build").ok()) return false;
  if (!run_until(w, ui, 10, [&] { return w.job().state() == api::JobState::kReady; })) return false;
  if (!w.perform("solver.go").ok()) return false;
  return run_until(w, ui, 20, [&] {
    return w.job().state() == api::JobState::kFinished && w.browser().snapshot() && !w.browser().loading();
  });
}

bool settle(Workspace& w, ManualPoster& ui) {
  return run_until(w, ui, 10, [&] { return w.browser().snapshot() && !w.browser().loading(); });
}

json spot_of(const std::string& text) {
  json j = json::parse(text);
  return j.contains("spot") ? j["spot"] : j;
}

}  // namespace

TEST(app_preflop_positions) {
  // spot_v2.md §3's table.
  const std::vector<std::vector<std::string>> want = {
      {"BB", "SB"},
      {"SB", "BB", "BTN"},
      {"SB", "BB", "CO", "BTN"},
      {"SB", "BB", "HJ", "CO", "BTN"},
      {"SB", "BB", "UTG", "HJ", "CO", "BTN"},
      {"SB", "BB", "UTG", "LJ", "HJ", "CO", "BTN"},
      {"SB", "BB", "UTG", "UTG+1", "LJ", "HJ", "CO", "BTN"},
      {"SB", "BB", "UTG", "UTG+1", "UTG+2", "LJ", "HJ", "CO", "BTN"},
      {"SB", "BB", "UTG", "UTG+1", "UTG+2", "UTG+3", "LJ", "HJ", "CO", "BTN"}};
  for (size_t i = 0; i < want.size(); ++i) CHECK(position_names(int(i) + 2) == want[i]);
  CHECK((preflop_order(2) == std::vector<int>{1, 0}));
  CHECK((preflop_order(6) == std::vector<int>{2, 3, 4, 5, 0, 1}));
}

TEST(app_preflop_default_preset_is_the_users_game) {
  // The default preset is the spot of schemas/examples/v2/6max_100bb.ispot (the user's game) with MC20b's sizes:
  // the same game and seats, the rules with SB / BB 3-bets, squeeze, 4-bets in / out of position and cold, and
  // tree.capped_raises "rules" (the example keeps MC7's seven rules: golden profile v1; test_app_mc20b.cpp).
  const auto& presets = preflop_presets();
  CHECK(!presets.empty() && presets.front().key == "6max_100bb");
  const json example = spot_of(test::read_text(test::source_path("schemas/examples/v2/6max_100bb.ispot")));
  json preset = json::parse(preflop_spot_json(presets.front().setup));
  CHECK(preset["tree"]["capped_raises"] == "rules" && preset["tree"]["preflop"].size() == 11);
  preset["tree"].erase("capped_raises");
  preset["tree"]["preflop"] = example["tree"]["preflop"];
  CHECK(preset == example);
  CHECK(presets.front().title == "6-max 100bb, rake-free");
  // Every preset reads back as itself and compiles without errors.
  for (const auto& p : presets) {
    const std::string spot = preflop_spot_json(p.setup);
    CHECK(is_preflop_spot(spot));
    const auto back = preflop_setup_from_spot(spot);
    CHECK(back && *back == p.setup);
    for (const auto& d : preflop_diagnostics(spot)) CHECK(d.severity < 2);
  }
  CHECK(!is_preflop_spot(test::read_text(test::source_path("schemas/examples/S3_QsJh2h.ispot"))));
  CHECK(!is_preflop_spot("not json"));
  CHECK(spot_seat_count(preflop_spot_json(presets.front().setup)) == 6);
}

TEST(app_preflop_setup_round_trip_and_custom) {
  PreflopSetup s;
  s.seats = 9;
  s.stack_bb = 40;
  s.rake = RakePreset::kLow;
  s.sizes.open = "2.2bb";
  const json j = json::parse(preflop_spot_json(s));
  CHECK(j["seats"].size() == 9 && j["seats"][0]["stack"] == 4000 && j["seats"][8]["id"] == "BTN");
  CHECK(j["game"]["rake"]["pct"] == 5 && j["game"]["rake"]["cap"] == 400);
  s.rake = RakePreset::kHigh;
  CHECK(json::parse(preflop_spot_json(s))["game"]["rake"]["cap"] == 60);
  CHECK(preflop_setup_from_spot(preflop_spot_json(s)) == s);
  CHECK(s.title() == "9-max 40bb, rake 5%, cap 0.6bb (500NL)");
  // Open limps is a setting of the rules tree; the heads-up cap stays 2.
  s.open_limps = true;
  const json lj = json::parse(preflop_spot_json(s));
  CHECK(lj["tree"]["open_limps"] == true && lj["tree"]["max_postflop_players"] == 2);
  CHECK(preflop_setup_from_spot(lj.dump()) == s);
  // A rule list that is no profile: custom, kept verbatim (MC20b: several sizes are the profile's; a note is not).
  json c = json::parse(preflop_spot_json(PreflopSetup{}));
  c["tree"]["preflop"][1]["raise"] = {"2.5bb", "3bb"};
  c["tree"]["preflop"][1]["note"] = "two opens";
  const auto cs = preflop_setup_from_spot(c.dump());
  CHECK(cs && cs->profile == PreflopProfile::kCustom);
  CHECK(json::parse(preflop_spot_json(*cs)) == c);
  // Sizes grammar.
  CHECK(check_size("2.5bb").empty() && check_size("3x").empty() && check_size(" 2.2x ").empty());
  CHECK(!check_size("").empty() && !check_size("3").empty() && !check_size("0bb").empty() && !check_size("1x").empty());
}

TEST(app_preflop_engines_and_metrics) {
  CHECK(default_preflop_engine("hu_postflop_stub") == "nlhe_mccfr_stub");
  CHECK(default_preflop_engine("hu_postflop") == (engine_listed("nlhe_mccfr") ? "nlhe_mccfr" : "nlhe_mccfr_stub"));
  CHECK(is_stub_engine("nlhe_mccfr_stub") && !is_stub_engine("nlhe_mccfr"));
  const MetricDisplay hu = primary_metric_display("hu_postflop_stub");
  CHECK(hu.id == "exploitability_pct" && hu.exploitability && format_metric(hu, 0.271) == "0.27% pot");
  const MetricDisplay mc = primary_metric_display("nlhe_mccfr_stub");
  CHECK(mc.id == "avg_pos_regret_mbb" && mc.unit == "mbb/hand" && !mc.exploitability);
  CHECK(format_metric(mc, 12.34) == "12.3 mbb/hand");
  // MC6 lists pushfold_exact (caps.preflop, max_seats 3): rake-free push/fold documents of 2-3 seats name it,
  // and a document naming it runs on it only while it is still such a game (mc7.md §8, merge note 9).
  if (engine_listed("pushfold_exact")) {
    CHECK(engine_runs_preflop("pushfold_exact", 3) && !engine_runs_preflop("pushfold_exact", 4));
    PreflopSetup pf;
    pf.profile = PreflopProfile::kPushFold;
    pf.stack_bb = 10;
    for (const int n : {2, 3, 6}) {
      pf.seats = n;
      CHECK(preferred_preflop_engine(pf) == (n <= 3 ? "pushfold_exact" : "nlhe_mccfr"));
      CHECK(engine_runs_spot("pushfold_exact", preflop_spot_json(pf)) == (n <= 3));
    }
    pf.seats = 2;
    CHECK(preflop_document(find_preflop_preset("pf_2_10bb")->setup).engine->engine_id == "pushfold_exact");
    PreflopSetup raked = pf;
    raked.rake = RakePreset::kLow;
    CHECK(preferred_preflop_engine(raked) == "nlhe_mccfr");
    CHECK(!engine_runs_spot("pushfold_exact", preflop_spot_json(raked)));
    PreflopSetup standard = pf;
    standard.profile = PreflopProfile::kStandard;
    CHECK(!engine_runs_spot("pushfold_exact", preflop_spot_json(standard)));
    CHECK(engine_runs_spot("nlhe_mccfr", preflop_spot_json(standard)));
    json ranged = json::parse(preflop_spot_json(pf));
    ranged["seats"][0]["range"] = "AA,KK";
    CHECK(!engine_runs_spot("pushfold_exact", ranged.dump()));
    // The workspace (the real engines, as the app without --engine): the document's engine while it fits.
    test::TempDir tmp("pf0");
    Harness h;
    Workspace w(h.env(tmp / "lib", "hu_postflop"), Settings{}, preflop_doc("pf_2_10bb", 10));
    CHECK(w.engine_id() == "pushfold_exact");
    CHECK(w.edit_spot("Profile", preflop_spot_json(standard)));
    CHECK(w.engine_id() == "nlhe_mccfr");
  }
}

TEST(app_preflop_workspace_routes_and_browses) {
  test::TempDir tmp("pf1");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, preflop_doc("6max_100bb", 20));
  CHECK(w.preflop() && w.seat_count() == 6);
  CHECK(w.engine_id() == "nlhe_mccfr_stub");  // the HU stub's preflop partner, whatever --engine forces
  const api::EngineOptions o = w.build_options();
  CHECK(o.engine_id == "nlhe_mccfr_stub" && o.engine_json.find("backend") == std::string::npos);
  CHECK(w.go_targets().target_metric == 0 && w.go_targets().max_iterations == 20);
  CHECK(solve(w, h.ui));
  CHECK(w.job().engine_id() == "nlhe_mccfr_stub");
  CHECK(w.job().status_line().find("mbb/hand") != std::string::npos);
  CHECK(w.job().stats().primary.find("mbb/hand") != std::string::npos && !w.job().stats().samples.empty());
  const auto caps = w.capabilities();
  CHECK(caps && caps->preflop && caps->multiway && caps->sampled && !caps->exploitability);
  const auto* s = w.browser().snapshot();
  CHECK(s && s->node().seats.size() == 6 && s->node().header.actor == 2);  // UTG first
  // No Pio ids anywhere in a preflop tree (node_paths.md §8): the line, the node field, the node panel.
  for (const auto& b : w.browser().line_boxes()) CHECK(b.pio_id.empty());
  CHECK(w.browser().node_id(NodeIdForm::kPio) == "-");
  CHECK(w.browser().node_panel(NodeIdForm::kPio).node_id == "-");
  CHECK(pio_node_id("R250/C/DQsJh2h") == "");
  CHECK(!has_pio_ids("F/F/R250", api::Street::kPreflop, 6));
  CHECK(has_pio_ids("X/B18", api::Street::kFlop, 2));
  // UTG opens: the line moves on, the node id is canonical.
  w.browser().go_to("R250");
  CHECK(settle(w, h.ui));
  CHECK(w.browser().node_id(NodeIdForm::kPio) == "R250");
  CHECK(w.browser().snapshot()->node().header.actor == 3);  // HJ
  // The data buttons reach any seat.
  CHECK(w.can("view.data:range:5"));
  CHECK(w.perform("view.data:range:5").ok());
  CHECK(w.browser().view().grid.seat == 5 && w.browser().view().mode == ViewMode::kRange);
  CHECK(w.is_on("view.grid.seat:5") && !w.is_on("view.grid.seat:4"));  // the VIEW column's seat entries
  CHECK(settle(w, h.ui));
  CHECK(w.browser().snapshot()->grid.title.starts_with("BTN   "));  // not "BTN (BTN)"
  // The view column lists every seat.
  ViewColumnInput in;
  in.view = w.browser().view();
  in.seats = w.browser().snapshot()->node().seats;
  const ViewColumn col = view_column(in);
  CHECK(col.players.size() == 1 + 6 + 1);  // Actor, six seats, Both (later)
}

TEST(app_preflop_job_follows_the_spot_shape) {
  // A HU document's window running the HU stub gets a new job on the preflop engine when its spot becomes a
  // preflop spot (and back).
  test::TempDir tmp("pf2");
  Harness h;
  SpotDocument hu = default_spot_document();
  hu.engine.reset();
  Workspace w(h.env(tmp / "lib"), Settings{}, hu);
  CHECK(!w.preflop() && w.engine_id() == "hu_postflop_stub");
  CHECK(w.edit_spot("Load Preset", preflop_spot_json(find_preflop_preset("pf_2_10bb")->setup)));
  CHECK(w.preflop() && w.seat_count() == 2 && w.engine_id() == "nlhe_mccfr_stub");
  CHECK(w.perform("tree.build").ok());
  CHECK(w.job().engine_id() == "nlhe_mccfr_stub");
  CHECK(run_until(w, h.ui, 10, [&] { return w.job().state() == api::JobState::kReady; }));
}

TEST(app_preflop_seat_strip) {
  test::TempDir tmp("pf3");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, preflop_doc("6max_100bb", 10));
  CHECK(solve(w, h.ui));
  auto strip = [&] {
    const auto* s = w.browser().snapshot();
    return build_seat_strip(s->nav->line, s->node(), w.browser().view(), 100);
  };
  SeatStrip st = strip();
  CHECK(st.seats.size() == 6);
  std::vector<std::string> order;
  for (const auto& c : st.seats) order.push_back(c.position);
  CHECK((order == std::vector<std::string>{"UTG", "HJ", "CO", "BTN", "SB", "BB"}));
  CHECK(st.seats[0].state == SeatChip::State::kToAct && st.seats[0].selected && st.seats[0].command == "view.data:strategy");
  CHECK(st.seats[1].state == SeatChip::State::kWaiting && st.seats[1].command == "view.data:range:3");
  CHECK(st.seats[4].stack == "99.5bb" && st.seats[5].stack == "99bb" && st.seats[0].stack == "100bb");
  CHECK(st.pot == "Pot 1.5bb" && st.state == "UTG to act");
  // UTG opens, HJ folds: CO to act.
  w.browser().go_to("R250/F");
  CHECK(settle(w, h.ui));
  st = strip();
  CHECK(st.seats[0].state == SeatChip::State::kActed && st.seats[0].action == "Raise 2.5");
  CHECK(st.seats[1].state == SeatChip::State::kFolded && st.seats[1].action == "Fold");
  CHECK(st.seats[2].state == SeatChip::State::kToAct);
  CHECK(st.summary == "UTG raises to 2.5bb, HJ folds; CO to act");
  // Everyone folds to the opener: the hand is over.
  w.browser().go_to("R250/F/F/F/F/F");
  CHECK(settle(w, h.ui));
  st = strip();
  CHECK(st.state == "Hand over: UTG wins");
}

TEST(app_preflop_spot_list) {
  test::TempDir tmp("pf4");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, preflop_doc("6max_100bb", 10));
  CHECK(solve(w, h.ui));
  SolutionRef sol = w.job().solution();
  CHECK(sol != nullptr);
  const auto spots = preflop_spot_list([&](const std::string& p) { return sol->line(p); });
  auto find = [&](const std::string& title) -> const SpotEntry* {
    for (const auto& e : spots)
      if (e.title == title) return &e;
    return nullptr;
  };
  CHECK(find("UTG first in") && find("UTG first in")->path == "-" && find("UTG first in")->group == "Unopened");
  CHECK(find("SB first in") && find("SB first in")->path == "F/F/F/F");
  CHECK(find("BB vs SB limp") && find("BB vs SB limp")->group == "Facing a limp");
  CHECK(find("BTN vs CO open") && find("BTN vs CO open")->path == "F/F/R250");
  CHECK(find("CO vs BTN 3-bet") && find("CO vs BTN 3-bet")->group == "Facing a 3-bet");
  CHECK(find("BB vs SB open"));
  size_t unopened = 0;
  for (const auto& e : spots) unopened += e.group == "Unopened";
  CHECK(unopened == 5);  // UTG, HJ, CO, BTN, SB
  CHECK(spots.size() == 363);  // MC20b: squeezes and cold 4-bets with sizes (197 with all-in only)
  // Groups in order.
  CHECK(std::is_sorted(spots.begin(), spots.end(), [](const SpotEntry& a, const SpotEntry& b) {
    auto rank = [](const std::string& g) {
      static const std::vector<std::string> kOrder = {
          "Unopened",       "Facing a limp",  "Raised after a limp",   "Facing an open",
          "Facing a 3-bet", "Facing a 4-bet", "Facing a 5-bet or more"};
      return std::find(kOrder.begin(), kOrder.end(), g) - kOrder.begin();
    };
    return rank(a.group) < rank(b.group);
  }));
  // Cancellation ends the walk.
  CHECK(preflop_spot_list([&](const std::string& p) { return sol->line(p); }, 4, 4000, [] { return true; }).empty());
  // Push/fold: jams and calls of jams.
  Workspace pf(h.env(tmp / "lib2"), Settings{}, preflop_doc("pf_2_10bb", 10));
  CHECK(solve(pf, h.ui));
  SolutionRef s2 = pf.job().solution();
  const auto pfs = preflop_spot_list([&](const std::string& p) { return s2->line(p); });
  CHECK(pfs.size() == 2 && pfs[0].title == "SB first in" && pfs[1].title == "BB vs SB all-in");
  // Limp-raise lines have their own group and titles (heads-up 100bb: the SB limps, the BB raises 4x).
  Workspace hu(h.env(tmp / "lib3"), Settings{}, preflop_doc("hu_100bb", 10));
  CHECK(solve(hu, h.ui));
  SolutionRef s3 = hu.job().solution();
  const auto hus = preflop_spot_list([&](const std::string& p) { return s3->line(p); });
  auto find_in = [](const std::vector<SpotEntry>& v, const std::string& path) -> const SpotEntry* {
    for (const auto& e : v)
      if (e.path == path) return &e;
    return nullptr;
  };
  const SpotEntry* lr = find_in(hus, "C/R400");
  CHECK(lr && lr->title == "SB vs BB raise over limp" && lr->group == "Raised after a limp");
  const SpotEntry* lrr = find_in(hus, "C/R400/R1600");
  CHECK(lrr && lrr->title == "BB vs SB re-raise after limp" && lrr->group == "Raised after a limp");
  // The heads-up preset's button (SB) opens 2.5bb (user decision 2026-12-08); the 6-max presets keep SB 3bb.
  CHECK(find_in(hus, "R250") && find_in(hus, "R250")->title == "BB vs SB open" && !find_in(hus, "R300"));
  CHECK(find_preflop_preset("hu_100bb")->setup.sizes.sb_open == "2.5bb");
  CHECK(find_preflop_preset("6max_100bb")->setup.sizes.sb_open == "3bb");
  CHECK(find_preflop_preset("3max_100bb")->setup.sizes.sb_open == "3bb");
  // Push / fold 3-handed: the all-in and a call of it (the 3-way chart spot), as well as the plain spots.
  Workspace p3(h.env(tmp / "lib4"), Settings{}, preflop_doc("pf_3_10bb", 10));
  CHECK(solve(p3, h.ui));
  SolutionRef s4 = p3.job().solution();
  const auto p3s = preflop_spot_list([&](const std::string& p) { return s4->line(p); });
  const SpotEntry* oc = find_in(p3s, "A1000/C");
  CHECK(oc && oc->title == "BB vs BTN all-in, SB call");
  CHECK(p3s.size() == 6);
  CHECK(find_in(p3s, "A1000/F") && find_in(p3s, "A1000/F")->title == "BB vs BTN all-in");
  CHECK(find_in(p3s, "F/A1000") && find_in(p3s, "F/A1000")->title == "BB vs SB all-in");
  // The walk stays under its query cap at 10 seats (MC20b: 3,599 queries of 4,000 on the stub with sized
  // third-player raises; 1,337 with all-in only).
  PreflopSetup ten;
  ten.seats = 10;
  SpotDocument td = preflop_document(ten);
  td.targets->max_iterations = 5;
  td.targets->max_seconds = 0;
  Workspace w10(h.env(tmp / "lib5"), Settings{}, td);
  CHECK(solve(w10, h.ui));
  SolutionRef s10 = w10.job().solution();
  size_t queries = 0;
  const auto tens = preflop_spot_list([&](const std::string& p) {
    ++queries;
    return s10->line(p);
  });
  CHECK(tens.size() == 2668 && queries == 3599);
}

TEST(app_preflop_tab_model) {
  test::TempDir tmp("pf5");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, preflop_doc("6max_100bb", 10));
  PreflopTabModel m(w);
  CHECK(m.fields()[PreflopTabModel::kStack].text == "100");
  CHECK(m.fields()[PreflopTabModel::kOpen].text == "2.5bb");
  CHECK(m.preset_selected() == 0);
  CHECK(m.choice("pf.seats") == 4 && m.choice("pf.rake") == 0 && m.choice("pf.profile") == 0);
  CHECK(m.can_build());
  CHECK(m.seats_line() == "UTG 100bb · HJ 100bb · CO 100bb · BTN 100bb · SB 100bb · BB 100bb");
  CHECK(m.rule_lines().size() == 11 && m.rule_lines().front() == "Unopened, SB: fold, call, raise 3bb");
  CHECK(m.cap_line().find("max players postflop 2") != std::string::npos);
  // Stack: typing keeps a draft; Return commits one undo step.
  m.edit_field(PreflopTabModel::kStack, "40");
  CHECK(spot_of(w.document().doc().spot_json)["seats"][0]["stack"] == 10000);
  m.commit_field(PreflopTabModel::kStack);
  CHECK(spot_of(w.document().doc().spot_json)["seats"][0]["stack"] == 4000);
  CHECK(w.document().doc().name == "6-max 40bb, rake-free");
  CHECK(w.document().undo_stack().undo_title() == "Undo Edit Stack");
  CHECK(w.perform("edit.undo").ok());
  m.sync();
  CHECK(m.fields()[PreflopTabModel::kStack].text == "100");
  // An invalid size blocks Build and keeps the document.
  m.edit_field(PreflopTabModel::kOpen, "big");
  m.commit_field(PreflopTabModel::kOpen);
  CHECK(!m.can_build() && m.fields()[PreflopTabModel::kOpen].error);
  CHECK(m.blocked_text().starts_with("Open:"));
  m.edit_field(PreflopTabModel::kOpen, "2.2bb");
  m.commit_field(PreflopTabModel::kOpen);
  CHECK(m.can_build());
  CHECK(spot_of(w.document().doc().spot_json)["tree"]["preflop"][1]["raise"][0] == "2.2bb");
  // Seats, rake, profile, open limps, engine mode: one undo step each.
  m.set_choice("pf.seats", 0);
  CHECK(spot_of(w.document().doc().spot_json)["seats"].size() == 2);
  m.set_choice("pf.rake", 1);
  CHECK(spot_of(w.document().doc().spot_json)["game"]["rake"]["cap"] == 400);
  m.set_choice("pf.profile", 1);
  CHECK(!m.fields()[PreflopTabModel::kOpen].enabled);
  CHECK(spot_of(w.document().doc().spot_json)["tree"]["preflop"].size() == 1);
  m.set_flag("pf.open_limps", true);
  CHECK(spot_of(w.document().doc().spot_json)["tree"]["open_limps"] == true);
  m.set_choice("pf.mode", 2);
  CHECK(json::parse(w.document().doc().engine->options_json)["mode"] == "deterministic");
  // Calculation fields: targets in the engine's unit.
  m.edit_field(PreflopTabModel::kMaxIterations, "500");
  m.commit_field(PreflopTabModel::kMaxIterations);
  CHECK(w.go_targets().max_iterations == 500);
  m.edit_field(PreflopTabModel::kTarget, "5");
  m.commit_field(PreflopTabModel::kTarget);
  CHECK(w.go_targets().target_metric == 5);
  CHECK(m.target_label() == "Average positive regret (mbb/hand)");
  // Presets.
  m.load_preset(0);
  CHECK(m.preset_selected() == 0 && m.choice("pf.seats") == 4);
  // A custom rule list: shown, kept, seats locked.
  json c = spot_of(w.document().doc().spot_json);
  c["tree"]["preflop"][0]["raise"] = {"3bb", "4bb"};
  c["tree"]["preflop"][1]["note"] = "mine";  // MC20b: several sizes are the profile's; a note is not
  CHECK(w.edit_spot("Paste", c.dump()));
  m.sync();
  CHECK(m.choice("pf.profile") == 2 && !m.choice_enabled("pf.seats") && !m.custom_note().empty());
  CHECK(m.rule_lines().front() == "Unopened, SB: fold, call, raise 3bb / 4bb");
  // "max" (the largest legal raise: the all-in under no-limit; PL3r) reads as "all-in", like "allin".
  const std::vector<std::string> spelled_allin = m.rule_lines();
  int respelled = 0;
  for (auto& r : c["tree"]["preflop"])
    for (auto& a : r["allow"])
      if (a == "allin") a = "max", ++respelled;
  CHECK(respelled > 0);
  CHECK(w.edit_spot("Paste", c.dump()));
  m.sync();
  CHECK(m.rule_lines() == spelled_allin);
  CHECK(std::any_of(spelled_allin.begin(), spelled_allin.end(),
                    [](const std::string& l) { return l.find("all-in") != std::string::npos; }));
}

TEST(app_preflop_tab_keeps_what_the_setup_cannot_express) {
  // A file with unequal stacks, its own seat id, a leaf model, a chip scale of 200 per bb, an sb of 80 and a
  // key order of its own: a rake change rewrites game.rake only (in the file's chips), and so on per control.
  test::TempDir tmp("pf6");
  Harness h;
  nlohmann::ordered_json f = nlohmann::ordered_json::parse(
      test::read_text(test::source_path("schemas/examples/v2/6max_100bb.ispot")));
  nlohmann::ordered_json& sp = f.contains("spot") ? f["spot"] : f;
  sp["game"]["bb"] = 200;
  sp["game"]["sb"] = 80;
  for (auto& seat : sp["seats"]) seat["stack"] = 20000;
  sp["seats"][2]["stack"] = 8000;  // UTG 40bb
  sp["seats"][3]["id"] = "Alice";  // HJ
  sp["tree"]["leaf_model"] = "eqr";
  SpotDocument d = preflop_document(PreflopSetup{});
  d.spot_json = sp.dump();
  Workspace w(h.env(tmp / "lib"), Settings{}, d);
  PreflopTabModel m(w);
  CHECK(m.setup().bb == 200 && !m.setup().equal_stacks && !m.setup().plain_seats);
  CHECK(m.choice("pf.profile") == 0);  // the sizes are in bb and multiples: still the standard profile
  CHECK(!m.fields()[PreflopTabModel::kStack].enabled && !m.choice_enabled("pf.seats"));
  CHECK(m.custom_note().find("differ by seat") != std::string::npos);
  CHECK(m.custom_note().find("200 chips per big blind") != std::string::npos);
  m.set_choice("pf.rake", 1);
  nlohmann::ordered_json after = nlohmann::ordered_json::parse(w.document().doc().spot_json);
  CHECK(after["game"]["rake"]["pct"] == 5 && after["game"]["rake"]["cap"] == 800);  // 4bb at 200 chips per bb
  nlohmann::ordered_json want = sp;
  want["game"]["rake"] = after["game"]["rake"];
  CHECK(after == want);
  CHECK(after.dump() == want.dump());  // the key order too
  CHECK(m.choice("pf.rake") == 1);
  // Open limps: the tree's setting and the profile's iso-raise rule; nothing else.
  m.set_flag("pf.open_limps", true);
  after = nlohmann::ordered_json::parse(w.document().doc().spot_json);
  CHECK(after["tree"]["open_limps"] == true && after["tree"]["preflop"].size() == 8);
  CHECK(after["tree"]["preflop"][3]["raise"][0] == "3x+1bb/caller");
  CHECK(after["tree"]["leaf_model"] == "eqr" && after["seats"] == sp["seats"] && after["game"]["sb"] == 80);
  CHECK(m.flag("pf.open_limps") && m.choice("pf.profile") == 0);
  // A size edit rewrites the rules only.
  m.edit_field(PreflopTabModel::kOpen, "2.2bb");
  m.commit_field(PreflopTabModel::kOpen);
  after = nlohmann::ordered_json::parse(w.document().doc().spot_json);
  CHECK(after["tree"]["preflop"][1]["raise"][0] == "2.2bb" && after["seats"] == sp["seats"]);
  // The seat count of these seats cannot change: refused, the document unchanged.
  const std::string before = w.document().doc().spot_json;
  m.set_choice("pf.seats", 0);
  CHECK(w.document().doc().spot_json == before);
  // Equal stacks with a chip scale: the stack edit writes every seat in the file's chips, keeps the ids.
  json eq = spot_of(before);
  for (auto& seat : eq["seats"]) seat["stack"] = 20000;
  CHECK(w.edit_spot("Paste", eq.dump()));
  m.sync();
  CHECK(m.fields()[PreflopTabModel::kStack].enabled && m.fields()[PreflopTabModel::kStack].text == "100");
  m.edit_field(PreflopTabModel::kStack, "40.0025");  // 8000.5 chips at 200 per bb
  m.commit_field(PreflopTabModel::kStack);
  CHECK(m.fields()[PreflopTabModel::kStack].error &&
        m.fields()[PreflopTabModel::kStack].message.find("200 chips") != std::string::npos);
  m.edit_field(PreflopTabModel::kStack, "40");
  m.commit_field(PreflopTabModel::kStack);
  const json st = spot_of(w.document().doc().spot_json);
  CHECK(st["seats"][0]["stack"] == 8000 && st["seats"][3]["id"] == "Alice" &&
        st["tree"]["leaf_model"] == "eqr");
  // Chip sizes in the rules ("250c") are not the tab's to edit: the list is custom and kept.
  json chips = st;
  chips["tree"]["preflop"][1]["raise"] = {"500c"};
  const auto cs = preflop_setup_from_spot(chips.dump());
  CHECK(cs && cs->profile == PreflopProfile::kCustom);
}

TEST(app_preflop_tab_unreadable_spot) {
  // A heads-up postflop spot pasted into a preflop window: shown as unreadable, nothing rewrites it.
  test::TempDir tmp("pf7");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, preflop_doc("hu_100bb", 10));
  PreflopTabModel m(w);
  const std::string hu = default_spot_document().spot_json;
  CHECK(w.edit_spot("Paste", hu));
  m.sync();
  CHECK(!m.readable() && m.custom_note().find("not a preflop spot") != std::string::npos);
  CHECK(!m.choice_enabled("pf.rake") && !m.choice_enabled("pf.profile") && !m.choice_enabled("pf.seats"));
  CHECK(!m.fields()[PreflopTabModel::kStack].enabled && !m.fields()[PreflopTabModel::kOpen].enabled);
  CHECK(m.preset_selected() == -1 && m.rule_lines().empty() && m.choice("pf.profile") == 2);
  m.set_choice("pf.rake", 1);
  m.set_choice("pf.profile", 1);
  m.set_flag("pf.open_limps", true);
  m.edit_field(PreflopTabModel::kStack, "40");
  m.commit_field(PreflopTabModel::kStack);
  CHECK(w.document().doc().spot_json == hu);
  // A preset still replaces it (one undo step).
  m.load_preset(0);
  CHECK(m.readable() && w.preflop() && m.preset_selected() == 0);
}

TEST(app_preflop_open_limps_iso_raise) {
  // With open limps on, a seat facing a limp may iso-raise (spot_v2.md §5.4), not only fold, call or jam.
  test::TempDir tmp("pf8");
  Harness h;
  PreflopSetup s;
  s.open_limps = true;
  for (const auto& d : preflop_diagnostics(preflop_spot_json(s))) CHECK(d.severity < 2);
  SpotDocument doc = preflop_document(s);
  doc.targets->max_iterations = 5;
  doc.targets->max_seconds = 0;
  Workspace w(h.env(tmp / "lib"), Settings{}, doc);
  CHECK(solve(w, h.ui));
  const api::LineResult r = w.job().solution()->line("C");  // UTG limps: HJ to act
  CHECK(r.status.ok() && !r.nodes.empty() && r.nodes.back().actor == 3);
  bool raise = false;
  for (const auto& a : r.nodes.back().actions) raise |= a.kind == api::ActionKind::kRaise;
  CHECK(raise);
  // The pot breakdown at a preflop node counts the blinds as chips in front (no root baseline).
  const auto* snap = w.browser().snapshot();
  CHECK(snap && street_chips(snap->nav->line) == (std::vector<int64_t>{50, 100, 0, 0, 0, 0}));
}

// MC7b: "Play postflop" — the blueprint presets and the setup tab's flag write tree.postflop (the default menu)
// and the engine's default card abstraction; off pays flops at equity again; Undo takes either back.
TEST(app_preflop_postflop_option) {
  const PreflopPreset* bp = find_preflop_preset("6max_100bb_blueprint");
  CHECK(bp && bp->setup.postflop && bp->title == "6-max 100bb, with postflop, rake-free");
  CHECK(find_preflop_preset("hu_100bb_blueprint") != nullptr);
  if (!bp) return;
  const SpotDocument d = preflop_document(bp->setup);
  const json spot = spot_of(d.spot_json);
  CHECK(spot["tree"]["postflop"] == json::parse(default_postflop_json()));
  const json o = json::parse(d.engine->options_json);
  CHECK(o["abstraction"]["fingerprint"] == kDefaultAbstraction && o["buckets"]["river"] == 1000);
  CHECK(d.targets->max_seconds == 3600);
  // The shipped 6-max blueprint example has the same menu and abstraction.
  const json ex = json::parse(gs::app::read_file(test::source_path("schemas/examples/v2/6max_100bb_blueprint.ispot")).value());
  CHECK(ex["spot"]["tree"]["postflop"] == spot["tree"]["postflop"]);
  CHECK(ex["engine"]["options"]["abstraction"]["fingerprint"] == kDefaultAbstraction);
  // Read back: the default menu is not "custom"; another menu is kept verbatim through edits.
  auto back = preflop_setup_from_spot(d.spot_json);
  CHECK(back && back->postflop && back->custom_postflop_json.empty() && *back == bp->setup);
  json other = spot;
  other["tree"]["postflop"][0]["tree"]["sizes"]["flop"][0]["bet"] = "25";
  back = preflop_setup_from_spot(other.dump());
  CHECK(back && back->postflop && !back->custom_postflop_json.empty());
  PreflopSetup to = *back;
  to.rake = RakePreset::kLow;
  const auto patched = patch_preflop_spot(other.dump(), to);
  CHECK(patched && spot_of(*patched)["tree"]["postflop"] == other["tree"]["postflop"]);
  // Push/fold has no postflop: the profile change drops it.
  PreflopSetup pf = *back;
  pf.profile = PreflopProfile::kPushFold;
  const auto dropped = patch_preflop_spot(other.dump(), pf);
  CHECK(dropped && !spot_of(*dropped)["tree"].contains("postflop"));

  // The tab's flag.
  test::TempDir tmp("pf_post");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, preflop_doc("6max_100bb", 10));
  PreflopTabModel m(w);
  CHECK(!m.flag("pf.postflop") && m.choice_enabled("pf.postflop"));
  CHECK(m.cap_line().find("paid at its equity") != std::string::npos);
  m.set_flag("pf.postflop", true);
  CHECK(m.flag("pf.postflop"));
  CHECK(spot_of(w.document().doc().spot_json)["tree"]["postflop"] == json::parse(default_postflop_json()));
  CHECK(json::parse(w.document().doc().engine->options_json)["abstraction"]["fingerprint"] == kDefaultAbstraction);
  CHECK(w.document().doc().name == "6-max 100bb, with postflop, rake-free");
  CHECK(m.preset_selected() >= 0 && preflop_presets()[size_t(m.preset_selected())].key == "6max_100bb_blueprint");
  CHECK(m.cap_line().find("card buckets") != std::string::npos);
  CHECK(w.document().undo_stack().undo_title() == "Undo Play Postflop");
  CHECK(w.perform("edit.undo").ok());
  m.sync();
  CHECK(!m.flag("pf.postflop") && !spot_of(w.document().doc().spot_json)["tree"].contains("postflop"));
  CHECK(!json::parse(w.document().doc().engine->options_json).contains("abstraction"));
  // A blueprint preset over a plain document brings its engine options; push/fold turns the flag off.
  m.load_preset(size_t(std::find_if(preflop_presets().begin(), preflop_presets().end(),
                                    [](const PreflopPreset& p) { return p.key == "6max_100bb_blueprint"; }) -
                       preflop_presets().begin()));
  CHECK(m.flag("pf.postflop") && json::parse(w.document().doc().engine->options_json).contains("abstraction"));
  m.set_choice("pf.profile", 1);
  CHECK(!m.flag("pf.postflop") && !m.choice_enabled("pf.postflop"));
  CHECK(!json::parse(w.document().doc().engine->options_json).contains("abstraction"));
}

TEST(app_preflop_max_postflop_three_way) {
  test::TempDir tmp("pf_max3");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, preflop_doc("6max_100bb", 10));
  PreflopTabModel m(w);

  // Default 6-max starts at max_postflop_players = 2; choice is enabled on 3+ seats.
  CHECK(m.choice("pf.max_postflop") == 0 && m.choice_enabled("pf.max_postflop"));
  CHECK_EQ(m.choice_items("pf.max_postflop").size(), size_t(2));
  api::EngineOptions est_opts;
  est_opts.engine_id = "nlhe_mccfr";
  const api::Estimate est2 = api::estimate(w.document().doc().spot_json, est_opts);
  CHECK(est2.status.ok());

  // Switch to 3-way postflop: tree.max_postflop_players becomes 3, spot stays valid, tree grows.
  m.set_choice("pf.max_postflop", 1);
  CHECK(m.choice("pf.max_postflop") == 1 && m.setup().max_postflop_players == 3);
  CHECK(spot_of(w.document().doc().spot_json)["tree"]["max_postflop_players"] == 3);
  CHECK(m.cap_line().find("max players postflop 3") != std::string::npos);
  CHECK(m.can_build() && api::check_spot(w.document().doc().spot_json).status.ok());
  const api::Estimate est3 = api::estimate(w.document().doc().spot_json, est_opts);
  CHECK(est3.status.ok() && !est3.streets.empty() && !est2.streets.empty());
  if (!est3.streets.empty() && !est2.streets.empty()) {
    CHECK(est3.streets[0].decisions > est2.streets[0].decisions);
  }

  // Enabling abstracted postflop with max_postflop_players = 3 stays buildable (coarse 3-way postflop warning only).
  m.set_flag("pf.postflop", true);
  CHECK(m.flag("pf.postflop") && m.setup().max_postflop_players == 3);
  CHECK(m.can_build() && api::check_spot(w.document().doc().spot_json).status.ok());
  CHECK(m.postflop_note().find("3-way") != std::string::npos);
  CHECK(m.cap_line().find("3-way") != std::string::npos);

  // Switching to 2 seats (heads-up) clamps max_postflop_players back to 2 and disables the control.
  m.set_choice("pf.seats", 0);
  CHECK(m.setup().seats == 2 && m.setup().max_postflop_players == 2);
  CHECK(m.choice("pf.max_postflop") == 0 && !m.choice_enabled("pf.max_postflop"));

  // Undo restores 6-max with max_postflop_players = 3.
  CHECK(w.perform("edit.undo").ok());
  m.sync();
  CHECK(m.setup().seats == 6 && m.setup().max_postflop_players == 3 && m.choice("pf.max_postflop") == 1);
}
