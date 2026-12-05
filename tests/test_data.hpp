// Shared test inputs: the SRP BTN-vs-BB ranges from tools/pfs_baseline/profile_flop.rs and a
// loader for the private-hand dump in bench/data/.
#pragma once

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "gpusolver/cards.hpp"

namespace gs::test {

inline constexpr const char* kSrpOopRange =
    "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s";
inline constexpr const char* kSrpIpRange =
    "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s";

// Reads bench/data/<name>: lines "flop <cards>", "oop <hole> <hole> ...", "ip ...".
struct HandDump {
  std::string flop;
  std::vector<Hole> hands[2];
};

inline HandDump load_hand_dump(const std::string& name) {
  HandDump d;
  std::ifstream in(std::string(GPUSOLVER_SOURCE_DIR) + "/bench/data/" + name);
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    std::string key, tok;
    ls >> key;
    if (key == "flop") {
      ls >> d.flop;
      continue;
    }
    const int p = key == "oop" ? 0 : key == "ip" ? 1 : -1;
    if (p < 0) continue;
    while (ls >> tok) {
      const auto cards = parse_cards(tok);
      if (cards && cards->size() == 2) d.hands[p].push_back(Hole{(*cards)[0], (*cards)[1]});
    }
  }
  return d;
}

}  // namespace gs::test
