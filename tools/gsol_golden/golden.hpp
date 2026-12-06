// The C9 golden solution: a small river spot solved by RefSolver, written by the hand-made gs.sol/1 writer
// (gsol_v1.hpp). tools/gsol_golden writes tests/fixtures/gsol/golden_river.isol; tests/api/test_gsol.cpp
// regenerates it and reads it back. The spot (gs.spot/1, canonical) is tests/fixtures/gsol/golden_river.spot.json.
#pragma once

#include <map>
#include <memory>
#include <string>

#include "gpusolver/range.hpp"
#include "gpusolver/solver_ref.hpp"
#include "gpusolver/tree_config.hpp"
#include "gsol_v1.hpp"

namespace gs::gsol {

inline constexpr const char* kGoldenSpotJson = "{\"game\":{\"ante\":0,\"bb\":2,\"chip_unit\":1,\"rake\":{\"pct\":0},\"variant\":\"nlhe\"},\"players\":[{\"id\":\"BB\",\"role\":\"OOP\",\"stack\":200},{\"id\":\"BTN\",\"role\":\"IP\",\"stack\":200}],\"ranges\":{\"BB\":\"QQ,JJ,AQs,KQs,T9s,76s\",\"BTN\":\"AA,KK,AJs,QJs,A5s\"},\"schema\":\"gs.spot/1\",\"start\":{\"board\":\"QsJh2h8d3c\",\"committed\":{\"BB\":50,\"BTN\":50},\"in_hand\":[\"BB\",\"BTN\"],\"pot\":100,\"street\":\"river\",\"to_act\":\"BB\"},\"tree\":{\"add_allin_spr\":0,\"cap_mode\":\"nl\",\"dont_3bet\":false,\"edits\":[],\"force_allin_spr\":0,\"force_flop\":\"none\",\"kind\":\"sizes\",\"merging\":0,\"sizes\":{\"river\":[{\"bet\":\"50\",\"raise\":\"\",\"seat\":\"BB\"},{\"bet\":\"50\",\"raise\":\"\",\"seat\":\"BTN\"}]},\"syntax\":\"pio\"}}";
inline constexpr const char* kGoldenBoard = "QsJh2h8d3c";
inline constexpr const char* kGoldenOop = "QQ,JJ,AQs,KQs,T9s,76s";
inline constexpr const char* kGoldenIp = "AA,KK,AJs,QJs,A5s";
inline constexpr int kGoldenIterations = 300;
// Fixed identity and provenance so the bytes are reproducible (a real save uses a fresh UUIDv7 and the clock).
inline constexpr const char* kGoldenSolutionId = "01937a2b-4c5d-7e6f-8a9b-0c1d2e3f4a5b";

// The spot's tree as the engine builds it (what E4's adapter must produce from the spot JSON above).
inline TreeConfig golden_config() {
  TreeConfig c;
  c.initial_street = Street::kRiver;
  c.starting_pot = 100;
  c.effective_stack = 200;
  c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%", ""));
  c.add_allin_threshold = 0;
  c.force_allin_threshold = 0;
  c.merging_threshold = 0;
  return c;
}

struct GoldenSolve {
  std::vector<Card> board;
  ActionTree tree;
  std::unique_ptr<RefSolver> solver;
  GoldenSolve() : board(*parse_cards(kGoldenBoard)), tree(golden_config()) {
    CardMask bm = 0;
    for (Card c : board) bm |= CardMask{1} << c;
    solver = std::make_unique<RefSolver>(
        tree, board,
        std::array<PrivateHands, 2>{private_hands(Range::parse(kGoldenOop), bm), private_hands(Range::parse(kGoldenIp), bm)});
    solver->iterate(kGoldenIterations);
  }
};

inline std::string golden_bytes(GoldenSolve& g) {
  Solver& s = *g.solver;
  const std::string tree = tree_section(g.tree);
  const std::string hands = hands_section(s);
  const RootValues rv = s.root_values();
  // Pot-share convention for every value (nodeview.md §5): MES = best-response value + starting pot / 2.
  const auto br = s.best_response_values();
  const double half_pot = 0.5 * double(golden_config().starting_pot);
  const std::array<double, 2> mes{br[0] + half_pot, br[1] + half_pot};
  const double expl = s.exploitability(), expl_pct = s.exploitability_pct();
  const std::string summary = "{\"ev\":[" + num(rv.game_value[0]) + "," + num(rv.game_value[1]) + "],\"exploitability_chips\":" +
                              num(expl) + ",\"exploitability_pct\":" + num(expl_pct) +
                              ",\"iteration\":" + std::to_string(s.iterations()) + ",\"mes\":[" + num(mes[0]) + "," +
                              num(mes[1]) + "]}";
  std::vector<Section> secs;
  secs.push_back({"tree", "raw", "", true, tree});
  secs.push_back({"hands", "raw", "", true, hands});
  secs.push_back({"strategy/river", "chunked", "river", true, strategy_section(s, g.board, Street::kRiver)});
  secs.push_back({"summary/root", "json", "", true, summary});
  std::map<std::string, std::string> h;
  h["schema"] = "\"gs.sol/1\"";
  h["solution_id"] = std::string("\"") + kGoldenSolutionId + "\"";
  h["save_mode"] = "\"standard\"";
  h["spot"] = kGoldenSpotJson;
  // spot_key is omitted (null members are dropped in canonical JSON) until E4 computes it.
  h["layout"] = "{\"hand_order\":\"engine\",\"isomorphism\":false,\"quant\":\"u16\"}";
  h["tree"] = "{\"fingerprint\":\"fnv1a64:" + hex64(fnv1a64(tree.data(), tree.size())) + "\",\"nodes\":" +
              std::to_string(g.tree.size()) + ",\"section\":\"tree\"}";
  h["provenance"] = "{\"backend\":\"ref\",\"created\":\"2026-12-05T00:00:00Z\",\"engine\":\"hu_postflop\",\"git\":\"\","
                    "\"iterations\":" + std::to_string(s.iterations()) + ",\"machine\":\"golden\",\"metrics\":{\"exploitability_pct\":" +
                    num(expl_pct) + "},\"options\":{},\"trace\":[],\"version\":\"gsol-golden-1\",\"wall_s\":0}";
  return assemble(h, secs);
}

}  // namespace gs::gsol
