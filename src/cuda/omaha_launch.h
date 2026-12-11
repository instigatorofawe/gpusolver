// Host launch API of the CUDA Omaha terminal kernel (PL4g, docs/design/pl4g.md §2.2). Plain C++ over the POD
// structs of cuda/omaha_kernels.h and the CUDA runtime's C API (no core headers, no exceptions), like
// cuda/launch.h for the hold'em kernels.
#pragma once

#include <cuda_runtime_api.h>

#include <cstddef>
#include <cstdint>

#include "cuda/omaha_kernels.h"

namespace gs::cuda {

// Dynamic shared memory of a launch: chunk_bins i64 bins.
size_t omaha_smem_bytes(uint32_t chunk_bins);
// Static shared memory of the kernel for `k` (for budgeting chunk_bins against the per-block limit).
cudaError_t omaha_static_smem_bytes(int k, size_t* bytes);
// Blocks of `threads` threads that fit on one multiprocessor with chunk_bins bins (0 if none). Raises the kernel's
// dynamic shared memory limit as a launch would.
cudaError_t omaha_blocks_per_sm(int k, int threads, uint32_t chunk_bins, int* blocks);

// Persistent grid of `blocks` blocks of `threads` threads over items (task, part), part < params.split. Resets
// *args.counter on `stream` first, so launches that may overlap need their own counters and scratch
// (blocks x 2 x side[trav].n i64). Validates the configuration (cudaErrorInvalidValue without launching: k not in
// 2..6, threads not a multiple of 32 in [64, 1024], chunk_bins 0 or above num_bins, split 0, blocks < 1). No
// tasks: nothing launched. Never synchronizes.
cudaError_t launch_omaha_terminals(int threads, int blocks, const GsOmahaParams& params, const GsOmahaArgs& args,
                                   cudaStream_t stream);

}  // namespace gs::cuda
