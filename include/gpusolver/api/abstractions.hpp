// UA7 (docs/design/unified_app.md §3.10, docs/design/ua7.md §2.2): build, list, import and delete gs.abs/1 card
// abstractions from the app. The build is MC9's pipeline (the code of `gsabs build`), run in the caller's process on
// a pool of its own; it blocks, so the app runs it on a worker thread and polls the control's atomics for progress
// and sets `cancel` to stop it. Every function is noexcept (gui.md §3.3 rule 1).
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "gpusolver/api/types.hpp"

namespace gs::api {

inline constexpr uint32_t kMinAbstractionBuckets = 2;
inline constexpr uint32_t kMaxAbstractionBuckets = 65535;  // bucket ids are u16
inline constexpr uint32_t kMaxLloydUpdates = 1000;
inline constexpr uint64_t kDefaultAbstractionSeed = 20261207;  // MC9's seed (BuildConfig::seed)

// What an app build varies. Everything else (the k-means++ and Lloyd samples, Hamerly, OCHS) is MC9's: a spec that
// equals a preset's builds that preset (same tables, same fingerprint, the preset's name in the header).
struct AbstractionBuildSpec {
  std::array<uint32_t, 3> buckets{1000, 1000, 1000};  // flop, turn, river
  uint32_t lloyd_updates = 100;                        // Lloyd updates at most, every street
  uint64_t seed = kDefaultAbstractionSeed;
  int32_t threads = 0;  // 0: every hardware thread
  std::string dir;      // "" = the abstraction cache (abstraction_cache_folder())
  // Tests and the GUI gate only: tiny tables (64 classes a street, the requested bucket counts) written as a valid
  // gs.abs/1 file that is not full size (no engine loads it), the phases walked in about two seconds, cancel honoured.
  bool test_tables = false;
};
// kInvalidArgument (location "/buckets/<street>", "/lloyd_updates", "/threads") for a spec the build refuses.
Status check_abstraction_spec(const AbstractionBuildSpec& spec) noexcept;
// The preset id the spec equals ("default", "b2000", ...), "" for a custom spec (dir, threads, test_tables aside).
std::string abstraction_spec_preset(const AbstractionBuildSpec& spec) noexcept;
// A preset's spec; false for an unknown id.
bool abstraction_spec_of_preset(const std::string& preset_id, AbstractionBuildSpec& out) noexcept;
int32_t abstraction_build_threads(int32_t requested) noexcept;  // 0 -> the hardware threads (at least 1)

// The phases of a build (gs::cardabs::BuildPhase order; the last is writing the file).
std::vector<std::string> abstraction_build_phases() noexcept;

// The cost model (ua7.md §3.1, calibrated on the box), scaled by the spec's threads.
struct AbstractionBuildEstimate {
  Status status;
  double seconds = 0;
  uint64_t peak_bytes = 0;
  uint64_t file_bytes = 0;
  std::vector<double> phase_seconds;  // abstraction_build_phases() order
  int32_t threads = 1;
  uint64_t available_bytes = 0;  // the machine's available memory now (0: unknown), for the sheet's warning
};
AbstractionBuildEstimate estimate_abstraction_build(const AbstractionBuildSpec& spec) noexcept;

// Shared between the caller (reads phase / fraction, sets cancel) and the build.
struct AbstractionBuildControl {
  std::atomic<bool> cancel{false};
  std::atomic<int32_t> phase{-1};    // index into abstraction_build_phases(); -1 before the first
  std::atomic<double> fraction{0};   // of the phase
};

// One gs.abs/1 file as its header describes it (read_abstraction_file reads a few KB, no tables).
struct AbstractionFileInfo {
  std::string fingerprint;  // "sha256:<64 hex>"; "" when the header cannot be read
  std::string path;
  uint64_t file_bytes = 0;
  int64_t modified = 0;     // seconds since the epoch
  std::array<uint32_t, 3> buckets{0, 0, 0};
  std::array<uint32_t, 3> iterations{0, 0, 0};  // Lloyd updates the build used per street
  uint32_t lloyd_updates = 0;                    // its limit (the largest street's max_iters)
  std::string preset;       // the header's ("bringup", ..., "custom")
  std::string seed;         // decimal
  std::string created;      // ISO 8601 UTC, "" without provenance
  bool full_size = false;   // the indexers' class counts (false: test tables)
  bool complete = false;    // the header reads, every section is inside the file, the fingerprint is the identity's
  bool named_by_fingerprint = false;  // the file name is <hex>.gsabs (the cache's naming)
  std::string error;        // why it is not complete
};
AbstractionFileInfo read_abstraction_file(const std::string& path) noexcept;
// Every *.gsabs of `dir` ("" = the cache), by file name. A missing folder is an empty list.
std::vector<AbstractionFileInfo> list_abstraction_files(const std::string& dir) noexcept;

// Blocking (minutes to hours: run it on a worker). Writes <dir>/<hex>.gsabs atomically (not again when that file
// is there), and `out` describes it. A preset's spec keeps `gsabs build`'s marker (<preset>.gsabs-building) while it
// runs, so abstraction_cache_entry() shows it as building; kBusy (nothing done) when that marker is there and fresh
// (another process builds the preset into `dir`). kCancelled when control.cancel was set: nothing written, no
// marker or temporary file left. kOutOfMemory, kIo, kInternal with the reason otherwise.
Status build_abstraction(const AbstractionBuildSpec& spec, AbstractionBuildControl& control,
                         AbstractionFileInfo& out) noexcept;

// Blocking (a second or two): reads `path` with every hash check, then copies it into `dir` ("" = the cache) under
// its fingerprint's name (temporary name, then rename). Ok when the folder has it already. kFormat for a file that
// is not a valid gs.abs/1, kIo when it cannot be read or written.
Status import_abstraction_file(const std::string& path, const std::string& dir, AbstractionFileInfo& out) noexcept;
// Removes <dir>/<hex>.gsabs. kNotFound when there is no such file, kInvalidArgument for a malformed fingerprint.
Status delete_abstraction_file(const std::string& fingerprint, const std::string& dir) noexcept;
// $GPUSOLVER_ABS_DIR, else the per-user cache folder (MC9).
std::string abstraction_cache_folder() noexcept;

}  // namespace gs::api
