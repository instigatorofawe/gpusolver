// UA3 (docs/design/unified_app.md §3.6, docs/design/ua3.md): one way to start any solve, in the app core.
// * File ▸ New's games (preflop / blueprint first, then heads-up postflop; the 3-way game behind its UA4 switch), the
//   chooser's selection and keys, and the untitled document each game starts with (a valid spot).
// * The kind used last, stored with the window state (state.json "files.last_new_game") and read back.
// * The launch plan: files, links and a restored session skip the chooser; --no-restore and --new-game are
//   deterministic; otherwise the chooser with the last kind preselected.
// * The preflop setup tab's Postflop section: the menu read from tree.postflop, edits of the sizes and the raise cap
//   written to the spot JSON (both roles, every pot type, nothing else touched, one undo step each), menus it only
//   shows, the abstraction preset in the engine options and its cache state (missing / cached / building).
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>

#include "app/file_io.hpp"
#include "app/game_chooser.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/ui_state.hpp"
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

struct Harness {
  ManualPoster ui;
  WorkspaceEnv env(const fs::path& root) {
    WorkspaceEnv e;
    e.engine_id = "hu_postflop_stub";
    e.force_engine_id = true;
    e.post_to_ui = ui.poster();
    e.library_root = root;
    return e;
  }
};

json spot_of(const std::string& text) {
  json j = json::parse(text);
  return j.contains("spot") ? j["spot"] : j;
}

// GPUSOLVER_ABS_DIR for one scope (the abstraction cache the state reads), restored after.
class ScopedAbsDir {
 public:
  explicit ScopedAbsDir(const fs::path& dir) {
    if (const char* v = std::getenv("GPUSOLVER_ABS_DIR")) old_ = v;
    ::setenv("GPUSOLVER_ABS_DIR", dir.c_str(), 1);
  }
  ~ScopedAbsDir() {
    if (old_)
      ::setenv("GPUSOLVER_ABS_DIR", old_->c_str(), 1);
    else
      ::unsetenv("GPUSOLVER_ABS_DIR");
  }

 private:
  std::optional<std::string> old_;
};

size_t preset_index(const std::string& id) {
  const auto p = api::abstraction_presets();
  for (size_t i = 0; i < p.size(); ++i)
    if (p[i].id == id) return i;
  return p.size();
}

}  // namespace

TEST(app_ua3_game_catalog_and_chooser) {
  // The catalogue: the game first, preflop / blueprint before heads-up postflop; UA4's 3-way game is there but hidden.
  const auto all = game_catalog();
  CHECK(all.size() == 3);
  CHECK(all[0].kind == GameKind::kPreflop && all[0].title == "NLHE preflop / blueprint");
  CHECK(all[1].kind == GameKind::kHeadsUpPostflop && all[1].title == "NLHE heads-up postflop");
  CHECK(all[2].kind == GameKind::kThreeWayPostflop && all[2].feature == Feature::kThreeWayPostflop);
  CHECK(all[0].detail.find("postflop on or off") != std::string_view::npos);
  CHECK(all[1].detail == "Board, ranges, tree");
  const auto offered = available_games();
  CHECK(offered.size() == 2 && offered[0].kind == GameKind::kPreflop && offered[1].kind == GameKind::kHeadsUpPostflop);
  CHECK(!game_offered(GameKind::kThreeWayPostflop) && !new_game_document(GameKind::kThreeWayPostflop));
  {
    // The extension point: the switch shows the row; its document comes with UA4.
    ScopedFeatureOverride on(Feature::kThreeWayPostflop, true);
    CHECK(available_games().size() == 3 && game_offered(GameKind::kThreeWayPostflop));
    GameChooser c(GameKind::kThreeWayPostflop);
    CHECK(c.rows().size() == 3 && c.selected_kind() == GameKind::kThreeWayPostflop);
  }
  // Keys (stored and named by --new-game).
  CHECK(game_key(GameKind::kPreflop) == "preflop" && game_key(GameKind::kHeadsUpPostflop) == "hu_postflop");
  CHECK(find_game("hu") && find_game("hu")->kind == GameKind::kHeadsUpPostflop);
  CHECK(find_game("blueprint") && find_game("blueprint")->kind == GameKind::kPreflop);
  CHECK(!find_game("plo"));

  // The chooser: the preselection, the arrow keys (clamped), clicks, a kind not offered.
  GameChooser c(GameKind::kPreflop);
  CHECK(c.rows().size() == 2 && c.selected() == 0 && c.selected_kind() == GameKind::kPreflop);
  c.move(1);
  CHECK(c.selected_kind() == GameKind::kHeadsUpPostflop);
  c.move(5);
  CHECK(c.selected() == 1);
  c.move(-7);
  CHECK(c.selected() == 0);
  CHECK(c.select(1) && c.selected_kind() == GameKind::kHeadsUpPostflop);
  CHECK(!c.select(2) && !c.select(-1) && c.selected() == 1);
  CHECK(!c.select(GameKind::kThreeWayPostflop) && c.selected() == 1);
  GameChooser d(GameKind::kThreeWayPostflop);  // hidden: the default instead
  CHECK(d.selected_kind() == kDefaultGame && kDefaultGame == GameKind::kHeadsUpPostflop);
  CHECK(!c.message().empty() && c.title() == "New");
}

TEST(app_ua3_new_game_documents) {
  // Each game in File ▸ New builds a valid spot of its kind.
  const fs::path templates = test::source_path("schemas/examples");
  for (const auto& g : available_games()) {
    const auto doc = new_game_document(g.kind, templates);
    CHECK(doc.has_value());
    if (!doc) continue;
    CHECK(game_kind_of_spot(doc->spot_json) == g.kind);
    const api::SpotCheck chk = api::check_spot(doc->spot_json);
    if (!chk.status.ok()) std::cerr << "  " << g.key << ": " << chk.status.message << "\n";
    CHECK(chk.status.ok());
    if (g.kind == GameKind::kPreflop) {
      CHECK(is_preflop_spot(doc->spot_json) && spot_seat_count(doc->spot_json) == 6);
      for (const auto& dg : preflop_diagnostics(doc->spot_json)) CHECK(dg.severity < 2);
      CHECK(doc->engine && doc->targets && doc->name == preflop_presets().front().title);
    } else {
      CHECK(!is_preflop_spot(doc->spot_json) && spot_seat_count(doc->spot_json) == 2);
      CHECK(doc->spot_json == default_spot_document(templates).spot_json);
    }
  }
  // A blueprint preset (postflop on) is the same game and a valid spot too.
  const SpotDocument bp = preflop_document(find_preflop_preset("hu_100bb_blueprint")->setup);
  CHECK(game_kind_of_spot(bp.spot_json) == GameKind::kPreflop && api::check_spot(bp.spot_json).status.ok());
  // A 3-way postflop spot is UA4's kind; HU and spotdoc-wrapped spots answer by their seats.
  json three = spot_of(default_spot_document(templates).spot_json);
  three["seats"].push_back(three["seats"][1]);
  three["seats"][2]["id"] = "BTN";
  CHECK(game_kind_of_spot(three.dump()) == GameKind::kThreeWayPostflop);
  CHECK(game_kind_of_spot(json{{"schema", "gs.spotdoc/2"}, {"spot", spot_of(bp.spot_json)}}.dump()) ==
        GameKind::kPreflop);
}

TEST(app_ua3_last_game_persistence) {
  test::TempDir tmp("ua3_state");
  const fs::path file = tmp / "state.json";
  {
    UiStateStore s(file);
    CHECK(s.load());
    CHECK(!last_game(s));  // a first launch: none
    set_last_game(s, GameKind::kPreflop);
    CHECK(s.dirty() && s.last_new_game() == "preflop");
    s.set_frame("spot", {10, 20, 800, 600});
    CHECK(s.save());
  }
  // Stored with the window state, under "files".
  const json j = json::parse(read_file(file).value());
  CHECK(j["files"]["last_new_game"] == "preflop" && j["windows"].contains("spot"));
  {
    UiStateStore s(file);  // the next launch
    CHECK(s.load());
    CHECK(last_game(s) == GameKind::kPreflop && s.frame("spot").has_value());
    set_last_game(s, GameKind::kHeadsUpPostflop);
    CHECK(s.save());
  }
  {
    UiStateStore s(file);
    CHECK(s.load() && last_game(s) == GameKind::kHeadsUpPostflop);
    // A key from a newer build, or UA4's game while it is hidden: no preselection (the default applies).
    s.set_last_new_game("plo_postflop");
    CHECK(!last_game(s));
    s.set_last_new_game("3way_postflop");
    CHECK(!last_game(s));
    {
      ScopedFeatureOverride on(Feature::kThreeWayPostflop, true);
      CHECK(last_game(s) == GameKind::kThreeWayPostflop);
    }
    s.set_last_new_game("");
    CHECK(s.save());
  }
  // A state file without the key (older builds) loads, and an empty key is not written.
  const json k = json::parse(read_file(file).value());
  CHECK(!k.contains("files"));
  UiStateStore s(file);
  CHECK(s.load() && !last_game(s));
}

TEST(app_ua3_plan_launch) {
  using K = GameKind;
  auto plan = [](bool files, bool restored, bool restore_state, std::optional<K> forced, std::optional<K> last) {
    LaunchInputs in;
    in.files_or_urls = files;
    in.restored = restored;
    in.restore_state = restore_state;
    in.forced = forced;
    in.last = last;
    return plan_launch(in);
  };
  // Files, links and a restored session: unchanged, nothing else opens.
  CHECK(!plan(true, false, true, std::nullopt, K::kPreflop).untitled);
  CHECK(!plan(false, true, true, std::nullopt, K::kPreflop).untitled);
  CHECK(!plan(true, false, false, K::kPreflop, std::nullopt).untitled);
  // Nothing to reopen: the chooser over an untitled window of the last kind (the default on a first launch).
  LaunchPlan p = plan(false, false, true, std::nullopt, std::nullopt);
  CHECK(p.untitled && p.chooser && p.kind == K::kHeadsUpPostflop);
  p = plan(false, false, true, std::nullopt, K::kPreflop);
  CHECK(p.untitled && p.chooser && p.kind == K::kPreflop);
  // --no-restore (smoke, e2e, perf, scripts): the deterministic default, no chooser, whatever was used last.
  p = plan(false, false, false, std::nullopt, K::kPreflop);
  CHECK(p.untitled && !p.chooser && p.kind == K::kHeadsUpPostflop);
  // --new-game names the kind: that window, no chooser.
  p = plan(false, false, false, K::kPreflop, std::nullopt);
  CHECK(p.untitled && !p.chooser && p.kind == K::kPreflop);
  p = plan(false, false, true, K::kHeadsUpPostflop, K::kPreflop);
  CHECK(p.untitled && !p.chooser && p.kind == K::kHeadsUpPostflop);
  // A kind that is not offered falls back.
  p = plan(false, false, true, K::kThreeWayPostflop, K::kThreeWayPostflop);
  CHECK(p.untitled && p.chooser && p.kind == K::kHeadsUpPostflop);
}

TEST(app_ua3_postflop_menu_helpers) {
  CHECK(raise_cap_text({2, 2, 2}) == "2" && raise_cap_text({-1, -1, -1}).empty());
  CHECK(raise_cap_text({1, 2, -1}) == "1 / 2 / -");
  CHECK(parse_raise_cap("3") == (std::array<int, 3>{3, 3, 3}));
  CHECK(parse_raise_cap(" 1 / 2/3 ") == (std::array<int, 3>{1, 2, 3}));
  CHECK(parse_raise_cap("1,-,0") == (std::array<int, 3>{1, -1, 0}));
  CHECK(parse_raise_cap("") == (std::array<int, 3>{-1, -1, -1}));
  std::string err;
  CHECK(!parse_raise_cap("1/2", &err) && !err.empty());
  CHECK(!parse_raise_cap("x") && !parse_raise_cap("21") && !parse_raise_cap("1.5"));

  const SpotDocument plain = preflop_document(find_preflop_preset("6max_100bb")->setup);
  CHECK(!postflop_menu(plain.spot_json));  // flops paid at equity
  const SpotDocument bp = preflop_document(find_preflop_preset("6max_100bb_blueprint")->setup);
  const auto m = postflop_menu(bp.spot_json);
  CHECK(m && m->editable && m->pio_syntax && m->note.empty());
  if (!m) return;
  CHECK(m->bet == (std::array<std::string, 3>{"33,75", "50,100", "50,100"}));
  CHECK(m->raise == (std::array<std::string, 3>{"3x", "3x", "3x"}));
  CHECK(m->raise_cap == (std::array<int, 3>{2, 2, 2}));
  // Within a gs.spotdoc/2 too.
  const std::string doc = json{{"schema", "gs.spotdoc/2"}, {"spot", spot_of(bp.spot_json)}}.dump();
  CHECK(postflop_menu(doc) == m);
  PostflopMenu to = *m;
  to.bet[0] = "50";
  to.raise_cap = {1, 2, 3};
  const auto patched = patch_postflop_menu(doc, to);
  CHECK(patched.has_value());
  if (patched) {
    const json p = json::parse(*patched);
    CHECK(p["schema"] == "gs.spotdoc/2");
    CHECK(postflop_menu(*patched) == to);
    json want = spot_of(bp.spot_json);
    for (json& e : want["tree"]["postflop"][0]["tree"]["sizes"]["flop"]) e["bet"] = "50";
    want["tree"]["postflop"][0]["tree"]["raise_cap"] = {1, 2, 3};
    CHECK(p["spot"] == want);
  }
  to.bet[1] = "abc";  // not the grammar
  CHECK(!patch_postflop_menu(bp.spot_json, to));

  // Menus the section only shows: sizes by role, two pot types with different menus, a donk size.
  json s = spot_of(bp.spot_json);
  s["tree"]["postflop"][0]["tree"]["sizes"]["turn"][1]["bet"] = "75";
  auto shown = postflop_menu(s.dump());
  CHECK(shown && !shown->editable && shown->note.find("differ by role") != std::string::npos);
  CHECK(shown && shown->bet[1] == "50,100");  // the first role's
  CHECK(!patch_postflop_menu(s.dump(), *m));
  s = spot_of(bp.spot_json);
  json second = s["tree"]["postflop"][0];
  second["when"]["pot_type"] = {"3bp"};
  second["tree"]["sizes"]["flop"][0]["bet"] = second["tree"]["sizes"]["flop"][1]["bet"] = "25";
  s["tree"]["postflop"].push_back(second);
  shown = postflop_menu(s.dump());
  CHECK(shown && !shown->editable && shown->note.find("different menus") != std::string::npos);
  // The same menu for two pot types stays editable, and an edit reaches both.
  s = spot_of(bp.spot_json);
  s["tree"]["postflop"].push_back(s["tree"]["postflop"][0]);
  shown = postflop_menu(s.dump());
  CHECK(shown && shown->editable);
  if (shown) {
    PostflopMenu t = *shown;
    t.raise[2] = "2.5x";
    const auto two = patch_postflop_menu(s.dump(), t);
    CHECK(two && spot_of(*two)["tree"]["postflop"][1]["tree"]["sizes"]["river"][0]["raise"] == "2.5x");
  }

  // Abstraction presets in the engine options.
  const auto presets = api::abstraction_presets();
  CHECK(presets.size() == 7 && presets[0].id == "bringup" && presets[1].id == "default" &&
        presets.back().id == "b20000");
  CHECK(presets[1].fingerprint == kDefaultAbstraction);
  for (const auto& p : presets) CHECK(p.fingerprint.size() == 71 && p.buckets >= 200);
  CHECK(abstraction_preset_title(presets[0]) == "Bring-up: 200 buckets a street");
  CHECK(abstraction_preset_title(presets[1]) == "Default: 1,000 buckets a street");
  CHECK(abstraction_preset_title(presets[3]) == "Ladder: 2,000 buckets a street");
  const BlueprintAbstraction b = blueprint_abstraction(bp.engine->options_json);
  CHECK(b.fingerprint == kDefaultAbstraction && b.preset == 1 && b.buckets[2] == 1000);
  const std::string o = with_abstraction_preset(bp.engine->options_json, preset_index("b5000"));
  const json oj = json::parse(o);
  CHECK(oj["buckets"]["flop"] == 5000 && oj["abstraction"]["fingerprint"] == presets[preset_index("b5000")].fingerprint);
  CHECK(oj["abstraction"]["file_hint"] == presets[preset_index("b5000")].fingerprint.substr(7) + ".gsabs");
  CHECK(blueprint_abstraction(o).preset == int(preset_index("b5000")));
  CHECK(with_abstraction_preset(o, 99) == o);
  CHECK(blueprint_abstraction(R"({"abstraction":{"fingerprint":"synthetic:mod:8,8,8"}})").preset == -1);
}

TEST(app_ua3_postflop_section) {
  test::TempDir tmp("ua3_post");
  Harness h;
  Workspace w(h.env(tmp / "lib"), Settings{}, preflop_document(find_preflop_preset("6max_100bb")->setup));
  PreflopTabModel m(w);
  using F = PreflopTabModel;
  // Off: the section says what on means; its fields are empty and disabled; no abstraction state.
  CHECK(!m.flag("pf.postflop") && !m.postflop_menu() && !m.postflop_editable());
  CHECK(m.postflop_note().find("paid at its equity") != std::string::npos);
  for (int i = F::kPostflopFlopBet; i <= F::kPostflopRaiseCap; ++i)
    CHECK(!m.fields()[size_t(i)].enabled && m.fields()[size_t(i)].text.empty());
  CHECK(!m.choice_enabled("pf.abstraction") && m.abstraction_state().label.empty());

  // On: the default menu in the fields.
  m.set_flag("pf.postflop", true);
  CHECK(m.postflop_editable());
  CHECK(m.fields()[F::kPostflopFlopBet].text == "33,75" && m.fields()[F::kPostflopFlopRaise].text == "3x");
  CHECK(m.fields()[F::kPostflopTurnBet].text == "50,100" && m.fields()[F::kPostflopRiverBet].text == "50,100");
  CHECK(m.fields()[F::kPostflopRaiseCap].text == "2");
  for (int i = F::kPostflopFlopBet; i <= F::kPostflopRaiseCap; ++i) CHECK(m.fields()[size_t(i)].enabled);
  CHECK(m.postflop_note().find("both players") != std::string::npos);

  // An edit of the flop bets: the spot's every flop entry (both roles), nothing else; one undo step.
  const json before = spot_of(w.document().doc().spot_json);
  m.edit_field(F::kPostflopFlopBet, " 50 ");
  m.commit_field(F::kPostflopFlopBet);
  json after = spot_of(w.document().doc().spot_json);
  json want = before;
  for (json& e : want["tree"]["postflop"][0]["tree"]["sizes"]["flop"]) e["bet"] = "50";
  CHECK(after == want);
  CHECK(m.fields()[F::kPostflopFlopBet].text == "50");
  CHECK(w.document().undo_stack().undo_title() == "Undo Edit Postflop Flop bets");
  CHECK(m.flag("pf.postflop") && m.preset_selected() < 0);  // a custom menu: no preset matches
  CHECK(w.document().doc().name == "6-max 100bb, with postflop, rake-free");
  // The raise cap per street, then none.
  m.edit_field(F::kPostflopRaiseCap, "1/2/3");
  m.commit_field(F::kPostflopRaiseCap);
  after = spot_of(w.document().doc().spot_json);
  CHECK(after["tree"]["postflop"][0]["tree"]["raise_cap"] == json::array({1, 2, 3}));
  CHECK(m.fields()[F::kPostflopRaiseCap].text == "1 / 2 / 3");
  m.edit_field(F::kPostflopRaiseCap, "");
  m.commit_field(F::kPostflopRaiseCap);
  CHECK(!spot_of(w.document().doc().spot_json)["tree"]["postflop"][0]["tree"].contains("raise_cap"));
  // A raise size in the grammar; an invalid one stays a draft with its message and blocks Build.
  m.edit_field(F::kPostflopRiverRaise, "2.5x");
  m.commit_field(F::kPostflopRiverRaise);
  CHECK(spot_of(w.document().doc().spot_json)["tree"]["postflop"][0]["tree"]["sizes"]["river"][1]["raise"] == "2.5x");
  const std::string good = w.document().doc().spot_json;
  m.edit_field(F::kPostflopTurnBet, "50,zz");
  m.commit_field(F::kPostflopTurnBet);
  CHECK(m.fields()[F::kPostflopTurnBet].error && !m.fields()[F::kPostflopTurnBet].message.empty());
  CHECK(!m.can_build() && m.blocked_text().find("Turn bets") != std::string::npos);
  CHECK(w.document().doc().spot_json == good);
  // Turning postflop off drops the draft (it would block Build unseen); Undo brings the section back.
  m.set_flag("pf.postflop", false);
  CHECK(m.can_build() && !spot_of(w.document().doc().spot_json)["tree"].contains("postflop"));
  CHECK(w.perform("edit.undo").ok());
  m.sync();
  CHECK(m.flag("pf.postflop") && m.fields()[F::kPostflopRiverRaise].text == "2.5x" && m.can_build());
  // Undo of each edit, back to the default menu.
  for (int k = 0; k < 4; ++k) CHECK(w.perform("edit.undo").ok());
  m.sync();
  CHECK(spot_of(w.document().doc().spot_json) == before && m.preset_selected() >= 0);

  // The abstraction preset: the default, the list (bring-up, default, the ladder), a change in the engine options.
  CHECK(m.choice_enabled("pf.abstraction"));
  const auto items = m.choice_items("pf.abstraction");
  CHECK(items.size() == 7 && items[0].starts_with("Bring-up") && items[1].starts_with("Default"));
  CHECK(m.choice("pf.abstraction") == 1);
  m.set_choice("pf.abstraction", int(preset_index("bringup")));
  json o = json::parse(w.document().doc().engine->options_json);
  CHECK(o["abstraction"]["fingerprint"] == api::abstraction_presets()[0].fingerprint && o["buckets"]["turn"] == 200);
  CHECK(m.choice("pf.abstraction") == 0 && w.document().undo_stack().undo_title() == "Undo Change Card Abstraction");
  CHECK(spot_of(w.document().doc().spot_json) == before);  // the spot is not touched

  // Its state in the cache (GPUSOLVER_ABS_DIR): missing, building while a fresh marker is there, cached.
  {
    const fs::path cache = tmp / "abs";
    fs::create_directories(cache);
    ScopedAbsDir env(cache);
    auto st = m.abstraction_state();
    CHECK(st.state == api::AbstractionFileState::kMissing && st.label == "Missing");
    CHECK(st.detail.find("gsabs build --preset bringup") != std::string::npos);
    const fs::path marker = cache / "bringup.gsabs-building";
    std::ofstream(marker) << "gsabs build --preset bringup\n";
    st = m.abstraction_state();
    CHECK(st.state == api::AbstractionFileState::kBuilding && st.label == "Building");
    // A stale marker (a build that died) ages out.
    fs::last_write_time(marker, fs::file_time_type::clock::now() - std::chrono::hours(2));
    CHECK(m.abstraction_state().state == api::AbstractionFileState::kMissing);
    fs::remove(marker);
    const fs::path file = cache / (api::abstraction_presets()[0].fingerprint.substr(7) + ".gsabs");
    std::ofstream(file) << "x";
    st = m.abstraction_state();
    CHECK(st.state == api::AbstractionFileState::kCached && st.label == "Cached" && st.detail == file.string());
    // The API's view of a malformed fingerprint: no file to look for.
    const api::AbstractionCacheEntry bad = api::abstraction_cache_entry("sha256:nothex", "");
    CHECK(bad.state == api::AbstractionFileState::kMissing && bad.path.empty());
  }
  // A synthetic abstraction (tests, the gate): its own item, nothing to build.
  CHECK(w.document().update("x", [](SpotDocument& d) {
    json oo = json::parse(d.engine->options_json);
    oo["abstraction"] = {{"fingerprint", "synthetic:mod:8,8,8"}};
    oo["buckets"] = {{"flop", 8}, {"turn", 8}, {"river", 8}};
    d.engine->options_json = oo.dump();
  }));
  m.sync();
  CHECK(m.choice_items("pf.abstraction").size() == 8 && m.choice("pf.abstraction") == 7);
  CHECK(m.choice_items("pf.abstraction").back() == "Synthetic (testing): 8 buckets a street");
  CHECK(m.abstraction_state().label == "Synthetic");
  m.set_choice("pf.abstraction", 7);  // choosing it again changes nothing
  CHECK(json::parse(w.document().doc().engine->options_json)["buckets"]["flop"] == 8);

  // A menu the section only shows: disabled fields, the note; push/fold has no postflop.
  CHECK(w.document().update("y", [](SpotDocument& d) {
    json s = json::parse(d.spot_json);
    json& sp = s.contains("spot") ? s["spot"] : s;
    sp["tree"]["postflop"][0]["tree"]["sizes"]["flop"][0]["bet"] = "25";
    d.spot_json = s.dump();
  }));
  m.sync();
  CHECK(!m.postflop_editable() && m.postflop_note().find("differ by role") != std::string::npos);
  CHECK(!m.fields()[F::kPostflopFlopBet].enabled && m.fields()[F::kPostflopFlopBet].text == "25");
  m.set_choice("pf.profile", 1);
  CHECK(!m.choice_enabled("pf.abstraction") && m.postflop_note().find("Push / fold") != std::string::npos);
}
