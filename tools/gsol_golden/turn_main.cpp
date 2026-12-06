// make_gsol_golden_turn: writes the E7a turn golden (docs/design/gsol_format.md §7).
//   make_gsol_golden_turn <out.isol>
#include <cstdio>
#include <fstream>

#include "turn_golden.hpp"

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: make_gsol_golden_turn <out.isol>\n");
    return 2;
  }
  gs::gsol::TurnGoldenSolve g;
  const std::string bytes = gs::gsol::turn_golden_bytes(g);
  std::ofstream(argv[1], std::ios::binary) << bytes;
  std::printf("wrote %s (%zu bytes, %zu tree nodes, %d river boards, exploitability %.4f%% pot)\n", argv[1], bytes.size(),
              g.tree->size(), g.solver->layout().num_boards(gs::Street::kRiver), g.solver->exploitability_pct());
  return 0;
}
