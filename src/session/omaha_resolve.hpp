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

}  // namespace gs::session
