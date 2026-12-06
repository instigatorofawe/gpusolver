// gqos: the G-QoS measurement harness CLI (gui.md §3.6; see gqos.hpp).
//
//   gqos [--spot FILE] [--backend hybrid|cpu] [--rounds N] [--warmup S] [--window S] [--background]
//        [--no-ui] [--no-queries] [--no-idle] [--ui-work MS] [--measure]
//
// Defaults: schemas/examples/S3_QsJh2h.ispot on hybrid, 3 rounds, 2 s warm-up, 10 s windows. Gate G-QoS
// itself (I1) uses S4 with 60 s windows and the app's frame probe; do not point this at S4 casually (12+ GiB).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>

#include "gqos.hpp"

int main(int argc, char** argv) {
  gs::gqos::Options o;
  std::string spot = std::string(GPUSOLVER_SOURCE_DIR) + "/schemas/examples/S3_QsJh2h.ispot";
  std::string backend = "hybrid";
  bool background = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "gqos: %s needs a value\n", a.c_str());
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--spot") spot = next();
    else if (a == "--backend") backend = next();
    else if (a == "--rounds") o.rounds = std::atoi(next().c_str());
    else if (a == "--warmup") o.warmup_s = std::atof(next().c_str());
    else if (a == "--window") o.window_s = std::atof(next().c_str());
    else if (a == "--ui-work") o.ui_work_ms = std::atof(next().c_str());
    else if (a == "--background") background = true;
    else if (a == "--no-ui") o.ui_probe = false;
    else if (a == "--no-queries") o.queries = false;
    else if (a == "--no-idle") o.idle_baseline = false;
    else if (a == "--measure") o.measure_exploitability = true;
    else {
      std::fprintf(stderr,
                   "usage: gqos [--spot FILE] [--backend hybrid|cpu] [--rounds N] [--warmup S] [--window S]\n"
                   "            [--background] [--no-ui] [--no-queries] [--no-idle] [--ui-work MS] [--measure]\n");
      return 2;
    }
  }
  std::ifstream f(spot);
  if (!f) {
    std::fprintf(stderr, "gqos: cannot read %s\n", spot.c_str());
    return 1;
  }
  std::stringstream ss;
  ss << f.rdbuf();
  o.spot_json = ss.str();
  o.engine_json = "{\"backend\":\"" + backend + "\"}";
  o.configs = gs::gqos::default_configs(background);
  o.log = [](const std::string& s) { std::fprintf(stderr, "%s\n", s.c_str()); };
  try {
    const gs::gqos::Report r = gs::gqos::run(o);
    std::cout << r.to_text();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "gqos: %s\n", e.what());
    return 1;
  }
  return 0;
}
