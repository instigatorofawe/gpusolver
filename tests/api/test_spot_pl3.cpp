// PL3: game.limit "pl" through the spot layer (docs/design/pl3.md; plo.md §2.1, §5.2, §5.3): check, normalize
// (keys unchanged for no-limit hold'em), cap_mode "max", the pot / max aliases, the pot-limit diagnostics, the
// refusals (preflop rules trees, the configuration-text export), the three-seat spot, and PV1's solve half:
// pot-limit hold'em with sizes of at most the pot and the all-in rules off solves to the same bits as no-limit
// on a river and a turn root (same engine, same tree), and solves end to end on hu_postflop.
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <string>
#include <thread>

#include "../test_framework.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/tree_layout.hpp"
#include "nlohmann/json.hpp"
#include "session/hu_backend.hpp"
#include "session/job_core.hpp"
#include "spot/spot.hpp"
#include "test_spot_util.hpp"

using json = nlohmann::json;

namespace {

json s3() {
  return json::parse(gs::test_spot::read_file(gs::test_spot::source_path("schemas/examples/S3_QsJh2h.ispot")))["spot"];
}
// The S3 golden as a pot-limit spot (cap_mode "nl" is refused under pot-limit; S3 writes it out).
json s3_pl() {
  json s = s3();
  s["game"]["limit"] = "pl";
  s["tree"].erase("cap_mode");
  return s;
}

const gs::api::Diagnostic* find_diag(const gs::api::DiagnosticVec& d, const std::string& ptr, int sev) {
  for (const auto& x : d)
    if (x.pointer == ptr && x.severity == sev) return &x;
  return nullptr;
}
std::string dump_diags(const gs::api::DiagnosticVec& d) {
  std::string s;
  for (const auto& x : d) s += "[" + std::to_string(x.severity) + " " + x.pointer + "] " + x.message + "; ";
  return s;
}

bool same_tree(const gs::ActionTree& a, const gs::ActionTree& b) {
  if (a.size() != b.size() || a.child_ids() != b.child_ids()) return false;
  for (uint32_t i = 0; i < a.size(); ++i) {
    const gs::TreeNode &x = a.node(i), &y = b.node(i);
    if (x.kind != y.kind || x.street != y.street || x.player != y.player || x.num_children != y.num_children ||
        x.parent != y.parent || !(x.action == y.action) || x.commit != y.commit || x.runout != y.runout)
      return false;
  }
  return true;
}

}  // namespace

TEST(spot_pl3_limit_check_normalize_key) {
  // No-limit hold'em: an explicit "nl" normalizes to the same text and key as an absent limit (plo.md §2.1).
  json nl = s3();
  const auto a = gs::spot::check(nl.dump());
  nl["game"]["limit"] = "nl";
  const auto b = gs::spot::check(nl.dump());
  CHECK(a.ok() && b.ok());
  CHECK(a.normalized_json == b.normalized_json);
  CHECK(a.spot_key == b.spot_key);
  CHECK(json::parse(a.normalized_json)["game"].count("limit") == 0);
  CHECK(a.hu->tree.limit == gs::BetLimit::kNoLimit);
  // Pot-limit: written out, keyed apart, compiled into the tree config.
  const auto p = gs::spot::check(s3_pl().dump());
  if (!p.ok()) std::printf("  %s\n", dump_diags(p.diagnostics).c_str());
  CHECK(p.ok());
  const json pn = json::parse(p.normalized_json);
  CHECK(pn["game"]["limit"] == "pl");
  CHECK(pn["tree"]["cap_mode"] == "max");
  CHECK(p.spot_key != a.spot_key);
  CHECK(p.hu->tree.limit == gs::BetLimit::kPotLimit);
  // The normalized form is a fixed point.
  const auto p2 = gs::spot::check(p.normalized_json);
  CHECK(p2.ok() && p2.normalized_json == p.normalized_json && p2.spot_key == p.spot_key);
  // Unknown and reserved limits.
  for (const char* bad : {"fl", "PL", "potlimit"}) {
    json s = s3();
    s["game"]["limit"] = bad;
    const auto r = gs::spot::check(s.dump());
    CHECK(!r.ok());
    CHECK(find_diag(r.diagnostics, "/game/limit", 2) != nullptr);
  }
  json n5 = s3();
  n5["game"]["limit"] = 5;
  CHECK(find_diag(gs::spot::check(n5.dump()).diagnostics, "/game/limit", 2) != nullptr);
  // A gs.spotdoc/2 prefixes the pointer.
  json doc = json::parse(gs::test_spot::s3_spot_json());
  doc["spot"]["game"]["limit"] = "fl";
  CHECK(find_diag(gs::spot::check(doc.dump()).diagnostics, "/spot/game/limit", 2) != nullptr);
}

TEST(spot_pl3_cap_mode) {
  auto with_cap = [](json s, const char* mode) {
    s["tree"]["raise_cap"] = {2, 2, 2};
    if (mode) s["tree"]["cap_mode"] = mode;
    else s["tree"].erase("cap_mode");
    return s;
  };
  // Pot-limit: "nl" is refused with a pointer, "max" (or absent) normalizes to "max", "limit" stays.
  const auto r_nl = gs::spot::check(with_cap(s3_pl(), "nl").dump());
  CHECK(!r_nl.ok());
  CHECK(find_diag(r_nl.diagnostics, "/tree/cap_mode", 2) != nullptr);
  const auto r_max = gs::spot::check(with_cap(s3_pl(), "max").dump());
  const auto r_abs = gs::spot::check(with_cap(s3_pl(), nullptr).dump());
  CHECK(r_max.ok() && r_abs.ok());
  CHECK(r_max.spot_key == r_abs.spot_key);
  CHECK(json::parse(r_max.normalized_json)["tree"]["cap_mode"] == "max");
  CHECK(r_max.hu->tree.pio.cap_allin);
  const auto r_lim = gs::spot::check(with_cap(s3_pl(), "limit").dump());
  CHECK(r_lim.ok() && json::parse(r_lim.normalized_json)["tree"]["cap_mode"] == "limit");
  CHECK(!r_lim.hu->tree.pio.cap_allin);
  // No-limit: "max" is "nl" (same tree, same normalized text and key).
  const auto n_nl = gs::spot::check(with_cap(s3(), "nl").dump());
  const auto n_max = gs::spot::check(with_cap(s3(), "max").dump());
  CHECK(n_nl.ok() && n_max.ok());
  CHECK(n_nl.normalized_json == n_max.normalized_json);
  CHECK(json::parse(n_max.normalized_json)["tree"]["cap_mode"] == "nl");
  json bad = s3();
  bad["tree"]["cap_mode"] = "allin";
  CHECK(find_diag(gs::spot::check(bad.dump()).diagnostics, "/tree/cap_mode", 2) != nullptr);
}

TEST(spot_pl3_size_aliases_and_diagnostics) {
  // pot / max in both syntaxes: normalized "100%" and "max".
  for (const char* syntax : {"pio", "engine"}) {
    json s = s3_pl();
    s["tree"]["syntax"] = syntax;
    if (std::string(syntax) == "engine")  // S3's other sizes are Pio's bare numbers
      for (const char* st : {"turn", "river"})
        for (int i = 0; i < 2; ++i) s["tree"]["sizes"][st][i]["bet"] = "75%";
    s["tree"]["sizes"]["flop"][0]["bet"] = "pot";
    s["tree"]["sizes"]["flop"][1]["bet"] = std::string(syntax) == "pio" ? "33, max" : "33%, max";
    s["tree"]["sizes"]["turn"][0]["raise"] = "POT";
    const auto r = gs::spot::check(s.dump());
    if (!r.ok()) std::printf("  %s\n", dump_diags(r.diagnostics).c_str());
    CHECK(r.ok());
    const json n = json::parse(r.normalized_json);
    CHECK(n["tree"]["sizes"]["flop"][0]["bet"] == "100%");
    CHECK(n["tree"]["sizes"]["flop"][1]["bet"] == "33%, max");
    CHECK(n["tree"]["sizes"]["turn"][0]["raise"] == "100%");
    CHECK(gs::spot::check(r.normalized_json).normalized_json == r.normalized_json);
  }
  // Under no-limit, max = a: the same tree (normalization keeps the spelling).
  {
    json a = s3(), m = s3();
    a["tree"]["sizes"]["river"][0]["bet"] = "75, a";
    m["tree"]["sizes"]["river"][0]["bet"] = "75, max";
    const auto ra = gs::spot::check(a.dump()), rm = gs::spot::check(m.dump());
    CHECK(ra.ok() && rm.ok());
    CHECK(same_tree(gs::ActionTree(ra.hu->tree), gs::ActionTree(rm.hu->tree)));
  }
  // Diagnostics (plo.md §5.3): N% above 100 (warning), e above the pot (warning), a (info), all-in rules (info).
  json s = s3_pl();
  s["tree"]["sizes"]["flop"][0]["bet"] = "33, 150";
  s["tree"]["sizes"]["flop"][1]["bet"] = "e";        // flop, SPR 17.7, three streets: 116% of the pot
  s["tree"]["sizes"]["turn"][1]["bet"] = "e80%";     // capped below the pot: no warning
  s["tree"]["sizes"]["river"][0]["raise"] = "3x, a";
  s["tree"]["sizes"]["river"][1]["raise"] = "max";   // max says it itself: no info
  const auto r = gs::spot::check(s.dump());
  if (!r.ok()) std::printf("  %s\n", dump_diags(r.diagnostics).c_str());
  CHECK(r.ok());
  CHECK(find_diag(r.diagnostics, "/tree/sizes/flop/0/bet/1", 1) != nullptr);
  CHECK(find_diag(r.diagnostics, "/tree/sizes/flop/0/bet/0", 1) == nullptr);
  CHECK(find_diag(r.diagnostics, "/tree/sizes/flop/1/bet/0", 1) != nullptr);
  CHECK(find_diag(r.diagnostics, "/tree/sizes/turn/1/bet/0", 1) == nullptr);
  CHECK(find_diag(r.diagnostics, "/tree/sizes/river/0/raise/1", 0) != nullptr);
  CHECK(find_diag(r.diagnostics, "/tree/sizes/river/1/raise/0", 0) == nullptr);
  CHECK(find_diag(r.diagnostics, "/tree/add_allin_spr", 0) != nullptr);
  CHECK(find_diag(r.diagnostics, "/tree/force_allin_spr", 0) != nullptr);
  // None of them under no-limit.
  json n = s;
  n["game"].erase("limit");
  const auto rn = gs::spot::check(n.dump());
  CHECK(rn.ok());
  CHECK(find_diag(rn.diagnostics, "/tree/sizes/flop/0/bet/1", 1) == nullptr);
  CHECK(find_diag(rn.diagnostics, "/tree/add_allin_spr", 0) == nullptr);
  // The compiled tree is legal: the flop 150% bet is the pot (55).
  const gs::ActionTree t(r.hu->tree);
  bool pot_bet = false;
  for (uint32_t c : t.children(0)) {
    CHECK(t.node(c).action.amount <= 55);
    pot_bet = pot_bet || t.node(c).action.amount == 55;
  }
  CHECK(pot_bet);
}

TEST(spot_pl3_refusals) {
  // The configuration-text export is no-limit only.
  const auto ex = gs::spot::export_pio_config(s3_pl().dump());
  CHECK(!ex.status.ok());
  CHECK(ex.status.location == "/game/limit");
  CHECK(gs::spot::export_pio_config(s3().dump()).status.ok());
  // Preflop rules trees: the rule layer compiles pot-limit and Omaha trees since PL3r; the preflop engines solve
  // them since PL8's second slice (pl8.md §10.6 5: check_preflop no longer refuses them); the compile diagnostics
  // still show.
  json pre = json::parse(gs::test_spot::read_file(gs::test_spot::source_path("schemas/examples/v2/hu_100bb_blueprint.ispot")));
  json& sp = pre.contains("spot") ? pre["spot"] : pre;
  sp["game"]["limit"] = "pl";
  const auto rp = gs::spot::check_preflop(pre.dump());
  // No refusal at /game/limit any more; this example's postflop tree keeps cap_mode "allin", which pot-limit refuses.
  bool at_limit = false, at_cap_mode = false;
  for (const auto& d : rp.diagnostics) {
    at_limit = at_limit || (d.severity == 2 && d.pointer.find("/game/limit") != std::string::npos);
    at_cap_mode = at_cap_mode || (d.severity == 2 && d.pointer.find("/cap_mode") != std::string::npos);
  }
  if (at_limit || !at_cap_mode) std::printf("  %s\n", dump_diags(rp.diagnostics).c_str());
  CHECK(!rp.ok() && !at_limit && at_cap_mode);
  {
    json no_post = pre;
    (no_post.contains("spot") ? no_post["spot"] : no_post)["tree"].erase("postflop");
    const auto rn = gs::spot::check_preflop(no_post.dump());
    if (!rn.ok()) std::printf("  %s\n", dump_diags(rn.diagnostics).c_str());
    CHECK(rn.ok());
    if (rn.ok()) CHECK(json::parse(rn.normalized_json)["game"]["limit"] == "pl");
  }
  bool allin_info = false;  // the rule layer's pot-limit info about "allin" reaches check_spot
  for (const auto& d : rp.diagnostics) allin_info = allin_info || (d.severity == 0 && d.pointer.find("/allow/") != std::string::npos);
  bool has_allin = pre.dump().find("\"allin\"") != std::string::npos;
  CHECK(allin_info == has_allin);
  sp["game"]["limit"] = "fl";
  CHECK(!gs::spot::check_preflop(pre.dump()).ok());
  sp["game"].erase("limit");
  sp["game"]["variant"] = "plo4";  // pot-limit by default; no refusal at /game/variant any more
  const auto rv = gs::spot::check_preflop(pre.dump());
  bool at_variant = false;
  for (const auto& d : rv.diagnostics) at_variant = at_variant || (d.severity == 2 && d.pointer.find("/game/variant") != std::string::npos);
  CHECK(!at_variant);
  sp["game"]["variant"] = "nlhe";
  sp["game"]["limit"] = "nl";
  const auto ok = gs::spot::check_preflop(pre.dump());
  CHECK(ok.ok());
  // PL3r: "max" is the same action as "allin"; a no-limit spot spelled with it normalizes and keys as before.
  json with_max = pre;
  json& wm = with_max.contains("spot") ? with_max["spot"] : with_max;
  for (json& rule : wm["tree"]["preflop"])
    for (json& a : rule["allow"])
      if (a == "allin") a = "max";
  const auto rm = gs::spot::check_preflop(with_max.dump());
  CHECK(rm.ok());
  CHECK(rm.normalized_json == ok.normalized_json);
  CHECK(rm.spot_key == ok.spot_key && !ok.spot_key.empty());
}

// The three-seat spot (nlhe_mccfr): game.limit and cap_mode as heads-up; the tree is the pot-limit one.
TEST(spot_pl3_three_seat) {
  json s = json::parse(
      R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":10,"limit":"pl"},)"
      R"("seats":[{"id":"SB","stack":900,"range":"AA,KK,QQ,AK"},{"id":"BB","stack":900,"range":"JJ,TT,AQ"},)"
      R"({"id":"BTN","stack":900,"range":"99,88,KQ"}],)"
      R"("start":{"street":"river","board":"2c7d9hTsJs","pot":300},)"
      R"("tree":{"kind":"sizes","syntax":"engine","sizes":{"river":[)"
      R"({"role":"OOP","bet":"pot","raise":"pot, 250%"},{"role":"IP","bet":"pot","raise":"pot"}]}}})");
  const auto r = gs::spot::check_multiway(s.dump());
  if (!r.ok()) std::printf("  %s\n", dump_diags(r.diagnostics).c_str());
  CHECK(r.ok());
  CHECK(r.mw && r.mw->tree.limit == gs::BetLimit::kPotLimit);
  const json n = json::parse(r.normalized_json);
  CHECK(n["game"]["limit"] == "pl");
  CHECK(n["tree"]["cap_mode"] == "max");
  CHECK(find_diag(r.diagnostics, "/tree/sizes/river/0/raise/1", 1) != nullptr);  // 250%
  const gs::spot::MultiwayTree t(r.mw->tree);
  for (uint32_t c : t.children(0)) CHECK(t.node(c).action.amount <= 300);
  json nl = s;
  nl["game"].erase("limit");
  const auto rn = gs::spot::check_multiway(nl.dump());
  CHECK(rn.ok() && rn.spot_key != r.spot_key);
  CHECK(json::parse(rn.normalized_json)["game"].count("limit") == 0);
  json bad = s;
  bad["tree"]["cap_mode"] = "nl";
  CHECK(find_diag(gs::spot::check_multiway(bad.dump()).diagnostics, "/tree/cap_mode", 2) != nullptr);
}

// Review fixes (pl3.md §3): the all-in rule infos on the three-seat path, per-entry add_allin overrides, the
// geometric bound on every street the after-raise lists reach, the raise count of the bound as bet_amounts'.
TEST(spot_pl3_three_seat_allin_infos) {
  json s = json::parse(
      R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":10,"limit":"pl"},)"
      R"("seats":[{"id":"SB","stack":900,"range":"AA,KK,QQ,AK"},{"id":"BB","stack":900,"range":"JJ,TT,AQ"},)"
      R"({"id":"BTN","stack":900,"range":"99,88,KQ"}],)"
      R"("start":{"street":"turn","board":"2c7d9hTs","pot":300},)"
      R"("tree":{"kind":"sizes","syntax":"engine","add_allin_spr":1.5,"force_allin_spr":0.15,)"
      R"("allin_threshold_pct_stack":80,"sizes":{)"
      R"("turn":[{"role":"OOP","bet":"pot","raise":"pot"},{"role":"IP","bet":"pot","raise":"pot"}],)"
      R"("river":[{"role":"OOP","bet":"pot","raise":"pot","add_allin":true},{"role":"IP","bet":"pot","raise":"pot"}]}}})");
  const auto r = gs::spot::check_multiway(s.dump());
  if (!r.ok()) std::printf("  %s\n", dump_diags(r.diagnostics).c_str());
  CHECK(r.ok());
  CHECK(find_diag(r.diagnostics, "/tree/add_allin_spr", 0) != nullptr);
  CHECK(find_diag(r.diagnostics, "/tree/force_allin_spr", 0) != nullptr);
  CHECK(find_diag(r.diagnostics, "/tree/allin_threshold_pct_stack", 0) != nullptr);
  CHECK(find_diag(r.diagnostics, "/tree/sizes/river/0/add_allin", 0) != nullptr);  // the per-seat override
  CHECK(find_diag(r.diagnostics, "/tree/add_allin", 0) == nullptr);
  // The global add_allin: its own row; the override under it adds nothing, so no row of its own.
  json g = s;
  g["tree"]["add_allin"] = json::object();
  const auto rg = gs::spot::check_multiway(g.dump());
  CHECK(rg.ok());
  CHECK(find_diag(rg.diagnostics, "/tree/add_allin", 0) != nullptr);
  CHECK(find_diag(rg.diagnostics, "/tree/sizes/river/0/add_allin", 0) == nullptr);
  // None of them under no-limit.
  json nl = s;
  nl["game"].erase("limit");
  const auto rn = gs::spot::check_multiway(nl.dump());
  CHECK(rn.ok());
  CHECK(find_diag(rn.diagnostics, "/tree/add_allin_spr", 0) == nullptr);
  CHECK(find_diag(rn.diagnostics, "/tree/sizes/river/0/add_allin", 0) == nullptr);
}

TEST(spot_pl3_add_allin_override_info) {
  json s = s3_pl();
  s["tree"]["sizes"]["river"][0]["add_allin"] = true;
  const auto r = gs::spot::check(s.dump());
  if (!r.ok()) std::printf("  %s\n", dump_diags(r.diagnostics).c_str());
  CHECK(r.ok());
  CHECK(find_diag(r.diagnostics, "/tree/sizes/river/0/add_allin", 0) != nullptr);
  CHECK(find_diag(r.diagnostics, "/tree/sizes/river/1/add_allin", 0) == nullptr);
  CHECK(find_diag(r.diagnostics, "/tree/add_allin", 0) == nullptr);
  json n = s;
  n["game"].erase("limit");
  CHECK(find_diag(gs::spot::check(n.dump()).diagnostics, "/tree/sizes/river/0/add_allin", 0) == nullptr);
}

TEST(spot_pl3_geometric_after_raise_every_street) {
  // Flop pot 55, stacks 500: the flop "e" is 84% of the pot (no warning at the root street), but the after-raise
  // bet list also plays on the river, where "e" is the all-in fraction (909%) and is clamped to the pot.
  json s = s3_pl();
  for (int i = 0; i < 2; ++i) s["seats"][i]["stack"] = 500;
  s["tree"]["one_size_after_raise"] = {{"bet", "e"}, {"raise", "3x"}};
  const auto r = gs::spot::check(s.dump());
  if (!r.ok()) std::printf("  %s\n", dump_diags(r.diagnostics).c_str());
  CHECK(r.ok());
  CHECK(find_diag(r.diagnostics, "/tree/one_size_after_raise/bet/0", 1) != nullptr);
  // The compiled tree does clamp an after-raise "e" bet: a river bet of exactly the pot (the regular river size
  // is 75%; an all-in is an all-in action).
  const gs::TreeConfig& tc = r.hu->tree;
  const gs::ActionTree t(tc);
  bool clamped = false;
  for (uint32_t i = 0; i < t.size(); ++i) {
    const gs::TreeNode& nd = t.node(i);
    if (nd.action.kind != gs::ActionKind::kBet || nd.street != gs::Street::kRiver || nd.parent < 0) continue;
    const gs::TreeNode& par = t.node(uint32_t(nd.parent));
    clamped = clamped || nd.action.amount == tc.starting_pot + par.commit[0] + par.commit[1];
  }
  CHECK(clamped);
}

TEST(spot_pl3_geometric_raise_count) {
  // Flop pot 55, stacks 200: ratio (55 + 400) / 55 = 8.27. bet_amounts' n for a raise drops by the raises before
  // it on the street (the opening bet not counted): with at most one raise per street the first raise keeps n
  // (flop 3: 51%, turn 2: 94%), with three it can reach n = 1 (364%); no cap: n can reach 1.
  auto run = [](json cap, const char* mode, int edit_cap = -1) {
    json s = s3_pl();
    for (int i = 0; i < 2; ++i) s["seats"][i]["stack"] = 200;
    s["tree"]["sizes"]["flop"][0]["raise"] = "e";
    s["tree"]["sizes"]["turn"][0]["raise"] = "e";
    s["tree"]["raise_cap"] = cap;
    if (mode) s["tree"]["cap_mode"] = mode;
    if (edit_cap >= 0)
      s["tree"]["edits"] = json::array({{{"op", "raise_cap"}, {"at", "-"}, {"cap", edit_cap}}});
    const auto r = gs::spot::check(s.dump());
    if (!r.ok()) std::printf("  %s\n", dump_diags(r.diagnostics).c_str());
    CHECK(r.ok());
    return std::make_pair(find_diag(r.diagnostics, "/tree/sizes/flop/0/raise/0", 1) != nullptr,
                          find_diag(r.diagnostics, "/tree/sizes/turn/0/raise/0", 1) != nullptr);
  };
  CHECK(run(json::array({1, 1, 1}), "limit") == std::make_pair(false, false));
  CHECK(run(json::array({2, 2, 2}), "max") == std::make_pair(false, false));  // the 2nd raise is the maximum
  CHECK(run(json::array({2, 2, 2}), "limit") == std::make_pair(false, true));  // flop n 2: 94%; turn n 1
  CHECK(run(json::array({3, 3, 3}), "limit") == std::make_pair(true, true));
  CHECK(run(nullptr, nullptr) == std::make_pair(true, true));
  // A raise_cap edit lifts the cap at its node (the root here: 0 raises + 2), so the bound counts it.
  CHECK(run(json::array({1, 1, 1}), "limit", 2) == std::make_pair(true, true));
}

TEST(spot_pl3_import_config_keeps_pot_limit) {
  // The configuration text is no-limit only; imported into a pot-limit spot its NoLimit cap mode (also the default
  // without a CapMode line) is "max", so the spot still checks.
  for (const char* text : {"#TreeBuilding#V2\n", "#TreeBuilding#V2\n#CapMode#NoLimit\n#CapEnabled#True\n#Cap#3\n"}) {
    for (bool tree_only : {true, false}) {
      const auto im = gs::spot::import_pio_config(text, s3_pl().dump(), tree_only);
      CHECK(im.status.ok());
      const json j = json::parse(im.spot_json);
      CHECK(j["game"]["limit"] == "pl");
      CHECK(j["tree"]["cap_mode"] == "max");
      const auto c = gs::spot::check(im.spot_json);
      if (!c.ok()) std::printf("  %s\n", dump_diags(c.diagnostics).c_str());
      CHECK(c.ok());
    }
  }
  const auto lim = gs::spot::import_pio_config("#TreeBuilding#V2\n#CapMode#Limit\n", s3_pl().dump(), true);
  CHECK(json::parse(lim.spot_json)["tree"]["cap_mode"] == "limit");
  // A no-limit base keeps "nl".
  const auto nl = gs::spot::import_pio_config("#TreeBuilding#V2\n", s3().dump(), true);
  CHECK(json::parse(nl.spot_json)["tree"]["cap_mode"] == "nl");
}

// PV1 (plo_scope.md §6): pot-limit hold'em with explicit sizes of at most the pot and the all-in rules off is the
// no-limit game: the same tree and the same solution bits (regrets and cumulative strategies after the same
// iterations of the same engine) on a river and a turn root.
TEST(spot_pl3_pv1_solution_bits_equal) {
  for (const char* board : {"QsJh2h4c7d", "QsJh2h4c"}) {
    const bool river = std::string(board).size() == 10;
    json nl = s3();
    nl["start"]["street"] = river ? "river" : "turn";
    nl["start"]["board"] = board;
    nl["seats"][0]["range"] = "QQ,JJ,AK,KQs,T9s,98s,A5s";
    nl["seats"][1]["range"] = "AA,KK,AQ,KJs,JTs,76s,QJs";
    nl["tree"]["add_allin_spr"] = 0;
    nl["tree"]["force_allin_spr"] = 0;
    nl["tree"]["sizes"]["turn"] = {{{"seat", "BB"}, {"bet", "50, 100"}, {"raise", "3x"}},
                                   {{"seat", "BTN"}, {"bet", "33, pot"}, {"raise", "pot"}}};
    nl["tree"]["sizes"]["river"] = {{{"seat", "BB"}, {"bet", "75"}, {"raise", "2.5x"}},
                                    {{"seat", "BTN"}, {"bet", "50, 100"}, {"raise", "60"}}};
    json pl = nl;
    pl["game"]["limit"] = "pl";
    pl["tree"]["cap_mode"] = "max";
    const gs::spot::HuSpot hn = gs::spot::compile(nl.dump());
    const gs::spot::HuSpot hp = gs::spot::compile(pl.dump());
    CHECK(hp.tree.limit == gs::BetLimit::kPotLimit);
    const gs::ActionTree tn(hn.tree), tp(hp.tree);
    CHECK(same_tree(tn, tp));
    std::printf("  PV1 %s root: %zu template nodes\n", river ? "river" : "turn", tp.size());
    gs::CpuSolverOptions o;
    o.num_threads = 1;
    gs::CpuSolver sn(tn, hn.board, hn.hands, o), sp(tp, hp.board, hp.hands, o);
    sn.iterate(25);
    sp.iterate(25);
    const gs::TreeLayout& L = sn.layout();
    for (const gs::ArrayKind k : {gs::ArrayKind::kRegret, gs::ArrayKind::kCumStrategy})
      CHECK(std::memcmp(sn.arena().at<std::byte>(L.region_offset(k)), sp.arena().at<std::byte>(L.region_offset(k)),
                        L.region_bytes(k)) == 0);
    const double en = sn.exploitability(), ep = sp.exploitability();
    CHECK(std::memcmp(&en, &ep, sizeof en) == 0);
  }
}

// A pot-limit hold'em spot solves on hu_postflop end to end (Build, Go, metrics), and its root offers no bet above
// the pot.
TEST(spot_pl3_plhe_solves_on_hu_postflop) {
  const char* spot =
      R"({"schema":"gs.spot/2","game":{"variant":"nlhe","limit":"pl","bb":2,"chip_unit":1},)"
      R"("start":{"street":"river","board":"QsJh2h8d3c","pot":100},)"
      R"("seats":[{"id":"BB","stack":400,"range":"QQ,JJ,AQs,KQs,T9s,76s,A2s"},{"id":"BTN","stack":400,"range":"AA,KK,AJs,QJs,A5s,T8s"}],)"
      R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"river":[{"seat":"BB","bet":"50,150,a","raise":"3x,a"},)"
      R"({"seat":"BTN","bet":"50,max","raise":"pot"}]}}})";
  const auto chk = gs::spot::check(spot);
  if (!chk.ok()) std::printf("  %s\n", dump_diags(chk.diagnostics).c_str());
  CHECK(chk.ok());
  gs::api::Status st;
  auto job = gs::session::JobCore::create(
      "hu_postflop",
      [](const std::string&, gs::api::Status&) -> std::unique_ptr<gs::session::SolveBackend> {
        return std::make_unique<gs::session::HuBackend>();
      },
      st, {});
  CHECK(st.ok());
  gs::api::EngineOptions eo;
  eo.threads = 2;
  eo.engine_json = R"({"backend":"cpu"})";
  auto wait_state = [&](gs::api::JobState s) {
    const auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60)) {
      if (job->progress(UINT64_MAX).state == s) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
  };
  CHECK(job->build(spot, eo).ok());
  CHECK(wait_state(gs::api::JobState::kReady));
  gs::api::NodeView root;
  gs::api::NodeQuery q;
  q.path = "-";
  q.fields = gs::api::kStrategy;
  CHECK(job->query(job->generation(), 1, [&](gs::session::SolveBackend& b) { root = b.node(q); }) ==
        gs::api::Code::kOk);
  CHECK(root.status.ok());
  std::string acts;
  for (const auto& a : root.header.actions) acts += (acts.empty() ? "" : " ") + a.token;
  std::printf("  PLHE river root actions: %s\n", acts.c_str());
  CHECK(acts == "X B50 B100");  // 150 and a are the pot (100)
  gs::api::Targets t;
  t.target_metric = 1.0;
  t.max_iterations = 2000;
  CHECK(job->go(t).ok());
  CHECK(wait_state(gs::api::JobState::kFinished));
  const gs::api::Progress p = job->progress(0);
  double expl = std::nan("");
  for (const auto& m : p.metrics)
    if (m.id == "exploitability_pct") expl = m.value;
  CHECK(expl <= 1.0);
}
