// Local best response against blueprints of any seat count (MC12b; docs/design/mc12b.md §3), MC12a's LBR
// (lbr.hpp, heads-up) generalized to 3-10 seats: preflop multiway, MC14's three-way postflop, 6-max blueprints with
// heads-up postflop. The responder plays one seat, the blueprint every other seat, on the whole public tree.
//
// At each of its decisions the responder keeps one belief per opponent (initial weight x the blueprint's probability
// of every action that opponent was seen to take, the responder's cards and the board removed) and values each
// action by sampling: `samples` tuples of opponent hands from the beliefs (card conflicts redrawn), each with `boards`
// completions of the board; per tuple, after the action every opponent who faces a bet folds with its own row's fold
// probability for its sampled hand (common random numbers across the actions) and otherwise checks or calls, the
// responder checks or calls from its next decision on, and the tuple pays the game's own utility. It plays the best
// action. Folds are correlated with the sampled hands, so the called branch is valued against the hands that
// continue (MC12a's calling_range). Preflop: the same rule (LbrPreflop::kLbr) or check / call (kCall).
//
// Evaluation: every deal is played once per responder seat and once in self-play (the blueprint in every seat), with
// the same cards. gain[k] = value[k] - self[k] (paired per deal) is a lower bound on seat k's best-response gain up
// to its error, rake or not; gain_sum, their sum over the responder seats (all seats: a lower bound on NashConv).
// Determinism, chunks, blocks and the time cap as MC12a.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/lbr.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"

namespace gs::mccfr::nlhe {

// The cap on MwLbrOptions::samples x boards: 65536 deals of about 190 bytes, about 12 MB per worker.
inline constexpr int64_t kMwLbrMaxTupleBoards = 65536;

struct MwLbrOptions {
  int64_t deals = 100000;  // deals sampled; each is played once per responder seat and once in self-play
  uint64_t seed = 1;
  double max_seconds = 0;  // 0: no cap (deterministic)
  LbrPreflop preflop = LbrPreflop::kLbr;
  int samples = 256;       // opponent-hand tuples per responder decision (>= 1)
  int boards = 16;         // completions of the board per tuple (1-4096): the showdowns' noise in the values
  // samples x boards is at most kMwLbrMaxTupleBoards (each worker keeps that many deals, about 190 bytes each).
  std::vector<int> seats;  // responder seats; empty = every seat
};

struct MwLbrResult {
  int seats = 0;
  std::vector<int> responder_seats;
  // Per responder seat (chips per hand): the responder's winnings, the blueprint's own winnings in that seat on the
  // same deals, and the gain (value - self, paired per deal), with standard errors.
  std::vector<double> value, se, self, self_se, gain, gain_se;
  double lbr = 0, lbr_se = 0;            // mean of value over the responder seats (per deal)
  double gain_sum = 0, gain_sum_se = 0;  // sum of gain over the responder seats (per deal)
  int64_t deals = 0;
  double seconds = 0;
  bool timed_out = false;
  double bb = 0;
  bool raked = false;
  // The responder's decisions by street (preflop, flop, turn, river): folds, checks or calls, bets or raises.
  std::array<std::array<int64_t, 3>, 4> actions{};
  int64_t tuples_dropped = 0;  // sampled tuples given up after repeated card conflicts (diagnostic; normally 0)
};

// Throws std::invalid_argument: fewer than 2 seats, a profile of the wrong size, a blueprint without its postflop
// policy (or its buckets), bad responder seats, deals < 1, samples < 1, boards outside 1-4096, samples x boards
// above kMwLbrMaxTupleBoards.
MwLbrResult multiway_local_best_response(const PreflopGame& game, const Policy& policy, const MwLbrOptions& options,
                                         ThreadPool* pool);

// One decision of the responder, for checking its rule against an exact best response (tests, diagnostics): seat
// `seat` holds deal.hole[seat] and the board cards dealt by the end of `line` (the child index taken at each
// decision node from the public root; chance nodes are passed through) are deal.board's; the other seats' actions on the line update its beliefs exactly as in
// multiway_local_best_response, and its sampling draws from the stream (seed, `stream`). The other seats' hole
// cards are not read. Returns the child index it plays at the node the line ends at, which must be its decision
// (preflop with LbrPreflop::kCall: the passive child). Throws std::invalid_argument as above, and for a line that
// is not a path to a decision of `seat`.
int multiway_lbr_action(const PreflopGame& game, const Policy& policy, const MwLbrOptions& options, int seat,
                        const Deal& deal, const std::vector<int>& line, uint64_t stream);

}  // namespace gs::mccfr::nlhe
