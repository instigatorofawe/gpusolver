// E3 navigation over an engine solve (contract C4, node_paths.md; C5 semantics, nodeview.md).
//
// A Navigator answers the query half of session::SolveBackend (resolve, line, node, navigate, chance,
// canonical_path) for the HU engine: the live backend (E1) and a loaded gs.sol/1 file (E7a) both delegate to
// it. It works on the template ActionTree plus the board instances of the solve:
//   - path parsing: canonical paths, Pio node ids ("r:0:c:b18:c:8d", cumulative amounts), isolver:// links;
//   - resolution through isomorphic cards: suit transpositions composed along the path (display suit ->
//     solved suit), checked against the engine's own chance outcomes (TreeLayout / next_card_outcomes);
//   - per-hand data: solver hand order -> 1326 combos, permuted back to display suits;
//   - headers with labels, pot fractions, size buckets and range frequencies; chance views.
//
// Without a Solver (tree-only mode) every structural query works (paths, Pio ids, resolution, headers without
// frequencies, chance views): that is how the S3 path vectors are checked without allocating an arena.
//
// Thread safety: const queries may run concurrently (the chance-outcome memo is locked); the Solver must not
// iterate during a query (JobCore runs queries between batches).
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver.hpp"

namespace gs::nav {

// Seats of the spot, seat 0 = OOP (acts first postflop), 1 = IP.
struct SeatMeta {
  std::string id = "OOP", role = "OOP";
  int64_t stack = 0;             // chips behind at the spot root
  double start_committed = 0;    // chips put in before the spot root (start.committed; default pot / 2)
};
struct SpotMeta {
  std::array<SeatMeta, 2> seats;
};

// Values of one node instance in the solver's hand order (E2's value pass fills these for every node; v0.1
// E3/E7a provide only the root through RootValueSource). Chips as in nodeview.md §5 (pot share at the node).
struct InstanceValues {
  std::array<std::vector<float>, 2> ev;      // per seat, num_hands(seat); empty = unavailable
  std::array<std::vector<float>, 2> equity;  // per seat; empty = unavailable
  std::vector<float> action_ev;              // actions x num_hands(actor), action-major; empty = unavailable
};
class ValueSource {
 public:
  virtual ~ValueSource() = default;
  virtual uint32_t values_iteration() const = 0;  // 0 = no value pass yet
  virtual bool values_estimated() const { return false; }
  // Fills `out` for the node instance; false when no values exist for it.
  virtual bool values(NodeRef at, InstanceValues& out) = 0;
  // A source that fills the C5 value fields itself (the live engine's ValueEvaluator, E2: stale reads with
  // the pass's own weights, river values on demand, a value pass when the query does not allow stale
  // values, matchups). Called by node() / navigate() after the structural fields (header, present, reach,
  // strategy, seat_combos, action_combos, action_freq, action_freq_real) are set, with the solved instance
  // and the display -> solved suit permutation of the resolved path. It owns every value field of `v`
  // (ev, equity, eqr, matchups, action_ev, seat_ev / _equity / _eqr, action_ev_avg, values_iteration /
  // _stale / _estimated). false (the default): the navigator aggregates values() itself.
  virtual bool fill(NodeRef /*at*/, const std::array<uint8_t, 4>& /*suit_perm*/, const api::NodeQuery& /*q*/,
                    api::NodeView& /*v*/) {
    return false;
  }
};

// Root-only values from Solver::root_values() (cached at refresh()).
class RootValueSource final : public ValueSource {
 public:
  explicit RootValueSource(Solver& s) : solver_(&s) {}
  // One root_values() evaluation. values_iteration = `iteration` (0: the solver's iteration count, at least 1).
  void refresh(uint32_t iteration = 0);
  uint32_t values_iteration() const override { return iteration_; }
  bool values(NodeRef at, InstanceValues& out) override;
  const RootValues& root() const { return root_; }

 private:
  Solver* solver_;
  RootValues root_;
  uint32_t iteration_ = 0;
  bool have_ = false;
};

// One step of a walk.
struct Step {
  bool deal = false;
  int action = -1;               // decision steps: child index
  Card display = kNoCard;        // deal steps: the card as given (display suits)
  Card solved = kNoCard;         // deal steps: the instantiated representative
};
// A parsed path: node states from the root to the target.
struct Walk {
  std::vector<uint32_t> nodes;                    // template node per state (steps + 1)
  std::vector<int> boards;                        // board instance per state (-1 without a layout)
  std::vector<std::array<uint8_t, 4>> perms;      // display suit -> solved suit, per state
  std::vector<std::vector<Card>> display_boards;  // per state
  std::vector<std::vector<Card>> solved_boards;   // per state
  std::vector<Step> steps;
  size_t size() const { return nodes.size(); }
};

class Navigator {
 public:
  // `root_board`: the spot board (3, 4 or 5 cards, display = solved at the root). `hands` / `weights`: the
  // solve's private-hand lists (solver order) and initial weights. `use_isomorphism` must equal the solve's.
  // `solver` (optional) supplies the layout and strategies; it must be built on `tree` with the same inputs.
  Navigator(const ActionTree& tree, std::vector<Card> root_board, std::array<std::vector<Hole>, 2> hands,
            std::array<std::vector<float>, 2> weights, bool use_isomorphism, SpotMeta meta,
            const Solver* solver = nullptr);
  // Convenience: everything from a built solver.
  Navigator(const Solver& solver, std::vector<Card> root_board, bool use_isomorphism, SpotMeta meta);

  void set_value_source(ValueSource* v) { values_ = v; }  // not owned; nullptr = no values
  const SpotMeta& meta() const { return meta_; }
  const ActionTree& tree() const { return *tree_; }
  bool use_isomorphism() const { return iso_; }

  // Parses a canonical path, a Pio node id (optional "r:0" prefix) or an isolver://open link (its `path`).
  // nullopt with `err` set: kInvalidArgument (malformed; location = token or offset), kNotFound (unknown
  // action / card; location = the token).
  std::optional<Walk> walk(const std::string& any_form, api::Status& err) const;

  std::string display_path(const Walk& w, size_t upto) const;   // canonical, display suits
  std::string resolved_path(const Walk& w, size_t upto) const;  // canonical, solved suits
  std::string pio_id(const Walk& w, size_t upto) const;

  // ---- SolveBackend query slice (E3)
  struct Resolution {
    api::Status status;
    std::string display_path, resolved_path;
    std::array<uint8_t, 4> suit_perm{0, 1, 2, 3};
  };
  Resolution resolve(const std::string& path) const;
  api::LineResult line(const std::string& path) const;
  api::NodeView node(const api::NodeQuery& q, uint32_t iteration) const;
  api::NavResult navigate(const api::NodeQuery& q, uint32_t iteration) const;
  api::ChanceView chance(const std::string& path) const;
  std::string canonical_path(const std::string& any_form, api::Status& out) const;

  // Pio id <-> canonical without a solve-specific state beyond the tree (convert_path).
  std::string to_pio(const std::string& path, api::Status& out) const;

  // v0.2 (E9, gui_contracts.md §4.3-§4.4). node() / navigate() fill NodeHeader::line_freq when the query asks
  // api::kLineFreq (needs a solver; -1 in tree-only mode). outline() lists the template tree under
  // `from_path` (a template "X/B18/C/D*" or a concrete path, whose cards read as D*) in pre-order down to
  // `depth` levels (< 0: all), at most api::kOutlineMaxNodes nodes; tree only, so it works without a solver
  // (src/nav/outline.cpp).
  api::TreeOutline outline(const std::string& from_path, int32_t depth) const;

  // Per-hand helpers (exposed for tests): solver-order vector of `seat` at a state -> 1326 display order.
  void scatter(const Walk& w, size_t state, int seat, const float* solver_order, float* out1326) const;

 private:
  const ChanceOutcomes& outcomes(const Walk& w, size_t state) const;
  int child_board(const Walk& w, size_t state, Card solved) const;
  std::optional<Walk> walk_canonical(const std::string& p, api::Status& err) const;
  std::optional<Walk> walk_pio(const std::string& p, api::Status& err) const;
  bool deal(Walk& w, Card display, const std::string& tok, api::Status& err) const;
  void push_action(Walk& w, int a) const;
  api::Action make_action(uint32_t node, int a) const;
  api::NodeHeader header(const Walk& w, size_t i) const;
  // reach[s][1326] (display order) at every state of the walk, computed incrementally; needs a solver.
  void reaches(const Walk& w, std::vector<std::array<std::vector<float>, 2>>& out) const;
  // actions x 1326 average strategy of the actor at state i (display order); needs a solver.
  std::vector<float> strategy1326(const Walk& w, size_t i) const;
  std::vector<api::NodeHeader> line_headers(const Walk& w,
                                            const std::vector<std::array<std::vector<float>, 2>>& reach) const;
  void fill_node(const Walk& w, const api::NodeQuery& q, uint32_t iteration,
                 const std::vector<std::array<std::vector<float>, 2>>& reach, api::NodeView& v) const;

  const ActionTree* tree_;
  std::vector<Card> root_board_;
  std::array<std::vector<Hole>, 2> hands_;
  std::array<std::vector<float>, 2> weights_;
  std::array<HandIndexMap, 2> hidx_;
  bool iso_;
  SpotMeta meta_;
  const Solver* solver_;
  ValueSource* values_ = nullptr;
  std::vector<std::array<int32_t, 2>> street_base_;  // per node: commits at the start of its street

  mutable std::mutex memo_mu_;
  mutable std::map<std::vector<Card>, std::unique_ptr<ChanceOutcomes>> memo_;  // tree-only mode
};

// Size bucket of a bet / raise (gui_presentation.md §2): small < 40%, medium 40-80%, large 80-125%,
// overbet > 125%; all-in always kAllIn; fold / check / call kNone.
api::SizeBucket size_bucket(api::ActionKind kind, double pot_fraction);

}  // namespace gs::nav
