// Internal helpers shared by the src/api facade files (not part of C1).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"
#include "session/job_core.hpp"
#include "session/solve_backend.hpp"

namespace gs::api::detail {

// Friend bridge letting src/api/practice_api.cpp run read-only backend queries / extract fast snapshots from a
// gs::api::Solution without exposing Solution::Impl in public headers.
struct SolutionAccess {
  static Code run(Solution& sol, uint64_t epoch, const std::function<void(session::SolveBackend&)>& fn) noexcept;
};

// Engine registry: engine id -> backend. "hu_postflop" is the HU engine (session::HuBackend); the W0 stub stays
// behind the test ids "hu_postflop_stub", "hu_postflop_stub_warmup" and "hu_postflop_fixtures" (C7 dumps).
session::BackendFactory backend_factory();
// JobCore options per engine id (defaults, except the deterministic "hu_postflop_fixtures" id of the C7
// fixture dumper: fixed batches and simulated time).
session::JobCoreOptions job_options(const std::string& engine_id);

// gs.sol/2 preamble + JSON header (docs/design/gsol_format.md §2).
struct SolHeader {
  std::string file;
  uint32_t version = 0;
  std::string header_json;
  uint64_t body_offset = 0;
};
Status read_sol_header(const std::string& file, SolHeader& out);
// Header-only files of the W0 stub ("stub": true or no sections) open on the stub backend (E9's outlines
// compose through it); every other gs.sol/2 file is the HU engine's (E7a).
bool is_stub_file(const SolHeader& h);
// MC6: game "nlhe_preflop" (nlhe_mccfr, pushfold_exact): opened by src/mccfr_engine, outlines composed (also
// "nlhe_blueprint", MC10, and "nlhe_postflop3", MC14).
bool is_preflop_file(const SolHeader& h);
bool is_omaha_file(const SolHeader& h);  // PL5: game hu_postflop_omaha
bool is_mw3_file(const SolHeader& h);    // exact 3-way postflop NLHE: game mw3_postflop
// Backend serving a loaded solution (W0: the stub over the stored spot).
// browse_only (kLoadBrowseOnly, E7b): the HU loader opens without the regret region; the stub ignores it.
// `abstraction_file` (UA1, OpenOptions): a blueprint's gs.abs/1 file instead of its header's file_hint.
std::unique_ptr<session::SolveBackend> open_backend(const SolHeader& h, Status& out, bool browse_only = false,
                                                    const std::string& abstraction_file = {});
uint64_t open_bytes_estimate(const SolHeader& h, bool browse_only = false);

uint64_t physical_memory();
// Value of a top-level-ish key in JSON text: the raw JSON value (object, array, string or scalar) following
// the first occurrence of "key": (tolerant scanner; E4/E7a bring the real parser).
std::string json_raw_value(const std::string& json, const std::string& key);

}  // namespace gs::api::detail
