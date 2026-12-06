// HU engine solutions from gs.sol/1 files (E7a) and the save hook shared with the live backend.
//
// solution_open (v0.1, gui.md §3.7): read the header, compile the stored spot, rebuild the tree and compare its
// fingerprint (and bytes) with the file's tree section, rebuild the hand lists and compare them with the hands
// section, construct a CpuSolver (cpu backend; allocates the full arena), compare the board instances with the
// boards section, bulk-load the average strategies (set_average_strategy per decision node instance) and run one
// value pass (root values in v0.1; E2's per-node pass plugs in through nav::ValueSource). The result is a
// session::SolveBackend served inline by the facade's loaded Solution (queries only; Go is disabled).
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gsol/gsol.hpp"
#include "gsol/hu_spot.hpp"
#include "nav/navigator.hpp"
#include "session/solve_backend.hpp"

namespace gs::solfile {

struct OpenOptions {
  int threads = 0;                             // CpuSolver threads (<= 0: all cores)
  ThreadQos qos = ThreadQos::kUserInitiated;   // pool workers
};

// Opens a Standard file. Never throws: nullptr with `out` = kIo (cannot read), kFormat (not a valid gs.sol/1
// file, fingerprint / hands / boards mismatch, malformed sections), kOutOfMemory, kUnsupported (a save mode or
// spot feature this engine cannot load).
std::unique_ptr<session::SolveBackend> open_solution(const std::string& path, api::Status& out,
                                                     const OpenOptions& opts = {});

// Bytes solution_open will allocate (arena + solver buffers), from the header only (no arena). Throws like
// read_info / compile_hu_spot.
uint64_t estimate_open_bytes(const FileInfo& fi);

// The save hook for an engine solve (live backend, E1, or a loaded solution): Standard only (others
// kUnsupported); writes atomically. `options_json` = the engine options (provenance), `backend` its name.
api::SaveResult save_solve(const std::string& file, api::SaveMode mode, Solver& solver, bool isomorphism,
                           const std::string& spot_json, const std::string& spot_key,
                           const session::SaveContext& ctx, const std::string& backend,
                           const std::string& options_json);

}  // namespace gs::solfile
