// MC14 (docs/design/mc14.md §6.3, gui_contracts.md §4.15): standalone three-way postflop spots behind gs::api, solved
// by nlhe_mccfr. A gs.spot/2 that starts on the flop, turn or river with three seats (spot::check_multiway) is
// built into an nlhe::FlopGame over the options' card abstraction (required: abstraction.fingerprint) and trained
// by MC4's ES-MCCFR trainer; the job measures each seat's best-response gain on a fixed sample of deals (sampled,
// upward biased: mc14.md §7), browses the N-seat tree (paths as heads-up postflop spots: "-", "X/B450/F/C/D7h",
// optional "SEAT:" prefixes), and saves / opens gs.sol/2 files of game "nlhe_postflop3" (Full: resumable;
// Standard).
//
// Node views (gui_contracts.md §4.15, MC14): seats = the spot's three seats; live_seats = the seats that have not
// folded (3, or 2 after a fold); flags.abstracted, flags.pot_players 3, flags.runouts false; strategy per combo
// (its bucket's row) and `bucket`; reach / present per seat; values (kValues, kActionValues) sampled per seat and
// combo (values_estimated) with standard errors; seat_combos, seat_ev, action_freq / action_combos /
// action_ev_avg. Left empty, as at a blueprint's three-way nodes: matchups, equity, eqr, seat_equity, seat_eqr,
// action_freq_real (defined against one opponent). Chance nodes (turn, river) serve ChanceView; runout reports
// refuse (pot_players 3).
//
// gs.sol/2 "nlhe_postflop3" (gsol_format.md §8.7): header schema, game, seats 3, solution_id, save_mode (full |
// standard), spot (normalized), spot_key, provenance, abstraction {id, fingerprint, file_hint}, layout {buckets
// {flop, turn, river}, quant "f32"}, tree {fingerprint, nodes, section "tree/mw"}, state (Full). Sections:
//   tree/mw                   raw, required: per node of the N-seat tree (id order) 28 bytes: u32 parent (0xFFFFFFFF
//                             at the root), u8 kind (ActionTree codes), u8 street (1 flop .. 3 river), u8 player
//                             (decision: actor; fold: the player who folded; else 0), u8 incoming action kind,
//                             u8 children, u8 flags (bit 0 runout), u16 folded mask, i32 amount, i32 commit x 3
//   strategy/<street>/buckets chunked (kind 5, f32), required: one record per decision of the street (id order),
//                             B x (k - 1) f32, bucket-major (the last action is the remainder)
//   summary/root              json, required: {"ev": [3, chips relative to the root], "iteration", "metrics"}
//   state/regrets, state/averages  Full only: as nlhe_blueprint (every decision node, B x k, store order)
#pragma once

#include <memory>
#include <string>

#include "gpusolver/api/types.hpp"
#include "session/solve_backend.hpp"

namespace gs::mccfr_engine {

inline constexpr const char* kGameNlhePostflop3 = "nlhe_postflop3";

// A gs.spot/2 (or gs.spotdoc/2) that starts on the flop, turn or river with three seats: nlhe_mccfr's
// standalone three-way spot (it may still have errors: the backend's build reports them).
bool is_three_way_postflop_spot(const std::string& spot_json);
// The backend that builds and solves one.
std::unique_ptr<session::SolveBackend> make_flop3_backend();
// A gs.sol/2 file of game nlhe_postflop3, opened for browsing (and Save As; a Full file continues through
// Job::build_from_file). Never throws: nullptr with `out` kIo / kFormat / kUnsupported (abstraction missing) /
// kOutOfMemory. `abstraction_file`: the gs.abs/1 file, tried before the header's file_hint.
std::unique_ptr<session::SolveBackend> open_flop3_solution(const std::string& path, api::Status& out,
                                                           const std::string& abstraction_file = {});

}  // namespace gs::mccfr_engine
