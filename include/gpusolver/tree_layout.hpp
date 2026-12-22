// Template x board instantiation and arena layout (PLAN §4.1).
//
// Each ActionTree node is a template; its instances are the boards of its street:
//   initial street: 1 board; next street: one board per dealt card; river after a flop root: one board per
//   (turn, river) pair, ordered turn-major. Boards come from a ChanceProvider (default: every card).
//
// Arrays (one arena, one page-aligned region per kind, every row 64-byte aligned):
//   kRegret, kCumStrategy : decision nodes, [node][board][action][hand_padded(actor)]   (StorageType)
//   kScratch              : every node,     [node][board][row][hand_padded(max)]         (fp32)
// Hands are padded so each row is a multiple of 64 bytes (16 floats). Scratch rows per board (use
// reach_row() / cfv_row() rather than hardcoding them):
//   decision 1 (reach, overwritten by cfv bottom-up; LayoutOptions::decision_scratch_rows for more),
//   chance 2 (reach, cfv accumulator: the cfv of a chance node is summed over children / chunks while its
//   reach is still needed), fold 1 off the river, river fold 2 (reach, kernel output: the fold kernel reads
//   reach[same_hand[i]] while other threads write outputs, so it cannot run in place), showdown 1 (the
//   showdown kernel consumes the whole reach row before its first write, so it runs in place).
// Non-river folds evaluated in place on the CPU have the same hazard as the fold kernel: out[i] (traverser
// index) overwrites reach[i] (opponent index), and reach[same_hand[i]] may already be overwritten because
// the two hand lists differ. Such a CPU fold must first stage the reach row (a per-thread
// std::array<float, kNumCombos> copy, or a first pass gathering the totals and reach[same_hand[i]]).
//
// Valid entries: a row holding reach is valid on [0, num_hands(opponent)), a row holding cfv on
// [0, num_hands(traverser)). The rest of the padded row is unspecified: e.g. after an in-place showdown with
// n_opp > n_trav, entries [n_trav, n_opp) of the cfv row still hold the opponent's reach. Consumers must map
// exactly num_hands(player) entries (not scratch_stride() or strategy_stride()) or mask the tail.
//
// Pipelining by chunks (PLAN §4.3): the boards of the first chance street (turn cards for a flop solve)
// are split into chunks of LayoutOptions::chunk_size; deeper boards follow their parent's chunk. Each
// (kind, street, chunk) is one contiguous block laid out [node][board_in_chunk][...], so a chunk's river
// terminals of one kind form a [terminal][board][stride] block that one kernel dispatch covers
// (TerminalBatch). With one chunk this is exactly [node][board][...].
//
// Node ids are already in layout order (street, group, depth): each level is a contiguous id range and
// so a contiguous memory range inside each block.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/chance.hpp"

namespace gs {

enum class StorageType : uint8_t { kF32, kF16, kBF16 };
constexpr size_t storage_bytes(StorageType t) { return t == StorageType::kF32 ? 4 : 2; }

enum class ArrayKind : uint8_t { kRegret = 0, kCumStrategy = 1, kScratch = 2 };
inline constexpr int kNumArrayKinds = 3;

// Elements per hand row so that a row is a multiple of kRowAlign bytes.
constexpr int padded_hands(int n, size_t elem_bytes) {
  return int(round_up(size_t(n), kRowAlign / elem_bytes));
}

// Terminals per GPU threadgroup (terminal_eval.metal `_l4` kernels): the default lane padding of river
// terminal groups (LayoutOptions::terminal_lanes).
inline constexpr int kTerminalLanes = 4;
inline constexpr uint32_t kNoNode = 0xFFFFFFFFu;

struct LayoutOptions {
  StorageType strategy_type = StorageType::kF32;  // regrets and cumulative strategy
  int chunk_size = 0;                             // first-chance boards per chunk; 0 = a single chunk
  // Scratch pooling: if > 0 and fewer than the number of chunks, chunks share `scratch_ring` scratch slots
  // (chunk c uses slot c % scratch_ring) for every street below the initial one. Valid when at most
  // `scratch_ring` chunks are in flight (e.g. 3 for the CPU/GPU pipeline of PLAN §4.3). Regrets and
  // cumulative strategy are never pooled. 0 = every chunk has its own scratch.
  int scratch_ring = 0;
  int decision_scratch_rows = 1;  // e.g. 2 to also keep the traverser's own reach
  bool use_isomorphism = false;   // forwarded to the ChanceProvider
  // River fold / showdown groups are padded to a multiple of this many terminals (zero rows). 4 matches the
  // GPU `_l4` kernels; 8 matches the 8-lane CPU NEON kernel (and is also a multiple of 4).
  int terminal_lanes = kTerminalLanes;
  // false: river nodes get no kScratch rows (node_bytes(kScratch, river node) == 0, no terminal batches,
  // offset(kScratch, ...) of a river node is meaningless). For backends that keep river reach / cfv rows in
  // per-thread workspaces (the M4 CPU backend, docs/design/m4.md); regrets and cumulative strategy are
  // unchanged.
  bool river_scratch = true;
  // true: no kRegret region (region_bytes(kRegret) == 0); offset(kRegret, ...) aliases the cumulative strategy
  // of the same instance. For solvers that never train (a loaded solution browsed through its average
  // strategies, gsol_format.md / gui.md §3.7): about half of the strategy bytes. Training on such a layout
  // would read cumulative strategies as regrets, so a backend must refuse to iterate.
  bool alias_regrets = false;
  // true: kCumStrategy holds the normalized average strategy as u16 fractions of 65535, without the last
  // action's row (it is 65535 minus the others, at least 0): num_actions - 1 rows of average_stride(actor)
  // elements, about a third of the f32 bytes. Not with alias_regrets.
  bool compact_average = false;
  // CpuSolverOptions::compact_river: the rows of a river instance are packed at the start of its block, for
  // the board's own hand list, which only the engine knows. Offsets and sizes do not change.
  bool compact_river = false;
  // true: kRegret holds IEEE half floats, in units of a scale per node that only the engine knows:
  // num_actions rows of regret_stride(actor) elements. Not with alias_regrets.
  bool half_regrets = false;
};

// Scratch rows per board for node `n` (see file comment).
int scratch_rows(const TreeNode& n, int decision_rows = 1);
// Row (within a node instance's scratch) that holds the node's reach: always 0.
constexpr int reach_row(const TreeNode&) { return 0; }
// Row that holds the node's cfv after its bottom-up step: 1 for chance nodes and river folds, else 0
// (in place over the reach).
constexpr int cfv_row(const TreeNode& n) {
  return n.kind == NodeKind::kChance || (n.kind == NodeKind::kFold && n.street == Street::kRiver) ? 1 : 0;
}

struct MemoryEstimate {
  std::array<size_t, kNumArrayKinds> bytes{};  // per region, page-rounded
  size_t total_bytes = 0;                      // arena size
  std::array<size_t, 4> scratch_by_kind{};     // scratch bytes by NodeKind (unrounded)
  std::array<int64_t, 4> instances{};          // node instances (node x board) by NodeKind
  int64_t river_fold_items = 0;                // (river fold terminal, board) items, incl. lane padding
  int64_t river_showdown_items = 0;
  int scratch_stride = 0;                // floats per scratch row
  std::array<int, 2> strategy_stride{};  // elements per strategy row, per actor
  size_t unpadded_strategy_bytes = 0;    // regrets + cum. strategy with unpadded rows
};

// Bytes of every region without building boards or allocating anything. `boards_per_street[s]` is the
// number of boards of street s (ignored for streets without nodes).
// With a pooled scratch ring, the ring slots of streets two or more below the initial one (the river of a
// flop solve) are sized as chunk_size * `max_children`, where `max_children` bounds the boards dealt below
// one board of the previous street; 0 = 52 - cards on that board (48 rivers per turn card). That is exact
// for the default provider and an upper bound for any other (with isomorphism the largest chunk sets the
// slot), so the estimate is exact for the default provider and never below TreeLayout::memory() otherwise.
MemoryEstimate estimate_memory(const ActionTree& tree, std::array<int, 2> num_hands,
                               std::array<int64_t, kNumStreets> boards_per_street,
                               const LayoutOptions& opts = {}, int max_children = 0);

// Board counts without isomorphism: flop root {1, 49, 49 * 48}, turn root {0, 1, 48}, river root {0, 0, 1}.
std::array<int64_t, kNumStreets> default_board_counts(Street initial);

struct BoardInstance {
  std::array<Card, 5> cards{kNoCard, kNoCard, kNoCard, kNoCard, kNoCard};
  uint8_t num_cards = 0;
  int32_t parent = -1;  // board index on the previous street (-1 on the initial street)
};

// Level of the level-synchronous schedule: nodes [begin, end) share street, group and depth.
struct NodeRange {
  Street street;
  int group;  // node_group(): 0 decision/chance, 1 fold, 2 showdown
  int depth;
  uint32_t begin, end;
};

// All river terminals of one kind (identical in every chunk): slot t of every batch of this kind is
// nodes[t], with payoff[traverser][t]. Upload once per kind.
struct TerminalGroup {
  NodeKind kind = NodeKind::kShowdown;       // kFold (both folders) or kShowdown
  uint32_t n_terminals = 0;                  // padded to a multiple of LayoutOptions::terminal_lanes
  uint32_t n_real = 0;                       // real terminals; slots [n_real, n_terminals) are zero padding
  std::vector<uint32_t> nodes;               // node per slot (kNoNode for padding)
  std::array<std::vector<float>, 2> payoff;  // [traverser][slot] chips; 0 for padding
};

// One GPU dispatch worth of river terminals: every terminal of one kind x every board of one chunk.
// Addressing matches terminal_eval.metal (TerminalParams): the reach row of (slot t, board b) is
//   arena + reach_offset + (t * n_boards + b) * row_stride * 4 bytes
// and its output row is the same expression with out_offset. Row b of the batch is river instance
// board_offset + b; the kernels look up its table board as board_index[board_offset + b], so either build the
// tables over unique_river_boards() and pass river_board_index() (one table per unique board), or build them
// over river_instance_boards() and pass the identity (see docs/design/kernels.md). Slots, nodes and payoffs:
// TreeLayout::terminal_group(kind).
struct TerminalBatch {
  NodeKind kind = NodeKind::kShowdown;  // kFold (both folders) or kShowdown
  int chunk = 0;
  uint32_t n_terminals = 0;   // == terminal_group(kind).n_terminals
  uint32_t n_real = 0;        // == terminal_group(kind).n_real
  uint32_t n_boards = 0;      // TerminalParams::n_boards
  uint32_t board_offset = 0;  // TerminalParams::board_offset (river board index of the chunk's first board)
  uint32_t row_stride = 0;    // floats; TerminalParams::opp_stride == trav_stride
  size_t reach_offset = 0;    // arena byte offset
  size_t out_offset = 0;      // == reach_offset for showdowns (in place)
};

class TreeLayout {
 public:
  // `board`: the initial street's cards (3, 4 or 5). `hands[p]`: player p's private hands in solver order.
  // Hands must be distinct and must not overlap `board`. `tree` must outlive the layout (a temporary is
  // rejected at compile time). Throws std::invalid_argument on inconsistent inputs.
  TreeLayout(const ActionTree& tree, std::vector<Card> board, std::array<std::vector<Hole>, 2> hands,
             LayoutOptions opts = {}, ChanceProvider provider = all_card_outcomes,
             std::array<std::vector<float>, 2> weights = {});
  TreeLayout(ActionTree&&, std::vector<Card>, std::array<std::vector<Hole>, 2>, LayoutOptions = {},
             ChanceProvider = all_card_outcomes, std::array<std::vector<float>, 2> = {}) = delete;

  const ActionTree& tree() const { return *tree_; }
  const LayoutOptions& options() const { return opts_; }
  const std::vector<Hole>& hands(int p) const { return hands_[p]; }
  int num_hands(int p) const { return int(hands_[p].size()); }
  int strategy_stride(int p) const { return strategy_stride_[p]; }  // elements per action row
  // LayoutOptions::compact_average: u16 elements per action row of kCumStrategy.
  int average_stride(int p) const { return padded_hands(num_hands(p), sizeof(uint16_t)); }
  // LayoutOptions::half_regrets: 2-byte elements per action row of kRegret.
  int regret_stride(int p) const { return padded_hands(num_hands(p), sizeof(uint16_t)); }
  int scratch_stride() const { return scratch_stride_; }            // floats per scratch row

  // ---- Boards ----
  int num_boards(Street s) const { return int(boards_[street_index(s)].size()); }
  const BoardInstance& board(Street s, int b) const { return boards_[street_index(s)][b]; }
  int parent_board(Street s, int b) const { return boards_[street_index(s)][b].parent; }
  // Boards of street s+1 dealt below board b of street s: [first, second).
  std::pair<int, int> child_boards(Street s, int b) const {
    const auto& cb = child_begin_[street_index(s)];
    return {int(cb[b]), int(cb[b + 1])};
  }
  // Provider output for board b of street s (cards dealt into street s+1, plus isomorphic children).
  const ChanceOutcomes& outcomes(Street s, int b) const { return outcomes_[street_index(s)][b]; }

  // River boards: instance b (ordered) -> unique 5-card board (first-appearance order).
  const std::vector<std::array<Card, 5>>& unique_river_boards() const { return unique_river_; }
  int river_unique_index(int b) const { return int(river_unique_[b]); }
  // 5-card board per river instance, in instance order (for a RiverTerminalIndex indexed like batches).
  std::vector<std::array<Card, 5>> river_instance_boards() const;
  // river_unique_index() of every river instance as a flat ushort array: the kernels' board_index buffer
  // for tables built over unique_river_boards().
  std::vector<uint16_t> river_board_index() const;

  // ---- Chunks ----
  int num_chunks() const { return num_chunks_; }
  // Chunk c's boards on street s are [chunk_begin(s, c), chunk_begin(s, c + 1)). Streets at or before the
  // initial street have a single chunk 0.
  int num_chunks(Street s) const { return int(chunk_begin_[street_index(s)].size()) - 1; }
  int chunk_begin(Street s, int c) const { return int(chunk_begin_[street_index(s)][c]); }
  int chunk_of(Street s, int b) const { return int(chunk_of_[street_index(s)][b]); }
  // True if street s's scratch is pooled: chunks c and c + scratch_ring share memory.
  bool scratch_pooled(Street s) const { return scratch_pooled_[street_index(s)]; }

  // ---- Arena ----
  size_t arena_bytes() const { return mem_.total_bytes; }
  size_t region_offset(ArrayKind k) const { return region_offset_[int(k)]; }
  size_t region_bytes(ArrayKind k) const { return mem_.bytes[int(k)]; }
  // Bytes of one node instance (one board) in array k; 0 if the node has no such array.
  size_t node_bytes(ArrayKind k, uint32_t node) const { return bpb_[int(k)][node]; }
  // Byte offset of (node, board) in array k. For kRegret / kCumStrategy the instance holds
  // num_actions rows of strategy_stride(actor) elements (kCumStrategy with compact_average: see there); for
  // kScratch, scratch_rows rows of scratch_stride() floats.
  size_t offset(ArrayKind k, uint32_t node, int board) const {
    const int s = street_index(tree_->node(node).street);
    const uint32_t c = chunk_of_[s][board];
    const uint32_t b0 = chunk_begin_[s][c], nb = chunk_begin_[s][c + 1] - b0;
    return chunk_base_[int(k)][s][c] + prefix_[int(k)][node] * nb + size_t(board - b0) * bpb_[int(k)][node];
  }
  // Scratch rows of (node, board) holding its reach / its cfv (see reach_row(), cfv_row()).
  size_t reach_offset(uint32_t node, int board) const {
    return offset(ArrayKind::kScratch, node, board) +
           size_t(reach_row(tree_->node(node))) * size_t(scratch_stride_) * sizeof(float);
  }
  size_t cfv_offset(uint32_t node, int board) const {
    return offset(ArrayKind::kScratch, node, board) +
           size_t(cfv_row(tree_->node(node))) * size_t(scratch_stride_) * sizeof(float);
  }
  // A node's instances inside one chunk: board b of the chunk is at offset + (b - board_begin) * stride.
  struct Block {
    size_t offset;
    int board_begin, num_boards;
    size_t board_stride;
  };
  Block block(ArrayKind k, uint32_t node, int chunk) const;

  const MemoryEstimate& memory() const { return mem_; }

  // ---- Schedule ----
  // Levels ordered by (depth, street, group). Top-down passes walk them forward, bottom-up backward.
  const std::vector<NodeRange>& levels() const { return levels_; }
  // River terminal batches, ordered by chunk, then fold before showdown.
  const std::vector<TerminalBatch>& terminal_batches() const { return batches_; }
  // River terminals of `kind` (kFold or kShowdown); empty group if the tree has none.
  const TerminalGroup& terminal_group(NodeKind kind) const {
    return terminal_groups_[kind == NodeKind::kFold ? 0 : 1];
  }

 private:
  const ActionTree* tree_;
  LayoutOptions opts_;
  std::array<std::vector<Hole>, 2> hands_;
  std::array<int, 2> strategy_stride_{};
  int scratch_stride_ = 0;

  std::array<std::vector<BoardInstance>, kNumStreets> boards_;
  std::array<std::vector<uint32_t>, kNumStreets> child_begin_;
  std::array<std::vector<ChanceOutcomes>, kNumStreets> outcomes_;
  std::vector<std::array<Card, 5>> unique_river_;
  std::vector<uint32_t> river_unique_;

  int num_chunks_ = 1;
  std::array<std::vector<uint32_t>, kNumStreets> chunk_begin_;
  std::array<std::vector<uint32_t>, kNumStreets> chunk_of_;
  std::array<bool, kNumStreets> scratch_pooled_{};

  std::array<std::vector<size_t>, kNumArrayKinds> bpb_;     // [kind][node] bytes per board
  std::array<std::vector<size_t>, kNumArrayKinds> prefix_;  // [kind][node] per-board prefix within street
  std::array<std::array<std::vector<size_t>, kNumStreets>, kNumArrayKinds> chunk_base_;
  std::array<size_t, kNumArrayKinds> region_offset_{};
  MemoryEstimate mem_;

  std::vector<NodeRange> levels_;
  std::vector<TerminalBatch> batches_;
  std::array<TerminalGroup, 2> terminal_groups_;  // fold, showdown
};

}  // namespace gs
