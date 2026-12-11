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
// action_freq; seat_ev at the root) computed from the solver's average strategies; no per-hand arrays (they
// are reached through query_hands, PL6w), no node locking.
//
// PL5 (docs/design/pl5.md): saves in gs.sol/2 (game hu_postflop_omaha; Standard, and No rivers for turn and
// flop roots) and opened files: open_file() makes a loaded backend over a browse-only OmahaSolver (strategies
// only) that answers the same queries; metrics and root EVs come from the file's summary/root. River nodes of
// a No rivers file are re-solved on demand (omaha_resolve.hpp), the last few subgames cached.
#pragma once

#include <array>
#include <cstdint>
#include <future>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_query.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "nav/navigator.hpp"
#include "session/omaha_resolve.hpp"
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
  // PL6w (docs/design/pl6.md §10): hand tables at a decision, chance or terminal node (PL6's query_hands over
  // the node's data: reach, the actor's strategy, matchups, and the values pl6.md §10.2 lists).
  api::HandTablePage query_hands(const api::HandTableQuery& q) override;

  api::SaveResult save(const std::string& file, api::SaveMode mode, const SaveContext& ctx) override;

  // ---- PL5: an opened file (pl5.md §3.2)
  struct OpenOptions {
    int threads = 0;  // river re-solves (<= 0: all cores)
    ThreadQos qos = ThreadQos::kUserInitiated;
    uint64_t available_bytes = 0;  // the memory check's limit (0: the platform's available memory)
    ResolveParams resolve;         // river re-solves of a No rivers file
  };
  // Loads `path` (a hu_postflop_omaha file) into this fresh backend. Throws solfile::FormatError (malformed file,
  // mismatching tree / hands / boards), std::domain_error (a save mode or layout this version cannot open),
  // BuildError kOutOfMemory, std::runtime_error (I/O).
  void open_file(const std::string& path, const OpenOptions& o);
  bool loaded() const { return loaded_; }
  // Bytes open_file allocates (the browse-only solver and the inputs), from the header and the hands section's
  // counts. Throws like open_file.
  static uint64_t open_bytes(const std::string& path);

  // Tests (worker thread only).
  OmahaSolver& solver() { return *solver_; }
  const ActionTree& tree() const { return *tree_; }
  const spot::HuSpot& spot() const { return spot_; }
  // The river subgame a path reaches (resolving it when needed), or null when the path's node is not on a river
  // with unstored strategies.
  std::shared_ptr<const RiverSubgame> river_subgame(const std::string& path);

 private:
  // Along a walk: the solver's board instance and both seats' reach (initial weight x own average strategy, 0
  // for hands touching the state's board) at every state.
  struct PathState {
    std::vector<int> boards;
    std::vector<std::array<std::vector<float>, 2>> reach;
    // PL5: the re-solved river subgame at each state of a No rivers solution's river (null elsewhere), and the
    // last state whose reach is known: a walk without re-solves stops at a river decision whose subgame is not
    // solved yet (its strategy is unknown, so are the reaches below it).
    std::vector<std::shared_ptr<const RiverSubgame>> sub;
    size_t last_valid = 0;
    bool has_strategy(const OmahaSolver& s, const nav::Walk& w, size_t i) const;
  };
  // The average strategy at walk state i (k x num_hands(actor), action-major): the solver's, or the re-solved
  // subgame's for a river node whose rows the file did not store.
  std::vector<float> strategy_at(const nav::Walk& w, const PathState& ps, size_t i) const;
  std::shared_ptr<const RiverSubgame> subgame(uint32_t root, int board, const std::array<std::vector<float>, 2>& reach,
                                              bool resolve) const;
  void make_navigator();
  uint32_t cur_iteration() const;  // the solver's, or an opened file's
  // `resolve`: re-solve a No rivers solution's river subgames the walk needs (PL5; otherwise only cached ones are
  // used). Queries asking for strategies resolve; header and reach-only queries (outlines) do not.
  PathState path_state(const nav::Walk& w, bool resolve) const;
  void fill_range_fields(const nav::Walk& w, const PathState& ps, const api::NodeQuery& q,
                         api::NodeView& v) const;
  void refresh_values(const api::NodeQuery& q);
  void fill_line_freqs(const nav::Walk& w, const PathState& ps, std::vector<api::NodeHeader>& line) const;
  // line_freq (E9, gui_contracts.md §4.3) of the walk's states: M(state) / M(root) x the probability of every
  // deal above it, M = the joint reach mass (OmahaSolver::joint_reach_mass); -1 past the known reach. `all`
  // false: the last state only (the others -1).
  std::vector<double> line_freqs(const nav::Walk& w, const PathState& ps, bool all) const;
  // PL6w: one node instance's data for query_hands (pl6.md §10.3), values filled lazily; the last kNodeCache
  // kept.
  struct NodeData;
  std::shared_ptr<NodeData> node_data(const nav::Walk& w, api::Status& out);
  void fill_values(NodeData& d, bool ev, bool equity);
  std::shared_ptr<RiverEval> river_eval_for(const NodeData& d);
  // Opened files: the rank table of river board `board` (the last one kept).
  std::shared_ptr<const OmahaRiverRanks> river_ranks_for(const std::vector<Card>& board);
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

  // PL5: an opened file.
  bool loaded_ = false;
  std::string file_, solution_id_, provenance_, summary_root_, tree_provenance_;
  uint32_t loaded_it_ = 0;
  api::MetricVec metrics_;
  OpenOptions open_opts_;
  // Re-solved river subgames, most recently used first (pl5.md §3.4), and the ones being solved (their solves run
  // outside sub_mu_).
  static constexpr size_t kSubgameCache = 4;
  mutable std::mutex sub_mu_;
  mutable std::list<std::pair<std::pair<uint32_t, int>, std::shared_ptr<const RiverSubgame>>> subs_;
  mutable std::map<std::pair<uint32_t, int>, std::shared_future<std::shared_ptr<const RiverSubgame>>> inflight_;

  // PL6w: query_hands caches (queries are serialized: the worker, or the opened solution's inline queue; the
  // mutex guards them against memory_bytes()).
  static constexpr size_t kNodeCache = 4;
  mutable std::mutex qh_mu_;
  std::list<std::shared_ptr<NodeData>> node_cache_;  // most recently used first
  std::unique_ptr<HandQueryCache> hq_cache_;         // PL6's per-board facts and filter terms (128 MiB)
  // Opened files: the transient river solver of the last river root evaluated ((root node, river board) ->
  // eval).
  std::pair<std::pair<uint32_t, int>, std::shared_ptr<RiverEval>> reval_{{UINT32_MAX, -1}, nullptr};
  // Opened files: the rank table of the last river board whose equity or showdown values were asked for.
  std::pair<std::vector<Card>, std::shared_ptr<const OmahaRiverRanks>> ranks_;
  std::array<uint64_t, 2> hands_key_{};
};

// PL5: opens a hu_postflop_omaha file for browsing (solution_open routes the game here). Never throws: nullptr
// with `out` = kIo, kFormat, kUnsupported or kOutOfMemory.
std::unique_ptr<SolveBackend> open_omaha_solution(const std::string& path, api::Status& out,
                                                  const OmahaBackend::OpenOptions& o = {});

}  // namespace gs::session
