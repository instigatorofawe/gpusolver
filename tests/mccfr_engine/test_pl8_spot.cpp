// PL8 spot layer (docs/design/pl8.md §2.4): check_preflop_variant normalizes pot-limit and Omaha preflop spots
// (game.variant, game.limit, allow "max", PLO ranges) and equals check_preflop on every hold'em no-limit golden case;
// check_preflop (the API path) kept PL3r's refusals until PL8's second slice lifted them; the postflop projection carries game.limit and stays byte for
// byte the same for no-limit spots.
#include <filesystem>
#include <fstream>
#include <sstream>

#include "gpusolver/range.hpp"
#include "pl8_testing.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
using nlohmann::json;
using pl8test::Built;

namespace {

json golden() {
  std::ifstream f(fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "fixtures" / "mccfr" / "tree_counts.json");
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

std::string first_error(const gs::spot::CheckResult& r) {
  const auto* e = r.first_error();
  return e ? e->pointer + ": " + e->message : std::string();
}

}  // namespace

// Hold'em no-limit: the variant normalizer is check_preflop (normalized text, key, diagnostics), on every golden case.
TEST(pl8_spot_holdem_nl_unchanged) {
  const json g = golden();
  int cases = 0;
  for (const json& c : g["cases"]) {
    if (c.contains("game") && c["game"].value("limit", "nl") == "pl") continue;
    const std::string text = pl8test::case_spot(g, c).dump();
    const gs::spot::CheckResult a = gs::spot::check_preflop(text), b = gs::spot::check_preflop_variant(text);
    CHECK(a.normalized_json == b.normalized_json);
    CHECK(a.spot_key == b.spot_key);
    CHECK_EQ(a.diagnostics.size(), b.diagnostics.size());
    CHECK(a.normalized_json.find("\"limit\"") == std::string::npos);
    ++cases;
  }
  CHECK(cases >= 39);
}

// Pot-limit and Omaha spots: check_preflop_variant normalizes them; check_preflop, which refused them until PL8's
// second slice (pl8.md §10.6 5), is the same normalizer now.
TEST(pl8_spot_variant_normalization) {
  const json plo = pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules());
  const gs::spot::CheckResult lifted = gs::spot::check_preflop(plo.dump());
  CHECK(first_error(lifted) == std::string());
  const gs::spot::CheckResult ok = gs::spot::check_preflop_variant(plo.dump());
  CHECK(lifted.normalized_json == ok.normalized_json && lifted.spot_key == ok.spot_key);
  CHECK(first_error(ok) == std::string());
  const json n = json::parse(ok.normalized_json);
  CHECK(n["game"]["variant"].get<std::string>() == std::string("plo4"));
  CHECK(n["game"]["limit"].get<std::string>() == std::string("pl"));
  CHECK(n["tree"]["preflop"][0]["allow"].dump() == std::string(R"(["fold","check","call","max"])"));
  // The limit is the variant's default when absent; "allin" under pot-limit normalizes like "max".
  json plo_default = plo;
  plo_default["game"].erase("limit");
  json plo_allin = plo;
  plo_allin["tree"]["preflop"][0]["allow"] = {"fold", "check", "call", "allin"};
  CHECK(gs::spot::check_preflop_variant(plo_default.dump()).spot_key == ok.spot_key);
  CHECK(gs::spot::check_preflop_variant(plo_allin.dump()).spot_key == ok.spot_key);
  // Pot-limit hold'em: normalized with game.limit by both.
  const json plhe = pl8test::spot("nlhe", "pl", {10000, 10000}, pl8test::pot_rules());
  const gs::spot::CheckResult r2 = gs::spot::check_preflop(plhe.dump());
  CHECK(first_error(r2) == std::string());
  const gs::spot::CheckResult v2 = gs::spot::check_preflop_variant(plhe.dump());
  CHECK(r2.normalized_json == v2.normalized_json);
  CHECK(first_error(v2) == std::string());
  CHECK(json::parse(v2.normalized_json)["game"]["limit"].get<std::string>() == std::string("pl"));
  // No-limit Omaha writes "nl" (only hold'em no-limit leaves the limit out).
  const json nlo = pl8test::spot("plo4", "nl", {10000, 10000}, pl8test::pot_rules());
  const gs::spot::CheckResult v3 = gs::spot::check_preflop_variant(nlo.dump());
  CHECK(json::parse(v3.normalized_json)["game"]["limit"].get<std::string>() == std::string("nl"));
  CHECK(v3.spot_key != ok.spot_key && v2.spot_key != ok.spot_key);
  // PLO5 / PLO6 seat limits of the deck (the rule layer's).
  const json plo6 = pl8test::spot("plo6", "pl", std::vector<int>(8, 10000), pl8test::pot_rules());
  CHECK(gs::spot::check_preflop_variant(plo6.dump()).first_error() != nullptr);
}

// Omaha ranges: the PLO grammar, normalized; a full range stays absent; errors at the seat's range.
TEST(pl8_spot_plo_ranges) {
  json s = pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules());
  s["seats"][0]["range"] = "AA**";
  const gs::spot::CheckResult r = gs::spot::check_preflop_variant(s.dump());
  CHECK(first_error(r) == std::string());
  const json n = json::parse(r.normalized_json);
  CHECK(n["seats"][0].contains("range"));
  CHECK(!n["seats"][1].contains("range"));
  std::printf("  AA** normalizes to \"%s\"\n", n["seats"][0]["range"].get<std::string>().c_str());
  json bad = s;
  bad["seats"][1]["range"] = "AKs";  // a hold'em token
  const gs::spot::CheckResult rb = gs::spot::check_preflop_variant(bad.dump());
  CHECK(rb.first_error() && rb.first_error()->pointer == "/seats/1/range");
}

// Omaha ranges the variant game would refuse are refused here first: PLO6 explicit ranges (the game deals PLO6 from
// full ranges only; no 20M-hand evaluation) and ranges that cannot be dealt together (the exact K-card search).
TEST(pl8_spot_plo_ranges_the_game_refuses) {
  auto err_at = [](const json& s) {
    const gs::spot::CheckResult r = gs::spot::check_preflop_variant(s.dump());
    return r.first_error() ? r.first_error()->pointer : std::string();
  };
  json six = pl8test::spot("plo6", "pl", {10000, 10000}, pl8test::pot_rules());
  six["seats"][0]["range"] = "AA****";
  CHECK(err_at(six) == std::string("/seats/0/range"));
  six["seats"][0]["range"] = "******";  // the full range: accepted, normalized away
  const gs::spot::CheckResult full6 = gs::spot::check_preflop_variant(six.dump());
  CHECK(first_error(full6) == std::string());
  CHECK(!json::parse(full6.normalized_json)["seats"][0].contains("range"));

  json quads = pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules());
  quads["seats"][0]["range"] = quads["seats"][1]["range"] = "AsAhAdAc";
  CHECK(err_at(quads) == std::string("/seats"));
  json aces3 = pl8test::spot("plo4", "pl", {10000, 10000, 10000}, pl8test::pot_rules());
  for (int i = 0; i < 3; ++i) aces3["seats"][size_t(i)]["range"] = "AA**";  // three seats, two aces each
  CHECK(err_at(aces3) == std::string("/seats"));
  aces3["seats"][2].erase("range");  // two seats with two aces each, one full seat: deals
  CHECK(err_at(aces3) == std::string());
  json five = pl8test::spot("plo5", "pl", {10000, 10000}, pl8test::pot_rules());
  five["seats"][0]["range"] = "AAA**";
  five["seats"][1]["range"] = "AA***";  // needs 5 aces
  CHECK(err_at(five) == std::string("/seats"));

  // The search itself: kNo for an empty list, a card both seats need (the counting bound) or an exhausted search, kYes
  // when one choice per seat is disjoint, kUnknown when the budget runs out first.
  const gs::CardMask a = 0x3, b = 0x6, c = 0xC;  // 2c2d, 2d2h, 2h2s
  const std::vector<std::vector<gs::CardMask>> yes = {{a, c}, {b, a}}, shared = {{a}, {b}}, none = {{a}, {}},
                                               searched = {{a, c}, {b}};
  CHECK(gs::hands_dealable(yes) == gs::Dealable::kYes);
  CHECK(gs::hands_dealable(shared) == gs::Dealable::kNo);
  CHECK(gs::hands_dealable(none) == gs::Dealable::kNo);
  CHECK(gs::hands_dealable(searched) == gs::Dealable::kNo);
  CHECK(gs::hands_dealable(searched, 1) == gs::Dealable::kUnknown);
}

// The projection of a flop root carries game.limit; no-limit projections are unchanged (no limit key).
TEST(pl8_spot_projection_carries_limit) {
  const json entry = pl8test::small_entry("a");
  const Built pl = pl8test::build(pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules(), 0, false,
                                                json::array({entry})));
  const Built nl = pl8test::build(pl8test::spot("nlhe", "nl", {10000, 10000}, pl8test::menu_rules(), 0, false,
                                                json::array({pl8test::small_entry("3x")})),
                                  true);
  CHECK(pl.bp && nl.bp);
  const json pj = json::parse(pl.bp->root_spot(0, gs::spot::kTemplateBoard));
  CHECK(pj["game"]["limit"].get<std::string>() == std::string("pl"));
  CHECK(pj["game"]["variant"].get<std::string>() == std::string("nlhe"));
  const json nj = json::parse(nl.bp->root_spot(0, gs::spot::kTemplateBoard));
  CHECK(!nj["game"].contains("limit"));
  // Three-way projections too.
  const Built pl3 = pl8test::build(pl8test::spot("plo4", "pl", {10000, 10000, 10000}, pl8test::pot_rules(), 0, false,
                                                 json::array({entry, pl8test::coarse3_entry()}), 3));
  int three = 0;
  for (int r = 0; r < int(pl3.bp->roots().size()); ++r) {
    if (pl3.bp->root(r).players != 3) continue;
    const json j = json::parse(pl3.bp->root_spot_n(r, gs::spot::kTemplateBoard));
    CHECK(j["game"]["limit"].get<std::string>() == std::string("pl"));
    ++three;
  }
  CHECK(three > 0);
}
