// Exact 3-way postflop NLHE engine behind gs::api (engine id "mw3_postflop", gs.sol/2 game "mw3_postflop").
//
// Bridges gs::mw3::Mw3Solver to session::SolveBackend (contract C8), mirroring OmahaBackend and Flop3Backend:
//   * Builds from a 3-seat postflop gs.spot/2 (spot::check_multiway), with engine options:
//       - isomorphism (bool, default true)
//       - compressed_16bit (bool, default false; ~2x smaller arena)
//       - memory_check (bool, default true)
//       - _test_available_bytes (uint64, optional; tests only)
//   * Measures exact 3-seat NashConv and mean best-response gain (% pot, chips), per-seat gains and EVs.
//   * Navigates gs::spot::MultiwayTree with canonical paths ("-", "X/B38/F/C/D7h"), resolving suit isomorphism
//     automatically when mapping boards and hands.
//   * Saves and opens gs.sol/2 Standard solutions (game "mw3_postflop"):
//       - tree/mw           raw, required (same 28 B/node encoding as nlhe_postflop3)
//       - hands             raw, required (3 seats: u32 n, n x u16 combo_index, n x f32 weight)
//       - boards            raw, required when initial_street != river (instantiated turn + river boards)
//       - strategy/<street> chunked (kind 1 u16), required for streets with decisions (node-major, board-minor)
//       - summary/root      json, required ({"ev": [3], "iteration": n, "metrics": {...}})
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "gpusolver/api/types.hpp"
#include "session/solve_backend.hpp"

namespace gs::mw3 {

inline constexpr const char* kMw3EngineId = "mw3_postflop";
inline constexpr const char* kGameMw3Postflop = "mw3_postflop";

struct Mw3EngineOptions {
  bool isomorphism = true;
  bool isomorphism_given = false;
  bool compressed_16bit = false;
  bool compressed_16bit_given = false;
  bool memory_check = true;
  uint64_t test_available_bytes = 0;  // tests only: overrides platform available memory
  std::string derived_from_json;      // optional canonical JSON object for provenance.derived_from
  std::string resume_file;            // internal: set by Job::build_from_file
};

// Parses EngineOptions::engine_json (empty = defaults). Throws std::invalid_argument on bad JSON or unknown key.
Mw3EngineOptions parse_mw3_engine_json(const std::string& engine_json);

// Registry entry for gs::api::engines().
api::EngineInfo mw3_engine_info();

// Memory and node count estimate for gs::api::estimate().
api::Estimate estimate_mw3(const std::string& spot_json, const api::EngineOptions& opts);

// Fresh backend for JobCore (gs::api::job_create("mw3_postflop")).
std::unique_ptr<session::SolveBackend> make_mw3_backend();

// Opens a gs.sol/2 file of game "mw3_postflop" for browsing and Save As.
// Never throws: returns nullptr with `out` set to kIo / kFormat / kUnsupported / kOutOfMemory.
std::unique_ptr<session::SolveBackend> open_mw3_solution(const std::string& path, api::Status& out,
                                                         bool browse_only = false);

// Estimated RAM (bytes) required by open_mw3_solution(path, browse_only).
// Throws solfile::FormatError on corrupt/truncated/invalid files (for probe_solution()).
uint64_t mw3_open_bytes(const std::string& path, bool browse_only = false);

}  // namespace gs::mw3
