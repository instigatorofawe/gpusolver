// OmahaBackend: the exact heads-up postflop PLO engine hu_postflop_omaha behind JobCore (contract C8's
// SolveBackend; docs/design/pl4.md §11).
//
// An adapter over OmahaSolver (pl4.md §11.2: no common interface with gs::Solver). Build: check the spot (a
// PLO variant; hold'em spots are refused at /game/variant), build the tree, count each seat's live hands,
// compare the memory estimate with the available memory (pl4.md §11.5; kOutOfMemory before anything large is
// allocated unless the engine option memory_check is false), build the hand sets and the solver. Metrics as
// the hold'em engine's (HuBackend): exploitability_pct / _chips from one best response (plus one
// average-profile traversal with rake), mes_seat0/1, ev_seat0/1 from the last value pass (root values).
// Queries: nav::Navigator in tree-only mode (paths, Pio ids, line headers, chance views; boards are every
// card, as the solver instantiates them) plus the range-level fields of NodeView (seat_combos, action_combos,
// action_freq; seat_ev at the root) computed from the solver's average strategies; no per-hand arrays (PL6's
// query_hands), no saves (PL5), no node locking.
#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "nav/navigator.hpp"
#include "session/solve_backend.hpp"
#include "spot/spot.hpp"

namespace gs::session {

class OmahaBackend final : public SolveBackend {
 public:
  OmahaBackend();
  ~OmahaBackend() override;

  void build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) override;
  std::string backend_name() const override { return "cpu"; }
  uint64_t memory_bytes() const override;
  api::Capabilities capabilities() const override;
  std::string spot_json() const override { return spot_json_; }
  std::string provenance_json() const override;

  void set_performance(api::Performance perf, int32_t threads) override;
  int32_t threads() const override;
  void iterate(uint32_t n) override;
  uint32_t iteration() const override;
  api::MetricVec measure() override;
  std::string primary_metric() const override { return "exploitability_pct"; }

  void value_pass() override;
  uint32_t values_iteration() const override { return have_ev_ ? ev_it_ : 0; }  // 0 before iteration 1

  PathResolution resolve(const std::string& path) override;
  api::NavResult navigate(const api::NodeQuery& q) override;
  api::LineResult line(const std::string& path) override;
  api::NodeView node(const api::NodeQuery& q) override;
  api::ChanceView chance(const std::string& path) override;
  std::string canonical_path(const std::string& any_form, api::Status& out) override;

  api::SaveResult save(const std::string& file, api::SaveMode mode, const SaveContext& ctx) override;

  // Tests (worker thread only).
  OmahaSolver& solver() { return *solver_; }
  const spot::HuSpot& spot() const { return spot_; }

 private:
  // Along a walk: the solver's board instance and both seats' reach (initial weight x own average strategy, 0
  // for hands touching the state's board) at every state.
  struct PathState {
    std::vector<int> boards;
    std::vector<std::array<std::vector<float>, 2>> reach;
  };
  PathState path_state(const nav::Walk& w) const;
  void fill_range_fields(const nav::Walk& w, const PathState& ps, const api::NodeQuery& q,
                         api::NodeView& v) const;
  void refresh_values(const api::NodeQuery& q);
  void fill_line_freqs(const nav::Walk& w, const PathState& ps, std::vector<api::NodeHeader>& line) const;
  // The thread count set_performance applies: `threads` (0 = all cores), or with memory_check the largest
  // count between the current one and it whose extra workers and river-pass rows fit in the available memory.
  int threads_that_fit(int32_t threads) const;

  spot::HuSpot spot_;
  std::string spot_json_, spot_key_;
  spot::OmahaEngineOptions eopt_;
  std::unique_ptr<ActionTree> tree_;
  std::unique_ptr<OmahaSolver> solver_;
  std::unique_ptr<nav::Navigator> nav_;
  api::Performance perf_ = api::Performance::kBalanced;
  LogFn log_;  // the build's log (JobCore's; it outlives the backend): set_performance's warnings
  uint32_t measured_it_ = UINT32_MAX;
  std::array<double, 2> br_{};
  double expl_chips_ = 0;
  bool have_ev_ = false;
  std::array<double, 2> ev_{};
  uint32_t ev_it_ = 0;
};

}  // namespace gs::session
