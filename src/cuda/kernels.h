/* CUDA kernels of the hybrid backend: the narrow POD interface (docs/design/multiplatform.md §5.5).
 *
 * This header is the only thing shared between the nvcc-compiled .cu files and the clang-compiled host code.
 * It is plain C (C99 / C++): no core headers, no templates, no CUDA headers. Every struct mirrors the buffer
 * bindings of the Metal kernels (src/metal/shaders/terminal_eval.metal, river_solve.metal) and how the Metal
 * host code fills them (src/metal/terminal_pipeline.mm, solver_hybrid.mm); the sizes are pinned by the
 * static asserts at the end, and tests/cuda checks GsTravLookup against gs::TravLookup field by field.
 *
 * Pointers in the *Args structs are device pointers (or pointers to memory the device can access: managed
 * or cudaHostRegister'ed). Offsets are bytes; strides and rows are floats unless stated otherwise.
 */
#ifndef GPUSOLVER_CUDA_KERNELS_H
#define GPUSOLVER_CUDA_KERNELS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  GS_CUDA_SEG_COUNT = 54, /* gs::kSegCount: [0] global start, [1 + c] card c's list, [53] end */
  GS_CUDA_MAX_WARPS = 32, /* threads per block <= 1024 */
  GS_CUDA_MAX_LANES = 4   /* terminals per lane group (L = 1, 2, 4) */
};

/* GsRiverParams::mode (= gs::hybrid::kRiverTrain, kRiverAverage, kRiverBestResponse). */
enum { GS_CUDA_RIVER_TRAIN = 0, GS_CUDA_RIVER_AVERAGE = 1, GS_CUDA_RIVER_BEST_RESPONSE = 2 };

/* gs::TravLookup (include/gpusolver/terminal_eval.hpp), 16 bytes: per traverser hand and table board. */
typedef struct GsTravLookup {
  uint16_t g_lt, g_le, c1_lt, c1_le, c2_lt, c2_le;
  uint8_t c1, c2;
  uint16_t valid;
} GsTravLookup;

/* ---------------------------------------------------------------------------------------------------------
 * Batched river terminals (terminal_eval.metal): showdown_scan / fold_scan.
 *
 * One block evaluates L terminals (one lane group) of one batch row (board):
 *   reach : [terminal][row][opp_stride]   opponent reach (terminal t, row b at (t * n_boards + b) * opp_stride)
 *   out   : [terminal][row][trav_stride]  traverser counterfactual values
 *   payoff: [terminal]
 * Batch row b uses table board board_index[board_offset + b]. Grid: x = row (n_boards), y = lane group
 * (n_terminals / L); n_terminals must be a multiple of L. (Metal has the two swapped; CUDA's grid y is
 * limited to 65535, which a long batch of river rows could exceed, so rows go on x.)
 * ------------------------------------------------------------------------------------------------------- */
typedef struct GsTerminalParams { /* = gs::metal::TerminalParams */
  uint32_t n_trav;
  uint32_t n_opp;
  uint32_t trav_stride;   /* floats between consecutive (terminal, row) output rows */
  uint32_t opp_stride;    /* floats between consecutive (terminal, row) reach rows */
  uint32_t concat_stride; /* RiverTerminalIndex::concat_stride() (3 * n_opp) */
  uint32_t n_boards;      /* rows per terminal in this batch */
  uint32_t n_terminals;
  uint32_t board_offset;  /* index of the batch's first row in board_index */
  uint32_t mode;          /* benchmark ablation bits, 0 in production: 1 skip per-hand outputs, 2 skip gather */
} GsTerminalParams;

typedef struct GsTerminalArgs {
  const float* reach;
  float* out;               /* may alias reach for showdowns (in place); fold outputs must not alias */
  const float* payoff;
  const uint16_t* concat_order; /* [table board][concat_stride] */
  const uint16_t* segments;     /* [table board][GS_CUDA_SEG_COUNT] */
  const GsTravLookup* lookups;  /* [table board][n_trav] */
  const int16_t* same_hand;     /* [n_trav]: opponent index of the same combo or -1 (fold only) */
  const uint16_t* board_index;  /* batch row -> table board */
} GsTerminalArgs;

/* ---------------------------------------------------------------------------------------------------------
 * River training subtrees (river_solve.metal): river_train.
 *
 * One item = (river board, turn board, subtree root, storage slot) for traverser p. Persistent blocks claim
 * items [item_begin, item_end) from an atomic counter. Per item, the kernel runs CpuSolver's river_board():
 * root reach = parent turn chance reach x root_scale; top-down opponent pushes; every showdown / fold lane
 * group; bottom-up traverser DCFR updates (regrets and cumulative strategy in place) and opponent sums; the
 * root's cfv row to out[item * out_stride].
 * Evaluation modes (GsRiverParams::mode != GS_CUDA_RIVER_TRAIN; docs/design/eng_gpu_br.md): the same items
 * under the average profile: opponent pushes and traverser averages read the cumulative strategies (no
 * clamp), best response takes the max over the traverser's actions, and nothing but the workspace and out is
 * written (the shards are read only).
 *
 * Addressing (generalizes Metal's single arena buffer so that the same kernel serves the zero-copy arena and
 * GPU-resident shards, §5.2):
 *   parent reach row : reach_base + prog.parent_off + item.turn * prog.parent_bs
 *   regrets of op    : strat_base + op.reg_off + item.slot * op.bs   (cumulative strategy: op.cum_off)
 *   terminal tables  : table board board_index[item.river_board]
 * With the whole arena on the device, reach_base = strat_base = arena and slot = river_board (what Metal does).
 * ------------------------------------------------------------------------------------------------------- */
typedef struct GsRiverParams { /* = gs::hybrid::RiverParams (80 bytes) */
  uint32_t n_trav, n_opp;
  uint32_t ss;            /* floats per workspace row */
  uint32_t concat_stride; /* RiverTerminalIndex::concat_stride() of this direction */
  uint32_t item_begin, item_end;
  uint32_t out_stride;    /* floats per output row */
  uint32_t ws_floats;     /* floats per block workspace */
  float alpha, beta, gamma;
  uint32_t keep;          /* 1 (gamma != 0): cum = cum * gamma + sigma; 0: cum = sigma; 2: cum untouched;
                             3: two updates at once (gamma, then gamma_next with the next strategy) */
  float root_scale;       /* 1 / 44 */
  uint32_t mode;          /* GS_CUDA_RIVER_TRAIN / _AVERAGE / _BEST_RESPONSE (gs::hybrid::kRiver*) */
  uint32_t active;        /* training, 1: [item_begin, item_end) index GsRiverArgs::active (public chance
                             sampling, MC15b): entry i runs item active[i].item with that entry's alpha / beta /
                             gamma (keep = gamma != 0); its output row stays out[item * out_stride] */
  float gamma_next;       /* keep = 3 */
  float avg_keep, avg_add, avg_add_next; /* compact averages: avg * avg_keep + sigma * avg_add (+ next sigma *
                                            avg_add_next, keep = 3), in units of 1 / 65535, rounded */
  uint32_t pad1;
} GsRiverParams;

typedef struct GsActiveItem { /* = gs::hybrid::ActiveItem (16 bytes) */
  uint32_t item;
  float alpha, beta, gamma;
} GsActiveItem;

typedef struct GsSubtreeProg { /* per river subtree root, per traverser (48 bytes) */
  uint32_t dec_begin, dec_end; /* decision ops, id order */
  uint32_t sd_begin, sd_end;   /* showdown lane groups */
  uint32_t fd_begin, fd_end;   /* fold lane groups */
  uint32_t root_row;           /* workspace row that receives the root's reach */
  uint32_t out_row;            /* workspace row that holds the root's cfv at the end */
  uint64_t parent_off;         /* bytes from reach_base: parent turn chance node's reach row at turn board 0 */
  uint64_t parent_bs;          /* bytes per turn board */
} GsSubtreeProg;

typedef struct GsDecOp { /* one river decision node (56 bytes) */
  uint32_t opp;       /* 1: the opponent acts (push / sum), 0: the traverser (DCFR update) */
  uint32_t k;         /* actions */
  uint32_t reach_row; /* row holding the node's reach (opponent nodes push from it) */
  uint32_t out_row;   /* row receiving the node's cfv */
  uint32_t child;     /* first entry in child_rows: (reach row to push into, cfv row) per action */
  uint32_t st;        /* floats per action row of the regrets / cumulative strategy */
  float u;            /* 1 / k */
  uint32_t ast; /* != 0: the averages are compact: (k - 1) rows of ast u16 (the last action is 65535 minus the
                   others) at cum_off + slot * (k - 1) * ast * 2 */
  uint64_t reg_off, cum_off; /* bytes from strat_base at storage slot 0 */
  uint64_t bs;               /* bytes per storage slot */
} GsDecOp;

typedef struct GsTermGroup { /* up to 4 terminals of one kind (64 bytes); padding lanes: zero row in, junk out */
  uint32_t in[4];
  uint32_t out[4];
  float pay[4];
  float rk[4]; /* raked showdowns: -rake / 2 / N (0 otherwise) */
} GsTermGroup;

typedef struct GsRiverItem { /* Metal: uint4 (rb, turn, root, 0) */
  uint32_t river_board; /* river board instance: terminal tables via board_index */
  uint32_t turn;        /* turn board: parent reach row */
  uint32_t root;        /* GsSubtreeProg index */
  uint32_t slot;        /* storage slot of the regrets / cumulative strategy (= river_board for the arena) */
} GsRiverItem;

typedef struct GsRiverArgs {
  const char* reach_base;
  char* strat_base;
  const GsSubtreeProg* progs;
  const GsDecOp* decs;
  const uint32_t* child_rows;  /* pairs (reach row, cfv row) */
  const GsTermGroup* terms;
  const GsRiverItem* items;
  float* out;                  /* [item][out_stride] */
  float* workspace;            /* [block][ws_floats] for this launch; zero rows must stay zero */
  uint32_t* counter;           /* reset to 0 by the launch function before the kernel (same stream) */
  const uint16_t* concat_order;
  const uint16_t* segments;
  const GsTravLookup* lookups;
  const int16_t* same_hand;
  const uint16_t* board_index;
  const GsActiveItem* active; /* the active list (GsRiverParams::active); may be null otherwise */
  /* Device-resident engine (docs/design/eng_gpu_resident.md): when set, training reads alpha, beta, gamma
     from factors[0..2] (device memory, written by an earlier kernel of the same stream: CUDA Graph replay of
     whole iterations) instead of GsRiverParams (keep = gamma != 0). Null (every other caller): unchanged. Not
     with GsRiverParams::active. */
  const float* factors;
} GsRiverArgs;

#ifdef __cplusplus
}  /* extern "C" */
#endif

#if defined(__cplusplus)
static_assert(sizeof(GsTravLookup) == 16, "GsTravLookup");
static_assert(sizeof(GsTerminalParams) == 36, "GsTerminalParams");
static_assert(sizeof(GsRiverParams) == 80, "GsRiverParams");
static_assert(sizeof(GsSubtreeProg) == 48, "GsSubtreeProg");
static_assert(sizeof(GsDecOp) == 56, "GsDecOp");
static_assert(sizeof(GsTermGroup) == 64, "GsTermGroup");
static_assert(sizeof(GsRiverItem) == 16, "GsRiverItem");
static_assert(sizeof(GsActiveItem) == 16, "GsActiveItem");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(GsTravLookup) == 16, "GsTravLookup");
_Static_assert(sizeof(GsRiverParams) == 64, "GsRiverParams");
_Static_assert(sizeof(GsSubtreeProg) == 48, "GsSubtreeProg");
_Static_assert(sizeof(GsDecOp) == 56, "GsDecOp");
_Static_assert(sizeof(GsTermGroup) == 64, "GsTermGroup");
#endif

#endif /* GPUSOLVER_CUDA_KERNELS_H */
