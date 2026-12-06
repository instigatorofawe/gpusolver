// The E7a turn golden (docs/design/gsol_format.md §7): a turn-rooted spot with suit isomorphism (QsJs2s8h:
// clubs and diamonds interchangeable on the river) solved by RefSolver, written by the PRODUCTION writer
// (src/gsol). It freezes what the river golden cannot show: the boards section, isomorphic board instances and
// zstd-compressed strategy chunks (pinned zstd 1.5.7). tools/gsol_golden/turn_main.cpp writes
// tests/fixtures/gsol/golden_turn.isol; tests/api/test_gsol_e7a.cpp regenerates and compares it byte for byte
// and reads it back with both the W0 structural parser and the production reader.
#pragma once

#include <memory>
#include <string>

#include "gpusolver/range.hpp"
#include "gpusolver/solver_ref.hpp"
#include "gsol/gsol.hpp"
#include "gsol/hu_spot.hpp"

namespace gs::gsol {

inline constexpr const char* kTurnGoldenSpotJson =
    "{\"game\":{\"ante\":0,\"bb\":2,\"chip_unit\":1,\"rake\":{\"pct\":0},\"variant\":\"nlhe\"},\"players\":[{\"id\":\"BB\","
    "\"role\":\"OOP\",\"stack\":300},{\"id\":\"BTN\",\"role\":\"IP\",\"stack\":300}],\"ranges\":{\"BB\":\"AA,KK,QQ,JJ,TT,99,"
    "88,AKs,AQs,AJs,KQs,QJs,JTs,T9s,98s,AKo,AQo\",\"BTN\":\"AA,KK,QQ,JJ,TT,AKs,AQs,KQs,QJs,JTs,T9s,AKo,KJo\"},\"schema\":"
    "\"gs.spot/1\",\"start\":{\"board\":\"QsJs2s8h\",\"in_hand\":[\"BB\",\"BTN\"],\"pot\":100,\"street\":\"turn\",\"to_act\":"
    "\"BB\"},\"tree\":{\"kind\":\"sizes\",\"sizes\":{\"river\":[{\"bet\":\"75\",\"raise\":\"3x\",\"seat\":\"BB\"},{\"bet\":"
    "\"75\",\"raise\":\"3x\",\"seat\":\"BTN\"}],\"turn\":[{\"bet\":\"50\",\"raise\":\"\",\"seat\":\"BB\"},{\"bet\":\"50\","
    "\"raise\":\"3x\",\"seat\":\"BTN\"}]},\"syntax\":\"pio\"}}";
inline constexpr int kTurnGoldenIterations = 60;
inline constexpr const char* kTurnGoldenSolutionId = "01937a2b-4c5d-7e6f-8a9b-0c1d2e3f4a5c";

struct TurnGoldenSolve {
  solfile::HuSpot spot;
  std::unique_ptr<ActionTree> tree;
  std::unique_ptr<RefSolver> solver;
  TurnGoldenSolve() : spot(solfile::compile_hu_spot(kTurnGoldenSpotJson)), tree(std::make_unique<ActionTree>(spot.config)) {
    const CardMask bm = mask_of(spot.board);
    RefSolverOptions o;
    o.use_isomorphism = true;
    solver = std::make_unique<RefSolver>(
        *tree, spot.board,
        std::array<PrivateHands, 2>{private_hands(spot.ranges[0], bm), private_hands(spot.ranges[1], bm)}, o);
    solver->iterate(kTurnGoldenIterations);
  }
};

inline std::string turn_golden_bytes(TurnGoldenSolve& g) {
  solfile::StandardInput in;
  in.solver = g.solver.get();
  in.isomorphism = true;
  in.spot_json = kTurnGoldenSpotJson;
  in.solution_id = kTurnGoldenSolutionId;
  in.provenance_json =
      "{\"backend\":\"ref\",\"created\":\"2026-12-05T00:00:00Z\",\"engine\":\"hu_postflop\",\"git\":\"\",\"iterations\":" +
      std::to_string(kTurnGoldenIterations) +
      ",\"machine\":\"golden\",\"options\":{\"isomorphism\":true},\"trace\":[],\"version\":\"gsol-golden-turn-1\",\"wall_s\":0}";
  return solfile::standard_bytes(in);
}

}  // namespace gs::gsol
