// MC20b (docs/design/mc20b.md): the standard profile's size fields (opens per position, SB / BB / in-position
// 3-bets, squeeze, 4-bets in / out of position and cold, several sizes per field) and tree.capped_raises
// "rules" in the presets and new documents. The presets are compiled by the rule compiler (gs_mccfr_rules,
// linked into this binary for the tests only) and representative lines are checked action by action.
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace fs = std::filesystem;
using nlohmann::json;
namespace mr = gs::mccfr::rules;

namespace {

json spot_of(const std::string& text) {
  json j = json::parse(text);
  return j.contains("spot") ? j["spot"] : j;
}

mr::CompileResult compile_setup(const PreflopSetup& s) { return mr::compile_json(preflop_spot_json(s)); }

// The actions at the node a path reaches, as tokens ("F", "C", "R1250", "A10000"); {"<error>"} when it does
// not.
std::string actions(const mr::PreflopTree& t, const std::string& path) {
  const mr::PathWalk w = t.walk(path);
  if (w.error != mr::PathWalk::kOk) return "<error>";
  std::string out;
  for (const mr::Edge& e : t.edges(w.line.back()))
    out += (out.empty() ? "" : " ") + mr::PreflopTree::token(e);
  return out;
}

int max_flop_live(const mr::PreflopTree& t) {
  int m = 0;
  for (const mr::Node& nd : t.nodes())
    if (nd.kind == mr::NodeKind::kFlopRoot) m = std::max<int>(m, nd.live);
  return m;
}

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

}  // namespace

// Sizes grammar of the fields: per-caller terms, lists, canonical text.
TEST(app_mc20b_sizes_grammar) {
  CHECK(check_size("3x+1bb/caller").empty() && check_size("4.5x+2.5bb/caller").empty() &&
        check_size("10bb+2bb/caller").empty());
  CHECK(!check_size("3x+1bb").empty() && !check_size("3x+bb/caller").empty() &&
        !check_size("+1bb/caller").empty() && !check_size("3x+0bb/caller").empty() &&
        !check_size("3x+-1bb/caller").empty() && !check_size("250c").empty());
  CHECK(check_sizes("4x, 5.5x").empty() && check_sizes(" 4x ,5.5x ").empty() &&
        check_sizes("", true).empty());
  CHECK(!check_sizes("").empty() && !check_sizes("4x,,5x").empty() && !check_sizes("4x,").empty() &&
        !check_sizes("4x, big").empty());
  CHECK(check_sizes("2x,3x,4x,5x,6x,7x,8x,9x").empty() &&
        !check_sizes("2x,3x,4x,5x,6x,7x,8x,9x,10x").empty());
  CHECK(check_sizes("4x, big").starts_with("big: "));
  CHECK((split_sizes(" 4x ,5.5x") == std::vector<std::string>{"4x", "5.5x"}));
  CHECK(split_sizes("  ").empty() && split_sizes("").empty());
  CHECK(sizes_text("4x,5.5x") == "4x, 5.5x" && sizes_text("3x + 1bb/caller") == "3x+1bb/caller");
  CHECK((open_positions(6) == std::vector<std::string>{"UTG", "HJ", "CO", "BTN"}));
  CHECK(open_positions(2).empty() && (open_positions(3) == std::vector<std::string>{"BTN"}));
  CHECK(open_positions(10).size() == 8 && open_positions(10).front() == "UTG" &&
        open_positions(10).back() == "BTN");
}

// The presets compile, write capped_raises "rules" (push / fold: no member), round-trip, and their
// representative lines offer the sizes of their fields; no flop root is multiway.
TEST(app_mc20b_preset_lines) {
  for (const PreflopPreset& p : preflop_presets()) {
    const std::string text = preflop_spot_json(p.setup);
    const json spot = spot_of(text);
    const bool pushfold = p.setup.profile == PreflopProfile::kPushFold;
    CHECK(spot["tree"].contains("capped_raises") == !pushfold);
    if (!pushfold) CHECK(spot["tree"]["capped_raises"] == "rules");
    // spot -> setup -> spot is the identity.
    const auto back = preflop_setup_from_spot(text);
    CHECK(back && *back == p.setup && preflop_spot_json(*back) == text);
    const mr::CompileResult r = compile_setup(p.setup);
    CHECK(r.ok);
    if (!r.ok) continue;
    for (const auto& d : r.diagnostics) CHECK(d.severity < mr::Diagnostic::kWarning);
    CHECK(max_flop_live(r.tree) <= 2);
    // Tree sizes (decisions, flop roots; mc20b.md §5): 6-max as MC20a's golden v1_6_100bb_capped_rules (one
    // size per rule: the same shape), heads-up as before MC20a (nobody is ever capped heads-up).
    const mr::TreeCounts& c = r.tree.counts();
    if (p.key.starts_with("6max_100bb"))
      CHECK(c.decisions == 1596 && c.flop_roots == 144 && c.flop_by_pot_type[3] == 91);
    if (p.key.starts_with("hu_100bb")) CHECK(c.decisions == 14 && c.flop_roots == 7);
    if (p.key == "3max_100bb") CHECK(c.decisions == 57 && c.flop_roots == 17);
  }

  // 6-max 100bb (seats SB, BB, UTG, HJ, CO, BTN; preflop order UTG .. BTN, SB, BB; 100 chips a bb).
  const mr::CompileResult six = compile_setup(find_preflop_preset("6max_100bb")->setup);
  CHECK(six.ok);
  const mr::PreflopTree& t = six.tree;
  CHECK(actions(t, "-") == "F R250");                       // UTG opens 2.5bb
  CHECK(actions(t, "F/F/F/F") == "F C R300");               // SB open 3bb (or complete)
  CHECK(actions(t, "F/F/F/F/C") == "X R400");               // BB vs SB limp 4x
  CHECK(actions(t, "F/F/R250") == "F C R750 A10000");       // BTN vs CO open: 3-bet in position 3x
  CHECK(actions(t, "F/F/F/R250") == "F C R1000 A10000");    // SB vs BTN open: SB 3-bet 4x
  CHECK(actions(t, "F/F/F/R250/F") == "F C R1250 A10000");  // BB vs BTN open: BB 3-bet 5x
  CHECK(actions(t, "F/F/R250/C") == "F R1375 A10000");      // SB squeeze vs CO open + BTN call: 4.5x + 2.5bb
  CHECK(actions(t, "F/F/F/R250/C") == "F R1375 A10000");    // BB squeeze vs BTN open + SB call
  CHECK(actions(t, "R250/C") == "F R1375 A10000");          // CO squeeze vs UTG open + HJ call (a second
                                                            // caller would make three: capped)
  CHECK(actions(t, "F/F/F/R250/R1000") == "F R2400 A10000");  // BB cold 4-bet vs BTN open + SB 3-bet: 2.4x
  CHECK(actions(t, "F/F/F/R250/R1000/F") == "F C R2200 A10000");  // BTN 4-bet in position of the SB: 2.2x
  CHECK(actions(t, "F/F/R250/R750/F/F") == "F C R1875 A10000");   // CO 4-bet out of position of BTN: 2.5x
  CHECK(actions(t, "F/F/F/R250/C/R1375") == "F R3300 A10000");  // BTN facing the BB's squeeze, SB live: 2.4x
  CHECK(actions(t, "F/F/F/R250/R1000/F/R2200") == "F C A10000");  // facing a 4-bet: fold, call or all-in
  CHECK(actions(t, "F/F/F/R250/R1000/R2400") == "F A10000");      // BTN capped facing a cold 4-bet

  // The same game with third-player raises all-in only: squeezes and cold 4-bets fold or jam (MC20a "allin").
  PreflopSetup allin = find_preflop_preset("6max_100bb")->setup;
  allin.capped_rules = false;
  CHECK(!spot_of(preflop_spot_json(allin))["tree"].contains("capped_raises"));
  const mr::CompileResult six_allin = compile_setup(allin);
  CHECK(six_allin.ok && actions(six_allin.tree, "F/F/F/R250/C") == "F A10000" &&
        actions(six_allin.tree, "F/F/F/R250/R1000") == "F A10000" && max_flop_live(six_allin.tree) <= 2);
  CHECK(six_allin.tree.counts().decisions == 522 && six_allin.tree.counts().flop_roots == 49);

  // Heads-up (seats BB, SB; the SB is the button and acts first preflop).
  const mr::CompileResult hu = compile_setup(find_preflop_preset("hu_100bb")->setup);
  CHECK(hu.ok);
  CHECK(actions(hu.tree, "-") == "F C R250");                   // the button opens 2.5bb
  CHECK(actions(hu.tree, "R250") == "F C R1250 A10000");        // BB 3-bet 5x
  CHECK(actions(hu.tree, "R250/R1250") == "F C R2750 A10000");  // the button's 4-bet in position 2.2x
  CHECK(actions(hu.tree, "C/R400") == "F C R1600 A10000");  // SB 3-bet over the BB's raise of its limp: 4x
  // 3-handed (SB, BB, BTN).
  const mr::CompileResult three = compile_setup(find_preflop_preset("3max_100bb")->setup);
  CHECK(three.ok);
  CHECK(actions(three.tree, "R250") == "F C R1000 A10000");      // SB 3-bet
  CHECK(actions(three.tree, "R250/C") == "F R1375 A10000");      // BB squeeze
  CHECK(actions(three.tree, "R250/R1000") == "F R2400 A10000");  // BB cold 4-bet
  CHECK(actions(three.tree, "R250/F") == "F C R1250 A10000");    // BB 3-bet
  CHECK(max_flop_live(three.tree) <= 2);

  // Several sizes per field and per-position opens: their own rules, before the general ones.
  PreflopSetup multi = find_preflop_preset("6max_100bb")->setup;
  multi.sizes.threebet_bb = "4x, 5.5x";
  multi.sizes.open_at["BTN"] = "2.2bb";
  multi.sizes.open_at["UTG"] = "3bb";
  const json rules = spot_of(preflop_spot_json(multi))["tree"]["preflop"];
  CHECK(rules[1]["when"] == json({{"facing", "unopened"}, {"position", {"UTG"}}}) &&
        rules[2]["when"] == json({{"facing", "unopened"}, {"position", {"BTN"}}}) &&
        rules[3]["when"] == json({{"facing", "unopened"}}));
  const mr::CompileResult m = compile_setup(multi);
  CHECK(m.ok);
  CHECK(actions(m.tree, "-") == "F R300" && actions(m.tree, "F/F/F") == "F R220" &&
        actions(m.tree, "F") == "F R250");
  CHECK(actions(m.tree, "F/F/F/R220/F") == "F C R880 R1210 A10000");  // BB: 4x and 5.5x of 2.2bb
  CHECK(max_flop_live(m.tree) <= 2);
  const auto mb = preflop_setup_from_spot(preflop_spot_json(multi));
  CHECK(mb && *mb == multi && mb->sizes.threebet_bb == "4x, 5.5x");

  // The estimate the setup tab shows (nlhe_mccfr, the document's engine options), with and without postflop:
  // the sized third-player raises cost memory (mc20b.md §5: 2.3 -> 7.1 MB preflop only, 1.07 -> 1.31 GB with
  // postflop).
  auto estimate = [](PreflopSetup ps, bool capped) {
    ps.capped_rules = capped;
    const SpotDocument d = preflop_document(ps);
    gs::api::EngineOptions o;
    o.engine_id = "nlhe_mccfr";
    o.engine_json = d.engine->options_json;
    return gs::api::estimate(d.spot_json, o);
  };
  for (const char* key : {"6max_100bb", "6max_100bb_blueprint"}) {
    const gs::api::Estimate sized = estimate(find_preflop_preset(key)->setup, true);
    const gs::api::Estimate allin_only = estimate(find_preflop_preset(key)->setup, false);
    CHECK(sized.status.ok() && allin_only.status.ok() && sized.bytes > allin_only.bytes);
  }
}

// Read-back: the seven-rule list of before MC20b (schemas/examples/v2/6max_100bb.ispot, capped_raises absent)
// is still the standard profile and regenerates byte for byte; lists the fields cannot express stay custom,
// verbatim.
TEST(app_mc20b_read_back) {
  const json legacy = spot_of(test::read_text(test::source_path("schemas/examples/v2/6max_100bb.ispot")));
  const auto s = preflop_setup_from_spot(legacy.dump());
  CHECK(s && s->profile == PreflopProfile::kStandard && !s->capped_rules);
  if (!s) return;
  CHECK(s->sizes.threebet_sb == "4x" && s->sizes.threebet_bb == "4x" && s->sizes.threebet_ip == "3x");
  CHECK(s->sizes.fourbet_ip == "2.2x" && s->sizes.fourbet_oop == "2.2x");
  CHECK(s->sizes.squeeze.empty() && s->sizes.cold_fourbet.empty() && s->sizes.open_at.empty());
  CHECK(json::parse(preflop_spot_json(*s)) == legacy);
  // An edit of one size keeps the setting absent and changes that rule only.
  PreflopSetup to = *s;
  to.sizes.threebet_bb = "5x";
  const auto patched = patch_preflop_spot(legacy.dump(), to);
  CHECK(patched.has_value());
  if (!patched) return;
  const json pj = spot_of(*patched);
  CHECK(!pj["tree"].contains("capped_raises") && pj["tree"]["preflop"].size() == 8);
  CHECK(pj["tree"]["preflop"][3]["when"] == json({{"level", 1}, {"position", {"SB"}}}) &&
        pj["tree"]["preflop"][4]["raise"] == json({"5x"}));
  // An explicit "allin" stays while the setting is not changed; "rules" is written, and removed again.
  json explicit_allin = legacy;
  explicit_allin["tree"]["capped_raises"] = "allin";
  const auto ea = preflop_setup_from_spot(explicit_allin.dump());
  CHECK(ea && !ea->capped_rules && ea->profile == PreflopProfile::kStandard);
  PreflopSetup open_edit = *ea;
  open_edit.sizes.open = "2.2bb";
  CHECK(spot_of(*patch_preflop_spot(explicit_allin.dump(), open_edit))["tree"]["capped_raises"] == "allin");
  PreflopSetup sized = *ea;
  sized.capped_rules = true;
  const std::string with_rules = *patch_preflop_spot(explicit_allin.dump(), sized);
  CHECK(spot_of(with_rules)["tree"]["capped_raises"] == "rules");
  PreflopSetup back_off = *preflop_setup_from_spot(with_rules);
  back_off.capped_rules = false;
  CHECK(!spot_of(*patch_preflop_spot(with_rules, back_off))["tree"].contains("capped_raises"));
  // Push / fold never writes the member; a standard spot turned push / fold loses it.
  PreflopSetup pf = sized;
  pf.profile = PreflopProfile::kPushFold;
  CHECK(!spot_of(*patch_preflop_spot(with_rules, pf))["tree"].contains("capped_raises"));

  // Custom: chip sizes, a predicate the fields do not write, a note, a rule out of order: kept verbatim.
  const json base = spot_of(preflop_spot_json(PreflopSetup{}));
  std::vector<json> customs;
  json chips = base;
  chips["tree"]["preflop"][1]["raise"] = {"250c"};
  customs.push_back(chips);
  json pred = base;
  pred["tree"]["preflop"][1]["when"]["eff_bb_lte"] = 15;
  customs.push_back(pred);
  json note = base;
  note["tree"]["preflop"][2]["note"] = "mine";
  customs.push_back(note);
  json order = base;
  std::swap(order["tree"]["preflop"][4], order["tree"]["preflop"][5]);  // SB 3-bet after BB 3-bet
  customs.push_back(order);
  json squeeze_last = base;  // a squeeze rule after the general 3-bet never matches first: not the profile
  json sq = squeeze_last["tree"]["preflop"][3];
  squeeze_last["tree"]["preflop"].erase(3);
  squeeze_last["tree"]["preflop"].insert(squeeze_last["tree"]["preflop"].begin() + 6, sq);
  customs.push_back(squeeze_last);
  json absent_pos = base;  // UTG+1 has no seat at 6-max
  absent_pos["tree"]["preflop"].insert(absent_pos["tree"]["preflop"].begin() + 1,
                                       json({{"when", {{"facing", "unopened"}, {"position", {"UTG+1"}}}},
                                             {"allow", {"fold", "raise"}},
                                             {"raise", {"3bb"}}}));
  customs.push_back(absent_pos);
  json nine = base;  // nine sizes
  nine["tree"]["preflop"][1]["raise"] = {"2bb",   "2.1bb", "2.2bb", "2.3bb", "2.4bb",
                                         "2.5bb", "2.6bb", "2.7bb", "2.8bb"};
  customs.push_back(nine);
  for (const json& c : customs) {
    const auto cs = preflop_setup_from_spot(c.dump());
    CHECK(cs && cs->profile == PreflopProfile::kCustom && cs->capped_rules);
    if (cs) CHECK(json::parse(preflop_spot_json(*cs)) == c);
  }
  // Several sizes in a field written by hand are the profile.
  json two = base;
  two["tree"]["preflop"][1]["raise"] = {"2.5bb", "3bb"};
  const auto ts = preflop_setup_from_spot(two.dump());
  CHECK(ts && ts->profile == PreflopProfile::kStandard && ts->sizes.open == "2.5bb, 3bb");
  // A per-position open at a seat count that has the position, and the seat count dropping it.
  PreflopSetup pos;
  pos.sizes.open_at["HJ"] = "2.3bb";
  const std::string pos_text = preflop_spot_json(pos);
  CHECK(preflop_setup_from_spot(pos_text) == pos);
  PreflopSetup three = pos;
  three.seats = 3;
  const auto three_text = patch_preflop_spot(pos_text, three);
  CHECK(three_text.has_value());
  if (three_text) {
    const auto t3 = preflop_setup_from_spot(*three_text);
    CHECK(t3 && t3->profile == PreflopProfile::kStandard && t3->seats == 3);
    const json r3 = spot_of(*three_text)["tree"]["preflop"];
    bool hj = false;
    for (const json& r : r3)
      hj |= r.contains("when") && r["when"].contains("position") && r["when"]["position"] == json({"HJ"});
    CHECK(!hj);
  }
}

// The setup tab: the new fields, lists, optional fields, per-position opens, the third-player setting, undo.
TEST(app_mc20b_tab_fields) {
  test::TempDir tmp("mc20b");
  Harness h;
  SpotDocument doc = preflop_document(find_preflop_preset("6max_100bb")->setup);
  Workspace w(h.env(tmp / "lib"), Settings{}, doc);
  PreflopTabModel m(w);
  auto text = [&](int i) { return m.fields()[size_t(i)].text; };
  auto rules = [&] { return spot_of(w.document().doc().spot_json)["tree"]["preflop"]; };
  CHECK(text(PreflopTabModel::kThreebetIp) == "3x" && text(PreflopTabModel::kThreebetSb) == "4x" &&
        text(PreflopTabModel::kThreebetBb) == "5x" &&
        text(PreflopTabModel::kSqueeze) == "4.5x+2.5bb/caller" &&
        text(PreflopTabModel::kFourbetIp) == "2.2x" && text(PreflopTabModel::kFourbetOop) == "2.5x" &&
        text(PreflopTabModel::kColdFourbet) == "2.4x");
  CHECK((m.open_positions() == std::vector<std::string>{"UTG", "HJ", "CO", "BTN"}));
  CHECK(m.fields()[PreflopTabModel::kOpenAt0].label == "UTG open" &&
        m.fields()[PreflopTabModel::kOpenAt0 + 3].enabled &&
        !m.fields()[PreflopTabModel::kOpenAt0 + 4].enabled && text(PreflopTabModel::kOpenAt0).empty());
  CHECK(m.choice("pf.capped_raises") == 1 && m.choice_enabled("pf.capped_raises"));
  CHECK(m.rule_lines().size() == 11);
  CHECK(m.preset_selected() == 0);
  // A list: canonical text, one undo step, the BB's rule.
  m.edit_field(PreflopTabModel::kThreebetBb, "4x,5.5x");
  m.commit_field(PreflopTabModel::kThreebetBb);
  CHECK(text(PreflopTabModel::kThreebetBb) == "4x, 5.5x");
  CHECK(rules()[5]["when"] == json({{"level", 1}, {"position", {"BB"}}}) &&
        rules()[5]["raise"] == json({"4x", "5.5x"}));
  CHECK(w.document().undo_stack().undo_title() == "Undo Edit BB 3-bet");
  CHECK(m.preset_selected() == -1);
  CHECK(w.perform("edit.undo").ok());
  m.sync();
  CHECK(text(PreflopTabModel::kThreebetBb) == "5x" && m.preset_selected() == 0);
  // Invalid drafts: too many sizes, a bad per-caller term, an empty required field; Build blocked, document
  // kept.
  const std::string before = w.document().doc().spot_json;
  for (const auto& [i, bad] :
       std::vector<std::pair<int, std::string>>{{PreflopTabModel::kThreebetBb, "2x,3x,4x,5x,6x,7x,8x,9x,10x"},
                                                {PreflopTabModel::kSqueeze, "4x+1bb"},
                                                {PreflopTabModel::kFourbetOop, ""}}) {
    m.edit_field(i, bad);
    m.commit_field(i);
    CHECK(m.fields()[size_t(i)].error && !m.can_build());
    CHECK(m.blocked_text().starts_with(m.fields()[size_t(i)].label + ":"));
    m.edit_field(i, i == PreflopTabModel::kThreebetBb ? "5x"
                    : i == PreflopTabModel::kSqueeze  ? "4.5x+2.5bb/caller"
                                                      : "2.5x");
    m.commit_field(i);
    CHECK(!m.fields()[size_t(i)].error);
  }
  CHECK(m.can_build() && w.document().doc().spot_json == before);
  // Optional fields: empty removes the rule (the general sizes apply); the placeholder says so.
  m.edit_field(PreflopTabModel::kSqueeze, "");
  m.commit_field(PreflopTabModel::kSqueeze);
  CHECK(text(PreflopTabModel::kSqueeze).empty() && rules().size() == 10 && m.can_build());
  CHECK(w.document().undo_stack().undo_title() == "Undo Edit Squeeze");
  m.edit_field(PreflopTabModel::kColdFourbet, " ");
  m.commit_field(PreflopTabModel::kColdFourbet);
  CHECK(rules().size() == 9);
  // Equal SB and BB 3-bets are one rule; equal 4-bets too.
  m.edit_field(PreflopTabModel::kThreebetBb, "4x");
  m.commit_field(PreflopTabModel::kThreebetBb);
  m.edit_field(PreflopTabModel::kFourbetOop, "2.2x");
  m.commit_field(PreflopTabModel::kFourbetOop);
  CHECK(rules().size() == 7 && json::parse(preflop_spot_json(m.setup()))["tree"]["preflop"] == rules());
  CHECK(text(PreflopTabModel::kThreebetSb) == "4x" && text(PreflopTabModel::kThreebetBb) == "4x");
  // A per-position open: its rule, before the general open; empty removes it.
  m.edit_field(PreflopTabModel::kOpenAt0 + 3, "2.2bb");  // BTN
  m.commit_field(PreflopTabModel::kOpenAt0 + 3);
  CHECK(rules()[1]["when"] == json({{"facing", "unopened"}, {"position", {"BTN"}}}) &&
        rules()[1]["raise"] == json({"2.2bb"}));
  CHECK(w.document().undo_stack().undo_title() == "Undo Edit BTN open" &&
        text(PreflopTabModel::kOpenAt0 + 3) == "2.2bb");
  // The seat count relabels the slots and drops an override whose position goes; drafts of the slots go too.
  m.edit_field(PreflopTabModel::kOpenAt0 + 1, "bad");  // an invalid HJ draft
  m.set_choice("pf.seats", 1);                         // 3 seats: BTN only
  CHECK((m.open_positions() == std::vector<std::string>{"BTN"}) &&
        m.fields()[PreflopTabModel::kOpenAt0].label == "BTN open");
  CHECK(text(PreflopTabModel::kOpenAt0) == "2.2bb" && !m.fields()[PreflopTabModel::kOpenAt0 + 1].enabled);
  CHECK(m.can_build());
  m.set_choice("pf.seats", 0);  // heads-up: no position of its own; the BTN override goes
  CHECK(m.open_positions().empty() && m.setup().sizes.open_at.empty() && m.choice("pf.profile") == 0);
  // The third-player setting: one undo step each way; "allin" removes the member.
  m.set_choice("pf.seats", 4);
  m.set_choice("pf.capped_raises", 0);
  CHECK(!spot_of(w.document().doc().spot_json)["tree"].contains("capped_raises") &&
        m.choice("pf.capped_raises") == 0);
  CHECK(w.document().undo_stack().undo_title() == "Undo Third-Player Raises All-In Only");
  CHECK(m.cap_line().find("all-in only") != std::string::npos);
  CHECK(w.perform("edit.undo").ok());
  m.sync();
  CHECK(spot_of(w.document().doc().spot_json)["tree"]["capped_raises"] == "rules" &&
        m.choice("pf.capped_raises") == 1);
  // Push / fold: the setting goes (no sized raises) and is disabled; back to the standard profile: sized
  // again.
  m.set_choice("pf.profile", 1);
  CHECK(!spot_of(w.document().doc().spot_json)["tree"].contains("capped_raises") &&
        !m.choice_enabled("pf.capped_raises"));
  CHECK(!m.fields()[PreflopTabModel::kSqueeze].enabled && !m.fields()[PreflopTabModel::kOpenAt0].enabled);
  m.set_choice("pf.profile", 0);
  CHECK(spot_of(w.document().doc().spot_json)["tree"]["capped_raises"] == "rules" &&
        m.choice("pf.capped_raises") == 1);
  // A custom list keeps the setting editable (it is the tree's, not the list's).
  json c = spot_of(w.document().doc().spot_json);
  c["tree"]["preflop"][0]["note"] = "mine";
  CHECK(w.edit_spot("Paste", c.dump()));
  m.sync();
  CHECK(m.choice("pf.profile") == 2 && m.choice_enabled("pf.capped_raises") &&
        !m.fields()[PreflopTabModel::kThreebetBb].enabled);
  m.set_choice("pf.capped_raises", 0);
  const json cj = spot_of(w.document().doc().spot_json);
  CHECK(!cj["tree"].contains("capped_raises") && cj["tree"]["preflop"] == c["tree"]["preflop"]);
  // The rules in words name the new predicates.
  m.load_preset(0);
  const std::vector<std::string> lines = m.rule_lines();
  CHECK(lines.size() == 11);
  CHECK(lines[3] == "Facing an open, a caller or more: fold, call, raise 4.5x+2.5bb/caller, all-in");
  CHECK(lines[7] == "Facing a 3-bet, a third player in: fold, call, raise 2.4x, all-in");
  CHECK(lines[8] == "Facing a 3-bet, in position: fold, call, raise 2.2x, all-in");
  CHECK(lines[9] == "Facing a 3-bet, out of position: fold, call, raise 2.5x, all-in");
}
