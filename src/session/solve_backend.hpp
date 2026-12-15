// SolveBackend: the engine side of JobCore, contract C8 (docs/design/jobcore.md §2).
//
// JobCore (E1) owns the worker thread, the state machine, the command and query queues and the progress
// board. Everything engine-specific sits behind this interface, so the work packages build in parallel:
//   build / iterate / measure / set_performance   E1 (+ E4's spot adapter inside build)
//   value_pass, values_iteration                  E2
//   resolve, navigate, line, node, chance, ...    E3 (iso resolver, 1326 scatter, Pio ids)
//   save                                          E7a (the save hook; runs on the worker)
// Today's implementation is src/api/stub/stub_backend.cpp (synthetic data, no solver).
//
// Threading: JobCore calls every method from its worker thread, never concurrently. A backend serving a
// loaded solution (solution_open) is called from facade threads, serialized by an inline QueryQueue.
// Methods may throw; JobCore catches everything (build failures become kFailed with the message, query
// failures become a Status on the result).
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"

namespace gs::session {

// A build failure with its status code (E7c). JobCore puts the code into Progress::error; other exceptions map
// to std::bad_alloc -> kOutOfMemory, std::invalid_argument -> kInvalidArgument (a wrong spot or option), anything
// else -> kInternal. Backends throw it for failures the caller can tell apart: a file that cannot be read (kIo),
// is not a valid gs.sol/2 file or does not match its spot (kFormat), cannot be continued (kUnsupported).
class BuildError : public std::runtime_error {
 public:
  BuildError(api::Code code, const std::string& message) : std::runtime_error(message), code_(code) {}
  api::Code code() const noexcept { return code_; }

 private:
  api::Code code_;
};

struct BuildRequest;
// Runs on the worker at the start of a Build, before the backend is created (phase "tree"): completes the
// request (e.g. Job::build_from_file reads the file's header and fills in its spot). Throws to fail the build
// (BuildError for a typed code).
using PrepareFn = std::function<void(BuildRequest& req)>;

struct BuildRequest {
  std::string spot_json;  // gs.spot/2 (schemas/gs.spot.v2.json)
  api::EngineOptions options;
  PrepareFn prepare;  // optional (E7c)
};

// Display path -> solved instance (E3). Under suit isomorphism a dealt card may be solved through a
// representative; `suit_perm[s]` maps a display suit to the solved suit, and per-hand vectors are permuted
// back to display suits before they leave the backend (node_paths.md §3).
struct PathResolution {
  api::Status status;
  std::string display_path, resolved_path;
  std::array<uint8_t, 4> suit_perm{0, 1, 2, 3};
};

// Lightweight template node metadata for multiway (3-way) postflop roots, avoiding a session -> spot dependency.
struct TemplateNodeMeta {
  NodeKind kind = NodeKind::kDecision;
  Street street = Street::kFlop;
  uint8_t player = 0;
  uint8_t num_children = 0;
  int32_t parent = -1;
  Action action;
  std::array<int32_t, 3> commit{};
};

// MC11 (preflop_scope.md §5.6): a blueprint's abstract postflop strategy at one 2-way or 3-way flop root, copied out
// of the backend (SolveBackend::abstract_policy) so exact/sampled evaluators can play it off the backend's thread.
// The template matches the exact engine's tree node for node (mc10.md §6 / mc14.md §3), so its node ids are the
// exact solver's.
struct AbstractRootPolicy {
  int players = 2;
  std::shared_ptr<const ActionTree> tree;  // heads-up template (null when players == 3)
  std::vector<TemplateNodeMeta> mw_nodes;  // three-way template metadata (populated when players == 3)
  std::array<uint32_t, 3> buckets{};       // per street slot (flop, turn, river)
  // out[combo] (1,326) on a 3-5 card board: the combo's bucket, 0xFFFF for combos that touch the board.
  std::function<void(std::span<const Card> board, std::span<uint16_t> out)> board_buckets;
  // O(1) single-hand bucket lookup on a 3-5 card board (slot: 0 flop, 1 turn, 2 river) for sampled evaluation.
  std::function<uint16_t(int slot, Hole hole, const Card* board)> single_bucket;
  std::vector<uint64_t> first;  // per template node: offset of its bucket-0 row in `rows` (decisions only)
  std::vector<float> rows;      // per decision node: buckets x num_actions probabilities, bucket-major
  std::string fingerprint;      // the abstraction's
  uint8_t num_actions(uint32_t node) const {
    return tree ? tree->node(node).num_children : mw_nodes[node].num_children;
  }
  const float* row(uint32_t node, uint32_t bucket) const {
    return rows.data() + first[node] + size_t(bucket) * num_actions(node);
  }
};

// MC12b (docs/design/mc12b.md §4): an evaluator's copy of a solution's strategy (SolveBackend::policy_snapshot), opaque
// to the session layer, for head-to-head matches between two solutions (Solution::head_to_head), run off the
// backends' threads.
class PolicySnapshot {
 public:
  virtual ~PolicySnapshot() = default;
  // The match of this snapshot (side A) against `other` (side B); a report with kUnsupported when `other` is of
  // another kind or game. Throws std::invalid_argument for a bad query.
  virtual api::H2hReport head_to_head(const PolicySnapshot& other, const api::H2hQuery& q) const = 0;
};

// What the save hook gets besides the backend's own state (provenance, gs.sol/2 header).
struct SaveContext {
  api::Progress progress;      // final snapshot: metrics, trace, iteration, elapsed
  std::string solution_id;     // UUIDv7, generated by JobCore
};

class SolveBackend {
 public:
  using PhaseFn = std::function<void(const std::string& phase)>;  // "tree", "allocating"
  using LogFn = std::function<void(const std::string& line)>;

  virtual ~SolveBackend() = default;

  // ---- Build routing. The backend that builds and serves `req` in place of this one, or null (the default):
  // this one. JobCore asks once per Build, before build(), and from then on calls only the backend it got;
  // that one is not asked again. An engine whose spots need different backends (nlhe_mccfr: a three-way
  // postflop spot, MC14) routes here, so no wrapper has to forward every method of this interface by hand (a
  // wrapper silently missed project(), abstract_policy() and lbr_runner(); docs/design/health1.md). Throws
  // like build().
  virtual std::unique_ptr<SolveBackend> route(const BuildRequest& req) {
    (void)req;
    return nullptr;
  }

  // ---- Build (Building state). Parses and checks the spot, builds the tree, constructs the solver and
  // allocates the arena (D34). Throws std::exception on failure (what() is logged and becomes the Status).
  virtual void build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) = 0;
  virtual std::string backend_name() const = 0;  // effective backend after any fallback ("cpu", "hybrid")
  virtual uint64_t memory_bytes() const = 0;
  virtual api::Capabilities capabilities() const = 0;
  virtual std::string spot_json() const = 0;        // normalized gs.spot/2
  virtual std::string provenance_json() const = 0;  // gs.sol/2 provenance object
  // Bet-size provenance section (E8b; gs.tree_provenance/1 JSON, empty when unknown/unsupported).
  virtual std::string tree_provenance_json() const { return {}; }

  // ---- Solve (Running state; between batches).
  virtual void set_performance(api::Performance perf, int32_t threads) = 0;
  virtual int32_t threads() const = 0;
  virtual bool needs_warmup() const { return false; }  // true: the first batch shows phase "warming GPU"
  virtual void iterate(uint32_t n) = 0;                 // n >= 1 iterations; deterministic
  virtual uint32_t iteration() const = 0;
  // Metrics for the progress board, primary metric included (ids from EngineInfo::metrics; HU:
  // exploitability_pct, exploitability_chips, ev_seat0/1, mes_seat0/1). Cost: one best response
  // (+ one average-strategy traversal with rake); exploitability_chips = Solver::exploitability()
  // (nodeview.md §5), never (mes0 + mes1 - pot) / 2, which is wrong with rake.
  virtual api::MetricVec measure() = 0;
  virtual std::string primary_metric() const = 0;

  // ---- Values (E2). One pass ~ one iteration of work; fills values for every flop / turn node.
  virtual void value_pass() = 0;
  virtual uint32_t values_iteration() const = 0;

  // ---- Queries (E3). Paths in either canonical or Pio form where noted; results in display suits.
  virtual PathResolution resolve(const std::string& path) = 0;
  virtual api::NavResult navigate(const api::NodeQuery& q) = 0;
  virtual api::LineResult line(const std::string& path) = 0;
  virtual api::NodeView node(const api::NodeQuery& q) = 0;
  virtual api::ChanceView chance(const std::string& path) = 0;
  virtual std::string canonical_path(const std::string& any_form, api::Status& out) = 0;
  // PL6w (pl6.md §10): hand tables of one seat at one node (K-card engines; plo.md §6.3). Default:
  // kUnsupported.
  virtual api::HandTablePage query_hands(const api::HandTableQuery& q) {
    (void)q;
    api::HandTablePage r;
    r.status = {api::Code::kUnsupported,
                "this solution has no hand tables (query_hands serves PLO postflop solutions)", ""};
    return r;
  }
  // TR1 (docs/design/trainer.md §7.1): single-hand strategy (and optional EV/action EV) query for hold'em combo
  // 0..1325. Default implementation slices node(); backends override for O(1) lookup without 1326-wide scatter.
  virtual api::HandRow hand_row(const std::string& path, int32_t combo, bool want_values);

  // TR1 (docs/design/tr1_tr3.md): opaque practice snapshot for fast headless simulation (e.g. PreflopBackend /
  // Flop3Backend). Default returns nullptr; gs::practice falls back to Solution/SolveBackend queries.
  virtual std::shared_ptr<const void> practice_snapshot(api::Status& out) {
    out = {};
    return nullptr;
  }

  // ---- Save hook (E7a). Stopped / Finished only; on the worker; blocking.
  virtual api::SaveResult save(const std::string& file, api::SaveMode mode, const SaveContext& ctx) = 0;

  // ---- Autosave (MC6; mccfr.md §8). checkpoint_file() non-empty: JobCore calls checkpoint() between batches
  // while Running, every checkpoint_every_s() seconds of solving, and once when the run ends. A checkpoint is
  // a resumable (Full) save, written atomically. Default: none.
  virtual std::string checkpoint_file() const { return {}; }
  virtual double checkpoint_every_s() const { return 0; }
  virtual api::SaveResult checkpoint(const std::string& file) {
    (void)file;
    api::SaveResult r;
    r.status = {api::Code::kUnsupported, "this engine has no checkpoints", ""};
    return r;
  }

  // ---- Node locking (E10; gui_contracts.md §4.13). A gs.locks/1 document: check only (apply = false) or
  // replace the locks (apply = true; not while iterating: JobCore runs it between batches in a state without
  // a run). Default: kUnsupported. locks_json(): the document in effect ("" = none).
  virtual api::LockResult set_locks(const std::string& locks_json, bool apply) {
    (void)locks_json;
    (void)apply;
    api::LockResult r;
    r.status = {api::Code::kUnsupported, "this engine has no node locking", ""};
    return r;
  }
  virtual std::string locks_json() const { return {}; }

  // ---- MC11: the heads-up bridge (gui_contracts.md §4.16). Default: kUnsupported. A query (served like node()).
  virtual api::Projection project(const api::ProjectQuery& q) {
    api::Projection r;
    r.status = {api::Code::kUnsupported, "this engine has no flop roots to project", q.path};
    return r;
  }
  // The abstract postflop strategy at the heads-up flop root of `path` (a projection path); null and `out` set
  // when there is none.
  virtual std::shared_ptr<const AbstractRootPolicy> abstract_policy(const std::string& path, api::Status& out) {
    out = {api::Code::kUnsupported, "this solution has no abstract postflop strategy", path};
    return nullptr;
  }

  // ---- MC12a: local best response (docs/design/mc12a.md). Called like a query: returns a self-contained evaluator
  // holding a copy of the solution's current strategy, which Solution::lbr runs off the backend's thread; empty and
  // `out` set when the solution cannot be measured (or the query is invalid). Default: kUnsupported.
  using LbrRunner = std::function<api::LbrReport(const api::LbrQuery&)>;
  virtual LbrRunner lbr_runner(const api::LbrQuery& q, api::Status& out) {
    (void)q;
    out = {api::Code::kUnsupported, "local best response needs a heads-up preflop-rooted solution", ""};
    return {};
  }

  // ---- MC12b: a copy of the solution's current strategy for head-to-head matches (called like a query); null and
  // `out` set when the solution cannot play one. Default: kUnsupported.
  virtual std::shared_ptr<const PolicySnapshot> policy_snapshot(api::Status& out) {
    out = {api::Code::kUnsupported, "head-to-head needs an nlhe_mccfr or pushfold_exact preflop-rooted solution", ""};
    return nullptr;
  }
};

// Creates the backend of an engine id (registry). Returns nullptr and sets `out` for an unknown id.
using BackendFactory = std::function<std::unique_ptr<SolveBackend>(const std::string& engine_id, api::Status& out)>;

}  // namespace gs::session
