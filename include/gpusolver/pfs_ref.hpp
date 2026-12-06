// Reader for ".pfsref" reference files: a spot solved by postflop-solver (pfs) with its exploitability
// trace, root EVs / equities and (optionally) the strategy at every decision node. Written by the pfs-ref
// tooling (tools/pfs_baseline); the format is text, one record per line:
//
//   pfsref 1
//   spot <name>
//   board <cards>                      e.g. QsJh2h8d3c
//   initial <flop|turn|river>
//   pot <int>
//   stack <int>
//   sizes <street> <oop_bet>;<oop_raise>;<ip_bet>;<ip_raise>   one per street from the initial one; '-' = none
//   thresholds <add_allin> <force_allin> <merging>
//   rake <rate> <cap>                  optional, absent = no rake; pfs rake_rate / rake_cap ("inf" = none)
//   range oop <range>  /  range ip <range>
//   hands oop <n> <hole> ...  /  hands ip <n> <hole> ...        pfs private_cards order
//   iterations <n>
//   trace <iteration> <exploitability_chips>                    zero or more
//   exploitability <chips>
//   ev oop <chips>  /  ev ip <chips>
//   hand_ev oop <n floats>  /  hand_ev ip <n floats>            pfs expected_values(p) at the root
//   hand_eq oop <n floats>  /  hand_eq ip <n floats>            pfs equity(p) at the root
//   node <path> <player> <k> <token_1> ... <token_k>            full dumps only, preorder
//   strat <k * n floats>                                        follows its node line; action-major
//   end
//
// Paths are action tokens from the root joined by '/', root '-'; tokens F, X, C, B<amt>, R<amt>, A<amt>,
// D<card> (see RefSolver::find). Unknown record keys are ignored, so the format can grow.
#pragma once

#include <array>
#include <istream>
#include <string>
#include <utility>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/tree_config.hpp"

namespace gs {

struct PfsRefNode {
  std::string path;
  int player = 0;
  std::vector<std::string> actions;
  std::vector<float> strategy;  // actions.size() x num_hands(player), action-major
};

struct PfsRef {
  int version = 0;
  std::string spot;
  std::string board_text;
  std::vector<Card> board;
  Street initial = Street::kRiver;
  int pot = 0, stack = 0;
  // sizes[street][k], k = oop_bet, oop_raise, ip_bet, ip_raise (pfs size syntax; empty = none).
  std::array<std::array<std::string, 4>, kNumStreets> sizes{};
  std::array<bool, kNumStreets> has_sizes{};
  double add_allin = 0, force_allin = 0, merging = 0;
  double rake_rate = 0, rake_cap = 0;  // pfs TreeConfig fields (absent record: 0 / 0 = no rake)
  std::array<std::string, 2> range;
  std::array<std::vector<Hole>, 2> hands;
  int iterations = 0;
  std::vector<std::pair<int, double>> trace;
  double exploitability = 0;
  std::array<double, 2> ev{};
  std::array<std::vector<float>, 2> hand_ev, hand_eq;
  std::vector<PfsRefNode> nodes;  // empty unless the file is a full dump (or nodes were skipped)

  // The bet tree of the spot (sizes, thresholds, rake; no donk sizes). Throws std::invalid_argument on bad
  // sizes.
  TreeConfig tree_config() const;
};

// Throws std::runtime_error with the line number on malformed input. `with_nodes = false` skips the
// node / strat records (fast header + root values only).
PfsRef parse_pfsref(std::istream& in, bool with_nodes = true);
PfsRef read_pfsref(const std::string& path, bool with_nodes = true);

}  // namespace gs
