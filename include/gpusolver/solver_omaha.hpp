// OmahaSolver: Engine B made K-generic, the exact heads-up postflop engine for K-card hands (PLO package PL4,
// docs/design/pl4.md; plo_scope.md §4.2-§4.3).
//
// Semantics are RefSolver's (docs/design/m3.md §2, solver.hpp): postflop-solver's discounted CFR with
// alternating updates, best responses, exploitability (the mean best-response gain with rake), values. Units:
// chips; a terminal pays (starting_pot / 2 + commit) / N per unit of joint reach, N = sum of w0(i) w1(j) over
// compatible hand pairs, and a chance node scales the opponent reach by 1 / (52 - board cards - 2K)
// (hold'em's 45 / 44 at K = 2). The variant picks K and the showdown rule (Variant::kNlhe: hold'em at K = 2,
// the PV1 regression; kPlo4 / kPlo5 / kPlo6: the Omaha rule).
//
// Hands come as HandSets (ascending colex ids; hand_set.hpp), and every per-hand array uses that order.
// Boards are instantiated like TreeLayout's default provider (every card, ascending; a flop root's rivers
// turn-major), so NodeRef board indices match the hold'em engines without isomorphism.
//
// Traversal: depth first with per-depth rows (pl4.md §3.2). The children of the first chance node on each
// path run as thread-pool tasks, each summed into the parent in child order in f64, so results are bitwise
// identical for every thread count. A river root with more than one thread runs the level-synchronous river
// pass instead (pl4.md §11.4: reach top-down and values bottom-up tiled over hands, terminals in parallel),
// whose results are bitwise those of the one-thread walk. Terminals: k_fold / k_showdown
// (omaha_terminal.hpp). PL4k (docs/design/pl4k.md): with OmahaSolverOptions::batch_terminals (the default) a river
// root always runs the river pass, every river subtree of a turn / flop root runs as a one-worker river pass, and
// every terminal is evaluated through k_terminals. iterate(), best_response_values() and current_values() do not
// allocate.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/omaha_offload.hpp"
#include "gpusolver/omaha_terminal.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gpusolver/tree_layout.hpp"
#include "gpusolver/variant.hpp"

namespace gs {

struct OmahaSolverOptions {
  DcfrParams dcfr;
  // Pool participants including the caller; <= 0: default_thread_count(). Capped by the spot's parallel width
  // (the children of its first chance node; OmahaSolver::kRiverMaxThreads for a river root).
  int num_threads = 0;
  ThreadQos qos = ThreadQos::kUserInteractive;
  // PL5 (docs/design/pl5.md §3.2): a solver that only holds strategies, for browsing a saved solution. No
  // regrets, rank tables or traversal workspaces, one thread: iterate(), best_response_values(),
  // current_values(), exploitability() and root_values() throw std::logic_error. `store_rivers` false (browse
  // only) also leaves out the river nodes' rows (a No rivers file); their strategy accessors throw.
  bool browse_only = false;
  bool store_rivers = true;
  // PL4g (docs/design/pl4g.md §2.3): a terminal backend for river and turn roots (the batched river pass); empty:
  // the CPU kernels in the depth-first walk, as without PL4g. Ignored on flop roots and by browse-only solvers.
  OmahaTerminalFactory terminals;
  int offload_boards = 16;  // river boards per batch of a turn root's batched pass (>= 1)
  // PL4k (docs/design/pl4k.md §2.6, §3.5): every terminal through k_terminals, in batches (a decision node's
  // terminal children; tree- or subtree-wide in the river passes; shared reach, lanes, cached showdown order).
  // false: PL4's path and memory (one k_fold / k_showdown call per terminal, no u16 ids). Results are bitwise
  // equal either way.
  bool batch_terminals = true;
};

// What OmahaSolver allocates, by part (bytes; pl4.md §11.5). total() is what memory_bytes() reports.
struct OmahaMemory {
  size_t strategies = 0;  // regrets + cumulative strategy
  size_t workspace = 0;   // per-worker depth rows, f64 accumulators, chance slots, denominators, root reach
  size_t river_pass = 0;  // the river pass rows (river roots with more than one thread or batched terminals), the
                          // river subtree passes' rows and, with batched terminals, the river plans' tables
  size_t scratch = 0;     // terminal scratch of every worker
  size_t subsets = 0;     // SubsetIndex (ids, same-hand maps, bin masks)
  size_t ranks = 0;       // OmahaRiverRanks (rank groups per unique river board)
  size_t offload = 0;     // PL4g: the batched pass's host rows and the terminal backend's host blocks
  size_t total() const { return strategies + workspace + river_pass + scratch + subsets + ranks + offload; }
};

// PL4k: how terminals were evaluated since construction (tests and benches; OmahaSolver::terminal_counts).
struct OmahaTerminalCounts {
  uint64_t single = 0;          // k_fold / k_showdown calls (batch_terminals = false)
  uint64_t batches = 0;         // k_terminals calls
  uint64_t batched = 0;         // terminals in them
  uint64_t river_passes = 0;    // river passes of a river root (one per traversal)
  uint64_t subtree_passes = 0;  // river subtree passes of a turn / flop root (one per subtree instance)
};

// Per-hand root values (as RootValues without equities).
struct OmahaRootValues {
  std::array<std::vector<float>, 2> ev;  // per hand, chips (0 for hands with no compatible opponent hand)
  std::array<double, 2> game_value{};    // weighted average EV per player
};

// PL6w (docs/design/pl6.md §10.3): per-hand values of the average profile at one node instance.
struct OmahaNodeValues {
  // ev[s][i]: chips hand i of seat s expects to win from the pot as it stands at the node (nodeview.md §5;
  // after rake), 0 where no compatible opponent hand has reach. matchups[s][i]: that compatible opponent
  // reach.
  std::array<std::vector<float>, 2> ev, matchups;
  std::vector<float> action_ev;  // the actor's, actions x hands (action-major); empty unless asked
};

class OmahaSolver {
 public:
  // Most pool participants a river root uses (its parallel width; the river pass scales with terminals and
  // hand tiles, so this is only a sanity cap).
  static constexpr int kRiverMaxThreads = 256;

  // `tree` must outlive the solver. `board`: the initial street's cards (3, 4 or 5). `hands[p]`: player p's hands
  // (k = hole_cards(variant)), none touching the board. Throws std::invalid_argument on inconsistent inputs.
  OmahaSolver(const ActionTree& tree, std::vector<Card> board, std::array<HandSet, 2> hands, Variant variant,
              OmahaSolverOptions opts = {});
  OmahaSolver(ActionTree&&, std::vector<Card>, std::array<HandSet, 2>, Variant, OmahaSolverOptions = {}) = delete;
  ~OmahaSolver();
  OmahaSolver(const OmahaSolver&) = delete;
  OmahaSolver& operator=(const OmahaSolver&) = delete;

  // ---- Solving ----
  void iterate(int n = 1);
  uint32_t iterations() const { return iteration_; }

  // ---- Evaluation of the average strategy profile (Solver's definitions) ----
  std::array<double, 2> best_response_values();
  std::array<double, 2> current_values();
  double exploitability();
  double exploitability_pct();
  OmahaRootValues root_values();
  // PL6w (pl6.md §10.3): values at node instance `at` (a decision, chance or terminal node; `at.board` an
  // instance of the node's street) for both seats' reach there (over this solver's hands; 0 for hands
  // touching the board): one average-profile walk of the node's subtree per seat (each child separately for
  // the actor when `action_ev`). At the root with the initial weights this is root_values(). Same rules as
  // root_values() (not concurrently with iterate(); throws std::logic_error on a browse-only solver).
  OmahaNodeValues node_values(NodeRef at, const std::array<std::vector<float>, 2>& reach,
                              bool action_ev = false);
  // PL6w: showdown equity of seat `trav`'s hands at node instance `at` against the opponent's reach there,
  // over every distinct river board below it, all equally likely, ties half: (sum_b (win - lose)_b + all_b) /
  // (2 sum_b all_b) in f64, 0 where no compatible opponent hand has reach (and for hands touching the node's
  // board). The same bits for every thread count. Empty when the solver has no rank tables (browse-only, or a
  // tree without showdowns).
  std::vector<float> node_equity(NodeRef at, int trav, const std::vector<float>& opp_reach);
  // The distinct river boards below node instance (s, b) (rank-table ids), ascending; empty without rank
  // tables.
  std::vector<int> rivers_below(Street s, int b) const;

  // ---- Spot ----
  const ActionTree& tree() const { return *tree_; }
  Variant variant() const { return variant_; }
  const HandSet& hands(int p) const { return hands_[p]; }
  int num_hands(int p) const { return hands_[p].size(); }
  double num_combinations() const { return num_combinations_; }
  // The joint mass of two reach vectors (over this solver's hands of seat 0 and seat 1): the sum of r0[i] x r1[j]
  // over the pairs of hands without a common card (inclusion-exclusion over the subset index, as the
  // constructor's compatible weights). num_combinations() is this at the initial weights. Line frequencies.
  double joint_reach_mass(const std::vector<float>& r0, const std::vector<float>& r1) const;
  const std::vector<Card>& root_board() const { return root_board_; }
  int num_boards(Street s) const { return int(boards_[street_index(s)].size()); }
  const BoardInstance& board(Street s, int b) const { return boards_[street_index(s)][size_t(b)]; }
  std::pair<int, int> child_boards(Street s, int b) const;
  // Every decision node instance, in node-id then board order.
  std::vector<NodeRef> decision_instances() const;

  // ---- Strategies (num_actions x num_hands(actor), action-major; Solver's semantics) ----
  void average_strategy(NodeRef at, float* out) const;
  std::vector<float> average_strategy(NodeRef at) const;
  void current_strategy(NodeRef at, float* out) const;
  void set_average_strategy(NodeRef at, const float* strategy);

  // ---- Memory and threads ----
  size_t strategy_bytes() const;  // regrets + cumulative strategy
  size_t memory_bytes() const;    // everything of note: strategies, workspaces, terminal tables
  OmahaMemory memory() const;     // memory_bytes() by part
  int num_threads() const;
  void set_num_threads(int n);
  // Strategy bytes of a spot before building it (8 B x sum of action instances x padded hands; no isomorphism).
  static size_t estimate_strategy_bytes(const ActionTree& tree, std::array<int, 2> num_hands);
  // memory() of a spot before building it (pl4.md §11.5), with `threads` as OmahaSolverOptions::num_threads.
  // `num_bins`: SubsetIndex::count_bins of the hand sets (then the estimate is exact), or 0 for the upper
  // bound min(sum over 1 <= s < K of C(52 - board, s), M x (n0 + n1)) + 1 (the solver numbers only subsets
  // that occur).
  // `batch_terminals`: OmahaSolverOptions::batch_terminals (the terminal scratch differs).
  static OmahaMemory estimate_memory(const ActionTree& tree, std::array<int, 2> num_hands, int k, int threads,
                                     uint32_t num_bins = 0, bool batch_terminals = true);
  // memory() after set_num_threads(threads) (estimate_memory with this solver's hands and subset bins:
  // exact).
  OmahaMemory memory_at_threads(int threads) const;
  // Whether a traversal runs the river pass (a river root with more than one thread, or with batched terminals).
  bool river_pass() const;
  // PL4g: the terminal backend (null without OmahaSolverOptions::terminals, on flop roots, browse-only).
  OmahaTerminalBackend* offload() const { return offload_.get(); }
  // PL4g: estimate_memory for a solver with a terminal backend (pl4g.md §3.4): unbatched terminals (PL4k's
  // batching steps aside), no river-pass rows and no parallel chance slots, plus `offload` = the batched
  // pass's host rows with `offload_boards` boards per batch (the solver's decision, strategy and denominator
  // rows, the task list and the backend's two row blocks; what a backend holds beyond its row blocks, such as
  // the CPU backend's per-thread scratch or the CUDA backend's pinned task copy, is not counted). Flop roots:
  // estimate_memory (the factory is ignored there).
  static OmahaMemory estimate_offload_memory(const ActionTree& tree, std::array<int, 2> num_hands, int k,
                                             int threads, uint32_t num_bins = 0, int offload_boards = 16);
  // PL4k: the terminal evaluations so far, summed over workers (call between traversals).
  OmahaTerminalCounts terminal_counts() const;
  // PL5: memory() of a browse-only solver before building it (cumulative-strategy rows of the stored streets and
  // the subset index, with estimate_memory's bin bound).
  static size_t estimate_browse_bytes(const ActionTree& tree, std::array<int, 2> num_hands, int k,
                                      bool store_rivers);
  bool browse_only() const { return opts_.browse_only; }
  // Whether node `node`'s strategy rows exist (false for river nodes of a solver without river rows).
  bool stores(uint32_t node) const;
  // PL6w: the card-removal bins of both hand lists (every solver has them, browse-only ones too).
  const SubsetIndex& subsets() const { return *subsets_; }

  // Tests: the raw rows (num_actions x row_stride(actor) floats) and the stride.
  const float* regret_row(NodeRef at) const;
  const float* cum_row(NodeRef at) const;
  int row_stride(int p) const { return stride_[p]; }

 private:
  enum class Mode { kTrain, kAverage, kBestResponse };
  struct Worker;
  template <Mode M>
  void walk(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w, bool top);
  template <Mode M>
  void decision(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w, bool top);
  template <Mode M>
  void chance(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w, bool top);
  void terminal(uint32_t node, int board, int trav, const float* reach, float* out, Worker& w);
  // PL4k: terminals of one board instance (street s) for traverser trav as one k_terminals batch: a decision
  // node's terminal children, a (sub)tree-wide batch of a river pass, or one all-in runout showdown. Every batched
  // terminal evaluation goes through here (pl4k.md §2.6: the seam for a GPU backend).
  void terminal_batch(Street s, int board, int trav, std::span<const TerminalTask> tasks, Worker& w);
  // PL4k: whether this solver batches its terminals (pl4k.md §2.6). Not with PL4g's offload (offloads_): its
  // batched pass replaces the river passes, and its turn folds go through terminal().
  bool batching() const { return opts_.batch_terminals && !opts_.browse_only && !offloads_; }
  void run(Mode m, int trav);
  template <Mode M>
  void run_river_pass(int trav);
  struct RiverPlan;
  template <Mode M>
  void river_phases(const RiverPlan& rp, int board, int trav, const float* root_reach, float* root_out, float* buf,
                    Worker* single);
  size_t offset(uint32_t node, int board) const;
  CardMask board_mask(Street s, int b) const;
  void make_workers(int threads);

  const ActionTree* tree_;
  Variant variant_;
  OmahaSolverOptions opts_;
  // PL4g's condition for building a terminal backend (OmahaSolverOptions::terminals on a river or turn root,
  // not browse-only), from the options: batching() needs it before make_offload() runs.
  bool offloads_ = false;
  std::vector<Card> root_board_;
  std::array<HandSet, 2> hands_;
  std::array<int, 2> stride_{};
  int max_hands_ = 0, row_ = 0;  // row_: floats per workspace row (padded max hands)

  std::array<std::vector<BoardInstance>, kNumStreets> boards_;
  std::array<std::vector<uint32_t>, kNumStreets> child_begin_;
  std::vector<int32_t> river_unique_;  // river instance -> board of ranks_
  std::unique_ptr<SubsetIndex> subsets_;
  std::unique_ptr<OmahaRiverRanks> ranks_;

  std::vector<size_t> node_offset_;  // decision node -> float offset of its board 0 in regret_ / cum_
  std::vector<float> regret_, cum_;

  // Payoffs per terminal (SpotData's): payoff_[trav][node] / N, rake_pay_[node] (showdowns, raked trees).
  std::array<std::vector<double>, 2> payoff_;
  std::vector<double> rake_pay_;
  double num_combinations_ = 0;
  std::array<std::vector<double>, 2> compat_;  // [p][i]: compatible opponent initial weight

  // Depth layout of the workspace (rows per depth) and the first chance depth.
  std::vector<int> depth_actions_;  // max children at each depth (decisions), 1 at chance depths
  int first_chance_depth_ = -1;
  int par_width_ = 1;
  std::vector<std::unique_ptr<Worker>> workers_;
  std::unique_ptr<ThreadPool> pool_;
  std::vector<float> slots_;  // per-child cfv rows of a parallel chance node

  // The river pass (pl4.md §11.4): node order, row slots, terminals; rows allocated with more than one
  // thread. PL4k: also each river subtree of a turn / flop root. Per-node tables are indexed by the node's
  // position in `order` (a plan of a subtree stores only its own nodes; plan_pos_ maps node ids).
  struct RiverPlan {
    std::vector<uint32_t> order;                  // decision and terminal nodes in pre-order
    std::array<std::vector<int32_t>, 2> reach;    // [trav][pos]: reach row (opponent hands)
    std::vector<int32_t> out;                     // [pos]: output row (-1 for the root: root_cfv_)
    std::vector<uint32_t> terminals;              // showdowns first, then folds
    // PL4k (pl4k.md §3.5): phase 2's terminal batches per traverser, by reach row across the whole tree: batch b
    // is batch_kids[t][batch_begin[t][b] .. batch_begin[t][b + 1]) (plan_river_batches, per thread count), and
    // the most reach rows / showdown-carrying rows in one batch (the lanes a worker's scratch needs).
    std::array<std::vector<uint32_t>, 2> batch_begin, batch_kids;
    int batch_lanes = 0, batch_sd_lanes = 0;
    int reach_rows = 0, out_rows = 0, max_k = 1;  // rows: max over trav / non-root nodes / max actions
    size_t rows() const { return size_t(reach_rows + out_rows + max_k + 1); }  // + sigma rows + denominators
    size_t table_bytes() const;                   // the tables above (PL4k: counted with batched terminals)
  };
  // `pos` (tree.size() entries): receives the position of each node of the subtree in the plan's order.
  static RiverPlan make_river_plan(const ActionTree& tree, uint32_t root, std::vector<int32_t>& pos);
  static void plan_river_batches(const ActionTree& tree, int k, RiverPlan& plan, int threads);
  void reserve_scratch(Worker& w) const;               // PL4k: a worker's batched terminal scratch
  RiverPlan rp_;
  std::vector<int32_t> plan_pos_;  // [node]: position in its plan's order (rp_ or its subtree's plan)
  // PL4k: plans of the river subtrees of a turn / flop root (batched terminals), by subtree root node.
  std::vector<RiverPlan> sub_plans_;
  std::vector<int32_t> sub_plan_of_;
  std::vector<float> rp_buf_;
  uint64_t river_passes_ = 0;  // PL4k: terminal_counts()

  // PL4g: the batched river pass (solver_omaha_offload.cpp; pl4g.md §3.2).
  struct OffloadPlan;
  struct OffloadState;
  std::unique_ptr<OmahaTerminalBackend> offload_;
  std::unique_ptr<OffloadState> ofs_;
  void make_offload();
  size_t offload_bytes() const;
  // The plans of a river or turn root (plan_of: [node] plan of a river-deal chance node's child subtree, or of the
  // root (0)) and the batched pass's host rows at their largest (floats; tasks in tasks).
  struct OffloadRows {
    size_t reach = 0, out = 0, dec = 0, sigma = 0, denom = 0, tasks = 0;
  };
  static void make_offload_plans(const ActionTree& tree, std::vector<OffloadPlan>& plans,
                                 std::vector<int32_t>& plan_of);
  static OffloadRows offload_rows(const std::vector<OffloadPlan>& plans, bool river_root, size_t row, int batch);
  template <Mode M>
  void offload_river_root(int trav);
  template <Mode M>
  void offload_chance(uint32_t node, int board, int trav, const float* cr, double* acc);
  template <Mode M>
  void offload_batch(const OffloadPlan& plan, int trav, int b0, int nb, const float* root_reach);
  void offload_terminal(uint32_t node, int board, int trav, const float* reach, float* out);

  DiscountFactors df_;
  uint32_t iteration_ = 0;
  std::array<std::vector<float>, 2> root_cfv_;
};

}  // namespace gs
