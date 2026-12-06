// make_gsol_golden: writes the C9 golden solution file (docs/design/gsol_format.md §7).
//   make_gsol_golden <out.isol>
#include <cstdio>
#include <fstream>

#include "golden.hpp"

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: make_gsol_golden <out.isol>\n");
    return 2;
  }
  gs::gsol::GoldenSolve g;
  const std::string bytes = gs::gsol::golden_bytes(g);
  std::ofstream(argv[1], std::ios::binary) << bytes;
  std::printf("wrote %s (%zu bytes, %zu tree nodes, exploitability %.4f%% pot)\n", argv[1], bytes.size(), g.tree.size(),
              g.solver->exploitability_pct());
  return 0;
}
