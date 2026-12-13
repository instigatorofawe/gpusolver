// E4 / E4b spot adapter tests (contract C2 and its C1 slice): canonical form and goldens, check_spot
// pointers, Pio size grammar, Pio global options compiled to TreeConfig, normalization and spot key version 3,
// estimate(), the river-root solve, and PioSOLVER tree configuration text import / export.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "../test_framework.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "hybrid/host_device.hpp"
#include "nlohmann/json.hpp"
#include "spot/spot.hpp"
#include "spot/spot_key.hpp"
#include "test_spot_util.hpp"

using json = nlohmann::json;
using gs::test_spot::read_file;
using gs::test_spot::source_path;

#define CHECK_STR(a, b)                                                                                    \
  do {                                                                                                     \
    const std::string gs_x_ = (a), gs_y_ = (b);                                                            \
    if (gs_x_ != gs_y_)                                                                                    \
      ::gs::test::report(__FILE__, __LINE__, "CHECK_STR(" #a "): \"" + gs_x_ + "\" vs \"" + gs_y_ + "\""); \
  } while (0)

namespace {

const char* kGoldens[] = {"S3_QsJh2h", "S3_QsJh2d", "S4_QsJh2h"};

json golden_doc(const std::string& name) {
  return json::parse(read_file(source_path("schemas/examples/" + name + ".ispot")));
}
json s3() { return golden_doc("S3_QsJh2h")["spot"]; }

uint64_t tree_hash(const gs::ActionTree& t) {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t v) {
    for (int i = 0; i < 8; ++i) h = (h ^ ((v >> (8 * i)) & 0xff)) * 1099511628211ull;
  };
  mix(t.size());
  for (const gs::TreeNode& n : t.nodes()) {
    mix(uint64_t(n.kind) | uint64_t(n.street) << 8 | uint64_t(n.player) << 16 |
        uint64_t(n.num_children) << 24);
    mix(n.depth | uint64_t(n.runout) << 16);
    mix(uint64_t(int64_t(n.parent)));
    mix(n.first_child);
    mix(uint64_t(n.action.kind) | uint64_t(uint32_t(n.action.amount)) << 8);
    mix(uint64_t(uint32_t(n.commit[0])) | uint64_t(uint32_t(n.commit[1])) << 32);
  }
  for (uint32_t c : t.child_ids()) mix(c);
  return h;
}
uint64_t tree_hash(const gs::TreeConfig& c) { return tree_hash(gs::ActionTree(c)); }

gs::TreeConfig bench_cfg(const char* fb, const char* fr, const char* tb, const char* tr, const char* rb,
                         const char* rr) {
  gs::TreeConfig c;
  c.initial_street = gs::Street::kFlop;
  c.starting_pot = 55;
  c.effective_stack = 975;
  c.set_sizes(gs::Street::kFlop, gs::BetSizeOptions::parse(fb, fr));
  c.set_sizes(gs::Street::kTurn, gs::BetSizeOptions::parse(tb, tr));
  c.set_sizes(gs::Street::kRiver, gs::BetSizeOptions::parse(rb, rr));
  return c;  // engine defaults 1.5 / 0.15 / 0.1, as in bench/solve
}

// Diagnostic with the given pointer and minimum severity, or nullptr.
const gs::api::Diagnostic* find_diag(const gs::api::DiagnosticVec& d, const std::string& ptr, int sev) {
  for (const auto& x : d)
    if (x.pointer == ptr && x.severity >= sev) return &x;
  return nullptr;
}
std::string dump_diags(const gs::api::DiagnosticVec& d) {
  std::string s;
  for (const auto& x : d)
    s += "[" + std::to_string(x.severity) + " " + x.pointer + " L" + std::to_string(x.line) + "] " +
         x.message + "; ";
  return s;
}

}  // namespace

// ---- C2: canonical form ---------------------------------------------------------------------------------

TEST(spot_canonical_vectors) {
  const json v = json::parse(read_file(source_path("tests/fixtures/spot/vectors.json")));
  CHECK(v.size() >= 4);
  for (const json& x : v) CHECK_STR(gs::spot::canonicalize(x["in"].dump()), x["out"].get<std::string>());
  // Number forms (Python repr, schemas/README.md §3).
  CHECK_STR(gs::spot::canonicalize("[1e16, 1.5e-7, 0.0001, 123.25, 1e300, -2.5, 9007199254740993.0]"),
            "[1e+16,1.5e-07,0.0001,123.25,1e+300,-2.5,9007199254740992.0]");
}

TEST(spot_goldens_canonical_round_trip) {
  for (const char* g : kGoldens) {
    const std::string text = read_file(source_path(std::string("schemas/examples/") + g + ".ispot"));
    const std::string want =
        read_file(source_path(std::string("tests/fixtures/spot/") + g + ".canonical.json"));
    CHECK_STR(gs::spot::canonicalize(text), want);
    CHECK_STR(gs::spot::canonicalize(want), want);  // idempotent
  }
}

TEST(spot_goldens_check_and_compile_bench_trees) {
  for (const char* g : kGoldens) {
    const gs::api::SpotCheck c =
        gs::api::check_spot(read_file(source_path(std::string("schemas/examples/") + g + ".ispot")));
    CHECK(c.status.ok());
    if (!c.status.ok()) std::fprintf(stderr, "  %s: %s\n", g, dump_diags(c.diagnostics).c_str());
    CHECK(c.spot_key.rfind("3:", 0) == 0 && c.spot_key.size() == 34);
    // Normalization is idempotent and keeps the meaning: same normalized text and key, same tree.
    const gs::api::SpotCheck again = gs::api::check_spot(c.normalized_json);
    CHECK_STR(again.normalized_json, c.normalized_json);
    CHECK_STR(again.spot_key, c.spot_key);
    const gs::spot::HuSpot a =
        gs::spot::compile(read_file(source_path(std::string("schemas/examples/") + g + ".ispot")));
    const gs::spot::HuSpot b = gs::spot::compile(c.normalized_json);
    CHECK_EQ(tree_hash(a.tree), tree_hash(b.tree));
    CHECK(a.seat_id[0] == "BB" && a.seat_id[1] == "BTN");
    CHECK_EQ(a.hands[0].size(), 372);
    CHECK_EQ(a.hands[1].size(), 483);
  }
  // The goldens are the bench spots: S3 = flop 33%, turn / river 75% + 3x; S4 = 33/75 + 3x, 50/100 + 3x.
  const gs::spot::HuSpot s3s = gs::spot::compile(golden_doc("S3_QsJh2h").dump());
  const gs::spot::HuSpot s4s = gs::spot::compile(golden_doc("S4_QsJh2h").dump());
  CHECK_EQ(tree_hash(s3s.tree), tree_hash(bench_cfg("33%", "", "75%", "3x", "75%", "3x")));
  CHECK_EQ(tree_hash(s4s.tree), tree_hash(bench_cfg("33%, 75%", "3x", "50%, 100%", "3x", "50%, 100%", "3x")));
  // The bench S3 tree from tree_info / bench/solve: the same bits as before E4b.
  CHECK_EQ(gs::ActionTree(s3s.tree).size(),
           gs::ActionTree(bench_cfg("33%", "", "75%", "3x", "75%", "3x")).size());
}

TEST(spot_key_v3_stable_and_format_independent) {
  const gs::api::SpotCheck a = gs::api::check_spot(s3().dump());
  // Recorded on first implementation (MC0b); a change means every stored spot key changes (needs version 4).
  CHECK_STR(a.spot_key, "3:286e481d05ad6994041b450747c1558f");
  json s3_bb2 = s3();
  s3_bb2["game"]["bb"] = 2;
  CHECK_STR(gs::api::check_spot(s3_bb2.dump()).spot_key, "3:e71237c0e9c13146c3b17711fae1e362");
  CHECK_STR(a.spot_key, gs::spot::spot_key(s3().dump()).spot_key);
  CHECK_STR(gs::spot::sha256_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  // FIPS 180-4 / NIST vectors: empty, the 448-bit two-block message, and one million 'a' (portable SHA-256).
  CHECK_STR(gs::spot::sha256_hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK_STR(gs::spot::sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  CHECK_STR(gs::spot::sha256_hex(std::string(1000000, 'a')),
            "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  // Same spot written differently: whitespace, member order, engine syntax, flop order, defaults spelled out.
  json b = s3();
  b["start"]["board"] = "2hJhQs";
  b["tree"]["syntax"] = "engine";
  for (const char* st : {"flop", "turn", "river"})
    for (json& e : b["tree"]["sizes"][st]) {
      std::string bet = e["bet"];
      if (!bet.empty()) e["bet"] = bet + "%";
    }
  b["seats"][0]["range"] = gs::Range::parse(b["seats"][0]["range"].get<std::string>()).to_string();
  b["game"]["sb"] = 5;  // the default small blind (bb / 2), spelled out
  b["game"]["ante"] = {{"mode", "none"}};
  b["game"]["rake"]["no_flop_no_drop"] = true;
  CHECK_STR(gs::api::check_spot(b.dump(2)).spot_key, a.spot_key);
  // A different spot: different key.
  json c = s3();
  c["start"]["pot"] = 56;
  CHECK(gs::api::check_spot(c.dump()).spot_key != a.spot_key);
  // Engine options are not in the spot: the .ispot's engine block does not change the key.
  json d = golden_doc("S3_QsJh2h");
  d["engine"]["options"]["backend"] = "cpu";
  CHECK_STR(gs::api::check_spot(d.dump()).spot_key, a.spot_key);
}

TEST(spot_normalized_fixture_fixed_point) {
  // tests/fixtures/spot/pio_options.normalized.json (also decoded / re-encoded by Swift's
  // CanonicalJSONTests.normalizedPioOptionsRoundTrip): normalizing it again changes nothing.
  const std::string text = read_file(source_path("tests/fixtures/spot/pio_options.normalized.json"));
  const auto c = gs::api::check_spot(text);
  CHECK(c.status.ok());
  CHECK_STR(c.normalized_json, text);
}

// ---- C2: check_spot diagnostics (schemas/diagnostics.md) ------------------------------------------------

TEST(spot_check_pointers) {
  struct Case {
    std::function<void(json&)> edit;
    std::string pointer;
    int severity;
  };
  const std::vector<Case> cases = {
      {[](json& s) { s["schema"] = "gs.spot/3"; }, "/schema", 2},
      {[](json& s) { s["schema"] = "gs.spot/1"; }, "/schema", 2},
      {[](json& s) { s["game"]["sb"] = 20; }, "/game/sb", 2},
      {[](json& s) { s["game"]["ante"] = {{"mode", "straddle"}}; }, "/game/ante/mode", 2},
      {[](json& s) { s["game"]["ante"] = 5; }, "/game/ante", 2},
      {[](json& s) { s["game"]["rake"]["no_flop_no_drop"] = 1; }, "/game/rake/no_flop_no_drop", 2},
      // UA5: cap tiers (by players who saw the flop in a postflop spot; diagnostics at the member that is wrong).
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = {{"by", "saw_flop"}, {"tiers", json::array()}}; }, "/game/rake/cap_tiers/tiers", 2},
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = {{"by", "dealt"}, {"tiers", {{{"players_gte", 2}, {"cap", 3}}}}}; }, "/game/rake/cap_tiers/by", 2},
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = {{"by", "seen"}, {"tiers", {{{"players_gte", 2}, {"cap", 3}}}}}; }, "/game/rake/cap_tiers/by", 2},
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = {{"tiers", {{{"players_gte", 2}, {"cap", 3}}}}}; }, "/game/rake/cap_tiers/by", 2},
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = 5; }, "/game/rake/cap_tiers", 2},
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = {{"by", "saw_flop"}, {"tiers", {{{"players_gte", 2}, {"cap", 3}}}}, {"x", 1}}; }, "/game/rake/cap_tiers/x", 2},
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = {{"by", "saw_flop"}, {"tiers", {{{"players_gte", 1}, {"cap", 3}}}}}; }, "/game/rake/cap_tiers/tiers/0/players_gte", 2},
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = {{"by", "saw_flop"}, {"tiers", {{{"players_gte", 2.5}, {"cap", 3}}}}}; }, "/game/rake/cap_tiers/tiers/0/players_gte", 2},
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = {{"by", "saw_flop"}, {"tiers", {{{"players_gte", 2}}}}}; }, "/game/rake/cap_tiers/tiers/0/cap", 2},
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = {{"by", "saw_flop"}, {"tiers", {{{"players_gte", 2}, {"cap", -1}}}}}; }, "/game/rake/cap_tiers/tiers/0/cap", 2},
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = {{"by", "saw_flop"}, {"tiers", {{{"players_gte", 2}, {"cap", 3}, {"min", 1}}}}}; }, "/game/rake/cap_tiers/tiers/0/min", 2},
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = {{"by", "saw_flop"}, {"tiers", {{{"players_gte", 3}, {"cap", 3}}, {{"players_gte", 2}, {"cap", 2}}}}}; }, "/game/rake/cap_tiers/tiers/1/players_gte", 2},
      {[](json& s) { s["game"]["rake"]["cap_tiers"] = {{"by", "saw_flop"}, {"tiers", {{{"players_gte", 2}, {"cap", 3}}, {{"players_gte", 3}, {"cap", 4}}}}}; }, "/game/rake/cap_tiers/tiers/1/players_gte", 1},
      {[](json& s) { s["game"]["variant"] = "plo"; }, "/game/variant", 2},
      {[](json& s) { s["game"]["bb"] = 0; }, "/game/bb", 2},
      {[](json& s) { s["game"]["rake"]["pct"] = 150; }, "/game/rake/pct", 2},
      {[](json& s) { s["game"]["rake"]["pct"] = 5; s["game"]["rake"]["cap"] = 0; }, "/game/rake/cap", 1},
      {[](json& s) { s["game"]["rake"]["cap"] = -1; }, "/game/rake/cap", 2},
      {[](json& s) { s["game"]["chip_unit"] = 0; }, "/game/chip_unit", 2},
      {[](json& s) { s["start"]["pot"] = 55.5; }, "/game/chip_unit", 2},
      {[](json& s) { s["seats"].erase(1); }, "/seats", 2},
      {[](json& s) { s["seats"][1]["id"] = "BB"; }, "/seats/1/id", 2},
      {[](json& s) { s["seats"][1]["id"] = "B:TN"; }, "/seats/1/id", 2},
      {[](json& s) { s["seats"][1]["stack"] = 0; }, "/seats/1/stack", 2},
      {[](json& s) { s["seats"][1]["stack"] = 900; }, "/seats/0/stack", 1},
      {[](json& s) { s["seats"][1]["role"] = "OOP"; }, "/seats/1/role", 2},
      // Three seats are nlhe_mccfr's (MC14, check_multiway); four are refused.
      {[](json& s) {
         s["seats"].push_back({{"id", "CO"}, {"stack", 975}, {"range", "AA"}});
         s["seats"].push_back({{"id", "HJ"}, {"stack", 975}, {"range", "KK"}});
       },
       "/seats", 2},
      {[](json& s) { s["start"]["street"] = "preflop"; }, "/start/street", 2},
      {[](json& s) { s["start"]["board"] = "QsJh2"; }, "/start/board", 2},
      {[](json& s) { s["start"]["board"] = "QsQs2h"; }, "/start/board", 2},
      {[](json& s) { s["start"]["board"] = "QsJh2h4c"; }, "/start/board", 2},
      {[](json& s) { s["start"]["pot"] = 0; }, "/start/pot", 2},
      {[](json& s) { s["start"]["to_act"] = "BB"; }, "/start/to_act", 2},  // gs.spot/1 members are gone
      {[](json& s) { s["ranges"] = {{"BB", "AA"}}; }, "/ranges", 2},
      {[](json& s) { s["players"] = json::array(); }, "/players", 2},
      {[](json& s) { s["seats"][0]["committed"] = 50; s["seats"][1]["committed"] = 50; }, "/seats/1/committed", 1},
      {[](json& s) { s["seats"][0]["committed"] = -1; }, "/seats/0/committed", 2},
      {[](json& s) { s["seats"][0]["range"] = "AA,ZZ"; }, "/seats/0/range", 2},
      {[](json& s) { s["seats"][0]["range"] = ""; }, "/seats/0/range", 2},
      {[](json& s) { s["seats"][0]["range"] = "QsJh"; }, "/seats/0/range", 2},  // every combo blocked by the board
      {[](json& s) { s["seats"][1].erase("range"); }, "/seats/1/range", 2},
      {[](json& s) { s["tree"] = {{"kind", "rules"}, {"rules", json::array()}}; }, "/tree/kind", 2},
      {[](json& s) { s["tree"]["sizes"]["flop"][0]["role"] = "OOP"; }, "/tree/sizes/flop/0", 2},
      {[](json& s) { s["tree"]["sizes"]["flop"][0].erase("seat"); s["tree"]["sizes"]["flop"][0]["role"] = "IP"; },
       "/tree/sizes/flop/1/seat", 2},  // IP twice: by role, then by id
      {[](json& s) { s["tree"]["sizes"]["flop"][0].erase("seat"); s["tree"]["sizes"]["flop"][0]["role"] = "X"; },
       "/tree/sizes/flop/0/role", 2},
      {[](json& s) { s["tree"]["syntax"] = "gto"; }, "/tree/syntax", 2},
      {[](json& s) { s["tree"]["sizes"]["flop"][0]["seat"] = "SB"; }, "/tree/sizes/flop/0/seat", 2},
      {[](json& s) { s["tree"]["sizes"]["flop"][1]["seat"] = "BB"; }, "/tree/sizes/flop/1/seat", 2},
      {[](json& s) { s["tree"]["sizes"]["flop"][0]["bet"] = "33, 7q"; }, "/tree/sizes/flop/0/bet", 2},
      {[](json& s) { s["tree"]["sizes"]["turn"][0]["raise"] = "1.5x"; }, "/tree/sizes/turn/0/raise", 2},
      {[](json& s) { s["tree"]["sizes"]["turn"][0]["bet"] = "3x"; }, "/tree/sizes/turn/0/bet", 2},
      {[](json& s) { s["tree"]["sizes"]["donk"]["turn"] = "zz"; }, "/tree/sizes/donk/turn", 2},
      {[](json& s) { s["tree"]["add_allin_spr"] = -1; }, "/tree/add_allin_spr", 2},
      {[](json& s) { s["tree"]["force_allin_spr"] = -1; }, "/tree/force_allin_spr", 2},
      {[](json& s) { s["tree"]["merging"] = -1; }, "/tree/merging", 2},
      {[](json& s) { s["tree"]["allin_threshold_pct_stack"] = 150; }, "/tree/allin_threshold_pct_stack", 2},
      {[](json& s) { s["tree"]["add_allin"] = {{"max_pot_pct", -1}}; }, "/tree/add_allin/max_pot_pct", 2},
      {[](json& s) { s["tree"]["raise_cap"] = {1, 2}; }, "/tree/raise_cap", 2},
      {[](json& s) { s["tree"]["raise_cap"] = {1, -2, 3}; }, "/tree/raise_cap", 2},
      {[](json& s) { s["tree"]["cap_mode"] = "pot"; }, "/tree/cap_mode", 2},
      {[](json& s) { s["tree"]["force_flop"] = "always"; }, "/tree/force_flop", 2},
      {[](json& s) { s["tree"]["min_bet"] = 2000; }, "/tree/min_bet", 2},
      {[](json& s) { s["tree"]["min_bet"] = -1; }, "/tree/min_bet", 2},
      {[](json& s) { s["tree"]["one_size_after_raise"] = {{"bet", "zz"}}; }, "/tree/one_size_after_raise/bet",
       2},
      {[](json& s) { s["tree"]["one_size_after_raise"] = {{"raise", "1x"}}; },
       "/tree/one_size_after_raise/raise", 2},
      {[](json& s) { s["tree"]["edits"] = json::array({json::object()}); }, "/tree/edits/0/op", 2},
      {[](json& s) { s["tree"]["unknown_option"] = true; }, "/tree/unknown_option", 2},
      {[](json& s) {
         s["start"]["street"] = "turn";
         s["start"]["board"] = "QsJh2h4c";
       },
       "/tree/sizes/flop", 1},
      {[](json& s) {
         s["tree"]["force_flop"] = "oop_bet";
         s["start"]["street"] = "turn";
         s["start"]["board"] = "QsJh2h4c";
       },
       "/tree/force_flop", 1},
      {[](json& s) {
         s["tree"]["merging"] = 0;
         s["tree"]["sizes"]["flop"][0]["bet"] = "10,20,30,40,50,60,70,80,90,100,110,120,130,140,150,160";
       },
       "/tree", 2},  // 17 actions > kMaxActions
      {[](json& s) {
         s["tree"]["sizes"]["flop"][1]["dont_3bet"] = true;
         s["tree"]["sizes"]["flop"][0]["dont_3bet"] = true;
       },
       "/tree/sizes/flop/0/dont_3bet", 1},
  };
  for (size_t i = 0; i < cases.size(); ++i) {
    json s = s3();
    cases[i].edit(s);
    const gs::api::SpotCheck c = gs::api::check_spot(s.dump());
    const auto* d = find_diag(c.diagnostics, cases[i].pointer, cases[i].severity);
    if (!d || (cases[i].severity == 2) == c.status.ok()) {
      ::gs::test::report(
          __FILE__, __LINE__,
          "case " + std::to_string(i) + " (" + cases[i].pointer + "): " + dump_diags(c.diagnostics));
    }
    if (cases[i].severity < 2 && !c.status.ok())
      ::gs::test::report(__FILE__, __LINE__,
                         "case " + std::to_string(i) + " should not fail: " + dump_diags(c.diagnostics));
  }
  // Not JSON / not an object / a gs.spotdoc/2 (pointers prefixed with /spot).
  CHECK(find_diag(gs::api::check_spot("{").diagnostics, "", 2));
  CHECK(find_diag(gs::api::check_spot("[]").diagnostics, "", 2));
  json doc = golden_doc("S3_QsJh2h");
  doc["spot"]["start"]["pot"] = -5;
  const auto dc = gs::api::check_spot(doc.dump());
  CHECK(find_diag(dc.diagnostics, "/spot/start/pot", 2));
  CHECK_STR(dc.status.location, "/spot/start/pot");
  // The job build path throws with the pointer.
  bool threw = false;
  try {
    gs::spot::compile(doc.dump());
  } catch (const gs::spot::SpotError& e) {
    threw = e.pointer == "/spot/start/pot";
  }
  CHECK(threw);
}

// ---- Pio size grammar -----------------------------------------------------------------------------------

TEST(spot_pio_size_grammar) {
  using gs::api::parse_sizes;
  struct Ok {
    const char* in;
    bool raise, pio;
    const char* engine;
  };
  for (const Ok& c : std::vector<Ok>{{"33, 75, a", false, true, "33%, 75%, a"},
                                     {" 33 ,75.5 ", false, true, "33%, 75.5%"},
                                     {"20c", false, true, "20c"},
                                     {"2.5c", false, true, "2.5c"},
                                     {"3x, 2x, 2.5X", true, true, "3x, 2x, 2.5x"},
                                     {"e, 2e, a", false, true, "e, 2e, a"},
                                     {"33%, e50%, 20c3r", true, true, "33%, e50%, 20c3r"},
                                     {"", false, true, ""},
                                     {"33%, 1.5x, 2e75%", true, false, "33%, 1.5x, 2e75%"}}) {
    const auto r = parse_sizes(c.in, c.raise, c.pio);
    CHECK(r.status.ok());
    CHECK_STR(r.normalized, c.engine);
  }
  struct Bad {
    const char* in;
    bool raise, pio;
    int pos;
  };
  for (const Bad& c : std::vector<Bad>{{"33, 7q", false, true, 4},
                                       {"3x", false, true, 0},       // x on a bet
                                       {"33, 1.5x", true, true, 4},  // below the 2x minimum raise
                                       {"33", false, false, 0},      // bare number in engine syntax
                                       {"33,,75", false, true, 3},
                                       {"0", false, true, 0},
                                       {"20c3r", false, true, 0}}) {
    const auto r = parse_sizes(c.in, c.raise, c.pio);
    CHECK(r.status.code == gs::api::Code::kParseError);
    CHECK_EQ(r.error_pos, c.pos);
    CHECK(!r.status.message.empty());
  }
  // Pio and engine syntax build identical BetSizes (bit for bit: 33 / 100, not 0.33 rounded elsewhere).
  const auto pio =
      gs::spot::to_bet_sizes(gs::spot::parse_size_list("33, 75, 3x, 20c, e, 2e, a", true, true).items, 1);
  const auto eng = gs::parse_bet_sizes("33%, 75%, 3x, 20c, e, 2e, a", true);
  CHECK(pio == eng);
  // Pio export form.
  std::vector<std::string> dropped;
  CHECK_STR(gs::spot::pio_text(
                gs::spot::parse_size_list("33%, 3x, 20c, 2e, a, e50%, 10c2r", true, false).items, &dropped),
            "33, 3x, 20c, 2e, a");
  CHECK_EQ(dropped.size(), size_t(2));
  // Constants scale with the chip unit and must be whole units.
  CHECK(gs::spot::to_bet_sizes(gs::spot::parse_size_list("2.5c", false, true).items, 0.5)[0] ==
        gs::BetSize::constant(5));
  bool threw = false;
  try {
    gs::spot::to_bet_sizes(gs::spot::parse_size_list("2.3c", false, true).items, 0.5);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// ---- Pio global options -> TreeConfig (E4 / E4b) --------------------------------------------------------

TEST(spot_pio_options_compile) {
  json s = s3();
  s["tree"]["add_allin_spr"] = 0;
  s["tree"]["force_allin_spr"] = 0;
  s["tree"]["merging"] = 0;
  s["tree"]["allin_threshold_pct_stack"] = 67;
  s["tree"]["add_allin"] = {{"max_pot_pct", 300}};
  s["tree"]["sizes"]["turn"][0]["add_allin"] = false;  // per seat override: BB on the turn
  s["tree"]["raise_cap"] = {2, nullptr, 1};
  s["tree"]["cap_mode"] = "limit";
  s["tree"]["dont_3bet"] = true;
  s["tree"]["force_flop"] = "oop_check_ip_bet";
  s["tree"]["min_bet"] = 4;
  s["tree"]["one_size_after_raise"] = {{"bet", "50"}, {"raise", "2.5x"}};
  s["tree"]["sizes"]["donk"] = {{"turn", "none"}, {"river", "25, 50"}};
  const gs::spot::HuSpot h = gs::spot::compile(s.dump());
  const gs::TreeConfig& c = h.tree;
  CHECK(c.pio.allin_threshold && std::fabs(*c.pio.allin_threshold - 0.67) < 1e-15);
  CHECK(c.pio.add_allin[0][0] && c.pio.add_allin[0][1] && !c.pio.add_allin[1][0] && c.pio.add_allin[1][1]);
  CHECK(c.pio.add_allin[2][0] && c.pio.add_allin[2][1]);
  CHECK_NEAR(c.pio.add_allin_max_pot, 3.0, 1e-15);
  CHECK(c.max_raises[0] == 2 && c.max_raises[1] == -1 && c.max_raises[2] == 1);
  CHECK(!c.pio.cap_allin);
  CHECK(c.pio.dont_3bet[0] && c.pio.dont_3bet[1] && c.pio.dont_3bet[2]);
  CHECK(c.pio.force_flop == gs::PioTreeOptions::ForceFlop::kOopCheckIpBet);
  CHECK_EQ(c.pio.min_bet, 4);
  CHECK(c.pio.after_raise && c.pio.after_raise->bet == gs::parse_bet_sizes("50%", false) &&
        c.pio.after_raise->raise == gs::parse_bet_sizes("2.5x", true));
  CHECK(c.donk_sizes[1] && c.donk_sizes[1]->empty());
  CHECK(c.donk_sizes[2] && *c.donk_sizes[2] == gs::parse_bet_sizes("25%, 50%", false));
  CHECK(c.add_allin_threshold == 0 && c.force_allin_threshold == 0 && c.merging_threshold == 0);
  // The same tree built by hand.
  gs::TreeConfig hand = bench_cfg("33%", "", "75%", "3x", "75%", "3x");
  hand.add_allin_threshold = hand.force_allin_threshold = hand.merging_threshold = 0;
  hand.pio.allin_threshold = 67 / 100.0;
  hand.pio.add_allin = {{{true, true}, {false, true}, {true, true}}};
  hand.pio.add_allin_max_pot = 300 / 100.0;
  hand.max_raises = {2, -1, 1};
  hand.pio.dont_3bet = {true, true, true};
  hand.pio.force_flop = gs::PioTreeOptions::ForceFlop::kOopCheckIpBet;
  hand.pio.min_bet = 4;
  hand.pio.after_raise = gs::BetSizeOptions::parse("50%", "2.5x");
  hand.donk_sizes[1] = std::vector<gs::BetSize>{};
  hand.donk_sizes[2] = gs::parse_bet_sizes("25%, 50%", false);
  CHECK_EQ(tree_hash(c), tree_hash(hand));
  // Normalized form keeps every option (and round-trips to the same tree).
  const auto n = gs::api::check_spot(s.dump());
  CHECK(n.status.ok());
  CHECK_EQ(tree_hash(gs::spot::compile(n.normalized_json).tree), tree_hash(hand));
  // cap_mode nl (the default) sets the NL cap behaviour; raise_cap null leaves it off.
  s["tree"]["cap_mode"] = "nl";
  CHECK(gs::spot::compile(s.dump()).tree.pio.cap_allin);
  s["tree"]["raise_cap"] = nullptr;
  CHECK(!gs::spot::compile(s.dump()).tree.pio.cap_allin);
  // Schema bounds are engine bounds: 0% threshold (every bet all-in) and a 0% all-in limit (never added).
  s["tree"]["allin_threshold_pct_stack"] = 0;
  s["tree"]["add_allin"] = {{"max_pot_pct", 0}};
  s["tree"]["force_flop"] = "none";
  CHECK(gs::api::check_spot(s.dump()).status.ok());
  const gs::ActionTree zero(gs::spot::compile(s.dump()).tree);
  CHECK_EQ(zero.children(0).size(), size_t(2));  // X, A975
  for (uint32_t c : zero.children(0)) CHECK(zero.node(c).action.kind != gs::ActionKind::kBet);
  CHECK(gs::spot::compile(s.dump()).tree.max_raises == (std::array<int, 3>{-1, -1, -1}));
}

TEST(spot_chip_unit_and_committed) {
  json s = s3();
  s["game"]["chip_unit"] = 0.5;
  s["start"]["pot"] = 5.5;
  s["seats"][0]["stack"] = 97.5;
  s["seats"][1]["stack"] = 97.5;
  for (json& seat : s["seats"]) seat.erase("committed");
  s["tree"]["sizes"]["flop"][0]["bet"] = "2.5c";
  const auto h = gs::spot::compile(s.dump());
  CHECK_EQ(h.tree.starting_pot, 11);
  CHECK_EQ(h.tree.effective_stack, 195);
  CHECK(h.tree.sizes[0][0].bet[0] == gs::BetSize::constant(5));
  CHECK_NEAR(h.pot, 5.5, 0);
  const auto c = gs::api::check_spot(s.dump());
  const json n = json::parse(c.normalized_json);
  CHECK(n["seats"][0]["committed"] == 2.75 && n["seats"][1]["committed"] == 2.75);
  // Unequal stacks: the effective stack is used (with a warning).
  json u = s3();
  u["seats"][1]["stack"] = 500;
  CHECK_EQ(gs::spot::compile(u.dump()).tree.effective_stack, 500);
  // Seat order is postflop action order (spot_v2.md §3): the first seat listed is OOP.
  json r = s3();
  std::swap(r["seats"][0], r["seats"][1]);
  const auto rh = gs::spot::compile(r.dump());
  CHECK(rh.seat_id[0] == "BTN" && rh.seat[0] == 0 && rh.seat[1] == 1);
  CHECK_EQ(rh.hands[0].size(), 483);
  // MC0b fix round: a small blind or ante off the chip unit, or an ante mode without an amount, is a warning
  // (display only for postflop-rooted spots); the spot still checks.
  json b = s3();
  b["game"]["chip_unit"] = 1;
  b["game"]["sb"] = 0.5;
  b["game"]["ante"] = {{"mode", "each"}, {"amount", 0.3}};
  auto cb = gs::api::check_spot(b.dump());
  CHECK(cb.status.ok() && !cb.normalized_json.empty());
  CHECK(find_diag(cb.diagnostics, "/game/sb", 1) != nullptr);
  CHECK(find_diag(cb.diagnostics, "/game/ante/amount", 1) != nullptr);
  b["game"]["sb"] = 5;
  b["game"]["ante"] = {{"mode", "each"}};
  cb = gs::api::check_spot(b.dump());
  CHECK(!cb.normalized_json.empty() && find_diag(cb.diagnostics, "/game/sb", 1) == nullptr);
  CHECK(find_diag(cb.diagnostics, "/game/ante/amount", 1) != nullptr);
  if (cb.normalized_json.empty() || find_diag(cb.diagnostics, "/game/ante/amount", 1) == nullptr)
    std::fprintf(stderr, "    %s\n", dump_diags(cb.diagnostics).c_str());
}

// ---- estimate() and the river-root solve ----------------------------------------------------------------

TEST(spot_estimate_counts) {
  const std::string s = s3().dump();
  gs::api::EngineOptions o;
  const auto e = gs::api::estimate(s, o);
  CHECK(e.status.ok());
  CHECK_EQ(e.streets.size(), size_t(3));
  CHECK(e.streets[0].street == gs::api::Street::kFlop && e.streets[0].boards == 1 &&
        e.streets[0].decisions == 4);
  CHECK(e.streets[1].boards == 36 && e.streets[1].decisions == 30);  // QsJh2h: 36 canonical turns
  CHECK(e.streets[2].boards == 1429 && e.streets[2].decisions == 146);
  CHECK(e.bytes > 0 && e.bytes_available > 0);
  const json d = json::parse(e.details_json);
  CHECK(d["backend"] == "hybrid" && d["isomorphism"] == true && d["arena_bytes"] == e.bytes);
  o.engine_json = R"({"backend":"cpu","isomorphism":false})";
  const auto f = gs::api::estimate(s, o);
  CHECK(f.status.ok());
  CHECK(f.streets[1].boards == 49 && f.streets[2].boards == 49 * 48);
  CHECK(f.bytes > e.bytes);
  // Errors.
  o.engine_json = R"({"backend":"gpu"})";
  CHECK(gs::api::estimate(s, o).status.code == gs::api::Code::kInvalidArgument);
  o.engine_json = R"({"threads":4})";
  CHECK(gs::api::estimate(s, o).status.code == gs::api::Code::kInvalidArgument);
  o.engine_json = "";
  o.engine_id = "mccfr";
  CHECK(gs::api::estimate(s, o).status.code == gs::api::Code::kNotFound);
  json bad = s3();
  bad["seats"][0]["range"] = "ZZ";
  const auto be = gs::api::estimate(bad.dump(), {});
  CHECK(be.status.code == gs::api::Code::kInvalidArgument);
  CHECK_STR(be.status.location, "/seats/0/range");
}

TEST(spot_estimate_matches_cpu_arena_and_river_root_solves) {
  // Turn and river roots: small enough to build the real CpuSolver and compare its arena with the estimate.
  for (const char* board : {"QsJh2h4c", "QsJh2h4c7d"}) {
    json s = s3();
    const bool river = std::string(board).size() == 10;
    s["start"]["street"] = river ? "river" : "turn";
    s["start"]["board"] = board;
    s["seats"][0]["range"] = "QQ,JJ,AK,KQs,T9s,98s";
    s["seats"][1]["range"] = "AA,KK,AQ,KJs,JTs,76s";
    for (bool iso : {true, false}) {
      gs::api::EngineOptions o;
      o.engine_json = std::string(R"({"backend":"cpu","isomorphism":)") + (iso ? "true" : "false") + "}";
      const auto e = gs::api::estimate(s.dump(), o);
      CHECK(e.status.ok());
      const gs::spot::HuSpot h = gs::spot::compile(s.dump());
      const gs::ActionTree tree(h.tree);
      gs::CpuSolverOptions co;
      co.use_isomorphism = iso;
      co.num_threads = 2;
      gs::CpuSolver solver(tree, h.board, h.hands, co);
      CHECK_EQ(uint64_t(solver.arena_bytes()), e.bytes);
      CHECK_EQ(e.streets.back().boards, int64_t(solver.layout().num_boards(gs::Street::kRiver)));
      if (river && iso) {  // river-root spot: solves (the HU engine supports a 5-card root)
        CHECK_EQ(e.streets.size(), size_t(1));
        const double before = solver.exploitability();
        solver.iterate(30);
        const double after = solver.exploitability();
        CHECK(std::isfinite(after) && after < before);
      }
    }
  }
}

// ---- The hybrid backend before the build: GPU limits, resident prediction, automatic backend (§1, §2) -----

TEST(spot_auto_backend_rule) {
  gs::spot::GpuLimits cuda;  // CUDA's thresholds (gpu_limits_cuda.cpp)
  cuda.min_arena_per_cache = 1;
  gs::spot::GpuLimits metal;  // Metal's (gpu_limits.mm)
  metal.min_arena_per_cache = 16;
  metal.min_hands = 64;
  const uint64_t mb = 1000 * 1000, l3 = 32 << 20;
  // The measured points (eng_followups.md §2): S2 turn 10.6 MB loses on CUDA, 57 MB wins; Metal (36 MB of
  // cache) loses at 263 MB, wins at 803 MB with wide ranges and loses at 1.76 GB with 43 / 19 hands.
  CHECK(!gs::spot::auto_backend(10'584'064, {354, 466}, l3, cuda).hybrid);
  CHECK(gs::spot::auto_backend(61'505'536, {354, 466}, l3, cuda).hybrid);
  CHECK(!gs::spot::auto_backend(263 * mb, {145, 119}, 36 << 20, metal).hybrid);
  CHECK(gs::spot::auto_backend(803 * mb, {372, 483}, 36 << 20, metal).hybrid);
  const gs::spot::AutoBackend narrow = gs::spot::auto_backend(1757 * mb, {43, 19}, 36 << 20, metal);
  CHECK(!narrow.hybrid);
  CHECK(narrow.reason.find("19 hands") != std::string::npos);
  CHECK(gs::spot::auto_backend(10 * mb, {354, 466}, l3, cuda).reason.find("last-level cache") !=
        std::string::npos);
  CHECK(gs::spot::auto_backend(10 * mb, {354, 466}, 0, cuda).hybrid);  // cache unknown: no arena rule
  CHECK(gs::spot::auto_backend(10 * mb, {10, 10}, l3, gs::spot::GpuLimits{}).hybrid);  // no thresholds
  CHECK(gs::spot::auto_backend(100 * mb, {10, 10}, l3, cuda).hybrid);                  // no hands rule
  CHECK(gs::spot::auto_backend(10 * mb, {354, 466}, l3, cuda).reason.size() > 0);
  CHECK(gs::spot::auto_backend(100 * mb, {354, 466}, l3, cuda).reason.empty());
}

TEST(spot_estimate_hybrid_details) {
  // A small turn spot: without "backend" the automatic rule picks cpu where it applies; an explicit
  // "hybrid" is respected. The details say which device and whether the GPU would be used.
  json s = s3();
  s["start"]["street"] = "turn";
  s["start"]["board"] = "QsJh2h4c";
  s["seats"][0]["range"] = "QQ,JJ,AK,KQs,T9s,98s";
  s["seats"][1]["range"] = "AA,KK,AQ,KJs,JTs,76s";
  const gs::spot::GpuLimits gpu = gs::spot::gpu_limits();
  gs::api::EngineOptions o;
  o.engine_json = R"({"backend":"hybrid"})";
  const auto e = gs::api::estimate(s.dump(), o);
  CHECK(e.status.ok());
  const json d = json::parse(e.details_json);
  CHECK(d["gpu_device"] == gpu.device);
  CHECK(d["gpu_resident"] == gpu.resident);
  auto has = [](const gs::api::Estimate& x, const std::string& w) {
    for (const std::string& m : x.warnings)
      if (m.find(w) != std::string::npos) return true;
    return false;
  };
  if (gpu.device.empty()) {
    CHECK(has(e, "no GPU device"));
    CHECK(d["gpu_used"] == false);
  } else {
    CHECK(d["gpu_used"] == true);  // explicit: no automatic rule
    CHECK(!has(e, "automatic backend"));
    CHECK(d["gpu"]["fraction"].get<double>() > 0);
    if (gpu.resident) CHECK(d["gpu"]["device_bytes"].get<uint64_t>() > 0);
    o.engine_json = "{}";
    const auto a = gs::api::estimate(s.dump(), o);
    const json da = json::parse(a.details_json);
    const auto rule = gs::spot::auto_backend(a.bytes, {int(da["hands"][0]), int(da["hands"][1])},
                                             gs::platform::last_level_cache_bytes(), gpu);
    CHECK(has(a, "automatic backend: cpu") == !rule.hybrid);
    CHECK(da["gpu_used"] == rule.hybrid);
    std::printf("    %s: arena %.1f MB, automatic backend %s\n", gpu.device.c_str(), double(a.bytes) / 1e6,
                rule.hybrid ? "hybrid" : ("cpu (" + rule.reason + ")").c_str());
  }
}

TEST(spot_estimate_resident_memory_warning) {
  // A resident device (CUDA's limits, modelled so that every build runs it): the "GPU memory:" warning only
  // when the free memory lowers the share, not when the default fraction merely rounds to whole boards.
  json s = s3();
  s["start"]["street"] = "turn";
  s["start"]["board"] = "QsJh2h8d";
  gs::spot::GpuLimits gpu;
  gpu.device = "modelled resident GPU";
  gpu.resident = true;
  gpu.default_fraction = 0.9;
  gpu.default_parts = 8;
  gpu.max_threadgroup_memory = 49152;
  gpu.memory_available = gpu.memory_total = uint64_t(10) << 30;
  gs::api::EngineOptions o;
  o.engine_json = R"({"backend":"hybrid"})";
  auto has = [](const gs::api::Estimate& x, const std::string& w) {
    for (const std::string& m : x.warnings)
      if (m.find(w) != std::string::npos) return true;
    return false;
  };
  const auto e = gs::spot::estimate(s.dump(), o, gpu);
  CHECK(e.status.ok());
  const json d = json::parse(e.details_json);
  CHECK(!has(e, "GPU memory:"));
  CHECK(d["gpu_used"] == true);
  const gs::spot::HuSpot h = gs::spot::compile(s.dump());
  const auto boards = gs::spot::board_counts(h, true);
  const double frac = d["gpu"]["fraction"].get<double>();
  CHECK(std::abs(frac - 0.9) <= 0.5 / double(boards[2]) + 1e-12);  // the nearest whole board
  // A budget that holds about half the requested boards: the warning, and a share that fits it.
  const gs::ActionTree tree(h.tree);
  const auto p =
      gs::spot::plan_resident_hybrid(tree, {h.hands[0].size(), h.hands[1].size()}, boards, gpu, 0, 0.9);
  CHECK(p.fits && !p.limited_by_budget);
  gpu.memory_available = p.fixed_bytes + uint64_t(p.gpu_boards / 2) * p.per_board_bytes;
  const auto l = gs::spot::estimate(s.dump(), o, gpu);
  const json dl = json::parse(l.details_json);
  CHECK(has(l, "GPU memory:"));
  CHECK_EQ(dl["gpu"]["boards"].get<int64_t>(), p.gpu_boards / 2);
  CHECK(dl["gpu"]["device_bytes"].get<uint64_t>() <= gpu.memory_available);
  // No room for a board.
  gpu.memory_available = p.fixed_bytes / 2;
  const auto n = gs::spot::estimate(s.dump(), o, gpu);
  CHECK(has(n, "holds no river board"));
  CHECK(json::parse(n.details_json)["gpu_used"] == false);
}

TEST(spot_resident_plan_matches_hybrid) {
  // estimate()'s resident prediction against HybridSolver's own memory fit (ResidentHostDevice: 128
  // threadgroups, 4 parts, 32 KB of threadgroup memory): per budget, the predicted share is at most the
  // solver's (the model's fixed part errs high) and close to it, and the predicted bytes bound the solver's
  // device memory from above at the solver's own share.
  json s = s3();
  s["seats"][0]["range"] = "QQ,JJ,TT,AK,AQs,KQs,T9s,98s,A5s";
  s["seats"][1]["range"] = "AA,KK,AQ,AJs,KJs,JTs,76s,65s";
  const gs::spot::HuSpot h = gs::spot::compile(s.dump());
  const gs::ActionTree tree(h.tree);
  gs::spot::GpuLimits gpu;
  gpu.resident = true;
  gpu.default_parts = 4;
  gpu.max_threadgroup_memory = 32768;
  const auto boards = gs::spot::board_counts(h, true);
  const std::array<int, 2> nh{h.hands[0].size(), h.hands[1].size()};
  gs::HybridSolverOptions ho;
  ho.use_isomorphism = true;
  ho.num_threads = 2;
  ho.gpu_fraction = 1.0;
  const size_t full =
      gs::hybrid::HybridSolver<gs::hybrid::ResidentHostDevice>(tree, h.board, h.hands, ho).gpu_buffer_bytes();
  const gs::spot::HybridPlan pf = gs::spot::plan_resident_hybrid(tree, nh, boards, gpu, 0, 1.0);
  CHECK(pf.fits && pf.fraction == 1.0);
  CHECK(pf.device_bytes >= full);
  std::printf("    full offload: predicted %.2f MB, solver %.2f MB\n", double(pf.device_bytes) / 1e6,
              double(full) / 1e6);
  for (const double share : {0.75, 0.5, 0.25}) {
    ho.gpu_memory_budget = size_t(share * double(full));
    gs::hybrid::HybridSolver<gs::hybrid::ResidentHostDevice> hy(tree, h.board, h.hands, ho);
    const gs::spot::HybridPlan p =
        gs::spot::plan_resident_hybrid(tree, nh, boards, gpu, ho.gpu_memory_budget, 1.0);
    std::printf("    budget %.2f MB: predicted %.3f (%.2f MB), solver %.3f (%.2f MB)\n",
                double(ho.gpu_memory_budget) / 1e6, p.fraction, double(p.device_bytes) / 1e6,
                hy.gpu_fraction(), double(hy.gpu_buffer_bytes()) / 1e6);
    CHECK(p.fits);
    CHECK(p.device_bytes <= ho.gpu_memory_budget);
    CHECK(p.fraction <= hy.gpu_fraction() + 0.02);  // the solver rounds per turn
    CHECK(p.fraction >= hy.gpu_fraction() - 0.1);
    const gs::spot::HybridPlan at =
        gs::spot::plan_resident_hybrid(tree, nh, boards, gpu, 0, hy.gpu_fraction());
    CHECK(at.device_bytes + 0.02 * pf.per_board_bytes * double(boards[2]) >= hy.gpu_buffer_bytes());
  }
  // Too small a budget for a board; and a river root has no GPU share.
  CHECK(!gs::spot::plan_resident_hybrid(tree, nh, boards, gpu, 1024, 1.0).fits);
}

// ---- PioSOLVER tree configuration text ------------------------------------------------------------------

TEST(spot_pio_config_export_lines) {
  json s = s3();
  s["tree"]["allin_threshold_pct_stack"] = 67;
  s["tree"]["add_allin"] = {{"max_pot_pct", 250}};
  s["tree"]["sizes"]["flop"][1]["add_allin"] = false;
  s["tree"]["raise_cap"] = {3, 3, 3};
  s["tree"]["dont_3bet"] = true;
  s["tree"]["min_bet"] = 2;
  s["tree"]["sizes"]["donk"] = {{"turn", "none"}, {"river", "50"}};
  s["tree"]["sizes"]["river"][0]["bet"] = "75, e50%";
  s["game"]["rake"] = {{"pct", 5}, {"cap", 3}};
  const auto x = gs::api::export_pio_config(s.dump());
  CHECK(x.status.ok());
  auto has = [&](const std::string& l) { return x.text.find(l + "\n") != std::string::npos; };
  CHECK(x.text.rfind("#TreeBuilding#V2\n", 0) == 0);
  for (const char* l : {"#Board#Qs Jh 2h",
                        "#Pot#55",
                        "#EffectiveStacks#975",
                        "#AllinThreshold#67",
                        "#AddAllinOnlyIfLessThanThisTimesThePot#250",
                        "#MinimumBetsize#2",
                        "#Cap#4",
                        "#CapEnabled#True",
                        "#CapMode#NoLimit",
                        "#FlopConfig.BetSize#33",
                        "#FlopConfig.AddAllin#True",
                        "#FlopConfigIP.AddAllin#False",
                        "#TurnConfig.RaiseSize#3x",
                        "#TurnConfig.DonkBetSize#",
                        "#RiverConfig.DonkBetSize#50",
                        "#RiverConfig.BetSize#75",
                        "#RiverConfigIP.Dont3bet#True",
                        "#Rake.Fraction#0.05",
                        "#Rake.Cap#3",
                        "#Rake.Enabled#True"})
    if (!has(l)) ::gs::test::report(__FILE__, __LINE__, std::string("missing line ") + l);
  // The engine-only size and thresholds are reported, with the output line where there is one.
  bool size_reported = false, spr_reported = false;
  for (const auto& d : x.diagnostics) {
    if (d.message.find("e50%") != std::string::npos && d.line > 0) size_reported = true;
    if (d.pointer == "/tree/add_allin_spr" && d.severity == 1) spr_reported = true;
  }
  CHECK(size_reported && spr_reported);
  // An invalid spot is not exported.
  json bad = s3();
  bad["start"]["pot"] = 0;
  const auto bx = gs::api::export_pio_config(bad.dump());
  CHECK(!bx.status.ok() && bx.status.location == "/start/pot");
}

TEST(spot_pio_config_round_trip) {
  // Spots without engine-only settings survive export -> import (same normalized spot, same key).
  std::vector<json> spots;
  json a = s3();
  a["tree"]["add_allin_spr"] = 0;
  a["tree"]["force_allin_spr"] = 0;
  a["tree"]["merging"] = 0;
  a["tree"]["sizes"]["donk"] = {{"turn", "none"}, {"river", "none"}};
  spots.push_back(a);
  json b = a;
  b["tree"]["allin_threshold_pct_stack"] = 67;
  b["tree"]["add_allin"] = {{"max_pot_pct", 300}};
  b["tree"]["sizes"]["turn"][1]["add_allin"] = false;
  b["tree"]["raise_cap"] = {2, 2, 2};
  b["tree"]["cap_mode"] = "limit";
  b["tree"]["sizes"]["river"][1]["dont_3bet"] = true;
  b["tree"]["force_flop"] = "oop_bet";
  b["tree"]["min_bet"] = 3;
  b["tree"]["one_size_after_raise"] = {{"bet", "50"}, {"raise", "50"}};
  b["tree"]["sizes"]["donk"] = {{"turn", "20c, 50"}, {"river", "none"}};
  b["tree"]["sizes"]["flop"][0]["bet"] = "33, 2e, a";
  b["game"]["rake"] = {{"pct", 5}, {"cap", 3}};
  b["start"]["pot"] = 60;
  for (json& seat : b["seats"]) seat.erase("committed");
  spots.push_back(b);
  json t = a;  // turn root: flop lines are written empty and read back as nothing
  t["start"]["street"] = "turn";
  t["start"]["board"] = "QsJh2h7c";
  t["tree"]["sizes"].erase("flop");
  t["tree"]["sizes"]["donk"] = {{"river", "none"}};
  spots.push_back(t);
  for (size_t i = 0; i < spots.size(); ++i) {
    const json& sp = spots[i];
    const auto want = gs::api::check_spot(sp.dump());
    CHECK(want.status.ok());
    if (!want.status.ok()) std::fprintf(stderr, "  spot %zu: %s\n", i, dump_diags(want.diagnostics).c_str());
    const auto x = gs::api::export_pio_config(sp.dump());
    CHECK(x.status.ok());
    for (const auto& d : x.diagnostics)
      if (d.severity >= 1)
        ::gs::test::report(__FILE__, __LINE__, "spot " + std::to_string(i) + " export: " + d.message);
    // Import onto a different base: the configuration carries ranges, board, pot and stacks.
    json base = s3();
    base["seats"][0]["range"] = "AA";
    base["start"]["board"] = "AsKd3c";
    const auto im = gs::api::import_pio_config(x.text, base.dump(), false);
    CHECK(im.status.ok());
    for (const auto& d : im.diagnostics)
      if (d.severity >= 1)
        ::gs::test::report(__FILE__, __LINE__, "spot " + std::to_string(i) + " import: " + dump_diags({d}));
    const auto got = gs::api::check_spot(im.spot_json);
    CHECK(got.status.ok());
    if (!got.status.ok())
      std::fprintf(stderr, "  spot %zu import: %s\n", i, dump_diags(got.diagnostics).c_str());
    CHECK_STR(got.normalized_json, want.normalized_json);
    CHECK_STR(got.spot_key, want.spot_key);
  }
}

TEST(spot_pio_config_import_diagnostics) {
  // A saved preflop+postflop configuration in Pio's layout (our own values): the first flop block is
  // imported, the preflop section, the second block, an unknown key and a stray line are reported by line.
  const std::string text =
      "#PreflopConfiguration\n"                       // 1
      "#BB#20\n"                                      // 2
      "#Pot#20 10 0\n"                                // 3
      "#FlopConfigs\n"                                // 4
      "#Node#0.0.1\n"                                 // 5
      "#TreeBuilding#V2\n"                            // 6
      "#Range0#AA,KK,QQ:0.5\n"                        // 7
      "#Range1#AKs,AQs\n"                             // 8
      "#Board#Qc Tc 7d\n"                             // 9
      "#Pot#120\n"                                    // 10
      "#EffectiveStacks#1440\n"                       // 11
      "#AllinThreshold#75\n"                          // 12
      "#AddAllinOnlyIfLessThanThisTimesThePot#300\n"  // 13
      "#MinimumBetsize#20\n"                          // 14
      "#UseUnifiedBetAfterRaise#False\n"              // 15
      "#UnifiedBetAfterRaise#\n"                      // 16
      "#ForceIPBet#False\n"                           // 17
      "#ForceOOPBet#False\n"                          // 18
      "#Cap#3\n"                                      // 19
      "#CapEnabled#True\n"                            // 20
      "#CapMode#NoLimit\n"                            // 21
      "#RemovedLines#r:0:c:b60\n"                     // 22
      "#ExtraLines#\n"                                // 23
      "#FlopConfig.BetSize#\n"                        // 24
      "#FlopConfig.RaiseSize#3x\n"                    // 25
      "#FlopConfig.AddAllin#False\n"                  // 26
      "#FlopConfig.DonkBetSize#\n"                    // 27
      "#TurnConfig.BetSize#80\n"                      // 28
      "#TurnConfig.RaiseSize#2.5x\n"                  // 29
      "#TurnConfig.AddAllin#False\n"                  // 30
      "#TurnConfig.DonkBetSize#\n"                    // 31
      "#RiverConfig.BetSize#100\n"                    // 32
      "#RiverConfig.RaiseSize#2.5x\n"                 // 33
      "#RiverConfig.AddAllin#True\n"                  // 34
      "#RiverConfig.DonkBetSize#33\n"                 // 35
      "#FlopConfigIP.BetSize#75\n"                    // 36
      "#FlopConfigIP.RaiseSize#3x\n"                  // 37
      "#FlopConfigIP.AddAllin#False\n"                // 38
      "#FlopConfigIP.Dont3bet#True\n"                 // 39
      "#TurnConfigIP.BetSize#80\n"                    // 40
      "#TurnConfigIP.RaiseSize#2.5x\n"                // 41
      "#TurnConfigIP.AddAllin#False\n"                // 42
      "#TurnConfigIP.Dont3bet#False\n"                // 43
      "#RiverConfigIP.BetSize#100\n"                  // 44
      "#RiverConfigIP.RaiseSize#1.5x\n"               // 45 (below Pio's 2x minimum)
      "#RiverConfigIP.AddAllin#True\n"                // 46
      "#RiverConfigIP.Dont3bet#False\n"               // 47
      "#Rake.Cap#0\n"                                 // 48
      "#Rake.Fraction#0.05\n"                         // 49
      "#Rake.Enabled#True\n"                          // 50
      "#SomethingNew#1\n"                             // 51
      "#EndFlop\n"                                    // 52
      "#Node#0.0.0.2\n"                               // 53
      "#TreeBuilding#V2\n"                            // 54
      "#Pot#420\n"                                    // 55
      "#EndFlop\n"                                    // 56
      "stray text\n";                                 // 57
  const auto im = gs::api::import_pio_config(text, s3().dump(), false);
  CHECK(im.status.ok());
  auto at = [&](int line, int sev) {
    for (const auto& d : im.diagnostics)
      if (d.line == line && d.severity >= sev) return true;
    return false;
  };
  CHECK(at(1, 1));   // preflop section
  CHECK(at(2, 0));   // preflop lines
  CHECK(at(22, 1));  // RemovedLines (v0.2)
  CHECK(at(45, 2));  // 1.5x
  CHECK(at(51, 1));  // unknown key
  CHECK(at(53, 1));  // second configuration
  CHECK(at(57, 1));  // stray line
  if (!at(45, 2)) std::fprintf(stderr, "  %s\n", dump_diags(im.diagnostics).c_str());
  const json s = json::parse(im.spot_json);
  CHECK(s["start"]["board"] == "QcTc7d" && s["start"]["street"] == "flop" && s["start"]["pot"] == 120);
  CHECK(s["seats"][0]["stack"] == 1440 && s["seats"][1]["stack"] == 1440);
  CHECK(s["seats"][0]["range"] == "AA,KK,QQ:0.5" && s["seats"][1]["range"] == "AKs,AQs");
  const json& t = s["tree"];
  CHECK(t["syntax"] == "pio" && t["allin_threshold_pct_stack"] == 75 && t["min_bet"] == 20);
  CHECK(t["add_allin"]["max_pot_pct"] == 300);
  CHECK(t["raise_cap"] == json::array({2, 2, 2}) && t["cap_mode"] == "nl");
  CHECK(t["sizes"]["flop"][0]["bet"] == "" && t["sizes"]["flop"][1]["bet"] == "75");
  CHECK(t["sizes"]["flop"][0]["add_allin"] == false && !t["sizes"]["river"][0].contains("add_allin"));
  CHECK(t["dont_3bet"] == false && t["sizes"]["flop"][1]["dont_3bet"] == true);
  CHECK(t["sizes"]["donk"]["turn"] == "none" && t["sizes"]["donk"]["river"] == "33");
  CHECK(s["game"]["rake"]["pct"] == 5 && !s["game"]["rake"].contains("cap"));
  // The imported spot's own check points at the bad size.
  const auto c = gs::api::check_spot(im.spot_json);
  CHECK(find_diag(c.diagnostics, "/tree/sizes/river/1/raise", 2));
  // tree_only keeps the base spot's ranges, board, pot and stacks.
  const auto keep = gs::api::import_pio_config(text, s3().dump(), true);
  const json k = json::parse(keep.spot_json);
  CHECK(k["start"]["board"] == "QsJh2h" && k["start"]["pot"] == 55 && k["seats"][0]["stack"] == 975);
  CHECK(k["seats"][0]["range"] == s3()["seats"][0]["range"]);
  CHECK(k["tree"]["sizes"]["turn"][0]["bet"] == "80");
  // Pot given as "OOP IP pot" (UPI order): committed amounts.
  const auto p3 = gs::api::import_pio_config("#TreeBuilding#V2\n#Pot#10 10 35\n", s3().dump(), false);
  const json j3 = json::parse(p3.spot_json);
  CHECK(j3["start"]["pot"] == 55 && j3["seats"][0]["committed"] == 10 && j3["seats"][1]["committed"] == 10);
  // Not a configuration / a bad base.
  CHECK(gs::api::import_pio_config("hello", s3().dump(), false).status.code == gs::api::Code::kParseError);
  CHECK(gs::api::import_pio_config("#TreeBuilding#V2\n", "{", false).status.code ==
        gs::api::Code::kInvalidArgument);
  // An empty base: the default HU seats.
  const auto d = gs::api::import_pio_config(text.substr(text.find("#TreeBuilding")), "", false);
  CHECK(d.status.ok());
  CHECK(json::parse(d.spot_json)["seats"][0]["range"] == "AA,KK,QQ:0.5");
}

TEST(spot_engine_registry) {
  const auto es = gs::api::engines();
  CHECK_EQ(es.size(), size_t(5));  // MC6: hu_postflop, nlhe_mccfr, pushfold_exact; PL4b: hu_postflop_omaha; mw3_postflop
  CHECK(es[0].id == gs::spot::kHuEngineId);
  const json schema = json::parse(es[0].options_schema_json);
  CHECK(schema["properties"]["backend"]["default"] == "hybrid");
  const auto o = gs::spot::parse_engine_json(R"({"backend":"cpu","isomorphism":false})");
  CHECK(o.backend == "cpu" && !o.isomorphism);
  const auto d = gs::spot::parse_engine_json("");
  CHECK(d.backend == "hybrid" && d.isomorphism);
  // MC11: derived_from (an object) is provenance only; anything else is refused.
  CHECK(schema["properties"].contains("derived_from"));
  CHECK(gs::spot::parse_engine_json(R"({"derived_from":{"path":"C/X/DQsJh2h"}})").isomorphism);
  bool threw = false;
  try {
    gs::spot::parse_engine_json(R"({"derived_from":"C/X"})");
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// ---- E4 review fixes ------------------------------------------------------------------------------------

TEST(spot_check_tree_budget) {
  // A user-typable size grid whose tree has tens of millions of nodes: check_spot and estimate stop at
  // kMaxTemplateNodes instead of building it (the review measured 6.4 s / 4.3 GB before the budget).
  auto grid = [](const char* bet, const char* raise, double stack, bool thresholds) {
    json s = s3();
    for (const char* st : {"flop", "turn", "river"})
      for (int i = 0; i < 2; ++i) {
        s["tree"]["sizes"][st][i]["bet"] = bet;
        s["tree"]["sizes"][st][i]["raise"] = raise;
      }
    s["seats"][0]["stack"] = stack;
    s["seats"][1]["stack"] = stack;
    if (!thresholds) s["tree"]["add_allin_spr"] = s["tree"]["force_allin_spr"] = s["tree"]["merging"] = 0;
    return s.dump();
  };
  const std::string big[] = {
      grid("10,25,33,50,75,100,150", "2x,3x,4x", 5000, true),
      grid("5,10,15,20,25,33,50,66,75,100,125,150", "2x,2.5x,3x,4x,5x,6x,8x,10x", 100000, false)};
  for (const std::string& text : big) {
    const auto t0 = std::chrono::steady_clock::now();
    const auto c = gs::api::check_spot(text);
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(!c.status.ok());
    const auto* d = find_diag(c.diagnostics, "/tree", 2);
    CHECK(d && d->message.find("tree too large") != std::string::npos);
    std::printf("  check_spot of a pathological grid: %.1f ms\n", ms);
    CHECK(ms < 500 * gs::test::time_scale());  // ~tens of ms in Release; generous for Debug, a loaded machine
                                               // and (time scale) sanitizers: 604 ms under ASan, 2026-12-12
    const auto e = gs::api::estimate(text, gs::api::EngineOptions{});
    CHECK(e.status.code == gs::api::Code::kInvalidArgument && e.status.location == "/tree");
    CHECK(!e.fits_ram && !e.warnings.empty() && e.bytes_available > 0);
  }
  // S3 itself is far below the budget and reports nothing at /tree.
  const auto ok = gs::spot::check(s3().dump());
  CHECK(ok.ok() && !ok.tree_too_large && ok.template_nodes > 0 &&
        ok.template_nodes == int64_t(gs::ActionTree(ok.hu->tree).size()));
}

TEST(spot_size_numbers_plain_decimal) {
  // Normalized sizes never use exponents (the grammar has none), so re-checking normalized_json is the
  // identity; numbers of 10^15 or more are rejected.
  for (const char* bet : {"0.00001", "0.0000000000000000000001", "123456789012345", "33.3333333333333333"}) {
    json s = s3();
    s["tree"]["sizes"]["flop"][0]["bet"] = bet;
    const auto c = gs::api::check_spot(s.dump());
    CHECK(c.status.ok());
    if (!c.status.ok()) {
      std::fprintf(stderr, "  %s: %s\n", bet, dump_diags(c.diagnostics).c_str());
      continue;
    }
    const std::string b = json::parse(c.normalized_json)["tree"]["sizes"]["flop"][0]["bet"];
    CHECK(b.find('e') == std::string::npos);
    const auto again = gs::api::check_spot(c.normalized_json);
    CHECK(again.status.ok());
    CHECK_STR(again.normalized_json, c.normalized_json);
  }
  CHECK_STR(json::parse(gs::api::check_spot([] {
                          json s = s3();
                          s["tree"]["sizes"]["flop"][0]["bet"] = "0.00001";
                          return s.dump();
                        }())
                            .normalized_json)["tree"]["sizes"]["flop"][0]["bet"]
                .get<std::string>(),
            "0.00001%");
  for (const char* bet : {"1000000000000000", "99999999999999999999999"}) {
    json s = s3();
    s["tree"]["sizes"]["flop"][0]["bet"] = bet;
    const auto c = gs::api::check_spot(s.dump());
    const auto* d = find_diag(c.diagnostics, "/tree/sizes/flop/0/bet", 2);
    CHECK(d && d->message.find("too large") != std::string::npos);
  }
}

TEST(spot_review_pointers_and_defaults) {
  // Chip amounts that are not whole chip units are reported at the size field.
  {
    json s = s3();
    s["tree"]["sizes"]["turn"][1]["bet"] = "75, 2.5c";
    const auto c = gs::api::check_spot(s.dump());
    CHECK(find_diag(c.diagnostics, "/tree/sizes/turn/1/bet", 2));
    s = s3();
    s["tree"]["sizes"]["river"][0]["raise"] = "2.5c";
    CHECK(find_diag(gs::api::check_spot(s.dump()).diagnostics, "/tree/sizes/river/0/raise", 2));
    s = s3();
    s["tree"]["one_size_after_raise"] = {{"bet", "2.5c"}, {"raise", "3x"}};
    CHECK(find_diag(gs::api::check_spot(s.dump()).diagnostics, "/tree/one_size_after_raise/bet", 2));
  }
  // The first seat acts first postflop (spot_v2.md §3), whatever its id; the Pio importer maps Range0 to it.
  {
    json s = s3();
    std::swap(s["seats"][0], s["seats"][1]);
    const auto c = gs::api::check_spot(s.dump());
    CHECK(c.status.ok());
    CHECK(json::parse(c.normalized_json)["seats"][0]["id"] == "BTN");
    const auto im = gs::api::import_pio_config("#TreeBuilding#V2\n#Range0#AA\n", s.dump(), false);
    CHECK(im.status.ok() && json::parse(im.spot_json)["seats"][0]["id"] == "BTN" &&
          json::parse(im.spot_json)["seats"][0]["range"] == "AA");
  }
  // A gs.spotdoc/2 envelope: unknown members and bad engine options are warnings at their own pointers.
  {
    json doc = golden_doc("S3_QsJh2h");
    doc["bogus"] = 1;
    doc["engine"]["options"] = {{"backend", "tpu"}};
    doc["engine"]["extra"] = true;
    const auto c = gs::api::check_spot(doc.dump());
    CHECK(c.status.ok());
    CHECK(find_diag(c.diagnostics, "/bogus", 1));
    CHECK(find_diag(c.diagnostics, "/engine/options", 1));
    CHECK(find_diag(c.diagnostics, "/engine/extra", 1));
    CHECK_STR(c.spot_key, gs::api::check_spot(golden_doc("S3_QsJh2h").dump()).spot_key);
  }
}

TEST(spot_pio_import_review_fixes) {
  // A base spot whose members have the wrong shape: kInvalidArgument at the member, never an exception.
  const std::string cfg = "#TreeBuilding#V2\n#Range0#AA\n#Board#QsJh2h\n#EffectiveStacks#100\n";
  for (const auto& [base, ptr] : std::vector<std::pair<std::string, std::string>>{
           {R"({"schema":"gs.spot/2","start":[1]})", "/start"},
           {R"({"schema":"gs.spot/2","game":3})", "/game"},
           {R"({"schema":"gs.spot/2","tree":"t"})", "/tree"},
           {R"({"schema":"gs.spot/2","seats":{"a":1}})", "/seats"},
           {R"({"schema":"gs.spot/2","seats":[1,2]})", "/seats/0"},
           {R"({"schema":"gs.spot/3"})", "/schema"}}) {
    const auto im = gs::api::import_pio_config(cfg, base, false);
    CHECK(im.status.code == gs::api::Code::kInvalidArgument);
    CHECK_STR(im.status.location, ptr);
  }
  // A gs.spot/1 base: kFormat (no longer supported).
  const auto old = gs::api::import_pio_config(cfg, R"({"schema":"gs.spot/1","players":[]})", false);
  CHECK(old.status.code == gs::api::Code::kFormat && old.status.message.find("gs.spot/1") != std::string::npos);
  // Saves where OOP called preflop keep OOP's flop lead in FlopConfig.DonkBetSize (pastebin.com/ghSFtpgn,
  // node 0.0.0.1.1): read as OOP's flop bet sizes.
  const std::string donk =
      "#TreeBuilding#V2\n"
      "#FlopConfig.BetSize#\n"
      "#FlopConfig.DonkBetSize#25\n"
      "#FlopConfigIP.BetSize#25\n";
  const auto im = gs::api::import_pio_config(donk, s3().dump(), true);
  CHECK(im.status.ok());
  const json t = json::parse(im.spot_json)["tree"];
  CHECK(t["sizes"]["flop"][0]["bet"] == "25" && t["sizes"]["flop"][1]["bet"] == "25");
  bool info = false;
  for (const auto& d : im.diagnostics) info = info || (d.line == 3 && d.severity == 0);
  CHECK(info);
  // Both given: BetSize wins and the donk field is reported.
  const auto both = gs::api::import_pio_config(
      "#TreeBuilding#V2\n#FlopConfig.BetSize#33\n#FlopConfig.DonkBetSize#25\n", s3().dump(), true);
  CHECK(json::parse(both.spot_json)["tree"]["sizes"]["flop"][0]["bet"] == "33");
  bool warned = false;
  for (const auto& d : both.diagnostics) warned = warned || (d.line == 3 && d.severity == 1);
  CHECK(warned);
}

// ---- UA5: rake cap tiers (spot_v2.md §4) -------------------------------------------------------------------

namespace {
json tiers_json(const char* by, std::vector<std::pair<int, double>> t) {
  json a = json::array();
  for (auto [g, c] : t) a.push_back({{"players_gte", g}, {"cap", c}});
  return {{"by", by}, {"tiers", a}};
}
// The 6-max 100bb example (preflop-rooted, rules tree, rake-free).
json preflop6() { return json::parse(read_file(source_path("schemas/examples/v2/6max_100bb.ispot")))["spot"]; }
}  // namespace

// Heads-up postflop: tiers by players who saw the flop give one cap (two saw it); the normalized spot keeps the
// tiers (a fixed point; a different key from the flat rake), and a spot without tiers normalizes as before.
TEST(spot_ua5_cap_tiers_heads_up_round_trip) {
  json s = s3();
  s["game"]["rake"] = {{"pct", 5}, {"cap", 3}};
  const auto flat = gs::api::check_spot(s.dump());
  CHECK(flat.status.ok());
  CHECK(!json::parse(flat.normalized_json)["game"]["rake"].contains("cap_tiers"));
  s["game"]["rake"]["cap_tiers"] = tiers_json("saw_flop", {{2, 1.5}, {3, 2}});
  const auto c = gs::api::check_spot(s.dump());
  CHECK(c.status.ok());
  if (!c.status.ok()) std::fprintf(stderr, "  %s\n", dump_diags(c.diagnostics).c_str());
  const json n = json::parse(c.normalized_json);
  CHECK(n["game"]["rake"]["cap"] == 3);
  CHECK(n["game"]["rake"]["cap_tiers"] == tiers_json("saw_flop", {{2, 1.5}, {3, 2}}));
  CHECK(c.spot_key != flat.spot_key);
  const auto c2 = gs::api::check_spot(c.normalized_json);
  CHECK_STR(c2.normalized_json, c.normalized_json);
  CHECK_STR(c2.spot_key, c.spot_key);
  // The compiled spot: the tier of two players replaces the cap (display and engine chips).
  const gs::spot::HuSpot hs = gs::spot::compile(s.dump());
  CHECK(hs.rake_cap && *hs.rake_cap == 1.5);
  CHECK(hs.tree.rake_cap == 1.5 / hs.chip_unit && hs.tree.rake_rate == 0.05);
  // A tier only above two players: the flat cap stays; no cap and no applying tier: uncapped.
  s["game"]["rake"]["cap_tiers"] = tiers_json("saw_flop", {{3, 2}});
  CHECK(*gs::spot::compile(s.dump()).rake_cap == 3);
  s["game"]["rake"].erase("cap");
  CHECK(!gs::spot::compile(s.dump()).rake_cap);
  CHECK(std::isinf(gs::spot::compile(s.dump()).tree.rake_cap));
  // The configuration text gets the one cap, with a note.
  s["game"]["rake"] = {{"pct", 5}, {"cap", 3}, {"cap_tiers", tiers_json("saw_flop", {{2, 1.5}})}};
  const auto x = gs::api::export_pio_config(s.dump());
  CHECK(x.status.ok() && x.text.find("#Rake.Cap#1.5\n") != std::string::npos);
  CHECK(find_diag(x.diagnostics, "/game/rake/cap_tiers", 0) != nullptr);
  // In a gs.spotdoc/2 the pointers carry /spot.
  json doc = golden_doc("S3_QsJh2h");
  doc["spot"]["game"]["rake"] = {{"pct", 5}, {"cap_tiers", tiers_json("dealt", {{2, 1}})}};
  CHECK_STR(gs::api::check_spot(doc.dump()).status.location, "/spot/game/rake/cap_tiers/by");
}

// MC20a (docs/design/mc20a.md): tree.capped_raises. Absent and "allin" normalize to the same text and spot
// key as before MC20a (the member is written only when it is "rules"; the key is pinned to main d46b6cd4's);
// "rules" is kept, a fixed point, and a different key; a bad value is an error at its pointer.
TEST(spot_mc20a_capped_raises_key) {
  json s = preflop6();
  CHECK(!s["tree"].contains("capped_raises"));
  const auto a = gs::api::check_spot(s.dump());
  CHECK(a.status.ok());
  CHECK_STR(a.spot_key, "3:0e45e6fee2d17965d126ceebd7cfdf37");
  CHECK(!json::parse(a.normalized_json)["tree"].contains("capped_raises"));
  s["tree"]["capped_raises"] = "allin";
  const auto b = gs::api::check_spot(s.dump());
  CHECK_STR(b.normalized_json, a.normalized_json);
  CHECK_STR(b.spot_key, a.spot_key);
  s["tree"]["capped_raises"] = "rules";
  const auto c = gs::api::check_spot(s.dump());
  CHECK(c.status.ok());
  CHECK(c.spot_key != a.spot_key);
  CHECK(json::parse(c.normalized_json)["tree"]["capped_raises"] == "rules");
  const auto c2 = gs::api::check_spot(c.normalized_json);
  CHECK_STR(c2.normalized_json, c.normalized_json);
  CHECK_STR(c2.spot_key, c.spot_key);
  s["tree"]["capped_raises"] = "sizes";
  const auto bad = gs::api::check_spot(s.dump());
  CHECK(!bad.status.ok());
  CHECK(find_diag(bad.diagnostics, "/tree/capped_raises", 2) != nullptr);
}

// Preflop-rooted spots: tiers by players dealt in or who saw the flop, checked and normalized (canonical member
// order, numbers as written); RakeRule from the normalized rake picks the tier as the core does.
TEST(spot_ua5_cap_tiers_preflop_and_rule) {
  json s = preflop6();
  s["game"]["rake"] = {{"pct", 5}, {"cap", 300}, {"no_flop_no_drop", true},
                       {"cap_tiers", {{"tiers", {{{"cap", 100}, {"players_gte", 2}}, {{"cap", 200}, {"players_gte", 3}},
                                                  {{"cap", 300}, {"players_gte", 5}}}},
                                      {"by", "dealt"}}}};
  const auto c = gs::api::check_spot(s.dump());
  CHECK(c.status.ok());
  if (!c.status.ok()) std::fprintf(stderr, "  %s\n", dump_diags(c.diagnostics).c_str());
  const json n = json::parse(c.normalized_json.empty() ? "{}" : c.normalized_json);
  CHECK(n["game"]["rake"]["cap_tiers"] == tiers_json("dealt", {{2, 100}, {3, 200}, {5, 300}}));
  CHECK_STR(gs::api::check_spot(c.normalized_json).normalized_json, c.normalized_json);
  json flat = s;
  flat["game"]["rake"].erase("cap_tiers");
  CHECK(gs::api::check_spot(flat.dump()).spot_key != c.spot_key);
  const gs::RakeRule r = gs::spot::rake_rule(n["game"]["rake"].dump());
  CHECK(r.rate == 0.05 && r.cap == 300 && r.no_flop_no_drop && r.tier_by == gs::RakeTierBy::kDealt);
  CHECK(r.num_tiers == 3 && r.tiers[0].players_gte == 2 && r.tiers[2].cap == 300);
  CHECK(r.cap_for(2, 2) == 100 && r.cap_for(4, 2) == 200 && r.cap_for(6, 3) == 300);
  // Chips divided by a chip unit; saw_flop counts the players at the flop.
  json sf = n["game"]["rake"];
  sf["cap_tiers"]["by"] = "saw_flop";
  const gs::RakeRule r2 = gs::spot::rake_rule(sf.dump(), 100);
  CHECK(r2.tier_by == gs::RakeTierBy::kSawFlop && r2.cap == 3 && r2.cap_for(6, 2) == 1 && r2.cap_for(2, 4) == 2);
  CHECK(std::isinf(gs::spot::rake_rule("{}").cap) && gs::spot::rake_rule("").rate == 0);
  bool threw = false;
  try {
    gs::spot::rake_rule(R"({"pct":5,"cap_tiers":{"by":"dealt","tiers":[{"players_gte":3,"cap":1},{"players_gte":2,"cap":1}]}})");
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  // Diagnostics at the member that is wrong; a tier above the seat count warns and still checks.
  auto loc = [](const json& x) { return gs::api::check_spot(x.dump()).status.location; };
  json bad = s;
  bad["game"]["rake"]["cap_tiers"]["tiers"][1]["players_gte"] = 2;
  CHECK_STR(loc(bad), "/game/rake/cap_tiers/tiers/1/players_gte");
  bad = s;
  bad["game"]["rake"]["cap_tiers"]["by"] = "seated";
  CHECK_STR(loc(bad), "/game/rake/cap_tiers/by");
  bad = s;
  bad["game"]["rake"]["cap_tiers"]["tiers"] = json::array();
  for (int k = 2; k <= 10; ++k) bad["game"]["rake"]["cap_tiers"]["tiers"].push_back({{"players_gte", k}, {"cap", 1}});
  const auto c9 = gs::api::check_spot(bad.dump());  // nine tiers, 2..10 (those above 6 seats warn)
  CHECK(c9.status.ok() && find_diag(c9.diagnostics, "/game/rake/cap_tiers/tiers/8/players_gte", 1));
  bad["game"]["rake"]["cap_tiers"]["tiers"].push_back({{"players_gte", 11}, {"cap", 1}});
  CHECK_STR(loc(bad), "/game/rake/cap_tiers/tiers/9/players_gte");
  bad["game"]["rake"]["cap_tiers"]["tiers"].push_back({{"players_gte", 12}, {"cap", 1}});
  CHECK_STR(loc(bad), "/game/rake/cap_tiers/tiers");  // eleven: at most ten
  json seven = s;
  seven["game"]["rake"]["cap_tiers"]["tiers"].push_back({{"players_gte", 7}, {"cap", 400}});
  const auto c7 = gs::api::check_spot(seven.dump());
  CHECK(c7.status.ok() && find_diag(c7.diagnostics, "/game/rake/cap_tiers/tiers/3/players_gte", 1));
  json nul = s;
  nul["game"]["rake"]["cap_tiers"] = nullptr;  // null = absent
  const auto cn = gs::api::check_spot(nul.dump());
  CHECK(cn.status.ok() && !json::parse(cn.normalized_json)["game"]["rake"].contains("cap_tiers"));
}

// UA5 review: the warnings and messages around tiers. A heads-up spot whose tiers give it a cap of 0 (with a rake)
// warns as a plain cap of 0 does, at the tier; a base cap of 0 that a tier replaces does not warn; tiers by players
// dealt in get the documented message (schemas/diagnostics.md). A preflop-rooted spot with tiers by players who saw
// the flop, no flop no drop off and no cap warns that preflop pots are raked uncapped.
TEST(spot_ua5_cap_tiers_warnings) {
  json s = s3();
  s["game"]["rake"] = {{"pct", 5}, {"cap", 3}, {"cap_tiers", tiers_json("saw_flop", {{2, 0}})}};
  auto c = gs::api::check_spot(s.dump());
  CHECK(c.status.ok());
  const gs::api::Diagnostic* w = find_diag(c.diagnostics, "/game/rake/cap_tiers/tiers/0/cap", 1);
  CHECK(w && w->severity == 1 &&
        w->message == "the tier for 2 players who saw the flop has cap 0, which means no rake: this spot is solved "
                      "rake-free");
  CHECK(*gs::spot::compile(s.dump()).rake_cap == 0);
  s["game"]["rake"]["pct"] = 0;  // no rake asked: nothing to warn about
  CHECK(!find_diag(gs::api::check_spot(s.dump()).diagnostics, "/game/rake/cap_tiers/tiers/0/cap", 1));
  // A base cap of 0 replaced by a tier: no warning; without the tier it still warns.
  s["game"]["rake"] = {{"pct", 5}, {"cap", 0}, {"cap_tiers", tiers_json("saw_flop", {{2, 1}})}};
  c = gs::api::check_spot(s.dump());
  CHECK(c.status.ok() && !find_diag(c.diagnostics, "/game/rake/cap", 1) && !find_diag(c.diagnostics, "/game/rake/cap_tiers/tiers/0/cap", 1));
  s["game"]["rake"]["cap_tiers"] = tiers_json("saw_flop", {{3, 1}});  // only above two players
  CHECK(find_diag(gs::api::check_spot(s.dump()).diagnostics, "/game/rake/cap", 1));
  s["game"]["rake"].erase("cap_tiers");
  CHECK(find_diag(gs::api::check_spot(s.dump()).diagnostics, "/game/rake/cap", 1));
  // Tiers by players dealt in: the message schemas/diagnostics.md documents.
  s["game"]["rake"] = {{"pct", 5}, {"cap", 3}, {"cap_tiers", tiers_json("dealt", {{2, 1}})}};
  c = gs::api::check_spot(s.dump());
  CHECK_STR(c.status.location, "/game/rake/cap_tiers/by");
  CHECK_STR(c.status.message, "a postflop spot does not record how many players were dealt in: use tiers by "
                              "\"saw_flop\", or set the cap of the table size (the tree tab's From structure picker)");
  // Preflop-rooted: preflop pots with nobody at the flop get `cap`; with none (and no flop no drop off) a warning.
  json p = preflop6();
  p["game"]["rake"] = {{"pct", 5}, {"no_flop_no_drop", false}, {"cap_tiers", tiers_json("saw_flop", {{2, 100}, {3, 200}})}};
  c = gs::api::check_spot(p.dump());
  CHECK(c.status.ok());
  w = find_diag(c.diagnostics, "/game/rake/cap", 1);
  CHECK(w && w->message.find("raked uncapped") != std::string::npos);
  p["game"]["rake"]["cap"] = 50;
  CHECK(!find_diag(gs::api::check_spot(p.dump()).diagnostics, "/game/rake/cap", 1));
  p["game"]["rake"].erase("cap");
  p["game"]["rake"]["no_flop_no_drop"] = true;  // preflop pots are not raked
  CHECK(!find_diag(gs::api::check_spot(p.dump()).diagnostics, "/game/rake/cap", 1));
  p["game"]["rake"]["no_flop_no_drop"] = false;
  p["game"]["rake"]["cap_tiers"]["by"] = "dealt";  // by players dealt in: the table's tier
  CHECK(!find_diag(gs::api::check_spot(p.dump()).diagnostics, "/game/rake/cap", 1));
}
