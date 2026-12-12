// Test support for the rule compiler (MC3): the golden-case spots, the interpreter's JSON shapes (counts,
// path vectors) and the random spots and tree properties of the fuzz. Compiled into gpusolver_tests and the
// mccfr_rules tool only, never into the library (it uses nlohmann in its interface).
#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "gpusolver/mccfr/preflop_tree.hpp"

namespace gs::mccfr::rules::testing {

using nlohmann::json;

// rules_tree.py case_spot: the gs.spot/2 document of a golden case of tests/fixtures/mccfr/tree_counts.json.
json case_spot(const json& golden, const json& c);
// rules_tree.py counts_json.
json counts_json(const TreeCounts& c);
// rules_tree.py path_vectors (gs.pathvectors/2 without the spot): every node in node-id order; with tree.edits
// (MC21a) every node also carries its edit selector.
json path_vectors(const PreflopTree& t, const std::string& name);
json diagnostics_json(const Diagnostics& d);
// MC21a, rules_tree.py walk's statuses and edit_diagnostics: per edit [status, decisions, changed, stale step],
// and the sorted [severity, pointer] of the compiler's /tree/edits diagnostics (the parser's `when` warnings left out).
json edit_statuses_json(const CompileResult& r);
json edit_diagnostics_json(const CompileResult& r);
// The keys of `expect` that differ from `got` ("key: expected X, got Y").
std::vector<std::string> compare_expect(const json& expect, const json& got);

struct FuzzOptions {
  int max_seats = 6;          // 2 .. max_seats
  int max_cap = 3;            // max_postflop_players 2 .. max_cap (2 in half the spots)
  double open_limps_p = 0.3;  // probability of open_limps: true
  double pot_limit_pct = 0;   // PL3r: percent of spots with game.limit "pl" (half spell "allin" as "max")
  double capped_rules_pct = 0;  // MC20a: percent of spots with tree.capped_raises "rules" (the rest: half
                                // "allin", half absent); 0 = never drawn (the spots of before MC20a)
  double edits_pct = 0;  // MC21a: percent of spots with 1-12 random tree.edits drawn from the base tree (node
                         // edits, patterns, anchored patterns, stale selectors); 0 = never drawn
};
// A deterministic random preflop-rooted spot (index-th of the stream `seed`), the shape of rules_tree.py
// random_spot with more seats, caps, predicates and chip units (1, 10, 25): stacks 0.1-200bb, sb up to bb,
// antes that can put seats all-in, random rule lists in which every rule allows fold and check (so an empty
// decision is a semantics bug) and a final catch-all. Portable: the same spots on every platform.
json random_spot(uint64_t seed, uint64_t index, const FuzzOptions& o);

// The guarantees of spot_v2.md §5.3-5.5 on a compiled tree, checked node by node: chips never negative, fold
// terminals with one live seat, showdowns with at most one live seat with chips, flop roots with at most
// max_postflop_players live seats that have all matched, legal action menus in canonical order (fold only
// facing a bet, check only when not, raises strictly between the bet and the effective all-in), without
// open_limps no limp but the SB completing when folded to and no limped flop beyond the blinds, and every
// node's path walking back to it; under pot-limit no raise above the maximum and no all-in above it (PL3r);
// with capped_raises "allin" no sized raise by a capped seat (rule 1; MC20a) unless an edit gave it one (MC21a,
// needs the tree's provenance), with either value no flop root above the cap. MC21a: no raise or all-in by a seat
// for which betting is not reopened, capped calls only as rules 5-6 allow, at most 8 sized raises (9 under
// pot-limit: the maximum), and with tree.edits every node's selector walks back to it.
// Empty if all hold, else the first violation.
std::string check_properties(const PreflopTree& t);

}  // namespace gs::mccfr::rules::testing
