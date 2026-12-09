// Host launch API of the CUDA kernels (docs/design/multiplatform.md §5.5). Plain C++ over the POD structs of
// cuda/kernels.h and the CUDA runtime's C API: no core headers, no exceptions, so both nvcc (the .cu files
// that implement it) and clang (the host code that calls it) compile it.
//
// Every launch function validates its configuration (returns cudaErrorInvalidValue without launching on a
// bad one), raises the kernel's dynamic shared memory limit when it needs more than the default (48 KiB for
// static + dynamic shared memory together, so less than 48 KiB of dynamic memory), and enqueues on `stream`; it returns the launch error (cudaGetLastError) and never synchronizes.
//
// Arithmetic contract (as the Metal kernels): IEEE f32 division and square root, no FMA contraction
// (nvcc -fmad=false), no fast math. Node operations round exactly like CpuSolver's; terminal sums differ from
// the CPU kernels in the last bits (different summation order in the scans). Each kernel is deterministic for
// a given (lanes, threads) shape: the block count, the number of launches an item range is split into and
// the stream they run on do not change a bit.
#pragma once

#include <cuda_runtime_api.h>

#include <cstddef>
#include <cstdint>

#include "cuda/kernels.h"

namespace gs::cuda {

// ---- Devices ----

struct DeviceInfo {
  char name[256] = {};
  int major = 0, minor = 0;  // compute capability
  int multiprocessors = 0;
  size_t total_bytes = 0, free_bytes = 0;  // free: cudaMemGetInfo at the time of the call
  size_t max_smem_per_block = 0;           // opt-in limit (cudaDevAttrMaxSharedMemoryPerBlockOptin)
};

// Number of CUDA devices; 0 when there is no driver, no device, or the runtime fails to initialize (never
// an error: callers fall back to the CPU).
int device_count();
// Properties of device `dev` (makes it current on the calling thread).
cudaError_t device_info(int dev, DeviceInfo* out);

// Smoke test (probe.metal's vec_add): c[i] = a[i] + b[i] for i < n.
cudaError_t launch_vec_add(const float* a, const float* b, float* c, uint32_t n, cudaStream_t stream);

// ---- Completion ----

// cudaEventQuery once: cudaSuccess when the event's work completed, cudaErrorNotReady while pending, any
// other value is a device error (sticky for the context).
cudaError_t poll_event(cudaEvent_t event);
// §5.5 completion: polls `event`, spinning for `spin_us`, then sleeping 20 µs between polls. Returns
// cudaSuccess or the first error.
cudaError_t wait_event(cudaEvent_t event, double spin_us = 50);

// ---- Batched river terminals (terminal_eval.metal) ----

// Dynamic shared memory of showdown_scan: (concat_stride + 1) prefix entries of `lanes` floats, 16-byte
// rounded. fold_scan uses none.
size_t showdown_smem_bytes(uint32_t concat_stride, int lanes);

// One block per (batch row, lane group): grid (n_boards, n_terminals / lanes). lanes in {1, 2, 4} and must
// divide n_terminals; threads a multiple of 32 in [64, 1024]. A batch with no rows or terminals launches
// nothing.
cudaError_t launch_showdown_scan(int lanes, int threads, const GsTerminalParams& params, const GsTerminalArgs& args,
                                 cudaStream_t stream);
cudaError_t launch_fold_scan(int lanes, int threads, const GsTerminalParams& params, const GsTerminalArgs& args,
                             cudaStream_t stream);

// ---- River training subtrees (river_solve.metal) ----

// Dynamic shared memory of river_train: (concat_stride + 1) prefix entries of `lanes` floats, 16-byte rounded.
size_t river_smem_bytes(uint32_t concat_stride, int lanes);
// Static shared memory of the river_train variant (its fixed arrays), for budgeting lanes against
// DeviceInfo::max_smem_per_block: a launch needs static + river_smem_bytes() <= that limit.
cudaError_t river_static_smem_bytes(int lanes, bool raked, size_t* bytes);
// Most threads per block the river_train variant can launch with in every mode (training and the evaluation
// modes; their register use; at most 1024).
cudaError_t river_max_threads(int lanes, bool raked, int* threads);
// Blocks of `threads` threads of the river_train variant that fit on one multiprocessor at once (registers,
// shared memory for prefix arrays of `concat_stride`: river_smem_bytes()); *blocks = 0 if none. Raises the
// variant's dynamic shared memory limit as a launch would.
cudaError_t river_blocks_per_sm(int lanes, bool raked, int threads, uint32_t concat_stride, int* blocks);

// Persistent grid of `blocks` blocks of `threads` threads over items [params.item_begin, params.item_end).
// First resets *args.counter to 0 on `stream` (cudaMemsetAsync), so one counter serves one launch at a time:
// launches that may overlap need their own counters and workspaces (blocks * params.ws_floats floats each).
// lanes in {1, 2, 4}; `raked` selects the raked-showdown variant (docs/design/rake.md); threads a multiple of
// 32 in [64, 1024]; blocks >= 1. params.mode selects training or an evaluation mode (GS_CUDA_RIVER_*; an
// evaluation launch reads the cumulative strategies only and writes nothing but the workspace and out).
// params.active (training only, args.active set): the range indexes the active list (public chance sampling).
cudaError_t launch_river_train(int lanes, bool raked, int threads, int blocks, const GsRiverParams& params,
                               const GsRiverArgs& args, cudaStream_t stream);

// ---- Node locking (E10) ----

// Rewrites locked rows in the resident strategy storage: for every entry e < n of `table` (three u64 each, in
// floats: destination offset into `strat`, source offset into `vals`, count), strat[dst + i] = vals[src + i].
// Entries must not overlap. Enqueued on `stream`; nothing for n == 0.
cudaError_t launch_copy_rows(const uint64_t* table, uint32_t n, const float* vals, float* strat, cudaStream_t stream);

// ---- Bucket-tied training (MC11b; tied.cu) ----

// One row (river decision node x offloaded board) to write: strat[dev_off + a * st + h] (floats).
struct GsTiedRow {
  uint64_t dev_off = 0;  // floats into the strategy storage
  uint64_t table = 0;    // first entry of the node in the table (buckets x k, bucket-major)
  uint32_t k = 0, st = 0;
  uint32_t slot = 0;  // index into the bucket ids (n_hands each)
  uint32_t pad = 0;
};
struct GsTiedNodeDev {
  uint64_t table = 0;  // first entry of the node in out
  uint32_t k = 0, st = 0;
};

// row[a][h] = ids[slot * n_hands + h] == kNoTiedBucket ? none : table[row.table + id * k + a] for every row.
cudaError_t launch_tied_write(const GsTiedRow* rows, uint32_t n_rows, const uint32_t* ids, uint32_t n_hands,
                              const float* table, float none, float* strat, cudaStream_t stream);
// out[node.table + b * k + a] = sum over members m in [begin[b], begin[b + 1]) of
// strat[slot_off[i * slots + m / n_hands] + a * st + m % n_hands] (f64; fixed order and reduction tree).
cudaError_t launch_tied_contract(const GsTiedNodeDev* nodes, uint32_t n_nodes, uint32_t buckets,
                                 const uint64_t* slot_off, uint32_t slots, const uint32_t* begin,
                                 const uint32_t* members, uint32_t n_hands, const float* strat, double* out,
                                 cudaStream_t stream);

}  // namespace gs::cuda
