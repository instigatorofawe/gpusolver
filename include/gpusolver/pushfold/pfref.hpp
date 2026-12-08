// .pfref: text fixtures of exact push/fold references (MC5; docs/design/mc5.md §4, preflop_scope.md §6
// "Fixtures"). One file per configuration: the game, the terminal model, the tables (by sha256), the solver,
// the unit, then NashConv, per-seat gains and values, and per decision the strategy and the action values of
// all 169 classes.
//
//   gs.pfref/1
//   # free comment lines
//   game seats=3 bb=100 sb=50 ante=0 ante_mode=none
//   positions SB BB BTN
//   stacks_chips 1000 1000 1000
//   terminal_model true_game
//   tables hu_class.gseq=<sha256> threeway.gseq=<sha256> dead_class.gseq=<sha256>
//   solver pushfold_exact dcfr alpha=1.5 beta=0 gamma=2 iterations=2000
//   source gpusolver
//   unit bb_per_hand
//   nash_conv 1.2e-09
//   gain <one per seat>
//   value <one per seat>
//   decision <index> node <id> path <path> actor <position> actions <token> ...
//   range <% of the 1,326 combos per action>
//   p <token> <169 probabilities>          one line per action
//   ev <token> <169 action values>         one line per action: bb per dealt hand of the class
//   end
//
// Classes in the 13 x 13 grid order of hand_classes.hpp (AA = 0, AKs = 1, ..., 22 = 168). Stacks are chips at
// the start of the hand, before blinds and antes (gs.spot/2). Values and gains are bb per hand; NashConv is
// the sum of the gains (for two seats exploitability = NashConv / 2).
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/pushfold/pushfold.hpp"

namespace gs::pushfold {

struct PfrefDecision {
  int32_t index = 0, node = 0;
  std::string path, actor;
  std::vector<std::string> actions;  // C4 tokens
  std::vector<double> range_pct;     // per action
  std::vector<double> p;             // [a * 169 + c]
  std::vector<double> ev;            // [a * 169 + c]; empty if the file has none
};

struct Pfref {
  int seats = 0;
  int64_t bb = 100, sb = 50, ante = 0;
  std::string ante_mode = "none";
  std::vector<std::string> positions;
  std::vector<int64_t> stacks_chips;
  std::string terminal_model, tables, solver, source = "gpusolver", unit = "bb_per_hand";
  std::vector<std::string> comments;
  double nash_conv_bb = 0;
  std::vector<double> gain_bb, value_bb;
  std::vector<PfrefDecision> decisions;
};

std::string write_pfref(const Pfref& r);
// Throws std::runtime_error naming the line on a malformed file.
Pfref parse_pfref(std::string_view text);
Pfref read_pfref_file(const std::string& path);

// The rules spot of a file (push/fold: every decision fold or all-in).
rules::RulesSpot spot_of(const Pfref& r);
// A file from a tree, a profile and its evaluation (action values optional: empty skips the ev lines).
Pfref make_pfref(const rules::PreflopTree& tree, std::span<const double> profile, const Evaluation& ev,
                 TerminalModel model, std::string tables, std::string solver, std::string source,
                 bool with_ev = true);
// The profile stored in a file, in the tree's layout (decisions matched by path; throws if a decision of the
// tree is missing or its actions differ).
std::vector<double> profile_of(const Pfref& r, const rules::PreflopTree& tree);
// Range % of an action: combos (6 / 4 / 12 per class) times the probability, over 1,326.
double range_pct(std::span<const double> row_probs, size_t k, size_t a);

}  // namespace gs::pushfold
