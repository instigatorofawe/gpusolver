// Host launch API of the CUDA Omaha terminal kernel (PL4g, docs/design/pl4g.md §2.2). Plain C++ over the POD
// structs of cuda/omaha_kernels.h and the CUDA runtime's C API (no core headers, no exceptions), like
// cuda/launch.h for the hold'em kernels.
#pragma once

#include <cuda_runtime_api.h>

#include <cstddef>
#include <cstdint>

#include "cuda/omaha_kernels.h"

namespace gs::cuda {

// Dynamic shared memory of a launch: shared_bins i64 bins.
size_t omaha_smem_bytes(uint32_t shared_bins);
// i64 scratch entries per block: max(n0, n1) partial sums and the global part of the table.
size_t omaha_scratch_per_block(uint32_t n0, uint32_t n1, uint32_t num_bins, uint32_t shared_bins);
// Static shared memory of the kernel for `k` (for budgeting shared_bins against the per-block limit).
cudaError_t omaha_static_smem_bytes(int k, size_t* bytes);
// Blocks of `threads` threads that fit on one multiprocessor with shared_bins bins (0 if none). Raises the
// kernel's dynamic shared memory limit as a launch would.
cudaError_t omaha_blocks_per_sm(int k, int threads, uint32_t shared_bins, int* blocks);

// Persistent grid of `blocks` blocks of `threads` threads over items (task, part), part < params.split. Resets
// *args.counter on `stream` first, so launches that may overlap need their own counters and scratch
// (blocks x omaha_scratch_per_block i64). Validates the configuration (cudaErrorInvalidValue without launching: k
// not in 2..6, threads not a multiple of 32 in [64, 1024], shared_bins 0 or above num_bins, split 0, blocks < 1).
// No tasks: nothing launched. Never synchronizes.
cudaError_t launch_omaha_terminals(int threads, int blocks, const GsOmahaParams& params, const GsOmahaArgs& args,
                                   cudaStream_t stream);

}  // namespace gs::cuda
