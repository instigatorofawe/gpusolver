// Hybrid backend: the river training program that HybridSolver<Device> builds and every GpuDevice runs
// (docs/design/m6.md, multiplatform.md §5.4). Plain PODs over <cstdint> only, so kernel-side code (Metal
// shaders, CUDA .cu files) can mirror them without seeing a core header.
//
// Must match the structs in src/metal/shaders/river_solve.metal (and any other device's kernel mirror).
//
// One item = (river board, turn board, subtree root) for traverser p. Per item a device runs CpuSolver's
// river_board() for one subtree on one board:
//   1. root reach = reach row of the parent turn chance node (arena + parent_off + turn * parent_bs) x
//      root_scale, into workspace row root_row;
//   2. top-down over the decision ops in id order: opponent ops push sigma_a * reach into their children's
//      reach rows (regret matching on the regrets at reg_off + river_board * bs);
//   3. showdown then fold lane groups (TermGroup), with the terminal tables of board_index[river_board];
//   4. bottom-up in reverse order: traverser ops cfv = sum sigma_a cfv_a and the DCFR update of regrets and
//      cumulative strategy; opponent ops cfv = sum_a cfv_a;
//   5. the cfv row out_row goes to out[item * out_stride].
// Workspace rows: ss floats each; per subtree a zero row (never written) and a junk row (padding lanes).
//
// Evaluation modes (RiverParams::mode; devices that declare kEvaluationModes, gpu_device.hpp): the same items
// under the average profile, reading only the cumulative strategies (cum_off) and writing nothing but the
// workspace and out: step 2 pushes sigma = cum / sum cum (no clamp, as CpuSolver's kAverage / kBestResponse
// push_opp); step 4 gives traverser nodes cfv = sum sigma_a cfv_a (kRiverAverage) or max_a cfv_a
// (kRiverBestResponse: CpuSolver's `O > C ? O : C` in action order), with no update.
#pragma once

#include <cstdint>

namespace gs::hybrid {

// RiverParams::keep: cum = sigma, cum = cum * gamma + sigma, or (devices with kSkipAverage) cum untouched
// and the two iterations of a pair at once (DiscountFactors::Average; gamma 0 resets).
inline constexpr uint32_t kCumReset = 0, kCumAdd = 1, kCumSkip = 2, kCumPair = 3;

// RiverParams::mode.
inline constexpr uint32_t kRiverTrain = 0, kRiverAverage = 1, kRiverBestResponse = 2;

struct RiverParams {
  uint32_t n_trav = 0, n_opp = 0;
  uint32_t ss = 0;             // floats per workspace row
  uint32_t concat_stride = 0;  // RiverTerminalIndex::concat_stride() of this direction
  uint32_t item_begin = 0, item_end = 0;
  uint32_t out_stride = 0;     // floats per output row
  uint32_t ws_floats = 0;      // floats per threadgroup workspace
  float alpha = 0, beta = 0, gamma = 0;
  uint32_t keep = 0;  // kCumAdd (gamma != 0), kCumReset (gamma == 0) or kCumSkip (before average_start)
  float root_scale = 0;        // 1 / 44
  uint32_t mode = kRiverTrain;  // kRiverTrain / kRiverAverage / kRiverBestResponse (Metal's mirror: pad0; it
                                // runs training only)
  // Training with public chance sampling (MC15b, docs/design/mc15b.md): 1 = [item_begin, item_end) index the
  // active list (ActiveItem, GpuDevice::set_active_items) instead of the items; entry i runs item
  // active[i].item (its output row stays out[item * out_stride]) with that entry's alpha / beta / gamma in
  // place of the ones above (keep = gamma != 0). 0 = the items themselves (full width; every evaluation).
  uint32_t active = 0;
  float gamma_next = 0;  // kCumPair: gamma of the next iteration
  // Compact averages (DecOp::ast != 0; kCumReset / kCumAdd / kCumPair): DiscountFactors::keep, add, add_next.
  float avg_keep = 0, avg_add = 0, avg_add_next = 0;
  uint32_t pad1 = 0;
};

// One entry of the active list (sampled training traversals): an item and the DCFR factors of its board for
// this iteration (the factors of the iterations the board was not drawn folded in; CpuEngine::pcs_catch_up).
struct ActiveItem {  // the kernels' uint4 / float4 view: (item, alpha, beta, gamma)
  uint32_t item = 0;
  float alpha = 0, beta = 0, gamma = 0;
};

struct SubtreeProg {  // per river subtree root, per traverser
  uint32_t dec_begin = 0, dec_end = 0;  // decision ops, id order
  uint32_t sd_begin = 0, sd_end = 0;    // showdown lane groups
  uint32_t fd_begin = 0, fd_end = 0;    // fold lane groups
  uint32_t root_row = 0, out_row = 0;   // row receiving the root's reach / holding its cfv at the end
  uint64_t parent_off = 0, parent_bs = 0;  // arena bytes: parent turn chance reach row at turn board 0; per board
};

struct DecOp {
  uint32_t opp = 0;        // 1: the opponent acts (push / sum), 0: the traverser (DCFR update)
  uint32_t k = 0;          // actions
  uint32_t reach_row = 0;  // row holding the node's reach (opponent nodes push from it)
  uint32_t out_row = 0;    // row receiving the node's cfv
  uint32_t child = 0;      // first pair in the child rows: (reach row to push into, cfv row) per action
  uint32_t st = 0;         // floats per action row of the regrets / cumulative strategy
  float u = 0;             // 1 / k
  uint32_t ast = 0;        // != 0: compact average rows (LayoutOptions::compact_average), u16 per action row
  uint64_t reg_off = 0, cum_off = 0;  // arena bytes at river board 0
  uint64_t bs = 0;                    // arena bytes per river board (of the average: average_bytes())
  uint64_t average_bytes() const { return ast ? uint64_t(k - 1) * ast * sizeof(uint16_t) : bs; }
};

struct TermGroup {  // up to 4 terminals of one kind (lanes); padding lanes read the zero row, write the junk row
  uint32_t in[4] = {};
  uint32_t out[4] = {};
  float pay[4] = {};
  float rk[4] = {};  // raked showdowns: SpotData::rake_pay (0 otherwise)
};

struct RiverItem {  // the kernels' uint4
  uint32_t river_board = 0;  // river board instance (regrets, terminal tables via board_index)
  uint32_t turn = 0;         // turn board (parent reach row)
  uint32_t root = 0;         // SubtreeProg index
  uint32_t slot = 0;         // storage slot of the regrets / cumulative strategy: river_board in the arena
                             // (Metal ignores it; a resident-shard device may renumber it)
};

// Bucket-tied training (MC11b; gpusolver/solver_tied.hpp): one river decision node of the device's tied
// operations (gpu_device.hpp, "Bucket-tied hooks"). In arena terms; the device maps the offsets to its storage.
struct TiedNode {
  uint64_t reg_off = 0, cum_off = 0;  // arena bytes of the node's regrets / cumulative strategy at river board 0
  uint64_t bs = 0;                    // arena bytes per river board
  uint64_t table = 0;                 // first entry of the node in the table / output (buckets x k, bucket-major)
  uint32_t k = 0, st = 0;             // actions; floats per action row
  uint32_t buckets = 0, pad = 0;      // the river's bucket count
};

static_assert(sizeof(RiverParams) == 80);  // Metal's mirror is the first 64 bytes (no compact averages there)
static_assert(sizeof(SubtreeProg) == 48);
static_assert(sizeof(DecOp) == 56);
static_assert(sizeof(TermGroup) == 64);
static_assert(sizeof(RiverItem) == 16);
static_assert(sizeof(ActiveItem) == 16);
static_assert(sizeof(TiedNode) == 48);

}  // namespace gs::hybrid
