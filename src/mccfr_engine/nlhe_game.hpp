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
//    board, i.e. each wins the pot with its equity (MC10 brings the postflop).
//  * MC8, EQR leaves (leaf_model {kind: eqr}, rules.hpp LeafModel; docs/design/mc8.md): a flop root that is a leaf
//    pays every contested pot split in proportion to factor x class-level all-in equity of its eligible seats
//    (rules::eqr_split; factors from rules::eqr_factors_at, equities from GameSettings::leaf: the heads-up class
//    table, the three-way pot shares for a pot of three). A deterministic function of the live seats' hand
//    classes: no board, no folded hands' card removal (the model's definition), no variance. Rake (a board is
//    seen) is paid in proportion to each seat's expected share of the pots, so the payoffs sum to minus the rake.
//    Two and three seats with chips behind (max_postflop_players <= 3). Takes precedence over hu_combo and the
//    terminal model at those roots.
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
// MC10, the blueprint (GameSettings::blueprint, blueprint.hpp): a flop root that matches a tree.postflop entry is
// a chance node over its heads-up postflop subtree (the exact engine's ActionTree, node ids after the preflop
// tree's); a postflop decision's class is the actor's card bucket on that street (GameSettings::buckets, true
// cards: the dealt board's first 3 / 4 / 5 cards), averaged by SWA; turn and river chance nodes have one child
// (the cards are in the deal and reach the strategy only through the buckets). Postflop terminals pay exactly
// what gs::settle_pots pays on the dealt cards (one pot between the two live seats with the preflop dead money,
// uncalled chips returned, odd chips to the first seat in seat order, rake on the pot: tested against
// settle_pots), never an expectation. prune_threshold() gives the pruning thresholds of preflop_scope.md §3.4.
//
// MC11c, a restricted flop set (GameSettings::flops; docs/design/mc11c.md §2): every deal first draws its flop from
// the set in proportion to the weights, then the hole cards and the turn and river from the cards left
// (deal_fixed). With full ranges this is the true deal conditioned on the flop being in the set (every valid
// (flop, hands) triple equally likely); with canonical flops weighted by their suit-isomorphism class sizes it is
// the true deal conditioned on the flop's class (buckets and classes are isomorphism invariant). A measurement
// game (the reduced blueprint of MC11c's convergence harness), never set by the backend; the sampled value
// estimators (node_values, root_values) do not apply it.
//
// MC14, three-way postflop (docs/design/mc14.md §4): a root of three live seats plays its N-seat template
// (spot::MultiwayTree): the actor is the template player's seat, a seat that folds postflop joins `exited` (the
// hand goes on between the other two), and every three-way terminal is a Terminal record settled by seat_net,
// i.e. exactly gs::settle_pots on the dealt cards: main and side pots from each seat's preflop plus postflop
// chips, folded seats' chips dead, rake on the whole pot (cap of a three-way flop). Folded seats' cards stay out
// of the deck (one deal). Heads-up roots keep the closed form above.
//
// Utilities are chips (the spot's chip unit), zero-sum without rake. The game is copyable data plus pointers
// to the tree and the tables, which must outlive it.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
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
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/buckets.hpp"

namespace gs::mccfr::nlhe {

namespace rules = gs::mccfr::rules;
static_assert(rules::kMaxSeats == gs::kMaxSeats, "the rule layer and the showdown share the seat limit");

using pushfold::TerminalModel;

// MC8: the class-level all-in equities of EQR leaves.
struct LeafEquity {
  std::vector<double> eq2;  // [i * 169 + j]: heads-up equity of class i against class j (0.5 on the diagonal)
  std::shared_ptr<const equity::ThreewayTable> three;  // three-way pot shares; null if no pot of three needs it
};
// From the gs_equity tables (`three` may be null).
std::shared_ptr<const LeafEquity> make_leaf_equity(const equity::HuClassTable& hu,
                                                   std::shared_ptr<const equity::ThreewayTable> three);
// Whether a tree under its leaf model has EQR leaves, and whether one of them splits a pot between three seats
// (it needs LeafEquity::three).
struct EqrNeeds {
  bool leaves = false, three_way = false;
};
EqrNeeds eqr_needs(const rules::PreflopTree& tree, const Blueprint* blueprint = nullptr);

struct GameSettings {
  TerminalModel model = TerminalModel::kTrueGame;
  RakeRule rake;  // rate in [0, 1] (gs.spot/2 `pct` / 100), cap in chips
  // Per seat, the initial weight of each combo (gs.spot/2 `range`); empty = every seat's full range.
  std::vector<std::array<float, kNumCombos>> weights;
  // TerminalModel::kIndependentClasses: the class tables (heads-up, and three-way for 3 seats). Not owned.
  const pushfold::ClassTables* tables = nullptr;
  // Exact heads-up showdowns in expectation (above); null = the dealt board. Not owned.
  const equity::HuComboTable* hu_combo = nullptr;
  // MC10: the blueprint's postflop subtrees and their card buckets (both or neither; null: flop roots are
  // equity leaves). The blueprint must have been built from the same tree.
  std::shared_ptr<const Blueprint> blueprint;
  std::shared_ptr<const Bucketing> buckets;
  // MC8: equities for EQR leaves; required when the tree's leaf model is eqr and it has leaves.
  std::shared_ptr<const LeafEquity> leaf;
  // MC8: a loaded solution browsing without its leaf equities (the tables are not at hand): the tree builds
  // without `leaf`, and a payoff at an EQR leaf throws (the backend offers no values then).
  bool leaf_unvalued = false;
  // Negative-regret pruning threshold (preflop_scope.md §3.4): C_I = -prune_c x (pot + effective stack behind)
  // at postflop decisions before the river, in chips.
  double prune_c = 1000;
  // MC11c: the flops a deal may have (above); empty = any flop. Distinct cards per flop, positive weights.
  // Refused with hu_combo (an expectation over every board) and with kIndependentClasses.
  struct Flop {
    std::array<Card, 3> cards{};
    double weight = 1;
  };
  std::vector<Flop> flops;
};

struct Deal {
  std::array<Hole, kMaxSeats> hole{};
  std::array<uint8_t, kMaxSeats> cls{};
  std::array<Card, 5> board{};
  std::array<HandRank, kMaxSeats> rank{};
  uint32_t ranked = 0;   // bit s: rank[s] is computed (lazily, on the first showdown that needs it)
  bool board_ready = false;
  BoardEval eval;        // the board, prepared on first use
  std::array<std::array<uint16_t, 3>, kMaxSeats> bucket{};  // MC10: per seat and street slot, lazily
  uint32_t bucketed = 0;  // bit 3 x seat + slot: bucket[seat][slot] is computed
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
  // MC8: an EQR leaf; factor per seat (rules::eqr_factors_at).
  bool eqr = false;
  std::array<double, kMaxSeats> factor{};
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
  bool restricted_flops() const { return !settings_.flops.empty(); }  // MC11c

  // Deals every seat and the board. Weighted ranges: throws std::runtime_error after kMaxDealTries card
  // conflicts in a row (the constructor's checks make that practically impossible).
  void deal(RngStream& rng, Deal& d) const;
  static constexpr uint64_t kTrialDeals = uint64_t(1) << 20;
  static constexpr uint64_t kMaxDealTries = uint64_t(1) << 26;
  // Deals with the first board.size() board cards fixed (values at a postflop node: its flop, turn, river);
  // the hole cards and the remaining board cards as deal() deals them, from the cards left. Weighted ranges by
  // rejection (throws like deal()).
  void deal_fixed(RngStream& rng, Deal& d, std::span<const Card> board) const;
  uint32_t infoset_class(uint32_t node, Deal& d) const {
    const PublicNode& n = pub_.nodes[node];
    if (n.aux == 0) return d.cls[n.actor];
    return bucket_of(d, n.actor, int(n.aux) - 1);
  }
  uint32_t chance_child(uint32_t, Deal&) const { return 0; }
  // The seat's bucket on street slot 0 flop .. 2 river of the dealt board (blueprints only).
  uint16_t bucket_of(Deal& d, int seat, int slot) const {
    const uint32_t bit = 1u << (3 * seat + slot);
    if (!(d.bucketed & bit)) {
      d.bucket[size_t(seat)][size_t(slot)] = buckets_->bucket(slot, d.hole[size_t(seat)], d.board.data());
      d.bucketed |= bit;
    }
    return d.bucket[size_t(seat)][size_t(slot)];
  }
  // Chips the seat has put in (blinds, bets, antes) at a public node; for a postflop node of a live seat its
  // preflop chips plus its postflop bets on the path (the template's commitment, in engine units, x chip_unit).
  double paid_at(uint32_t node, int seat) const;
  // MC10: C_I of a decision node (< 0 at postflop decisions before the river, else 0).
  float prune_threshold(uint32_t node) const { return node < n_pre_ ? 0.f : prune_[node - n_pre_]; }
  const Blueprint* blueprint() const { return bp_; }
  const Bucketing* buckets() const { return buckets_; }
  bool has_postflop() const { return bp_ != nullptr; }
  uint32_t preflop_nodes() const { return n_pre_; }
  // Street slot of a public node: -1 preflop, 0 flop, 1 turn, 2 river (postflop decisions, chance and terminal
  // nodes by their template street).
  int street_slot(uint32_t node) const { return node < n_pre_ ? -1 : int(post_street_[node - n_pre_]); }
  // At a terminal: the seat's net chips. At a node where the seat has folded: minus what it put in.
  double utility(uint32_t node, int player, Deal& d) const;
  // Every seat's net chips at a terminal.
  void utilities(uint32_t node, Deal& d, double* out) const;

  // The terminal record of a preflop terminal node (index into terminals()), -1 for decisions, flop roots
  // with postflop and postflop nodes.
  int32_t terminal_of(uint32_t node) const { return node < n_pre_ ? terminal_of_[node] : -1; }
  const std::vector<Terminal>& terminals() const { return terminals_; }
  // MC14: the Terminal record of a three-way postflop terminal node, null for any other node.
  const Terminal* multiway_terminal(uint32_t node) const {
    if (node < n_pre_ || node >= pub_.size()) return nullptr;
    const PublicNode& p = pub_.nodes[node];
    if (p.kind != NodeKind::kTerminal || !(p.aux & kPostTermN)) return nullptr;
    return &post_terms_n_[p.aux & ~kPostTermN];
  }

 private:
  bool try_holes(RngStream& rng, Deal& d, CardMask& used) const;
  void check_dealable() const;
  void prepare_board(Deal& d) const;
  HandRank rank_of(Deal& d, int seat) const;
  double seat_net(const Terminal& t, int p, Deal& d) const;
  double seat_net_classes(const Terminal& t, int p, const Deal& d) const;
  double seat_net_eqr(const Terminal& t, int p, const Deal& d) const;
  double post_utility(uint32_t node, int p, Deal& d) const;
  void build_postflop();
  bool try_holes_avoiding(RngStream& rng, Deal& d, CardMask& used, CardMask fixed) const;

  // MC10: a postflop terminal (one per root and template terminal).
  struct PostTerm {
    uint16_t root = 0;
    uint8_t showdown = 0;  // 0 fold, 1 showdown
    uint8_t folder = 0;    // fold: the seat that folded
    std::array<int64_t, 2> post{};  // chips OOP, IP put in since the flop root (the template's x chip_unit)
  };
  static constexpr uint32_t kPostTerm = 0x80000000u;  // PublicNode::aux of a postflop terminal: flag | index
  // MC14: a three-way postflop terminal: flag | index into post_terms_n_ (a Terminal settled by seat_net).
  static constexpr uint32_t kPostTermN = 0x40000000u;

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
  // MC11c: cumulative flop weights (GameSettings::flops), normalized to end at 1.
  std::vector<double> flop_cdf_;
  // MC10
  const Blueprint* bp_ = nullptr;
  const Bucketing* buckets_ = nullptr;
  uint32_t n_pre_ = 0;  // preflop nodes (the rules tree's size)
  std::vector<PostTerm> post_terms_;
  std::vector<Terminal> post_terms_n_;  // MC14
  std::vector<float> prune_;          // per postflop node: C_I
  std::vector<uint8_t> post_street_;  // per postflop node: street slot
  std::array<double, kMaxSeats> antes_{};  // dead money per seat (antes)
  double post_cap_ = 0;               // rake cap of a heads-up pot that saw the flop
};

}  // namespace gs::mccfr::nlhe
