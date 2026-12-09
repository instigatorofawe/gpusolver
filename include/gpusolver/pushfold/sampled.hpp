// Sampled NashConv for N seats (MC5; docs/design/mc5.md §3, preflop_scope.md §6 V6): the true game (one deck,
// every hand dealt, folded hands dead), any seat count 2-10, any compiled preflop tree whose terminals are
// folds and all-in showdowns, any class-level profile (pushfold.hpp layout). MC8: flop roots too, as leaves of
// the spot's leaf model (equity: a showdown on the dealt board; eqr: SampledOptions::leaf; rake-free, as
// everywhere here), so M2's "6-max gain_s" is measured on EQR-leaf trees. For 2 and 3 seats
// evaluate_exact() is exact; this estimator exists for 4+ seats, and runs on 2 and 3 seats as its own check.
//
// Two independent phases over uniformly dealt hands and boards:
//
//  A. select: per seat s, terminal t and class c, the sum over deals of [class of s = c] x (product of the
//     other seats' reach to t) x s's utility at t. A best-response pass over the tree on these sums picks a
//     pure response per (decision of s, class). The plug-in gain (best response value minus profile value on
//     the same deals) is biased upward: a maximum over noisy estimates.
//  B. evaluate: on fresh deals, the per-deal value of the profile for each seat and of the phase-A response
//     against the others' profile. Their difference is an unbiased estimate of what that response gains, a
//     lower bound in expectation on the seat's true best-response gain (the true best response gains at
//     least as much); mean and standard error over independent deals.
//
// With enough phase-A deals the response is the best response and the two estimates meet.
//
// Phase B also estimates every action's counterfactual value per (infoset, class), with the seat continuing
// by the profile (the exact evaluator's action_value_bb), with standard errors: tools compare them with an
// exact reference cell by cell (a chi-square test; it tells the true game from the independent-classes
// model, mc5.md §12). From the same cells it bounds each seat's best-response gain from above: when the
// seat acts at most once on every path (push/fold trees), gain_s = sum over classes c of P(c) x sum over the
// seat's decisions d of max_a E[q(d, a) - q(d, profile) | c], and replacing each conditional mean by mean +
// z x SE, with z Bonferroni-corrected over all cells of all seats, gives a joint (1 - ucb_alpha) upper
// confidence bound. It is conservative and loose (each of the 169 classes and every decision adds its own
// z x SE); it is NaN for a seat that acts twice on some path.
//
// Reproducible: every deal is a function of (seed, phase, deal index), phase-A and per-cell sums are
// fixed-point integers and the per-seat phase-B sums are reduced in deal-chunk order, so results are bitwise
// identical for any thread count.
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "gpusolver/pushfold/pushfold.hpp"

namespace gs::pushfold {

struct SampledOptions {
  uint64_t seed = 1;
  int64_t select_deals = int64_t(1) << 20;    // phase A
  int64_t evaluate_deals = int64_t(1) << 20;  // phase B
  int64_t chunk = 4096;                       // deals per work item (and per phase-B partial sum)
  double ucb_alpha = 0.05;                    // the gain upper bounds hold jointly with probability 1 - alpha
  ThreadPool* pool = nullptr;                 // null: one thread
  LeafEquities leaf;                          // MC8: required when the tree has EQR leaves
};

struct SampledSeat {
  double value_bb = 0, value_se_bb = 0;  // phase B: expected utility of the profile, bb per hand
  double gain_bb = 0, gain_se_bb = 0;    // phase B: gain of the phase-A response (lower estimate)
  double gain_plugin_bb = 0;             // phase A: plug-in gain (biased upward)
  double gain_ucb_bb = 0;                // phase B: upper confidence bound on the best-response gain (NaN
                                         // if the seat acts twice on some path)
};

struct SampledResult {
  std::vector<SampledSeat> seats;
  double nash_conv_bb = 0, nash_conv_se_bb = 0;  // sum of the phase-B gains and its standard error
  double nash_conv_plugin_bb = 0;                // sum of the plug-in gains
  double nash_conv_ucb_bb = 0;                   // sum of the gain bounds (NaN if one is)
  double ucb_z = 0;                              // the Bonferroni-corrected z of the bounds
  // Phase B, profile layout: each action's counterfactual value per dealt hand of the class (bb; the seat
  // continues with the profile below the action) and its standard error. Zero where never reached.
  std::vector<double> action_value_bb, action_value_se_bb;
  int64_t select_deals = 0, evaluate_deals = 0;
  double seconds = 0;
  // The phase-A response, profile layout (a pure strategy: 1 for the chosen action), defined at every
  // decision (each seat's own decisions).
  std::vector<double> response;
};

// Throws std::invalid_argument for a profile of the wrong size, or EQR leaves without SampledOptions::leaf.
// Uniform full ranges only (the spot's ranges are not read: push/fold references deal every hand).
SampledResult evaluate_sampled(const rules::PreflopTree& tree, std::span<const double> profile,
                               const SampledOptions& opt = {});

}  // namespace gs::pushfold
