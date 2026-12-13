// UA4 (docs/design/ua4.md; unified_app.md §3.1-§3.6, gui_contracts.md §4.21): 3-way postflop in the app.
// * The 3-way game: its spot helpers (read, patch), File ▸ New's default document, the setup tab model with undo.
// * The workspace: a 3-way document runs on nlhe_mccfr (whatever --engine forces), with the document's engine
//   options, a time stop by default and the sampled exploitability as its primary metric.
// * The live-seat adapter at three seats: the panels list the pot's three seats (NodeView::pot_seats, a subset of a
//   6-max blueprint's seats), a folded one marked; heads-up-only views say why they are off; Compare Nodes keeps
//   the seat numbers in a three-way pot.
// * End to end over the real engine (synthetic buckets): a small standalone 3-way flop solve browsed live and from
//   its saved file, and a three-handed blueprint's 3-way flop pot opened from a file.
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <vector>

#include "app/app_model.hpp"
#include "app/browser_model.hpp"
#include "app/compare_nodes.hpp"
#include "app/exact_solves.hpp"
#include "app/game_chooser.hpp"
#include "app/live_seats.hpp"
#include "app/preflop.hpp"
#include "app/three_way.hpp"
#include "app/views.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr size_t N = size_t(api::kNumCombos);

json spot_of(const std::string& text) {
  json j = json::parse(text);
  return j.contains("spot") && !j.contains("seats") ? j["spot"] : j;
}

json read_json(const std::string& rel) {
  std::ifstream f(test::source_path(rel));
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

struct Harness {
  ManualPoster ui;
  WorkspaceEnv env(const fs::path& root) {
    WorkspaceEnv e;
    e.engine_id = "hu_postflop_stub";
    e.force_engine_id = true;  // as the gate: --engine hu_postflop_stub
    e.post_to_ui = ui.poster();
    e.library_root = root;
    return e;
  }
};

bool run_until(Workspace& w, ManualPoster& ui, double seconds, const std::function<bool()>& pred) {
  return test::wait_until(seconds, [&] {
    ui.drain();
    w.tick();
    ui.drain();
    return pred();
  });
}

bool settle(Workspace& w, ManualPoster& ui) {
  return run_until(w, ui, 60, [&] { return w.browser().snapshot() && !w.browser().loading(); });
}

// Synthetic buckets (no abstraction file), few samples: seconds, not minutes.
constexpr const char* kSmallOpts =
    R"({"mode":"deterministic","traversals_per_iteration":1024,"batch":128,"seed":5,)"
    R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"value_deals":2048,"value_seconds":0,"metric_deals":2048})";

// The default 3-way game with narrow ranges (fast exact equity), the synthetic abstraction and a two-iteration stop.
SpotDocument small_three_way() {
  SpotDocument d = three_way_document();
  json s = spot_of(d.spot_json);
  s["seats"][0]["range"] = "TT+,AQs+,AK";
  s["seats"][1]["range"] = "88+,AJs+,KQs,AQo+";
  s["seats"][2]["range"] = "66+,ATs+,KJs+,QJs,AJo+,KQo";
  d.spot_json = s.dump();
  d.engine->options_json = kSmallOpts;
  d.targets->max_iterations = 2;
  d.targets->max_seconds = 0;
  return d;
}

// A 6-seat flop decision inside a pot of three (BB, CO and BTN, seats 1, 3 and 5; the others folded preflop): the
// shape a 6-max blueprint's three-handed flop has. `after_fold`: CO folded on the flop.
api::NodeView six_seat_three_way_pot(bool after_fold) {
  api::NodeView v;
  const char* names[] = {"UTG", "BB", "HJ", "CO", "SB", "BTN"};
  for (int s = 0; s < 6; ++s) v.seats.push_back({s, names[s], names[s]});
  v.pot_seats = {1, 3, 5};
  v.live_seats = after_fold ? api::I32Vec{1, 5} : api::I32Vec{1, 3, 5};
  v.flags.pot_players = 3;
  v.flags.abstracted = true;
  v.header.path = after_fold ? "F/F/R250/F/F/C/DQsJh2h/X/B200/F" : "F/F/R250/F/F/C/DQsJh2h";
  v.header.kind = api::NodeKind::kDecision;
  v.header.street = api::Street::kFlop;
  v.header.actor = 1;
  v.header.pot = 800;
  v.header.stacks = {10000, 9750, 10000, 9750, 9950, 9750};
  api::Action x, b;
  x.kind = api::ActionKind::kCheck;
  x.label = x.token = "X";
  b.kind = api::ActionKind::kBet;
  b.label = "Bet 400";
  b.token = "B400";
  v.header.actions = {x, b};
  v.reach.assign(6 * N, 0.5f);
  v.strategy.assign(2 * N, 0.5f);
  v.seat_combos = {0, 400, 0, 300, 0, 350};
  v.seat_ev = {0, 300, 0, 200, 0, 300};
  v.seat_equity = after_fold ? std::vector<double>{0, 0.55, 0, 0, 0, 0.45}
                             : std::vector<double>{0, 0.30, 0, 0.30, 0, 0.40};
  return v;
}

// From a node, the first action of `kind` (navigating by kinds keeps the test off token spellings).
std::string child_by_kind(api::Solution& s, const std::string& path, api::ActionKind kind) {
  api::NodeQuery q;
  q.path = path;
  q.fields = 0;
  const api::NavResult r = s.navigate(q);
  if (!r.status.ok()) return {};
  for (const auto& a : r.node.header.actions)
    if (a.kind == kind) return path.empty() || path == "-" ? a.token : path + "/" + a.token;
  return {};
}

}  // namespace

TEST(app_ua4_three_way_spot_helpers) {
  // File ▸ New's 3-way document: a valid three-seat flop spot on nlhe_mccfr, the default abstraction, a time stop.
  const SpotDocument d = three_way_document();
  CHECK(is_three_way_spot(d.spot_json) && !is_preflop_spot(d.spot_json));
  CHECK(game_kind_of_spot(d.spot_json) == GameKind::kThreeWayPostflop);
  const api::SpotCheck chk = api::check_spot(d.spot_json);
  if (!chk.status.ok()) std::fprintf(stderr, "check: %s\n", chk.status.message.c_str());
  CHECK(chk.status.ok());
  CHECK(d.engine && d.engine->engine_id == "nlhe_mccfr");
  CHECK(!blueprint_abstraction(d.engine->options_json).fingerprint.empty());
  CHECK(d.targets && d.targets->max_seconds > 0 && d.targets->target_metric == 0);
  CHECK(new_game_document(GameKind::kThreeWayPostflop).has_value());
  // HU and preflop spots are not 3-way; a spotdoc-wrapped one is.
  CHECK(!is_three_way_spot(default_spot_document().spot_json));
  CHECK(!is_three_way_spot(preflop_document(find_preflop_preset("6max_100bb")->setup).spot_json));
  CHECK(is_three_way_spot(json{{"schema", "gs.spotdoc/2"}, {"spot", spot_of(d.spot_json)}}.dump()));

  // Read: the seats, the pot, the menu (MID without an entry plays IP's sizes; the tab shows one menu).
  const ThreeWaySpot s = read_three_way_spot(d.spot_json);
  CHECK(s.readable && s.board == "QsJh2h" && s.pot == 900 && s.bb == 100);
  CHECK(s.ids[0] == "SB" && s.ids[2] == "BTN" && s.stacks[1] == 9000 && !s.ranges[2].empty());
  CHECK(s.menu_editable && s.bet[0] == "50" && s.raise[2] == "a" && s.raise_cap[0] == -1 && s.pio_syntax);
  CHECK(three_way_seat_label(s, 0) == "OOP (SB)" && three_way_seat_label(s, 1) == "MID (BB)");

  // Patches keep the rest; a fourth card moves the start to the turn.
  const auto turn = patch_three_way_board(d.spot_json, "QsJh2h 8d");
  CHECK(turn.has_value());
  CHECK(spot_of(*turn)["start"]["street"] == "turn" && spot_of(*turn)["start"]["board"] == "QsJh2h8d");
  CHECK(api::check_spot(*turn).status.ok());
  CHECK(!patch_three_way_board(d.spot_json, "Qs"));
  const auto stack = patch_three_way_stack(d.spot_json, 2, 4500);
  CHECK(stack && spot_of(*stack)["seats"][2]["stack"] == 4500 && spot_of(*stack)["seats"][0]["stack"] == 9000);
  const auto pot = patch_three_way_pot(d.spot_json, 1200);
  CHECK(pot && read_three_way_spot(*pot).pot == 1200);
  const auto range = patch_three_way_range(d.spot_json, 1, "QQ+");
  CHECK(range && read_three_way_spot(*range).ranges[1] == "QQ+");
  const auto menu = patch_three_way_menu(d.spot_json, {"33,75", "50", "75"}, {"3x", "a", ""}, {3, -1, 1});
  CHECK(menu.has_value());
  const ThreeWaySpot m = read_three_way_spot(*menu);
  CHECK(m.menu_editable && m.bet[0] == "33,75" && m.raise[0] == "3x" && m.raise[2].empty());
  CHECK(m.raise_cap == (std::array<int, 3>{3, -1, 1}));
  CHECK(api::check_spot(*menu).status.ok());
  // Not a 3-way spot: nothing is patched.
  CHECK(!patch_three_way_pot(default_spot_document().spot_json, 100));

  // A menu the tab cannot keep right is shown only: sizes by player, a donk size, an unknown tree key.
  json by_player = spot_of(d.spot_json);
  by_player["tree"]["sizes"]["flop"][1]["bet"] = "75";
  ThreeWaySpot r = read_three_way_spot(by_player.dump());
  CHECK(r.readable && !r.menu_editable && !r.menu_note.empty());
  CHECK(!patch_three_way_menu(by_player.dump(), r.bet, r.raise, r.raise_cap));
  json donk = spot_of(d.spot_json);
  donk["tree"]["sizes"]["turn_donk"] = json::array({{{"role", "OOP"}, {"bet", "33"}}});
  CHECK(!read_three_way_spot(donk.dump()).menu_editable);
  json other = spot_of(d.spot_json);
  other["tree"]["edits"] = json::array();
  CHECK(!read_three_way_spot(other.dump()).menu_editable);
  // A value of the wrong type is unreadable, never a throw.
  json bad = spot_of(d.spot_json);
  bad["seats"][0]["stack"] = "lots";
  CHECK(read_three_way_spot(bad.dump()).readable);  // read as 0 (check_spot reports it)
  bad["tree"]["raise_cap"] = "x";
  CHECK(!read_three_way_spot(bad.dump()).menu_editable);
}

TEST(app_ua4_workspace_routes_three_way) {
  test::TempDir tmp("ua4_ws");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, three_way_document());
  CHECK(w.three_way() && !w.preflop() && w.seat_count() == 3);
  // nlhe_mccfr whatever --engine forces; its own options (no HU backend keys); a time stop by default.
  CHECK(w.engine_id() == "nlhe_mccfr");
  const api::EngineOptions o = w.build_options();
  CHECK(o.engine_id == "nlhe_mccfr" && o.engine_json.find("backend") == std::string::npos);
  CHECK(o.engine_json.find("abstraction") != std::string::npos);
  CHECK(w.go_targets().max_seconds == 120 && w.go_targets().target_metric == 0);
  // The primary metric is the sampled exploitability in % pot (not the blueprint's mbb/hand).
  CHECK(w.job().primary_metric().id == "exploitability_pct" && w.job().primary_metric().unit == "% pot");
  // Heads-up documents keep theirs.
  Workspace hu(h.env(tmp / "lib2"), Settings{}, default_spot_document(test::source_path("schemas/examples")));
  CHECK(!hu.three_way() && hu.job().primary_metric().id == primary_metric_display(hu.engine_id()).id);
}

TEST(app_ua4_tab_model) {
  test::TempDir tmp("ua4_tab");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, three_way_document());
  ThreeWayTabModel m(w);
  using F = ThreeWayTabModel;
  CHECK(m.readable() && m.can_build());
  CHECK(m.fields()[F::kBoard].text == "QsJh2h" && m.fields()[F::kPot].text == "9");
  CHECK(m.fields()[F::kStack2].text == "90" && m.fields()[F::kStack2].label == "IP (BTN) stack");
  CHECK(m.fields()[F::kRange0].label == "OOP (SB) range" && !m.fields()[F::kRange0].text.empty());
  CHECK(m.fields()[F::kFlopBet].text == "50" && m.fields()[F::kRiverRaise].text == "a");
  CHECK(m.fields()[F::kBettingCap].text.empty() && m.fields()[F::kMaxSeconds].text == "120");
  CHECK(m.spot_line().find("SB 90bb") != std::string::npos && m.spot_line().find("(flop)") != std::string::npos);
  CHECK(m.metric().id == "exploitability_pct" && !m.capability_notes().empty());
  CHECK(m.engine_line().starts_with("nlhe_mccfr"));
  for (const auto& f : m.fields()) CHECK(f.enabled);

  // An invalid draft stays with its message and blocks Build; fixing it commits one undo step.
  m.edit_field(F::kRange1, "ZZ+");
  CHECK(m.fields()[F::kRange1].error && !m.can_build());
  CHECK(m.blocked_text().starts_with("MID (BB) range: "));
  m.commit_field(F::kRange1);
  CHECK(m.fields()[F::kRange1].text == "ZZ+" && !m.can_build());
  m.edit_field(F::kRange1, "QQ+, AKs");
  m.commit_field(F::kRange1);
  CHECK(m.can_build() && read_three_way_spot(w.document().doc().spot_json).ranges[1] == "QQ+, AKs");
  CHECK(w.document().undo_stack().undo_title() == "Undo Edit MID (BB) range");
  // The board: a turn card moves the start; a bad board is an error.
  m.edit_field(F::kBoard, "QsJh2h8d");
  m.commit_field(F::kBoard);
  CHECK(read_three_way_spot(w.document().doc().spot_json).board == "QsJh2h8d");
  CHECK(m.spot_line().find("(turn)") != std::string::npos);
  m.edit_field(F::kBoard, "QsQs2h");
  CHECK(m.fields()[F::kBoard].error);
  m.edit_field(F::kBoard, "QsJh2h");
  m.commit_field(F::kBoard);
  // Stacks and the pot in bb, whole chips.
  m.edit_field(F::kStack0, "45.5");
  m.commit_field(F::kStack0);
  CHECK(read_three_way_spot(w.document().doc().spot_json).stacks[0] == 4550);
  m.edit_field(F::kPot, "0");
  CHECK(m.fields()[F::kPot].error);
  m.edit_field(F::kPot, "12.005");
  CHECK(m.fields()[F::kPot].error);  // not a whole chip
  m.edit_field(F::kPot, "12");
  m.commit_field(F::kPot);
  CHECK(read_three_way_spot(w.document().doc().spot_json).pot == 1200);
  // The menu: one size list for every player; the betting cap.
  m.edit_field(F::kTurnBet, "33,75");
  m.commit_field(F::kTurnBet);
  m.edit_field(F::kBettingCap, "2");
  m.commit_field(F::kBettingCap);
  const ThreeWaySpot s = read_three_way_spot(w.document().doc().spot_json);
  CHECK(s.bet[1] == "33,75" && s.raise_cap == (std::array<int, 3>{1, 1, 1}));
  CHECK(m.fields()[F::kBettingCap].text == "2");
  m.edit_field(F::kFlopRaise, "3q");
  CHECK(m.fields()[F::kFlopRaise].error);
  m.edit_field(F::kFlopRaise, "a");
  m.commit_field(F::kFlopRaise);
  CHECK(m.can_build() && api::check_spot(w.document().doc().spot_json).status.ok());
  // Undo goes back field by field; the tab follows.
  CHECK(w.document().undo());
  m.sync();
  CHECK(m.fields()[F::kBettingCap].text.empty());
  // The calculation column: targets and threads in the document.
  m.edit_field(F::kMaxIterations, "25");
  m.commit_field(F::kMaxIterations);
  m.edit_field(F::kThreads, "2");
  m.commit_field(F::kThreads);
  CHECK(w.go_targets().max_iterations == 25 && w.document().doc().engine->threads == 2);
  CHECK(w.document().doc().engine->engine_id == "nlhe_mccfr");

  // Choices: the abstraction presets then "None" / the document's own; the engine mode.
  const auto items = m.choice_items("tw.abstraction");
  CHECK(items.size() == api::abstraction_presets().size());  // a preset is named: no extra item
  CHECK(m.choice("tw.mode") == 0);
  m.set_choice("tw.mode", 2);
  CHECK(m.choice("tw.mode") == 2 && w.document().doc().engine->options_json.find("deterministic") != std::string::npos);
  w.document().update("Use Synthetic", [](SpotDocument& d) { d.engine->options_json = kSmallOpts; });
  m.sync();
  CHECK(m.choice_items("tw.abstraction").back().starts_with("Synthetic (testing)"));
  CHECK(m.choice("tw.abstraction") == int(api::abstraction_presets().size()));
  CHECK(m.abstraction_state().label == "Synthetic");
  m.set_choice("tw.abstraction", 0);
  CHECK(blueprint_abstraction(w.document().doc().engine->options_json).preset == 0);
  CHECK(w.document().doc().engine->options_json.find("deterministic") != std::string::npos);  // the rest kept

  // Not a 3-way spot (pasted): everything spot-related is off, Build is blocked with the reason.
  w.document().update("Paste", [](SpotDocument& d) { d.spot_json = default_spot_document().spot_json; });
  m.sync();
  CHECK(!m.readable() && !m.can_build() && !m.fields()[F::kBoard].enabled && m.fields()[F::kMaxSeconds].enabled);
}

TEST(app_ua4_live_seat_adapter_three_seats) {
  // A 6-max blueprint's three-handed flop: the panels list the pot's three seats, in order, nothing else.
  const api::NodeView v = six_seat_three_way_pot(false);
  CHECK(three_way_pot(v) && !has_live_pair(v));
  CHECK(pot_seat_list(v) == (std::vector<int>{1, 3, 5}) && panel_seats(v) == (std::vector<int>{1, 3, 5}));
  CHECK(!folded_in_pot(v, 3) && !folded_in_pot(v, 0));
  CHECK(two_seat_view(v).seats.size() == 6);  // no two-seat form
  CHECK(node_badge(v) == "≈ abstracted · 3-way pot");
  CHECK(heads_up_only_suffix(v) == " (heads-up pots only)");
  CHECK(heads_up_only_reason(v, "Runouts").starts_with("Runouts is for heads-up pots"));
  CHECK(!exact_solve_applies(v));
  NumberFormat f;
  NodeValues nv = node_values(&v, f, 1, true);
  CHECK_EQ(nv.seats.size(), size_t(3));
  CHECK(nv.seats[0].name.find("BB") != std::string::npos && nv.seats[2].name.find("BTN") != std::string::npos);
  CHECK(nv.seats[0].acting && nv.seats[0].equity == "30.0%" && nv.seats[2].equity == "40.0%");
  CHECK(nv.strategy_note.starts_with("≈ abstracted · 3-way pot · strategy @ it"));  // the badge in the node panel
  // After a postflop fold: still the pot's three seats, the folded one marked (equity 0), no heads-up pair.
  const api::NodeView fv = six_seat_three_way_pot(true);
  CHECK(panel_seats(fv) == (std::vector<int>{1, 3, 5}) && folded_in_pot(fv, 3) && !folded_in_pot(fv, 5));
  CHECK(!has_live_pair(fv) && heads_up_only_reason(fv, "Runouts").find("folded hand") != std::string::npos);
  nv = node_values(&fv, f, 1, true);
  CHECK(nv.seats.size() == 3 && nv.seats[1].name.ends_with(" (folded)") && nv.seats[1].equity == "0.0%");
  // A file without pot_seats: a six-seat view lists every seat (MC14).
  api::NodeView old = six_seat_three_way_pot(false);
  old.pot_seats.clear();
  CHECK(panel_seats(old).size() == 6 && !folded_in_pot(old, 3));
  // Not a three-way pot: unchanged UA1 behaviour (a heads-up pair maps; the suffix and reason are empty).
  api::NodeView hu = six_seat_three_way_pot(false);
  hu.flags.pot_players = 2;
  hu.pot_seats.clear();
  hu.live_seats = {1, 5};
  CHECK(!three_way_pot(hu) && panel_seats(hu) == (std::vector<int>{1, 5}) && heads_up_only_suffix(hu).empty());
  CHECK(heads_up_only_reason(hu, "Runouts").empty());
  // Compare Nodes: a three-way pot keeps the solution's seat numbers on both sides, even against a mapped pair.
  CompareNodesModel cmp;
  cmp.set_nodes(v, v, "a", "b");
  CHECK(cmp.valid() && cmp.seat_labels().size() == 6);
  cmp.set_nodes(hu, hu, "a", "b");
  CHECK(cmp.seat_labels().size() == 2);  // UA1: the heads-up pair
  cmp.update_after(v, "c");
  CHECK(cmp.seat_labels().size() == 6);  // re-mapped: both sides keep their seat numbers
  // Review fix: a seat chosen in one form stays the same player when update_after() switches forms. IP of the
  // heads-up pair is BTN (seat 5); in the seat numbers it is seat 5, and back in the pair row 1 again.
  cmp.set_nodes(hu, hu, "a", "b");
  cmp.set_seat(1);
  CHECK(cmp.heading().find("BTN") != std::string::npos);
  cmp.update_after(v, "c");
  CHECK(cmp.seat() == 5 && cmp.heading().find("BTN") != std::string::npos);
  cmp.update_after(hu, "d");
  CHECK(cmp.seat() == 1 && cmp.heading().find("BTN") != std::string::npos);
  // A seat with no row in the pair (CO, seat 3) falls back to the actor; an unchanged form keeps the choice.
  cmp.update_after(v, "e");
  cmp.set_seat(3);
  cmp.update_after(v, "f");
  CHECK(cmp.seat() == 3);
  cmp.update_after(hu, "g");
  CHECK(cmp.seat() == -1);
}

TEST(app_ua4_standalone_solve_browse) {
  test::TempDir tmp("ua4_solve");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, small_three_way());
  CHECK(w.three_way() && w.engine_id() == "nlhe_mccfr");
  CHECK(w.perform("tree.build").ok());
  CHECK(run_until(w, h.ui, 60, [&] {
    return w.job().state() == api::JobState::kReady || w.job().state() == api::JobState::kFailed;
  }));
  if (w.job().state() != api::JobState::kReady) {
    std::fprintf(stderr, "build: %s\n", w.job().last_error().message.c_str());
    CHECK(false);
    return;
  }
  CHECK(w.perform("solver.go").ok());
  CHECK(run_until(w, h.ui, 120, [&] {
    return (w.job().state() == api::JobState::kFinished || w.job().state() == api::JobState::kFailed) &&
           w.browser().snapshot() && !w.browser().loading();
  }));
  CHECK(w.job().state() == api::JobState::kFinished);
  // The status line and stats show the sampled exploitability in % pot.
  CHECK(w.job().status_line().find("% pot") != std::string::npos);
  CHECK(!w.job().stats().exploitability.empty());
  const auto caps = w.capabilities();
  CHECK(caps && caps->multiway && caps->sampled && caps->card_abstraction && !caps->runouts && !caps->node_locking);
  // The root: three panels with 3-way equity adding up to 1, the badge, the heads-up-only views off with a reason.
  const auto* snap = w.browser().snapshot();
  CHECK(snap != nullptr);
  if (!snap) return;
  const api::NodeView& n = snap->node();
  CHECK(n.seats.size() == 3 && three_way_pot(n) && panel_seats(n) == (std::vector<int>{0, 1, 2}));
  CHECK(node_badge(n).find("≈ abstracted") != std::string::npos);
  CHECK(!w.supports_runouts());
  const auto lock = w.node_lock_access(n);
  CHECK(!lock.editable && lock.reason.find("3-way") != std::string::npos);
  CHECK(!exact_solve_applies(n));
  // `n` lives in the root's snapshot, which the view change below replaces (and frees): keep what is needed later.
  std::string path = n.header.path == "-" ? std::string() : n.header.path;
  // The Equity view asks for the 3-way equity (the GUI's graph and explorer ask for it in every view).
  {
    auto v = w.browser().view();
    v.mode = ViewMode::kEquity;
    w.browser().set_view(v);
    CHECK(settle(w, h.ui));
  }
  const api::NodeView& ne = w.browser().snapshot()->node();
  CHECK(!ne.equity.empty());
  NumberFormat f;
  const NodeValues nv = node_values(&ne, f, ne.header.actor, true);
  CHECK_EQ(nv.seats.size(), size_t(3));
  for (const auto& sv : nv.seats) CHECK(!sv.equity.empty() && !sv.combos.empty());
  CHECK(nv.seats[0].name.starts_with("OOP"));
  CHECK(ne.seat_equity.size() == 3);
  if (ne.seat_equity.size() == 3) CHECK_NEAR(ne.seat_equity[0] + ne.seat_equity[1] + ne.seat_equity[2], 1.0, 1e-3);
  // Down the tree: OOP checks, MID bets, IP folds; the folded seat stays listed, marked.
  auto take = [&](api::ActionKind k) {
    const auto* s = w.browser().snapshot();
    for (const auto& a : s->node().header.actions)
      if (a.kind == k) {
        path = path.empty() ? a.token : path + "/" + a.token;
        w.browser().go_to(path);
        return settle(w, h.ui);
      }
    return false;
  };
  CHECK(take(api::ActionKind::kCheck) && take(api::ActionKind::kBet) && take(api::ActionKind::kFold));
  const api::NodeView& after = w.browser().snapshot()->node();
  CHECK(after.live_seats.size() == 2 && three_way_pot(after) && panel_seats(after).size() == 3);
  CHECK(folded_in_pot(after, 2) && heads_up_only_suffix(after) == " (heads-up pots only)");
  CHECK(!w.supports_runouts());
  // Review fix: OOP folds too: a fold terminal with one seat left browses again (as in MC14), in the Equity view
  // (which asks for the 3-way equity: there is no showdown there, so none comes back).
  CHECK(take(api::ActionKind::kFold));
  {
    const api::NodeView& ff = w.browser().snapshot()->node();
    if (!ff.status.ok()) std::fprintf(stderr, "fold-fold: %s\n", ff.status.message.c_str());
    CHECK(ff.status.ok() && ff.header.kind == api::NodeKind::kTerminalFold);
    CHECK(ff.live_seats == (api::I32Vec{1}) && panel_seats(ff).size() == 3 && folded_in_pot(ff, 0));
    CHECK(ff.equity.empty() && ff.seat_equity.empty());
    SolutionRef src = w.browser().source();
    CHECK(bool(src));
    if (src)
      for (const uint32_t fields : {0u, uint32_t(api::kStrategy), uint32_t(api::kEquity | api::kMatchups | api::kValues)}) {
        api::NodeQuery q;
        q.path = path;
        q.fields = fields;
        const api::NavResult r = src->navigate(q);
        CHECK(r.status.ok() && r.node.header.kind == api::NodeKind::kTerminalFold && r.node.live_seats.size() == 1);
      }
  }

  // Saved and opened again: a browse window of the same 3-way game.
  const fs::path file = tmp / "three_way.isol";
  CHECK(w.job().save_solution(file, api::SaveMode::kStandard).ok());
  CHECK(run_until(w, h.ui, 60, [&] { return !w.job().saving() && w.job().last_save().has_value(); }));
  const bool saved = w.job().last_save() && w.job().last_save()->status.ok();
  if (!saved && w.job().last_save()) std::fprintf(stderr, "save: %s\n", w.job().last_save()->status.message.c_str());
  CHECK(saved);
  if (!saved) return;
  Workspace b(h.env(tmp / "lib3"), Settings{}, SpotDocument{});
  CHECK(b.open_solution(file).ok());
  CHECK(run_until(b, h.ui, 60, [&] { return b.loader().phase() == SolutionLoader::Phase::kOpen; }));
  CHECK(settle(b, h.ui));
  CHECK(b.browse_mode() && b.three_way() && b.seat_count() == 3);
  const api::NodeView& bn = b.browser().snapshot()->node();
  CHECK(bn.seats.size() == 3 && panel_seats(bn).size() == 3 && !bn.strategy.empty());
  CHECK(!b.supports_runouts() && !b.node_lock_access(bn).editable);
}

TEST(app_ua4_blueprint_three_way_pot) {
  // A three-handed blueprint (SB, BB, BTN at 20bb, the 6-max rules, heads-up and coarse three-way postflop entries)
  // on synthetic buckets, two iterations, saved and opened; its 3-way flop browses with three panels.
  test::TempDir tmp("ua4_bp");
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  s["seats"] = json::array({{{"id", "SB"}, {"stack", 2000}}, {{"id", "BB"}, {"stack", 2000}},
                            {{"id", "BTN"}, {"stack", 2000}}});
  s["start"] = {{"street", "preflop"}};
  json hu = read_json("schemas/examples/v2/hu_100bb_blueprint.ispot")["spot"]["tree"]["postflop"][0];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : hu["tree"]["sizes"][st]) {
      r["bet"] = std::string(st) == "flop" ? "50" : "75";
      r["raise"] = "3x";
    }
  hu["tree"]["raise_cap"] = {1, 1, 1};
  hu["when"]["players"] = 2;
  json t3 = {{"kind", "sizes"}, {"syntax", "engine"}};
  for (const char* st : {"flop", "turn", "river"})
    t3["sizes"][st] = {{{"role", "OOP"}, {"bet", "50%"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "50%"}, {"raise", "a"}}};
  s["tree"] = {{"kind", "rules"},
               {"max_postflop_players", 3},
               {"preflop", read_json("schemas/examples/v2/6max_100bb.ispot")["spot"]["tree"]["preflop"]},
               {"postflop", json::array({hu, {{"when", {{"players", 3}}}, {"tree", t3}}})}};
  const std::string opts =
      R"({"mode":"deterministic","traversals_per_iteration":2048,"batch":128,"seed":5,)"
      R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"buckets":{"flop":8,"turn":8,"river":8},)"
      R"("value_deals":1024,"metric_deals":1024,"showdown":"dealt"})";
  api::Status st;
  JobRef job(api::job_create("nlhe_mccfr", st), gs_api_job_release);
  CHECK(bool(job));
  if (!job) return;
  CHECK(job->build(s.dump(), {"nlhe_mccfr", 2, api::Performance::kBalanced, opts}).ok());
  auto wait_for = [&](api::JobState want) {
    api::Progress p = job->progress(0);
    for (int i = 0; i < 1200 && p.state != want && p.state != api::JobState::kFailed; ++i)
      p = job->wait_progress(p.seq, 100, 0);
    return p;
  };
  api::Progress p = wait_for(api::JobState::kReady);
  if (p.state != api::JobState::kReady) std::fprintf(stderr, "build: %s\n", p.error.message.c_str());
  CHECK(p.state == api::JobState::kReady);
  if (p.state != api::JobState::kReady) return;
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 2;
  CHECK(job->go(t).ok());
  CHECK(wait_for(api::JobState::kFinished).state == api::JobState::kFinished);
  const fs::path file = tmp / "bp3.isol";
  CHECK(job->save(file.string(), api::SaveMode::kStandard).status.ok());

  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, SpotDocument{});
  CHECK(w.open_solution(file).ok());
  CHECK(run_until(w, h.ui, 60, [&] { return w.loader().phase() == SolutionLoader::Phase::kOpen; }));
  CHECK(settle(w, h.ui));
  CHECK(w.preflop() && !w.three_way() && w.seat_count() == 3);
  // BTN raises, SB and BB call: a flop three-handed.
  SolutionRef sol = w.browser().source();
  CHECK(bool(sol));
  if (!sol) return;
  std::string path = child_by_kind(*sol, "", api::ActionKind::kRaise);
  path = child_by_kind(*sol, path, api::ActionKind::kCall);
  path = child_by_kind(*sol, path, api::ActionKind::kCall);
  CHECK(!path.empty());
  if (path.empty()) return;
  const std::string flop = path + "/DQsJh2h";
  {
    auto v = w.browser().view();
    v.mode = ViewMode::kEquity;  // the panels' 3-way equity
    w.browser().set_view(v);
  }
  w.browser().go_to(flop);
  CHECK(settle(w, h.ui));
  const api::NodeView& n = w.browser().snapshot()->node();
  if (!n.status.ok()) std::fprintf(stderr, "flop %s: %s\n", flop.c_str(), n.status.message.c_str());
  CHECK(n.status.ok() && n.flags.pot_players == 3 && n.flags.abstracted);
  CHECK(three_way_pot(n) && n.pot_seats.size() == 3 && panel_seats(n).size() == 3);
  CHECK(node_badge(n).find("≈ abstracted") != std::string::npos && node_badge(n).find("3-way pot") != std::string::npos);
  CHECK(!w.supports_runouts() && !exact_solve_applies(n));
  CHECK(heads_up_only_suffix(n) == " (heads-up pots only)");
  NumberFormat f;
  const NodeValues nv = node_values(&n, f, n.header.actor, true);
  CHECK_EQ(nv.seats.size(), size_t(3));
  for (const auto& sv : nv.seats) CHECK(!sv.equity.empty());
  const auto lock = w.node_lock_access(n);
  CHECK(!lock.editable && !lock.reason.empty());
  // Review fix: two seats fold in the 3-way pot: the fold terminal with one seat left browses (as in MC14).
  std::string ff = child_by_kind(*sol, flop, api::ActionKind::kCheck);
  ff = child_by_kind(*sol, ff, api::ActionKind::kBet);
  ff = child_by_kind(*sol, ff, api::ActionKind::kFold);
  ff = child_by_kind(*sol, ff, api::ActionKind::kFold);
  CHECK(!ff.empty());
  if (ff.empty()) return;
  w.browser().go_to(ff);
  CHECK(settle(w, h.ui));
  const api::NodeView& fn = w.browser().snapshot()->node();
  if (!fn.status.ok()) std::fprintf(stderr, "fold-fold %s: %s\n", ff.c_str(), fn.status.message.c_str());
  CHECK(fn.status.ok() && fn.header.kind == api::NodeKind::kTerminalFold && fn.live_seats.size() == 1);
  CHECK(fn.pot_seats == n.pot_seats && panel_seats(fn).size() == 3);
}

TEST(app_ua4_three_way_exact_mw3_solve_browse_and_save) {
  test::TempDir tmp("ua4_mw3");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, three_way_document());
  ThreeWayTabModel m(w);
  using F = ThreeWayTabModel;

  // Starts on abstracted nlhe_mccfr; switching "tw.engine" to 1 picks exact mw3_postflop.
  CHECK(!m.is_exact_engine() && m.choice("tw.engine") == 0);
  CHECK_EQ(m.choice_items("tw.engine").size(), size_t(2));
  m.set_choice("tw.engine", 1);
  CHECK(m.is_exact_engine() && m.choice("tw.engine") == 1 && w.engine_id() == "mw3_postflop");
  CHECK(m.engine_line().starts_with("mw3_postflop"));
  CHECK(m.metric().exploitability && m.metric().id == "exploitability_pct" &&
        m.metric().label == "Mean best-response gain");
  CHECK(m.abstraction_state().label.empty());

  // Toggling c16 storage and isomorphism updates options JSON and live RAM estimate.
  const api::Estimate est_f32 = api::estimate(w.document().doc().spot_json, w.build_options());
  CHECK(est_f32.status.ok());
  CHECK(m.choice("tw.storage") == 0 && m.choice("tw.isomorphism") == 0);
  m.set_choice("tw.storage", 1);
  CHECK(m.choice("tw.storage") == 1 &&
        w.document().doc().engine->options_json.find("\"compressed_16bit\":true") != std::string::npos);
  const api::Estimate est_c16 = api::estimate(w.document().doc().spot_json, w.build_options());
  CHECK(est_c16.status.ok() && est_c16.bytes < est_f32.bytes);
  m.set_choice("tw.isomorphism", 1);
  CHECK(m.choice("tw.isomorphism") == 1 &&
        w.document().doc().engine->options_json.find("\"isomorphism\":false") != std::string::npos);
  m.set_choice("tw.isomorphism", 0);
  CHECK(m.choice("tw.isomorphism") == 0);

  // Switch to a small 3-way river spot and solve end-to-end through Workspace + BrowserModel.
  m.edit_field(F::kBoard, "QsJh2h7c4d");
  m.commit_field(F::kBoard);
  m.edit_field(F::kRange0, "AA,KK,QQ,AKs");
  m.commit_field(F::kRange0);
  m.edit_field(F::kRange1, "JJ,TT,99,AQs");
  m.commit_field(F::kRange1);
  m.edit_field(F::kRange2, "88,77,AJs,KQs");
  m.commit_field(F::kRange2);
  m.edit_field(F::kMaxIterations, "30");
  m.commit_field(F::kMaxIterations);
  m.edit_field(F::kTarget, "0");
  m.commit_field(F::kTarget);
  CHECK(m.can_build() && w.engine_id() == "mw3_postflop");

  const auto rows = m.tree_rows();
  CHECK(rows.size() >= 2 && rows[0].value == "mw3_postflop" && rows[1].value.find("RAM") != std::string::npos);

  CHECK(w.perform("tree.build").ok());
  CHECK(run_until(w, h.ui, 60, [&] {
    return w.job().state() == api::JobState::kReady || w.job().state() == api::JobState::kFailed;
  }));
  if (w.job().state() != api::JobState::kReady) {
    std::fprintf(stderr, "mw3 build: %s\n", w.job().last_error().message.c_str());
    CHECK(false);
    return;
  }
  CHECK(w.perform("solver.go").ok());
  CHECK(run_until(w, h.ui, 60, [&] {
    return (w.job().state() == api::JobState::kFinished || w.job().state() == api::JobState::kFailed) &&
           w.browser().snapshot() && !w.browser().loading();
  }));
  CHECK(w.job().state() == api::JobState::kFinished);
  CHECK(w.job().status_line().find("% pot") != std::string::npos);

  const auto caps = w.capabilities();
  CHECK(caps && caps->multiway && !caps->sampled && !caps->card_abstraction && caps->exact_values);
  const api::NodeView& n = w.browser().snapshot()->node();
  CHECK(n.seats.size() == 3 && three_way_pot(n) && !n.flags.abstracted && !n.values_estimated);
  CHECK(node_badge(n) == "3-way pot");
  CHECK(!n.strategy.empty() && !w.supports_runouts());

  // Navigate one step down the tree.
  std::string path;
  for (const auto& a : n.header.actions) {
    if (a.kind == api::ActionKind::kCheck) {
      path = a.token;
      break;
    }
  }
  CHECK(!path.empty());
  w.browser().go_to(path);
  CHECK(settle(w, h.ui));
  CHECK(w.browser().snapshot()->node().status.ok());

  // Save as Standard .isol and reopen in a fresh browse Workspace.
  const fs::path file = tmp / "three_way_exact.isol";
  CHECK(w.job().save_solution(file, api::SaveMode::kStandard).ok());
  CHECK(run_until(w, h.ui, 60, [&] { return !w.job().saving() && w.job().last_save().has_value(); }));
  CHECK(w.job().last_save() && w.job().last_save()->status.ok());

  Workspace b(h.env(tmp / "lib2"), Settings{}, SpotDocument{});
  CHECK(b.open_solution(file).ok());
  CHECK(run_until(b, h.ui, 60, [&] { return b.loader().phase() == SolutionLoader::Phase::kOpen; }));
  CHECK(settle(b, h.ui));
  CHECK(b.browse_mode() && b.three_way() && b.seat_count() == 3);
  const api::NodeView& bn = b.browser().snapshot()->node();
  CHECK(bn.seats.size() == 3 && !bn.flags.abstracted && !bn.strategy.empty());
  CHECK(node_badge(bn) == "3-way pot");
}
