// Local best response (LBR) against a heads-up blueprint (MC12a; docs/design/mc12a.md, preflop_scope.md §6 V7).
//
// Lisý & Bowling 2017, "Equilibrium Approximation Quality of Current No-Limit Poker Bots" (AAAI-17 Workshop on
// Computer Poker and Imperfect Information Games). The responder plays every hand against the blueprint, which
// plays its own strategy (preflop: its class row; postflop: the row of its card bucket on the actual board). At
// each of its decisions the responder:
//  * keeps its belief over the blueprint's hands: each combo's initial weight x the blueprint's probability of every
//    action it was seen to take, with the responder's own cards and the board removed (true card removal);
//  * assumes that from the next action on both players check or call to the end of the hand (the paper's rollout);
//  * values each action a: folding 0 (as chips: what the responder already put in is lost); a check or call, its
//    showdown equity against the belief, over every runout of the board's remaining cards (exact, not sampled);
//    a bet or raise, the blueprint's fold probability under the belief (its own fold row at the child, per combo)
//    times the pot it takes, plus the rest times the showdown at the bet's size. The equity is the one against the
//    whole belief (the paper's) or, with LbrEquity::kCallingRange, against the hands that do not fold;
//  * plays the best action (ties: the first in tree order).
// Its action set is the blueprint's sizes plus, optionally, extra bet sizes (pot percentages, LbrOptions::
// extra_bets): then it plays in the richer heads-up tree of MC11's T2 (spot::richer_spot) and the blueprint
// answers an off-template bet through the same pseudo-harmonic translation (spot::map_rich, rounded to the
// likelier size); where the richer tree has a blueprint decision the template has not (LbrResult::unmapped), the
// blueprint checks or calls, as the template would play the hand out. Preflop it checks or calls (LbrPreflop::kCall, the paper's default) or plays the same local rule
// with preflop all-in equities from the heads-up class table (LbrPreflop::kLbr).
//
// Evaluation: deals are sampled from the game's deal (or, in a subgame, from the two seats' reach at a flop root
// on a fixed flop) and each deal is played twice, the responder in either seat with the cards that seat was
// dealt (a duplicate pair: the two runs share the cards, so the card luck largely cancels). The blueprint's
// actions are sampled from its rows; payoffs are the game's own (gs::settle_pots' rules, rake included). The mean
// over deals is an unbiased estimate of the LBR policy's value, so (no rake) (v0 + v1) / 2 is a lower bound on the
// blueprint's exploitability in the game it plays, up to its standard error. Unlike MC8's plug-in gains, nothing
// is chosen from the evaluation's own samples: the policy depends only on the responder's information.
//
// Determinism: deal i uses counter-based streams keyed by (seed, i); the per-deal values are reduced in deal
// order, so without a time cap the result is the same bits for any thread count.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"

namespace gs::mccfr::nlhe {

enum class LbrPreflop : uint8_t {
  kCall,  // check or call every preflop decision (the paper's default)
  kLbr,   // the local rule preflop too, with all-in equities from the heads-up class table
};
enum class LbrEquity : uint8_t {
  kRange,         // a bet's called branch at the equity against the whole belief (the paper's Algorithm 1)
  kCallingRange,  // ... against the part of the belief that does not fold
};

struct LbrOptions {
  int64_t deals = 100000;  // deals sampled; each is played twice (the responder in seat 0, then in seat 1)
  uint64_t seed = 1;
  double max_seconds = 0;  // 0: no cap (deterministic); else stops at a chunk boundary (fewer deals)
  // Extra bet sizes for the responder, pot percentages ("25,150"), on top of the blueprint's on every postflop
  // street (raise sizes are the blueprint's). "": the blueprint's tree.
  std::string extra_bets;
  LbrPreflop preflop = LbrPreflop::kCall;
  LbrEquity equity = LbrEquity::kRange;
  // LbrPreflop::kLbr: the heads-up class table (deal counts and all-in equities of class pairs). Not owned. Not
  // needed in a subgame (root >= 0), which never uses the preflop rule.
  const equity::HuClassTable* preflop_table = nullptr;
  // A subgame: the preflop node id of a flop root with postflop and its flop (three distinct cards). Deals are the
  // two seats' hands drawn from their reach at the root (initial weight x their own preflop actions on the line,
  // true card removal), the turn and river uniform from the rest. -1: the whole game.
  int32_t root = -1;
  std::array<Card, 3> flop{};
};

struct LbrResult {
  // The responder's value as seat 0 and as seat 1 (chips per hand; the whole game: its net winnings; a subgame:
  // relative to half the root's pot, the exact engine's convention) and their standard errors.
  std::array<double, 2> value{}, se{};
  // (value[0] + value[1]) / 2 and its standard error over the duplicate pairs: the lower bound on the
  // exploitability (no rake: NashConv / 2 >= lbr).
  double lbr = 0, lbr_se = 0;
  int64_t deals = 0;  // deals played (each twice)
  double seconds = 0;
  bool timed_out = false;
  double bb = 0;  // chips per big blind (the spot's), for mbb
  // The responder's decisions by street (preflop, flop, turn, river): folds, checks or calls, bets or raises.
  std::array<std::array<int64_t, 3>, 4> actions{};
  // Blueprint decisions in the richer tree with no template node (0 without extra sizes). There the template has
  // no decision left (typically: its all-in was called where the richer tree's bet leaves chips behind, so the
  // template goes to showdown), and the blueprint plays the template's own continuation, passively: check, else
  // call (never a fold, never a bet). unmapped_actions counts what it played there (folds, checks or calls, bets or
  // raises: by construction only the middle one).
  int64_t unmapped = 0;
  std::array<int64_t, 3> unmapped_actions{};
  // Runs (of 2 x deals) that reached at least one unmapped decision, and their share of `lbr` (chips per hand:
  // lbr - unmapped_value is what the runs that stayed on mapped lines contribute).
  int64_t unmapped_runs = 0;
  double unmapped_value = 0;
  std::array<int64_t, 2> rich_nodes{};  // largest richer tree per responder position (OOP, IP); 0 without extras
  // Options that were not (fully) used: extra sizes without a postflop blueprint, size lists the richer tree
  // leaves as they are (spot::richer_spot's not_extended).
  std::vector<std::string> warnings;
};

// Throws std::invalid_argument: not two seats, a profile of the wrong size, a blueprint without its postflop
// policy, kLbr without the class table, a bad subgame root or flop, bad extra sizes.
LbrResult local_best_response(const PreflopGame& game, const Policy& policy, const LbrOptions& options,
                              ThreadPool* pool);

// The postflop payoff of `seat` at terminal `node` (kFold or kShowdown) of a heads-up tree played at blueprint root
// `root` (its template or a richer tree from the same spot: same pot, stacks and seats), on deal d (five board
// cards; the ranks are read for a showdown only): what PreflopGame::utility pays at the template's terminals,
// computed from the node's commitments (exposed for tests).
double post_terminal_utility(const PreflopGame& game, int root, const ActionTree& tree, uint32_t node, int seat,
                             const Deal& d);

}  // namespace gs::mccfr::nlhe
