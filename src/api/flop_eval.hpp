// MC11: the T1-T3 checks of preflop_scope.md §5.6 / §6 on one heads-up flop root of a blueprint (not part of C1;
// Solution::evaluate_flop is its entry point, docs/design/mc11.md §3).
//
// Given the projection of the root (Solution::project) and the blueprint's abstract postflop strategy there
// (SolveBackend::abstract_policy), on the caller's thread:
//  * exact: the projected spot solved by the CPU engine to the query's target (DCFR, the engine's defaults);
//  * T1: the abstract strategy lifted to every hand on every node instance (its bucket's row on that instance's
//    board) and measured in the same game: exploitability, each seat's gain from deviating, the game values
//    against the exact ones, and the reach-weighted L1 distance between the two strategies per street;
//  * T2: a richer best responder: the projected tree with extra bet sizes for one seat, the blueprint's seat
//    playing its strategy through action translation (pseudo-harmonic mapping, rounded to the likelier size);
//  * T3: per hand class, each seat's root EV under the blueprint's strategy against the exact EV.
#pragma once

#include <string>
#include <vector>

#include "gpusolver/api/types.hpp"
#include "session/solve_backend.hpp"

namespace gs::mccfr::nlhe {
struct SampledEval3Result;
}

namespace gs::api::detail {

// Throws std::invalid_argument (a projection the engine refuses, a template that is not the projected tree),
// std::bad_alloc; everything is reported in the result's report otherwise.
FlopEval evaluate_flop(const Projection& projection, const session::AbstractRootPolicy& policy,
                       const FlopEvalQuery& q);

// Exact + sampled 3-way blueprint flop evaluation (dispatched by evaluate_flop when policy.players == 3).
// `precomputed_sampled` avoids re-running the companion sampled pass when a caller already computed it;
// `available_memory_override` (if non-zero) overrides host available RAM for testing c16 / OOM paths.
FlopEval evaluate_flop_mw3(const Projection& projection, const session::AbstractRootPolicy& policy,
                           const FlopEvalQuery& q,
                           const mccfr::nlhe::SampledEval3Result* precomputed_sampled = nullptr,
                           uint64_t available_memory_override = 0);

// T2's sizes tree: `spot_json`'s (a heads-up gs.spot/2 with a "sizes" tree) with `extra_bets` (pot percentages,
// comma separated) added to every bet size list of seat `player`: its per-street `bet` entries, OOP's donk sizes
// (tree.sizes.donk) and the `bet` of tree.edits' replace_sizes (an edit for both seats is split into one per seat,
// or, with scope "node", goes to the seat acting there). Lists left as they are go to `not_extended` as JSON
// pointers: a donk street set to "none" (no donk bet to add to) and tree.one_size_after_raise.bet (shared by both
// seats). Throws std::invalid_argument when the tree is not a sizes tree. Exposed for tests.
std::string richer_spot(const std::string& spot_json, int player, const std::string& extra_bets,
                        std::vector<std::string>* not_extended = nullptr);

// Pseudo-harmonic action translation (Ganzfried & Sandholm 2013): the probability of mapping a bet of relative
// size x (fraction of the pot) to the smaller size a rather than to b, for a <= x <= b. Exposed for tests.
double pseudo_harmonic_low(double a, double b, double x);

}  // namespace gs::api::detail
