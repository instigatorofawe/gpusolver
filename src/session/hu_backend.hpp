// HuBackend: the heads-up postflop engine behind JobCore (E1 + E2; contract C8's SolveBackend).
//
// Owns the spot's ActionTree (stable address for the solver's lifetime), the Solver (HybridSolver, or
// CpuSolver: by option, and as the fallback when Metal is unavailable or the arena exceeds the GPU's buffer
// limit) and the ValueEvaluator. Every method runs on JobCore's worker thread, which is also the solver
// pool's participant 0 (its QoS follows the performance profile).
//
// Build (D34): compile the spot -> ActionTree -> Solver (the arena is allocated here) -> ValueEvaluator, with
// the phases "tree" and "allocating". Performance profiles (gui.md §3.6, decision 2): every profile uses all
// cores unless a thread count is given; kBalanced ("Default") runs the pool and the worker at
// user-initiated, one level below the main thread, kBackground at utility, kMax at user-interactive (the
// bench CLI's setting). The hybrid's GPU submission goes through Metal's own user-interactive thread, which
// therefore preempts the pool (m6.md §4). Profiles change between batches (Solver::set_num_threads /
// set_qos; results do not depend on either).
//
// Metrics (measure()): exploitability_pct / _chips (= Solver::exploitability()) and mes_seat0/1 from one best
// response (plus, with rake, one average-profile traversal for the current values), cached per iteration;
// ev_seat0/1 from the last value pass (at_iteration = values_iteration), so an unraked measurement costs one
// best response, not an extra average-profile traversal.
//
// Queries (hu_queries.cpp, E5): resolve / navigate / line / node / chance / canonical_path go through
// nav::Navigator (E3, the full C4 resolver: canonical paths, Pio ids and links, isomorphic cards), built
// over the tree and solver at the end of build(); the C5 value fields come from fill_values() through the
// navigator's ValueSource::fill hook. save() writes a Standard or Full gs.sol/2 file through the E7a writer
// (solfile::save_solve) with the v0.2 optional sections (E7b). A build whose engine options carry
// "_resume_file" (Job::build_from_file) continues a Full save: same checks as a load, then the regrets,
// cumulative strategies and iteration count are restored into the solver the options ask for, CpuSolver or
// HybridSolver (E7c; the state is backend-neutral). File problems fail the build with a typed BuildError
// (kIo, kFormat, kUnsupported).
#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>

#include "gpusolver/node_values.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver.hpp"
#include "nav/navigator.hpp"
#include "session/hu_spot.hpp"
#include "session/solve_backend.hpp"

namespace gs::session {

struct HuBackendOptions {
  HuSpotCompiler compile = compile_hu_spot;
};

class HuBackend final : public SolveBackend {
 public:
  explicit HuBackend(HuBackendOptions opts = {});
  ~HuBackend() override;

  void build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) override;
  std::string backend_name() const override { return backend_name_; }
  uint64_t memory_bytes() const override;
  api::Capabilities capabilities() const override;
  std::string spot_json() const override { return spot_.spot_json; }
  std::string provenance_json() const override;
  std::string tree_provenance_json() const override;

  void set_performance(api::Performance perf, int32_t threads) override;
  int32_t threads() const override;
  bool needs_warmup() const override { return gpu_; }
  void iterate(uint32_t n) override;
  uint32_t iteration() const override;
  api::MetricVec measure() override;
  std::string primary_metric() const override { return "exploitability_pct"; }

  void value_pass() override;
  uint32_t values_iteration() const override;

  PathResolution resolve(const std::string& path) override;
  api::NavResult navigate(const api::NodeQuery& q) override;
  api::LineResult line(const std::string& path) override;
  api::NodeView node(const api::NodeQuery& q) override;
  api::ChanceView chance(const std::string& path) override;
  std::string canonical_path(const std::string& any_form, api::Status& out) override;
  api::HandRow hand_row(const std::string& path, int32_t combo, bool want_values) override;

  api::SaveResult save(const std::string& file, api::SaveMode mode, const SaveContext& ctx) override;

  // Node locking (E10, hu_locks.cpp): gs.locks/1 -> Solver::set_locks. Isomorphism conflicts: a specific-card
  // lock on an instance that stands for several cards, an all-runouts lock that differs between isomorphic
  // runouts above it, or any lock whose rows or combo mask are not invariant under the suit swaps the solve treats
  // as symmetries on the lock's board. "reject" (default) refuses any conflict with the rebuild offer;
  // "apply_to_class" applies locks whose conflicts are only on deals above the node (the isomorphic cards get the
  // lock too, suit-permuted), and still refuses locks that are not symmetric on their own board.
  api::LockResult set_locks(const std::string& locks_json, bool apply) override;
  std::string locks_json() const override { return locks_json_; }

  // ---- For E3 / E7a / tests (worker thread only)
  Solver& solver() { return *solver_; }
  ValueEvaluator& values() { return *values_; }
  const HuSpot& spot() const { return spot_; }
  const HuEngineOptions& engine_options() const { return eopt_; }
  // Fills the C5 value fields of `v` (ev, equity, action_ev, seat_ev, seat_equity, action_ev_avg, matchups;
  // values_iteration / values_stale) for the solved instance `at` (fields: api::Fields bits). Per-hand data
  // goes to the 1326 order in display suits: display combo d reads the solver's combo
  // permute_suit(d, suit_perm) (PathResolution::suit_perm, display suit -> solved suit). With allow_stale
  // false a value pass runs first when values are missing or stale; with allow_stale true and no pass yet the
  // EV fields stay empty (nodeview.md §6). Equity and matchups need no pass (current reach).
  void fill_values(NodeRef at, uint32_t fields, bool allow_stale, api::NodeView& v,
                   const std::array<uint8_t, 4>& suit_perm = {0, 1, 2, 3});

  // Performance profile -> QoS of the pool and the worker (gui.md §3.6).
  static ThreadQos qos_for(api::Performance perf);

 private:
  void attach_navigator();    // (re)builds nav_ over tree_ / solver_ (hu_queries.cpp); end of build()
  std::string options_json() const;  // the engine options (provenance)
  const Arena* state_arena() const;  // regrets + cumulative strategy of the solver (Full saves); null if none

  HuBackendOptions opts_;
  HuSpot spot_;
  HuEngineOptions eopt_;
  std::unique_ptr<ActionTree> tree_;
  std::unique_ptr<Solver> solver_;
  std::array<HandIndexMap, 2> hidx_{};
  std::unique_ptr<ValueEvaluator> values_;
  std::unique_ptr<nav::ValueSource> nav_values_;  // before nav_: destroyed after it
  std::unique_ptr<nav::Navigator> nav_;           // queries (E3 / E5); null until a build succeeds
  std::string backend_name_;
  bool gpu_ = false;
  api::Performance perf_ = api::Performance::kBalanced;
  uint32_t measured_it_ = UINT32_MAX;
  std::array<double, 2> br_{};
  double expl_chips_ = 0;  // Solver::exploitability() at measured_it_
  bool have_ev_ = false;
  std::array<double, 2> ev_{};
  uint32_t ev_it_ = 0;
  std::string parent_solution_id_;  // continuing a Full save: the file's solution_id (provenance)
  std::string derived_from_;        // MC11: provenance.derived_from (canonical JSON object; "" = none)
  std::string locks_json_;          // the gs.locks/1 document in effect (normalized); "" = none
  bool have_gain_ = false;          // per-seat best-response gains measured (locked or raked solves)
  std::array<double, 2> gain_{};
};

}  // namespace gs::session
