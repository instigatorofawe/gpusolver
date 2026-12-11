// Device-resident exact HU postflop engine (docs/design/eng_gpu_resident.md): the kernels of the upper streets
// (flop / turn), the f64 chance sums and the iteration bookkeeping, and their host launch API. Plain C++ over
// PODs and the CUDA runtime's C API, as cuda/launch.h: nvcc compiles resident.cu, clang the host code
// (resident_solver.cpp).
//
// The whole TreeLayout arena (regrets, cumulative strategies, upper-street scratch rows) lives in device memory
// with the host layout byte for byte, so every offset below is a host arena offset (CpuEngine's reg_off,
// cum_off, scr_off ...). One traversal of player p is a fixed sequence of launches on one stream (CUDA Graph
// replay captures it once):
//   root reach (a copy) -> upper top-down levels -> river_train (cuda/launch.h, every (river board, subtree root)
//   item) -> chance sums of the river rows -> upper bottom-up levels.
// Each level is one launch over its ops (one node instance each); levels follow CpuEngine's depth schedule, so
// no op of a level reads a row another op of the same level writes.
//
// Arithmetic: CpuEngine's per-element operations in the same order (IEEE, -fmad=false), f64 sums in the CPU's
// order (folds: hands in index order; chance nodes: child boards in index order, isomorphic groups after), so
// every upper-street value is bitwise the CPU's given the same river rows.
#pragma once

#include <cuda_runtime_api.h>

#include <cstddef>
#include <cstdint>

namespace gs::cuda {

// UpOp::kind.
enum : uint32_t {
  kUpTop = 0,    // top-down: pull (child of a chance node) and / or push (opponent decision node)
  kUpFold = 1,   // bottom-up: fold off the river (f64 inclusion-exclusion, as detail::fold_f64)
  kUpTrav = 2,   // bottom-up: traverser decision node (train: DCFR update; average; best response)
  kUpOpp = 3,    // bottom-up: opponent decision node (sum over actions)
  kUpChance = 4  // chance sums: f64 over child boards plus isomorphic groups (river rows or flop chance)
};
// UpOp::flags.
enum : uint32_t {
  kUpPull = 1,       // top: row = pull_src x scale (child of a chance node)
  kUpPush = 2,       // top: push sigma x reach into the children's reach rows
  kUpSrcOutRows = 4  // chance: the source rows are river output rows (UpArgs::out_rows), else arena rows
};

// One op = one upper node instance (node, board) of one traversal level, or one chance sum. 128 bytes.
struct UpOp {
  uint32_t kind = 0, flags = 0;
  uint32_t k = 0;         // actions (top push, trav, opp)
  uint32_t child = 0;     // first of k entries in UpArgs::child_off: top: children's reach rows; trav / opp: cfv rows
  uint32_t st = 0;        // floats per action row of the regrets / cumulative strategy
  float u = 0;            // 1 / k
  float scale = 0;        // top pull: 1 / (cards that can still come)
  uint32_t n_groups = 0;  // chance: isomorphic groups of this instance (perm ids in perm[])
  uint64_t row = 0;       // top: own reach row (pull destination); fold, trav, opp, chance: output row
  uint64_t reach = 0;     // top push / fold: the reach row (the owner's row 0)
  uint64_t pull_src = 0;  // top pull: the parent chance node's reach row
  uint64_t reg = 0, cum = 0;          // decision nodes: the instance's regrets / cumulative strategy
  uint64_t src = 0, src_stride = 0;   // chance: first child board's row (bytes in its buffer), bytes per board
  uint32_t c0 = 0, c1 = 0;            // chance: child boards [c0, c1)
  uint32_t grp = 0;                   // chance: UpArgs::grp_begin index of board c0
  uint32_t pad = 0;
  double payoff = 0;                  // fold: payoff_d (what the traverser wins, < 0 when it folds)
  uint64_t mask = 0;                  // fold: board mask
  uint8_t perm[8] = {};               // chance: perm ids of the groups
};
static_assert(sizeof(UpOp) == 128, "UpOp");

struct UpArgs {
  char* arena = nullptr;            // device arena (host layout)
  const float* out_rows = nullptr;  // river output rows ([item][out_stride])
  const UpOp* ops = nullptr;
  uint32_t op_begin = 0, op_end = 0;  // this launch's ops
  const uint64_t* child_off = nullptr;
  const uint32_t* grp_begin = nullptr;  // CSR over child boards: grp_list[grp_begin[x] .. grp_begin[x + 1])
  const uint8_t* grp_list = nullptr;    // group indices (the CPU's child_grps)
  const uint16_t* perm = nullptr;       // HandPermutations::perm[traverser]
  uint32_t perm_stride = 0;
  uint32_t n_trav = 0, n_opp = 0;
  // Folds: the opponent's hands (two cards each) and masks, the traverser's, and same_hand[traverser]; per-card
  // lists of the opponent hands holding a card (CSR, ascending hand index) for the per-card f64 sums.
  const uint8_t* opp_cards = nullptr;   // [n_opp][2]
  const uint64_t* opp_mask = nullptr;
  const uint8_t* trav_cards = nullptr;  // [n_trav][2]
  const uint64_t* trav_mask = nullptr;
  const int16_t* same_hand = nullptr;   // [n_trav]
  const uint32_t* card_begin = nullptr;  // [53]
  const uint16_t* card_hands = nullptr;
  const float* factors = nullptr;  // training: alpha, beta, gamma of the current iteration (device memory)
};

// Modes (= GS_CUDA_RIVER_TRAIN / _AVERAGE / _BEST_RESPONSE).
enum : int { kResTrain = 0, kResAverage = 1, kResBestResponse = 2 };

// Threads per block of the level kernels; a launch covers max(n_trav, n_opp) hands with ceil(max / threads)
// blocks per op (one hand per thread). Folds run in the op's first block (block-wide f64 sums).
inline constexpr int kUpThreads = 128;

// One level: ops [args.op_begin, args.op_end), any kinds, in mode `mode`. Nothing for an empty range.
cudaError_t launch_up_level(int mode, const UpArgs& args, cudaStream_t stream);
// Iteration bookkeeping on the device (graph replay): cur[0..3] = table[4 * *counter .. +3]; ++*counter.
cudaError_t launch_begin_iteration(const float* table, uint32_t* counter, float* cur, cudaStream_t stream);

}  // namespace gs::cuda
