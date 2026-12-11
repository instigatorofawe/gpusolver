// PL5: river subgames of a No rivers PLO solution, re-solved on demand (docs/design/pl5.md §3.4).
//
// A No rivers file stores the flop and turn strategies only. When a query reaches a river node, the river subgame
// below that turn -> river deal is solved again: the template's subtree re-rooted at the river (starting pot = the
// pot at the deal, stacks and commitments less what was committed before it; payoffs and rake are unchanged by
// the shift), both seats' ranges = their reach at the river root, OmahaSolver on the river board until the
// subgame's exploitability reaches the target or the iteration cap. Deterministic for every thread count
// (OmahaSolver is, and the stopping rule reads its exploitability). The training solver (regrets, workspaces,
// rank tables, its thread pool) lives only for the solve: the subgame keeps the average strategies of its
// decisions and the ranges.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs::session {

// The template's subtree below river root `root` (the child of a turn -> river chance node), as its own tree:
// initial street river, starting_pot = the pot at `root`, effective_stack less the commitment at `root`,
// commitments shifted by it, the rest of the config unchanged. `node_map[full id]` = the subtree's id, or -1.
// Throws std::invalid_argument when `root` is not a river decision below a chance node.
ActionTree river_subtree(const ActionTree& tree, uint32_t root, std::vector<int32_t>& node_map);

struct ResolveParams {
  double target_pct = 0.3;     // exploitability, % of the river pot
  int max_iterations = 500;
  int check_every = 50;        // iterations between exploitability checks
  int threads = 0;             // 0 = all cores
  ThreadQos qos = ThreadQos::kUserInitiated;
  // Tests: called on the solving thread after each batch with the iterations so far.
  std::function<void(uint32_t)> on_batch;
};

struct RiverSubgame {
  std::unique_ptr<ActionTree> tree;
  std::vector<int32_t> node_map;              // full tree id -> subtree id (-1 outside)
  // The subgame's hands of each seat (ascending ids, a subsequence of the full solver's) and their weights (the
  // reach at the river root). Empty when unreachable.
  std::array<std::vector<int32_t>, 2> to_full;  // subgame hand position -> the full solver's hand position
  std::array<std::vector<float>, 2> weights;
  // Per subtree node: the average strategy at the end of the solve (action-major, k x subgame hands of the actor);
  // empty for terminals. Empty altogether when unreachable (a seat has no hand reaching the river, or no hand
  // pair can meet).
  std::vector<std::vector<float>> avg;
  uint32_t iterations = 0;
  double exploitability_pct = 0;              // of the river pot, at the end
  bool solved() const { return !avg.empty(); }
  // The strategy of full-tree river decision `node` over the full solver's hands of the actor (action-major,
  // k x full_hands): the subgame's for its hands, 1 / k for the others (their reach is 0 there).
  std::vector<float> strategy(const ActionTree& full_tree, uint32_t node, int full_hands) const;
  size_t memory_bytes() const;
};

// Solves river subgame (`root`, river board `cards`) of `full` given both seats' reach at `root` (over the full
// solver's hands; 0 for hands touching the river board). Never throws for an unreachable subgame (not solved()).
std::shared_ptr<const RiverSubgame> resolve_river(const OmahaSolver& full, const ActionTree& tree, uint32_t root,
                                                  const std::vector<Card>& cards,
                                                  const std::array<std::vector<float>, 2>& reach,
                                                  const ResolveParams& params);

// PL6w (docs/design/pl6.md §10.3): values of a browse-only solution at river nodes. A training-capable solver
// over the river subtree of `root` (a river decision below a deal: river_subtree; or node 0 of a river-root
// tree: the whole tree), over the hands with reach > 0 at `root` (weights = that reach), every decision's
// average strategy set from the solution. Its walks give the EVs a browse-only solver cannot (same units: the
// shifted tree keeps the pot, the commitments relative to the river root and the rake).
struct RiverEval {
  std::unique_ptr<ActionTree> owned;  // the subtree (null for a river-root tree: `tree` is the full one)
  const ActionTree* tree = nullptr;
  std::vector<int32_t> node_map;                // full tree id -> subtree id (-1 outside)
  std::array<std::vector<int32_t>, 2> to_full;  // subtree hand position -> the full solver's
  std::array<int, 2> full_hands{};
  std::unique_ptr<OmahaSolver> solver;  // null when unreachable (no hand pair can meet)
  // Values at full-tree river node `node` (in the subtree) for both seats' reach there over the full solver's
  // hands; per-hand results over the full hands (0 for hands outside the subtree's lists).
  OmahaNodeValues values(uint32_t node, const std::array<std::vector<float>, 2>& reach, bool action_ev);
  std::vector<float> equity(uint32_t node, int trav, const std::vector<float>& opp_reach);
  size_t memory_bytes() const;
};

// `strategy(full_node)`: the average strategy of a full-tree decision of the subtree, actions x full hands of
// the actor (action-major). Throws std::invalid_argument for a `root` that is neither (river_subtree's
// message).
std::unique_ptr<RiverEval> river_eval(const OmahaSolver& full, const ActionTree& tree, uint32_t root,
                                      const std::vector<Card>& cards,
                                      const std::array<std::vector<float>, 2>& reach,
                                      const std::function<std::vector<float>(uint32_t)>& strategy,
                                      int threads, ThreadQos qos);

// PL6w (pl6.md §10.3): river values of a browse-only solution that need no solver, from one board's rank
// table (river_ranks: over the full solver's hand lists) and the terminal kernels. river_equity: seat
// `trav`'s showdown equity against the opponent's reach `opp_reach` (full hands), ties half, 0 without a
// compatible opponent hand: omaha_query_data's formula. showdown_values: EV and matchups of both seats at
// river showdown `node` (OmahaNodeValues' units, rake as the solver pays it), for a showdown with no river
// decision on its line (an all-in before the river), which no river subtree contains.
std::unique_ptr<OmahaRiverRanks> river_ranks(const OmahaSolver& full, const std::vector<Card>& board);
std::vector<float> river_equity(const OmahaSolver& full, const OmahaRiverRanks& ranks, int trav,
                                const std::vector<float>& opp_reach);
OmahaNodeValues showdown_values(const OmahaSolver& full, const ActionTree& tree, uint32_t node,
                                const OmahaRiverRanks& ranks, const std::array<std::vector<float>, 2>& reach);

}  // namespace gs::session
