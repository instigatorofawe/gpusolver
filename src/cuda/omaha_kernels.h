/* CUDA Omaha terminal kernel (PLO package PL4g, docs/design/pl4g.md §2.2, §3.1): the narrow POD interface.
 *
 * Plain C shared by nvcc (src/cuda/omaha_terminal.cu) and clang (src/cuda/omaha_backend.cpp, tests/cuda). Nothing
 * here names a tree, a node or a street: the caller hands over two hand lists (subset ids, masks, identical-hand
 * maps, rank groups per river board) and a flat list of tasks, each one fold or showdown evaluation from an
 * opponent reach row to a traverser output row. The hold'em kernels' kernels.h / launch.h are separate.
 *
 * Values (= gs::k_fold / gs::k_showdown, include/gpusolver/omaha_terminal.hpp):
 *   fold:     out[i] = payoff x (opponent reach compatible with hand i and the board)
 *   showdown: out[i] = payoff x (win - lose) + rake_pay x all       (compatible reach of lower / higher / any rank)
 *   traverser hands touching the board: 0.
 * Arithmetic: i64 fixed point. Per task, m = the largest live opponent reach, m = f 2^e (frexp), L = ceil(log2 n_opp)
 * and S = 62 - L - e; each live opponent hand's reach becomes q = llrint(r 2^S); every sum is an exact integer
 * (wrapping unsigned 64-bit, the results fit in 63 bits), so the outputs do not depend on the launch shape, and
 * out = float(payoff x ldexp(double(v), -S)) (raked: payoff x .. + rake_pay x ldexp(double(whole), -S), no FMA).
 * Pointers are device pointers.
 */
#ifndef GPUSOLVER_CUDA_OMAHA_KERNELS_H
#define GPUSOLVER_CUDA_OMAHA_KERNELS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  GS_OMAHA_FOLD = 0,
  GS_OMAHA_SHOWDOWN = 1,
  GS_OMAHA_BLOCKED = 0xFF,      /* rank group of a hand touching the board */
  GS_OMAHA_GROUP_STRIDE = 257,  /* group_begin entries per board */
  GS_OMAHA_MAX_K = 6
};

typedef struct GsOmahaSide {    /* one player's hand list (56 bytes) */
  const uint32_t* ids;          /* [n][M] subset bin ids, M = 2^K - 2 (gs::SubsetIndex::ids order) */
  const uint64_t* masks;        /* [n] card masks */
  const int32_t* same;          /* [n] the other list's index of the same hand, or -1 */
  const uint8_t* groups;        /* [boards][n] rank group per river board (GS_OMAHA_BLOCKED: touches it); null:
                                   no showdowns */
  const uint32_t* order;        /* [boards][n] live hands by group ascending, index order within a group */
  const uint32_t* group_begin;  /* [boards][GS_OMAHA_GROUP_STRIDE] start of group g in order; [G] = live hands */
  uint32_t n;
  uint32_t pad;
} GsOmahaSide;

typedef struct GsOmahaTask {    /* one terminal evaluation (48 bytes; = gs::OmahaTerminalTask) */
  uint64_t reach_off;           /* floats from GsOmahaArgs::reach: the opponent reach row */
  uint64_t out_off;             /* floats from GsOmahaArgs::out: the traverser output row */
  uint64_t board_mask;          /* the terminal's board (hands touching it are dead) */
  double payoff;
  double rake_pay;              /* raked showdowns: the tie term; 0 otherwise */
  uint32_t kind;                /* GS_OMAHA_FOLD / GS_OMAHA_SHOWDOWN */
  uint32_t board;               /* showdown: river board index of the rank tables */
} GsOmahaTask;

typedef struct GsOmahaParams {
  uint32_t k;                   /* 2..6 */
  uint32_t num_bins;            /* subset bins, bin 0 the zero bin */
  uint32_t shared_bins;         /* bins [0, shared_bins) live in shared memory, the rest in the block's scratch
                                   (1..num_bins); number the small subsets first */
  uint32_t n_tasks;
  uint32_t split;               /* blocks per task: the traverser hands are partitioned (>= 1) */
  uint32_t trav;                /* side[trav] is the traverser */
  uint32_t pad[2];
} GsOmahaParams;

typedef struct GsOmahaArgs {
  GsOmahaSide side[2];
  const uint16_t* num_groups;   /* [boards] rank groups per river board (null: no showdowns) */
  const GsOmahaTask* tasks;
  const float* reach;
  float* out;                   /* must not overlap the reach rows a launch reads */
  int64_t* scratch;             /* [blocks][max(side[0].n, side[1].n) + num_bins - shared_bins]
                                   (gs::cuda::omaha_scratch_per_block) */
  uint32_t* counter;            /* item counter of the persistent grid (reset by the launch function) */
} GsOmahaArgs;

#ifdef __cplusplus
}  /* extern "C" */
#endif

#if defined(__cplusplus)
static_assert(sizeof(GsOmahaSide) == 56, "GsOmahaSide");
static_assert(sizeof(GsOmahaTask) == 48, "GsOmahaTask");
static_assert(sizeof(GsOmahaParams) == 32, "GsOmahaParams");
#endif

#endif /* GPUSOLVER_CUDA_OMAHA_KERNELS_H */
