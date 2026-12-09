// pushfold_exact: full-width vector CFR over the 169 hand classes for 2 and 3 seats, with exact best
// responses (MC5; docs/design/mc5.md, preflop_scope.md §3.1, §6 V1/V5, mccfr.md §1, §3).
//
// The game is a preflop tree compiled by the rule compiler (MC3) whose terminals are all folds and all-in
// showdowns (push/fold, or any rules tree without a flop root), dealt from one deck. A seat's infoset is
// (decision node, hand class); the chance model is class level and exact:
//
//  * deal weights are the exact deal counts per seating (gs_equity: 1,624,350 heads-up, 1,832,266,800
//    three-way): card removal between all dealt hands, folded ones included, is exact in the weights;
//  * pots are built from the terminal's commitments by gs::build_pots (main and side pots, antes dead,
//    uncalled chips returned) and split by the class-level win shares of their eligible seats; ties split
//    exactly (fractional chips: the engine's odd-chip rule, mc2.md §4 rule 3, moves at most one chip unit on
//    a tie and is not modeled here);
//  * TerminalModel::kTrueGame (the reference, user decision 2026-12-07): a pot contested by two seats while a
//    third hand is out (folded, or all-in for less and not eligible) uses E2[i, j | k], the heads-up equity
//    with the third hand's cards dead; a pot of all three uses the three-way shares. With two seats the
//    heads-up table is exact.
//  * TerminalModel::kIndependentClasses (validation only, mccfr.md §2.3): a two-seat pot uses the heads-up
//    equity of the pair, ignoring the third hand (the portfolio's convention and the usual chart convention).
//    The deal weights stay the exact three-way counts (as in the portfolio solver).
//
// Utilities are rake-free (gs.spot/2's rules layer carries no rake; the reference game is rake-free) and
// zero-sum; values are reported in big blinds per hand (the spot's bb), NashConv = sum over seats of the
// best-response gains (mccfr.md §2.4; for two seats exploitability = NashConv / 2).
//
// Layout of a profile (mccfr.md §5): for decision d (dense index, PreflopTree::decision_nodes order) with k
// actions, the probabilities of class c are profile[169 * action_offset(d) + c * k + a], a in edge order.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/showdown.hpp"

namespace gs {
class ThreadPool;
}
namespace gs::equity {
struct HuClassTable;
struct ThreewayTable;
struct DeadClassTable;
struct EnsureOptions;
}  // namespace gs::equity

namespace gs::pushfold {

namespace rules = gs::mccfr::rules;

inline constexpr int kClasses = 169;
inline constexpr int kMaxExactSeats = 3;

enum class TerminalModel : uint8_t { kTrueGame, kIndependentClasses };
const char* terminal_model_name(TerminalModel m);  // "true_game", "independent_classes"
// Accepts the names above (and "true", "compat" as short forms).
bool parse_terminal_model(std::string_view text, TerminalModel& out);

// ---------------------------------------------------------------------------------------------------------
// Class-level chance model

// Dense class tables for 2 and 3 seats. `classes` is 169 for poker; tests use small synthetic decks. All
// weights are deal counts per seating (symmetric under any permutation of the seats).
struct ClassTables {
  int classes = 0;
  std::vector<double> w2;   // [i * K + j]: deals with seat 0 in class i, seat 1 in class j
  std::vector<double> eq2;  // [i * K + j]: heads-up equity of class i against j (0.5 on the diagonal)
  // Three seats (empty when not loaded):
  std::vector<double> w3;  // [(a * K + b) * K + c]: deals per seating (a, b, c)
  std::vector<double> s3;  // w3 x pot share of a against b and c (three-way all-in, ties split)
  std::vector<double> d3;  // w3 x E2[a, b | c]: heads-up equity of a against b with c's cards dead
                           // (needed by TerminalModel::kTrueGame only)
  // Where the numbers come from, for provenance ("hu_class=<sha256> threeway=<sha256> ...").
  std::string provenance;

  bool has_threeway() const { return !w3.empty() && !s3.empty(); }
  bool has_dead() const { return !d3.empty(); }
};

// From gs_equity's exact tables. `three` and `dead` may be null (two seats; or three seats under
// kIndependentClasses without the E2 table).
ClassTables tables_from_equity(const equity::HuClassTable& hu, const equity::ThreewayTable* three,
                               const equity::DeadClassTable* dead, std::string provenance);
// The tables a game of `seats` seats under `model` needs, through gs::equity::ensure_table (cache, sha256
// verified; generation follows `opt.generate`). Provenance lists the files' sha256.
ClassTables load_equity_tables(int seats, TerminalModel model, const equity::EnsureOptions& opt);
// The same from a directory holding the table files (hu_class.gseq, ...), each verified against the
// manifest sha256; throws if one is missing or differs.
ClassTables load_equity_tables_from_dir(int seats, TerminalModel model, const std::filesystem::path& dir);

// ---------------------------------------------------------------------------------------------------------
// Terminals

// The money of one terminal, independent of the cards: pots with a single eligible seat, returned chips,
// commitments and antes are folded into `fixed`; only pots with two or more eligible seats depend on cards.
struct ContestedPot {
  double amount = 0;  // chips
  SeatMask eligible = 0;
};
struct TerminalInfo {
  int32_t node = -1;
  bool showdown = false;  // an all-in showdown or a flop root (else a fold terminal)
  // MC8: a flop root (a leaf). With the equity leaf model it is a showdown on the board (terminal_utility);
  // with EQR (`eqr`) its contested pots are split by rules::eqr_split with these factors (ClassGame).
  bool flop = false, eqr = false;
  std::array<double, kMaxSeats> factor{};
  SeatMask live = 0;
  std::array<double, kMaxSeats> fixed{};  // chips: sole pots + returned - committed - antes
  std::vector<ContestedPot> contested;
};
// Every terminal of the tree in node-id order. Throws std::invalid_argument for a flop root unless
// `flop_roots` (MC8: flop roots as leaves under the spot's leaf model).
std::vector<TerminalInfo> terminal_infos(const rules::PreflopTree& tree, bool flop_roots = false);
// Utility of `seat` at a terminal for the given hand ranks (higher is better; read for eligible seats only):
// each contested pot is split equally between its eligible seats of the highest rank.
double terminal_utility(const TerminalInfo& t, int seat, std::span<const uint16_t> ranks);
// MC8: class-level all-in equities for EQR leaves (rules::LeafModel): eq2[i * 169 + j] (heads-up, class i
// against j) and the three-way pot share of class a against b and c (needed only for a pot of three).
struct LeafEquities {
  const double* eq2 = nullptr;
  std::function<double(int a, int b, int c)> share3;
};
// Utility of `seat` at an EQR leaf (TerminalInfo::eqr) for the seats' hand classes: each contested pot split by
// rules::eqr_split over its eligible seats in seat order (the split of nlhe_mccfr's game, nlhe_game.hpp; no rake).
double leaf_utility(const TerminalInfo& t, int seat, std::span<const int> classes, const LeafEquities& le);

// ---------------------------------------------------------------------------------------------------------
// Game

// A compiled tree plus a class model. Two or three seats; every terminal a fold or an all-in showdown, or
// (MC8, two seats only) a flop root valued by the spot's leaf model: the equity leaf pays the class equity
// (the expectation over the boards of the dealt-board showdown), the EQR leaf the class-level EQR split
// (exactly the leaf of nlhe_mccfr's game, nlhe_game.hpp), so this is the full-width reference of "HU preflop
// with leaf values" (preflop_scope.md §3.1, §6 V7).
class ClassGame {
 public:
  // Throws std::invalid_argument naming the problem: more than 3 seats, a flop root with three seats, tables
  // missing for the model (three-way tables for 3 seats, E2 for the true game), classes mismatched.
  ClassGame(const rules::PreflopTree& tree, const ClassTables& tables, TerminalModel model);

  const rules::PreflopTree& tree() const { return *tree_; }
  const ClassTables& tables() const { return *tables_; }
  TerminalModel model() const { return model_; }
  int seats() const { return n_; }
  int classes() const { return K_; }
  // Total deal weight (sum of all deal counts) and, per class, the weight of the deals giving a seat that
  // class (the same for every seat: the tables are symmetric).
  double total_weight() const { return total_; }
  std::span<const double> class_weight() const { return class_weight_; }
  size_t num_edges() const { return num_edges_; }
  size_t profile_size() const { return profile_size_; }
  const std::vector<TerminalInfo>& terminals() const { return terminals_; }
  // Global index of edge a of node `node` (PreflopTree::edges order; the edge array of the tree).
  size_t edge_index(int32_t node, int a) const { return size_t(tree_->node(node).first_edge) + size_t(a); }
  // The last edge taken by `seat` on the path to `node`, or -1 if the seat has not acted there.
  int32_t last_edge(int32_t node, int seat) const {
    return last_edge_[size_t(node) * size_t(n_) + size_t(seat)];
  }

  // Reach of every seat after each of its own actions: edge_reach[e * K + c] = the actor's probability of
  // playing the sequence of its actions up to and including edge e with class c. A uniform profile has
  // reach 1 / k after a k-action decision.
  void edge_reach(std::span<const double> profile, std::vector<double>& out) const;
  // Counterfactual values of `seat` at every terminal: out[t * K + c] = sum over deals giving the seat class
  // c of weight x (product of the other seats' reach to terminal t) x the seat's expected utility there
  // (chips x deal counts; unnormalized). `pool` may be null.
  void terminal_cfv(int seat, std::span<const double> edge_reach, std::vector<double>& out,
                    ThreadPool* pool) const;

 private:
  const rules::PreflopTree* tree_;
  const ClassTables* tables_;
  TerminalModel model_;
  int n_ = 0, K_ = 0;
  double total_ = 0;
  std::vector<double> class_weight_;
  size_t num_edges_ = 0, profile_size_ = 0;
  std::vector<TerminalInfo> terminals_;
  std::vector<int32_t> terminal_of_node_;  // node -> terminal index or -1
  std::vector<int32_t> last_edge_;         // nodes x seats
  // MC8, heads-up EQR leaves: K x K tables of a seat's share of the pot (its class, the other's class), and per
  // terminal and seat the table to use (-1: the class equity eq2).
  std::vector<std::vector<double>> leaf_share_;
  std::vector<std::array<int32_t, 2>> leaf_table_;
};

// ---------------------------------------------------------------------------------------------------------
// Exact evaluation (2 and 3 seats)

struct Evaluation {
  std::vector<double> value_bb;          // per seat: expected utility of the profile, bb per hand
  std::vector<double> best_response_bb;  // per seat: best-response value against the others
  std::vector<double> gain_bb;           // best_response - value
  double nash_conv_bb = 0;               // sum of the gains
  // Per infoset and action, profile layout: the counterfactual value of the action (the seat continues with
  // the profile below it), divided by the deal weight of the class (bb per dealt hand of that class).
  std::vector<double> action_value_bb;
};

// A uniform profile (every action equally likely) of the right size for `classes` classes per decision.
std::vector<double> uniform_profile(const rules::PreflopTree& tree, int classes = kClasses);
// Exact values, best responses and NashConv of `profile` (rows need not be normalized exactly: each row is
// used as given). `pool` may be null.
// `locked` (MC18 node locking; empty = none): one flag per infoset, locked[d * classes + c] for decision d
// (PreflopTree::decision_nodes order) and class c. A best response plays the profile's row at a locked infoset of
// its own (the locked game's best response: gui_contracts.md §4.13), so gains and NashConv are the locked game's.
Evaluation evaluate_exact(const ClassGame& game, std::span<const double> profile, ThreadPool* pool = nullptr,
                          std::span<const uint8_t> locked = {});

// ---------------------------------------------------------------------------------------------------------
// Solver

enum class Algorithm : uint8_t { kDcfr, kCfrPlus };
const char* algorithm_name(Algorithm a);  // "dcfr", "cfr+"

struct SolveOptions {
  Algorithm algorithm = Algorithm::kDcfr;
  double alpha = 1.5, beta = 0.0, gamma = 2.0;  // DCFR(alpha, beta, gamma) (Brown & Sandholm 2019)
  int64_t max_iterations = 10000;
  double target_nash_conv_bb = 0;  // stop at the first check at or below it (0: run max_iterations)
  int64_t check_every = 0;         // NashConv of the average every so many iterations (0: only at the end)
  ThreadPool* pool = nullptr;
  std::function<void(int64_t iteration, double nash_conv_bb)> on_check;  // after each check
};

struct SolveResult {
  std::vector<double> profile;  // the average strategy (normalized rows)
  Evaluation eval;              // of the average
  int64_t iterations = 0;
  double seconds = 0;
  std::vector<std::pair<int64_t, double>> trace;  // (iteration, NashConv bb) at each check
};

// The solver of solve(), one iteration at a time (MC6: the pushfold_exact engine's iterate()). The game and
// the options (pool included) must outlive it; step() runs the same arithmetic as solve(), so N steps of one
// equal solve() of N iterations bit for bit.
class Solver {
 public:
  Solver(const ClassGame& game, const SolveOptions& opt);
  void step(int64_t n);
  int64_t iterations() const { return it_; }
  std::vector<double> average() const;  // normalized rows; uniform where never reached
  const std::vector<double>& current() const { return sigma_; }
  // The full state (iterations, regrets, current strategy, average sums), for checkpoints.
  const std::vector<double>& regrets() const { return regret_; }
  const std::vector<double>& average_sums() const { return avg_; }
  void set_state(int64_t iterations, std::vector<double> regret, std::vector<double> sigma, std::vector<double> avg);

 private:
  const ClassGame* g_;
  SolveOptions opt_;
  int64_t it_ = 0;
  std::vector<double> sigma_, regret_, avg_, reach_, tcfv_, val_;
};

// Alternating-update vector CFR over the class game: per iteration, each seat in seat order computes its
// counterfactual values against the current strategies of the others, updates its regrets (DCFR discounting
// or CFR+ clamping) and its average (weighted by its own reach and t^gamma for DCFR, t for CFR+).
SolveResult solve(const ClassGame& game, const SolveOptions& opt = {});

// ---------------------------------------------------------------------------------------------------------
// Push/fold spots

// A push/fold gs.spot/2 rules spot: `seats` seats in gs.spot/2 order (HU [BB, SB]; N >= 3 SB, BB, ..., BTN),
// every decision fold or all-in. Stacks are in big blinds *excluding* the ante (the portfolio's and the
// usual chart convention: a seat with stack S and ante a starts with S + a); bb_chips chips per big blind
// (the stack, blind and ante amounts must come out as integers). Seat ids are the position names.
rules::RulesSpot pushfold_spot(int seats, std::span<const double> stacks_bb, double ante_bb,
                               int64_t bb_chips = 100, double sb_bb = 0.5);
// The gs.spot/2 text of a push/fold spot of pushfold_spot() (MC6: the spot the engines nlhe_mccfr and
// pushfold_exact solve; compiles to the same tree). Only fold / all-in rules without `when` are written.
std::string pushfold_spot_json(const rules::RulesSpot& spot);
// compile() of the spot; throws std::invalid_argument with the diagnostics on failure.
rules::PreflopTree compile_or_throw(const rules::RulesSpot& spot);

}  // namespace gs::pushfold
