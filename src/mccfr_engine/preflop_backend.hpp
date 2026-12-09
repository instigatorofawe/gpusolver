// The preflop engines behind gs::api (MC6; docs/design/mc6.md §3, mccfr.md §1, §6-8): session::SolveBackend
// implementations of
//
//  * nlhe_mccfr      ES-MCCFR (MC4's trainer) on the NLHE preflop game (nlhe_game.hpp) for 2-10 seats and any
//                    rules tree; flop roots are equity leaves, or (MC10, docs/design/mc10.md) blueprints with an
//                    abstracted heads-up postflop where tree.postflop matches and an abstraction is chosen;
//                    Full saves resume.
//  * pushfold_exact  MC5's full-width class CFR (DCFR) for 2-3 seats on trees without flop roots, with exact
//                    NashConv; a reference engine (Standard and PreflopOnly saves, not resumable).
//
// and the loaded form of their gs.sol/2 files (games "nlhe_preflop", "nlhe_blueprint": preflop_solution.hpp), plus the registry
// facts: EngineInfo, estimate(). Queries (C1 addendum, mccfr.md §7) are served over the stub's node form of the
// compiled tree (McTree) with the engine's average strategy; values are sampled estimates (values_estimated).
#pragma once

#include <memory>
#include <string>

#include "gpusolver/api/types.hpp"
#include "session/solve_backend.hpp"

namespace gs::mccfr_engine {

inline constexpr const char* kNlheMccfrId = "nlhe_mccfr";
inline constexpr const char* kPushfoldExactId = "pushfold_exact";

api::EngineInfo nlhe_mccfr_info();
api::EngineInfo pushfold_exact_info();

std::unique_ptr<session::SolveBackend> make_mccfr_backend();
std::unique_ptr<session::SolveBackend> make_pushfold_backend();

// A gs.sol/2 file of game "nlhe_preflop", opened for browsing (and Save As). Never throws: nullptr with `out`
// kIo / kFormat / kOutOfMemory. `abstraction_file` (UA1, api::OpenOptions): a blueprint's gs.abs/1 file, tried
// instead of the header's file_hint.
std::unique_ptr<session::SolveBackend> open_preflop_solution(const std::string& path, api::Status& out,
                                                             const std::string& abstraction_file = {});
// MC19, for tests: the value options of the files opened from now on (value_deals, value_se_bb and
// value_seconds only; engine_json syntax), in place of the defaults opened files use (mc19.md §2). The app
// never calls it. Process-wide; empty restores the defaults. False, and nothing changes, for any other member
// or a bad value.
bool set_open_value_options(const std::string& json_text);
// A push/fold reference (.pfref, gs.pfref/1: MC5's exact charts) opened like a pushfold_exact solution: its
// spot, strategy and values (summary/root), browsable and savable as gs.sol/2. Never throws (kFormat / kIo).
std::unique_ptr<session::SolveBackend> open_pfref_solution(const std::string& path, api::Status& out);
// True when the file starts with the gs.pfref/1 magic line.
bool is_pfref_file(const std::string& path);
// Bytes open_preflop_solution allocates (the profile, the tree), from the header. Throws like the reader.
uint64_t preflop_open_bytes(const std::string& path);
// MC10: whether the abstraction a blueprint header names can be loaded (a synthetic one, an existing file_hint
// (from the working directory or next to `solution_path`) or the content-addressed file in the abstraction
// cache); true for a header without `abstraction`.
bool abstraction_available(const std::string& header_json, const std::string& solution_path = "");

// estimate() of a preflop-rooted spot for one of the two engines: decision nodes, exact table bytes
// (StoreLayout for nlhe_mccfr; the full-width solver's vectors for pushfold_exact), RAM check.
api::Estimate estimate(const std::string& spot_json, const api::EngineOptions& options);

}  // namespace gs::mccfr_engine
