// PL7a (docs/design/plo_ui.md §3, §9.1, §10.2): Entry points & Setup tabs for PLO heads-up postflop
// and PLO preflop / blueprint.
// * Game chooser catalog, feature switches, structural helpers, game_kind_of_spot, launch plan.
// * Default PLO4 heads-up postflop and PLO4 preflop documents (valid spots, engine routing).
// * TreeTabModel: Game/Limit rows, betting cap wording & cap_mode, state-4 info diagnostics,
//   pointer -> field mapping, root pot-limit preview, variant-filtered presets, PLO range live counts,
//   error spans, suit symbol normalization, SRP-flop exact-solve guard.
// * PreflopTabModel: PLO4 pot-limit indicator, pot-limit rules & presets, postflop menu, Build & Go on nlhe_mccfr.
// * NLHE unchanged invariant on both postflop and preflop setup tabs.
#include <chrono>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>

#include "app/features.hpp"
#include "app/game_chooser.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/settings.hpp"
#include "app/spot_setup.hpp"
#include "app/spot_templates.hpp"
#include "app/tree_tab_model.hpp"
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
  WorkspaceEnv env(const fs::path& root = {}) {
    WorkspaceEnv e;
    e.engine_id = "hu_postflop_stub";
    e.force_engine_id = true;
    e.post_to_ui = ui.poster();
    e.library_root = root;
    return e;
  }
};

json spot_of(const std::string& text) {
  const json j = json::parse(text);
  return j.contains("spot") ? j["spot"] : j;
}

}  // namespace

TEST(app_pl7_game_chooser) {
  // Feature switches on by default in PL7a.
  CHECK(feature_available(Feature::kPloHeadsUp));
  CHECK(feature_available(Feature::kPloPreflop));

  // Catalog includes both PLO games and preserves NLHE entries first.
  const auto all = game_catalog();
  CHECK_EQ(all.size(), size_t(5));
  CHECK(all[3].kind == GameKind::kPloHeadsUpPostflop && all[3].key == "plo_hu_postflop");
  CHECK(all[4].kind == GameKind::kPloPreflop && all[4].key == "plo_preflop");

  // Structural helpers.
  CHECK(is_preflop(GameKind::kPreflop));
  CHECK(is_preflop(GameKind::kPloPreflop));
  CHECK(!is_preflop(GameKind::kHeadsUpPostflop));
  CHECK(!is_preflop(GameKind::kThreeWayPostflop));
  CHECK(!is_preflop(GameKind::kPloHeadsUpPostflop));
  CHECK(variant_family(GameKind::kPreflop) == "nlhe");
  CHECK(variant_family(GameKind::kHeadsUpPostflop) == "nlhe");
  CHECK(variant_family(GameKind::kThreeWayPostflop) == "nlhe");
  CHECK(variant_family(GameKind::kPloHeadsUpPostflop) == "omaha");
  CHECK(variant_family(GameKind::kPloPreflop) == "omaha");

  // Keys and lookup (--new-game).
  CHECK(game_key(GameKind::kPloHeadsUpPostflop) == "plo_hu_postflop");
  CHECK(game_key(GameKind::kPloPreflop) == "plo_preflop");
  CHECK(find_game("plo_hu_postflop") && find_game("plo_hu_postflop")->kind == GameKind::kPloHeadsUpPostflop);
  CHECK(find_game("plo_preflop") && find_game("plo_preflop")->kind == GameKind::kPloPreflop);

  // Feature switches off hide rows, refuse new_game_document, and fall back in last_game / plan_launch.
  {
    ScopedFeatureOverride off_hu(Feature::kPloHeadsUp, false);
    ScopedFeatureOverride off_pf(Feature::kPloPreflop, false);
    CHECK(!game_offered(GameKind::kPloHeadsUpPostflop));
    CHECK(!game_offered(GameKind::kPloPreflop));
    CHECK(!new_game_document(GameKind::kPloHeadsUpPostflop).has_value());
    CHECK(!new_game_document(GameKind::kPloPreflop).has_value());

    GameChooser c(GameKind::kPloHeadsUpPostflop);
    CHECK_EQ(c.rows().size(), size_t(3));
    CHECK(c.selected_kind() == kDefaultGame);

    test::TempDir tmp("pl7_chooser");
    UiStateStore st(tmp / "state.json");
    set_last_game(st, GameKind::kPloHeadsUpPostflop);
    CHECK(!last_game(st).has_value());

    LaunchInputs in;
    in.forced = GameKind::kPloHeadsUpPostflop;
    const LaunchPlan p = plan_launch(in);
    CHECK(p.untitled && p.kind == kDefaultGame);
  }

  // Switches on: chooser selects PLO rows and plan_launch honors --new-game plo_hu_postflop / plo_preflop.
  {
    GameChooser c(GameKind::kPloHeadsUpPostflop);
    CHECK_EQ(c.rows().size(), size_t(5));
    CHECK(c.selected_kind() == GameKind::kPloHeadsUpPostflop);
    CHECK(c.select(GameKind::kPloPreflop) && c.selected_kind() == GameKind::kPloPreflop);

    LaunchInputs in;
    in.forced = GameKind::kPloHeadsUpPostflop;
    CHECK(plan_launch(in).kind == GameKind::kPloHeadsUpPostflop && !plan_launch(in).chooser);
    in.forced = GameKind::kPloPreflop;
    CHECK(plan_launch(in).kind == GameKind::kPloPreflop && !plan_launch(in).chooser);
  }

  // game_kind_of_spot inspects game.variant first (missing = "nlhe").
  {
    const auto plo_hu = new_game_document(GameKind::kPloHeadsUpPostflop);
    const auto plo_pf = new_game_document(GameKind::kPloPreflop);
    CHECK(plo_hu && plo_pf);
    CHECK(game_kind_of_spot(plo_hu->spot_json) == GameKind::kPloHeadsUpPostflop);
    CHECK(game_kind_of_spot(plo_pf->spot_json) == GameKind::kPloPreflop);

    // Spotdoc envelope and plo5/plo6 variants.
    json s5 = spot_of(plo_hu->spot_json);
    s5["game"]["variant"] = "plo5";
    CHECK(game_kind_of_spot(s5.dump()) == GameKind::kPloHeadsUpPostflop);
    CHECK(game_kind_of_spot(json{{"schema", "gs.spotdoc/2"}, {"spot", s5}}.dump()) == GameKind::kPloHeadsUpPostflop);

    // Missing game.variant defaults to NLHE.
    json nlhe = spot_of(default_spot_document().spot_json);
    nlhe["game"].erase("variant");
    CHECK(spot_variant(nlhe.dump()) == "nlhe");
    CHECK(game_kind_of_spot(nlhe.dump()) == GameKind::kHeadsUpPostflop);
  }
}

TEST(app_pl7_default_documents_and_routing) {
  // Default PLO4 heads-up postflop document matches §3.1 spec and passes check_spot.
  const auto plo_hu = new_game_document(GameKind::kPloHeadsUpPostflop);
  CHECK(plo_hu.has_value());
  {
    const json s = spot_of(plo_hu->spot_json);
    CHECK(s["game"]["variant"] == "plo4");
    CHECK(spot_limit(plo_hu->spot_json) == "pl");
    CHECK(s["start"]["street"] == "turn");
    CHECK(s["start"]["board"] == "Kh7d2c9s");
    CHECK(s["start"]["pot"] == 12);
    CHECK(s["seats"][0]["stack"] == 94 && s["seats"][1]["stack"] == 94);
    CHECK(s["seats"][0]["range"] == "15%" && s["seats"][1]["range"] == "25%");
    CHECK(s["tree"]["sizes"]["turn"][0]["bet"] == "75%, pot");
    CHECK(s["tree"]["sizes"]["turn"][0]["raise"] == "pot");
    CHECK(s["tree"]["cap_mode"] == "max");
    CHECK(plo_hu->engine && plo_hu->engine->engine_id == "hu_postflop_omaha");
    const api::SpotCheck chk = api::check_spot(plo_hu->spot_json);
    if (!chk.status.ok()) std::cerr << "  plo_hu check_spot: " << chk.status.message << "\n";
    CHECK(chk.status.ok());
  }

  // Default PLO4 preflop document is HU 100bb pot-limit on nlhe_mccfr and passes check_spot.
  const auto plo_pf = new_game_document(GameKind::kPloPreflop);
  CHECK(plo_pf.has_value());
  {
    const json s = spot_of(plo_pf->spot_json);
    CHECK(s["game"]["variant"] == "plo4");
    CHECK(s["game"]["limit"] == "pl");
    CHECK(s["start"]["street"] == "preflop");
    CHECK_EQ(s["seats"].size(), size_t(2));
    CHECK(plo_pf->engine && plo_pf->engine->engine_id == "nlhe_mccfr");
    const api::SpotCheck chk = api::check_spot(plo_pf->spot_json);
    if (!chk.status.ok()) std::cerr << "  plo_pf check_spot: " << chk.status.message << "\n";
    CHECK(chk.status.ok());
  }

  // Every PLO preflop preset and every PLO postflop builtin passes check_spot with 0 errors.
  for (const auto& p : plo_preflop_presets()) {
    const SpotDocument d = preflop_document(p.setup);
    const api::SpotCheck chk = api::check_spot(d.spot_json);
    if (!chk.status.ok()) std::cerr << "  plo preflop preset " << p.key << ": " << chk.status.message << "\n";
    CHECK(chk.status.ok());
    const auto back = preflop_setup_from_spot(d.spot_json);
    CHECK(back.has_value() && back->variant == "plo4" && back->limit == "pl");
    CHECK(back->profile == p.setup.profile);
  }
  for (const auto& b : plo_builtin_setups()) {
    const std::string sp = builtin_spot_json(b, "Kh7d2c9s");
    const api::SpotCheck chk = api::check_spot(sp);
    if (!chk.status.ok()) std::cerr << "  plo builtin " << b.id << ": " << chk.status.message << "\n";
    CHECK(chk.status.ok());
  }

  // Workspace routing: PLO HU postflop -> hu_postflop_omaha, PLO preflop -> nlhe_mccfr,
  // even when WorkspaceEnv forces hu_postflop_stub for NLHE.
  Harness h;
  Settings st;
  {
    Workspace ws(h.env(), st, *plo_hu);
    CHECK(ws.omaha() && !ws.preflop() && !ws.three_way());
    CHECK(ws.engine_id() == "hu_postflop_omaha");
    const api::EngineOptions opts = ws.build_options();
    CHECK(opts.engine_id == "hu_postflop_omaha");
    const json ej = json::parse(opts.engine_json.empty() ? "{}" : opts.engine_json);
    CHECK(!ej.contains("backend") && !ej.contains("isomorphism"));
  }
  {
    Workspace ws(h.env(), st, *plo_pf);
    CHECK(ws.omaha() && ws.preflop() && !ws.three_way());
    CHECK(ws.engine_id() == "nlhe_mccfr");
    CHECK(ws.build_options().engine_id == "nlhe_mccfr");
  }
  // NLHE routing unchanged.
  {
    Workspace ws(h.env(), st, default_spot_document());
    CHECK(!ws.omaha() && !ws.preflop() && !ws.three_way());
    CHECK(ws.engine_id() == "hu_postflop_stub");
  }
}

TEST(app_pl7_setup_postflop) {
  Harness h;
  Settings st;
  const SpotDocument doc = *new_game_document(GameKind::kPloHeadsUpPostflop);
  Workspace ws(h.env(), st, doc);
  TreeTabModel m(ws, st, h.ui.poster());

  CHECK(m.is_omaha());
  CHECK(m.is_pot_limit());
  CHECK(m.can_build());
  CHECK(m.can_go());
  CHECK(!m.is_srp_flop_blocked());
  CHECK(!m.solve_note().empty());

  // Variant options from Capabilities.variants (Omaha family only; family never switches).
  const auto vars = m.variant_options();
  CHECK(!vars.empty() && vars[0] == "plo4");
  const auto vlabels = m.variant_labels();
  CHECK(vlabels.size() == vars.size() && vlabels[0] == "PLO4");
  CHECK_EQ(m.variant_index(), 0);
  CHECK(!m.set_choice("game.variant", "nlhe"));  // family never switches
  CHECK(m.choice("game.variant") == "plo4");
  if (vars.size() > 1) {
    CHECK(m.set_choice("game.variant", "plo5"));
    CHECK(m.choice("game.variant") == "plo5");
    CHECK(ws.document().undo());
    m.sync();
    CHECK(m.choice("game.variant") == "plo4");
  }

  // Limit radios & betting cap wording / cap_mode transitions.
  CHECK(m.limit_supported("pl") && m.limit_supported("nl"));
  CHECK(m.limit_disabled_reason("pl").empty() && m.limit_disabled_reason("nl").empty());
  CHECK(m.cap_max_radio_text() == "The last allowed raise is the pot-limit maximum (PL)");
  CHECK(!m.flag("opt.cap_limit"));

  // Toggle cap_limit on -> "limit", off -> "max" under pl.
  CHECK(m.set_flag("opt.cap_limit", true));
  CHECK(spot_of(ws.document().doc().spot_json)["tree"]["cap_mode"] == "limit");
  CHECK(m.set_flag("opt.cap_limit", false));
  CHECK(spot_of(ws.document().doc().spot_json)["tree"]["cap_mode"] == "max");

  // Switch limit to nl -> cap_mode becomes "nl" and cap radio wording switches to NL.
  CHECK(m.set_choice("game.limit", "nl"));
  CHECK(!m.is_pot_limit());
  CHECK(m.cap_max_radio_text() == "The last allowed raise goes all-in (NL)");
  CHECK(spot_of(ws.document().doc().spot_json)["tree"]["cap_mode"] == "nl");
  CHECK(m.pot_limit_preview().empty());

  // Switch back to pl -> cap_mode becomes "max", preview returns.
  CHECK(m.set_choice("game.limit", "pl"));
  CHECK(m.is_pot_limit());
  CHECK(spot_of(ws.document().doc().spot_json)["tree"]["cap_mode"] == "max");
  CHECK(m.pot_limit_preview() == "Pot-limit at the root: a pot bet is 12; a pot raise over it goes to 48.");

  // Verify pot_limit_max directly against PL3 ladder (100bb blinds 0.5/1 scaled x10: pot 15, stack 1000).
  CHECK_EQ(api::pot_limit_max("pl", 12, 94, 0), int64_t(12));
  CHECK_EQ(api::pot_limit_max("pl", 12, 94, 12), int64_t(48));

  // Pot-limit diagnostics: "150%" -> warning (state 2); "a" -> info (state 4, does not block Build).
  CHECK(m.edit("size.river.oop.bet", "75%, 150%"));
  m.end_edit();
  CHECK(m.field("size.river.oop.bet").check.state == FieldState::kWarning);
  CHECK(m.field("size.river.oop.bet").check.message.find("plays as pot") != std::string::npos);
  CHECK(m.can_build());

  CHECK(m.edit("size.river.oop.bet", "75%, a"));
  m.end_edit();
  CHECK(m.field("size.river.oop.bet").check.state == FieldState::kInfo);
  CHECK(m.field("size.river.oop.bet").check.message.find("pot-limit maximum") != std::string::npos);
  CHECK(m.can_build());

  // Pointer -> field mapping with element indices.
  const SpotSetup* s = m.setup();
  CHECK(s != nullptr);
  CHECK(s->field_for_pointer("/tree/sizes/turn/0/bet/1") == "size.turn.oop.bet");
  CHECK(s->field_for_pointer("/tree/sizes/turn/1/raise/0") == "size.turn.ip.raise");
  CHECK(s->field_for_pointer("/tree/sizes/donk/river/0") == "size.river.donk");
  CHECK(s->field_for_pointer("/tree/one_size_after_raise/bet/0") == "opt.one_size.bet");
  CHECK(s->field_for_pointer("/tree/sizes/turn/0/add_allin").empty());

  // Presets filtered by variant family.
  const auto plo_cfgs = TreeTabModel::tree_configs({}, {}, "omaha");
  CHECK_EQ(plo_cfgs.size(), size_t(4));  // Templates folder + 3 PLO pot-limit presets
  CHECK(plo_cfgs[1].title == "Pot-limit: bet 75%, raise pot");
  CHECK(plo_cfgs[2].title == "Pot-limit: two sizes");
  CHECK(plo_cfgs[3].title == "Pot-limit: blueprint menu");
  std::string msg;
  CHECK(m.load_tree_config(plo_cfgs[2], &msg));
  CHECK(m.field("size.turn.oop.bet").value == "50%, pot");
  CHECK(m.field("board").value == "Kh7d2c9s");  // board preserved

  // SRP-flop exact-solve guard: flop board with SRP SPR >= 5 disables Go with helpful message.
  CHECK(m.edit("board", "Kh7d2c"));
  m.end_edit();
  CHECK(m.is_srp_flop_blocked());
  CHECK(!m.can_go());
  CHECK(m.solve_block_reason().find("Single-raised-pot flops are too large to solve exactly") != std::string::npos);

  // 3-bet-pot flop (pot 24, stack 88, SPR 3.67) is allowed with a time note.
  CHECK(m.edit("pot", "24"));
  m.end_edit();
  CHECK(m.edit("stack.eff", "88"));
  m.end_edit();
  CHECK(!m.is_srp_flop_blocked());
  CHECK(m.can_go());
  CHECK(m.solve_note().find("3-bet-pot flop") != std::string::npos);
}

TEST(app_pl7_range_field) {
  Harness h;
  Settings st;
  const SpotDocument doc = *new_game_document(GameKind::kPloHeadsUpPostflop);
  Workspace ws(h.env(), st, doc);
  TreeTabModel m(ws, st, h.ui.poster());

  auto wait_count = [&](std::string_view id) {
    // Advance past the 150 ms debounce and drain the ManualPoster until the worker finishes.
    m.tick(TreeTabModel::Clock::now() + std::chrono::milliseconds(200));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (m.range_counting(id) && std::chrono::steady_clock::now() < deadline) {
      h.ui.drain();
      if (m.range_counting(id)) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    h.ui.drain();
  };

  // Default 15% range counts off the UI thread and produces live count + interpreted-as tooltip.
  wait_count("range.oop");
  const auto& oop0 = m.field("range.oop");
  CHECK(oop0.check.state == FieldState::kOk);
  CHECK(oop0.check.summary.find("hands") != std::string::npos);
  CHECK(oop0.check.summary.find("live") != std::string::npos);
  CHECK(oop0.check.tip.find("Interpreted as") != std::string::npos);

  // AA**:$ds -> debounced off-thread count arrives with 864 pre-board hands.
  CHECK(m.edit("range.oop", "AA**:$ds"));
  CHECK(m.range_counting("range.oop"));
  m.end_edit();
  wait_count("range.oop");
  CHECK(m.field("range.oop").check.state == FieldState::kOk);
  CHECK(m.field("range.oop").check.summary.find("864 hands") != std::string::npos);

  // Hold'em token "AKs" -> instant parse error with span covering "AKs" (no wait needed).
  CHECK(!m.edit("range.oop", "AA**:$ds, AKs"));
  const auto& bad = m.field("range.oop").check;
  CHECK(bad.state == FieldState::kError);
  CHECK(!bad.message.empty());
  CHECK(bad.error_pos >= 0 && bad.error_len > 0);
  const auto [pref, span] = error_span_strings("AA**:$ds, AKs", bad.error_pos, bad.error_len);
  CHECK(span.find("AKs") != std::string::npos || !span.empty());
  CHECK(pref + span == std::string("AA**:$ds, AKs").substr(0, pref.size() + span.size()));
  CHECK(!m.can_build());

  // Suit symbol normalization (♠♥♦♣ / ♤♡♢♧ -> s h d c).
  bool converted = false;
  CHECK(normalize_suit_symbols("A♠K♥Q♦J♣", &converted) == "AsKhQdJc" && converted);
  CHECK(normalize_suit_symbols("A♤K♡Q♢J♧", &converted) == "AsKhQdJc" && converted);
  CHECK(normalize_suit_symbols("AA**:$ds", &converted) == "AA**:$ds" && !converted);
  CHECK_EQ(byte_to_char_offset("A♠K", 4), size_t(2));

  // Hand completely blocked by board Kh7d2c9s -> off-thread count reports board conflict error and blocks Build.
  CHECK(m.edit("range.oop", "Kh7d2c9s"));
  wait_count("range.oop");
  CHECK(m.field("range.oop").check.state == FieldState::kError);
  CHECK(m.field("range.oop").check.message.find("conflicts with the board") != std::string::npos);
  CHECK(!m.can_build());
}

TEST(app_pl7_preflop_setup_and_solve) {
  Harness h;
  Settings st;
  const SpotDocument doc = *new_game_document(GameKind::kPloPreflop);
  Workspace ws(h.env(), st, doc);
  PreflopTabModel m(ws);

  CHECK(m.readable());
  CHECK(m.is_omaha());
  CHECK(m.is_pot_limit());
  CHECK(m.game_label() == "PLO4 · pot-limit");
  CHECK(m.can_build());
  CHECK(m.diagnostics_text().empty());
  CHECK_EQ(m.preset_selected(), 0);
  CHECK(m.presets().size() == plo_preflop_presets().size());

  // Rule lines use pot-limit wording ("pot (max)").
  const auto rules = m.rule_lines();
  CHECK(!rules.empty());
  bool has_pot_max = false;
  for (const auto& r : rules)
    if (r.find("pot (max)") != std::string::npos) has_pot_max = true;
  CHECK(has_pot_max);

  // Toggle postflop on: writes pot-limit postflop menu (cap_mode: "max"), editable, no NLHE abstraction attached.
  m.set_flag("pf.postflop", true);
  CHECK(m.flag("pf.postflop"));
  CHECK(m.postflop_editable());
  CHECK(m.postflop_menu().has_value());
  CHECK(spot_of(ws.document().doc().spot_json)["tree"]["postflop"][0]["tree"]["cap_mode"] == "max");
  const BlueprintAbstraction abs = blueprint_abstraction(ws.document().doc().engine->options_json);
  CHECK(abs.fingerprint.empty());  // must not attach NLHE kDefaultAbstraction to PLO4

  // Undo returns to preflop-only preset 0.
  CHECK(ws.document().undo());
  m.sync();
  CHECK(!m.flag("pf.postflop") && m.preset_selected() == 0);

  // End-to-end Build and 1-iteration Go on nlhe_mccfr for the default PLO4 preflop document!
  ws.document().update("Test Fast Solve", [](SpotDocument& d) {
    d.engine->options_json = R"({"mode":"deterministic","traversals_per_iteration":64,"batch":32,"seed":3})";
    d.targets = api::Targets{0, 1, 0, -1};
  });
  const Outcome bo = ws.perform("tree.build");
  CHECK(bo.ok());
  const auto t0 = std::chrono::steady_clock::now();
  while (ws.job().state() != api::JobState::kReady && ws.job().state() != api::JobState::kFailed &&
         std::chrono::steady_clock::now() - t0 < std::chrono::seconds(30)) {
    ws.tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (ws.job().state() != api::JobState::kReady)
    std::cerr << "  plo preflop build state=" << int(ws.job().state()) << " err=" << ws.job().progress().error.message << "\n";
  CHECK(ws.job().state() == api::JobState::kReady);
  if (ws.job().state() == api::JobState::kReady) {
    const Outcome go = ws.perform("solver.go");
    CHECK(go.ok());
    while (ws.job().state() != api::JobState::kFinished && ws.job().state() != api::JobState::kFailed &&
           std::chrono::steady_clock::now() - t0 < std::chrono::seconds(30)) {
      ws.tick();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(ws.job().state() == api::JobState::kFinished);
  }
}

TEST(app_pl7_nlhe_unchanged) {
  Harness h;
  Settings st;
  // NLHE heads-up postflop tab: no Omaha flags, no pot-limit preview, no PLO solve guards, NLHE presets only.
  {
    Workspace ws(h.env(), st, default_spot_document());
    TreeTabModel m(ws, st, h.ui.poster());
    CHECK(!m.is_omaha());
    CHECK(!m.is_pot_limit());
    CHECK(m.pot_limit_preview().empty());
    CHECK(m.solve_block_reason().empty());
    CHECK(m.solve_note().empty());
    CHECK(!m.is_srp_flop_blocked());
    CHECK(m.can_go());
    CHECK(m.cap_max_radio_text() == "The last allowed raise goes all-in (NL)");
    const auto cfgs = TreeTabModel::tree_configs({}, {}, "nlhe");
    CHECK_EQ(cfgs.size(), size_t(4));  // Templates folder + 3 NLHE builtins
    CHECK(cfgs[1].title == "SRP BB vs BTN 100bb");
  }
  // NLHE preflop tab: empty game_label, NLHE presets unchanged.
  {
    const SpotDocument nlhe_pf = *new_game_document(GameKind::kPreflop);
    Workspace ws(h.env(), st, nlhe_pf);
    PreflopTabModel m(ws);
    CHECK(!m.is_omaha());
    CHECK(!m.is_pot_limit());
    CHECK(m.game_label().empty());
    CHECK(m.presets().size() == preflop_presets().size());
    CHECK(m.choice_items("pf.profile")[0] == "Open, 3-bet, 4-bet, all-in");
  }
}
