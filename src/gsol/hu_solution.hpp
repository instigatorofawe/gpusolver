// HU engine solutions from gs.sol/2 files (E7a) and the save hook shared with the live backend.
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
#include <optional>
#include <string>

#include <array>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/tree_layout.hpp"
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
  // v0.2 (E7b): kLoadBrowseOnly. The CpuSolver has no regret region (CpuSolverOptions::browse_only); every
  // query answers as with the full arena (the browse paths read cumulative strategies only).
  bool browse_only = false;
};

// Opens a Standard or Full file (a Full file opens through its strategy sections like a Standard one; its state is
// read only by Job::build_from_file). Never throws: nullptr with `out` = kIo (cannot read), kFormat (not a valid gs.sol/2
// file, fingerprint / hands / boards mismatch, malformed sections), kOutOfMemory, kUnsupported (a save mode or
// spot feature this engine cannot load).
std::unique_ptr<session::SolveBackend> open_solution(const std::string& path, api::Status& out,
                                                     const OpenOptions& opts = {});

// E8: returns the template outline directly from a LoadedSolution backend (reusing its already-loaded stored
// ActionTree and Navigator without re-reading the file). Returns std::nullopt if `b` is not a LoadedSolution.
std::optional<api::TreeOutline> loaded_outline(const session::SolveBackend& b, const std::string& from_path,
                                               int32_t depth);

// TR1: fast single-combo strategy row for HU backends (HuBackend and LoadedSolution) without 1326-wide scatter.
api::HandRow hu_hand_row(const nav::Navigator& nav, const Solver& solver,
                         const std::array<HandIndexMap, 2>& hidx, const std::string& path, int32_t combo);

// Bytes solution_open will allocate (arena + solver buffers + the value rows), from the header only (no arena).
// Throws like read_info / compile_hu_spot. browse_only: the arena without the regret region.
uint64_t estimate_open_bytes(const FileInfo& fi, bool browse_only = false);

// ---- Shared by solution_open and continuing a Full save (session::HuBackend, E7b)
// The stored spot of a file, compiled (FormatError when absent or malformed).
HuSpot compile_stored_spot(const FileInfo& fi);
// E8: constructs the ActionTree directly from the file's stored `tree` section (verifying its fingerprint
// and every structural invariant; throws FormatError on mismatch or malformed records).
ActionTree load_stored_tree(const FileInfo& fi, const TreeConfig& config);
// The file's hands section equals the hand lists and weights of `hands` (solver order). Throws FormatError.
void verify_hands(const FileInfo& fi, const std::array<PrivateHands, 2>& hands);
// The file's tree section equals `tree`'s (fingerprint and bytes), and its hands section equals the hand
// lists and weights of `hands` (solver order). Throws FormatError naming the mismatch.
void verify_tree_and_hands(const FileInfo& fi, const ActionTree& tree, const std::array<PrivateHands, 2>& hands);
// The file's boards section (when the tree has chance nodes) equals the layout's board instances.
void verify_boards(const FileInfo& fi, const ActionTree& tree, const TreeLayout& layout);

// Extra parts of a v0.2 save (E7b).
struct SaveExtras {
  std::vector<OptionalSection> optional;  // summaries and values (summaries.hpp: optional_sections)
  const Arena* state = nullptr;           // kFull: the solver's arena (regrets + cumulative strategy)
  std::string parent_solution_id;         // provenance.parent_solution_id ("" = none)
  std::string derived_from_json;          // MC11: provenance.derived_from, a JSON object ("" = none; gsol_format.md §3.1)
};

// The save hook for an engine solve (live backend, E1): Standard (required sections + extras.optional) or Full
// (also the state/<street> sections from extras.state and the header's "state"); other modes kUnsupported;
// writes atomically. `options_json` = the engine options (provenance), `backend` its name.
api::SaveResult save_solve(const std::string& file, api::SaveMode mode, Solver& solver, bool isomorphism,
                           const std::string& spot_json, const std::string& spot_key,
                           const session::SaveContext& ctx, const std::string& backend,
                           const std::string& options_json, const SaveExtras& extras = {});
// Adds provenance.parent_solution_id to a provenance object (canonical JSON in and out).
std::string with_parent(const std::string& provenance_json, const std::string& parent_solution_id);

}  // namespace gs::solfile
