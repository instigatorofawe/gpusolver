// Optional gs.sol/1 sections (E7b; gsol_format.md §4.6): node and turn summaries, values, and the Full-save
// state. Every optional summary is recomputable from the required sections (§1), so a v0.1 file gains them by
// being opened and saved again.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "gpusolver/arena.hpp"
#include "gpusolver/node_values.hpp"
#include "gpusolver/solver.hpp"
#include "gsol/gsol.hpp"
#include "session/solve_backend.hpp"

namespace gs::solfile {

inline constexpr size_t kSummaryMaxNodes = 64;    // summary/nodes: decision nodes of the spot's first street
inline constexpr size_t kSummaryMaxChance = 32;   // summary/turns: flop -> turn chance nodes (x every turn card)

// summary/nodes: {"iteration":n,"nodes":[record...]} for the first kSummaryMaxNodes decision nodes of the
// initial street in node-id order (the lines before any card is dealt). A record is the index's `nodes` row
// (schemas/gs.store.v1.json $defs/node without `source`): path, street, kind, actor, pot, actions,
// action_freq, action_ev, seat_ev, seat_equity, seat_eqr, from `b.node()` with values, action values and
// equity (stale values allowed: a save follows a value pass).
std::string summary_nodes_json(session::SolveBackend& b, const Solver& s, uint32_t iteration);
// summary/turns (flop spots only; "" otherwise): the same records for the first turn decision below every turn
// card of the first kSummaryMaxChance flop -> turn chance nodes (all-in runouts excluded), paths
// "<line>/D<card>" in display suits, cards in card-index order.
std::string summary_turns_json(session::SolveBackend& b, const Solver& s, uint32_t iteration);
// values/<street> (flop, turn): per decision node instance (record order of strategy/<street>) and seat 0, 1:
// f32 scale, num_hands(seat) x i16 EV (EV = q x scale; kNoValueI16 where matchups is 0), num_hands(seat) x u16
// equity (q / 65535). From the evaluator's last value pass; "" when it has none or the street has no decisions.
std::string values_section(const Solver& s, ValueEvaluator& values, Street street);
// summary/categories (after E6): the hook. Returns "" until E6's classify_board exists; then per-category
// frequency and share at the summary nodes (gui.md §3.8).
std::string summary_categories_json(session::SolveBackend& b, const Solver& s, uint32_t iteration);

// Every optional summary and values section of a save, in file order (summary/nodes, summary/turns,
// summary/categories, values/flop, values/turn); `values` may be null (no values sections).
std::vector<OptionalSection> optional_sections(session::SolveBackend& b, const Solver& s, ValueEvaluator* values,
                                               uint32_t iteration);
// state/<street> sections of a Full save from the solver's arena (CpuSolver::arena(), HybridSolver::arena()).
std::vector<OptionalSection> state_sections(const Solver& s, const Arena& arena);

}  // namespace gs::solfile
