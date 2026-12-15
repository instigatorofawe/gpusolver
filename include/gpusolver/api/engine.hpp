// gs::api engine facade: contract C1 v1 (docs/design/gui.md §3.3).
//
// Three reference types (Job, Solution, Store) imported into Swift as SWIFT_SHARED_REFERENCE classes with
// GLOBAL retain/release functions (namespaced ones are not found by the importer). Each has a private
// constructor and befriends its factories, so nothing else can construct one. Every function is noexcept:
// a C++ exception reaching Swift aborts the process, so each body catches everything and returns a Status.
// Nothing returns pointers or spans into engine memory, and C++ never calls back into Swift.
#pragma once

#if __has_include(<swift/bridging>)
#include <swift/bridging>
#else
#define SWIFT_SHARED_REFERENCE(retain, release)
#define SWIFT_RETURNS_RETAINED
#define SWIFT_UNCHECKED_SENDABLE
#endif

#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::api {
class Job;
class Solution;
class Store;
namespace detail {
struct SolutionAccess;
}
}  // namespace gs::api

// Retain/release must be at global scope (verified, research_swiftui_tech.md §1.1). Thread-safe.
void gs_api_job_retain(gs::api::Job*) noexcept;
void gs_api_job_release(gs::api::Job*) noexcept;
void gs_api_solution_retain(gs::api::Solution*) noexcept;
void gs_api_solution_release(gs::api::Solution*) noexcept;
void gs_api_store_retain(gs::api::Store*) noexcept;
void gs_api_store_release(gs::api::Store*) noexcept;

namespace gs::api {

EngineInfoVec engines() noexcept;                                                 // registry: ["hu_postflop"]
Estimate estimate(const std::string& spot_json, const EngineOptions&) noexcept;  // tens of ms worst case
// v0.2 (W1 contract, E9; gui_contracts.md §4.4): the template outline of a spot's tree (tree.edits applied)
// without building a solver, for the tree editor before Build. Same shape as Solution::outline.
// Errors as check_spot: kInvalidArgument with Status.location = the first diagnostic's JSON pointer.
// MC21a: a preflop-rooted spot answers its rules tree with tree.edits applied (C4 paths, flop roots as childless
// chance nodes; `from_path` may also be an edit selector), as describe_tree does.
TreeOutline spot_outline(const std::string& spot_json, const std::string& from_path, int32_t depth) noexcept;

// v0.2 (E8; gui.md §4): describes a spot's template tree (with tree.edits applied) without building a solver,
// returning template node counts, per-street decision counts, normalized spot / spot_key and the pre-order
// TreeOutline from `from_path` up to `depth` (< 0: all, capped at kOutlineMaxNodes).
// MC21a: preflop-rooted spots too (docs/design/mc21.md §7.2): per node the selector, the base rule, the edits
// applied, the rules' actions where edits changed them and per action its sources; per edit its status.
TreeDescription describe_tree(const std::string& spot_json, const std::string& from_path, int32_t depth) noexcept;
TreeDescription describe_tree(const std::string& spot_json) noexcept;

// solution_open load modes (gui_contracts.md §4.5).
inline constexpr int32_t kLoadDefault = 0;     // v0.1 behaviour: the full arena
inline constexpr int32_t kLoadBrowseOnly = 1;  // v0.2 (E7b): no regret region; never continued. A hint: an engine
                                               // that cannot shrink the arena opens as kLoadDefault

// Factories. Each returns a +1 reference (released by Swift's ARC, or by gs_api_*_release in C++), or
// nullptr with `out` describing why.
Job* job_create(const std::string& engine_id, Status& out) noexcept SWIFT_RETURNS_RETAINED;
Solution* solution_open(const std::string& file, int32_t load_mode, Status& out) noexcept SWIFT_RETURNS_RETAINED;
// UA1 (unified_app.md §3.4): solution_open with options. `abstraction_file` names the gs.abs/1 file of a blueprint
// whose header's abstraction was not found ("Find abstraction file…"): it is tried instead of the header's
// file_hint, and must hold the header's fingerprint (else the solution opens as without it: preflop browses,
// postflop answers kUnsupported with the reason). Ignored by every other kind of solution.
struct OpenOptions {
  int32_t load_mode = kLoadDefault;
  std::string abstraction_file;
};
Solution* solution_open(const std::string& file, const OpenOptions& options, Status& out) noexcept
    SWIFT_RETURNS_RETAINED;
Store* store_open(const std::string& library_root, Status& out) noexcept SWIFT_RETURNS_RETAINED;  // v0.2

// UA3 (unified_app.md §3.6, gui_contracts.md §4.20): the card abstractions a blueprint can name, and whether each is
// in the abstraction cache ($GPUSOLVER_ABS_DIR, else the user's cache folder; MC9). `gsabs build --preset <id>`
// builds a preset; a build is deterministic, so a preset's fingerprint is known before it is built.
struct AbstractionPreset {
  std::string id;           // "bringup", "default", "b500", "b2000", "b5000", "b10000", "b20000"
  uint32_t buckets = 0;     // per street (flop, turn and river alike)
  std::string fingerprint;  // "sha256:<64 hex>"; "" when this build does not know it
  // false: the fingerprint has not been confirmed by a `gsabs build --preset <id>` (b20000's comes from a build with
  // the same settings under another name, docs/design/ua3.md §5). A preset build that gives another fingerprint then
  // writes another file, and the entry stays kMissing: never a wrong kCached.
  bool verified = true;
};
std::vector<AbstractionPreset> abstraction_presets() noexcept;  // bring-up, default, then the ladder b500..b20000
enum class AbstractionFileState : int32_t { kMissing = 0, kCached = 1, kBuilding = 2 };
struct AbstractionCacheEntry {
  AbstractionFileState state = AbstractionFileState::kMissing;
  std::string path;  // the cache file of the fingerprint ("" for a malformed or empty fingerprint)
};
// kCached when the cache holds the file of `fingerprint` (the file is named by it); else kBuilding while
// `gsabs build --preset <preset_id>` writes into the cache (its marker file, refreshed every 10 s while the build
// runs, is younger than kAbstractionBuildFreshSeconds: an older one was left by a build that was killed); else
// kMissing, also for an empty or malformed fingerprint (path ""). Reads the file system only (a stat or two): cheap
// enough for a setup tab's refresh.
inline constexpr int64_t kAbstractionBuildFreshSeconds = 60;
AbstractionCacheEntry abstraction_cache_entry(const std::string& fingerprint, const std::string& preset_id) noexcept;

// One spot, one worker thread, owns the arena (pimpl; the worker co-owns Impl, so the last release on any
// thread only signals stop and never joins from that thread).
class SWIFT_SHARED_REFERENCE(gs_api_job_retain, gs_api_job_release) SWIFT_UNCHECKED_SENDABLE Job {
 public:
  // Commands never block: they enqueue to the worker; outcomes appear in progress().
  // A command that is not legal in the current state returns the C8 table code (kBusy, kInvalidArgument or
  // kStale; docs/design/jobcore.md §2).
  Status build(const std::string& spot_json, const EngineOptions&) noexcept;
  // v0.2 (W1 contract, E7b, E7c; gui_contracts.md §4.5): Build from a Full save (save_mode "full"): the worker
  // reads the file, rebuilds the solver from its spot and tree, restores regrets and cumulative strategies,
  // and reaches kReady at the saved iteration, so Go continues the solve (on cpu or hybrid, as the options
  // say). Same states, phases and return codes as build(): the file is read on the worker, so a file that
  // cannot be read fails the build with kIo, a file that is not gs.sol/2 (or is damaged, or does not match its
  // spot) with kFormat, a Standard file with kUnsupported (Progress::error).
  Status build_from_file(const std::string& file, const EngineOptions&) noexcept;
  // Empty/Ready/Stopped/Finished/Failed -> kBuilding (phases "tree", "allocating") -> kReady / kFailed.
  // Build constructs the solver AND allocates the arena (D34). A rebuild makes the old Solution kStale.
  Status go(const Targets&) noexcept;  // kReady/kStopped/kFinished -> kRunning (Pio "Go");
                                       // phase "warming GPU" until the first hybrid batch completes
  Status stop() noexcept;              // stop at the next batch boundary; resumable (Pio "Stop");
                                       // the worker then runs one value pass (E2) before kStopped
  Status set_performance(Performance, int32_t threads) noexcept;  // applied between batches
  // v0.2 (E2b, gui.md §3.6, gui_contracts.md §4.12): configure automatic in-run value passes while a value view
  // is visible. Non-blocking; applied between batches (does not change job state; kStale when closed).
  Status set_value_refresh(const ValueRefreshOptions&) noexcept;
  Status close() noexcept;  // free the arena now (does not wait for Swift's release)
  Progress progress(uint64_t log_cursor) const noexcept;  // atomic snapshot, microseconds
  Progress wait_progress(uint64_t after_seq, int32_t timeout_ms, uint64_t log_cursor) const noexcept;  // v0.3
  Solution* solution() noexcept SWIFT_RETURNS_RETAINED;
  // kReady..kFinished: the live Solution (same object for the life of this build).
  // kEmpty / kBuilding / kFailed / kClosed: nullptr (Swift: nil).
  SaveResult save(const std::string& file, SaveMode) noexcept;
  // v0.1: kStandard only, when Stopped/Finished; runs on the worker; blocking, seconds. v0.2: kFull.
  // v0.2 (E10, node locking; gui_contracts.md §4.13). gs.locks/1 documents (types.hpp LockResult).
  // check_locks: resolves and checks a document without changing anything (isomorphism conflicts, rows,
  // memory of a rebuild without isomorphism); any state with a tree (kReady..kFinished; also while Running).
  // apply_locks: replaces the job's locks (an empty "locks" array clears them) in kReady / kStopped /
  // kFinished (kBusy while Building, Running or Stopping); the next Go re-solves with them, and the metrics are
  // measured again at once (exploitability then means the locked game's: best responses keep locked rows).
  // A rebuild drops the locks (build_from_file restores a Full save's). Both block until the worker answers.
  // set_locks(json) == apply_locks(json).status; clear_locks() applies an empty document; get_locks() returns
  // the document in effect ("" = none).
  Status set_locks(const std::string& locks_json) noexcept;
  LockResult check_locks(const std::string& locks_json) noexcept;
  LockResult apply_locks(const std::string& locks_json) noexcept;
  Status clear_locks() noexcept;
  std::string get_locks() noexcept;
  std::string command(const std::string& upi_line) noexcept;  // v0.3, UPI-like
  ~Job();

 private:
  Job();
  struct Impl;
  Impl* impl_;
  friend Job* job_create(const std::string&, Status&) noexcept;
  friend void ::gs_api_job_retain(Job*) noexcept;
  friend void ::gs_api_job_release(Job*) noexcept;
};

// Live (from a Job) or loaded (file / store). Same query API for both, and later for the database.
class SWIFT_SHARED_REFERENCE(gs_api_solution_retain, gs_api_solution_release) SWIFT_UNCHECKED_SENDABLE Solution {
 public:
  std::string spot_json() const noexcept;
  std::string provenance_json() const noexcept;
  Capabilities capabilities() const noexcept;
  HandSpace hand_space() const noexcept;  // PL6x (plo_ui.md §7.3): the solution's hand space
  // Queries. Live + running: served by the worker at the next batch boundary; all pending queries are
  // drained together there, so a caller waits at most one batch (S3 ~0.12 s, S4 ~0.3 s) plus a value pass
  // only if it asked for one (allow_stale_values = false). Stopped or loaded: microseconds to milliseconds.
  // Blocking; call off the main thread.
  NavResult navigate(const NodeQuery&) noexcept;  // line headers + node view in ONE round trip (D35)
  LineResult line(const std::string& path) noexcept;
  NodeView node(const NodeQuery&) noexcept;
  ChanceView chance(const std::string& path) noexcept;
  RunoutReport runouts(const std::string& path_template, uint32_t fields) noexcept;  // "X/B18/C/D*/X", v0.2
  TreeOutline outline(const std::string& from_path, int32_t depth) noexcept;         // v0.2
  // v0.2 (W1 contract, E9; gui_contracts.md §4.3): the runout report with an epoch (one worker round trip,
  // cancelled below the watermark like navigate). runouts(t, f) == runouts(RunoutQuery{t, f, 0, true}).
  RunoutReport runouts(const RunoutQuery&) noexcept;
  // outline(from_path, depth): from_path may be a template ("X/B18/C/D*") or a concrete path (its cards
  // read as D*); depth < 0 = the whole subtree; at most kOutlineMaxNodes nodes (TreeOutline::truncated).
  std::string canonical_path(const std::string& any_form, Status& out) noexcept;   // Pio id / path / link
  // PL6w (plo.md §6.3, pl6.md §10): grouped, filtered, sorted and paged hand rows of one seat at one node
  // (K-card solutions: capabilities().hand_tables). A query like node(): cancelled below the watermark
  // (q.epoch), served by the worker at the next batch boundary on a live job, inline on an opened file.
  // Values are computed for the node when the query asks for them (fields, sort key or an eq / ev filter
  // term), at the solution's iteration; `available` says which value columns carry data at the node.
  // kUnsupported for solutions without hand tables (every hold'em engine, PLO preflop solutions).
  HandTablePage query_hands(const HandTableQuery& q) const noexcept;
  // TR1 (docs/design/trainer.md §7.1): single-hand strategy (and optional EV/action EV) row at `path` for hold'em
  // `combo` (0..1325), without building a 1,326-wide NodeView.
  HandRow hand_row(const std::string& path, int32_t combo) noexcept;
  HandRow hand_row(const std::string& path, int32_t combo, bool want_values) noexcept;
  // Cancellation watermark (monotonic: a lower value is ignored). Every query whose epoch < watermark
  // returns kCancelled immediately: one already waiting in the worker queue is woken and answered at once,
  // one submitted later is answered without being queued. epoch 0 = never cancelled. Thread-safe, µs.
  void cancel_before(uint64_t epoch) noexcept;
  uint64_t cancel_watermark() const noexcept;
  uint64_t memory_bytes() const noexcept;  // arena held by this Solution (0 for a live view)
  // v0.2 (E10): the gs.locks/1 document the solve was locked with ("" = none): the live job's current locks, or
  // a file's "locks" section (kept by Save As).
  std::string locks_json() noexcept;
  // v0.2 (E7c; gui_contracts.md §4.10): Save As. A solution opened from a file re-saves as kStandard (required
  // sections equal to the file's, plus the v0.2 optional sections), or as kFull when the opened file is a Full
  // save (its solver state is copied unchanged, so the new file continues like the old one); the new file gets
  // a new solution_id and provenance.parent_solution_id = the opened file's. capabilities().save_modes lists
  // the modes. A live view saves like Job::save of its job (Stopped / Finished; kStale once the job was rebuilt
  // or closed). Blocking (seconds for large files); call off the main thread.
  SaveResult save(const std::string& file, SaveMode mode) noexcept;
  // MC11 (gui_contracts.md §4.16; unified_app.md §3.5): the heads-up projection of a flop root of a preflop-rooted
  // solution (an nlhe_mccfr blueprint or preflop solution, live or opened): the two live seats [OOP, IP] at the
  // effective stack, the line's pot, ranges = each seat's reach at the root (169 classes spread to the 1,326
  // combos, board combos removed), and the root's tree.postflop sizes tree (or ProjectQuery::tree_json). A query
  // (milliseconds). kUnsupported on a heads-up engine's solution, a multiway root, or a root without a tree;
  // kInvalidArgument for a path that is not a flop root with its flop or a node below one; kNotFound as navigate.
  Projection project(const ProjectQuery& q) noexcept;
  Projection project(const std::string& path) noexcept;  // project(ProjectQuery{path, ""})
  // MC11 (preflop_scope.md §5.6, §6: T1-T3): solves the projection of q.path exactly (CPU, on the caller's thread)
  // and measures the blueprint's postflop strategy in that heads-up game: exploitability and gains (T1), a richer
  // best responder's gains (T2), per-class root EVs against the exact ones (T3). Blocking: seconds on small trees,
  // minutes or more on real ones; the backend is held only to copy the projection and the abstract strategy.
  // kUnsupported when the solution has no abstract postflop at that root (not a blueprint, abstraction missing).
  FlopEval evaluate_flop(const FlopEvalQuery& q) noexcept;
  // MC12a (docs/design/mc12a.md): local best response against a heads-up preflop-rooted solution (an nlhe_mccfr
  // blueprint or preflop solution, or a pushfold_exact one; live or opened). The strategy is copied out of the
  // backend (a live job: at the next batch boundary), then the deals are played on the caller's thread with
  // q.threads workers. Blocking: seconds to minutes. kUnsupported for a heads-up engine's
  // solution, or a blueprint whose abstraction (or leaf equities) is not at hand, or preflop "lbr" on the whole game
  // without the class table (heads-up); kInvalidArgument for a bad query. Options that do not apply (extra sizes
  // without a postflop blueprint) are reported in gs.lbr/1's `warnings` (gui_contracts.md §4.19).
  LbrReport lbr(const LbrQuery& q) noexcept;
  // MC12b (docs/design/mc12b.md): a solution of 3+ seats is measured by the multiway LBR (every seat in turn against
  // the solution, with a self-play baseline: per-seat gains, their sum a lower bound on NashConv, rake or not);
  // `extra_sizes` and `path` are kUnsupported there, `equity` "range" is reported in `warnings` as not applicable.
  // MC12b: head-to-head of this solution (A) against `opponent` (B): A in one seat, B in every other, rotated over
  // the hero seats with the same cards, with AIVAT's variance reduction; the gs.h2h/1 report also holds the plain
  // Monte Carlo estimate and the unbiasedness check. Both must be nlhe_mccfr or pushfold_exact preflop-rooted
  // solutions (live or opened) of the same spot and tree; their card abstractions may differ. Blocking like lbr().
  // kUnsupported for other solutions or different games (the first difference named), kInvalidArgument for a bad
  // query.
  H2hReport head_to_head(const Solution& opponent, const H2hQuery& q) noexcept;
  ~Solution();

 private:
  Solution();
  struct Impl;
  Impl* impl_;
  friend class Job;
  friend struct detail::SolutionAccess;
  friend Solution* solution_open(const std::string&, int32_t, Status&) noexcept;
  friend Solution* solution_open(const std::string&, const OpenOptions&, Status&) noexcept;
  friend void ::gs_api_solution_retain(Solution*) noexcept;
  friend void ::gs_api_solution_release(Solution*) noexcept;
};

// v0.1: Standard files; rebuilds the solver and bulk-loads strategies, so it allocates the full arena
// (E7a, gui.md §3.7). Call probe_solution first for the memory preflight. load_mode: kLoadDefault or
// kLoadBrowseOnly (v0.2 hint, gui_contracts.md §4.5); anything else is kUnsupported.
struct SolutionProbe {
  Status status;
  std::string header_json;
  uint64_t open_bytes = 0;
  bool fits_ram = false;
  // v0.2 additions (W1; gui_contracts.md §4.5)
  uint64_t browse_bytes = 0;  // memory to open with kLoadBrowseOnly (== open_bytes until E7b shrinks it)
  bool browse_fits_ram = false;
  std::string solution_id;  // from the header
  std::string save_mode;    // "standard" | "full" | "no_rivers" | "no_turns"
  bool resumable = false;   // a Full save: Job::build_from_file can continue it
  // MC10 (gsol_format.md §8.5): false for a blueprint (game nlhe_blueprint) whose gs.abs/1 abstraction is neither
  // at its file_hint nor in the abstraction cache: it opens, preflop browses, postflop nodes answer kUnsupported.
  bool abstraction_available = true;
};
SolutionProbe probe_solution(const std::string& file) noexcept;  // reads the JSON header only, ms

// v0.2: index over library folders (SQLite cache; files are the source of truth). Contract C11:
// docs/design/gui_contracts.md §4.6, schemas/gs.index.v1.sql, schemas/gs.store.v1.json. Every method blocks
// on disk I/O (call it off the UI thread) and is thread-safe. W1: store_open succeeds; the rest answers
// kUnsupported (list_json / get_json: a gs.store.list/1 document whose status says so) until E7b.
class SWIFT_SHARED_REFERENCE(gs_api_store_retain, gs_api_store_release) SWIFT_UNCHECKED_SENDABLE Store {
 public:
  // gs.store.query/1 -> gs.store.list/1 (records, total, status). Never throws away an error: a bad query
  // answers a document with status kInvalidArgument.
  std::string list_json(const std::string& query_json) noexcept;
  Status add_file(const std::string& path) noexcept;  // index one .isol (anywhere): scan(path).status
  Status rescan() noexcept;                           // the whole library root: scan("").status
  Status set_tags(const std::string& solution_id, const StringVec& tags) noexcept;  // replaces; <root>/tags.json
  Status remove(const std::string& solution_id, bool delete_file) noexcept;
  // v0.2 additions (W1)
  // One solution by SolutionID: a gs.store.list/1 document with 0 or 1 record (kNotFound when absent);
  // the record carries its spot and provenance. Favorites and links resolve through this (D36).
  std::string get_json(const std::string& solution_id) noexcept;
  // Index a file or a folder (recursively: *.isol, and *.ispot under Trees/); "" = the library root, which
  // also drops rows of files that have gone. Unchanged files (path, size, mtime) are not read again.
  StoreScan scan(const std::string& path) noexcept;
  // Every tag in use with its solution count: {"schema":"gs.store.tags/1","status":{...},"tags":[{"tag","count"}]}.
  std::string tags_json() noexcept;
  // TR2 (docs/design/trainer.md §7.2): flop-set families grouped by family_key with coverage per flop:
  // {"schema":"gs.store.families/1","status":{...},"families":[...]}.
  std::string families_json() noexcept;
  std::string library_root() const noexcept;
  ~Store();

 private:
  Store();
  struct Impl;
  Impl* impl_;
  friend Store* store_open(const std::string&, Status&) noexcept;
  friend void ::gs_api_store_retain(Store*) noexcept;
  friend void ::gs_api_store_release(Store*) noexcept;
};

}  // namespace gs::api
