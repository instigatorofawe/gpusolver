// Richer best-responder trees and action translation (MC11 T2, MC12a LBR; docs/design/mc11.md §3, mc12a.md §2).
//
// A blueprint's heads-up postflop template gives each seat a few bet sizes. A best responder with more sizes plays
// in a richer tree, the same projected spot with extra bet sizes for that seat (richer_spot), and the blueprint's
// seat answers through action translation (map_rich): the responder's off-template bets map to a template action
// by pseudo-harmonic mapping (Ganzfried & Sandholm 2013), rounded to the likelier size; the blueprint's own actions
// map to the nearest rich action of the same kind. Moved here from src/api/flop_eval.cpp so that the MCCFR engine's
// LBR (src/mccfr_engine/lbr.cpp) and MC11's T2 share one translation.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"

namespace gs::spot {

// A spot whose `tree` is a sizes tree (a heads-up gs.spot/2) with `extra_bets` (pot percentages, comma separated)
// added to every bet size list of seat `player`: its per-street `bet` entries, OOP's donk sizes (tree.sizes.donk)
// and the `bet` of tree.edits' replace_sizes (an edit for both seats is split into one per seat, or, with scope
// "node", goes to the seat acting there). Lists left as they are go to `not_extended` as JSON pointers: a donk
// street set to "none" (no donk bet to add to) and tree.one_size_after_raise.bet (shared by both seats). Raise
// sizes are never extended. Throws std::invalid_argument when the tree is not a sizes tree or a size is not a pot
// percentage.
std::string richer_spot(const std::string& spot_json, int player, const std::string& extra_bets,
                        std::vector<std::string>* not_extended = nullptr);

// Pseudo-harmonic action translation (Ganzfried & Sandholm 2013): the probability of mapping a bet of relative
// size x (fraction of the pot) to the smaller size a rather than to b, for a <= x <= b.
double pseudo_harmonic_low(double a, double b, double x);

// The map from a richer tree (extra bet sizes for the best responder `br`) to the blueprint's template.
struct RichMap {
  std::vector<int32_t> to_tmpl;                      // per rich node: template node, -1 = unmapped
  std::vector<std::array<int8_t, kMaxActions>> own;  // blueprint seat's decisions: template action -> rich action
  int64_t unmapped_decisions = 0;                    // blueprint seat's rich decisions without a template node
};
// Both trees from the same projected spot (the rich one through richer_spot for seat `br`).
RichMap map_rich(const ActionTree& rich, const ActionTree& tmpl, int br);

}  // namespace gs::spot
