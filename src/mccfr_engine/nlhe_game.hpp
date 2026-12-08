// The NLHE preflop game of the nlhe_mccfr engine (MC6; docs/design/mc6.md §2, mccfr.md §2, preflop_scope.md §4.1).
//
// A gs::mccfr Game over MC3's compiled PreflopTree, for any seat count 2-10 and any rules tree:
//
//  * Public tree: the PreflopTree's nodes, one for one and in the same node-id order (so the store order of the
//    trainer, the order of gs.sol/2 `tree/v2` and the order of `strategy/preflop` are the same). Decisions have
//    169 classes (the actor's hand class) and are averaged by the Pluribus-style pass; folds, all-in showdowns and
//    flop roots are terminals. `exited` = the folded seats.
//  * Chance: one deck, a fresh full deal per traversal (N hole-card pairs and five board cards), true card
//    removal between every seat, folded ones included (mccfr.md §2.2, user decision 2026-12-07). Full ranges with
//    equal weights deal by a partial Fisher-Yates shuffle; any other ranges by the reference rejection sampler
//    (each seat's combo from its weights, the whole deal again on a card conflict).
//  * Terminals: every fold and all-in terminal is settled exactly as gs::settle_pots settles it (main and side
//    pots, uncalled chips returned, antes dead, odd chips to the first winner in seat order, rake on a pot that
//    saw a board and, without no_flop_no_drop, on folds too), from pots built once per terminal and the hand
//    ranks of the eligible seats on the dealt board. A flop root (a heads-up pot that reaches the flop) is the
//    `equity` leaf of spot_v2.md §7 (leaf_model {kind: equity}): the two live hands are shown down on the dealt
//    board, i.e. each wins the pot with its equity (MC8 brings equity-realization leaves, MC10 the postflop).
//  * Heads-up showdowns in expectation (variance reduction, exact): with GameSettings::hu_combo set, a
//    terminal or flop root at which both seats of a two-seat game are live pays its expectation over every
//    board, u_lose + equity x (u_win - u_lose) with the exact combo-against-combo equity (gs_equity's
//    HuComboTable), instead of the outcome on the dealt board. This equals settle_pots averaged over the
//    boards whenever a split pot divides evenly (u_tie = (u_win + u_lose) / 2: no odd chip), which the
//    constructor checks per terminal; a terminal with an odd chip keeps the dealt board. With folded seats
//    (three or more seats) the folded hands' cards would change the board distribution, so those keep the
//    dealt board too. Measured: heads-up push/fold NashConv at 1e7 iterations about 7x lower (mc6.md §5).
//  * TerminalModel::kIndependentClasses (validation only, 2-3 seats, rake-free): the chart convention of
//    pushfold.hpp: a contested pot of two seats is split by their heads-up class equity, of three seats by the
//    three-way class shares; the deal is still one deck (the portfolio's deal weights).
//
// Utilities are chips (the spot's chip unit), zero-sum without rake. The game is copyable data plus pointers
// to the tree and the tables, which must outlive it.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/mccfr/game.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"

namespace gs::mccfr::nlhe {

namespace rules = gs::mccfr::rules;
static_assert(rules::kMaxSeats == gs::kMaxSeats, "the rule layer and the showdown share the seat limit");

using pushfold::TerminalModel;

struct GameSettings {
  TerminalModel model = TerminalModel::kTrueGame;
  RakeRule rake;  // rate in [0, 1] (gs.spot/2 `pct` / 100), cap in chips
  // Per seat, the initial weight of each combo (gs.spot/2 `range`); empty = every seat's full range.
  std::vector<std::array<float, kNumCombos>> weights;
  // TerminalModel::kIndependentClasses: the class tables (heads-up, and three-way for 3 seats). Not owned.
  const pushfold::ClassTables* tables = nullptr;
  // Exact heads-up showdowns in expectation (above); null = the dealt board. Not owned.
  const equity::HuComboTable* hu_combo = nullptr;
};

struct Deal {
  std::array<Hole, kMaxSeats> hole{};
  std::array<uint8_t, kMaxSeats> cls{};
  std::array<Card, 5> board{};
  std::array<HandRank, kMaxSeats> rank{};
  uint32_t ranked = 0;   // bit s: rank[s] is computed (lazily, on the first showdown that needs it)
  bool board_ready = false;
  BoardEval eval;        // the board, prepared on first use
};

// A terminal's money, prepared once: the pots of gs::build_pots and what does not depend on the cards.
struct Terminal {
  int32_t node = -1;
  rules::NodeKind kind = rules::NodeKind::kFold;
  SeatMask live = 0;
  PotInput input;          // what settle_pots would get
  Pots pots;               // build_pots(input)
  bool raked = false;      // rake applies here (a board is seen, or no_flop_no_drop is off) and is > 0
  double cap = 0;          // rake cap for this terminal
  std::array<double, kMaxSeats> paid{};  // committed + dead per seat (chips put in)
  // Heads-up expectation (GameSettings::hu_combo): seat s nets lose[s] + equity_s x (win[s] - lose[s]).
  bool expect = false;
  std::array<double, 2> win{}, lose{};
};

class PreflopGame {
 public:
  using Deal = nlhe::Deal;

  // Throws std::invalid_argument for settings the game cannot play: a weights vector of the wrong size or an
  // empty range, ranges that cannot be dealt together (or almost never: check_dealable), kIndependentClasses
  // with more than 3 seats, with rake, or without the tables it needs.
  PreflopGame(const rules::PreflopTree& tree, GameSettings settings);

  int num_players() const { return n_; }
  const PublicTree& tree() const { return pub_; }
  const rules::PreflopTree& rules_tree() const { return *tree_; }
  const GameSettings& settings() const { return settings_; }
  bool has_flop_roots() const { return tree_->counts().flop_roots > 0; }
  bool full_ranges() const { return full_; }

  // Deals every seat and the board. Weighted ranges: throws std::runtime_error after kMaxDealTries card
  // conflicts in a row (the constructor's checks make that practically impossible).
  void deal(RngStream& rng, Deal& d) const;
  static constexpr uint64_t kTrialDeals = uint64_t(1) << 20;
  static constexpr uint64_t kMaxDealTries = uint64_t(1) << 26;
  uint32_t infoset_class(uint32_t node, Deal& d) const { return d.cls[pub_.nodes[node].actor]; }
  uint32_t chance_child(uint32_t, Deal&) const { return 0; }
  // At a terminal: the seat's net chips. At a node where the seat has folded: minus what it put in.
  double utility(uint32_t node, int player, Deal& d) const;
  // Every seat's net chips at a terminal.
  void utilities(uint32_t node, Deal& d, double* out) const;

  // The terminal record of a terminal node (index into terminals()), -1 for decisions.
  int32_t terminal_of(uint32_t node) const { return terminal_of_[node]; }
  const std::vector<Terminal>& terminals() const { return terminals_; }

 private:
  bool try_holes(RngStream& rng, Deal& d, CardMask& used) const;
  void check_dealable() const;
  void prepare_board(Deal& d) const;
  HandRank rank_of(Deal& d, int seat) const;
  double seat_net(const Terminal& t, int p, Deal& d) const;
  double seat_net_classes(const Terminal& t, int p, const Deal& d) const;

  const rules::PreflopTree* tree_;
  GameSettings settings_;
  int n_ = 0;
  bool full_ = true;
  PublicTree pub_;
  std::vector<Terminal> terminals_;
  std::vector<int32_t> terminal_of_;
  std::vector<std::array<double, kMaxSeats>> paid_;  // per node: committed + dead per seat
  // Rejection sampler: per seat an alias table over its combos with positive weight.
  struct Alias {
    std::vector<uint16_t> combo, alias;
    std::vector<double> prob;
  };
  std::vector<Alias> alias_;
};

}  // namespace gs::mccfr::nlhe
