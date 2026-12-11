// AIVAT head-to-head evaluation of two policies of one NLHE game (MC12b; docs/design/mc12b.md §2, preflop_scope.md
// §6 V8).
//
// Burch, Schmid, Moravčík, Morrill & Bowling 2018, "AIVAT: A New Variance Reduction Technique for Agent Evaluation
// in Imperfect Information Games" (AAAI). Side A plays one seat, side B every other seat, rotated over the hero
// seats with the same cards; both sides' actions are sampled from their rows. The plain estimate of A's value is its
// winnings; AIVAT subtracts, at every step of the hand, a term f(h, x) - E_x[f(h, x)] with mean 0 given the history:
//  * decisions (both policies are known, so every decision is corrected): f(h, a) = the one-step look-ahead v1 of
//    h·a (the next actor's own row for its actual hand, then everyone checks or calls to the end);
//  * board cards and the runout at a terminal before the river: f = the check-down value v0 with every hand known,
//    averaged over the board's completions (enumerated postflop; preflop over `preflop_boards` boards drawn per deal
//    from a stream of their own, which keeps the flop's term zero-mean).
// So the AIVAT estimate is unbiased for any value function, and the report checks it: plain - AIVAT has mean 0
// (`diff`, `diff_se`) and the variance falls by `variance_factor`.
//
// The two sides' games must be the same game (the same public tree, the same chips at every node, rake and ranges);
// their card abstractions may differ. Payoffs are side A's game's. Determinism as MC12a's LBR: deal i uses streams
// keyed by (seed, i), per-deal values are reduced in deal order, so without a time cap the result is the same bits
// for any thread count.
#pragma once

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"

namespace gs::mccfr::nlhe {

struct H2hSide {
  const PreflopGame* game = nullptr;
  Policy policy;
};

// The cap on H2hOptions::preflop_boards (each worker keeps that many boards with every seat's rank).
inline constexpr int kH2hMaxPreflopBoards = 4096;

// head_to_head's refusal of two games that are not the same game (a kind of std::invalid_argument): the API
// reports it as unsupported rather than as a bad argument.
struct DifferentGame : std::invalid_argument {
  using std::invalid_argument::invalid_argument;
};

struct H2hOptions {
  int64_t deals = 100000;  // deals sampled; each is played once per hero seat
  uint64_t seed = 1;
  double max_seconds = 0;  // 0: no cap (deterministic)
  int preflop_boards = 64;  // boards per deal for the preflop check-down values (1 to kH2hMaxPreflopBoards)
  std::vector<int> hero_seats;  // the seats side A plays in turn; empty = every seat
};

struct H2hResult {
  int seats = 0;
  std::vector<int> hero_seats;
  // Per hero seat (chips per hand): side A's winnings, AIVAT and plain, with standard errors, and their variance
  // ratio.
  std::vector<double> value, se, plain, plain_se, variance_factor_seat;
  // Over the hero seats (each deal's mean over its rotations, then over deals).
  double mean = 0, mean_se = 0, plain_mean = 0, plain_mean_se = 0;
  double diff = 0, diff_se = 0;   // plain - AIVAT per deal: 0 in expectation (the unbiasedness check)
  double variance_factor = 0;     // var(plain) / var(AIVAT) per deal
  int64_t deals = 0;
  double seconds = 0;
  bool timed_out = false;
  double bb = 0;
  bool raked = false;
};

// Throws DifferentGame for games that differ (the first difference named); std::invalid_argument for a profile of
// the wrong size, a blueprint without its postflop policy, a restricted flop set, bad hero seats, deals < 1,
// preflop_boards outside 1 to kH2hMaxPreflopBoards.
H2hResult head_to_head(const H2hSide& a, const H2hSide& b, const H2hOptions& options, ThreadPool* pool);

// A copy of a postflop policy's rows (every decision node and bucket, f32), independent of its source (a live
// trainer's averages move on): for comparing a blueprint with an earlier point of its own training.
std::unique_ptr<PostflopPolicy> copy_postflop_policy(const PreflopGame& g, const PostflopPolicy& src);

}  // namespace gs::mccfr::nlhe
