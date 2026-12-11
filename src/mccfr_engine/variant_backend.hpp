// nlhe_mccfr on Omaha preflop-rooted spots (PL8 second slice; docs/design/pl8.md §10): the session::SolveBackend
// over the variant game (variant_game.hpp) and its engine (variant_engine.hpp). PreflopBackend::route sends an
// Omaha spot here (as it sends MC14's three-way postflop spots to the flop backend); the registry opens
// "plo4_preflop" / "plo5_preflop" / "plo6_preflop" gs.sol/2 files here. Hold'em spots, pot-limit ones included,
// stay on the hold'em backend (preflop_backend.hpp).
//
// What it serves (pl8.md §10.2): build (full or weighted PLO ranges, rake, antes, pot-limit and no-limit trees;
// blueprints over a synthetic K-card placeholder or a full-size gs.abs/1 Omaha table through the PL9 adapter),
// iterate, measure (avg_pos_regret_mbb, samples, pruned_pct, sampled ev_seat<s>), the root EVs by sampling,
// queries on the preflop tree with range-level views (seat_combos, action_freq, action_combos, line_freq: the class
// rows weighted by each seat's class weights; no per-hand arrays, plo.md §6.2), gs.sol/2 saves (Full, Standard,
// Preflop-only; a blueprint saves Preflop-only), checkpoints, opened files and continuing Full saves. Not served
// (kUnsupported through the interface's defaults and the capabilities): node locks, LBR, head-to-head, the MC11
// projection, the postflop of a PLO blueprint (pl8.md §10.6).
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "gpusolver/api/types.hpp"
#include "session/solve_backend.hpp"

namespace gs::mccfr_engine {

// True when `spot_json` is a preflop-rooted spot whose game.variant is an Omaha one (plo4, plo5, plo6), whatever
// else is wrong with it (the build reports that).
bool is_omaha_preflop_spot(const std::string& spot_json);
// "synthetic:merged:K:F,T,R" or "synthetic:iso:K:F,T,R" (kcard_buckets.hpp): K and the counts; false otherwise.
bool parse_kcard_synthetic(const std::string& fingerprint, int& k, std::array<uint32_t, 3>& buckets);
std::unique_ptr<session::SolveBackend> make_variant_backend();
// A gs.sol/2 file of game plo*_preflop, opened for browsing (and Save As). Never throws: nullptr with `out`.
std::unique_ptr<session::SolveBackend> open_variant_solution(const std::string& path, api::Status& out);

// Tests and later packages (PL6's query_hands `iso` key): the class rows at a preflop decision of a variant backend,
// classes x k (class-major), and the actor's class weights at the node (initial class weight x own strategy along
// the line). Empty with `out` set for another backend or a path that is not a preflop decision.
struct ClassRows {
  int actor = -1;
  uint32_t classes = 0;
  int actions = 0;
  std::vector<double> rows;    // classes x actions
  std::vector<double> weight;  // classes
};
ClassRows variant_class_rows(session::SolveBackend& b, const std::string& path, api::Status& out);

}  // namespace gs::mccfr_engine
